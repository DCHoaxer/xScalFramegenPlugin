#pragma once

#include <d3d12.h>
#include <wrl.h>

class FailingSignalQueue final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, ID3D12CommandQueue> {
public:
    explicit FailingSignalQueue(ID3D12CommandQueue* queue) : queue_(queue) {}

    bool failNextSignal = false;
    UINT signalCalls = 0;

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override
    {
        return queue_->GetPrivateData(name, size, data);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override
    {
        return queue_->SetPrivateData(name, size, data);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* data) override
    {
        return queue_->SetPrivateDataInterface(name, data);
    }

    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override
    {
        return queue_->SetName(name);
    }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID interfaceId, void** device) override
    {
        return queue_->GetDevice(interfaceId, device);
    }

    void STDMETHODCALLTYPE UpdateTileMappings(ID3D12Resource* resource, UINT regionCount,
        const D3D12_TILED_RESOURCE_COORDINATE* coordinates, const D3D12_TILE_REGION_SIZE* sizes,
        ID3D12Heap* heap, UINT rangeCount, const D3D12_TILE_RANGE_FLAGS* rangeFlags,
        const UINT* heapOffsets, const UINT* tileCounts, D3D12_TILE_MAPPING_FLAGS flags) override
    {
        queue_->UpdateTileMappings(resource, regionCount, coordinates, sizes, heap, rangeCount,
            rangeFlags, heapOffsets, tileCounts, flags);
    }

    void STDMETHODCALLTYPE CopyTileMappings(ID3D12Resource* destination,
        const D3D12_TILED_RESOURCE_COORDINATE* destinationCoordinate, ID3D12Resource* source,
        const D3D12_TILED_RESOURCE_COORDINATE* sourceCoordinate,
        const D3D12_TILE_REGION_SIZE* size, D3D12_TILE_MAPPING_FLAGS flags) override
    {
        queue_->CopyTileMappings(destination, destinationCoordinate, source, sourceCoordinate,
            size, flags);
    }

    void STDMETHODCALLTYPE ExecuteCommandLists(UINT count, ID3D12CommandList* const* lists) override
    {
        queue_->ExecuteCommandLists(count, lists);
    }

    void STDMETHODCALLTYPE SetMarker(UINT metadata, const void* data, UINT size) override
    {
        queue_->SetMarker(metadata, data, size);
    }

    void STDMETHODCALLTYPE BeginEvent(UINT metadata, const void* data, UINT size) override
    {
        queue_->BeginEvent(metadata, data, size);
    }

    void STDMETHODCALLTYPE EndEvent() override
    {
        queue_->EndEvent();
    }

    HRESULT STDMETHODCALLTYPE Signal(ID3D12Fence* fence, UINT64 fenceValue) override
    {
        ++signalCalls;
        if (failNextSignal) {
            failNextSignal = false;
            return E_FAIL;
        }
        return queue_->Signal(fence, fenceValue);
    }

    HRESULT STDMETHODCALLTYPE Wait(ID3D12Fence* fence, UINT64 fenceValue) override
    {
        return queue_->Wait(fence, fenceValue);
    }

    HRESULT STDMETHODCALLTYPE GetTimestampFrequency(UINT64* frequency) override
    {
        return queue_->GetTimestampFrequency(frequency);
    }

    HRESULT STDMETHODCALLTYPE GetClockCalibration(UINT64* gpuTimestamp, UINT64* cpuTimestamp) override
    {
        return queue_->GetClockCalibration(gpuTimestamp, cpuTimestamp);
    }

    D3D12_COMMAND_QUEUE_DESC STDMETHODCALLTYPE GetDesc() override
    {
        return queue_->GetDesc();
    }

private:
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
};
