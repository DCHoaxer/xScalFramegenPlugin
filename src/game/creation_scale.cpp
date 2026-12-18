#include "game/creation_scale.hpp"

#include "config/offsets.hpp"
#include "platform/diagnostics.hpp"
#include "rendering/d3d11_context_hooks.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <unordered_map>

#include <wrl/client.h>

namespace fallout76::dlssFrameGen::creationScale {
namespace {

enum class State : std::uint32_t {
    idle,
    armed,
    applied,
    failed,
};

// Renderer::Init, ResizeSwapchain and a third rebuild path (0x30BD4D0 on Steam)
// call the setup function through this data pointer, written once at app init.
// can't patch .text, so the pointer gets swapped instead.
using TargetSetup = void (*)();
// both loads sit at this offset in the setup function (Steam and Game Pass
// 1.7.26.22, 1.7.27.11); they read engine height and width, so it gives the globals too.
constexpr std::size_t siteOffset = 0x29;
constexpr std::size_t siteLength = 19;

std::atomic<State> state{State::idle};
// The mode the next run of the setup function creates its targets for.
std::atomic<SuperResolutionMode> requestedMode{SuperResolutionMode::off};
TargetSetup originalSetup = nullptr;
// UI renderer caches a Scaleform target per engine color target and only refills
// empty slots. a rebuild leaves it holding released ones (HUD vanished), so call
// the engine's drop function (0x3267CA0 on Steam); the next UI frame refills.
using ReleaseUiTargets = void (*)(void* uiRenderer);
ReleaseUiTargets releaseUiTargets = nullptr;
const std::byte* const* uiManagerPointer = nullptr;
std::byte* registry = nullptr;
std::byte* renderer = nullptr;
volatile std::uint32_t* widthGlobal = nullptr;
volatile std::uint32_t* heightGlobal = nullptr;
Applied result;
// Set when this plugin wrote the engine's pending-resize fields; cleared by
// the next run of the setup function. Render thread only.
bool resizeRequested = false;

struct ScaledEntry final {
    std::uint32_t originalWidth = 0;
    std::uint32_t originalHeight = 0;
    // Zero when the last run did not scale the entry.
    std::uint32_t writtenWidth = 0;
    std::uint32_t writtenHeight = 0;
};
// entries the last run scaled, indexed like the registry. entries the setup function
// doesn't re-register keep the scaled size, so put the original back first or it
// scales twice.
std::array<ScaledEntry, offsets::targetRegistry::colorCount> scaledEntries{};
// entries that qualified when Renderer::Init ran setup; later runs scale only these.
// UI entries registered after startup aren't re-registered, scaling them broke the HUD.
std::array<bool, offsets::targetRegistry::colorCount> startupEntries{};
bool startupEntriesRecorded = false;

const std::byte* ripTarget(const std::byte* instruction, std::size_t length) noexcept
{
    std::int32_t displacement = 0;
    std::memcpy(&displacement, instruction + length - 4, sizeof(displacement));
    return instruction + length + displacement;
}

// True when [address, address + size) lies inside the game image.
bool isInImage(const std::byte* image, const std::byte* address, std::size_t size) noexcept
{
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    const std::size_t imageSize = nt->OptionalHeader.SizeOfImage;
    return address >= image && size <= imageSize &&
        static_cast<std::size_t>(address - image) <= imageSize - size;
}

bool matches(const std::byte* bytes, std::initializer_list<int> expected) noexcept
{
    std::size_t index = 0;
    for (const int value : expected) {
        if (bytes[index++] != static_cast<std::byte>(value))
            return false;
    }
    return true;
}

std::uint32_t* entryWidth(std::size_t index) noexcept
{
    return reinterpret_cast<std::uint32_t*>(
        registry + index * offsets::targetRegistry::colorStride + offsets::targetRegistry::colorWidth);
}

std::uint32_t* entryHeight(std::size_t index) noexcept
{
    return reinterpret_cast<std::uint32_t*>(
        registry + index * offsets::targetRegistry::colorStride + offsets::targetRegistry::colorHeight);
}

// Puts back the size each entry had before the last run scaled it. Skips an
// entry that something else rewrote since then; its new size is current.
void restoreScaledEntries() noexcept
{
    for (std::size_t index = 0; index < offsets::targetRegistry::colorCount; ++index) {
        ScaledEntry& entry = scaledEntries[index];
        if (entry.writtenWidth == 0)
            continue;
        if (*entryWidth(index) == entry.writtenWidth && *entryHeight(index) == entry.writtenHeight) {
            *entryWidth(index) = entry.originalWidth;
            *entryHeight(index) = entry.originalHeight;
        }
        entry = {};
    }
}

// Interface3D color targets (PA HUD, Pip-Boy, 3D previews; module output 0x39, post
// pass source 0x38). Scaleform lays movies out at native size and setup registers
// them unborn (flag 0), so the native size written after setup is what they get.
constexpr std::array<std::size_t, 4> interfaceTargets{0x38, 0x39, 0x3a, 0x3b};

bool isInterfaceTarget(std::size_t index) noexcept
{
    return std::find(interfaceTargets.begin(), interfaceTargets.end(), index) != interfaceTargets.end();
}

// puts Interface3D entries back to native size after setup. returns count changed.
std::uint32_t restoreInterfaceTargets(std::uint32_t nativeWidth, std::uint32_t nativeHeight,
    std::uint32_t renderWidth, std::uint32_t renderHeight) noexcept
{
    std::uint32_t restored = 0;
    for (const std::size_t index : interfaceTargets) {
        if (*entryWidth(index) != renderWidth || *entryHeight(index) != renderHeight)
            continue;
        *entryWidth(index) = nativeWidth;
        *entryHeight(index) = nativeHeight;
        ++restored;
    }
    return restored;
}

bool qualifies(std::size_t index, std::uint32_t nativeWidth, std::uint32_t nativeHeight) noexcept
{
    const std::uint32_t width = *entryWidth(index);
    const std::uint32_t height = *entryHeight(index);
    const auto scalable = *reinterpret_cast<const std::uint8_t*>(registry +
        index * offsets::targetRegistry::colorStride + offsets::targetRegistry::colorScalable);
    // scale native, half and quarter targets: those whose size
    // divides the native size exactly.
    return width > 0xe && height > 8 && scalable != 0 && width <= nativeWidth &&
        height <= nativeHeight && nativeWidth % width == 0 && nativeHeight % height == 0;
}

void recordStartupEntries(std::uint32_t nativeWidth, std::uint32_t nativeHeight) noexcept
{
    startupEntriesRecorded = true;
    for (std::size_t index = 0; index < offsets::targetRegistry::colorCount; ++index)
        startupEntries[index] = qualifies(index, nativeWidth, nativeHeight);
}

// Returns the number of entries scaled.
std::uint32_t scaleEntries(std::uint32_t nativeWidth, std::uint32_t nativeHeight,
    std::uint32_t numerator, std::uint32_t denominator) noexcept
{
    std::uint32_t scaled = 0;
    for (std::size_t index = 0; index < offsets::targetRegistry::colorCount; ++index) {
        if (!startupEntries[index] || isInterfaceTarget(index) || !qualifies(index, nativeWidth, nativeHeight))
            continue;
        std::uint32_t* width = entryWidth(index);
        std::uint32_t* height = entryHeight(index);
        ScaledEntry& entry = scaledEntries[index];
        entry.originalWidth = *width;
        entry.originalHeight = *height;
        *width = scale(*width, numerator, denominator);
        *height = scale(*height, numerator, denominator);
        entry.writtenWidth = *width;
        entry.writtenHeight = *height;
        ++scaled;
    }
    return scaled;
}

// runs inside ResizeSwapchain after the new targets exist; the UI frame is done
// by then, same spot the engine calls it after its own UI.
void releaseCachedUiTargets() noexcept
{
    if (releaseUiTargets == nullptr)
        return;
    const std::byte* manager = *uiManagerPointer;
    if (manager == nullptr)
        return;
    void* uiRenderer = *reinterpret_cast<void* const*>(manager + offsets::scaleformManager::uiRenderer);
    if (uiRenderer != nullptr)
        releaseUiTargets(uiRenderer);
}

// replaces the target setup function. it reads the width/height globals as base
// size for native/half/quarter targets (and mip count), callees don't. writing render
// size there for the call makes the targets render-sized; native goes back after.
void setUpTargets() noexcept
{
    const std::uint32_t nativeWidth = *widthGlobal;
    const std::uint32_t nativeHeight = *heightGlobal;
    resizeRequested = false;
    const SuperResolutionMode mode = requestedMode.load(std::memory_order_acquire);
    std::uint32_t numerator = 0;
    std::uint32_t denominator = 0;
    const bool reduced = ratio(mode, numerator, denominator) && nativeWidth != 0 && nativeHeight != 0;
    restoreScaledEntries();
    if (!startupEntriesRecorded && nativeWidth != 0 && nativeHeight != 0)
        recordStartupEntries(nativeWidth, nativeHeight);
    if (!reduced) {
        originalSetup();
        releaseCachedUiTargets();
        result = {SuperResolutionMode::off, nativeWidth, nativeHeight, nativeWidth, nativeHeight};
        state.store(State::applied, std::memory_order_release);
        diagnostics::writeFormat(L"Creation scale: targets created at native %ux%u", nativeWidth, nativeHeight);
        return;
    }

    const std::uint32_t scaled = scaleEntries(nativeWidth, nativeHeight, numerator, denominator);
    const std::uint32_t renderWidth = scale(nativeWidth, numerator, denominator);
    const std::uint32_t renderHeight = scale(nativeHeight, numerator, denominator);
    *widthGlobal = renderWidth;
    *heightGlobal = renderHeight;
    originalSetup();
    *widthGlobal = nativeWidth;
    *heightGlobal = nativeHeight;
    const std::uint32_t interfaceRestored =
        restoreInterfaceTargets(nativeWidth, nativeHeight, renderWidth, renderHeight);
    releaseCachedUiTargets();
    for (std::size_t index = 0; index < offsets::targetRegistry::colorCount; ++index) {
        const ScaledEntry& entry = scaledEntries[index];
        if (entry.writtenWidth != 0 && *entryWidth(index) == entry.writtenWidth &&
            *entryHeight(index) == entry.writtenHeight)
            diagnostics::writeFormat(L"Creation scale: registry entry %zu kept %ux%u (native %ux%u) after setup",
                index, entry.writtenWidth, entry.writtenHeight, entry.originalWidth, entry.originalHeight);
    }
    result = {mode, nativeWidth, nativeHeight, renderWidth, renderHeight};
    state.store(State::applied, std::memory_order_release);
    diagnostics::writeFormat(L"Creation scale: %hs render=%ux%u native=%ux%u, %u registry targets scaled, "
        L"%u Interface3D targets kept native",
        upscaling::superResolutionModeName(mode), renderWidth, renderHeight, nativeWidth, nativeHeight,
        scaled, interfaceRestored);
}

// bias added to material samplers; 0 = off. render thread only (PSSetSamplers hook reads it).
float textureMipBias = 0.0f;

struct SamplerVariant final {
    // holding the game's sampler stops its address being reused while it's a key.
    Microsoft::WRL::ComPtr<ID3D11SamplerState> original;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> biased;
    float bias = 0.0f;
    bool material = false;
};
std::unordered_map<ID3D11SamplerState*, SamplerVariant> samplerVariants;
// previous full map. a PSSetSamplers call may still hold samplers from it, so only destroy it when the next full map replaces it.
std::unordered_map<ID3D11SamplerState*, SamplerVariant> retiredSamplerVariants;
// a few dozen material samplers is normal; past this the game is making them constantly,
// so clear (releases the game's samplers) and rebuild from binds.
constexpr std::size_t maxSamplerVariants = 512;

// only material samplers get biased: anisotropic, wrap U/V, with mips (MinLOD <= 0 < 1 < MaxLOD).
bool isMaterialSampler(const D3D11_SAMPLER_DESC& description) noexcept
{
    return description.Filter == D3D11_FILTER_ANISOTROPIC &&
        description.AddressU == D3D11_TEXTURE_ADDRESS_WRAP &&
        description.AddressV == D3D11_TEXTURE_ADDRESS_WRAP &&
        description.MaxLOD > 1.0f && description.MinLOD <= 0.0f &&
        std::fabs(description.MipLODBias) <= 15.0f;
}

// samplers are created at startup, so bias on bind: swap in a biased copy.
ID3D11SamplerState* biasedSampler(ID3D11SamplerState* sampler) noexcept
{
    const float bias = textureMipBias;
    if (bias == 0.0f)
        return sampler;
    try {
        if (samplerVariants.size() >= maxSamplerVariants && samplerVariants.find(sampler) == samplerVariants.end()) {
            retiredSamplerVariants = std::move(samplerVariants);
            samplerVariants.clear();
        }
        auto [entry, inserted] = samplerVariants.try_emplace(sampler);
        SamplerVariant& variant = entry->second;
        D3D11_SAMPLER_DESC description{};
        if (inserted) {
            variant.original = sampler;
            sampler->GetDesc(&description);
            variant.material = isMaterialSampler(description);
        }
        if (!variant.material)
            return sampler;
        if (variant.biased == nullptr || variant.bias != bias) {
            sampler->GetDesc(&description);
            description.MipLODBias = (std::max)(description.MipLODBias + bias, -16.0f);
            Microsoft::WRL::ComPtr<ID3D11Device> device;
            sampler->GetDevice(&device);
            variant.biased.Reset();
            if (FAILED(device->CreateSamplerState(&description, &variant.biased))) {
                variant.material = false;
                return sampler;
            }
            variant.bias = bias;
        }
        return variant.biased.Get();
    } catch (...) {
        return sampler;
    }
}

HRESULT fail(HRESULT error, const wchar_t* reason) noexcept
{
    state.store(State::failed, std::memory_order_release);
    diagnostics::writeFormat(L"Creation scale: %s; Quality, Balanced and Performance stay off", reason);
    return error;
}

}

bool ratio(SuperResolutionMode mode, std::uint32_t& numerator, std::uint32_t& denominator) noexcept
{
    switch (mode) {
    case SuperResolutionMode::quality: numerator = 2; denominator = 3; return true;
    case SuperResolutionMode::balanced: numerator = 58; denominator = 100; return true;
    case SuperResolutionMode::performance: numerator = 1; denominator = 2; return true;
    default: numerator = 0; denominator = 0; return false;
    }
}

std::uint32_t scale(std::uint32_t value, std::uint32_t numerator, std::uint32_t denominator) noexcept
{
    if (denominator == 0)
        return value;
    const std::uint64_t scaled =
        (static_cast<std::uint64_t>(value) * numerator + denominator / 2) / denominator;
    return scaled == 0 ? 1 : static_cast<std::uint32_t>(scaled);
}

HRESULT install(SuperResolutionMode mode) noexcept
{
    State expected = State::idle;
    if (!state.compare_exchange_strong(expected, State::armed, std::memory_order_acq_rel))
        return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
    auto* image = reinterpret_cast<std::byte*>(GetModuleHandleW(nullptr));
    const auto& addresses = offsets::selected().creationScale;
    registry = image + addresses.targetRegistry;
    renderer = addresses.renderer != 0 ? image + addresses.renderer : nullptr;
    auto** setupPointer = reinterpret_cast<void**>(image + addresses.setupPointer);
    const auto* setup = static_cast<const std::byte*>(*setupPointer);
    const std::byte* site = setup + siteOffset;
    if (!isInImage(image, setup, siteOffset + siteLength) || !matches(site, {0x44, 0x8B, 0x25}) ||
        !matches(site + 7, {0x4C, 0x8D, 0x44, 0x24, 0x20}) || !matches(site + 12, {0x44, 0x8B, 0x3D}))
        return fail(E_UNEXPECTED, L"the target setup pointer does not hold the expected setup function");
    const std::byte* height = ripTarget(site, 7);
    const std::byte* width = ripTarget(site + 12, 7);
    if (!isInImage(image, height, sizeof(std::uint32_t)) || !isInImage(image, width, sizeof(std::uint32_t)))
        return fail(E_UNEXPECTED, L"the setup function's size loads do not point into the game image");
    widthGlobal = reinterpret_cast<volatile std::uint32_t*>(const_cast<std::byte*>(width));
    heightGlobal = reinterpret_cast<volatile std::uint32_t*>(const_cast<std::byte*>(height));

    // release function checks the UI renderer init byte at +0x3E8, then calls HAL
    // SetRenderTarget(null) through [+0x60].
    if (addresses.uiManagerPointer != 0 && addresses.releaseUiTargets != 0 &&
        matches(image + addresses.releaseUiTargets, {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x80, 0xB9,
            0xE8, 0x03, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xD9, 0x74, 0x55, 0x48, 0x8B, 0x49, 0x60})) {
        uiManagerPointer = reinterpret_cast<const std::byte* const*>(image + addresses.uiManagerPointer);
        releaseUiTargets = reinterpret_cast<ReleaseUiTargets>(image + addresses.releaseUiTargets);
    } else if (addresses.releaseUiTargets != 0) {
        diagnostics::write(L"Creation scale: the UI target release function does not match");
    }
    originalSetup = reinterpret_cast<TargetSetup>(*setupPointer);
    const SuperResolutionMode startupMode =
        upscaling::isUpscalingMode(mode) ? mode : SuperResolutionMode::off;
    requestedMode.store(startupMode, std::memory_order_release);
    InterlockedExchangePointer(setupPointer, reinterpret_cast<void*>(&setUpTargets));
    diagnostics::writeFormat(L"Creation scale: installed for %hs before target creation; live mode changes %s",
        upscaling::superResolutionModeName(startupMode),
        renderer != nullptr && releaseUiTargets != nullptr ? L"on" : L"off");
    return S_OK;
}

bool canRecreateTargets() noexcept
{
    const State current = state.load(std::memory_order_acquire);
    return renderer != nullptr && releaseUiTargets != nullptr &&
        (current == State::armed || current == State::applied);
}

void requestTargetsForMode(SuperResolutionMode mode, const IDXGISwapChain* gameSwapChain) noexcept
{
    if (state.load(std::memory_order_acquire) != State::applied)
        return;
    const SuperResolutionMode targetMode = upscaling::isUpscalingMode(mode) ? mode : SuperResolutionMode::off;
    // a window resize also runs setup, so it picks up the new mode without the renderer address.
    requestedMode.store(targetMode, std::memory_order_release);
    if (renderer == nullptr || releaseUiTargets == nullptr || resizeRequested ||
        targetMode == result.mode)
        return;
    // engine keeps its swap chain at renderer+0x78. anything else means wrong
    // address or layout for this build; stop writing.
    if (*reinterpret_cast<void* const*>(renderer + offsets::renderer::swapChain) != gameSwapChain) {
        diagnostics::write(L"Creation scale: renderer+0x78 is not the game swap chain; live mode changes off");
        renderer = nullptr;
        return;
    }
    auto* pending = reinterpret_cast<volatile std::uint8_t*>(renderer + offsets::renderer::resizePending);
    if (*pending != 0)
        return;
    auto* windowWidth = reinterpret_cast<volatile std::uint32_t*>(renderer + offsets::renderer::windowWidth);
    auto* windowHeight = reinterpret_cast<volatile std::uint32_t*>(renderer + offsets::renderer::windowHeight);
    const std::uint32_t width = *windowWidth;
    const std::uint32_t height = *windowHeight;
    // Present copies pending size into windowWidth/Height after ResizeSwapchain, so it
    // must be current. zeroing windowWidth defeats the unchanged-size early return;
    // ResizeSwapchain writes the client width back itself.
    *reinterpret_cast<volatile std::uint32_t*>(renderer + offsets::renderer::pendingWidth) = width;
    *reinterpret_cast<volatile std::uint32_t*>(renderer + offsets::renderer::pendingHeight) = height;
    *windowWidth = 0;
    *pending = 1;
    resizeRequested = true;
    diagnostics::writeFormat(L"Creation scale: requested a target rebuild for %hs at %ux%u",
        upscaling::superResolutionModeName(targetMode), width, height);
}

bool applied(Applied& value) noexcept
{
    if (state.load(std::memory_order_acquire) != State::applied)
        return false;
    value = result;
    return true;
}

void updateTextureMipBias() noexcept
{
    float bias = 0.0f;
    std::uint32_t numerator = 0;
    std::uint32_t denominator = 0;
    if (state.load(std::memory_order_acquire) == State::applied &&
        ratio(result.mode, numerator, denominator)) {
        bias = std::log2(static_cast<float>(numerator) / static_cast<float>(denominator));
        // keep the bias only inside [-1, 0)
        if (!(bias < 0.0f && bias >= -1.0f))
            bias = 0.0f;
    }
    if (bias == textureMipBias)
        return;
    textureMipBias = bias;
    // variants for the old bias get replaced on next bind; clearing now frees them.
    samplerVariants.clear();
    retiredSamplerVariants.clear();
    // biasedSampler returns its input at bias 0, so PSSetSamplers skips the substitution loop.
    d3d11ContextHooks::setSamplerSubstitution(bias != 0.0f ? &biasedSampler : nullptr);
    diagnostics::writeFormat(L"Creation scale: texture mip bias %.3f for material samplers", bias);
}

}
