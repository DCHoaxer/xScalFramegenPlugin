#pragma once

#include "xscal/plugin_api.h"

#include <cstdint>
#include <string_view>
#include <vector>

namespace fallout76::dlssFrameGen::menuOptions {

// One setting, shown as a row in the Frame Generation section of xScal's ~ menu.
struct Row final {
    const char* id = "";
    const char* group = "";
    const char* label = "";
    std::uint32_t type = XSCAL_PLUGIN_OPTION_TOGGLE;
    double value = 0.0;
    double minimum = 0.0;
    double maximum = 0.0;
    double step = 0.0;
    std::uint32_t decimals = 0;
    std::vector<const char*> choices;
};

// rows that apply to the current settings. DLSS 5 rows are in group
// "Upscaling", labels start with "DLSS 5 ".
[[nodiscard]] std::vector<Row> listRows();

// choice value is an index into Row::choices, toggle is 0/1. false if rejected.
bool setOptionValue(std::string_view id, double value) noexcept;

// The settings listed in xScal's plugin options menu (ImprovedHUD PLUGINS page).
[[nodiscard]] const XScalPluginOptionsProviderV2& provider() noexcept;

}
