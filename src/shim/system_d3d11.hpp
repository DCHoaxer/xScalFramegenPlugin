#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <mutex>

namespace fallout76::dlssFrameGen {

using D3D11CreateDeviceProc = HRESULT(WINAPI*)(
    IDXGIAdapter*,
    D3D_DRIVER_TYPE,
    HMODULE,
    UINT,
    const D3D_FEATURE_LEVEL*,
    UINT,
    UINT,
    ID3D11Device**,
    D3D_FEATURE_LEVEL*,
    ID3D11DeviceContext**);

using D3D11CreateDeviceAndSwapChainProc = HRESULT(WINAPI*)(
    IDXGIAdapter*,
    D3D_DRIVER_TYPE,
    HMODULE,
    UINT,
    const D3D_FEATURE_LEVEL*,
    UINT,
    UINT,
    const DXGI_SWAP_CHAIN_DESC*,
    IDXGISwapChain**,
    ID3D11Device**,
    D3D_FEATURE_LEVEL*,
    ID3D11DeviceContext**);

class SystemD3D11 final {
public:
    static SystemD3D11& instance() noexcept;

    [[nodiscard]] HRESULT createDevice(
        IDXGIAdapter* adapter,
        D3D_DRIVER_TYPE driverType,
        HMODULE software,
        UINT flags,
        const D3D_FEATURE_LEVEL* featureLevels,
        UINT featureLevelCount,
        UINT sdkVersion,
        ID3D11Device** device,
        D3D_FEATURE_LEVEL* selectedFeatureLevel,
        ID3D11DeviceContext** immediateContext) noexcept;

    [[nodiscard]] HRESULT createDeviceAndSwapChain(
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
        ID3D11DeviceContext** immediateContext) noexcept;

    [[nodiscard]] FARPROC findExport(const char* name) noexcept;

private:
    SystemD3D11() = default;

    void load() noexcept;

    std::mutex loadMutex_;
    HMODULE module_ = nullptr;
    D3D11CreateDeviceProc createDevice_ = nullptr;
    D3D11CreateDeviceAndSwapChainProc createDeviceAndSwapChain_ = nullptr;
};

}
