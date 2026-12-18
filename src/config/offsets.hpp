#pragma once

#include "xscal/address_ids.h"
#include "xscal/plugin_api.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace fallout76::dlssFrameGen::offsets {

struct AddressRange final {
    std::uintptr_t begin;
    std::uintptr_t end;
};

// Game functions whose calls are recognized by return address. Each range
// is the function's .pdata extent, looked up from its start.
struct RendererOffsets final {
    AddressRange temporalAaRender;
    AddressRange imageSpaceRaster;
    AddressRange imageSpaceCompute;
};

struct CameraOffsets final {
    std::uintptr_t resetTemporalHistory;
    std::uintptr_t temporalAaState;
    std::uintptr_t manager;
};

// creation scaling. The site and engine width/height are found from the
// setup function at install.
struct CreationScaleOffsets final {
    std::uintptr_t targetRegistry;
    // data pointer the engine calls its target setup function through
    std::uintptr_t setupPointer;
    // BSScaleformManager pointer and the UI function that drops cached render
    // targets. 0 = missing, then mode changes need a restart (HUD draws into released targets).
    std::uintptr_t uiManagerPointer;
    std::uintptr_t releaseUiTargets;
    // renderer object whose pending-resize fields request a target rebuild.
    // 0 = not in the Address Library, mode changes need a restart.
    std::uintptr_t renderer;
};

enum class Profile {
    steam,
    gamePass,
};

struct VersionOffsets final {
    const wchar_t* name;
    Profile profile;
    RendererOffsets renderer;
    CameraOffsets camera;
    CreationScaleOffsets creationScale;
};

// target registry state fields, not relocations; can shift between exe versions
namespace targetRegistry {
inline constexpr std::size_t colorCount = 0x6e;
inline constexpr std::size_t colorStride = 0x3c;
inline constexpr std::size_t colorWidth = 0x24;
inline constexpr std::size_t colorHeight = 0x28;
// entry only gets scaled when this byte is nonzero
inline constexpr std::size_t colorScalable = 0x40;
// The setup pointer and the TAA state after the color entries come from the
// Address Library (NX_TARGET_SETUP_POINTER, NX_TEMPORAL_AA_STATE): Steam
// 1.7.28.11 moved them 0x28 and 0x20 bytes further into the registry.
}

inline VersionOffsets activeOffsets{};

inline bool readRva(
    const XScalAddressLibraryV1& library,
    std::uint64_t id,
    std::uintptr_t& value) noexcept
{
    std::uint64_t rva{};
    if (library.lookupRva == nullptr ||
        !library.lookupRva(library.context, id, &rva) ||
        rva > (std::numeric_limits<std::uintptr_t>::max)())
        return false;
    value = static_cast<std::uintptr_t>(rva);
    return true;
}

// Sets end to the .pdata end RVA of the game function that starts at begin.
using FunctionEndLookup = bool (*)(std::uintptr_t begin, std::uintptr_t& end) noexcept;

inline bool lookupGameFunctionEnd(std::uintptr_t begin, std::uintptr_t& end) noexcept
{
    const auto image = reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
    DWORD64 imageBase = 0;
    const RUNTIME_FUNCTION* const function =
        RtlLookupFunctionEntry(image + begin, &imageBase, nullptr);
    if (function == nullptr || imageBase != image || function->BeginAddress != begin)
        return false;
    end = function->EndAddress;
    return true;
}

inline bool readFunctionRange(
    const XScalAddressLibraryV1& library,
    FunctionEndLookup functionEnd,
    std::uint64_t beginId,
    AddressRange& range) noexcept
{
    return readRva(library, beginId, range.begin) &&
        functionEnd(range.begin, range.end) && range.begin < range.end;
}

inline bool load(
    Profile profile,
    const XScalAddressLibraryV1& library,
    FunctionEndLookup functionEnd = &lookupGameFunctionEnd) noexcept
{
    if (library.size < sizeof(XScalAddressLibraryV1) ||
        library.version != XSCAL_ADDRESS_LIBRARY_API_VERSION)
        return false;

    VersionOffsets loaded{};
    loaded.profile = profile;
    loaded.name = profile == Profile::steam
        ? L"Steam Fallout76.exe"
        : L"Game Pass Project76_GamePass.exe";
    auto& renderer = loaded.renderer;
    std::uintptr_t registry{};
    const bool complete =
        readFunctionRange(library, functionEnd, XSCAL_ADDRESS_NX_TEMPORAL_AA_RENDER_BEGIN, renderer.temporalAaRender) &&
        readFunctionRange(library, functionEnd, XSCAL_ADDRESS_NX_IMAGE_SPACE_RASTER_BEGIN, renderer.imageSpaceRaster) &&
        readFunctionRange(library, functionEnd, XSCAL_ADDRESS_NX_IMAGE_SPACE_COMPUTE_BEGIN, renderer.imageSpaceCompute) &&
        readRva(library, XSCAL_ADDRESS_NX_TARGET_REGISTRY_STATE_BEGIN, registry) &&
        readRva(library, XSCAL_ADDRESS_NX_TARGET_SETUP_POINTER, loaded.creationScale.setupPointer) &&
        readRva(library, XSCAL_ADDRESS_NX_TEMPORAL_AA_STATE, loaded.camera.temporalAaState) &&
        readRva(library, XSCAL_ADDRESS_NX_RESET_TEMPORAL_HISTORY, loaded.camera.resetTemporalHistory) &&
        readRva(library, XSCAL_ADDRESS_NX_CAMERA_MANAGER, loaded.camera.manager);
    if (!complete)
        return false;
    loaded.creationScale.targetRegistry = registry;
    if (!readRva(library, XSCAL_ADDRESS_NX_PHYSICAL_RENDERER, loaded.creationScale.renderer))
        loaded.creationScale.renderer = 0;
    if (!readRva(library, XSCAL_ADDRESS_NX_SCALEFORM_MANAGER_POINTER, loaded.creationScale.uiManagerPointer) ||
        !readRva(library, XSCAL_ADDRESS_NX_RELEASE_UI_RENDER_TARGETS, loaded.creationScale.releaseUiTargets) ||
        loaded.creationScale.uiManagerPointer == 0 || loaded.creationScale.releaseUiTargets == 0) {
        loaded.creationScale.uiManagerPointer = 0;
        loaded.creationScale.releaseUiTargets = 0;
    }
    activeOffsets = loaded;
    return true;
}

inline const VersionOffsets& selected() noexcept
{
    return activeOffsets;
}

inline bool isGamePass() noexcept
{
    return activeOffsets.profile == Profile::gamePass;
}

// struct fields, sizes, strides, registry IDs. Not relocations, can shift between exe versions.

// renderer fields read by Renderer::Present and ResizeSwapchain (Steam 1.7.26.22).
namespace renderer {
// Byte. Present runs ResizeSwapchain when it is nonzero and clears it.
inline constexpr std::size_t resizePending = 0x34;
// Present stores these in windowWidth/windowHeight after the resize.
inline constexpr std::size_t pendingWidth = 0x38;
inline constexpr std::size_t pendingHeight = 0x3c;
// ResizeSwapchain returns early when the client size and fullscreen state
// match these and renderer+0x2C.
inline constexpr std::size_t windowWidth = 0x70;
inline constexpr std::size_t windowHeight = 0x74;
inline constexpr std::size_t swapChain = 0x78;
}

namespace scaleformManager {
// BSScaleformRenderer, whose +0x70 holds one cached Scaleform render target per
// engine color target index.
inline constexpr std::size_t uiRenderer = 0x18;
// only checked on Steam 1.7.26.22, not Game Pass. Renderer holds the D3D HAL at +0x60;
// HAL vtable +0x290 binds and clears Scaleform's render target (0x3280E50 on Steam).
inline constexpr std::size_t halObject = 0x60;
inline constexpr std::size_t halSetRenderTargetVtableOffset = 0x290;
// Calls whose return address lies in the first 0x200 bytes of that function
// are its clears and binds. Scaleform's draws return from within 0x20000
// bytes of it.
inline constexpr std::uintptr_t halSetRenderTargetLength = 0x200;
inline constexpr std::uintptr_t halDrawCodeRange = 0x20000;
}

namespace camera {
inline constexpr std::size_t sceneCamera = 0x2a8;
inline constexpr std::size_t records = 0x1a0;
inline constexpr std::size_t recordCount = 0x1b0;
inline constexpr std::size_t recordStride = 0x250;
inline constexpr std::size_t recordCamera = 0x238;
inline constexpr std::size_t recordMatchFlag1 = 0x240;
inline constexpr std::size_t recordMatchFlag2 = 0x241;
inline constexpr std::size_t view = 0x50;
inline constexpr std::size_t projection = 0x90;
inline constexpr std::size_t viewProjection = 0x110;
inline constexpr std::size_t position = 0x210;
inline constexpr std::size_t frustum = 0x170;
inline constexpr std::size_t orthographic = 0x188;
inline constexpr std::size_t jitterEnabled = 0xed;
inline constexpr std::size_t clipJitter = 4;
}

}
