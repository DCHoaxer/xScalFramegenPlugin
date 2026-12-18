#pragma once

#include "config/upscaling_settings.hpp"
#include "fsr/fsr_runtime.hpp"
#include "game/scene_camera.hpp"
#include "streamline/frame_generation_present.hpp"
#include "streamline/streamline_frame_coordinator.hpp"
#include "translation/direct_frame_generation.hpp"
#include "translation/queue_fence.hpp"

#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace fallout76::dlssFrameGen {

enum class FrameGenerationState : std::uint32_t {
    unavailable,
    disabled,
    waitingForTemporalAa,
    readyForPresent,
    active,
    failed,
};

struct FrameGenerationStatus final {
    FrameGenerationState state = FrameGenerationState::unavailable;
    HRESULT result = S_OK;
};

namespace frameGeneration {

[[nodiscard]] bool enabled() noexcept;
void setEnabled(bool enabled) noexcept;
[[nodiscard]] FrameGenerationStatus status() noexcept;

}

struct ReflexStatus final {
    bool available = false;
    bool enabled = false;
    bool requiredByFrameGeneration = false;
    HRESULT result = S_OK;
};

namespace reflex {
[[nodiscard]] ReflexStatus status() noexcept;
}

class TaaStreamlinePass final {
public:
    static HRESULT create(
        ID3D11DeviceContext* immediateContext,
        std::uint32_t outputWidth,
        std::uint32_t outputHeight,
        ID3D12Device* d3d12Device,
        ID3D12CommandQueue* commandQueue,
        bool directFrameGeneration,
        std::unique_ptr<TaaStreamlinePass>& pass) noexcept;

    ~TaaStreamlinePass();

    TaaStreamlinePass(const TaaStreamlinePass&) = delete;
    TaaStreamlinePass& operator=(const TaaStreamlinePass&) = delete;

    void afterTemporalAaDraw(ID3D11DeviceContext* context) noexcept;
    void beginPresentedFrame() noexcept;
    void beforePresent() noexcept;
    void afterPresent(HRESULT result) noexcept;
    [[nodiscard]] bool beginFrameGenerationPresent(
        ID3D12Resource* backBuffer, IDXGISwapChain* presentedSwapChain = nullptr) noexcept;
    void finishFrameGenerationPresent(HRESULT presentResult, bool presentStarted) noexcept;
    // staged color copy's ready fence is signaled after the other copies, so snapshots wait on it too
    [[nodiscard]] HRESULT stageDirectFrame(
        ID3D12Resource* color,
        const StagedCopy& colorCopy,
        DirectFrameGenerationInput& input) noexcept;
    [[nodiscard]] HRESULT submitDirectFrame(
        const StagedCopy& snapshotCopy,
        ID3D12CommandQueue* queue) noexcept;
    void finishDirectFrame(
        const DirectFrameGenerationInput& input,
        HRESULT result,
        ID3D12Fence* completionFence,
        std::uint64_t completionValue) noexcept;
    void reportDirectFrameFailure(HRESULT result) noexcept;
    [[nodiscard]] bool directFrameReady() const noexcept;
    [[nodiscard]] bool beforeFinalColorDraw(
        ID3D11DeviceContext* context,
        ID3D11ShaderResourceView* sceneView) noexcept;
    void afterFinalColorDraw(ID3D11DeviceContext* context) noexcept;
    [[nodiscard]] HRESULT retire() noexcept;
    [[nodiscard]] HRESULT beginResize() noexcept;
    void finishResize() noexcept;
    void setOutputSize(std::uint32_t width, std::uint32_t height) noexcept;

private:
    void resetAfterRelease() noexcept;
    TaaStreamlinePass(
        ID3D11DeviceContext* immediateContext,
        std::uint32_t outputWidth,
        std::uint32_t outputHeight,
        ID3D12Device* d3d12Device,
        ID3D12CommandQueue* commandQueue,
        bool directFrameGeneration) noexcept;

    struct IngressTexture final {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d11Resource;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> d3d11UnorderedAccess;
        Microsoft::WRL::ComPtr<ID3D12Resource> d3d12Resource;
        D3D11_TEXTURE2D_DESC description{};
    };

    struct IngressSlot final {
        IngressTexture depth;
        IngressTexture motionVectors;
        IngressTexture hudLessColor;
        UINT64 releaseValue = 0;
    };

    struct FrameCommandSlot final {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        UINT64 fenceValue = 0;
    };

    struct TemporalSignature final {
        std::uint32_t renderWidth = 0;
        std::uint32_t renderHeight = 0;
        std::uint32_t displayWidth = 0;
        std::uint32_t displayHeight = 0;
        DXGI_FORMAT colorFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT motionFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT sceneFormat = DXGI_FORMAT_UNKNOWN;
    };

    [[nodiscard]] HRESULT initialize() noexcept;
    void updateReflex() noexcept;
    void markRenderSubmission() noexcept;
    [[nodiscard]] HRESULT readFsrFrame(const StreamlineExtent& inputExtent) noexcept;
    [[nodiscard]] HRESULT recordFsrFrame(
        IDXGISwapChain* presentedSwapChain,
        ID3D12Resource* hudlessColor) noexcept;
    [[nodiscard]] HRESULT createSharedFence(
        Microsoft::WRL::ComPtr<ID3D12Fence>& d3d12Fence,
        Microsoft::WRL::ComPtr<ID3D11Fence>& d3d11Fence) noexcept;
    [[nodiscard]] HRESULT createDepthConversionShader() noexcept;
    [[nodiscard]] HRESULT createIngressTexture(
        const D3D11_TEXTURE2D_DESC& description,
        IngressTexture& texture) noexcept;
    [[nodiscard]] HRESULT prepareIngressSlot(
        const D3D11_TEXTURE2D_DESC& depthDescription,
        const D3D11_TEXTURE2D_DESC& motionDescription) noexcept;
    [[nodiscard]] HRESULT waitForD3d11Copies() noexcept;
    [[nodiscard]] HRESULT waitForIngressRelease(UINT64 value) noexcept;
    [[nodiscard]] HRESULT retireIngress() noexcept;
    void clearIngress() noexcept;
    [[nodiscard]] HRESULT copyDepthAndMotion(
        ID3D11ShaderResourceView* depth,
        const D3D11_TEXTURE2D_DESC& depthDescription,
        ID3D11Resource* motion,
        const D3D11_TEXTURE2D_DESC& motionDescription) noexcept;
    [[nodiscard]] HRESULT resetFrameCommandList(FrameCommandSlot*& slot) noexcept;
    [[nodiscard]] HRESULT executeFrameCommandList(FrameCommandSlot& slot) noexcept;
    [[nodiscard]] bool applyNvidiaFrameGenerationSettings(
        std::uint32_t multiplier,
        bool recomposeUserInterface) noexcept;
    void captureFrameGeneration(
        ID3D11ShaderResourceView* depth,
        const D3D11_TEXTURE2D_DESC& depthDescription,
        ID3D11Resource* motion,
        const D3D11_TEXTURE2D_DESC& motionDescription,
        const StreamlineExtent& inputExtent) noexcept;
    [[nodiscard]] HRESULT readFrameCamera(
        const StreamlineExtent& inputExtent,
        SceneCamera& camera,
        StreamlineCameraConstants& constants) noexcept;
    [[nodiscard]] bool temporalResetRequired(const SceneCamera& camera) const noexcept;
    void commitTemporalHistory(const SceneCamera& camera) noexcept;
    void stopFrameGeneration(HRESULT result, FrameGenerationState state) noexcept;
    void skipFrameGeneration(HRESULT result) noexcept;
    [[nodiscard]] bool hudlessColorRequired() const noexcept;
    void clearFrameGenerationFrame() noexcept;

    Microsoft::WRL::ComPtr<ID3D11Device> d3d11Device_;
    Microsoft::WRL::ComPtr<ID3D11Device5> d3d11Device5_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediateContext_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> immediateContext4_;
    Microsoft::WRL::ComPtr<ID3D12Device> d3d12Device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> commandQueue_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> depthConversionShader_;
    StreamlineFrameCoordinator coordinator_{0};
    UpscalerBackend backend_ = UpscalerBackend::off;
    bool streamlineStarted_ = false;
    bool streamlineFrameOpen_ = false;
    bool reflexMarkers_ = false;
    bool reflexPresentStarted_ = false;
    bool reflexSubmissionStarted_ = false;
    bool reflexOptionsApplied_ = false;
    NvidiaReflexMode appliedReflexMode_ = NvidiaReflexMode::off;
    bool appliedReflexRequired_ = false;
    bool reflexFailed_ = false;
    FsrFrame fsrFrame_;
    LARGE_INTEGER frameStartTime_{};
    LARGE_INTEGER timerFrequency_{};
    float frameMilliseconds_ = 16.6667f;
    static constexpr std::size_t ingressSlotCount = 4;
    std::array<IngressSlot, ingressSlotCount> ingressSlots_;
    Microsoft::WRL::ComPtr<ID3D12Fence> readyFenceD3d12_;
    Microsoft::WRL::ComPtr<ID3D11Fence> readyFenceD3d11_;
    Microsoft::WRL::ComPtr<ID3D12Fence> releaseFenceD3d12_;
    Microsoft::WRL::ComPtr<ID3D11Fence> releaseFenceD3d11_;
    HANDLE releaseEvent_ = nullptr;
    UINT64 nextReadyValue_ = 1;
    UINT64 nextReleaseValue_ = 1;
    std::size_t nextIngressSlot_ = 0;
    std::size_t currentIngressSlot_ = ingressSlotCount;
    bool ingressCopiesQueued_ = false;
    FrameGenerationPresent frameGenerationPresent_;
    FrameGenerationSubmission frameGenerationSubmission_;
    Microsoft::WRL::ComPtr<ID3D11Resource> pendingHudlessSource_;
    bool hudlessReady_ = false;
    static constexpr std::size_t frameCommandSlotCount = 3;
    std::array<FrameCommandSlot, frameCommandSlotCount> frameCommandSlots_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> frameCommandList_;
    std::size_t nextFrameCommandSlot_ = 0;
    StreamlineExtent frameGenerationInputExtent_;
    QueueFence queueFence_;
    bool queueFenceReady_ = false;
    StreamlineCameraConstants currentFrameConstants_;
    SceneCamera previousCamera_;
    TemporalSignature currentTemporalSignature_;
    TemporalSignature previousTemporalSignature_;
    std::uint64_t presentedFrameSequence_ = 0;
    std::uint64_t previousTemporalFrameSequence_ = 0;
    bool hasPreviousCamera_ = false;
    std::uint32_t targetWidth_ = 0;
    std::uint32_t targetHeight_ = 0;
    std::uint32_t frameIndex_ = 0;
    bool frameGenerationSettingsApplied_ = false;
    std::uint32_t frameGenerationSettingsMultiplier_ = 0;
    bool frameGenerationSettingsUiRecomposition_ = true;
    bool frameGenerationFrameStarted_ = false;
    bool frameGenerationFrameReady_ = false;
    std::uint32_t frameGenerationTokenIndex_ = 0;
    bool historyResetPending_ = true;
    std::uint32_t consecutiveBadStates_ = 0;
    bool resizePending_ = false;
    bool directFrameGeneration_ = false;
    bool failed_ = false;
    bool taaDrawHandledThisPresentedFrame_ = false;
    bool firstGeneratedFrameLogged_ = false;
};

}
