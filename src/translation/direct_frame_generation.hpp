#pragma once

#include "config/upscaling_settings.hpp"
#include "fsr/fsr_runtime.hpp"
#include "streamline/frame_camera_constants.hpp"
#include "streamline/frame_generation_present.hpp"
#include "streamline/frame_generation_ui.hpp"
#include "translation/queue_fence.hpp"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>

struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

namespace fallout76::dlssFrameGen {

struct DirectFrameGenerationInput final {
    ID3D12Resource* color = nullptr;
    FrameGenerationSnapshotResources snapshots;
    FrameGenerationSubmission snapshotSubmission;
    // depth, mvec and HUD-less copies, submitted by the worker before generation
    StagedCopy snapshotCopy;
    StreamlineCameraConstants camera;
    FsrFrame fsr;
    std::uint64_t frameId = 0;
    float frameMilliseconds = 0.0f;
    bool reset = false;

    [[nodiscard]] bool valid() const noexcept;
};

struct GeneratedFrameBatch final {
    std::array<ID3D12Resource*, 5> generated{};
    std::uint32_t generatedCount = 0;
    ID3D12Resource* real = nullptr;
    ID3D12Fence* completionFence = nullptr;
    std::uint64_t completionValue = 0;
};

class DirectFrameGeneration final {
public:
    DirectFrameGeneration() = default;
    ~DirectFrameGeneration();

    DirectFrameGeneration(const DirectFrameGeneration&) = delete;
    DirectFrameGeneration& operator=(const DirectFrameGeneration&) = delete;

    // own direct queue so the next frame generates while this one's outputs present
    [[nodiscard]] HRESULT create(
        UpscalerBackend backend,
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& colorDescription,
        std::uint32_t requestedGeneratedFrames) noexcept;
    [[nodiscard]] ID3D12CommandQueue* queue() const noexcept { return queue_.Get(); }
    [[nodiscard]] HRESULT generate(
        std::size_t slotIndex,
        const DirectFrameGenerationInput& input,
        GeneratedFrameBatch& batch) noexcept;
    // non-generated frame: completion values cover the copies already on queue(), recycling waits
    // for them
    [[nodiscard]] HRESULT signalSubmitted(GeneratedFrameBatch& batch) noexcept;
    [[nodiscard]] HRESULT retire() noexcept;
    void shutdown() noexcept;
    [[nodiscard]] bool ready() const noexcept;
    [[nodiscard]] UpscalerBackend backend() const noexcept;
    // backend of the last created generator not yet shut down, or off
    [[nodiscard]] static UpscalerBackend activeBackend() noexcept;

private:
    struct CommandSlot final {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commandList;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 5> generated;
        Microsoft::WRL::ComPtr<ID3D12Resource> real;
        // NVIDIA only: HUD layer passed as DLSSG.UI, recorded on the slot's command list
        FrameGenerationUi ui;
        std::uint64_t fenceValue = 0;
    };

    [[nodiscard]] HRESULT createCommandSlots() noexcept;
    [[nodiscard]] HRESULT createOutputTexture(
        Microsoft::WRL::ComPtr<ID3D12Resource>& texture) noexcept;
    [[nodiscard]] HRESULT createRealTextures() noexcept;
    [[nodiscard]] HRESULT createGeneratedTextures(
        std::size_t slotIndex,
        std::uint32_t count) noexcept;
    [[nodiscard]] HRESULT createNvidia() noexcept;
    [[nodiscard]] HRESULT generateNvidia(
        CommandSlot& slot,
        const DirectFrameGenerationInput& input,
        std::uint32_t generatedCount,
        bool recomposeUserInterface) noexcept;
    [[nodiscard]] HRESULT generateFsr(
        CommandSlot& slot,
        const DirectFrameGenerationInput& input,
        std::uint32_t generatedCount) noexcept;
    void releaseNvidia() noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    std::array<CommandSlot, 4> slots_;
    QueueFence fence_;
    D3D12_RESOURCE_DESC colorDescription_{};
    UpscalerBackend backend_ = UpscalerBackend::off;
    std::uint32_t generatedCount_ = 0;
    NVSDK_NGX_Parameter* ngxCapabilities_ = nullptr;
    NVSDK_NGX_Parameter* ngxParameters_ = nullptr;
    NVSDK_NGX_Handle* ngxFeature_ = nullptr;
    bool ngxInitialized_ = false;
    bool uiLayerErrorLogged_ = false;
    // set in createNvidia(): preset C latched and provider implements it, so no UI layer
    bool presetCActive_ = false;
};

}
