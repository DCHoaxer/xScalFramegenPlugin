#include "xscal/plugin_api.h"
#include "xscal/xscal.hpp"
#include "plugin_log.hpp"
#include "config/menu_options.hpp"
#include "config/offsets.hpp"
#include "game/creation_scale.hpp"
#include "platform/diagnostics.hpp"
#include "platform/module.hpp"
#include "translation/presenter_runtime.hpp"
#include "translation/game_swap_chain.hpp"
#include "config/upscaling_settings.hpp"
#include "fsr/fsr_runtime.hpp"
#include "streamline/streamline_runtime.hpp"
#include "streamline/rtx40_mfg.hpp"
#include "streamline/taa_streamline_pass.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace {


constexpr uint32_t kUpscalerDlss = 1u;
constexpr uint32_t kUpscalerFsr = 2u;
constexpr uint32_t kStateDlssFrameGeneration = 1u;
constexpr uint32_t kStateFsrFrameGeneration = 2u;
constexpr uint32_t kStateReflex = 4u;

enum class FrameGenerationProvider : uint32_t {
    off,
    dlss,
    fsr,
};

void writeHostLog(const XScalHost& host, const char* message) noexcept
{
    try {
        host.log(host.context, message);
    } catch (...) {
        // ABI forbids exceptions, swallow anything the logger throws
    }
}

uint32_t __cdecl availableUpscalers() noexcept
{
    using namespace fallout76::dlssFrameGen;
    const auto support = StreamlineRuntime::instance().featureSupport();
    uint32_t available = support.frameGeneration
        ? kUpscalerDlss : 0;
    if (FsrRuntime::instance().supportsFg())
        available |= kUpscalerFsr;
    return available;
}

int32_t __cdecl setDlssFrameGeneration(int32_t enabled) noexcept
{
    using namespace fallout76::dlssFrameGen;
    if (enabled) {
        if (!upscaling::isNvidiaBackend(upscaling::sessionBackend())) {
            upscaling::setFrameGenerationBackend(UpscalerBackend::nvidia);
            upscaling::setFrameGenerationEnabled(true);
            diagnostics::write(
                L"NVIDIA Frame Generation will start after the renderer restarts");
            return 1;
        }
        const auto support = StreamlineRuntime::instance().featureSupport();
        if (!support.frameGeneration || !support.reflex || !support.pcl)
            return 0;
        frameGeneration::setEnabled(true);
        if (!frameGeneration::enabled())
            return 0;
        upscaling::setFrameGenerationBackend(upscaling::sessionBackend());
        upscaling::setFrameGenerationEnabled(true);
    } else {
        if (upscaling::isNvidiaBackend(upscaling::sessionBackend()))
            frameGeneration::setEnabled(false);
        if (upscaling::settings().frameGenerationProvider == UpscalingProvider::dlss)
            upscaling::setFrameGenerationEnabled(false);
    }
    return 1;
}

int32_t __cdecl setFsrFrameGeneration(int32_t enabled) noexcept
{
    using namespace fallout76::dlssFrameGen;
    if (enabled) {
        if (upscaling::sessionBackend() != UpscalerBackend::fsr) {
            upscaling::setFrameGenerationBackend(UpscalerBackend::fsr);
            upscaling::setFrameGenerationEnabled(true);
            diagnostics::write(
                L"FSR Frame Generation will start after the renderer restarts");
            return 1;
        }
        if (!FsrRuntime::instance().supportsFg() || !FsrRuntime::instance().hasSwapChain()) {
            return 0;
        }
        frameGeneration::setEnabled(true);
        if (!frameGeneration::enabled())
            return 0;
        upscaling::setFrameGenerationBackend(UpscalerBackend::fsr);
        upscaling::setFrameGenerationEnabled(true);
    } else {
        if (upscaling::sessionBackend() == UpscalerBackend::fsr)
            frameGeneration::setEnabled(false);
        if (upscaling::settings().frameGenerationProvider == UpscalingProvider::fsr)
            upscaling::setFrameGenerationEnabled(false);
    }
    return 1;
}

int32_t __cdecl setReflex(int32_t enabled) noexcept
{
    using namespace fallout76::dlssFrameGen;
    if (enabled) {
        const auto support = StreamlineRuntime::instance().featureSupport();
        if (!StreamlineRuntime::instance().active() || !support.reflex || !support.pcl)
            return 0;
        upscaling::setReflex(NvidiaReflexMode::on);
    } else {
        if (upscaling::isReflexLocked(upscaling::settings()))
            return 0;
        upscaling::setReflex(NvidiaReflexMode::off);
    }
    return 1;
}

uint32_t __cdecl upscalerState() noexcept
{
    using namespace fallout76::dlssFrameGen;
    uint32_t state = 0;
    if (frameGeneration::enabled()) {
        const UpscalerBackend backend = upscaling::sessionBackend();
        if (upscaling::isNvidiaBackend(backend))
            state |= kStateDlssFrameGeneration;
        else if (backend == UpscalerBackend::fsr)
            state |= kStateFsrFrameGeneration;
    }
    if (reflex::status().enabled)
        state |= kStateReflex;
    return state;
}

int32_t __cdecl setFrameGenerationProvider(FrameGenerationProvider provider) noexcept
{
    using namespace fallout76::dlssFrameGen;
    UpscalerBackend backend{};
    switch (provider) {
        case FrameGenerationProvider::off:
            backend = UpscalerBackend::off;
            break;
        case FrameGenerationProvider::dlss:
            backend = UpscalerBackend::nvidia;
            break;
        case FrameGenerationProvider::fsr:
            backend = UpscalerBackend::fsr;
            break;
        default:
            return 0;
    }
    // picking a provider doesn't turn FG on
    upscaling::setFrameGenerationBackend(backend);
    if (backend == UpscalerBackend::off)
        frameGeneration::setEnabled(false);
    return 1;
}

void setBooleanResult(XScalScaleformValue* result, bool value) noexcept
{
    *result = {};
    result->type = XSCAL_SCALEFORM_VALUE_BOOLEAN;
    result->value.booleanValue = value ? 1 : 0;
}

template <int32_t (__cdecl *SetEnabled)(int32_t), bool Enabled>
int32_t __cdecl setEnabledCallback(
    const XScalScaleformValue*,
    uint32_t argumentCount,
    XScalScaleformValue* result) noexcept
{
    if (argumentCount != 0 || result == nullptr)
        return 0;
    setBooleanResult(result, SetEnabled(Enabled ? 1 : 0) != 0);
    return 1;
}

int32_t __cdecl availableUpscalersCallback(
    const XScalScaleformValue*,
    uint32_t argumentCount,
    XScalScaleformValue* result) noexcept
{
    if (argumentCount != 0 || result == nullptr)
        return 0;
    constexpr std::array<std::string_view, 4> payloads{
        R"({"DLSS":false,"FSR":false})",
        R"({"DLSS":true,"FSR":false})",
        R"({"DLSS":false,"FSR":true})",
        R"({"DLSS":true,"FSR":true})",
    };
    const std::string_view payload = payloads[availableUpscalers() & 3u];
    *result = {};
    result->type = XSCAL_SCALEFORM_VALUE_STRING;
    result->stringLength = static_cast<uint32_t>(payload.size());
    result->value.stringValue = payload.data();
    return 1;
}

int32_t __cdecl upscalerStateCallback(
    const XScalScaleformValue*,
    uint32_t argumentCount,
    XScalScaleformValue* result) noexcept
{
    if (argumentCount != 0 || result == nullptr)
        return 0;
    constexpr std::array<std::string_view, 8> payloads{
        R"({"DLSS":false,"FSR":false,"Reflex":false})",
        R"({"DLSS":true,"FSR":false,"Reflex":false})",
        R"({"DLSS":false,"FSR":true,"Reflex":false})",
        R"({"DLSS":true,"FSR":true,"Reflex":false})",
        R"({"DLSS":false,"FSR":false,"Reflex":true})",
        R"({"DLSS":true,"FSR":false,"Reflex":true})",
        R"({"DLSS":false,"FSR":true,"Reflex":true})",
        R"({"DLSS":true,"FSR":true,"Reflex":true})",
    };
    const std::string_view payload = payloads[upscalerState() & 7u];
    *result = {};
    result->type = XSCAL_SCALEFORM_VALUE_STRING;
    result->stringLength = static_cast<uint32_t>(payload.size());
    result->value.stringValue = payload.data();
    return 1;
}

int32_t __cdecl setFrameGenerationProviderCallback(
    const XScalScaleformValue* arguments,
    uint32_t argumentCount,
    XScalScaleformValue* result) noexcept
{
    if (arguments == nullptr || argumentCount != 1 || result == nullptr)
        return 0;
    bool accepted = false;
    if (arguments[0].type == XSCAL_SCALEFORM_VALUE_STRING &&
        arguments[0].value.stringValue != nullptr) {
        const std::string_view provider{
            arguments[0].value.stringValue,
            arguments[0].stringLength};
        if (provider == "DLSS")
            accepted = setFrameGenerationProvider(FrameGenerationProvider::dlss) != 0;
        else if (provider == "FSR")
            accepted = setFrameGenerationProvider(FrameGenerationProvider::fsr) != 0;
        else if (provider == "Off")
            accepted = setFrameGenerationProvider(FrameGenerationProvider::off) != 0;
    }
    setBooleanResult(result, accepted);
    return 1;
}

constexpr XScalScaleformCallback scaleformCallbacks[]{
    {"Engine.AvailableUpscalers", &availableUpscalersCallback},
    {"Engine.DisableDLSSFrameGen", &setEnabledCallback<&setDlssFrameGeneration, false>},
    {"Engine.DisableFSRFrameGen", &setEnabledCallback<&setFsrFrameGeneration, false>},
    {"Engine.DisableReflex", &setEnabledCallback<&setReflex, false>},
    {"Engine.EnableDLSSFrameGen", &setEnabledCallback<&setDlssFrameGeneration, true>},
    {"Engine.EnableFSRFrameGen", &setEnabledCallback<&setFsrFrameGeneration, true>},
    {"Engine.EnableReflex", &setEnabledCallback<&setReflex, true>},
    {"Engine.GetUpscalerState", &upscalerStateCallback},
    {"Engine.SetFramegenProvider", &setFrameGenerationProviderCallback},
};

int32_t __cdecl load(const XScalHost* host) noexcept
{
    if (host == nullptr || host->size < sizeof(XScalHost) ||
        host->abiVersion < XSCAL_PLUGIN_ABI_VERSION || host->log == nullptr ||
        host->queryInterface == nullptr)
        return 0;

    const wchar_t* targetName = L"unknown";
    fallout76::dlssFrameGen::offsets::Profile profile{};
    if (host->targetKind == XSCAL_TARGET_STEAM) {
        profile = fallout76::dlssFrameGen::offsets::Profile::steam;
        targetName = L"Steam";
    } else if (host->targetKind == XSCAL_TARGET_GAMEPASS) {
        profile = fallout76::dlssFrameGen::offsets::Profile::gamePass;
        targetName = L"Game Pass";
    } else {
        writeHostLog(*host,
            "FrameGen load rejected: xScal did not provide a supported game profile");
        return 0;
    }
    const auto* const addressLibrary =
        static_cast<const XScalAddressLibraryV1*>(host->queryInterface(
            host->context,
            XSCAL_ADDRESS_LIBRARY_INTERFACE,
            XSCAL_ADDRESS_LIBRARY_API_VERSION));
    if (addressLibrary == nullptr ||
        !fallout76::dlssFrameGen::offsets::load(profile, *addressLibrary)) {
        writeHostLog(*host,
            "FrameGen load rejected: required Address Library IDs are missing");
        return 0;
    }
    fallout76::dlssFrameGen::setHostLog(host);
    fallout76::dlssFrameGen::diagnostics::installCrashLog();
    const fallout76::dlssFrameGen::UpscalingSettings settings = fallout76::dlssFrameGen::upscaling::settings();
    fallout76::dlssFrameGen::diagnostics::writeFormat(
        L"Plugin load: target=%s backend=%hs enabled=%u multiplier=%u reflex=%u",
        targetName,
        fallout76::dlssFrameGen::upscaling::backendName(settings.frameGenerationBackend),
        settings.frameGenerationEnabled ? 1U : 0U,
        settings.frameMultiplier,
        static_cast<std::uint32_t>(settings.reflex));
    // start with FG off too so 3x+ and preset C work once the menu turns it on
    if (fallout76::dlssFrameGen::upscaling::isNvidiaBackend(
            fallout76::dlssFrameGen::upscaling::frameGenerationBackendFor(settings.frameGenerationProvider))) {
        static_cast<void>(fallout76::dlssFrameGen::rtx40Mfg::start(settings.frameMultiplier, settings.frameGenerationPreset));
    }
    const auto* options = static_cast<const XScalPluginOptionsV2*>(host->queryInterface(
        host->context, XSCAL_PLUGIN_OPTIONS_INTERFACE, XSCAL_PLUGIN_OPTIONS_API_VERSION));
    if (options != nullptr && options->size >= sizeof(XScalPluginOptionsV2) &&
        options->version >= 2u && options->setProviderV2(host->context,
            &fallout76::dlssFrameGen::menuOptions::provider()) == 0)
        writeHostLog(*host, "xScal did not accept the options list");
    writeHostLog(*host, "Plugin loaded");
    return 1;
}

HRESULT WINAPI createDevice(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType,
    HMODULE software, UINT flags, const D3D_FEATURE_LEVEL* featureLevels,
    UINT featureLevelCount, UINT sdkVersion, ID3D11Device** device,
    D3D_FEATURE_LEVEL* selectedFeatureLevel, ID3D11DeviceContext** immediateContext) noexcept
{
    const HRESULT result = fallout76::dlssFrameGen::PresenterRuntime::createDevice(
        adapter, driverType, software, flags, featureLevels, featureLevelCount,
        sdkVersion, device, selectedFeatureLevel, immediateContext);
    if (FAILED(result))
        fallout76::dlssFrameGen::diagnostics::writeError(L"Creating the native D3D11 device", result);
    return result;
}

HRESULT WINAPI createDeviceAndSwapChain(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType,
    HMODULE software, UINT flags, const D3D_FEATURE_LEVEL* featureLevels,
    UINT featureLevelCount, UINT sdkVersion, const DXGI_SWAP_CHAIN_DESC* swapChainDesc,
    IDXGISwapChain** swapChain, ID3D11Device** device,
    D3D_FEATURE_LEVEL* selectedFeatureLevel, ID3D11DeviceContext** immediateContext) noexcept
{
    // Renderer::Init calls the target setup fn after this returns, app init already wrote the
    // pointer. installed in every mode so a mode change can rebuild targets at the new size
    static_cast<void>(fallout76::dlssFrameGen::creationScale::install(
        fallout76::dlssFrameGen::upscaling::settings().superResolution));
    const HRESULT result = fallout76::dlssFrameGen::PresenterRuntime::createDeviceAndSwapChain(
        adapter, driverType, software, flags, featureLevels, featureLevelCount,
        sdkVersion, swapChainDesc, swapChain, device, selectedFeatureLevel, immediateContext);
    if (FAILED(result)) {
        fallout76::dlssFrameGen::diagnostics::writeError(
            L"Creating the selected D3D11 renderer and swap chain", result);
    }
    return result;
}

}

// xScal's perf panel shows output fps; generated frames never reach the game's Present
extern "C" XSCAL_PLUGIN_EXPORT uint64_t __cdecl XScalFramegen_OutputFrames() noexcept
{
    return fallout76::dlssFrameGen::outputFramesPresentedCount();
}

extern "C" XSCAL_PLUGIN_EXPORT int32_t __cdecl XScalPlugin_Query(
    uint32_t hostAbiVersion, uint32_t descriptorSize, XScalPlugin* descriptor)
{
    if (hostAbiVersion < XSCAL_PLUGIN_ABI_VERSION ||
        descriptorSize < sizeof(XScalPlugin) || descriptor == nullptr)
        return 0;

    *descriptor = XScalPlugin{
        sizeof(XScalPlugin),
        XSCAL_PLUGIN_ABI_VERSION,
        "fallout76_dlss_frame_gen",
        "FrameGen",
        &load,
        &createDevice,
        &createDeviceAndSwapChain,
        static_cast<uint32_t>(std::size(scaleformCallbacks)),
        scaleformCallbacks,
    };
    return 1;
}
