#pragma once

#include <Windows.h>

#include <string>

namespace fallout76::dlssFrameGen {

void setProxyModule(HMODULE module) noexcept;
[[nodiscard]] HMODULE proxyModule() noexcept;
[[nodiscard]] std::wstring moduleDirectory();
[[nodiscard]] std::wstring upscalersDirectory();

}
