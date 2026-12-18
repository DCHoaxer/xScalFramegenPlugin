#pragma once

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <cstdint>
#include <string>

namespace fallout76::dlssFrameGen {

enum class StreamlineRenderApi {
    d3d11,
    d3d12,
};

struct StreamlineFeatureSupport final {
    bool frameGeneration = false;
    bool reflex = false;
    bool pcl = false;
    bool reflexLowLatencyAvailable = false;
    bool frameGenerationDriverOutdated = false;
    std::uint32_t driverVersionMajor = 0;
    std::uint32_t driverVersionMinor = 0;
    std::uint32_t driverVersionBuild = 0;
};

struct StreamlineFeatureRequest final {
    bool frameGeneration = true;
    bool reflex = true;
};

struct StreamlineFrameApi;

class StreamlineRuntime final {
public:
    static StreamlineRuntime& instance() noexcept;
    [[nodiscard]] bool start(
        StreamlineRenderApi renderApi,
        StreamlineFeatureRequest features = {}) noexcept;
    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] StreamlineRenderApi renderApi() const noexcept;
    [[nodiscard]] StreamlineFeatureSupport featureSupport() const noexcept;
    [[nodiscard]] static std::wstring lastProblem();
    [[nodiscard]] bool readFrameApi(StreamlineFrameApi& api) const noexcept;

    [[nodiscard]] HRESULT deviceForQueue(
        ID3D12Device* nativeDevice,
        ID3D12Device** device) noexcept;
    [[nodiscard]] HRESULT factoryForSwapChain(
        IDXGIFactory6* nativeFactory,
        IDXGIFactory6** factory) noexcept;
    [[nodiscard]] HRESULT swapChainForPresent(
        IDXGISwapChain* nativeSwapChain,
        IDXGISwapChain** swapChain) noexcept;
    [[nodiscard]] HRESULT nativeCommandQueue(
        ID3D12CommandQueue* presentedCommandQueue,
        ID3D12CommandQueue** nativeCommandQueue) noexcept;
    [[nodiscard]] HRESULT setD3D11Device(ID3D11Device* device) noexcept;
    [[nodiscard]] HRESULT setD3D12Device(ID3D12Device* device) noexcept;

    void shutdown() noexcept;

private:
    StreamlineRuntime() noexcept;
    ~StreamlineRuntime() = default;

    StreamlineRuntime(const StreamlineRuntime&) = delete;
    StreamlineRuntime& operator=(const StreamlineRuntime&) = delete;

    [[nodiscard]] HRESULT setD3DDevice(IUnknown* device, LUID adapterLuid) noexcept;

    struct Implementation;
    Implementation* implementation_ = nullptr;
};

}
