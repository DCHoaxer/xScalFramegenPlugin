#pragma once

#include "game/scene_camera.hpp"

#include "fsr/fsr_api.hpp"

#include <d3d12.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <atomic>

namespace fallout76::dlssFrameGen {

struct FsrResource final {
    ID3D12Resource* resource = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

struct FsrFrame final {
    SceneCamera camera;
    UINT renderWidth = 0;
    UINT renderHeight = 0;
    UINT displayWidth = 0;
    UINT displayHeight = 0;
    float frameMilliseconds = 0.0f;
    float viewSpaceToMeters = 1.0f;
    bool reset = false;
    UINT64 frameId = 0;
    FsrResource color;
    FsrResource depth;
    FsrResource motionVectors;
    FsrResource output;
};

class FsrRuntime final {
public:
    [[nodiscard]] static FsrRuntime& instance() noexcept;
    [[nodiscard]] static bool installed() noexcept;
    explicit FsrRuntime(const FsrApi& api) noexcept;

    [[nodiscard]] HRESULT start(ID3D12Device* device, ID3D12CommandQueue* queue) noexcept;
    [[nodiscard]] bool supportsFg() const noexcept;
    [[nodiscard]] bool hasSwapChain() const noexcept;
    [[nodiscard]] HRESULT lastResult() const noexcept;
    [[nodiscard]] HRESULT createSwapChain(IDXGIFactory* factory,
        const DXGI_SWAP_CHAIN_DESC& description, IDXGISwapChain** swapChain) noexcept;

    // caller owns command submission and must drain its queue before retire/shutdown
    [[nodiscard]] HRESULT prepareFg(ID3D12GraphicsCommandList* commandList,
        const FsrFrame& frame, IDXGISwapChain* swapChain,
        ID3D12Resource* hudlessColor) noexcept;
    [[nodiscard]] HRESULT generate(ID3D12GraphicsCommandList* commandList,
        const FsrFrame& frame, ID3D12Resource* hudlessColor,
        ID3D12Resource* const* outputs, std::uint32_t outputCount) noexcept;
    [[nodiscard]] HRESULT disableFg() noexcept;
    [[nodiscard]] bool hasFgContext() const noexcept;
    // frees the FG textures once FG is off; next generate/prepareFg recreates it.
    // direct dispatch only: drain the presenter and wait for the last dispatch queue first
    [[nodiscard]] HRESULT releaseFg() noexcept;
    [[nodiscard]] HRESULT retire() noexcept;
    // call after retire succeeded and presentation refs are released
    void shutdown() noexcept;

private:
    FsrRuntime() noexcept = default;
    [[nodiscard]] HRESULT load() noexcept;
    [[nodiscard]] HRESULT createFg(const FsrFrame& frame) noexcept;
    [[nodiscard]] HRESULT configureFg(ID3D12Resource* hudlessColor,
        UINT64 frameId, bool enabled, bool directDispatch = false) noexcept;

    FsrApi api_;
    HMODULE module_ = nullptr;
    bool injected_ = false;
    std::atomic_bool fgSupported_ = false;
    std::atomic_bool swapChainReady_ = false;
    bool retired_ = true;
    std::atomic<HRESULT> result_ = S_FALSE;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    void* fg_ = nullptr;
    void* swapChainContext_ = nullptr;
    IDXGISwapChain* swapChain_ = nullptr;
    DXGI_FORMAT swapChainFormat_ = DXGI_FORMAT_UNKNOWN;
    UINT fgWidth_ = 0;
    UINT fgHeight_ = 0;
    bool fgDepthInverted_ = false;
    UINT64 preparedFrame_ = 0;
    bool framePrepared_ = false;
    bool fgEnabled_ = false;
    bool directDispatch_ = false;
    bool firstPreparedFrameLogged_ = false;
};

}
