#include "config/menu_options.hpp"

#include "config/upscaling_settings.hpp"
#include "dlss/dlss_temporal_pass.hpp"
#include "streamline/rtx40_mfg.hpp"
#include "streamline/streamline_runtime.hpp"
#include "streamline/taa_streamline_pass.hpp"
#include "translation/presenter_runtime.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <string_view>
#include <vector>

namespace fallout76::dlssFrameGen::menuOptions {
namespace {

constexpr SuperResolutionMode kModes[]{SuperResolutionMode::off, SuperResolutionMode::dlaa,
    SuperResolutionMode::quality, SuperResolutionMode::balanced, SuperResolutionMode::performance,
    SuperResolutionMode::supersample};
constexpr std::uint32_t kDlssPresets[]{0, 11, 12, 13};

// Rebuilt by count(); getOption() reads it. Both run on the ActionScript
// thread.
std::vector<Row> rows;

Row row(const char* id, const char* group, const char* label, std::uint32_t type, double value)
{
    Row created;
    created.id = id;
    created.group = group;
    created.label = label;
    created.type = type;
    created.value = value;
    return created;
}

Row toggle(const char* id, const char* group, const char* label, bool value)
{
    return row(id, group, label, XSCAL_PLUGIN_OPTION_TOGGLE, value ? 1.0 : 0.0);
}

Row choice(const char* id, const char* group, const char* label, std::size_t index,
    std::initializer_list<const char*> choices)
{
    Row created = row(id, group, label, XSCAL_PLUGIN_OPTION_CHOICE, static_cast<double>(index));
    created.choices.assign(choices.begin(), choices.end());
    return created;
}

// Numbers step by 0.05 and show two decimals unless the caller gives a step.
Row number(const char* id, const char* group, const char* label, float value, double minimum,
    double maximum, double step = 0.05, std::uint32_t decimals = 2)
{
    Row created = row(id, group, label, XSCAL_PLUGIN_OPTION_NUMBER, value);
    created.minimum = minimum;
    created.maximum = maximum;
    created.step = step;
    created.decimals = decimals;
    return created;
}

std::vector<SuperResolutionMode> availableModes()
{
    return {std::begin(kModes), std::end(kModes)};
}

// DLSS is not listed once the renderer runs on a non-NVIDIA adapter.
std::vector<UpscalingProvider> availableProviders(std::initializer_list<UpscalingProvider> candidates)
{
    std::vector<UpscalingProvider> providers;
    for (const UpscalingProvider provider : candidates) {
        if (provider != UpscalingProvider::dlss || PresenterRuntime::mayUseNvidiaFeatures())
            providers.push_back(provider);
    }
    return providers;
}

std::vector<UpscalingProvider> upscalingProviders()
{
    return availableProviders({UpscalingProvider::dlss, UpscalingProvider::fsr, UpscalingProvider::xess});
}

// Frame Generation sources after "Same as upscaling".
std::vector<UpscalingProvider> frameGenerationProviders()
{
    return availableProviders({UpscalingProvider::dlss, UpscalingProvider::fsr});
}

template<class Value>
std::size_t indexOf(const std::vector<Value>& values, Value value)
{
    const auto found = std::find(values.begin(), values.end(), value);
    return found == values.end() ? 0 : static_cast<std::size_t>(found - values.begin());
}

template<class Value, std::size_t Count>
std::size_t indexOf(const Value (&values)[Count], Value value)
{
    return static_cast<std::size_t>(std::find(values, values + Count, value) - values) % Count;
}

}

std::vector<Row> listRows()
{
    const UpscalingSettings settings = upscaling::settings();
    std::vector<Row> list;
    const char* upscaling = "Upscaling";
    const std::vector<UpscalingProvider> providers = upscalingProviders();
    Row provider = choice("Upscaling.Provider", upscaling, "Provider", indexOf(providers, settings.provider), {});
    for (const UpscalingProvider candidate : providers)
        provider.choices.push_back(upscaling::providerName(candidate));
    list.push_back(std::move(provider));
    const std::vector<SuperResolutionMode> modes = availableModes();
    Row mode = choice("Upscaling.Mode", upscaling, "Mode", indexOf(modes, settings.superResolution), {});
    for (const SuperResolutionMode candidate : modes)
        mode.choices.push_back(upscaling::superResolutionModeName(candidate, settings.provider));
    list.push_back(std::move(mode));
    if (settings.provider == UpscalingProvider::dlss)
        list.push_back(choice("Upscaling.DLSSPreset", upscaling, "DLSS preset",
            indexOf(kDlssPresets, settings.dlssPreset), {"Default", "K", "L", "M"}));
    list.push_back(number("Upscaling.Sharpness", upscaling, "Sharpening", settings.sharpness, 0.0, 1.0));

    if (settings.provider == UpscalingProvider::dlss && dlss::isNeuralRenderingAvailable()) {
        // The ~ menu has flat groups, so the DLSS 5 rows sit in Upscaling.
        const char* neural = upscaling;
        const NeuralRenderingSettings& values = settings.neural;
        list.push_back(toggle("DLSS5.Enabled", neural, "DLSS 5 neural rendering", values.enabled));
        if (values.enabled) {
            list.push_back(choice("DLSS5.Style", neural, "DLSS 5 style", values.style, {"1", "2", "3"}));
            list.push_back(number("DLSS5.Intensity", neural, "DLSS 5 intensity", values.intensity, 0.0, 2.0));
            list.push_back(number("DLSS5.LocalTone", neural, "DLSS 5 local tone", values.localTone, 0.0, 2.0));
            list.push_back(number("DLSS5.LocalStructure", neural, "DLSS 5 local structure",
                values.localStructure, 0.0, 2.0));
            list.push_back(number("DLSS5.SkinStructure", neural, "DLSS 5 skin structure",
                values.skinStructure, -1.0, 1.0));
        }
    }

    const char* frameGeneration = "Frame Generation";
    const std::vector<UpscalingProvider> sources = frameGenerationProviders();
    Row source = choice("FrameGeneration.Provider", frameGeneration, "Provider",
        settings.frameGenerationProviderOverridden
            ? indexOf(sources, settings.frameGenerationProvider) + 1 : 0, {"Same as upscaling"});
    for (const UpscalingProvider candidate : sources)
        source.choices.push_back(upscaling::providerName(candidate));
    list.push_back(std::move(source));
    const UpscalerBackend backend = upscaling::frameGenerationBackendFor(settings.frameGenerationProvider);
    if (backend != UpscalerBackend::off) {
        list.push_back(toggle("FrameGeneration.Enabled", frameGeneration, "Frame Generation",
            settings.frameGenerationEnabled));
        if (settings.frameGenerationEnabled) {
            Row multiplier = choice("FrameGeneration.Multiplier", frameGeneration, "Multiplier",
                settings.frameMultiplier - 2, {"2x"});
            if (backend != UpscalerBackend::fsr)
                multiplier.choices.insert(multiplier.choices.end(), {"3x", "4x", "5x", "6x"});
            multiplier.value = (std::min)(multiplier.value,
                static_cast<double>(multiplier.choices.size() - 1));
            list.push_back(std::move(multiplier));
        }
        if (backend == UpscalerBackend::nvidia)
            list.push_back(toggle("NVIDIA.SeparateHud", frameGeneration,
                "Separate HUD on generated frames", settings.recomposeUserInterface));
        if (backend == UpscalerBackend::nvidia) {
            const rtx40Mfg::FrameGenerationPresetState preset = rtx40Mfg::readFrameGenerationPreset();
            // The options API has no disabled state, so C is offered only when
            // the provider implements it.
            Row presetRow = choice("NVIDIA.FrameGenerationPreset", frameGeneration,
                "Frame Generation preset", (std::min)(settings.frameGenerationPreset, 3U),
                {"Default", "A", "B"});
            if (preset.available && preset.presetCAvailable)
                presetRow.choices.push_back("C (performance)");
            presetRow.value = (std::min)(presetRow.value,
                static_cast<double>(presetRow.choices.size() - 1));
            list.push_back(std::move(presetRow));
        }
    }

    if (PresenterRuntime::mayUseNvidiaFeatures()) {
        // The options API has no disabled state, so a locked Reflex row offers
        // only the mode in effect.
        const NvidiaReflexMode reflex = upscaling::effectiveReflexMode(settings);
        if (upscaling::isReflexLocked(settings)) {
            list.push_back(choice("NVIDIA.Reflex", "Reflex", "NVIDIA Reflex", 0,
                {reflex == NvidiaReflexMode::onWithBoost ? "On + Boost (Frame Generation)"
                                                         : "On (Frame Generation)"}));
        } else {
            list.push_back(choice("NVIDIA.Reflex", "Reflex", "NVIDIA Reflex",
                static_cast<std::size_t>(reflex), {"Off", "On", "On + Boost"}));
        }
    }
    return list;
}

namespace {

void copyText(const char* text, char* output, std::size_t capacity) noexcept
{
    const std::size_t length = (std::min)(std::strlen(text), capacity - 1);
    std::memcpy(output, text, length);
    output[length] = '\0';
}

// live switch if the presenter is the same backend, else next start.
void setFrameGenerationEnabled(bool enabled) noexcept
{
    const UpscalingSettings settings = upscaling::settings();
    const UpscalerBackend backend = upscaling::frameGenerationBackendFor(settings.frameGenerationProvider);
    if (backend == upscaling::sessionBackend()) {
        frameGeneration::setEnabled(enabled);
        enabled = frameGeneration::enabled();
    }
    upscaling::setFrameGenerationEnabled(enabled);
}

bool setFrameMultiplier(std::uint32_t multiplier) noexcept
{
    const UpscalingSettings settings = upscaling::settings();
    const UpscalerBackend backend = upscaling::frameGenerationBackendFor(settings.frameGenerationProvider);
    const std::uint32_t maximum = backend == UpscalerBackend::fsr ? 2 : 6;
    if (multiplier < 2 || multiplier > maximum)
        return false;
    if (backend == UpscalerBackend::nvidia && !rtx40Mfg::setMultiplier(multiplier))
        return false;
    upscaling::setFrameMultiplier(multiplier);
    return true;
}

bool setNumber(std::string_view id, double value) noexcept
{
    NeuralRenderingSettings neural = upscaling::settings().neural;
    const float number = static_cast<float>(value);
    if (id == "Upscaling.Sharpness")
        upscaling::setSharpness(number);
    else if (id == "DLSS5.Intensity")
        neural.intensity = number;
    else if (id == "DLSS5.LocalTone")
        neural.localTone = number;
    else if (id == "DLSS5.LocalStructure")
        neural.localStructure = number;
    else if (id == "DLSS5.SkinStructure")
        neural.skinStructure = number;
    else
        return false;
    if (id != "Upscaling.Sharpness")
        upscaling::setNeuralRendering(neural);
    return true;
}

}

bool setOptionValue(std::string_view id, double value) noexcept
{
    const auto index = static_cast<std::size_t>(std::max(0.0, std::round(value)));
    if (id == "Upscaling.Provider") {
        const std::vector<UpscalingProvider> providers = upscalingProviders();
        if (index >= providers.size())
            return false;
        upscaling::setProvider(providers[index]);
    } else if (id == "Upscaling.Mode") {
        const std::vector<SuperResolutionMode> modes = availableModes();
        if (index >= modes.size())
            return false;
        upscaling::setSuperResolutionMode(modes[index]);
    } else if (id == "Upscaling.DLSSPreset") {
        if (index >= std::size(kDlssPresets))
            return false;
        upscaling::setDlssPreset(kDlssPresets[index]);
    } else if (id == "DLSS5.Enabled" || id == "DLSS5.Style") {
        NeuralRenderingSettings neural = upscaling::settings().neural;
        if (id == "DLSS5.Enabled")
            neural.enabled = value != 0.0;
        else if (index < 3)
            neural.style = static_cast<std::uint32_t>(index);
        else
            return false;
        upscaling::setNeuralRendering(neural);
    } else if (id == "FrameGeneration.Provider") {
        const std::vector<UpscalingProvider> sources = frameGenerationProviders();
        if (index == 0)
            upscaling::setFrameGenerationProvider(upscaling::settings().provider);
        else if (index <= sources.size())
            upscaling::setFrameGenerationProvider(sources[index - 1]);
        else
            return false;
    } else if (id == "FrameGeneration.Enabled") {
        setFrameGenerationEnabled(value != 0.0);
    } else if (id == "FrameGeneration.Multiplier") {
        return setFrameMultiplier(static_cast<std::uint32_t>(index + 2));
    } else if (id == "NVIDIA.Reflex") {
        if (upscaling::isReflexLocked(upscaling::settings()) ||
            index > static_cast<std::size_t>(NvidiaReflexMode::onWithBoost))
            return false;
        upscaling::setReflex(static_cast<NvidiaReflexMode>(index));
    } else if (id == "NVIDIA.FrameGenerationPreset") {
        if (index > 3)
            return false;
        const rtx40Mfg::FrameGenerationPresetState preset = rtx40Mfg::readFrameGenerationPreset();
        if (index == 3 && !(preset.available && preset.presetCAvailable))
            return false;
        static_cast<void>(rtx40Mfg::setFrameGenerationPreset(static_cast<std::uint32_t>(index)));
        upscaling::setFrameGenerationPreset(static_cast<std::uint32_t>(index));
    } else if (id == "NVIDIA.SeparateHud") {
        upscaling::setUiRecomposition(value != 0.0);
    } else {
        return setNumber(id, value);
    }
    return true;
}

namespace {

std::uint32_t __cdecl count(void*) noexcept
{
    try {
        rows = listRows();
        return static_cast<std::uint32_t>(rows.size());
    } catch (...) {
        rows.clear();
        return 0;
    }
}

std::int32_t __cdecl getOption(void*, std::uint32_t index, XScalPluginOptionV2* option) noexcept
{
    if (option == nullptr || index >= rows.size())
        return 0;
    const Row& listed = rows[index];
    *option = {};
    copyText(listed.id, option->id, sizeof(option->id));
    copyText(listed.group, option->group, sizeof(option->group));
    copyText(listed.label, option->label, sizeof(option->label));
    option->type = listed.type;
    option->value = listed.value;
    option->minimum = listed.minimum;
    option->maximum = listed.maximum;
    option->step = listed.step;
    option->decimals = listed.decimals;
    option->choiceCount = static_cast<std::uint32_t>(
        (std::min)(listed.choices.size(), std::size_t{XSCAL_PLUGIN_OPTION_CHOICE_CAPACITY}));
    for (std::uint32_t entry = 0; entry < option->choiceCount; ++entry)
        copyText(listed.choices[entry], option->choices[entry], sizeof(option->choices[entry]));
    return 1;
}

std::int32_t __cdecl setOption(void*, const char* id, double value) noexcept
{
    if (id == nullptr || !std::isfinite(value))
        return 0;
    return setOptionValue(id, value) ? 1 : 0;
}

constexpr XScalPluginOptionsProviderV2 kProvider{
    sizeof(XScalPluginOptionsProviderV2),
    XSCAL_PLUGIN_OPTIONS_API_VERSION,
    nullptr,
    &count,
    &getOption,
    &setOption,
};

}

const XScalPluginOptionsProviderV2& provider() noexcept
{
    return kProvider;
}

}
