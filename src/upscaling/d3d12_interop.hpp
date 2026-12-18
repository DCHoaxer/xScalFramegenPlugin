#pragma once

#include "upscaling/super_resolution_backend.hpp"

#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>

namespace fallout76::dlssFrameGen {

// D3D12 upscaler work for a D3D11 device, on the same adapter. Shared NT-handle textures
// carry the frame; two shared fences order D3D11 copies, D3D12 work and later D3D11 reads.
// shared textures stay in COMMON between APIs.
class D3D12Interop final {
public:
    struct SharedTexture final {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d11;
        Microsoft::WRL::ComPtr<ID3D12Resource> d3d12;
        // Set when the texture was created with unordered access.
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
        UINT width = 0;
        UINT height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };

    D3D12Interop() = default;
    ~D3D12Interop();
    D3D12Interop(const D3D12Interop&) = delete;
    D3D12Interop& operator=(const D3D12Interop&) = delete;

    [[nodiscard]] HRESULT initialize(ID3D11Device* device) noexcept;
    void shutdown() noexcept;
    // waits up to 5 s for submitted lists. false on timeout; D3D12 objects then live until
    // exit, since releasing them under unfinished work can block or crash.
    bool waitIdle() noexcept;
    // Releases a texture from prepare(), or keeps it alive after a timeout.
    void release(SharedTexture& texture) noexcept;
    [[nodiscard]] ID3D12Device* device() const noexcept { return device_.Get(); }
    // recreates `texture` when size/format differs. unorderedAccess adds a D3D11 UAV (outputs need it).
    [[nodiscard]] HRESULT prepare(UINT width, UINT height, DXGI_FORMAT format,
        bool unorderedAccess, SharedTexture& texture) noexcept;
    // Returns an open command list after the GPU has finished its previous use.
    [[nodiscard]] HRESULT begin(ID3D12GraphicsCommandList** commandList) noexcept;
    // makes the D3D12 queue wait on D3D11 work already recorded on `context`, executes, then makes later D3D11 work wait.
    [[nodiscard]] HRESULT submit(ID3D11DeviceContext* context) noexcept;
    // Closes the list from begin() without executing it, after a failed recording.
    void abandon() noexcept;

private:
    struct Slot final {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commandList;
        std::uint64_t fenceValue = 0;
    };

    [[nodiscard]] HRESULT createSharedFence(Microsoft::WRL::ComPtr<ID3D12Fence>& d3d12Fence,
        Microsoft::WRL::ComPtr<ID3D11Fence>& d3d11Fence) noexcept;

    Microsoft::WRL::ComPtr<ID3D11Device5> d3d11Device_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> readyD3d12_;
    Microsoft::WRL::ComPtr<ID3D11Fence> readyD3d11_;
    Microsoft::WRL::ComPtr<ID3D12Fence> doneD3d12_;
    Microsoft::WRL::ComPtr<ID3D11Fence> doneD3d11_;
    // begin() waits for the fence of the slot used slotCount submissions earlier.
    static constexpr std::size_t slotCount = 3;
    // How long begin() waits for that fence before the caller skips the frame.
    static constexpr ULONGLONG slotWaitMilliseconds = 50;
    std::array<Slot, slotCount> slots_;
    std::size_t current_ = 0;
    std::uint64_t readyValue_ = 0;
    std::uint64_t doneValue_ = 0;
    HANDLE event_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4_;
    ID3D11DeviceContext* context4Source_ = nullptr;
    bool timedOut_ = false;
};

// The shared textures and D3D12 submission that the FSR and XeSS backends use:
// three render-size inputs and a display-size output.
class D3D12UpscaleTextures final {
public:
    [[nodiscard]] D3D12Interop& interop() noexcept { return interop_; }
    [[nodiscard]] ID3D11Texture2D* output() const noexcept { return output_.d3d11.Get(); }
    [[nodiscard]] ID3D12Resource* colorResource() const noexcept { return color_.d3d12.Get(); }
    [[nodiscard]] ID3D12Resource* depthResource() const noexcept { return depth_.d3d12.Get(); }
    [[nodiscard]] ID3D12Resource* motionResource() const noexcept { return motion_.d3d12.Get(); }
    [[nodiscard]] ID3D12Resource* outputResource() const noexcept { return output_.d3d12.Get(); }

    // Creates the inputs with unordered access and returns S_OK with them in
    // `targets`; S_FALSE when a format has no unordered access view.
    [[nodiscard]] HRESULT inputTargets(UINT renderWidth, UINT renderHeight,
        SuperResolutionInputTargets& targets) noexcept;
    // Creates or resizes the four textures for `frame`.
    [[nodiscard]] HRESULT prepare(const SuperResolutionFrame& frame) noexcept;
    // True when the upscaler context was created for these sizes and depth
    // convention.
    [[nodiscard]] bool contextMatches(const SuperResolutionFrame& frame) const noexcept;
    void recordContext(const SuperResolutionFrame& frame) noexcept;
    // copies inputs into the shared ones unless the conversion already wrote them,
    // then runs `record` on a D3D12 list and submits. `record` returns the failure that stops the frame.
    template <class Record>
    [[nodiscard]] HRESULT run(ID3D11DeviceContext* context, const SuperResolutionFrame& frame,
        Record&& record) noexcept
    {
        copyInputs(context, frame);
        ID3D12GraphicsCommandList* commandList = nullptr;
        HRESULT result = interop_.begin(&commandList);
        if (FAILED(result))
            return result;
        result = record(commandList);
        if (FAILED(result)) {
            interop_.abandon();
            return result;
        }
        return interop_.submit(context);
    }
    // Releases the textures and the D3D12 objects. The caller destroys its
    // upscaler context first, after interop().waitIdle().
    void shutdown() noexcept;

private:
    void copyInputs(ID3D11DeviceContext* context, const SuperResolutionFrame& frame) noexcept;

    D3D12Interop interop_;
    D3D12Interop::SharedTexture color_;
    D3D12Interop::SharedTexture depth_;
    D3D12Interop::SharedTexture motion_;
    D3D12Interop::SharedTexture output_;
    std::uint32_t renderWidth_ = 0;
    std::uint32_t renderHeight_ = 0;
    std::uint32_t outputWidth_ = 0;
    std::uint32_t outputHeight_ = 0;
    bool depthInverted_ = false;
};

}
