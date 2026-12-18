#pragma once

#include "streamline/frame_generation_ui.hpp"
#include "streamline/streamline_frame_coordinator.hpp"
#include "translation/queue_fence.hpp"
#include "translation/staged_copy.hpp"

#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>

namespace fallout76::dlssFrameGen {

struct FrameGenerationIngressResource final {
    ID3D12Resource* resource = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    StreamlineExtent extent;

    [[nodiscard]] bool valid() const noexcept;
};

struct FrameGenerationIngressFrame final {
    FrameGenerationIngressResource depth;
    FrameGenerationIngressResource motionVectors;
    FrameGenerationIngressResource hudLessColor;
    ID3D12Fence* readyFence = nullptr;
    std::uint64_t readyValue = 0;
    ID3D12Fence* releaseFence = nullptr;
    std::uint64_t releaseValue = 0;
    std::uint32_t slotIndex = 0;

    [[nodiscard]] bool valid(bool hudLessColorRequired) const noexcept;
};

struct FrameGenerationSnapshotResources final {
    StreamlineD3D12Resource depth;
    StreamlineD3D12Resource motionVectors;
    StreamlineD3D12Resource hudLessColor;
};

struct FrameGenerationSubmission final {
    static constexpr std::size_t invalidSlot = std::numeric_limits<std::size_t>::max();

    std::size_t slot = invalidSlot;
    std::uint64_t serial = 0;

    [[nodiscard]] bool valid() const noexcept;
};

class FrameGenerationPresent final {
public:
    [[nodiscard]] HRESULT create(ID3D12Device* device, ID3D12CommandQueue* queue) noexcept;
    // stagedCopy: return the recorded copy, submitStaged sends it later
    [[nodiscard]] HRESULT copyIngress(
        const FrameGenerationIngressFrame& ingress,
        FrameGenerationSubmission& submission,
        FrameGenerationSnapshotResources& snapshots,
        bool hudLessColorRequired = true,
        StagedCopy* stagedCopy = nullptr) noexcept;
    [[nodiscard]] HRESULT submitStaged(
        const StagedCopy& copy,
        ID3D12CommandQueue* queue) noexcept;
    [[nodiscard]] HRESULT submit(
        StreamlineFrameCoordinator& coordinator,
        const FrameGenerationIngressFrame& ingress,
        const StreamlineD3D12Resource& backBuffer,
        bool recomposeUserInterface,
        FrameGenerationSubmission& submission) noexcept;
    [[nodiscard]] HRESULT completePresent(
        const FrameGenerationSubmission& submission,
        ID3D12Fence* inputsProcessingCompletionFence = nullptr,
        std::uint64_t inputsProcessingCompletionFenceValue = 0) noexcept;
    [[nodiscard]] HRESULT retire() noexcept;

private:
    struct SnapshotResource final {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        D3D12_RESOURCE_DESC description{};
    };

    struct SubmissionSlot final {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commandList;
        SnapshotResource depth;
        SnapshotResource motionVectors;
        SnapshotResource hudLessColor;
        FrameGenerationUi ui;
        UINT64 recycleFenceValue = 0;
        std::uint64_t serial = 0;
        bool awaitingPresent = false;
    };

    static constexpr std::size_t submissionSlotCount = 4;

    [[nodiscard]] HRESULT submitFrame(
        StreamlineFrameCoordinator* coordinator,
        const FrameGenerationIngressFrame& ingress,
        const StreamlineD3D12Resource* backBuffer,
        bool recomposeUserInterface,
        FrameGenerationSubmission& submission,
        FrameGenerationSnapshotResources* snapshots,
        bool hudLessColorRequired,
        StagedCopy* stagedCopy) noexcept;
    [[nodiscard]] HRESULT createSnapshot(
        ID3D12Resource* source,
        SnapshotResource& snapshot) noexcept;
    [[nodiscard]] HRESULT releaseIngress(
        const FrameGenerationIngressFrame& ingress,
        StagedCopy* stagedCopy) noexcept;
    [[nodiscard]] HRESULT recoverFailedSignal() noexcept;
    void waitForQueueIdle() noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    std::array<SubmissionSlot, submissionSlotCount> submissionSlots_;
    QueueFence fence_;
    std::size_t nextSubmissionSlot_ = 0;
    std::uint64_t nextSubmissionSerial_ = 1;
    UINT64 recoveryFenceValue_ = 0;
    bool signalFailed_ = false;
    std::mutex mutex_;
};

}
