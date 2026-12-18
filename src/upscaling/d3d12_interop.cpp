#include "upscaling/d3d12_interop.hpp"

#include "platform/diagnostics.hpp"

#include <dxgi1_2.h>

namespace fallout76::dlssFrameGen {

D3D12Interop::~D3D12Interop()
{
    shutdown();
}

HRESULT D3D12Interop::initialize(ID3D11Device* device) noexcept
{
    if (device == nullptr)
        return E_INVALIDARG;
    if (device_ != nullptr)
        return S_OK;
    Microsoft::WRL::ComPtr<ID3D11Device5> d3d11Device;
    HRESULT result = device->QueryInterface(IID_PPV_ARGS(&d3d11Device));
    if (FAILED(result))
        return result;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    result = device->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    if (SUCCEEDED(result))
        result = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(result))
        return result;
    Microsoft::WRL::ComPtr<ID3D12Device> d3d12Device;
    result = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d3d12Device));
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the D3D12 upscaler device", result);
        return result;
    }
    D3D12_COMMAND_QUEUE_DESC queueDescription{};
    queueDescription.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    result = d3d12Device->CreateCommandQueue(&queueDescription, IID_PPV_ARGS(&queue));
    if (FAILED(result))
        return result;
    std::array<Slot, slotCount> slots;
    for (Slot& slot : slots) {
        result = d3d12Device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
        if (SUCCEEDED(result))
            result = d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                slot.allocator.Get(), nullptr, IID_PPV_ARGS(&slot.commandList));
        if (SUCCEEDED(result))
            result = slot.commandList->Close();
        if (FAILED(result))
            return result;
    }
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event == nullptr)
        return HRESULT_FROM_WIN32(GetLastError());
    d3d11Device_ = std::move(d3d11Device);
    device_ = std::move(d3d12Device);
    queue_ = std::move(queue);
    slots_ = std::move(slots);
    event_ = event;
    result = createSharedFence(readyD3d12_, readyD3d11_);
    if (SUCCEEDED(result))
        result = createSharedFence(doneD3d12_, doneD3d11_);
    if (FAILED(result))
        shutdown();
    return result;
}

bool D3D12Interop::waitIdle() noexcept
{
    if (timedOut_)
        return false;
    if (queue_ == nullptr || doneD3d12_ == nullptr || event_ == nullptr ||
        doneD3d12_->GetCompletedValue() >= doneValue_)
        return true;
    if (FAILED(doneD3d12_->SetEventOnCompletion(doneValue_, event_)) ||
        WaitForSingleObject(event_, 5000) != WAIT_OBJECT_0) {
        timedOut_ = true;
        diagnostics::writeFormat(L"D3D12 interop: work %llu did not finish in 5 seconds (completed %llu); "
            L"its D3D12 objects are kept until exit", doneValue_, doneD3d12_->GetCompletedValue());
        return false;
    }
    return true;
}

void D3D12Interop::release(SharedTexture& texture) noexcept
{
    if (timedOut_) {
        static_cast<void>(texture.d3d11.Detach());
        static_cast<void>(texture.d3d12.Detach());
    }
    texture = {};
}

void D3D12Interop::shutdown() noexcept
{
    if (!waitIdle()) {
        for (Slot& slot : slots_) {
            static_cast<void>(slot.allocator.Detach());
            static_cast<void>(slot.commandList.Detach());
        }
        static_cast<void>(readyD3d12_.Detach());
        static_cast<void>(readyD3d11_.Detach());
        static_cast<void>(doneD3d12_.Detach());
        static_cast<void>(doneD3d11_.Detach());
        static_cast<void>(queue_.Detach());
        static_cast<void>(device_.Detach());
        static_cast<void>(d3d11Device_.Detach());
        // The event may still be signaled by the D3D12 fence.
        event_ = nullptr;
    }
    timedOut_ = false;
    slots_ = {};
    readyD3d12_.Reset();
    readyD3d11_.Reset();
    doneD3d12_.Reset();
    doneD3d11_.Reset();
    queue_.Reset();
    device_.Reset();
    d3d11Device_.Reset();
    context4_.Reset();
    context4Source_ = nullptr;
    if (event_ != nullptr) {
        CloseHandle(event_);
        event_ = nullptr;
    }
    current_ = 0;
    readyValue_ = 0;
    doneValue_ = 0;
}

HRESULT D3D12Interop::createSharedFence(Microsoft::WRL::ComPtr<ID3D12Fence>& d3d12Fence,
    Microsoft::WRL::ComPtr<ID3D11Fence>& d3d11Fence) noexcept
{
    HRESULT result = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d3d12Fence));
    if (FAILED(result))
        return result;
    HANDLE handle = nullptr;
    result = device_->CreateSharedHandle(d3d12Fence.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
    if (FAILED(result))
        return result;
    result = d3d11Device_->OpenSharedFence(handle, IID_PPV_ARGS(&d3d11Fence));
    CloseHandle(handle);
    return result;
}

HRESULT D3D12Interop::prepare(UINT width, UINT height, DXGI_FORMAT format,
    bool unorderedAccess, SharedTexture& texture) noexcept
{
    if (device_ == nullptr || width == 0 || height == 0)
        return E_INVALIDARG;
    if (texture.d3d11 != nullptr && texture.width == width && texture.height == height &&
        texture.format == format)
        return S_OK;
    D3D11_TEXTURE2D_DESC description{};
    description.Width = width;
    description.Height = height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = format;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE |
        (unorderedAccess ? D3D11_BIND_UNORDERED_ACCESS : 0);
    description.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    SharedTexture created;
    HRESULT result = d3d11Device_->CreateTexture2D(&description, nullptr, &created.d3d11);
    if (FAILED(result))
        return result;
    Microsoft::WRL::ComPtr<IDXGIResource1> resource;
    result = created.d3d11.As(&resource);
    if (FAILED(result))
        return result;
    HANDLE handle = nullptr;
    result = resource->CreateSharedHandle(nullptr,
        DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
    if (FAILED(result))
        return result;
    result = device_->OpenSharedHandle(handle, IID_PPV_ARGS(&created.d3d12));
    CloseHandle(handle);
    if (FAILED(result))
        return result;
    if (unorderedAccess) {
        result = d3d11Device_->CreateUnorderedAccessView(created.d3d11.Get(), nullptr, &created.uav);
        if (FAILED(result))
            return result;
    }
    created.width = width;
    created.height = height;
    created.format = format;
    // The previous texture may still be read or written by submitted work.
    if (texture.d3d11 != nullptr)
        waitIdle();
    release(texture);
    texture = std::move(created);
    return S_OK;
}

HRESULT D3D12Interop::begin(ID3D12GraphicsCommandList** commandList) noexcept
{
    if (commandList == nullptr)
        return E_POINTER;
    *commandList = nullptr;
    if (device_ == nullptr)
        return E_UNEXPECTED;
    Slot& slot = slots_[current_];
    if (doneD3d12_->GetCompletedValue() < slot.fenceValue) {
        // polled, not waited on event_: an event for a timed-out wait would signal later and end the next wait early.
        const ULONGLONG deadline = GetTickCount64() + slotWaitMilliseconds;
        while (doneD3d12_->GetCompletedValue() < slot.fenceValue) {
            if (GetTickCount64() >= deadline)
                return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            Sleep(1);
        }
    }
    HRESULT result = slot.allocator->Reset();
    if (SUCCEEDED(result))
        result = slot.commandList->Reset(slot.allocator.Get(), nullptr);
    if (SUCCEEDED(result))
        *commandList = slot.commandList.Get();
    return result;
}

void D3D12Interop::abandon() noexcept
{
    if (slots_[current_].commandList != nullptr)
        static_cast<void>(slots_[current_].commandList->Close());
}

HRESULT D3D12Interop::submit(ID3D11DeviceContext* context) noexcept
{
    if (context == nullptr || device_ == nullptr)
        return E_INVALIDARG;
    // The reference keeps the context alive, so a new context cannot reuse
    // the cached address.
    HRESULT result = S_OK;
    if (context4_ == nullptr || context4Source_ != context) {
        Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4;
        result = context->QueryInterface(IID_PPV_ARGS(&context4));
        if (FAILED(result))
            return result;
        context4_ = std::move(context4);
        context4Source_ = context;
    }
    ID3D11DeviceContext4* const context4 = context4_.Get();
    Slot& slot = slots_[current_];
    result = slot.commandList->Close();
    if (FAILED(result))
        return result;
    result = context4->Signal(readyD3d11_.Get(), ++readyValue_);
    if (FAILED(result))
        return result;
    // D3D12 queue waits on a fence the driver signals only after the D3D11 work is submitted, so Flush first.
    context->Flush();
    result = queue_->Wait(readyD3d12_.Get(), readyValue_);
    if (FAILED(result))
        return result;
    ID3D12CommandList* lists[] = {slot.commandList.Get()};
    queue_->ExecuteCommandLists(1, lists);
    result = queue_->Signal(doneD3d12_.Get(), ++doneValue_);
    if (FAILED(result))
        return result;
    slot.fenceValue = doneValue_;
    current_ = (current_ + 1) % slots_.size();
    return context4->Wait(doneD3d11_.Get(), doneValue_);
}

HRESULT D3D12UpscaleTextures::inputTargets(UINT renderWidth, UINT renderHeight,
    SuperResolutionInputTargets& targets) noexcept
{
    targets = {};
    HRESULT result = interop_.prepare(renderWidth, renderHeight,
        DXGI_FORMAT_R16G16B16A16_FLOAT, true, color_);
    if (SUCCEEDED(result))
        result = interop_.prepare(renderWidth, renderHeight, DXGI_FORMAT_R32_FLOAT, true, depth_);
    if (SUCCEEDED(result))
        result = interop_.prepare(renderWidth, renderHeight, DXGI_FORMAT_R16G16_FLOAT, true, motion_);
    if (FAILED(result) || color_.uav == nullptr || depth_.uav == nullptr || motion_.uav == nullptr)
        return S_FALSE;
    targets.color = color_.d3d11.Get();
    targets.depth = depth_.d3d11.Get();
    targets.motion = motion_.d3d11.Get();
    targets.colorView = color_.uav.Get();
    targets.depthView = depth_.uav.Get();
    targets.motionView = motion_.uav.Get();
    return S_OK;
}

HRESULT D3D12UpscaleTextures::prepare(const SuperResolutionFrame& frame) noexcept
{
    D3D11_TEXTURE2D_DESC colorDescription{};
    frame.color->GetDesc(&colorDescription);
    HRESULT result = interop_.prepare(frame.renderWidth, frame.renderHeight,
        colorDescription.Format, false, color_);
    if (SUCCEEDED(result))
        result = interop_.prepare(frame.renderWidth, frame.renderHeight,
            DXGI_FORMAT_R32_FLOAT, false, depth_);
    if (SUCCEEDED(result))
        result = interop_.prepare(frame.renderWidth, frame.renderHeight,
            DXGI_FORMAT_R16G16_FLOAT, false, motion_);
    if (SUCCEEDED(result))
        result = interop_.prepare(frame.outputWidth, frame.outputHeight,
            DXGI_FORMAT_R16G16B16A16_FLOAT, true, output_);
    return result;
}

bool D3D12UpscaleTextures::contextMatches(const SuperResolutionFrame& frame) const noexcept
{
    return renderWidth_ == frame.renderWidth && renderHeight_ == frame.renderHeight &&
        outputWidth_ == frame.outputWidth && outputHeight_ == frame.outputHeight &&
        depthInverted_ == frame.depthInverted;
}

void D3D12UpscaleTextures::recordContext(const SuperResolutionFrame& frame) noexcept
{
    renderWidth_ = frame.renderWidth;
    renderHeight_ = frame.renderHeight;
    outputWidth_ = frame.outputWidth;
    outputHeight_ = frame.outputHeight;
    depthInverted_ = frame.depthInverted;
}

void D3D12UpscaleTextures::copyInputs(ID3D11DeviceContext* context,
    const SuperResolutionFrame& frame) noexcept
{
    if (frame.color != color_.d3d11.Get())
        context->CopyResource(color_.d3d11.Get(), frame.color);
    if (frame.depth != depth_.d3d11.Get())
        context->CopyResource(depth_.d3d11.Get(), frame.depth);
    if (frame.motion != motion_.d3d11.Get())
        context->CopyResource(motion_.d3d11.Get(), frame.motion);
}

void D3D12UpscaleTextures::shutdown() noexcept
{
    for (D3D12Interop::SharedTexture* texture : {&color_, &depth_, &motion_, &output_})
        interop_.release(*texture);
    interop_.shutdown();
    renderWidth_ = renderHeight_ = outputWidth_ = outputHeight_ = 0;
}

}
