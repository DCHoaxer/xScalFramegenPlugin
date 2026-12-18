#pragma once

#include <Windows.h>
#include <d3d12.h>
#include <wrl/client.h>

namespace fallout76::dlssFrameGen {

class QueueFence final {
public:
    QueueFence() = default;
    ~QueueFence();

    QueueFence(const QueueFence&) = delete;
    QueueFence& operator=(const QueueFence&) = delete;

    [[nodiscard]] HRESULT create(ID3D12Device* device, ID3D12CommandQueue* queue) noexcept;
    // returns a pending value even if the queue signal fails
    [[nodiscard]] HRESULT signal(UINT64* value) noexcept;
    [[nodiscard]] HRESULT completionStatus(UINT64 value) const noexcept;
    [[nodiscard]] ID3D12Fence* fence() const noexcept { return fence_.Get(); }
    // callers serialize signals and waits
    [[nodiscard]] HRESULT waitFor(UINT64 value, DWORD timeoutMilliseconds = 5000) noexcept;
    [[nodiscard]] HRESULT wait() noexcept;

private:
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    HANDLE event_ = nullptr;
    UINT64 nextValue_ = 1;
};

}
