#include "streamline/frame_generation_present.hpp"

#include <array>

namespace fallout76::dlssFrameGen {
namespace {

bool resourceContainsExtent(const FrameGenerationIngressResource& resource) noexcept
{
    if (resource.resource == nullptr || !resource.extent.valid())
        return false;
    const D3D12_RESOURCE_DESC description = resource.resource->GetDesc();
    if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
        return false;
    if (resource.extent.left > description.Width ||
        resource.extent.width > description.Width - resource.extent.left) {
        return false;
    }
    if (resource.extent.top > description.Height ||
        resource.extent.height > description.Height - resource.extent.top) {
        return false;
    }
    return true;
}

bool sameDescription(
    const D3D12_RESOURCE_DESC& left,
    const D3D12_RESOURCE_DESC& right) noexcept
{
    return left.Dimension == right.Dimension && left.Width == right.Width &&
        left.Height == right.Height && left.DepthOrArraySize == right.DepthOrArraySize &&
        left.MipLevels == right.MipLevels && left.Format == right.Format &&
        left.SampleDesc.Count == right.SampleDesc.Count &&
        left.SampleDesc.Quality == right.SampleDesc.Quality;
}

D3D12_RESOURCE_BARRIER transition(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

void recordCopy(
    ID3D12GraphicsCommandList* commandList,
    const FrameGenerationIngressResource& source,
    ID3D12Resource* destination) noexcept
{
    std::array<D3D12_RESOURCE_BARRIER, 2> begin = {
        transition(source.resource, source.state, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(destination, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    commandList->ResourceBarrier(static_cast<UINT>(begin.size()), begin.data());
    commandList->CopyResource(destination, source.resource);
    std::array<D3D12_RESOURCE_BARRIER, 2> finish = {
        transition(source.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, source.state),
        transition(destination, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON),
    };
    commandList->ResourceBarrier(static_cast<UINT>(finish.size()), finish.data());
}

}

bool FrameGenerationIngressResource::valid() const noexcept
{
    return resourceContainsExtent(*this);
}

bool FrameGenerationIngressFrame::valid(bool hudLessColorRequired) const noexcept
{
    if (!depth.valid() || !motionVectors.valid() || readyFence == nullptr || readyValue == 0 ||
        releaseFence == nullptr || releaseValue == 0 ||
        depth.state != D3D12_RESOURCE_STATE_COMMON ||
        motionVectors.state != D3D12_RESOURCE_STATE_COMMON ||
        depth.extent.width != motionVectors.extent.width ||
        depth.extent.height != motionVectors.extent.height) {
        return false;
    }
    if (hudLessColorRequired && !hudLessColor.valid())
        return false;
    return !hudLessColor.valid() || hudLessColor.state == D3D12_RESOURCE_STATE_COMMON;
}

bool FrameGenerationSubmission::valid() const noexcept
{
    return slot != invalidSlot && serial != 0;
}

HRESULT FrameGenerationPresent::create(ID3D12Device* device, ID3D12CommandQueue* queue) noexcept
{
    if (device == nullptr || queue == nullptr)
        return E_INVALIDARG;
    HRESULT result = S_OK;
    for (SubmissionSlot& slot : submissionSlots_) {
        result = device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
        if (FAILED(result))
            return result;
        result = device->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
            IID_PPV_ARGS(&slot.commandList));
        if (FAILED(result))
            return result;
        result = slot.commandList->Close();
        if (FAILED(result))
            return result;
        result = slot.ui.create(device);
        if (FAILED(result))
            return result;
    }
    result = fence_.create(device, queue);
    if (FAILED(result))
        return result;
    device_ = device;
    queue_ = queue;
    return S_OK;
}

HRESULT FrameGenerationPresent::createSnapshot(
    ID3D12Resource* source,
    SnapshotResource& snapshot) noexcept
{
    if (source == nullptr || device_ == nullptr)
        return E_INVALIDARG;
    D3D12_RESOURCE_DESC description = source->GetDesc();
    if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        description.Width == 0 || description.Height == 0 ||
        description.DepthOrArraySize == 0 || description.MipLevels == 0) {
        return E_INVALIDARG;
    }
    if (snapshot.resource != nullptr && sameDescription(snapshot.description, description))
        return S_OK;

    description.Alignment = 0;
    description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    description.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heapProperties.CreationNodeMask = 1;
    heapProperties.VisibleNodeMask = 1;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    const HRESULT result = device_->CreateCommittedResource(
        &heapProperties,
        D3D12_HEAP_FLAG_NONE,
        &description,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(&resource));
    if (FAILED(result))
        return result;
    snapshot.resource = std::move(resource);
    snapshot.description = description;
    return S_OK;
}

HRESULT FrameGenerationPresent::releaseIngress(
    const FrameGenerationIngressFrame& ingress,
    StagedCopy* stagedCopy) noexcept
{
    if (queue_ == nullptr || ingress.readyFence == nullptr || ingress.readyValue == 0 ||
        ingress.releaseFence == nullptr || ingress.releaseValue == 0) {
        return E_INVALIDARG;
    }
    // staged release goes through the worker too, else it could pass a lower value not yet submitted
    if (stagedCopy != nullptr) {
        *stagedCopy = {};
        stagedCopy->readyFence = ingress.readyFence;
        stagedCopy->readyValue = ingress.readyValue;
        stagedCopy->releaseFence = ingress.releaseFence;
        stagedCopy->releaseValue = ingress.releaseValue;
        return S_OK;
    }
    // next D3D11 Wait already expects this value, so signal even if the ready wait failed
    const HRESULT waitResult = queue_->Wait(ingress.readyFence, ingress.readyValue);
    const HRESULT signalResult = queue_->Signal(ingress.releaseFence, ingress.releaseValue);
    return FAILED(waitResult) ? waitResult : signalResult;
}

void FrameGenerationPresent::waitForQueueIdle() noexcept
{
    UINT64 submittedFenceValue = 0;
    if (SUCCEEDED(fence_.signal(&submittedFenceValue)))
        static_cast<void>(fence_.waitFor(submittedFenceValue));
}

HRESULT FrameGenerationPresent::recoverFailedSignal() noexcept
{
    if (!signalFailed_)
        return S_OK;
    HRESULT result = fence_.signal(&recoveryFenceValue_);
    if (FAILED(result))
        return result;
    result = fence_.waitFor(recoveryFenceValue_);
    if (FAILED(result))
        return result;
    for (SubmissionSlot& slot : submissionSlots_)
        slot.recycleFenceValue = 0;
    signalFailed_ = false;
    return S_OK;
}

HRESULT FrameGenerationPresent::copyIngress(
    const FrameGenerationIngressFrame& ingress,
    FrameGenerationSubmission& submission,
    FrameGenerationSnapshotResources& snapshots,
    bool hudLessColorRequired,
    StagedCopy* stagedCopy) noexcept
{
    std::scoped_lock lock(mutex_);
    return submitFrame(
        nullptr, ingress, nullptr, false, submission, &snapshots, hudLessColorRequired,
        stagedCopy);
}

HRESULT FrameGenerationPresent::submitStaged(
    const StagedCopy& copy,
    ID3D12CommandQueue* queue) noexcept
{
    std::scoped_lock lock(mutex_);
    if (queue_ == nullptr || queue == nullptr || !copy.recorded())
        return E_INVALIDARG;
    // next D3D11 Wait expects this release, so signal even when the copy is skipped
    const HRESULT waitResult = queue->Wait(copy.readyFence, copy.readyValue);
    if (SUCCEEDED(waitResult) && copy.commandList != nullptr)
        queue->ExecuteCommandLists(1, &copy.commandList);
    HRESULT result = queue->Signal(copy.releaseFence, copy.releaseValue);
    if (FAILED(result) && queue == queue_.Get())
        waitForQueueIdle();
    return FAILED(waitResult) ? waitResult : result;
}

HRESULT FrameGenerationPresent::submit(
    StreamlineFrameCoordinator& coordinator,
    const FrameGenerationIngressFrame& ingress,
    const StreamlineD3D12Resource& backBuffer,
    bool recomposeUserInterface,
    FrameGenerationSubmission& submission) noexcept
{
    std::scoped_lock lock(mutex_);
    return submitFrame(
        &coordinator,
        ingress,
        &backBuffer,
        recomposeUserInterface,
        submission,
        nullptr,
        recomposeUserInterface,
        nullptr);
}

HRESULT FrameGenerationPresent::submitFrame(
    StreamlineFrameCoordinator* coordinator,
    const FrameGenerationIngressFrame& ingress,
    const StreamlineD3D12Resource* backBuffer,
    bool recomposeUserInterface,
    FrameGenerationSubmission& submission,
    FrameGenerationSnapshotResources* snapshots,
    bool hudLessColorRequired,
    StagedCopy* stagedCopy) noexcept
{
    submission = {};
    if (stagedCopy != nullptr)
        *stagedCopy = {};
    if (snapshots != nullptr)
        *snapshots = {};
    if (device_ == nullptr || queue_ == nullptr || !ingress.valid(hudLessColorRequired) ||
        (coordinator != nullptr && (backBuffer == nullptr || !backBuffer->valid()))) {
        return E_INVALIDARG;
    }

    HRESULT result = recoverFailedSignal();
    if (FAILED(result)) {
        const HRESULT releaseResult = releaseIngress(ingress, stagedCopy);
        return FAILED(releaseResult) ? releaseResult : result;
    }
    SubmissionSlot& slot = submissionSlots_[nextSubmissionSlot_];
    if (slot.awaitingPresent) {
        const HRESULT releaseResult = releaseIngress(ingress, stagedCopy);
        return FAILED(releaseResult) ? releaseResult : E_PENDING;
    }
    if (slot.recycleFenceValue != 0) {
        result = fence_.waitFor(slot.recycleFenceValue);
        if (FAILED(result)) {
            const HRESULT releaseResult = releaseIngress(ingress, stagedCopy);
            return FAILED(releaseResult) ? releaseResult : result;
        }
    }

    result = createSnapshot(ingress.depth.resource, slot.depth);
    if (SUCCEEDED(result))
        result = createSnapshot(ingress.motionVectors.resource, slot.motionVectors);
    if (SUCCEEDED(result) && ingress.hudLessColor.valid())
        result = createSnapshot(ingress.hudLessColor.resource, slot.hudLessColor);
    if (FAILED(result)) {
        const HRESULT releaseResult = releaseIngress(ingress, stagedCopy);
        return FAILED(releaseResult) ? releaseResult : result;
    }

    result = slot.allocator->Reset();
    if (SUCCEEDED(result))
        result = slot.commandList->Reset(slot.allocator.Get(), nullptr);
    if (FAILED(result)) {
        const HRESULT releaseResult = releaseIngress(ingress, stagedCopy);
        return FAILED(releaseResult) ? releaseResult : result;
    }

    recordCopy(slot.commandList.Get(), ingress.depth, slot.depth.resource.Get());
    recordCopy(slot.commandList.Get(), ingress.motionVectors, slot.motionVectors.resource.Get());
    if (ingress.hudLessColor.valid()) {
        recordCopy(
            slot.commandList.Get(), ingress.hudLessColor, slot.hudLessColor.resource.Get());
    }

    StreamlineFrameResources resources;
    resources.depth = {
        slot.depth.resource.Get(), D3D12_RESOURCE_STATE_COMMON, ingress.depth.extent};
    resources.motionVectors = {
        slot.motionVectors.resource.Get(),
        D3D12_RESOURCE_STATE_COMMON,
        ingress.motionVectors.extent,
    };
    if (ingress.hudLessColor.valid()) {
        resources.hudLessColor = {
            slot.hudLessColor.resource.Get(),
            D3D12_RESOURCE_STATE_COMMON,
            ingress.hudLessColor.extent,
        };
    }
    if (snapshots != nullptr) {
        snapshots->depth = resources.depth;
        snapshots->motionVectors = resources.motionVectors;
        snapshots->hudLessColor = resources.hudLessColor;
    }

    StreamlineFrameResult tagResult = StreamlineFrameResult::completed;
    if (coordinator != nullptr) {
        resources.backBuffer = *backBuffer;
        if (recomposeUserInterface) {
            result = slot.ui.record(
                slot.commandList.Get(),
                resources.backBuffer.resource,
                resources.hudLessColor.resource);
            if (SUCCEEDED(result)) {
                resources.uiColorAndAlpha = {
                    slot.ui.uiColorAndAlpha(),
                    D3D12_RESOURCE_STATE_COMMON,
                    resources.backBuffer.extent,
                };
            }
        }
        if (SUCCEEDED(result)) {
            tagResult = coordinator->tagFrameGenerationResources(
                resources, slot.commandList.Get());
        }
    }

    const HRESULT closeResult = slot.commandList->Close();
    if (FAILED(result) || FAILED(closeResult) ||
        tagResult != StreamlineFrameResult::completed) {
        const HRESULT releaseResult = releaseIngress(ingress, stagedCopy);
        if (FAILED(releaseResult))
            return releaseResult;
        if (FAILED(result))
            return result;
        return FAILED(closeResult) ? closeResult : E_FAIL;
    }

    if (stagedCopy != nullptr) {
        stagedCopy->readyFence = ingress.readyFence;
        stagedCopy->readyValue = ingress.readyValue;
        stagedCopy->commandList = slot.commandList.Get();
        stagedCopy->releaseFence = ingress.releaseFence;
        stagedCopy->releaseValue = ingress.releaseValue;
    } else {
        result = queue_->Wait(ingress.readyFence, ingress.readyValue);
        if (FAILED(result)) {
            const HRESULT releaseResult = releaseIngress(ingress, stagedCopy);
            return FAILED(releaseResult) ? releaseResult : result;
        }
        ID3D12CommandList* lists[] = {slot.commandList.Get()};
        queue_->ExecuteCommandLists(1, lists);
        result = queue_->Signal(ingress.releaseFence, ingress.releaseValue);
        if (FAILED(result)) {
            waitForQueueIdle();
            return result;
        }
    }

    slot.serial = nextSubmissionSerial_++;
    slot.awaitingPresent = true;
    submission.slot = nextSubmissionSlot_;
    submission.serial = slot.serial;
    nextSubmissionSlot_ = (nextSubmissionSlot_ + 1U) % submissionSlots_.size();
    return S_OK;
}

HRESULT FrameGenerationPresent::completePresent(
    const FrameGenerationSubmission& submission,
    ID3D12Fence* inputsProcessingCompletionFence,
    std::uint64_t inputsProcessingCompletionFenceValue) noexcept
{
    std::scoped_lock lock(mutex_);
    if (!submission.valid() || submission.slot >= submissionSlots_.size() || queue_ == nullptr)
        return E_INVALIDARG;
    SubmissionSlot& slot = submissionSlots_[submission.slot];
    if (!slot.awaitingPresent || slot.serial != submission.serial)
        return E_INVALIDARG;

    HRESULT waitResult = S_OK;
    if (inputsProcessingCompletionFenceValue != 0) {
        if (inputsProcessingCompletionFence == nullptr)
            return E_INVALIDARG;
        waitResult = queue_->Wait(
            inputsProcessingCompletionFence,
            inputsProcessingCompletionFenceValue);
    }

    // give the slot back on failure too, or retire() returns E_PENDING on every later resize
    const HRESULT signalResult = fence_.signal(&slot.recycleFenceValue);
    signalFailed_ = FAILED(signalResult);
    slot.awaitingPresent = false;
    return FAILED(waitResult) ? waitResult : signalResult;
}

HRESULT FrameGenerationPresent::retire() noexcept
{
    std::scoped_lock lock(mutex_);
    if (device_ == nullptr || queue_ == nullptr)
        return S_OK;
    for (const SubmissionSlot& slot : submissionSlots_) {
        if (slot.awaitingPresent)
            return E_PENDING;
    }
    HRESULT result = recoverFailedSignal();
    if (FAILED(result))
        return result;
    result = fence_.wait();
    if (FAILED(result))
        return result;
    for (SubmissionSlot& slot : submissionSlots_)
        slot.recycleFenceValue = 0;
    return S_OK;
}

}
