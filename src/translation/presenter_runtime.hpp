#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <cstdint>

namespace fallout76::dlssFrameGen {

inline constexpr std::uint32_t kNvidiaVendorId = 0x10DE;

class PresenterRuntime final {
public:
    // PCI vendor id of the renderer's adapter; 0 until it exists
    [[nodiscard]] static std::uint32_t adapterVendor() noexcept;
    // false only once the renderer is on a non-NVIDIA adapter
    [[nodiscard]] static bool mayUseNvidiaFeatures() noexcept;

    [[nodiscard]] static HRESULT createDevice(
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

    [[nodiscard]] static HRESULT createDeviceAndSwapChain(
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
};

}
