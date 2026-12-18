#pragma once

#include "test.hpp"
#include "shim/system_d3d11.hpp"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

namespace fallout76::dlssFrameGen::tests {

template <class Factory, class Device>
void createWarpDevice(
    Microsoft::WRL::ComPtr<Factory>& factory,
    Microsoft::WRL::ComPtr<Device>& device)
{
    require(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))),
        "DXGI factory creation failed");
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    require(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))),
        "WARP adapter selection failed");
    require(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
        IID_PPV_ARGS(&device))), "WARP D3D12 device creation failed");
}

inline Microsoft::WRL::ComPtr<ID3D12CommandQueue> createDirectQueue(ID3D12Device* device)
{
    D3D12_COMMAND_QUEUE_DESC description{};
    description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    require(SUCCEEDED(device->CreateCommandQueue(&description, IID_PPV_ARGS(&queue))),
        "Direct queue creation failed");
    return queue;
}

inline void createWarpD3d11Device(
    Microsoft::WRL::ComPtr<ID3D11Device>& device,
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>& context)
{
    require(SUCCEEDED(SystemD3D11::instance().createDevice(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &device, nullptr, &context)), "WARP device creation failed");
}

}
