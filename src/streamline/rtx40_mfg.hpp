#pragma once

#include <cstdint>

namespace fallout76::dlssFrameGen::rtx40Mfg {

inline constexpr std::uint32_t minimumMultiplier = 2;
inline constexpr std::uint32_t maximumMultiplier = 6;

struct FrameGenerationPresetState final {
    bool available = false;
    std::uint32_t requested = 0;
    // 0 = game/driver, 1 = A, 2 = B, 3 = C
    std::uint32_t latched = 0;
    // requested != latched once the provider has read the setting
    bool restartRequired = false;
    bool presetCAvailable = false;
    bool liveSwitchSupported = false;
};

[[nodiscard]] bool start(std::uint32_t multiplier, std::uint32_t preset = 0) noexcept;
[[nodiscard]] bool setMultiplier(std::uint32_t multiplier) noexcept;
[[nodiscard]] std::uint32_t sessionMultiplier() noexcept;
void refresh() noexcept;
// true when nvngx_dlssg.dll has the multi-frame patch
[[nodiscard]] bool providerPatched() noexcept;
void refreshAfterFrameGenerationPresent() noexcept;
// sends the preset to the core and queues a live switch
[[nodiscard]] bool setFrameGenerationPreset(std::uint32_t preset) noexcept;
[[nodiscard]] FrameGenerationPresetState readFrameGenerationPreset() noexcept;
// core only accepts it while no DLSS-G feature exists
[[nodiscard]] bool relatchFrameGenerationPreset() noexcept;
[[nodiscard]] bool takeFrameGenerationRelatchRequest() noexcept;

}
