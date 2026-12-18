#include "shim/system_dxgi.hpp"

#include "platform/diagnostics.hpp"

#include <array>
#include <cstring>
#include <string>

namespace fallout76::dlssFrameGen {
namespace {

template <class Function>
Function readFunction(HMODULE module, const char* name) noexcept
{
    const FARPROC address = GetProcAddress(module, name);
    Function function = nullptr;
    static_assert(sizeof(function) == sizeof(address));
    std::memcpy(&function, &address, sizeof(function));
    return function;
}

}

SystemDxgi& SystemDxgi::instance() noexcept
{
    static SystemDxgi library;
    return library;
}

void SystemDxgi::load() noexcept
{
    std::scoped_lock lock(loadMutex_);
    if (module_ != nullptr)
        return;

    std::array<wchar_t, MAX_PATH> systemDirectory{};
    const UINT length = GetSystemDirectoryW(
        systemDirectory.data(),
        static_cast<UINT>(systemDirectory.size()));
    if (length == 0 || length >= static_cast<UINT>(systemDirectory.size() - 9)) {
        diagnostics::write(L"Could not read the Windows system directory for DXGI");
        return;
    }

    std::wstring path(systemDirectory.data(), length);
    path.append(L"\\dxgi.dll");
    module_ = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (module_ == nullptr) {
        diagnostics::write(L"Could not load the system DXGI library");
        return;
    }

    createFactory2_ = readFunction<CreateDxgiFactory2Proc>(
        module_, "CreateDXGIFactory2");
}

HRESULT SystemDxgi::createFactory2(UINT flags, REFIID interfaceId, void** factory) noexcept
{
    load();
    if (createFactory2_ == nullptr)
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    return createFactory2_(flags, interfaceId, factory);
}

}
