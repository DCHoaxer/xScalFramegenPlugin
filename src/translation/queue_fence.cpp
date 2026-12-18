#include "translation/queue_fence.hpp"

#include <limits>

namespace fallout76::dlssFrameGen {

QueueFence::~QueueFence()
{
    if (event_ != nullptr)
        CloseHandle(event_);
}

HRESULT QueueFence::create(ID3D12Device* device, ID3D12CommandQueue* queue) noexcept
{
    if (device == nullptr || queue == nullptr)
        return E_INVALIDARG;
    if (event_ != nullptr)
        return E_UNEXPECTED;

    device_ = device;
    queue_ = queue;
    HRESULT result = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(result))
        return result;

    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event_ == nullptr)
        return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}

HRESULT QueueFence::wait() noexcept
{
    if (queue_ == nullptr || fence_ == nullptr || event_ == nullptr)
        return E_UNEXPECTED;

    UINT64 value = 0;
    HRESULT result = signal(&value);
    if (FAILED(result))
        return result;

    return waitFor(value);
}

HRESULT QueueFence::signal(UINT64* value) noexcept
{
    if (value == nullptr)
        return E_POINTER;
    *value = 0;
    if (queue_ == nullptr || fence_ == nullptr)
        return E_UNEXPECTED;

    // work may already be submitted; keep the pending target even if Signal fails so 0 isn't read as
    // unused
    *value = nextValue_++;
    return queue_->Signal(fence_.Get(), *value);
}

HRESULT QueueFence::completionStatus(UINT64 value) const noexcept
{
    if (device_ == nullptr || fence_ == nullptr)
        return E_UNEXPECTED;

    const UINT64 completed = fence_->GetCompletedValue();
    if (completed == (std::numeric_limits<UINT64>::max)()) {
        const HRESULT reason = device_->GetDeviceRemovedReason();
        return FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED;
    }
    return completed >= value ? S_OK : S_FALSE;
}

HRESULT QueueFence::waitFor(UINT64 value, DWORD timeoutMilliseconds) noexcept
{
    if (fence_ == nullptr || event_ == nullptr)
        return E_UNEXPECTED;

    const ULONGLONG started = GetTickCount64();
    bool registered = false;
    for (;;) {
        const UINT64 completed = fence_->GetCompletedValue();
        if (completed == (std::numeric_limits<UINT64>::max)()) {
            const HRESULT reason = device_->GetDeviceRemovedReason();
            return FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED;
        }
        if (completed >= value)
            return S_OK;

        const ULONGLONG elapsed = GetTickCount64() - started;
        if (elapsed >= timeoutMilliseconds)
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        if (!registered) {
            const HRESULT result = fence_->SetEventOnCompletion(value, event_);
            if (FAILED(result))
                return result;
            registered = true;
        }

        const DWORD remaining = timeoutMilliseconds - static_cast<DWORD>(elapsed);
        const DWORD waitResult = WaitForSingleObject(event_, remaining);
        // a registration from an earlier timed-out wait can wake this event; only the fence value
        // proves completion
        if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_TIMEOUT)
            continue;
        if (waitResult == WAIT_FAILED)
            return HRESULT_FROM_WIN32(GetLastError());
        return E_FAIL;
    }
}

}
