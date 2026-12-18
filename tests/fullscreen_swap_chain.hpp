#pragma once

#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl.h>

class FullscreenSwapChain final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    Microsoft::WRL::ChainInterfaces<IDXGISwapChain4, IDXGISwapChain3,
        IDXGISwapChain2, IDXGISwapChain1, IDXGISwapChain>> {
public:
    explicit FullscreenSwapChain(IDXGISwapChain4* native) : native_(native) {}
    BOOL requestedFullscreen = FALSE;
    IDXGIOutput* requestedOutput = nullptr;
    unsigned bufferResizeCalls = 0;

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT dataSize, const void* data) override
    { return native_->SetPrivateData(name, dataSize, data); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* unknown) override
    { return native_->SetPrivateDataInterface(name, unknown); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* dataSize, void* data) override
    { return native_->GetPrivateData(name, dataSize, data); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID interfaceId, void** parent) override
    { return native_->GetParent(interfaceId, parent); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID interfaceId, void** device) override
    { return native_->GetDevice(interfaceId, device); }
    HRESULT STDMETHODCALLTYPE Present(UINT interval, UINT flags) override
    { return native_->Present(interval, flags); }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID interfaceId, void** surface) override
    { return native_->GetBuffer(index, interfaceId, surface); }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) override
    {
        // exercises the DXGI argument rule without changing the display mode
        requestedFullscreen = fullscreen;
        requestedOutput = target;
        if (!fullscreen && target != nullptr)
            return DXGI_ERROR_INVALID_CALL;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target) override
    {
        if (fullscreen != nullptr)
            *fullscreen = requestedFullscreen;
        if (target != nullptr) {
            *target = requestedOutput;
            if (*target != nullptr)
                (*target)->AddRef();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* desc) override
    { return native_->GetDesc(desc); }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(
        UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override
    {
        ++bufferResizeCalls;
        return native_->ResizeBuffers(count, width, height, format, flags);
    }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* description) override
    { return native_->ResizeTarget(description); }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** output) override
    { return native_->GetContainingOutput(output); }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* stats) override
    { return native_->GetFrameStatistics(stats); }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* lastPresentCount) override
    { return native_->GetLastPresentCount(lastPresentCount); }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override
    { return native_->GetDesc1(desc); }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) override
    { return native_->GetFullscreenDesc(desc); }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override
    { return native_->GetHwnd(window); }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID interfaceId, void** window) override
    { return native_->GetCoreWindow(interfaceId, window); }
    HRESULT STDMETHODCALLTYPE Present1(UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) override
    { return native_->Present1(interval, flags, parameters); }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override
    { return native_->IsTemporaryMonoSupported(); }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** output) override
    { return native_->GetRestrictToOutput(output); }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* color) override
    { return native_->SetBackgroundColor(color); }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* color) override
    { return native_->GetBackgroundColor(color); }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override
    { return native_->SetRotation(rotation); }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* rotation) override
    { return native_->GetRotation(rotation); }
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override
    { return native_->SetSourceSize(width, height); }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override
    { return native_->GetSourceSize(width, height); }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT maximumLatency) override
    { return native_->SetMaximumFrameLatency(maximumLatency); }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* maximumLatency) override
    { return native_->GetMaximumFrameLatency(maximumLatency); }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
    { return native_->GetFrameLatencyWaitableObject(); }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* matrix) override
    { return native_->SetMatrixTransform(matrix); }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* matrix) override
    { return native_->GetMatrixTransform(matrix); }
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
    { return native_->GetCurrentBackBufferIndex(); }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE colorSpace, UINT* support) override
    { return native_->CheckColorSpaceSupport(colorSpace, support); }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE colorSpace) override
    { return native_->SetColorSpace1(colorSpace); }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format,
        UINT flags, const UINT* masks, IUnknown* const* queues) override
    { return native_->ResizeBuffers1(count, width, height, format, flags, masks, queues); }
    HRESULT STDMETHODCALLTYPE SetHDRMetaData( DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata) override
    { return native_->SetHDRMetaData(type, size, metadata); }

private:
    Microsoft::WRL::ComPtr<IDXGISwapChain4> native_;
};
