#include "platform/module.hpp"


#include <atomic>
#include <array>

namespace fallout76::dlssFrameGen {
namespace {

std::atomic<HMODULE> currentModule{};

}

void setProxyModule(HMODULE module) noexcept
{
    currentModule.store(module, std::memory_order_release);
}

HMODULE proxyModule() noexcept
{
    return currentModule.load(std::memory_order_acquire);
}

std::wstring moduleDirectory()
{
    std::array<wchar_t, 32768> path{};
    const DWORD length = GetModuleFileNameW(
        proxyModule(), path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size())
        return {};
    std::wstring directory(path.data(), length);
    const auto separator = directory.find_last_of(L"\\/");
    if (separator == std::wstring::npos)
        return {};
    directory.resize(separator);
    return directory;
}

std::wstring upscalersDirectory()
{
    // The runtimes live in the upscalers directory beside the DLL. xScal
    // extracts both from Framegen.Pack2 before it loads the DLL.
    const std::wstring module = moduleDirectory();
    if (module.empty())
        return {};
    return module + L"\\upscalers";
}

}
