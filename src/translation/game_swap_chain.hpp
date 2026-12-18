#pragma once

#include "translation/back_buffers.hpp"
#include "translation/direct_frame_generation.hpp"
#include "reshade/reshade_runtime.hpp"

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <cstdint>
#include <vector>

namespace fallout76::dlssFrameGen {

class TaaStreamlinePass;
class DlssTemporalPass;
class FsrRuntime;

// frames presented so far, generated ones included
[[nodiscard]] std::uint64_t outputFramesPresentedCount() noexcept;

enum class GameSwapChainMode {
    nativeD3D11,
    sharedD3D12Presenter,
};

struct GameSwapChainCreateInfo final {
    GameSwapChainMode mode = GameSwapChainMode::nativeD3D11;
    IDXGISwapChain* nativeSwapChain = nullptr;
    IDXGISwapChain* presentedSwapChain = nullptr;
    IDXGIFactory6* swapChainFactory = nullptr;
    ID3D11Device* d3d11Device = nullptr;
    ID3D11DeviceContext* immediateContext = nullptr;
    ID3D12Device* d3d12Device = nullptr;
    ID3D12Device* queueCreationDevice = nullptr;
    ID3D12CommandQueue* presentCommandQueue = nullptr;
    ID3D12CommandQueue* nativeCommandQueue = nullptr;
    bool ownsStreamlineSession = false;
    bool ownsFsrSession = false;
};

class GameSwapChain final : public IDXGISwapChain4 {
public:
    [[nodiscard]] static HRESULT creationStatus() noexcept;
    static HRESULT create(
        const GameSwapChainCreateInfo& createInfo,
        IDXGISwapChain** gameSwapChain) noexcept;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interfaceId, void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT dataSize, const void* data) override;
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* unknown) override;
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* dataSize, void* data) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID interfaceId, void** parent) override;
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID interfaceId, void** device) override;

    HRESULT STDMETHODCALLTYPE Present(UINT syncInterval, UINT flags) override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID interfaceId, void** surface) override;
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target) override;
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* desc) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(
        UINT bufferCount,
        UINT width,
        UINT height,
        DXGI_FORMAT format,
        UINT flags) override;
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* targetModeDesc) override;
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** output) override;
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* stats) override;
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* lastPresentCount) override;

    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) override;
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override;
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID interfaceId, void** window) override;
    HRESULT STDMETHODCALLTYPE Present1(
        UINT syncInterval,
        UINT flags,
        const DXGI_PRESENT_PARAMETERS* parameters) override;
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override;
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** output) override;
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* color) override;
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* color) override;
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override;
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* rotation) override;

    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override;
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override;
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT maximumLatency) override;
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* maximumLatency) override;
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override;
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* matrix) override;
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* matrix) override;

    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override;
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE colorSpace, UINT* support) override;
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE colorSpace) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(
        UINT bufferCount,
        UINT width,
        UINT height,
        DXGI_FORMAT format,
        UINT flags,
        const UINT* creationNodeMask,
        IUnknown* const* presentQueue) override;

    HRESULT STDMETHODCALLTYPE SetHDRMetaData(
        DXGI_HDR_METADATA_TYPE type,
        UINT size,
        void* metadata) override;

private:
    explicit GameSwapChain(const GameSwapChainCreateInfo& createInfo);
    ~GameSwapChain();

    [[nodiscard]] HRESULT createBackBuffers() noexcept;
    [[nodiscard]] HRESULT createDirectFrameGeneration() noexcept;
    [[nodiscard]] HRESULT startPresentationWorker() noexcept;
    void stopPresentationWorker() noexcept;
    // waits for the worker to go idle; timeout error otherwise, failed presents come through the
    // worker result
    [[nodiscard]] HRESULT drainPresentationWorker() noexcept;
    void releaseFsrFrameGenerationIfOff() noexcept;
    void clearPresentationWorkerError() noexcept;
    [[nodiscard]] HRESULT recreateDirectFrameGeneration() noexcept;
    // game thread, from present(): switches the DLSS-G preset if the user changed it and core can
    // relatch
    void applyFrameGenerationPresetChange() noexcept;
    [[nodiscard]] HRESULT rebuildNativeBuffers(IDXGISwapChain* swapChain) noexcept;
    [[nodiscard]] HRESULT presentDirect(
        UINT syncInterval,
        UINT flags,
        const DXGI_PRESENT_PARAMETERS* parameters) noexcept;
    void runFrameGeneration() noexcept;
    void runFramePacing() noexcept;
    [[nodiscard]] HRESULT submitStagedFrame(
        const StagedCopy& colorCopy,
        const DirectFrameGenerationInput& input,
        ID3D12CommandQueue* queue) noexcept;
    [[nodiscard]] HRESULT createNativeRenderTargets() noexcept;
    [[nodiscard]] HRESULT beginBufferResize() noexcept;
    [[nodiscard]] HRESULT finishBufferResize(HRESULT resizeResult) noexcept;
    [[nodiscard]] UINT sharedPresenterResizeFlags(UINT requestedFlags) const noexcept;
    [[nodiscard]] HRESULT retireGpuWork() noexcept;
    void detachCallbacks() noexcept;
    [[nodiscard]] HRESULT present(UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) noexcept;
    void logPresentResult(HRESULT result) noexcept;
    [[nodiscard]] UINT currentBackBufferIndex() const noexcept;
    void updateDlss() noexcept;
    static void temporalAaDraw(ID3D11DeviceContext* context, void* userData) noexcept;
    static bool postTaaDraw(
        ID3D11DeviceContext* context,
        ID3D11ShaderResourceView* sceneView,
        void* userData) noexcept;
    static void postTaaDrawCompleted(ID3D11DeviceContext* context, void* userData) noexcept;

    struct PresentationWorker;

    std::atomic<ULONG> referenceCount_{1};
    std::atomic<DWORD> presentationThreadId_{0};
    Microsoft::WRL::ComPtr<IDXGISwapChain> nativeSwapChain_;
    Microsoft::WRL::ComPtr<IDXGISwapChain> presentedSwapChain_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> nativeSwapChain1_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> presentedSwapChain1_;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> nativeSwapChain2_;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> nativeSwapChain3_;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> presentedSwapChain3_;
    Microsoft::WRL::ComPtr<IDXGISwapChain4> nativeSwapChain4_;
    Microsoft::WRL::ComPtr<IDXGISwapChain4> presentedSwapChain4_;
    Microsoft::WRL::ComPtr<IDXGIFactory6> swapChainFactory_;
    Microsoft::WRL::ComPtr<ID3D11Device> d3d11Device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediateContext_;
    Microsoft::WRL::ComPtr<ID3D12Device> d3d12Device_;
    Microsoft::WRL::ComPtr<ID3D12Device> queueCreationDevice_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> presentCommandQueue_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> nativeCommandQueue_;
    std::unique_ptr<BackBuffers> backBuffers_;
    std::unique_ptr<DirectFrameGeneration> directFrameGeneration_;
    // back-buffer desc directFrameGeneration_ was created for
    D3D12_RESOURCE_DESC directFrameGenerationColor_{};
    std::unique_ptr<PresentationWorker> presentationWorker_;
    std::vector<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>> nativeRenderTargets_;
    std::unique_ptr<TaaStreamlinePass> taaStreamlinePass_;
    std::unique_ptr<DlssTemporalPass> dlssPass_;
    ReShadeRuntime reshade_;
    FsrRuntime* fsr_ = nullptr;
    std::mutex presentMutex_;
    bool ownsStreamlineSession_ = false;
    bool ownsFsrSession_ = false;
    bool sharedD3D12Presenter_ = false;
    bool directFrameGenerationRequested_ = false;
    bool ownsFrameCapture_ = false;
    bool ownsDlssCallback_ = false;
    bool dlssSetupFailed_ = false;
    bool ownsTemporalAaCallback_ = false;
    bool ownsPostTaaCallback_ = false;
    bool getBufferLogged_ = false;
    bool presentLogged_ = false;
    bool syncIntervalNormalizedLogged_ = false;
    bool presentResultKnown_ = false;
    HRESULT previousPresentResult_ = S_OK;
    HRESULT backBufferStatus_ = E_FAIL;
};

}
