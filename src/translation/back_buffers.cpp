#include "translation/back_buffers.hpp"

#include "platform/diagnostics.hpp"

#include <cassert>
#include <new>

namespace fallout76::dlssFrameGen {
namespace {

template <typename View>
bool viewReferencesResource(View* view, IUnknown* expectedIdentity) noexcept
{
    if (view == nullptr || expectedIdentity == nullptr)
        return false;

    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    Microsoft::WRL::ComPtr<IUnknown> resourceIdentity;
    return resource != nullptr && SUCCEEDED(resource.As(&resourceIdentity)) &&
        resourceIdentity.Get() == expectedIdentity;
}

// source is an ingress texture or an FG output, both parked in COMMON between uses
void recordCopyToSwapChainBuffer(
    ID3D12GraphicsCommandList* list,
    ID3D12Resource* source,
    ID3D12Resource* destination) noexcept
{
    D3D12_RESOURCE_BARRIER barriers[2]{};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.pResource = source;
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Transition.pResource = destination;
    barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(2, barriers);
    list->CopyResource(destination, source);
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    list->ResourceBarrier(2, barriers);
}

}

BackBuffers::BackBuffers(
    IDXGISwapChain4* swapChain,
    ID3D11Device* d3d11Device,
    ID3D11DeviceContext* immediateContext,
    ID3D12Device* d3d12Device,
    ID3D12CommandQueue* commandQueue)
    : swapChain_(swapChain),
      d3d11Device_(d3d11Device),
      immediateContext_(immediateContext),
      d3d12Device_(d3d12Device),
      commandQueue_(commandQueue)
{
}

HRESULT BackBuffers::create() noexcept
{
    if (swapChain_ == nullptr || d3d11Device_ == nullptr || immediateContext_ == nullptr ||
        d3d12Device_ == nullptr || commandQueue_ == nullptr) {
        return E_INVALIDARG;
    }

    HRESULT result = d3d11Device_.As(&d3d11Device5_);
    if (FAILED(result)) {
        diagnostics::writeError(L"Querying ID3D11Device5 for shared color ingress", result);
        return result;
    }
    result = immediateContext_.As(&immediateContext4_);
    if (FAILED(result)) {
        diagnostics::writeError(L"Querying ID3D11DeviceContext4 for shared color ingress", result);
        return result;
    }

    result = queueFence_.create(d3d12Device_.Get(), commandQueue_.Get());
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the shared-presenter copy queue fence", result);
        return result;
    }
    result = createSharedFence(readyFenceD3D12_, readyFenceD3D11_);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the shared-presenter ready fence", result);
        return result;
    }
    result = createSharedFence(releaseFenceD3D12_, releaseFenceD3D11_);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the shared-presenter release fence", result);
        return result;
    }

    result = createNativeBuffers();
    if (FAILED(result)) {
        diagnostics::writeError(L"Reading shared-presenter swap-chain buffers", result);
        return result;
    }

    const D3D12_RESOURCE_DESC resourceDesc = nativeBuffers_.front().resource->GetDesc();
    result = createGameBuffer(resourceDesc);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the stable D3D11 game buffer", result);
        return result;
    }
    result = createIngressSlots(resourceDesc);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the shared color ingress ring", result);
        return result;
    }

    return S_OK;
}

HRESULT BackBuffers::createSharedFence(
    Microsoft::WRL::ComPtr<ID3D12Fence>& d3d12Fence,
    Microsoft::WRL::ComPtr<ID3D11Fence>& d3d11Fence) noexcept
{
    HRESULT result = d3d12Device_->CreateFence(
        0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d3d12Fence));
    if (FAILED(result))
        return result;

    HANDLE sharedHandle = nullptr;
    result = d3d12Device_->CreateSharedHandle(
        d3d12Fence.Get(), nullptr, GENERIC_ALL, nullptr, &sharedHandle);
    if (FAILED(result)) {
        return result;
    }
    result = d3d11Device5_->OpenSharedFence(sharedHandle, IID_PPV_ARGS(&d3d11Fence));
    CloseHandle(sharedHandle);
    return result;
}

HRESULT BackBuffers::createGameBuffer(const D3D12_RESOURCE_DESC& resourceDesc) noexcept
{
    GameBuffer gameBuffer;
    gameBuffer.bindFlags = d3d11BindFlags();

    D3D11_TEXTURE2D_DESC description{};
    description.Width = static_cast<UINT>(resourceDesc.Width);
    description.Height = resourceDesc.Height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = resourceDesc.Format;
    description.SampleDesc = resourceDesc.SampleDesc;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = gameBuffer.bindFlags;
    HRESULT result = d3d11Device_->CreateTexture2D(
        &description, nullptr, &gameBuffer.d3d11Texture);
    if (FAILED(result))
        return result;

    result = gameBuffer.d3d11Texture.As(&gameBuffer.identity);
    if (FAILED(result))
        return result;

    gameBuffer_ = std::move(gameBuffer);
    return S_OK;
}

HRESULT BackBuffers::createIngressSlots(const D3D12_RESOURCE_DESC& resourceDesc) noexcept
{
    D3D11_TEXTURE2D_DESC description{};
    description.Width = static_cast<UINT>(resourceDesc.Width);
    description.Height = resourceDesc.Height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = resourceDesc.Format;
    description.SampleDesc = resourceDesc.SampleDesc;
    description.Usage = D3D11_USAGE_DEFAULT;
    // shared texture without SRV binding opens in D3D12 with DENY_SHADER_RESOURCE
    description.BindFlags = gameBuffer_.bindFlags | D3D11_BIND_SHADER_RESOURCE;
    description.MiscFlags =
        D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    std::array<IngressSlot, 4> slots;
    for (IngressSlot& slot : slots) {
        HRESULT result = d3d11Device_->CreateTexture2D(
            &description, nullptr, &slot.d3d11Texture);
        if (FAILED(result))
            return result;

        Microsoft::WRL::ComPtr<IDXGIResource1> sharedResource;
        result = slot.d3d11Texture.As(&sharedResource);
        if (FAILED(result))
            return result;

        HANDLE sharedHandle = nullptr;
        result = sharedResource->CreateSharedHandle(
            nullptr,
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
            nullptr,
            &sharedHandle);
        if (FAILED(result))
            return result;
        result = d3d12Device_->OpenSharedHandle(
            sharedHandle, IID_PPV_ARGS(&slot.d3d12Resource));
        CloseHandle(sharedHandle);
        if (FAILED(result))
            return result;
    }

    ingressSlots_ = std::move(slots);
    nextIngressSlot_ = 0;
    return S_OK;
}

HRESULT BackBuffers::createNativeBuffers() noexcept
{
    DXGI_SWAP_CHAIN_DESC desc{};
    HRESULT result = swapChain_->GetDesc(&desc);
    if (FAILED(result))
        return result;

    std::vector<NativeBuffer> nativeBuffers;
    try {
        nativeBuffers.reserve(desc.BufferCount);
        for (UINT index = 0; index < desc.BufferCount; ++index) {
            NativeBuffer buffer;
            result = swapChain_->GetBuffer(index, IID_PPV_ARGS(&buffer.resource));
            if (FAILED(result))
                return result;

            result = d3d12Device_->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(&buffer.copyAllocator));
            if (FAILED(result))
                return result;
            result = d3d12Device_->CreateCommandList(
                0,
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                buffer.copyAllocator.Get(),
                nullptr,
                IID_PPV_ARGS(&buffer.copyList));
            if (FAILED(result))
                return result;
            result = buffer.copyList->Close();
            if (FAILED(result))
                return result;
            nativeBuffers.push_back(std::move(buffer));
        }
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }

    if (nativeBuffers.empty())
        return DXGI_ERROR_INVALID_CALL;

    nativeBuffers_ = std::move(nativeBuffers);
    return S_OK;
}

HRESULT BackBuffers::get(UINT index, REFIID interfaceId, void** resource) noexcept
{
    if (resource == nullptr)
        return E_POINTER;
    *resource = nullptr;
    // d3d12 swap chain buffers have fixed identities, so buffer 0 is our own surface copied into the
    // presented buffer each present
    if (index != 0 || gameBuffer_.d3d11Texture == nullptr)
        return DXGI_ERROR_INVALID_CALL;
    return gameBuffer_.d3d11Texture->QueryInterface(interfaceId, resource);
}

HRESULT BackBuffers::renderTarget(ID3D11RenderTargetView** renderTarget) noexcept
{
    if (renderTarget == nullptr)
        return E_POINTER;
    *renderTarget = nullptr;
    if (gameBuffer_.d3d11Texture == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    if (gameBuffer_.renderTarget == nullptr) {
        const HRESULT result = d3d11Device_->CreateRenderTargetView(
            gameBuffer_.d3d11Texture.Get(), nullptr, &gameBuffer_.renderTarget);
        if (FAILED(result))
            return result;
    }
    return gameBuffer_.renderTarget.CopyTo(renderTarget);
}

void BackBuffers::unbindForPresent() noexcept
{
    if (gameBuffer_.d3d11Texture == nullptr)
        return;

    captureAndUnbindPipeline();
}

HRESULT BackBuffers::copyForPresent(UINT nativeIndex) noexcept
{
    std::scoped_lock lock(ingressMutex_, copyMutex_);
    if (gameBuffer_.d3d11Texture == nullptr || nativeIndex >= nativeBuffers_.size())
        return DXGI_ERROR_INVALID_CALL;

    NativeBuffer& nativeBuffer = nativeBuffers_[nativeIndex];
    if (nativeBuffer.copyFenceValue != 0) {
        const HRESULT waitResult = queueFence_.waitFor(nativeBuffer.copyFenceValue);
        if (FAILED(waitResult)) {
            diagnostics::writeError(L"Waiting to reuse a native copy buffer", waitResult);
            return waitResult;
        }
    }

    HRESULT result = nativeBuffer.copyAllocator->Reset();
    if (FAILED(result)) {
        diagnostics::writeError(L"Resetting the back-buffer copy allocator", result);
        return result;
    }
    result = nativeBuffer.copyList->Reset(nativeBuffer.copyAllocator.Get(), nullptr);
    if (FAILED(result)) {
        diagnostics::writeError(L"Resetting the back-buffer copy command list", result);
        return result;
    }

    IngressSlot& ingress = ingressSlots_[nextIngressSlot_];
    if (ingress.d3d11Texture == nullptr || ingress.d3d12Resource == nullptr)
        return E_UNEXPECTED;
    if (ingress.releaseFenceValue != 0) {
        assert(ingress.releaseFenceValue <= highestReleaseValueSubmitted_.load(std::memory_order_acquire));
        result = immediateContext4_->Wait(
            releaseFenceD3D11_.Get(), ingress.releaseFenceValue);
        if (FAILED(result)) {
            diagnostics::writeError(L"Waiting to reuse a shared color ingress slot", result);
            return result;
        }
    }

    immediateContext_->CopyResource(
        ingress.d3d11Texture.Get(), gameBuffer_.d3d11Texture.Get());
    const UINT64 readyFenceValue = nextReadyFenceValue_++;
    result = immediateContext4_->Signal(readyFenceD3D11_.Get(), readyFenceValue);
    if (FAILED(result)) {
        diagnostics::writeError(L"Signaling shared color ingress readiness", result);
        return result;
    }
    immediateContext_->Flush();
    result = commandQueue_->Wait(readyFenceD3D12_.Get(), readyFenceValue);
    if (FAILED(result)) {
        diagnostics::writeError(L"Waiting for shared color ingress readiness", result);
        return result;
    }

    recordCopyToSwapChainBuffer(
        nativeBuffer.copyList.Get(), ingress.d3d12Resource.Get(), nativeBuffer.resource.Get());
    result = nativeBuffer.copyList->Close();
    if (FAILED(result)) {
        diagnostics::writeError(L"Closing the back-buffer copy command list", result);
        return result;
    }

    ID3D12CommandList* commandLists[] = {nativeBuffer.copyList.Get()};
    commandQueue_->ExecuteCommandLists(1, commandLists);
    const UINT64 releaseFenceValue = nextReleaseFenceValue_++;
    highestReleaseValueSubmitted_.store(releaseFenceValue, std::memory_order_release);
    const HRESULT releaseResult = commandQueue_->Signal(
        releaseFenceD3D12_.Get(), releaseFenceValue);
    if (FAILED(releaseResult))
        diagnostics::writeError(L"Signaling shared color ingress release", releaseResult);

    const HRESULT copyFenceResult = queueFence_.signal(&nativeBuffer.copyFenceValue);
    if (FAILED(copyFenceResult))
        diagnostics::writeError(L"Signaling the shared-presenter copy fence", copyFenceResult);
    if (SUCCEEDED(releaseResult))
        ingress.releaseFenceValue = releaseFenceValue;
    nextIngressSlot_ = (nextIngressSlot_ + 1) % ingressSlots_.size();
    return FAILED(releaseResult) ? releaseResult : copyFenceResult;
}

HRESULT BackBuffers::stageForPresent(StagedCopy& copy, ID3D12Resource** color) noexcept
{
    copy = {};
    *color = nullptr;
    std::scoped_lock lock(ingressMutex_);
    if (gameBuffer_.d3d11Texture == nullptr)
        return DXGI_ERROR_INVALID_CALL;
    IngressSlot& ingress = ingressSlots_[nextIngressSlot_];
    if (ingress.d3d11Texture == nullptr || ingress.d3d12Resource == nullptr)
        return E_UNEXPECTED;
    HRESULT result = S_OK;
    if (ingress.releaseFenceValue != 0) {
        // wait can't be queued before the d3d12 signal that ends it
        assert(ingress.releaseFenceValue <= highestReleaseValueSubmitted_.load(std::memory_order_acquire));
        result = immediateContext4_->Wait(
            releaseFenceD3D11_.Get(), ingress.releaseFenceValue);
        if (FAILED(result))
            return result;
    }
    immediateContext_->CopyResource(
        ingress.d3d11Texture.Get(), gameBuffer_.d3d11Texture.Get());
    const UINT64 readyFenceValue = nextReadyFenceValue_++;
    result = immediateContext4_->Signal(readyFenceD3D11_.Get(), readyFenceValue);
    if (FAILED(result))
        return result;
    immediateContext_->Flush();

    // worker signals the release after the frame's last output copy; the d3d11 Wait comes 4 frames
    // later when this slot is staged again, by which time the signal is queued
    const UINT64 releaseFenceValue = nextReleaseFenceValue_++;
    ingress.releaseFenceValue = releaseFenceValue;
    nextIngressSlot_ = (nextIngressSlot_ + 1U) % ingressSlots_.size();
    copy.readyFence = readyFenceD3D12_.Get();
    copy.readyValue = readyFenceValue;
    copy.releaseFence = releaseFenceD3D12_.Get();
    copy.releaseValue = releaseFenceValue;
    *color = ingress.d3d12Resource.Get();
    return S_OK;
}

HRESULT BackBuffers::waitForStaged(
    const StagedCopy& copy,
    ID3D12CommandQueue* queue) noexcept
{
    if (!copy.recorded() || queue == nullptr)
        return E_INVALIDARG;
    return queue->Wait(copy.readyFence, copy.readyValue);
}

HRESULT BackBuffers::releaseStaged(const StagedCopy& copy) noexcept
{
    if (!copy.recorded())
        return E_INVALIDARG;
    UINT64 highest = highestReleaseValueSubmitted_.load(std::memory_order_relaxed);
    while (highest < copy.releaseValue &&
           !highestReleaseValueSubmitted_.compare_exchange_weak(
               highest, copy.releaseValue, std::memory_order_release, std::memory_order_relaxed)) {
    }
    return commandQueue_->Signal(copy.releaseFence, copy.releaseValue);
}

HRESULT BackBuffers::copyResourceForPresent(
    ID3D12Resource* source,
    UINT nativeIndex) noexcept
{
    std::scoped_lock lock(copyMutex_);
    if (source == nullptr || nativeIndex >= nativeBuffers_.size())
        return DXGI_ERROR_INVALID_CALL;
    NativeBuffer& nativeBuffer = nativeBuffers_[nativeIndex];
    if (nativeBuffer.copyFenceValue != 0) {
        const HRESULT waitResult = queueFence_.waitFor(nativeBuffer.copyFenceValue);
        if (FAILED(waitResult))
            return waitResult;
    }
    HRESULT result = nativeBuffer.copyAllocator->Reset();
    if (SUCCEEDED(result))
        result = nativeBuffer.copyList->Reset(nativeBuffer.copyAllocator.Get(), nullptr);
    if (FAILED(result))
        return result;

    recordCopyToSwapChainBuffer(nativeBuffer.copyList.Get(), source, nativeBuffer.resource.Get());
    result = nativeBuffer.copyList->Close();
    if (FAILED(result))
        return result;
    ID3D12CommandList* commandLists[] = {nativeBuffer.copyList.Get()};
    commandQueue_->ExecuteCommandLists(1, commandLists);
    return queueFence_.signal(&nativeBuffer.copyFenceValue);
}

HRESULT BackBuffers::copyReadiness(UINT nativeIndex) const noexcept
{
    std::scoped_lock lock(copyMutex_);
    if (nativeIndex >= nativeBuffers_.size())
        return DXGI_ERROR_INVALID_CALL;
    const UINT64 fenceValue = nativeBuffers_[nativeIndex].copyFenceValue;
    return fenceValue == 0 ? S_OK : queueFence_.completionStatus(fenceValue);
}

ID3D12Resource* BackBuffers::nativeResource(UINT nativeIndex) const noexcept
{
    return nativeIndex < nativeBuffers_.size()
        ? nativeBuffers_[nativeIndex].resource.Get()
        : nullptr;
}

void BackBuffers::restoreBindingsAfterPresent(bool restoreBindings) noexcept
{
    finishPipelineBindings(restoreBindings);
}

HRESULT BackBuffers::resizeNativeBuffers(IDXGISwapChain* presentedSwapChain) noexcept
{
    DXGI_SWAP_CHAIN_DESC desc{};
    HRESULT result = swapChain_->GetDesc(&desc);
    if (FAILED(result))
        return result;

    result = retirePresentResources();
    if (FAILED(result))
        return result;

    // fullscreen switch needs a flip-buffer resize, but the game may still bind its d3d11 texture,
    // so keep texture and RTV
    const HRESULT resizeResult = presentedSwapChain->ResizeBuffers(
        0, desc.BufferDesc.Width, desc.BufferDesc.Height, DXGI_FORMAT_UNKNOWN, desc.Flags);
    result = createNativeBuffers();
    if (SUCCEEDED(result))
        result = createIngressSlots(nativeBuffers_.front().resource->GetDesc());
    if (FAILED(resizeResult))
        diagnostics::writeError(L"Resizing shared-presenter fullscreen buffers", resizeResult);
    if (FAILED(result))
        diagnostics::writeError(
            L"Recreating shared-presenter buffers after fullscreen resize", result);
    return FAILED(resizeResult) ? resizeResult : result;
}

HRESULT BackBuffers::releaseForResize() noexcept
{
    finishPipelineBindings(false);
    immediateContext_->ClearState();
    const HRESULT result = retirePresentResources();
    if (FAILED(result)) {
        diagnostics::writeError(L"Waiting for shared-presenter work before resize", result);
        return result;
    }
    return S_OK;
}

HRESULT BackBuffers::restoreAfterFailedResize() noexcept
{
    HRESULT result = createNativeBuffers();
    if (SUCCEEDED(result))
        result = createIngressSlots(nativeBuffers_.front().resource->GetDesc());
    return result;
}

HRESULT BackBuffers::retirePresentResources() noexcept
{
    std::scoped_lock lock(ingressMutex_, copyMutex_);
    immediateContext_->Flush();
    const HRESULT result = queueFence_.wait();
    if (FAILED(result))
        return result;

    nativeBuffers_.clear();
    ingressSlots_ = {};
    nextIngressSlot_ = 0;
    return S_OK;
}

void BackBuffers::captureAndUnbindPipeline() noexcept
{
    finishPipelineBindings(false);

    std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> renderTargets{};
    ID3D11DepthStencilView* depthTarget = nullptr;
    immediateContext_->OMGetRenderTargets(
        static_cast<UINT>(renderTargets.size()), renderTargets.data(), &depthTarget);
    for (std::size_t index = 0; index < renderTargets.size(); ++index)
        pipelineBindings_.renderTargets[index].Attach(renderTargets[index]);
    pipelineBindings_.depthTarget.Attach(depthTarget);

    for (UINT index = 0; index < renderTargets.size(); ++index) {
        if (renderTargets[index] != nullptr)
            pipelineBindings_.outputUavStartSlot = index + 1;
    }

    const bool captureUavs =
        (gameBuffer_.bindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;
    std::array<ID3D11UnorderedAccessView*, D3D11_PS_CS_UAV_REGISTER_COUNT> outputUavs{};
    std::array<ID3D11UnorderedAccessView*, D3D11_PS_CS_UAV_REGISTER_COUNT> computeUavs{};
    const UINT outputUavCount = static_cast<UINT>(outputUavs.size()) -
        pipelineBindings_.outputUavStartSlot;
    if (captureUavs) {
        immediateContext_->OMGetRenderTargetsAndUnorderedAccessViews(
            0, nullptr, nullptr, pipelineBindings_.outputUavStartSlot,
            outputUavCount, outputUavs.data() + pipelineBindings_.outputUavStartSlot);
        for (std::size_t index = pipelineBindings_.outputUavStartSlot;
             index < outputUavs.size(); ++index) {
            pipelineBindings_.outputUavs[index].Attach(outputUavs[index]);
        }

        immediateContext_->CSGetUnorderedAccessViews(
            0, static_cast<UINT>(computeUavs.size()), computeUavs.data());
        for (std::size_t index = 0; index < computeUavs.size(); ++index)
            pipelineBindings_.computeUavs[index].Attach(computeUavs[index]);
    }

    bool changed = false;
    for (std::size_t index = 0; index < renderTargets.size(); ++index) {
        renderTargets[index] = pipelineBindings_.renderTargets[index].Get();
        if (viewReferencesResource(renderTargets[index], gameBuffer_.identity.Get())) {
            renderTargets[index] = nullptr;
            changed = true;
        }
    }
    if (captureUavs) {
        for (std::size_t index = 0; index < outputUavs.size(); ++index) {
            outputUavs[index] = pipelineBindings_.outputUavs[index].Get();
            if (viewReferencesResource(outputUavs[index], gameBuffer_.identity.Get())) {
                outputUavs[index] = nullptr;
                changed = true;
            }
        }
        for (std::size_t index = 0; index < computeUavs.size(); ++index) {
            computeUavs[index] = pipelineBindings_.computeUavs[index].Get();
            if (viewReferencesResource(computeUavs[index], gameBuffer_.identity.Get())) {
                computeUavs[index] = nullptr;
                changed = true;
            }
        }
    }

    if (!changed) {
        pipelineBindings_ = {};
        return;
    }

    pipelineBindings_.captured = true;
    pipelineBindings_.capturedUavs = captureUavs;
    immediateContext_->OMSetRenderTargets(
        static_cast<UINT>(renderTargets.size()), renderTargets.data(),
        pipelineBindings_.depthTarget.Get());
    if (captureUavs) {
        immediateContext_->OMSetRenderTargetsAndUnorderedAccessViews(
            D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr,
            pipelineBindings_.outputUavStartSlot, outputUavCount,
            outputUavs.data() + pipelineBindings_.outputUavStartSlot, nullptr);
        immediateContext_->CSSetUnorderedAccessViews(
            0, static_cast<UINT>(computeUavs.size()), computeUavs.data(), nullptr);
    }
}

void BackBuffers::finishPipelineBindings(bool restore) noexcept
{
    if (!pipelineBindings_.captured)
        return;

    if (restore) {
        std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> renderTargets{};
        for (std::size_t index = 0; index < renderTargets.size(); ++index)
            renderTargets[index] = pipelineBindings_.renderTargets[index].Get();
        immediateContext_->OMSetRenderTargets(
            static_cast<UINT>(renderTargets.size()), renderTargets.data(),
            pipelineBindings_.depthTarget.Get());
        if (pipelineBindings_.capturedUavs) {
            std::array<ID3D11UnorderedAccessView*, D3D11_PS_CS_UAV_REGISTER_COUNT>
                outputUavs{};
            std::array<ID3D11UnorderedAccessView*, D3D11_PS_CS_UAV_REGISTER_COUNT>
                computeUavs{};
            for (std::size_t index = 0; index < outputUavs.size(); ++index)
                outputUavs[index] = pipelineBindings_.outputUavs[index].Get();
            for (std::size_t index = 0; index < computeUavs.size(); ++index)
                computeUavs[index] = pipelineBindings_.computeUavs[index].Get();
            const UINT outputUavCount = static_cast<UINT>(outputUavs.size()) -
                pipelineBindings_.outputUavStartSlot;
            immediateContext_->OMSetRenderTargetsAndUnorderedAccessViews(
                D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr,
                pipelineBindings_.outputUavStartSlot, outputUavCount,
                outputUavs.data() + pipelineBindings_.outputUavStartSlot, nullptr);
            immediateContext_->CSSetUnorderedAccessViews(
                0, static_cast<UINT>(computeUavs.size()), computeUavs.data(), nullptr);
        }
    }
    pipelineBindings_ = {};
}

UINT BackBuffers::d3d11BindFlags() const noexcept
{
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swapChain_->GetDesc(&desc)))
        return D3D11_BIND_RENDER_TARGET;

    UINT bindFlags = 0;
    if ((desc.BufferUsage & DXGI_USAGE_RENDER_TARGET_OUTPUT) != 0)
        bindFlags |= D3D11_BIND_RENDER_TARGET;
    if ((desc.BufferUsage & DXGI_USAGE_SHADER_INPUT) != 0)
        bindFlags |= D3D11_BIND_SHADER_RESOURCE;
    if ((desc.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) != 0)
        bindFlags |= D3D11_BIND_UNORDERED_ACCESS;
    if (bindFlags == 0)
        bindFlags = D3D11_BIND_RENDER_TARGET;
    return bindFlags;
}

}
