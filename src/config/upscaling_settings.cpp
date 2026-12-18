#include "config/upscaling_settings.hpp"

#include "platform/module.hpp"
#include "platform/diagnostics.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <utility>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdarg>
#include <cwchar>
#include <mutex>
#include <string>

namespace fallout76::dlssFrameGen::upscaling {
namespace {

std::mutex settingsMutex;
UpscalingSettings requested;
std::atomic<bool> loaded{false};
std::atomic<UpscalerBackend> currentBackend{UpscalerBackend::off};
std::atomic<UpscalerBackend> requestedStartupBackend{UpscalerBackend::off};

constexpr wchar_t upscalingSection[] = L"Upscaling";
constexpr wchar_t frameGenerationSection[] = L"FrameGeneration";
constexpr wchar_t nvidiaSection[] = L"NVIDIA";
constexpr wchar_t neuralSection[] = L"DLSS5";
constexpr wchar_t reshadeSection[] = L"ReShade";
// read once from pre-provider files; the rewritten file drops it.
constexpr wchar_t legacyStreamlineSection[] = L"Streamline";

using Text = std::array<wchar_t, 32>;

struct Key final {
    const wchar_t* section;
    const wchar_t* name;
};

std::wstring configPath()
{
    std::wstring directory = moduleDirectory();
    if (directory.empty())
        return directory;
    std::wstring path = directory + L"\\Fallout76_DLSSFrameGen.ini";
    // as a plugin the DLL ran from Data\XSCAL\Plugins; xScal now extracts it to
    // Data\XSCAL\Framegen. old settings move over once if the new folder has none.
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const std::size_t separator = directory.find_last_of(L'\\');
        if (separator != std::wstring::npos) {
            const std::wstring oldPath = directory.substr(0, separator) +
                L"\\Plugins\\Fallout76_DLSSFrameGen.ini";
            if (MoveFileExW(oldPath.c_str(), path.c_str(), 0))
                diagnostics::write(L"Moved Fallout76_DLSSFrameGen.ini from Data\\XSCAL\\Plugins");
        }
    }
    return path;
}

bool readText(const std::wstring& path, Key key, Text& value) noexcept
{
    constexpr wchar_t missing[] = L"\x01";
    GetPrivateProfileStringW(key.section, key.name, missing, value.data(),
        static_cast<DWORD>(value.size()), path.c_str());
    return value[0] != L'\x01';
}

// Reads the current key, or the key it replaced. Sets `legacy` when only the
// old key exists.
bool readEither(const std::wstring& path, Key current, Key previous, Text& value, bool& legacy) noexcept
{
    if (readText(path, current, value))
        return true;
    if (previous.name != nullptr && readText(path, previous, value)) {
        legacy = true;
        return true;
    }
    return false;
}

// A non-negative decimal number with nothing after it. Anything else
// ("", "-1", "2abc", values above 32 bits) returns `fallback`.
std::uint32_t number(const Text& value, std::uint32_t fallback) noexcept
{
    const wchar_t* begin = value.data();
    while (*begin == L' ' || *begin == L'\t')
        ++begin;
    if (*begin < L'0' || *begin > L'9')
        return fallback;
    wchar_t* end = nullptr;
    errno = 0;
    const unsigned long parsed = std::wcstoul(begin, &end, 10);
    while (*end == L' ' || *end == L'\t')
        ++end;
    if (*end != L'\0' || errno == ERANGE || parsed > UINT32_MAX)
        return fallback;
    return static_cast<std::uint32_t>(parsed);
}

// 0 or 1; any other value returns `fallback`.
bool flag(const Text& value, bool fallback) noexcept
{
    const std::uint32_t parsed = number(value, 2);
    return parsed > 1 ? fallback : parsed == 1;
}

bool parseProvider(const Text& value, UpscalingProvider& provider) noexcept
{
    if (_wcsicmp(value.data(), L"DLSS") == 0 || _wcsicmp(value.data(), L"NVIDIA") == 0)
        provider = UpscalingProvider::dlss;
    else if (_wcsicmp(value.data(), L"FSR") == 0)
        provider = UpscalingProvider::fsr;
    else if (_wcsicmp(value.data(), L"XeSS") == 0)
        provider = UpscalingProvider::xess;
    else
        return false;
    return true;
}

// Auto, Off or 0, or frames per second clamped to 30-1000. Anything else is Auto.
void parseOutputCap(const Text& value, UpscalingSettings& parsed) noexcept
{
    const std::uint32_t fps = number(value, UINT32_MAX);
    if (_wcsicmp(value.data(), L"Off") == 0 || fps == 0) {
        parsed.frameOutputCap = FrameOutputCap::off;
    } else if (fps == UINT32_MAX) {
        parsed.frameOutputCap = FrameOutputCap::automatic;
    } else {
        parsed.frameOutputCap = FrameOutputCap::fixed;
        parsed.frameOutputCapFps = std::clamp(fps, 30U, 1000U);
    }
}

const wchar_t* configValue(UpscalingProvider provider) noexcept
{
    switch (provider) {
    case UpscalingProvider::fsr: return L"FSR";
    case UpscalingProvider::xess: return L"XeSS";
    default: return L"DLSS";
    }
}

const wchar_t* configValue(SuperResolutionMode mode) noexcept
{
    switch (mode) {
    case SuperResolutionMode::dlaa: return L"Native";
    case SuperResolutionMode::quality: return L"Quality";
    case SuperResolutionMode::balanced: return L"Balanced";
    case SuperResolutionMode::performance: return L"Performance";
    case SuperResolutionMode::supersample: return L"Supersample";
    default: return L"Off";
    }
}

SuperResolutionMode parseMode(const Text& value) noexcept
{
    if (_wcsicmp(value.data(), L"DLAA") == 0)
        return SuperResolutionMode::dlaa;
    for (const SuperResolutionMode mode : {SuperResolutionMode::dlaa, SuperResolutionMode::quality,
        SuperResolutionMode::balanced, SuperResolutionMode::performance,
        SuperResolutionMode::supersample}) {
        if (_wcsicmp(value.data(), configValue(mode)) == 0)
            return mode;
    }
    return SuperResolutionMode::off;
}

std::uint32_t dlssPresetOrDefault(std::uint32_t preset) noexcept
{
    return preset == 11 || preset == 12 || preset == 13 ? preset : 0;
}

std::uint32_t frameGenerationPresetOrDefault(std::uint32_t preset) noexcept
{
    return preset <= 3 ? preset : 0;
}

float floatOr(const Text& value, float fallback, float minimum, float maximum) noexcept
{
    wchar_t* end = nullptr;
    const float parsed = std::wcstof(value.data(), &end);
    if (end == value.data() || !std::isfinite(parsed))
        return fallback;
    return std::clamp(parsed, minimum, maximum);
}

NeuralRenderingSettings clamped(NeuralRenderingSettings neural) noexcept
{
    const auto clampFloat = [](float value, float fallback, float minimum, float maximum) {
        return std::isfinite(value) ? std::clamp(value, minimum, maximum) : fallback;
    };
    neural.style = (std::min)(neural.style, 2U);
    neural.intensity = clampFloat(neural.intensity, 1.0f, 0.0f, 2.0f);
    neural.localTone = clampFloat(neural.localTone, 1.0f, 0.0f, 2.0f);
    neural.localStructure = clampFloat(neural.localStructure, 1.0f, 0.0f, 2.0f);
    neural.skinStructure = clampFloat(neural.skinStructure, -1.0f, -1.0f, 1.0f);
    return neural;
}

float sharpnessOrDefault(const Text& value) noexcept
{
    wchar_t* end = nullptr;
    const float sharpness = std::wcstof(value.data(), &end);
    if (end == value.data() || !std::isfinite(sharpness))
        return 0.0f;
    return std::clamp(sharpness, 0.0f, 1.0f);
}

// Recomputes the values that follow from the stored ones.
void derive(UpscalingSettings& settings) noexcept
{
    if (settings.frameGenerationProvider == settings.provider)
        settings.frameGenerationProviderOverridden = false;
    if (!settings.frameGenerationProviderOverridden)
        settings.frameGenerationProvider = settings.provider;
    settings.frameGenerationBackend = settings.frameGenerationEnabled
        ? frameGenerationBackendFor(settings.frameGenerationProvider) : UpscalerBackend::off;
}

void appendLine(std::wstring& text, const wchar_t* format, ...) noexcept
{
    std::array<wchar_t, 128> line{};
    va_list arguments;
    va_start(arguments, format);
    vswprintf_s(line.data(), line.size(), format, arguments);
    va_end(arguments);
    text.append(line.data());
    text.append(L"\n");
}

// one fixed layout: this section order, every key written, old keys dropped.
std::wstring configText(const UpscalingSettings& settings, const Text& reshadeMode)
{
    std::wstring text;
    text.append(LR"(; Fallout76_DLSSFrameGen settings. The Frame Generation section of xScal's
; ~ menu changes them and rewrites this file.

[Upscaling]
; DLSS (NVIDIA RTX), FSR (any GPU; FSR 4 on Radeon RX 7000/9000) or XeSS
; (Intel, or other GPUs with DP4a). Frame Generation uses the same provider
; unless [FrameGeneration] Provider names another one.
)");
    appendLine(text, L"Provider=%s", configValue(settings.provider));
    text.append(LR"(; Off keeps the game's TAA. Native runs at native resolution (DLAA, FSR or
; XeSS Native AA). Quality, Balanced and Performance render the scene smaller
; and upscale it, with a texture mip bias of log2(render size / native size).
; Supersample renders at native resolution, reconstructs at 1.5x in each
; dimension and resolves back with Lanczos2. Keep the game's TAA setting
; enabled for every mode except Off.
)");
    appendLine(text, L"Mode=%s", configValue(settings.superResolution));
    text.append(L"; DLSS render preset: 0 = Default, 11 = K, 12 = L, 13 = M.\n");
    appendLine(text, L"DLSSPreset=%u", settings.dlssPreset);
    text.append(LR"(; Sharpening after upscaling, 0.00 to 1.00. 0.00 turns it off, except in
; Supersample, which always sharpens with strength 0.5 + 0.5 * value.
)");
    appendLine(text, L"Sharpness=%.2f", settings.sharpness);
    text.append(LR"(
[DLSS5]
; 1 runs NVIDIA's neural renderer on the DLSS Super Resolution output
; (Provider=DLSS only). Needs nvngx_dlssnr.dll in Plugins\upscalers\dlss_nr,
; which is not shipped. If it fails, DLSS
; continues without it (see xscal.log).
)");
    appendLine(text, L"Enabled=%u", settings.neural.enabled ? 1U : 0U);
    text.append(L"; Look, 1 to 3.\n");
    appendLine(text, L"Style=%u", settings.neural.style + 1);
    text.append(L"; 0.00 to 2.00.\n");
    appendLine(text, L"Intensity=%.2f", settings.neural.intensity);
    appendLine(text, L"LocalTone=%.2f", settings.neural.localTone);
    appendLine(text, L"LocalStructure=%.2f", settings.neural.localStructure);
    text.append(L"; -1.00 to 1.00. -1.00 follows LocalStructure.\n");
    appendLine(text, L"SkinStructure=%.2f", settings.neural.skinStructure);
    text.append(LR"(
[FrameGeneration]
; 1 starts Frame Generation with the game. The menu turns it on and off while
; the game runs; changing the provider needs a restart.
)");
    appendLine(text, L"Enabled=%u", settings.frameGenerationEnabled ? 1U : 0U);
    text.append(LR"(; Empty uses [Upscaling] Provider. DLSS or FSR picks another provider, for
; example DLSS upscaling with FSR Frame Generation. XeSS Frame Generation is
; not available.
)");
    appendLine(text, L"Provider=%s", settings.frameGenerationProviderOverridden
        ? configValue(settings.frameGenerationProvider) : L"");
    text.append(LR"(; Output frames per rendered frame: 2 to 6 for DLSS (above 2 needs RTX 50, or
; RTX 40 through the bundled unlock), 2 only for FSR.
)");
    appendLine(text, L"Multiplier=%u", settings.frameMultiplier);
    text.append(L"; 1 writes Fallout76_DLSSFrameGen_frame_generation.csv beside the plugin.\n");
    appendLine(text, L"PacingTrace=%u", settings.frameGenerationPacingTrace ? 1U : 0U);
    text.append(LR"(; Highest output frame rate. Auto keeps it below the refresh rate while
; V-Sync makes presents wait (in-game or forced by the driver). Off never caps.
; A number from 30 to 1000 caps at that many frames per second.
)");
    if (settings.frameOutputCap == FrameOutputCap::fixed)
        appendLine(text, L"OutputCap=%u", settings.frameOutputCapFps);
    else
        appendLine(text, L"OutputCap=%s",
            settings.frameOutputCap == FrameOutputCap::off ? L"Off" : L"Auto");
    text.append(LR"(
[NVIDIA]
; Reflex: 0 = Off, 1 = On, 2 = On + Boost. DLSS Frame Generation uses On
; while this is 0.
)");
    appendLine(text, L"Reflex=%u", static_cast<std::uint32_t>(settings.reflex));
    text.append(L"; 1 keeps HUD elements out of DLSS generated frames.\n");
    appendLine(text, L"SeparateHud=%u", settings.recomposeUserInterface ? 1U : 0U);
    text.append(L"; DLSS Frame Generation preset: 0 = Default (game/driver), 1 = A, 2 = B, 3 = C (faster; turns off Separate HUD).\n");
    appendLine(text, L"FrameGenerationPreset=%u", settings.frameGenerationPreset);
    text.append(L"; 1 writes Streamline's sl.log beside the plugin. Requires a restart.\n");
    appendLine(text, L"StreamlineLog=%u", settings.streamlineLogToFile ? 1U : 0U);
    text.append(LR"(
[ReShade]
; Auto hosts ReShade64.dll when both it and ReShade.ini are beside the game
; executable. Off disables managed hosting. On also reports missing files in
; xscal.log.
)");
    appendLine(text, L"Mode=%s", reshadeMode.data());
    return text;
}

std::string readFile(const std::wstring& path)
{
    std::string contents;
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return contents;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (1 << 20)) {
        contents.resize(static_cast<std::size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file, contents.data(), static_cast<DWORD>(contents.size()), &read, nullptr))
            read = 0;
        contents.resize(read);
    }
    CloseHandle(file);
    return contents;
}

// rewrites the file only if it differs from `settings`. temp file then replace.
// saveIfDue calls it after releasing settingsMutex so settings() callers don't wait on I/O.
void save(const UpscalingSettings& settings) noexcept
{
    try {
        const std::wstring path = configPath();
        if (path.empty())
            return;
        // [ReShade] belongs to the ReShade host, which reads it at startup.
        Text reshadeMode{};
        if (!readText(path, {reshadeSection, L"Mode"}, reshadeMode))
            wcscpy_s(reshadeMode.data(), reshadeMode.size(), L"Auto");
        const std::wstring text = configText(settings, reshadeMode);
        // Every character in the file is ASCII.
        const std::string contents(text.begin(), text.end());
        if (readFile(path) == contents)
            return;
        const std::wstring temporaryPath = path + L".tmp";
        const HANDLE file = CreateFileW(temporaryPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        bool written = file != INVALID_HANDLE_VALUE;
        if (written) {
            DWORD count = 0;
            written = WriteFile(file, contents.data(), static_cast<DWORD>(contents.size()), &count, nullptr) &&
                count == contents.size();
            written = CloseHandle(file) && written;
        }
        written = written && MoveFileExW(temporaryPath.c_str(), path.c_str(),
            MOVEFILE_REPLACE_EXISTING);
        if (!written) {
            DeleteFileW(temporaryPath.c_str());
            diagnostics::write(L"Could not save the upscaling settings to Fallout76_DLSSFrameGen.ini");
        }
    } catch (...) {
        diagnostics::write(L"Could not save the upscaling settings to Fallout76_DLSSFrameGen.ini");
    }
}

// parses into `parsed` without touching shared state. `needsRewrite` is set for old layouts or missing keys.
void parseFile(const std::wstring& path, UpscalingSettings& parsed, bool& needsRewrite)
{
    bool legacy = false;
    bool missing = false;
    Text value{};
    const auto read = [&](Key key) {
        const bool found = readText(path, key, value);
        missing = missing || !found;
        return found;
    };
    const auto readCurrentOrPrevious = [&](Key current, Key previous) {
        const bool found = readEither(path, current, previous, value, legacy);
        missing = missing || !found;
        return found;
    };
    if (read({upscalingSection, L"Provider"}))
        parseProvider(value, parsed.provider);
    if (readCurrentOrPrevious({upscalingSection, L"Mode"}, {upscalingSection, L"SuperResolution"}))
        parsed.superResolution = parseMode(value);
    if (read({upscalingSection, L"DLSSPreset"}))
        parsed.dlssPreset = dlssPresetOrDefault(number(value, 0));
    if (readCurrentOrPrevious({upscalingSection, L"Sharpness"}, {upscalingSection, L"DLSSSharpness"}))
        parsed.sharpness = sharpnessOrDefault(value);
    // always on in Quality/Balanced/Performance now; rewrite to drop the keys.
    if (readText(path, {upscalingSection, L"TextureMipBias"}, value) ||
        readText(path, {upscalingSection, L"MirrorTaaOutputDraws"}, value))
        legacy = true;
    if (read({neuralSection, L"Enabled"}))
        parsed.neural.enabled = flag(value, false);
    if (read({neuralSection, L"Style"}))
        parsed.neural.style = std::clamp(number(value, 1), 1U, 3U) - 1U;
    if (read({neuralSection, L"Intensity"}))
        parsed.neural.intensity = floatOr(value, 1.0f, 0.0f, 2.0f);
    if (read({neuralSection, L"LocalTone"}))
        parsed.neural.localTone = floatOr(value, 1.0f, 0.0f, 2.0f);
    if (read({neuralSection, L"LocalStructure"}))
        parsed.neural.localStructure = floatOr(value, 1.0f, 0.0f, 2.0f);
    if (read({neuralSection, L"SkinStructure"}))
        parsed.neural.skinStructure = floatOr(value, -1.0f, -1.0f, 1.0f);

    // old layout picked a FG backend (Off, NVIDIA, FSR) independent of DLSS upscaling.
    bool legacyBackendOff = false;
    if (readText(path, {frameGenerationSection, L"Provider"}, value)) {
        // XeSS has no FG; as an override it turned FG off while the menu showed the first source.
        UpscalingProvider provider = parsed.frameGenerationProvider;
        if (parseProvider(value, provider) && provider != UpscalingProvider::xess) {
            parsed.frameGenerationProvider = provider;
            parsed.frameGenerationProviderOverridden = true;
        }
    } else if (readText(path, {upscalingSection, L"FrameGeneration"}, value)) {
        legacy = true;
        parsed.frameGenerationProviderOverridden =
            parseProvider(value, parsed.frameGenerationProvider);
        legacyBackendOff = !parsed.frameGenerationProviderOverridden;
    } else {
        missing = true;
    }
    if (readCurrentOrPrevious({frameGenerationSection, L"Enabled"},
            {upscalingSection, L"FrameGenerationEnabled"}))
        parsed.frameGenerationEnabled = flag(value, false) && !legacyBackendOff;
    else if (legacy && parsed.frameGenerationProviderOverridden)
        parsed.frameGenerationEnabled = true;  // The old default with a backend set.
    if (readCurrentOrPrevious({frameGenerationSection, L"Multiplier"},
            {upscalingSection, L"FrameMultiplier"}))
        parsed.frameMultiplier = std::clamp(number(value, 2), 2U, 6U);
    if (readCurrentOrPrevious({frameGenerationSection, L"PacingTrace"},
            {upscalingSection, L"FrameGenerationPacingTrace"}))
        parsed.frameGenerationPacingTrace = flag(value, false);
    if (read({frameGenerationSection, L"OutputCap"}))
        parseOutputCap(value, parsed);
    if (readCurrentOrPrevious({nvidiaSection, L"Reflex"}, {upscalingSection, L"Reflex"}))
        parsed.reflex = static_cast<NvidiaReflexMode>(std::min(number(value, 0),
            static_cast<std::uint32_t>(NvidiaReflexMode::onWithBoost)));
    if (readCurrentOrPrevious({nvidiaSection, L"SeparateHud"},
            {legacyStreamlineSection, L"UIRecomposition"}))
        parsed.recomposeUserInterface = flag(value, true);
    if (read({nvidiaSection, L"FrameGenerationPreset"}))
        parsed.frameGenerationPreset = frameGenerationPresetOrDefault(number(value, 0));
    if (readCurrentOrPrevious({nvidiaSection, L"StreamlineLog"},
            {legacyStreamlineSection, L"LogToFile"}))
        parsed.streamlineLogToFile = flag(value, false);
    derive(parsed);
    if (legacy)
        diagnostics::write(L"Upscaling settings: converted Fallout76_DLSSFrameGen.ini to the provider layout");
    needsRewrite = legacy || missing;
}

// set by change(); saveIfDue() writes once changes stop for kSaveDelayMilliseconds.
const wchar_t* pendingDescription = nullptr;
ULONGLONG lastChangeTime = 0;
constexpr ULONGLONG kSaveDelayMilliseconds = 500;

// reads the file on first call. INI reads run outside settingsMutex, first thread to
// publish wins. old or incomplete files are rewritten via saveIfDue(); a missing file
// stays missing until something changes.
void loadSettings()
{
    if (loaded.load(std::memory_order_acquire))
        return;
    UpscalingSettings parsed;
    bool needsRewrite = false;
    const std::wstring path = configPath();
    if (!path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        parseFile(path, parsed, needsRewrite);
    {
        std::scoped_lock lock(settingsMutex);
        if (loaded.load(std::memory_order_relaxed))
            return;
        requested = parsed;
        if (needsRewrite) {
            pendingDescription = L"layout update";
            lastChangeTime = GetTickCount64();
        }
        loaded.store(true, std::memory_order_release);
    }
}

// applies one change under the lock; saveIfDue() writes later.
template<class Change>
void change(const wchar_t* description, Change&& apply) noexcept
{
    try {
        loadSettings();
        std::scoped_lock lock(settingsMutex);
        apply(requested);
        derive(requested);
        pendingDescription = description;
        lastChangeTime = GetTickCount64();
    } catch (...) {
        diagnostics::write(L"Could not change an upscaling setting");
    }
}

}

UpscalingSettings settings() noexcept
{
    try {
        loadSettings();
    } catch (...) {
        diagnostics::write(L"Could not read upscaling settings");
    }
    std::scoped_lock lock(settingsMutex);
    return requested;
}

void setProvider(UpscalingProvider provider) noexcept
{
    change(L"provider", [provider](UpscalingSettings& settings) {
        settings.provider = provider == UpscalingProvider::fsr || provider == UpscalingProvider::xess
            ? provider : UpscalingProvider::dlss;
        // Presets are DLSS model hints.
        if (settings.provider != UpscalingProvider::dlss)
            settings.dlssPreset = 0;
    });
}

void setSuperResolutionMode(SuperResolutionMode mode) noexcept
{
    change(L"mode", [mode](UpscalingSettings& settings) {
        settings.superResolution = mode == SuperResolutionMode::dlaa ||
            mode == SuperResolutionMode::supersample || isUpscalingMode(mode)
            ? mode : SuperResolutionMode::off;
    });
}

void setDlssPreset(std::uint32_t preset) noexcept
{
    change(L"DLSS preset", [preset](UpscalingSettings& settings) {
        settings.dlssPreset = dlssPresetOrDefault(preset);
    });
}

void setSharpness(float sharpness) noexcept
{
    change(L"sharpness", [sharpness](UpscalingSettings& settings) {
        settings.sharpness = std::clamp(std::isfinite(sharpness) ? sharpness : 0.0f, 0.0f, 1.0f);
    });
}

void setNeuralRendering(const NeuralRenderingSettings& neural) noexcept
{
    change(L"DLSS 5", [neural](UpscalingSettings& settings) {
        settings.neural = clamped(neural);
    });
}

void setFrameGenerationProvider(UpscalingProvider provider) noexcept
{
    change(L"Frame Generation provider", [provider](UpscalingSettings& settings) {
        settings.frameGenerationProvider = provider;
        settings.frameGenerationProviderOverridden = provider != settings.provider;
    });
}

void setFrameGenerationBackend(UpscalerBackend backend) noexcept
{
    change(L"Frame Generation backend", [backend](UpscalingSettings& settings) {
        if (backend == UpscalerBackend::off) {
            settings.frameGenerationEnabled = false;
            return;
        }
        const UpscalingProvider provider = backend == UpscalerBackend::fsr
            ? UpscalingProvider::fsr : UpscalingProvider::dlss;
        settings.frameGenerationProvider = provider;
        settings.frameGenerationProviderOverridden = provider != settings.provider;
    });
}

void setFrameGenerationEnabled(bool enabled) noexcept
{
    change(L"Frame Generation enabled", [enabled](UpscalingSettings& settings) {
        settings.frameGenerationEnabled = enabled;
    });
}

void setFrameMultiplier(std::uint32_t multiplier) noexcept
{
    change(L"Frame Generation multiplier", [multiplier](UpscalingSettings& settings) {
        settings.frameMultiplier = std::clamp(multiplier, 2U, 6U);
    });
}

void saveIfDue() noexcept
{
    UpscalingSettings snapshot;
    const wchar_t* description = nullptr;
    {
        std::scoped_lock lock(settingsMutex);
        if (pendingDescription == nullptr || GetTickCount64() - lastChangeTime < kSaveDelayMilliseconds)
            return;
        snapshot = requested;
        description = pendingDescription;
        pendingDescription = nullptr;
    }
    diagnostics::writeFormat(L"Upscaling settings saved; last change: %s", description);
    save(snapshot);
}

void setReflex(NvidiaReflexMode mode) noexcept
{
    change(L"Reflex", [mode](UpscalingSettings& settings) {
        settings.reflex = std::min(mode, NvidiaReflexMode::onWithBoost);
    });
}

void setUiRecomposition(bool enabled) noexcept
{
    change(L"separate HUD", [enabled](UpscalingSettings& settings) {
        settings.recomposeUserInterface = enabled;
    });
}

void setFrameGenerationPreset(std::uint32_t preset) noexcept
{
    change(L"Frame Generation preset", [preset](UpscalingSettings& settings) {
        settings.frameGenerationPreset = frameGenerationPresetOrDefault(preset);
    });
}

UpscalerBackend sessionBackend() noexcept
{
    return currentBackend.load(std::memory_order_acquire);
}

void setSessionBackend(UpscalerBackend backend) noexcept
{
    currentBackend.store(backend, std::memory_order_release);
}

UpscalerBackend startupBackend() noexcept
{
    return requestedStartupBackend.load(std::memory_order_acquire);
}

void setStartupBackend(UpscalerBackend backend) noexcept
{
    requestedStartupBackend.store(backend, std::memory_order_release);
}

const char* backendName(UpscalerBackend backend) noexcept
{
    switch (backend) {
    case UpscalerBackend::nvidia: return "NVIDIA";
    case UpscalerBackend::fsr: return "FSR";
    default: return "Off";
    }
}

const char* providerName(UpscalingProvider provider) noexcept
{
    switch (provider) {
    case UpscalingProvider::fsr: return "FSR";
    case UpscalingProvider::xess: return "XeSS";
    default: return "DLSS";
    }
}

const char* superResolutionModeName(SuperResolutionMode mode) noexcept
{
    switch (mode) {
    case SuperResolutionMode::dlaa: return "Native";
    case SuperResolutionMode::quality: return "Quality";
    case SuperResolutionMode::balanced: return "Balanced";
    case SuperResolutionMode::performance: return "Performance";
    case SuperResolutionMode::supersample: return "Supersample";
    default: return "Off";
    }
}

const char* superResolutionModeName(SuperResolutionMode mode, UpscalingProvider provider) noexcept
{
    if (mode == SuperResolutionMode::dlaa)
        return provider == UpscalingProvider::dlss ? "DLAA" : "Native AA";
    return superResolutionModeName(mode);
}

}
