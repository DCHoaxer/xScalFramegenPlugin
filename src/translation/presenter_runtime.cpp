#include "translation/presenter_runtime.hpp"

#include "config/upscaling_settings.hpp"
#include "fsr/fsr_runtime.hpp"
#include "platform/diagnostics.hpp"
#include "reshade/reshade_runtime.hpp"
#include "shim/system_d3d11.hpp"
#include "shim/system_dxgi.hpp"
#include "streamline/streamline_runtime.hpp"
#include "translation/game_swap_chain.hpp"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <string_view>

namespace fallout76::dlssFrameGen {
namespace {

using Microsoft::WRL::ComPtr;

void logAdapter(IDXGIAdapter* adapter) noexcept
{
    if (adapter == nullptr) {
        diagnostics::write(L"Graphics adapter: system default");
        return;
    }

    DXGI_ADAPTER_DESC description{};
    const HRESULT result = adapter->GetDesc(&description);
    if (FAILED(result)) {
        diagnostics::writeError(L"Reading the selected graphics adapter", result);
        return;
    }
    diagnostics::writeFormat(L"Graphics adapter: %s", description.Description);
}

class FullscreenRollback final {
public:
    FullscreenRollback(IDXGISwapChain* swapChain, bool armed) noexcept
        : swapChain_(swapChain), armed_(armed)
    {}

    ~FullscreenRollback()
    {
        if (armed_ && swapChain_ != nullptr)
            static_cast<void>(swapChain_->SetFullscreenState(FALSE, nullptr));
    }

    void dismiss() noexcept { armed_ = false; }

private:
    IDXGISwapChain* swapChain_ = nullptr;
    bool armed_ = false;
};

struct StreamlineSession final {
    bool owned = false;

    ~StreamlineSession() { stop(); }

    void stop() noexcept
    {
        if (owned && SUCCEEDED(GameSwapChain::creationStatus())) {
            StreamlineRuntime::instance().shutdown();
        }
        owned = false;
    }
};

struct FsrSession final {
    bool owned = false;

    ~FsrSession()
    {
        if (!owned || FAILED(GameSwapChain::creationStatus()))
            return;
        const HRESULT result = FsrRuntime::instance().retire();
        if (SUCCEEDED(result))
            FsrRuntime::instance().shutdown();
        else
            diagnostics::writeError(L"Retiring FSR startup resources", result);
    }
};

void enableTearingIfSupported(
    IDXGIFactory6* factory,
    DXGI_SWAP_CHAIN_DESC& description) noexcept
{
    if (factory == nullptr)
        return;
    ComPtr<IDXGIFactory5> factory5;
    BOOL supported = FALSE;
    if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory5))) &&
        SUCCEEDED(factory5->CheckFeatureSupport(
            DXGI_FEATURE_PRESENT_ALLOW_TEARING,
            &supported,
            sizeof(supported))) &&
        supported) {
        description.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
}

struct PresenterDevice final {
    ComPtr<IDXGIFactory6> nativeFactory;
    ComPtr<IDXGIFactory6> swapChainFactory;
    ComPtr<ID3D12Device> d3d12Device;
    ComPtr<ID3D12Device> queueCreationDevice;
    ComPtr<ID3D12CommandQueue> commandQueue;
    ComPtr<ID3D12CommandQueue> nativeCommandQueue;
    ComPtr<ID3D11Device> d3d11Device;
    ComPtr<ID3D11DeviceContext> immediateContext;
    D3D_FEATURE_LEVEL selectedFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    FsrSession fsrSession;
    // SDK sessions stop before the graphics objects above are released
    StreamlineSession session;
};

HRESULT createFactory(UINT deviceFlags, ComPtr<IDXGIFactory6>& factory) noexcept
{
    UINT factoryFlags = 0;
    if ((deviceFlags & D3D11_CREATE_DEVICE_DEBUG) != 0) {
        ComPtr<ID3D12Debug> debug;
        const HRESULT debugResult = D3D12GetDebugInterface(IID_PPV_ARGS(&debug));
        if (FAILED(debugResult))
            return debugResult;
        debug->EnableDebugLayer();
        factoryFlags = DXGI_CREATE_FACTORY_DEBUG;
    }

    return SystemDxgi::instance().createFactory2(factoryFlags, IID_PPV_ARGS(&factory));
}

HRESULT selectAdapter(
    IDXGIFactory6* factory,
    IDXGIAdapter* requestedAdapter,
    D3D_DRIVER_TYPE driverType,
    HMODULE software,
    bool preferNvidia,
    ComPtr<IDXGIAdapter>& adapter) noexcept
{
    if (requestedAdapter != nullptr) {
        if (driverType != D3D_DRIVER_TYPE_UNKNOWN || software != nullptr)
            return E_INVALIDARG;
        adapter = requestedAdapter;
        return S_OK;
    }

    if (software != nullptr)
        return DXGI_ERROR_UNSUPPORTED;

    if (driverType == D3D_DRIVER_TYPE_WARP)
        return factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
    if (driverType != D3D_DRIVER_TYPE_HARDWARE)
        return DXGI_ERROR_UNSUPPORTED;

    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> candidate;
        const HRESULT enumResult = factory->EnumAdapterByGpuPreference(
            index,
            DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
            IID_PPV_ARGS(&candidate));
        if (enumResult == DXGI_ERROR_NOT_FOUND)
            break;
        if (FAILED(enumResult))
            return enumResult;

        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(candidate->GetDesc1(&desc)) ||
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
            (preferNvidia && desc.VendorId != 0x10DE)) {
            continue;
        }
        if (FAILED(D3D12CreateDevice(
                candidate.Get(),
                D3D_FEATURE_LEVEL_11_0,
                __uuidof(ID3D12Device),
                nullptr))) {
            continue;
        }

        const HRESULT adapterResult = candidate.As(&adapter);
        if (FAILED(adapterResult))
            return adapterResult;
        return S_OK;
    }

    diagnostics::write(preferNvidia
        ? L"No D3D12-capable NVIDIA adapter found; using the default adapter"
        : L"No D3D12-capable adapter found; using the default adapter");
    return S_FALSE;
}

HRESULT createCommandQueues(UpscalerBackend backend, PresenterDevice& presenter) noexcept
{
    HRESULT result = S_OK;
    presenter.queueCreationDevice = presenter.d3d12Device;

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queueDesc.NodeMask = 0;
    result = presenter.queueCreationDevice->CreateCommandQueue(
        &queueDesc,
        IID_PPV_ARGS(&presenter.commandQueue));
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the D3D12 presenter command queue", result);
        return result;
    }

    presenter.nativeCommandQueue = presenter.commandQueue;

    if (backend == UpscalerBackend::fsr) {
        result = FsrRuntime::instance().start(
            presenter.d3d12Device.Get(), presenter.nativeCommandQueue.Get());
        if (FAILED(result)) {
            diagnostics::writeError(L"Starting the FSR runtime", result);
            return result;
        }
        presenter.fsrSession.owned = true;
    }
    return S_OK;
}

HRESULT createNativeD3D11Device(
    IDXGIAdapter1* deviceAdapter,
    UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels,
    UINT featureLevelCount,
    UINT sdkVersion,
    PresenterDevice& presenter) noexcept
{
    HRESULT result = S_OK;
    result = SystemD3D11::instance().createDevice(
        deviceAdapter,
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        flags,
        featureLevels,
        featureLevelCount,
        sdkVersion,
        &presenter.d3d11Device,
        &presenter.selectedFeatureLevel,
        &presenter.immediateContext);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating native D3D11 on the D3D12 presenter adapter", result);
        return result;
    }

    ComPtr<ID3D11Device5> fenceDevice;
    result = presenter.d3d11Device.As(&fenceDevice);
    if (FAILED(result)) {
        diagnostics::writeError(L"Querying ID3D11Device5 for presenter fences", result);
        return result;
    }
    ComPtr<ID3D11DeviceContext4> fenceContext;
    result = presenter.immediateContext.As(&fenceContext);
    if (FAILED(result)) {
        diagnostics::writeError(L"Querying ID3D11DeviceContext4 for presenter fences", result);
        return result;
    }

    ComPtr<IDXGIDevice> d3d11DxgiDevice;
    result = presenter.d3d11Device.As(&d3d11DxgiDevice);
    if (FAILED(result)) {
        diagnostics::writeError(L"Querying the native D3D11 DXGI device", result);
        return result;
    }
    ComPtr<IDXGIAdapter> d3d11Adapter;
    result = d3d11DxgiDevice->GetAdapter(&d3d11Adapter);
    if (FAILED(result)) {
        diagnostics::writeError(L"Reading the native D3D11 adapter", result);
        return result;
    }
    DXGI_ADAPTER_DESC d3d11AdapterDescription{};
    result = d3d11Adapter->GetDesc(&d3d11AdapterDescription);
    if (FAILED(result)) {
        diagnostics::writeError(L"Reading the native D3D11 adapter description", result);
        return result;
    }
    const LUID d3d12AdapterLuid = presenter.d3d12Device->GetAdapterLuid();
    if (d3d11AdapterDescription.AdapterLuid.HighPart != d3d12AdapterLuid.HighPart ||
        d3d11AdapterDescription.AdapterLuid.LowPart != d3d12AdapterLuid.LowPart) {
        diagnostics::writeFormat(
            L"Native D3D11 adapter does not match the D3D12 presenter: "
            L"d3d11=%08lX:%08lX d3d12=%08lX:%08lX",
            static_cast<unsigned long>(d3d11AdapterDescription.AdapterLuid.HighPart),
            static_cast<unsigned long>(d3d11AdapterDescription.AdapterLuid.LowPart),
            static_cast<unsigned long>(d3d12AdapterLuid.HighPart),
            static_cast<unsigned long>(d3d12AdapterLuid.LowPart));
        return DXGI_ERROR_UNSUPPORTED;
    }
    return S_OK;
}

HRESULT createPresenterDevice(
    IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE driverType,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels,
    UINT featureLevelCount,
    UINT sdkVersion,
    UpscalerBackend backend,
    PresenterDevice& presenter) noexcept
{
    if (sdkVersion != D3D11_SDK_VERSION)
        return E_INVALIDARG;

    HRESULT result = createFactory(flags, presenter.nativeFactory);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the D3D12 presenter DXGI factory", result);
        return result;
    }

    ComPtr<IDXGIAdapter> selectedAdapter;
    result = selectAdapter(presenter.nativeFactory.Get(), adapter, driverType, software,
        upscaling::isNvidiaBackend(backend), selectedAdapter);
    if (FAILED(result)) {
        diagnostics::writeError(L"Selecting the D3D12 presenter adapter", result);
        return result;
    }
    logAdapter(selectedAdapter.Get());

    StreamlineRuntime& streamline = StreamlineRuntime::instance();
    // direct FG is created with every presenter, so Streamline only runs Reflex
    const StreamlineFeatureRequest streamlineFeatures{false, true};
    presenter.session.owned = streamline.start(StreamlineRenderApi::d3d12, streamlineFeatures);
    if (backend == UpscalerBackend::nvidia && !presenter.session.owned) {
        diagnostics::write(L"D3D12 presenter startup: Streamline D3D12 session did not start");
        return DXGI_ERROR_UNSUPPORTED;
    }

    result = D3D12CreateDevice(
        selectedAdapter.Get(),
        D3D_FEATURE_LEVEL_11_0,
        IID_PPV_ARGS(&presenter.d3d12Device));
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the D3D12 presenter device", result);
        return result;
    }
    ComPtr<IDXGIAdapter1> deviceAdapter;
    result = presenter.nativeFactory->EnumAdapterByLuid(
        presenter.d3d12Device->GetAdapterLuid(), IID_PPV_ARGS(&deviceAdapter));
    if (FAILED(result)) {
        diagnostics::writeError(L"Reading the D3D12 presenter adapter", result);
        return result;
    }

    if (presenter.session.owned) {
        result = streamline.setD3D12Device(presenter.d3d12Device.Get());
        if (FAILED(result)) {
            diagnostics::writeError(L"Registering the D3D12 device with Streamline", result);
            if (upscaling::isNvidiaBackend(backend))
                return result;
            diagnostics::writeError(L"Registering optional Reflex on the FSR device", result);
            presenter.session.stop();
        }
    }
    if (upscaling::isNvidiaBackend(backend)) {
        const StreamlineFeatureSupport support = streamline.featureSupport();
        diagnostics::writeFormat(
            L"Streamline feature support: frameGeneration=%u reflex=%u pcl=%u lowLatency=%u",
            support.frameGeneration ? 1U : 0U,
            support.reflex ? 1U : 0U,
            support.pcl ? 1U : 0U,
            support.reflexLowLatencyAvailable ? 1U : 0U);
    }

    result = createCommandQueues(backend, presenter);
    if (FAILED(result))
        return result;

    result = createNativeD3D11Device(
        deviceAdapter.Get(), flags, featureLevels, featureLevelCount, sdkVersion, presenter);
    if (FAILED(result))
        return result;

    presenter.swapChainFactory = presenter.nativeFactory;
    return S_OK;
}

void clearOutputs(
    IDXGISwapChain** swapChain,
    ID3D11Device** device,
    ID3D11DeviceContext** immediateContext) noexcept
{
    if (swapChain != nullptr)
        *swapChain = nullptr;
    if (device != nullptr)
        *device = nullptr;
    if (immediateContext != nullptr)
        *immediateContext = nullptr;
}

std::atomic<std::uint32_t> rendererVendor{0};

// records adapter vendor; DLSS can't run on others so a saved DLSS upscaler becomes FSR
void recordAdapterVendor(ID3D11Device* device) noexcept
{
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC description{};
    if (device == nullptr || FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
        FAILED(dxgiDevice->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&description)))
        return;
    rendererVendor.store(description.VendorId, std::memory_order_release);
    diagnostics::writeFormat(L"Renderer adapter: %ls (vendor 0x%04X)", description.Description,
        description.VendorId);
    if (description.VendorId != kNvidiaVendorId &&
        upscaling::settings().provider == UpscalingProvider::dlss) {
        diagnostics::write(L"DLSS needs an NVIDIA GPU; the upscaling provider was changed to FSR");
        upscaling::setProvider(UpscalingProvider::fsr);
    }
}

void returnDevice(
    PresenterDevice& presenter,
    ID3D11Device** device,
    D3D_FEATURE_LEVEL* selectedFeatureLevel,
    ID3D11DeviceContext** immediateContext) noexcept
{
    recordAdapterVendor(presenter.d3d11Device.Get());
    if (selectedFeatureLevel != nullptr)
        *selectedFeatureLevel = presenter.selectedFeatureLevel;
    if (device != nullptr)
        *device = presenter.d3d11Device.Detach();
    if (immediateContext != nullptr)
        *immediateContext = presenter.immediateContext.Detach();
}

HRESULT createPresenterSwapChain(
    IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE driverType,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels,
    UINT featureLevelCount,
    UINT sdkVersion,
    const DXGI_SWAP_CHAIN_DESC& requestedDescription,
    UpscalerBackend backend,
    IDXGISwapChain** swapChain,
    ID3D11Device** device,
    D3D_FEATURE_LEVEL* selectedFeatureLevel,
    ID3D11DeviceContext** immediateContext) noexcept
{
    PresenterDevice presenter;
    HRESULT result = createPresenterDevice(adapter, driverType, software, flags,
        featureLevels, featureLevelCount, sdkVersion, backend, presenter);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the native-D3D11 D3D12 presenter devices", result);
        return result;
    }

    DXGI_SWAP_CHAIN_DESC description = requestedDescription;
    description.Windowed = TRUE;
    description.BufferCount = std::max(description.BufferCount, 2U);
    description.SampleDesc.Count = 1;
    description.SampleDesc.Quality = 0;
    description.SwapEffect = requestedDescription.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL ||
        requestedDescription.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL
        ? DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL
        : DXGI_SWAP_EFFECT_FLIP_DISCARD;
    enableTearingIfSupported(presenter.nativeFactory.Get(), description);
    if (description.BufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (description.BufferDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        description.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;


    ComPtr<IDXGISwapChain> presentedSwapChain;
    if (presenter.fsrSession.owned) {
        if (!FsrRuntime::instance().supportsFg())
            return DXGI_ERROR_UNSUPPORTED;
        result = presenter.swapChainFactory->CreateSwapChain(
            presenter.commandQueue.Get(), &description, &presentedSwapChain);
        if (FAILED(result)) {
            diagnostics::writeError(L"Creating the direct-FSR DXGI swap chain", result);
            return result;
        }
    } else {
        result = presenter.swapChainFactory->CreateSwapChain(
            presenter.commandQueue.Get(), &description, &presentedSwapChain);
        if (FAILED(result)) {
            diagnostics::writeError(L"Creating the D3D12 presenter DXGI swap chain", result);
            return result;
        }
    }

    if (!requestedDescription.Windowed) {
        // flip-model swap chain must resize after entering fullscreen, before buffers are taken or
        // the first frame submitted
        result = presentedSwapChain->SetFullscreenState(TRUE, nullptr);
        if (result != S_OK) {
            diagnostics::writeError(L"Entering fullscreen during swap-chain creation", result);
            return FAILED(result) ? result : DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        }
        DXGI_SWAP_CHAIN_DESC fullscreenDescription{};
        result = presentedSwapChain->GetDesc(&fullscreenDescription);
        if (SUCCEEDED(result)) {
            result = presentedSwapChain->ResizeBuffers(0, fullscreenDescription.BufferDesc.Width,
                fullscreenDescription.BufferDesc.Height, DXGI_FORMAT_UNKNOWN, fullscreenDescription.Flags);
        }
        if (FAILED(result)) {
            diagnostics::writeError(L"Resizing DXGI buffers for initial fullscreen", result);
            static_cast<void>(presentedSwapChain->SetFullscreenState(FALSE, nullptr));
            return result;
        }
    }
    FullscreenRollback fullscreenRollback(
        presentedSwapChain.Get(), requestedDescription.Windowed == FALSE);

    ComPtr<IDXGISwapChain> nativeSwapChain = presentedSwapChain;

    const UpscalerBackend previousBackend = upscaling::sessionBackend();
    upscaling::setSessionBackend(backend);
    GameSwapChainCreateInfo createInfo;
    createInfo.mode = GameSwapChainMode::sharedD3D12Presenter;
    createInfo.nativeSwapChain = nativeSwapChain.Get();
    createInfo.presentedSwapChain = presentedSwapChain.Get();
    createInfo.swapChainFactory = presenter.swapChainFactory.Get();
    createInfo.d3d11Device = presenter.d3d11Device.Get();
    createInfo.immediateContext = presenter.immediateContext.Get();
    createInfo.d3d12Device = presenter.d3d12Device.Get();
    createInfo.queueCreationDevice = presenter.queueCreationDevice.Get();
    createInfo.presentCommandQueue = presenter.commandQueue.Get();
    createInfo.nativeCommandQueue = presenter.nativeCommandQueue.Get();
    createInfo.ownsStreamlineSession = presenter.session.owned;
    createInfo.ownsFsrSession = presenter.fsrSession.owned;
    result = GameSwapChain::create(createInfo, swapChain);
    if (FAILED(result)) {
        upscaling::setSessionBackend(previousBackend);
        diagnostics::writeError(L"Creating the native-D3D11 D3D12 presenter wrapper", result);
        return result;
    }

    presenter.session.owned = false;
    presenter.fsrSession.owned = false;
    fullscreenRollback.dismiss();
    returnDevice(presenter, device, selectedFeatureLevel, immediateContext);
    return S_OK;
}

}

std::uint32_t PresenterRuntime::adapterVendor() noexcept
{
    return rendererVendor.load(std::memory_order_acquire);
}

bool PresenterRuntime::mayUseNvidiaFeatures() noexcept
{
    const std::uint32_t vendor = adapterVendor();
    return vendor == 0 || vendor == kNvidiaVendorId;
}

HRESULT PresenterRuntime::createDevice(
    IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE driverType,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels,
    UINT featureLevelCount,
    UINT sdkVersion,
    ID3D11Device** device,
    D3D_FEATURE_LEVEL* selectedFeatureLevel,
    ID3D11DeviceContext** immediateContext) noexcept
{
    clearOutputs(nullptr, device, immediateContext);
    ReShadeRuntime::loadForDeviceChaining();
    return SystemD3D11::instance().createDevice(
        adapter,
        driverType,
        software,
        flags,
        featureLevels,
        featureLevelCount,
        sdkVersion,
        device,
        selectedFeatureLevel,
        immediateContext);
}

HRESULT PresenterRuntime::createDeviceAndSwapChain(
    IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE driverType,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels,
    UINT featureLevelCount,
    UINT sdkVersion,
    const DXGI_SWAP_CHAIN_DESC* swapChainDesc,
    IDXGISwapChain** swapChain,
    ID3D11Device** device,
    D3D_FEATURE_LEVEL* selectedFeatureLevel,
    ID3D11DeviceContext** immediateContext) noexcept
{
    clearOutputs(swapChain, device, immediateContext);
    // before any device: with ReShade add-ons it must hook d3d11.dll first to wrap the game's device
    ReShadeRuntime::loadForDeviceChaining();
    const HRESULT creationStatus = GameSwapChain::creationStatus();
    if (FAILED(creationStatus))
        return creationStatus;
    if (swapChainDesc == nullptr || swapChain == nullptr)
        return E_INVALIDARG;

    const UpscalingSettings requested = upscaling::settings();
    // UpscalerBackend preferredBackend = requested.frameGenerationBackend;
    // presenter starts whenever an FG provider is chosen, even with FG off, so the menu can enable
    // it live
    UpscalerBackend preferredBackend =
        upscaling::frameGenerationBackendFor(requested.frameGenerationProvider);
    diagnostics::writeFormat(
        L"Renderer startup: backend=%hs size=%ux%u",
        upscaling::backendName(preferredBackend),
        swapChainDesc->BufferDesc.Width,
        swapChainDesc->BufferDesc.Height);
    upscaling::setStartupBackend(preferredBackend);
    if (preferredBackend != UpscalerBackend::off) {
        HRESULT result = DXGI_ERROR_UNSUPPORTED;
        if (preferredBackend == UpscalerBackend::fsr && !FsrRuntime::installed()) {
            diagnostics::write(L"FSR presenter startup failed because the FSR runtime is not installed");
        } else {
            result = createPresenterSwapChain(adapter, driverType, software, flags,
                featureLevels, featureLevelCount, sdkVersion, *swapChainDesc, preferredBackend,
                swapChain, device, selectedFeatureLevel, immediateContext);
            if (SUCCEEDED(result))
                return result;
            diagnostics::writeError(preferredBackend == UpscalerBackend::fsr
                ? L"Creating the FSR D3D12 presenter"
                : L"Creating the NVIDIA D3D12 presenter", result);
        }
        // GPU/driver without FG would fail every start until the INI is edited; start native and
        // save FG as off
        if (FAILED(GameSwapChain::creationStatus()))
            return result;
        clearOutputs(swapChain, device, immediateContext);
        diagnostics::write(L"Frame Generation is unavailable on this GPU or driver; it was turned off "
            L"and the game starts without it");
        upscaling::setFrameGenerationEnabled(false);
        preferredBackend = UpscalerBackend::off;
        upscaling::setStartupBackend(preferredBackend);
    }

    ComPtr<IDXGISwapChain> nativeSwapChain;
    ComPtr<IDXGISwapChain> presentedSwapChain;
    ComPtr<ID3D11Device> nativeDevice;
    ComPtr<ID3D11DeviceContext> nativeImmediateContext;
    StreamlineRuntime& streamline = StreamlineRuntime::instance();
    StreamlineSession nativeSession;
    if (requested.reflex != NvidiaReflexMode::off) {
        nativeSession.owned = streamline.start(
            StreamlineRenderApi::d3d11, StreamlineFeatureRequest{false, true});
    }
    D3D_FEATURE_LEVEL actualFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    HRESULT result = SystemD3D11::instance().createDeviceAndSwapChain(
        adapter,
        driverType,
        software,
        flags,
        featureLevels,
        featureLevelCount,
        sdkVersion,
        swapChainDesc,
        &nativeSwapChain,
        &nativeDevice,
        &actualFeatureLevel,
        &nativeImmediateContext);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the native D3D11 device and swap chain", result);
        return result;
    }
    FullscreenRollback fullscreenRollback(
        nativeSwapChain.Get(), swapChainDesc->Windowed == FALSE);

    presentedSwapChain = nativeSwapChain;
    if (nativeSession.owned) {
        result = streamline.setD3D11Device(nativeDevice.Get());
        if (FAILED(result)) {
            diagnostics::writeError(L"Registering the native D3D11 device with Streamline", result);
            nativeSession.stop();
        }
    }
    if (nativeSession.owned) {
        IDXGISwapChain* upgradedSwapChain = nullptr;
        result = streamline.swapChainForPresent(nativeSwapChain.Get(), &upgradedSwapChain);
        if (FAILED(result)) {
            diagnostics::writeError(L"Registering the native D3D11 swap chain with Streamline", result);
            nativeSession.stop();
        } else {
            presentedSwapChain.Attach(upgradedSwapChain);
        }
    }

    GameSwapChainCreateInfo createInfo;
    createInfo.mode = GameSwapChainMode::nativeD3D11;
    createInfo.nativeSwapChain = nativeSwapChain.Get();
    createInfo.presentedSwapChain = presentedSwapChain.Get();
    createInfo.d3d11Device = nativeDevice.Get();
    createInfo.immediateContext = nativeImmediateContext.Get();
    createInfo.ownsStreamlineSession = nativeSession.owned;
    result = GameSwapChain::create(createInfo, swapChain);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the native D3D11 game swap-chain wrapper", result);
        return result;
    }
    nativeSession.owned = false;
    fullscreenRollback.dismiss();

    recordAdapterVendor(nativeDevice.Get());
    if (selectedFeatureLevel != nullptr)
        *selectedFeatureLevel = actualFeatureLevel;
    if (device != nullptr)
        *device = nativeDevice.Detach();
    if (immediateContext != nullptr)
        *immediateContext = nativeImmediateContext.Detach();
    return S_OK;
}

}
