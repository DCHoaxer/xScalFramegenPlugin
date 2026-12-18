#pragma once

#include "translation/queue_fence.hpp"
#include "translation/staged_copy.hpp"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <mutex>
#include <vector>

namespace fallout76::dlssFrameGen {

class BackBuffers final {
public:
    BackBuffers(
        IDXGISwapChain4* swapChain,
        ID3D11Device* d3d11Device,
        ID3D11DeviceContext* immediateContext,
        ID3D12Device* d3d12Device,
        ID3D12CommandQueue* commandQueue);

    [[nodiscard]] HRESULT create() noexcept;
    [[nodiscard]] HRESULT get(UINT index, REFIID interfaceId, void** resource) noexcept;
    [[nodiscard]] HRESULT renderTarget(ID3D11RenderTargetView** renderTarget) noexcept;

    void unbindForPresent() noexcept;
    [[nodiscard]] HRESULT copyForPresent(UINT nativeIndex) noexcept;
    // copies the game frame into the next ingress texture; worker submits waitForStaged on the first
    // d3d12 use and releaseStaged after the last
    [[nodiscard]] HRESULT stageForPresent(StagedCopy& copy, ID3D12Resource** color) noexcept;
    [[nodiscard]] HRESULT waitForStaged(
        const StagedCopy& copy,
        ID3D12CommandQueue* queue) noexcept;
    [[nodiscard]] HRESULT releaseStaged(const StagedCopy& copy) noexcept;
    [[nodiscard]] HRESULT copyResourceForPresent(
        ID3D12Resource* source,
        UINT nativeIndex) noexcept;
    [[nodiscard]] HRESULT copyReadiness(UINT nativeIndex) const noexcept;
    [[nodiscard]] ID3D12Resource* nativeResource(UINT nativeIndex) const noexcept;
    void restoreBindingsAfterPresent(bool restoreBindings = true) noexcept;
    [[nodiscard]] HRESULT releaseForResize() noexcept;
    [[nodiscard]] HRESULT restoreAfterFailedResize() noexcept;
    [[nodiscard]] HRESULT resizeNativeBuffers(IDXGISwapChain* presentedSwapChain) noexcept;


private:
    struct GameBuffer final {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d11Texture;
        Microsoft::WRL::ComPtr<IUnknown> identity;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> renderTarget;
        UINT bindFlags = 0;
    };

    struct NativeBuffer final {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> copyAllocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> copyList;
        UINT64 copyFenceValue = 0;
    };

    struct IngressSlot final {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d11Texture;
        Microsoft::WRL::ComPtr<ID3D12Resource> d3d12Resource;
        UINT64 releaseFenceValue = 0;
    };

    struct PipelineBindings final {
        std::array<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>,
            D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> renderTargets;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depthTarget;
        std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>,
            D3D11_PS_CS_UAV_REGISTER_COUNT> outputUavs;
        std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>,
            D3D11_PS_CS_UAV_REGISTER_COUNT> computeUavs;
        UINT outputUavStartSlot = 0;
        bool captured = false;
        bool capturedUavs = false;
    };

    [[nodiscard]] UINT d3d11BindFlags() const noexcept;
    [[nodiscard]] HRESULT createSharedFence(
        Microsoft::WRL::ComPtr<ID3D12Fence>& d3d12Fence,
        Microsoft::WRL::ComPtr<ID3D11Fence>& d3d11Fence) noexcept;
    [[nodiscard]] HRESULT createGameBuffer(const D3D12_RESOURCE_DESC& resourceDesc) noexcept;
    [[nodiscard]] HRESULT createIngressSlots(const D3D12_RESOURCE_DESC& resourceDesc) noexcept;
    [[nodiscard]] HRESULT createNativeBuffers() noexcept;
    [[nodiscard]] HRESULT retirePresentResources() noexcept;
    void captureAndUnbindPipeline() noexcept;
    void finishPipelineBindings(bool restore) noexcept;

    Microsoft::WRL::ComPtr<IDXGISwapChain4> swapChain_;
    Microsoft::WRL::ComPtr<ID3D11Device> d3d11Device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediateContext_;
    Microsoft::WRL::ComPtr<ID3D11Device5> d3d11Device5_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> immediateContext4_;
    Microsoft::WRL::ComPtr<ID3D12Device> d3d12Device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> commandQueue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> readyFenceD3D12_;
    Microsoft::WRL::ComPtr<ID3D11Fence> readyFenceD3D11_;
    Microsoft::WRL::ComPtr<ID3D12Fence> releaseFenceD3D12_;
    Microsoft::WRL::ComPtr<ID3D11Fence> releaseFenceD3D11_;
    QueueFence queueFence_;
    GameBuffer gameBuffer_;
    std::vector<NativeBuffer> nativeBuffers_;
    std::array<IngressSlot, 4> ingressSlots_;
    PipelineBindings pipelineBindings_;
    std::size_t nextIngressSlot_ = 0;
    UINT64 nextReadyFenceValue_ = 1;
    UINT64 nextReleaseFenceValue_ = 1;
    // highest release value signaled; only debug asserts read it
    std::atomic<UINT64> highestReleaseValueSubmitted_{0};
    // ingressMutex_ is the ingress ring (game thread), copyMutex_ the native buffers and queueFence_
    // (worker), so a GPU wait in the worker doesn't block staging
    std::mutex ingressMutex_;
    mutable std::mutex copyMutex_;
};

}
