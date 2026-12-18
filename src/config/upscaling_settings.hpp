#pragma once

#include <cstdint>

namespace fallout76::dlssFrameGen {

// The Frame Generation presenter that the renderer creates at startup.
enum class UpscalerBackend : std::uint32_t {
    off,
    nvidia,
    fsr,
};

// The vendor technology the user picks. Upscaling always uses it; Frame
// Generation uses it unless a separate Frame Generation provider is set.
enum class UpscalingProvider : std::uint32_t {
    dlss,
    fsr,
    xess,
};

enum class NvidiaReflexMode : std::uint32_t {
    off,
    on,
    onWithBoost,
};

// `dlaa` is native-resolution anti-aliasing for every provider (DLAA, FSR
// Native AA, XeSS AA).
enum class SuperResolutionMode : std::uint32_t {
    off,
    dlaa,
    quality,
    balanced,
    performance,
    supersample,
};

// [FrameGeneration] OutputCap. `automatic` keeps outputs below the refresh rate
// while presents wait for vertical blanks; `fixed` caps them at
// frameOutputCapFps.
enum class FrameOutputCap : std::uint32_t {
    automatic,
    off,
    fixed,
};

// DLSS 5 neural rendering (nvngx_dlssnr feature 18), runs before DLSS SR. Style picks
// one of three looks; the four strengths apply every frame.
struct NeuralRenderingSettings final {
    bool enabled = false;
    std::uint32_t style = 0;
    float intensity = 1.0f;
    float localTone = 1.0f;
    float localStructure = 1.0f;
    float skinStructure = -1.0f;
};

struct UpscalingSettings final {
    UpscalingProvider provider = UpscalingProvider::dlss;
    SuperResolutionMode superResolution = SuperResolutionMode::off;
    std::uint32_t dlssPreset = 0;
    float sharpness = 0.0f;
    NeuralRenderingSettings neural;
    bool frameGenerationEnabled = false;
    // True when [FrameGeneration] Provider names a provider other than
    // [Upscaling] Provider. frameGenerationProvider is the one in effect.
    bool frameGenerationProviderOverridden = false;
    UpscalingProvider frameGenerationProvider = UpscalingProvider::dlss;
    // frameGenerationEnabled ? backend of frameGenerationProvider : off.
    UpscalerBackend frameGenerationBackend = UpscalerBackend::off;
    std::uint32_t frameMultiplier = 2;
    bool frameGenerationPacingTrace = false;
    FrameOutputCap frameOutputCap = FrameOutputCap::automatic;
    // Outputs per second when frameOutputCap is fixed, 30 to 1000.
    std::uint32_t frameOutputCapFps = 0;
    NvidiaReflexMode reflex = NvidiaReflexMode::off;
    bool recomposeUserInterface = true;
    // NVIDIA Frame Generation preset: 0 = game/driver default, 1 = A, 2 = B, 3 = C.
    std::uint32_t frameGenerationPreset = 0;
    bool streamlineLogToFile = false;
};

namespace upscaling {

[[nodiscard]] UpscalingSettings settings() noexcept;
// Writes Fallout76_DLSSFrameGen.ini once no setting changed for half a second.
// Called from the game swap chain's Present.
void saveIfDue() noexcept;
void setProvider(UpscalingProvider provider) noexcept;
void setSuperResolutionMode(SuperResolutionMode mode) noexcept;
void setDlssPreset(std::uint32_t preset) noexcept;
void setSharpness(float sharpness) noexcept;
// Values are clamped: style 0-2, intensity, tone and structure 0-2, skin -1 to 1.
void setNeuralRendering(const NeuralRenderingSettings& neural) noexcept;
// Selecting the upscaling provider clears the override.
void setFrameGenerationProvider(UpscalingProvider provider) noexcept;
// Maps nvidia to DLSS and fsr to FSR; off disables Frame Generation.
void setFrameGenerationBackend(UpscalerBackend backend) noexcept;
void setFrameGenerationEnabled(bool enabled) noexcept;
void setFrameMultiplier(std::uint32_t multiplier) noexcept;
void setReflex(NvidiaReflexMode mode) noexcept;
void setUiRecomposition(bool enabled) noexcept;
void setFrameGenerationPreset(std::uint32_t preset) noexcept;
[[nodiscard]] UpscalerBackend sessionBackend() noexcept;
void setSessionBackend(UpscalerBackend backend) noexcept;
[[nodiscard]] UpscalerBackend startupBackend() noexcept;
void setStartupBackend(UpscalerBackend backend) noexcept;
[[nodiscard]] const char* backendName(UpscalerBackend backend) noexcept;
[[nodiscard]] const char* providerName(UpscalingProvider provider) noexcept;
[[nodiscard]] const char* superResolutionModeName(SuperResolutionMode mode) noexcept;
// The mode as the provider names it, e.g. "DLAA" or "Native AA".
[[nodiscard]] const char* superResolutionModeName(
    SuperResolutionMode mode, UpscalingProvider provider) noexcept;
[[nodiscard]] constexpr UpscalerBackend frameGenerationBackendFor(UpscalingProvider provider) noexcept
{
    return provider == UpscalingProvider::dlss ? UpscalerBackend::nvidia
        : provider == UpscalingProvider::fsr ? UpscalerBackend::fsr
        : UpscalerBackend::off;
}
[[nodiscard]] constexpr bool isUpscalingMode(SuperResolutionMode mode) noexcept
{
    return mode == SuperResolutionMode::quality || mode == SuperResolutionMode::balanced ||
        mode == SuperResolutionMode::performance;
}
[[nodiscard]] constexpr bool isNvidiaBackend(UpscalerBackend backend) noexcept
{
    return backend == UpscalerBackend::nvidia;
}
// DLSS Frame Generation runs only with Reflex on, so the Reflex choice is
// fixed while it is enabled.
[[nodiscard]] constexpr bool isReflexLocked(const UpscalingSettings& settings) noexcept
{
    return settings.frameGenerationEnabled &&
        frameGenerationBackendFor(settings.frameGenerationProvider) == UpscalerBackend::nvidia;
}
// The Reflex mode in effect: Off becomes On while Reflex is locked.
[[nodiscard]] constexpr NvidiaReflexMode effectiveReflexMode(const UpscalingSettings& settings) noexcept
{
    return isReflexLocked(settings) && settings.reflex == NvidiaReflexMode::off
        ? NvidiaReflexMode::on : settings.reflex;
}

}
}
