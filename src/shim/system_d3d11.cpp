#include "shim/system_d3d11.hpp"

#include "platform/diagnostics.hpp"
#include "platform/module.hpp"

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

SystemD3D11& SystemD3D11::instance() noexcept
{
    static SystemD3D11 library;
    return library;
}

void SystemD3D11::load() noexcept
{
    std::scoped_lock lock(loadMutex_);
    if (module_ != nullptr)
        return;

    std::array<wchar_t, MAX_PATH> systemDirectory{};
    const UINT length = GetSystemDirectoryW(
        systemDirectory.data(),
        static_cast<UINT>(systemDirectory.size()));
    if (length == 0 || length >= static_cast<UINT>(systemDirectory.size() - 11)) {
        diagnostics::write(L"Could not read the Windows system directory");
        return;
    }

    std::wstring path(systemDirectory.data(), length);
    path.append(L"\\d3d11.dll");
    module_ = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (module_ == nullptr) {
        diagnostics::write(L"Could not load the system D3D11 library");
        return;
    }
    if (module_ == proxyModule()) {
        diagnostics::write(L"System D3D11 path resolved back to the DLSSFrameGen proxy");
        FreeLibrary(module_);
        module_ = nullptr;
        return;
    }

    createDevice_ = readFunction<D3D11CreateDeviceProc>(module_, "D3D11CreateDevice");
    createDeviceAndSwapChain_ = readFunction<D3D11CreateDeviceAndSwapChainProc>(
        module_, "D3D11CreateDeviceAndSwapChain");
}

HRESULT SystemD3D11::createDevice(
    IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE driverType,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels,
    UINT featureLevelCount,
    UINT sdkVersion,
    ID3D11Device** device,
    D3D_FEATURE_LEVEL* selectedFeatureLevel,
    ID3D11DeviceContext** immediateContext) noexcept
{
    load();
    if (createDevice_ == nullptr)
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    return createDevice_(
        adapter,
        driverType,
        software,
        flags,
        featureLevels,
        featureLevelCount,
        sdkVersion,
        device,
        selectedFeatureLevel,
        immediateContext);
}

HRESULT SystemD3D11::createDeviceAndSwapChain(
    IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE driverType,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels,
    UINT featureLevelCount,
    UINT sdkVersion,
    const DXGI_SWAP_CHAIN_DESC* swapChainDesc,
    IDXGISwapChain** swapChain,
    ID3D11Device** device,
    D3D_FEATURE_LEVEL* selectedFeatureLevel,
    ID3D11DeviceContext** immediateContext) noexcept
{
    load();
    if (createDeviceAndSwapChain_ == nullptr)
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    return createDeviceAndSwapChain_(
        adapter,
        driverType,
        software,
        flags,
        featureLevels,
        featureLevelCount,
        sdkVersion,
        swapChainDesc,
        swapChain,
        device,
        selectedFeatureLevel,
        immediateContext);
}

FARPROC SystemD3D11::findExport(const char* name) noexcept
{
    load();
    if (module_ == nullptr || name == nullptr)
        return nullptr;
    return GetProcAddress(module_, name);
}

}
