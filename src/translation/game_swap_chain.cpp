#include "translation/game_swap_chain.hpp"

#include "config/upscaling_settings.hpp"
#include "diagnostics/d3d11_frame_capture.hpp"
#include "dlss/dlss_temporal_pass.hpp"
#include "fsr/fsr_runtime.hpp"
#include "game/creation_scale.hpp"
#include "platform/diagnostics.hpp"
#include "platform/module.hpp"
#include "rendering/d3d11_context_hooks.hpp"
#include "streamline/rtx40_mfg.hpp"
#include "streamline/streamline_runtime.hpp"
#include "streamline/taa_streamline_pass.hpp"
#include "translation/queue_fence.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <new>
#include <optional>
#include <thread>
#include <vector>

namespace fallout76::dlssFrameGen {
namespace {

// a stalled device can still reference every resource in its wrapper; keep that renderer until exit
// and refuse another shared presenter
std::atomic<GameSwapChain*> retainedSwapChain{nullptr};
std::atomic<bool> sharedPresenterSwapChainExists{false};
std::atomic<std::uint64_t> outputFramesPresented{0};

LONGLONG qpcNow() noexcept
{
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

double ticksToMilliseconds(LONGLONG ticks, LONGLONG frequency) noexcept
{
    return frequency > 0
        ? static_cast<double>(ticks) * 1000.0 / static_cast<double>(frequency)
        : 0.0;
}

// without the high-res flag a timer wait can end on the 15.6 ms tick; older Windows rejects the flag
HANDLE createTimer(bool& highResolution) noexcept
{
    HANDLE timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    highResolution = timer != nullptr;
    if (timer == nullptr)
        timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    return timer;
}

// waits for the QPC target; timer wakes 0.5 ms early (1 ms without high-res), yields for the rest
void waitUntil(HANDLE timer, bool highResolution, LONGLONG frequency, LONGLONG target) noexcept
{
    if (frequency <= 0)
        return;
    const LONGLONG early = frequency / (highResolution ? 2000 : 1000);
    for (;;) {
        const LONGLONG remaining = target - qpcNow();
        if (remaining <= 0)
            return;
        if (timer != nullptr && remaining > early * 2) {
            LARGE_INTEGER due{};
            due.QuadPart = -((remaining - early) * 10000000 / frequency);
            if (due.QuadPart == 0)
                due.QuadPart = -1;
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(timer, INFINITE);
        } else {
            SwitchToThread();
        }
    }
}

// monitor refresh in Hz, 0 when Windows reports only the default
DWORD displayRefreshRate(HWND window) noexcept
{
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
        return 0;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode))
        return 0;
    // 0 and 1 mean hardware default
    return mode.dmDisplayFrequency > 1 ? mode.dmDisplayFrequency : 0;
}

}

struct GameSwapChain::PresentationWorker final {
    struct ReplacedFrame final {
        std::size_t slot = 0;
        StagedCopy colorCopy;
        DirectFrameGenerationInput input;
    };

    struct Job final {
        std::size_t slot = 0;
        StagedCopy colorCopy;
        // ingress texture with the game frame; the real output when generation is off
        ID3D12Resource* color = nullptr;
        DirectFrameGenerationInput input;
        // frames this one replaced under DO_NOT_WAIT; their copies go first, their releases and
        // slots wait for this frame's outputs
        std::vector<ReplacedFrame> replacedFrames;
        UINT syncInterval = 0;
        UINT flags = 0;
        bool usePresent1 = false;
        std::vector<RECT> dirtyRects;
        RECT scrollRect{};
        POINT scrollOffset{};
        bool hasScrollRect = false;
        bool hasScrollOffset = false;
        LONGLONG enqueued = 0;
        // game time between its previous Present and this one, minus worker waits; 0 if unknown
        double gameMilliseconds = 0.0;
    };

    struct PreparedFrame final {
        Job job;
        GeneratedFrameBatch batch;
        HRESULT stagedResult = S_OK;
        LONGLONG dequeued = 0;
        LONGLONG generationReady = 0;
        std::size_t queueDepth = 0;
    };

    ~PresentationWorker()
    {
        if (trace != INVALID_HANDLE_VALUE)
            CloseHandle(trace);
        for (HANDLE handle : {pacingTimer, generationTimer, holdTimer, gpuEvent}) {
            if (handle != nullptr)
                CloseHandle(handle);
        }
    }

    std::mutex mutex;
    // wakes generation thread: job queued, frame taken, or stopping
    std::condition_variable ready;
    // wakes pacing thread: frame prepared or generation stopped
    std::condition_variable preparedReady;
    // wakes game thread and drain
    std::condition_variable changed;
    std::deque<Job> jobs;
    std::optional<PreparedFrame> prepared;
    std::array<bool, 4> slots{};
    // present-queue fence value after the last output copy reading each slot; generation runs on
    // another queue and waits for it
    std::array<UINT64, 4> slotPresentValue{};
    QueueFence presentFence;
    std::thread generationThread;
    std::thread pacingThread;
    HANDLE pacingTimer = nullptr;
    HANDLE generationTimer = nullptr;
    HANDLE holdTimer = nullptr;
    bool pacingTimerHighResolution = false;
    bool generationTimerHighResolution = false;
    bool holdTimerHighResolution = false;
    HANDLE trace = INVALID_HANDLE_VALUE;
    // swap chain window, pacing thread reads its monitor's refresh
    HWND window = nullptr;
    LARGE_INTEGER frequency{};
    // when the pacing thread presents the next frame's first output, or 0; generation takes that
    // frame just early enough
    LONGLONG nextFrameDue = 0;
    std::atomic<HRESULT> result{S_OK};
    std::atomic<HRESULT> providerResult{S_OK};
    // game thread writes, pacing thread reads for the trace
    std::atomic<std::uint64_t> dropped{0};
    // generation thread only; signaled by the frame's last GPU fence
    HANDLE gpuEvent = nullptr;
    // game thread only: when presentDirect last returned and how long it holds the game
    LONGLONG lastReturn = 0;
    LONGLONG holdTicks = 0;
    bool generating = false;
    bool presenting = false;
    bool generationStopped = false;
    bool stopping = false;
};

HRESULT GameSwapChain::creationStatus() noexcept
{
    return retainedSwapChain.load(std::memory_order_acquire) == nullptr
        ? S_OK : DXGI_ERROR_DEVICE_HUNG;
}

HRESULT GameSwapChain::create(
    const GameSwapChainCreateInfo& createInfo,
    IDXGISwapChain** gameSwapChain) noexcept
{
    if (gameSwapChain == nullptr)
        return E_POINTER;
    *gameSwapChain = nullptr;
    const HRESULT status = creationStatus();
    if (FAILED(status)) {
        diagnostics::writeError(L"Creating another game swap-chain wrapper", status);
        return status;
    }
    if (createInfo.nativeSwapChain == nullptr || createInfo.presentedSwapChain == nullptr ||
        createInfo.d3d11Device == nullptr || createInfo.immediateContext == nullptr) {
        return E_INVALIDARG;
    }
    const bool nativeD3D11 = createInfo.mode == GameSwapChainMode::nativeD3D11;
    const bool sharedD3D12Presenter =
        createInfo.mode == GameSwapChainMode::sharedD3D12Presenter;
    const bool hasNativeObjects = createInfo.swapChainFactory == nullptr &&
        createInfo.d3d12Device == nullptr && createInfo.queueCreationDevice == nullptr &&
        createInfo.presentCommandQueue == nullptr && createInfo.nativeCommandQueue == nullptr;
    const bool hasSharedPresenterObjects = createInfo.swapChainFactory != nullptr &&
        createInfo.d3d12Device != nullptr && createInfo.queueCreationDevice != nullptr &&
        createInfo.presentCommandQueue != nullptr && createInfo.nativeCommandQueue != nullptr;
    if ((!nativeD3D11 && !sharedD3D12Presenter) ||
        (nativeD3D11 && !hasNativeObjects) ||
        (sharedD3D12Presenter && !hasSharedPresenterObjects)) {
        diagnostics::write(
            L"Game swap-chain creation received objects that do not match its explicit mode");
        return E_INVALIDARG;
    }
    if (createInfo.ownsFsrSession && !sharedD3D12Presenter) {
        diagnostics::write(L"FSR session ownership requires the shared D3D12 presenter");
        return E_INVALIDARG;
    }


    if (sharedD3D12Presenter) {
        bool expected = false;
        if (!sharedPresenterSwapChainExists.compare_exchange_strong(expected, true)) {
            diagnostics::write(L"A shared D3D12 presenter wrapper already exists");
            return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        }
    }

    GameSwapChain* proxy = new (std::nothrow) GameSwapChain(createInfo);
    if (proxy == nullptr) {
        if (sharedD3D12Presenter)
            sharedPresenterSwapChainExists.store(false);
        return E_OUTOFMEMORY;
    }

    proxy->sharedD3D12Presenter_ = sharedD3D12Presenter;
    // startup owns the session until create succeeds, but failed init must retire presentation work
    // before releasing wrapper buffers
    proxy->fsr_ = createInfo.ownsFsrSession ? &FsrRuntime::instance() : nullptr;
    const UpscalingSettings requested = upscaling::settings();
    const UpscalerBackend backend = upscaling::sessionBackend();
    // created even with FG off; frameGeneration::setEnabled() toggles it live
    proxy->directFrameGenerationRequested_ = sharedD3D12Presenter &&
        upscaling::frameGenerationBackendFor(requested.frameGenerationProvider) == backend &&
        backend != UpscalerBackend::off;
    HRESULT result = sharedD3D12Presenter
        ? proxy->createBackBuffers() : proxy->createNativeRenderTargets();
    if (FAILED(result)) {
        proxy->Release();
        return result;
    }
    if (proxy->directFrameGenerationRequested_) {
        const HRESULT directResult = proxy->createDirectFrameGeneration();
        if (FAILED(directResult)) {
            if (backend == UpscalerBackend::fsr ||
                createInfo.nativeSwapChain == createInfo.presentedSwapChain) {
                diagnostics::writeError(
                    L"Starting direct Frame Generation", directResult);
                proxy->Release();
                return directResult;
            }
            diagnostics::writeError(
                L"Starting direct Frame Generation; using the synchronous provider",
                directResult);
            proxy->directFrameGeneration_.reset();
            proxy->backBuffers_.reset();
            proxy->directFrameGenerationRequested_ = false;
            result = proxy->createBackBuffers();
            if (FAILED(result)) {
                proxy->Release();
                return result;
            }
        }
    }

    const bool renderingRequested = sharedD3D12Presenter ||
        requested.reflex != NvidiaReflexMode::off;
    if (renderingRequested) {
        const HRESULT captureResult = d3d11ContextHooks::attach(createInfo.immediateContext);
        if (captureResult == S_OK) {
            proxy->ownsFrameCapture_ = true;
        } else if (FAILED(captureResult)) {
            diagnostics::writeError(L"Attaching the bounded D3D11 frame capture", captureResult);
        }
    }

    if (proxy->ownsFrameCapture_) {
        DXGI_SWAP_CHAIN_DESC swapChainDescription{};
        result = createInfo.nativeSwapChain->GetDesc(&swapChainDescription);
        if (FAILED(result)) {
            proxy->Release();
            return result;
        }
        const HRESULT passResult = TaaStreamlinePass::create(
            createInfo.immediateContext,
            swapChainDescription.BufferDesc.Width,
            swapChainDescription.BufferDesc.Height,
            createInfo.d3d12Device,
            createInfo.nativeCommandQueue,
            proxy->directFrameGeneration_ != nullptr,
            proxy->taaStreamlinePass_);
        if (FAILED(passResult)) {
            diagnostics::writeError(L"Creating the Frame Generation pass", passResult);
        }
    }

    if (proxy->ownsFrameCapture_) {
        const HRESULT callbackResult = d3d11ContextHooks::registerTemporalAaDrawCallback(
            &GameSwapChain::temporalAaDraw,
            proxy);
        if (SUCCEEDED(callbackResult)) {
            proxy->ownsTemporalAaCallback_ = true;
        } else {
            diagnostics::writeError(L"Registering the render-thread TAA callback", callbackResult);
            proxy->taaStreamlinePass_.reset();
        }

        const HRESULT postTaaCallbackResult =
            d3d11ContextHooks::registerPostTaaDrawCallback(
                &GameSwapChain::postTaaDraw,
                proxy,
                &GameSwapChain::postTaaDrawCompleted);
        if (SUCCEEDED(postTaaCallbackResult)) {
            proxy->ownsPostTaaCallback_ = true;
        } else {
            diagnostics::writeError(
                L"Registering the post-TAA final-conversion callback",
                postTaaCallbackResult);
        }
    }

    proxy->ownsStreamlineSession_ = createInfo.ownsStreamlineSession;
    proxy->ownsFsrSession_ = createInfo.ownsFsrSession;
    // Streamline's native display buffers belong to its pacer queue; ReShade submits on the game
    // queue so it needs the game-facing buffers
    proxy->reshade_.initialize(
        createInfo.d3d11Device,
        createInfo.immediateContext,
        createInfo.d3d12Device,
        createInfo.nativeCommandQueue,
        proxy->directFrameGeneration_ != nullptr
            ? createInfo.nativeSwapChain
            : createInfo.presentedSwapChain);
    if (proxy->directFrameGeneration_ != nullptr) {
        result = proxy->startPresentationWorker();
        if (FAILED(result)) {
            diagnostics::writeError(L"Starting the Frame Generation presentation worker", result);
            proxy->Release();
            return result;
        }
    }
    proxy->updateDlss();
    diagnostics::writeFormat(
        L"Renderer ready: backend=%hs mode=%s",
        upscaling::backendName(upscaling::sessionBackend()),
        nativeD3D11 ? L"native-d3d11" : L"d3d12-presenter");
    *gameSwapChain = proxy;
    return S_OK;
}

GameSwapChain::GameSwapChain(const GameSwapChainCreateInfo& createInfo)
    : nativeSwapChain_(createInfo.nativeSwapChain),
      presentedSwapChain_(createInfo.presentedSwapChain),
      swapChainFactory_(createInfo.swapChainFactory),
      d3d11Device_(createInfo.d3d11Device),
      immediateContext_(createInfo.immediateContext),
      d3d12Device_(createInfo.d3d12Device),
      queueCreationDevice_(createInfo.queueCreationDevice),
      presentCommandQueue_(createInfo.presentCommandQueue),
      nativeCommandQueue_(createInfo.nativeCommandQueue)
{
    static_cast<void>(nativeSwapChain_->QueryInterface(IID_PPV_ARGS(&nativeSwapChain1_)));
    static_cast<void>(nativeSwapChain_->QueryInterface(IID_PPV_ARGS(&nativeSwapChain2_)));
    static_cast<void>(nativeSwapChain_->QueryInterface(IID_PPV_ARGS(&nativeSwapChain3_)));
    static_cast<void>(nativeSwapChain_->QueryInterface(IID_PPV_ARGS(&nativeSwapChain4_)));
    static_cast<void>(presentedSwapChain_->QueryInterface(IID_PPV_ARGS(&presentedSwapChain1_)));
    static_cast<void>(presentedSwapChain_->QueryInterface(IID_PPV_ARGS(&presentedSwapChain3_)));
    static_cast<void>(presentedSwapChain_->QueryInterface(IID_PPV_ARGS(&presentedSwapChain4_)));
}

GameSwapChain::~GameSwapChain()
{
    diagnostics::writeFormat(
        L"Game swap-chain teardown started: mode=%s streamlineSession=%u fsrSession=%u",
        sharedD3D12Presenter_ ? L"shared-d3d12-presenter" : L"native-d3d11",
        ownsStreamlineSession_ ? 1U : 0U,
        ownsFsrSession_ ? 1U : 0U);
    stopPresentationWorker();
    detachCallbacks();
    dlssPass_.reset();
    reshade_.stop();
    BOOL fullscreen = FALSE;
    IDXGISwapChain* const fullscreenSwapChain = directFrameGenerationRequested_
        ? nativeSwapChain_.Get() : presentedSwapChain_.Get();
    if (fullscreenSwapChain != nullptr &&
        SUCCEEDED(fullscreenSwapChain->GetFullscreenState(&fullscreen, nullptr)) && fullscreen) {
        static_cast<void>(fullscreenSwapChain->SetFullscreenState(FALSE, nullptr));
    }
    taaStreamlinePass_.reset();
    backBuffers_.reset();
    nativeRenderTargets_.clear();
    if (ownsStreamlineSession_)
        StreamlineRuntime::instance().shutdown();
    presentedSwapChain4_.Reset();
    presentedSwapChain3_.Reset();
    presentedSwapChain1_.Reset();
    presentedSwapChain_.Reset();
    nativeSwapChain4_.Reset();
    nativeSwapChain3_.Reset();
    nativeSwapChain2_.Reset();
    nativeSwapChain1_.Reset();
    nativeSwapChain_.Reset();
    swapChainFactory_.Reset();
    immediateContext_.Reset();
    d3d11Device_.Reset();
    presentCommandQueue_.Reset();
    nativeCommandQueue_.Reset();
    queueCreationDevice_.Reset();
    d3d12Device_.Reset();
    if (ownsFsrSession_)
        fsr_->shutdown();
    if (ownsFsrSession_ || ownsStreamlineSession_)
        upscaling::setSessionBackend(UpscalerBackend::off);
    if (sharedD3D12Presenter_)
        sharedPresenterSwapChainExists.store(false);
    diagnostics::write(L"Game swap-chain teardown completed");
}

void GameSwapChain::detachCallbacks() noexcept
{
    const bool hadCallbacks = ownsPostTaaCallback_ ||
        ownsTemporalAaCallback_ || ownsDlssCallback_ || ownsFrameCapture_;
    if (ownsDlssCallback_)
        d3d11ContextHooks::unregisterTemporalAaReplacementCallback();
    ownsDlssCallback_ = false;
    if (ownsPostTaaCallback_)
        d3d11ContextHooks::unregisterPostTaaDrawCallback();
    if (ownsTemporalAaCallback_) {
        d3d11ContextHooks::unregisterTemporalAaDrawCallback();
    }
    if (ownsFrameCapture_)
        static_cast<void>(d3d11ContextHooks::detach());
    ownsPostTaaCallback_ = false;
    ownsTemporalAaCallback_ = false;
    ownsFrameCapture_ = false;
    if (hadCallbacks)
        diagnostics::write(L"Game swap-chain callbacks detached");
}

HRESULT GameSwapChain::retireGpuWork() noexcept
{
    const HRESULT drainResult = drainPresentationWorker();
    if (FAILED(drainResult))
        return drainResult;
    if (taaStreamlinePass_ != nullptr) {
        const HRESULT result = taaStreamlinePass_->retire();
        if (FAILED(result))
            return result;
    }
    if (directFrameGeneration_ != nullptr) {
        const HRESULT result = directFrameGeneration_->retire();
        if (FAILED(result))
            return result;
    }
    if (backBuffers_ != nullptr) {
        const HRESULT result = backBuffers_->releaseForResize();
        if (FAILED(result))
            return result;
    }
    return fsr_ != nullptr && taaStreamlinePass_ == nullptr
        ? fsr_->retire() : S_OK;
}

HRESULT GameSwapChain::QueryInterface(REFIID interfaceId, void** object)
{
    if (object == nullptr)
        return E_POINTER;
    *object = nullptr;

    if (IsEqualIID(interfaceId, __uuidof(IUnknown)) ||
        IsEqualIID(interfaceId, __uuidof(IDXGIObject)) ||
        IsEqualIID(interfaceId, __uuidof(IDXGIDeviceSubObject)) ||
        IsEqualIID(interfaceId, __uuidof(IDXGISwapChain))) {
        *object = static_cast<IDXGISwapChain4*>(this);
        AddRef();
        return S_OK;
    }
    if ((IsEqualIID(interfaceId, __uuidof(IDXGISwapChain1)) && nativeSwapChain1_ != nullptr) ||
        (IsEqualIID(interfaceId, __uuidof(IDXGISwapChain2)) && nativeSwapChain2_ != nullptr) ||
        (IsEqualIID(interfaceId, __uuidof(IDXGISwapChain3)) && nativeSwapChain3_ != nullptr) ||
        (IsEqualIID(interfaceId, __uuidof(IDXGISwapChain4)) && nativeSwapChain4_ != nullptr)) {
        *object = static_cast<IDXGISwapChain4*>(this);
        AddRef();
        return S_OK;
    }

    return E_NOINTERFACE;
}

ULONG GameSwapChain::AddRef()
{
    return referenceCount_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG GameSwapChain::Release()
{
    const ULONG count = referenceCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (count == 0) {
        const DWORD presentationThread = presentationThreadId_.load(std::memory_order_acquire);
        if (presentationThread != 0 && presentationThread != GetCurrentThreadId()) {
            retainedSwapChain.store(this, std::memory_order_release);
            diagnostics::writeError(
                L"Final swap-chain release occurred outside the presentation thread; "
                L"retaining the renderer until exit and disabling DLSSFrameGen creation",
                RPC_E_WRONG_THREAD);
            return 0;
        }
        detachCallbacks();
        std::unique_lock lock(presentMutex_);
        const HRESULT result = retireGpuWork();
        if (FAILED(result) && (fsr_ != nullptr || (d3d12Device_ != nullptr &&
            SUCCEEDED(d3d12Device_->GetDeviceRemovedReason())))) {
            retainedSwapChain.store(this, std::memory_order_release);
            diagnostics::writeError(
                L"GPU or FSR presentation retirement failed; retaining the renderer until exit and disabling DLSSFrameGen creation",
                result);
            return 0;
        }
        lock.unlock();
        delete this;
    }
    return count;
}

HRESULT GameSwapChain::SetPrivateData(REFGUID name, UINT dataSize, const void* data)
{
    return nativeSwapChain_->SetPrivateData(name, dataSize, data);
}

HRESULT GameSwapChain::SetPrivateDataInterface(REFGUID name, const IUnknown* unknown)
{
    return nativeSwapChain_->SetPrivateDataInterface(name, unknown);
}

HRESULT GameSwapChain::GetPrivateData(REFGUID name, UINT* dataSize, void* data)
{
    return nativeSwapChain_->GetPrivateData(name, dataSize, data);
}

HRESULT GameSwapChain::GetParent(REFIID interfaceId, void** parent)
{
    if (swapChainFactory_ != nullptr) {
        const HRESULT factoryResult = swapChainFactory_->QueryInterface(interfaceId, parent);
        if (SUCCEEDED(factoryResult))
            return factoryResult;
    }
    return nativeSwapChain_->GetParent(interfaceId, parent);
}

HRESULT GameSwapChain::GetDevice(REFIID interfaceId, void** device)
{
    if (device == nullptr)
        return E_POINTER;
    *device = nullptr;
    return d3d11Device_->QueryInterface(interfaceId, device);
}

HRESULT GameSwapChain::Present(UINT syncInterval, UINT flags)
{
    return present(syncInterval, flags, nullptr);
}

HRESULT GameSwapChain::GetBuffer(UINT index, REFIID interfaceId, void** surface)
{
    std::scoped_lock lock(presentMutex_);
    HRESULT result = backBufferStatus_;
    if (!sharedD3D12Presenter_)
        result = presentedSwapChain_->GetBuffer(index, interfaceId, surface);
    else if (backBuffers_ != nullptr)
        result = backBuffers_->get(index, interfaceId, surface);
    if (!getBufferLogged_) {
        getBufferLogged_ = true;
        if (FAILED(result)) {
            diagnostics::writeError(L"First game swap-chain GetBuffer", result);
        }
    }
    return result;
}

HRESULT GameSwapChain::SetFullscreenState(BOOL fullscreen, IDXGIOutput* target)
{
    std::scoped_lock lock(presentMutex_);
    const HRESULT drainResult = drainPresentationWorker();
    if (FAILED(drainResult))
        return drainResult;
    diagnostics::writeFormat(
        L"Fullscreen transition requested: fullscreen=%u target=%p mode=%s",
        fullscreen ? 1U : 0U,
        target,
        sharedD3D12Presenter_ ? L"shared-d3d12-presenter" : L"native-d3d11");
    BOOL wasFullscreen = FALSE;
    Microsoft::WRL::ComPtr<IDXGIOutput> previousTarget;
    IDXGISwapChain* const fullscreenSwapChain = directFrameGenerationRequested_
        ? nativeSwapChain_.Get() : presentedSwapChain_.Get();
    if (sharedD3D12Presenter_) {
        const HRESULT result = fullscreenSwapChain->GetFullscreenState(
            &wasFullscreen, &previousTarget);
        if (FAILED(result))
            return result;
    }
    d3d11ContextHooks::releaseCachedViews();
    if (taaStreamlinePass_ != nullptr) {
        const HRESULT result = taaStreamlinePass_->beginResize();
        if (FAILED(result))
            return result;
    }
    // game keeps its output leaving fullscreen but DXGI needs a null target there
    HRESULT result = fullscreenSwapChain->SetFullscreenState(
        fullscreen, fullscreen ? target : nullptr);
    if (SUCCEEDED(result) && sharedD3D12Presenter_ &&
        ((wasFullscreen != FALSE) != (fullscreen != FALSE) || (fullscreen && target != nullptr))) {
        // ReShade's RT descriptors point at the old native buffers
        reshade_.beforeResize();
        result = rebuildNativeBuffers(fullscreenSwapChain);
        backBufferStatus_ = result;
        if (FAILED(result)) {
            diagnostics::writeError(L"Resizing DXGI buffers after fullscreen transition", result);
            const HRESULT resizeFailure = result;
            const HRESULT rollbackResult = fullscreenSwapChain->SetFullscreenState(
                wasFullscreen, wasFullscreen ? previousTarget.Get() : nullptr);
            HRESULT rebuildResult = rollbackResult;
            if (SUCCEEDED(rollbackResult))
                rebuildResult = rebuildNativeBuffers(fullscreenSwapChain);
            if (FAILED(rollbackResult)) {
                diagnostics::writeError(L"Rolling back the fullscreen transition", rollbackResult);
            } else if (FAILED(rebuildResult)) {
                diagnostics::writeError(
                    L"Rebuilding DXGI buffers after fullscreen rollback", rebuildResult);
            }
            backBufferStatus_ = SUCCEEDED(rebuildResult) ? S_OK : rebuildResult;
            result = resizeFailure;
        }
        if (SUCCEEDED(backBufferStatus_))
            reshade_.afterResize();
    }
    if (taaStreamlinePass_ != nullptr)
        taaStreamlinePass_->finishResize();
    if (FAILED(result)) {
        diagnostics::writeError(L"Applying the fullscreen transition", result);
    } else {
        diagnostics::writeFormat(
            L"Fullscreen transition completed: fullscreen=%u", fullscreen ? 1U : 0U);
    }
    return result;
}

HRESULT GameSwapChain::GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target)
{
    return nativeSwapChain_->GetFullscreenState(fullscreen, target);
}

HRESULT GameSwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC* desc)
{
    return nativeSwapChain_->GetDesc(desc);
}

HRESULT GameSwapChain::ResizeBuffers(
    UINT bufferCount,
    UINT width,
    UINT height,
    DXGI_FORMAT format,
    UINT flags)
{
    std::scoped_lock lock(presentMutex_);
    diagnostics::writeFormat(
        L"ResizeBuffers requested: count=%u width=%u height=%u format=%u flags=0x%08X mode=%s",
        bufferCount,
        width,
        height,
        static_cast<UINT>(format),
        flags,
        sharedD3D12Presenter_ ? L"shared-d3d12-presenter" : L"native-d3d11");
    const UINT resizeFlags = sharedPresenterResizeFlags(flags);
    const HRESULT result = beginBufferResize();
    if (FAILED(result))
        return result;
    IDXGISwapChain* const resizeSwapChain = directFrameGenerationRequested_
        ? nativeSwapChain_.Get() : presentedSwapChain_.Get();
    const HRESULT resizeResult = resizeSwapChain->ResizeBuffers(
        bufferCount,
        width,
        height,
        format,
        resizeFlags);
    const HRESULT finishResult = finishBufferResize(resizeResult);
    if (FAILED(finishResult))
        diagnostics::writeError(L"ResizeBuffers", finishResult);
    else
        diagnostics::write(L"ResizeBuffers completed");
    return finishResult;
}

HRESULT GameSwapChain::ResizeTarget(const DXGI_MODE_DESC* targetModeDesc)
{
    std::scoped_lock lock(presentMutex_);
    const HRESULT drainResult = drainPresentationWorker();
    if (FAILED(drainResult))
        return drainResult;
    if (taaStreamlinePass_ != nullptr) {
        const HRESULT result = taaStreamlinePass_->beginResize();
        if (FAILED(result))
            return result;
    }
    IDXGISwapChain* const resizeSwapChain = directFrameGenerationRequested_
        ? nativeSwapChain_.Get() : presentedSwapChain_.Get();
    const HRESULT result = resizeSwapChain->ResizeTarget(targetModeDesc);
    if (taaStreamlinePass_ != nullptr)
        taaStreamlinePass_->finishResize();
    return result;
}

HRESULT GameSwapChain::GetContainingOutput(IDXGIOutput** output)
{
    return nativeSwapChain_->GetContainingOutput(output);
}

HRESULT GameSwapChain::GetFrameStatistics(DXGI_FRAME_STATISTICS* stats)
{
    return nativeSwapChain_->GetFrameStatistics(stats);
}

HRESULT GameSwapChain::GetLastPresentCount(UINT* lastPresentCount)
{
    return nativeSwapChain_->GetLastPresentCount(lastPresentCount);
}

HRESULT GameSwapChain::GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc)
{
    return nativeSwapChain1_ != nullptr
        ? nativeSwapChain1_->GetDesc1(desc)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc)
{
    return nativeSwapChain1_ != nullptr
        ? nativeSwapChain1_->GetFullscreenDesc(desc)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::GetHwnd(HWND* window)
{
    return nativeSwapChain1_ != nullptr
        ? nativeSwapChain1_->GetHwnd(window)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::GetCoreWindow(REFIID interfaceId, void** window)
{
    return nativeSwapChain1_ != nullptr
        ? nativeSwapChain1_->GetCoreWindow(interfaceId, window)
        : DXGI_ERROR_UNSUPPORTED;
}

BOOL GameSwapChain::IsTemporaryMonoSupported()
{
    return nativeSwapChain1_ != nullptr
        ? nativeSwapChain1_->IsTemporaryMonoSupported()
        : FALSE;
}

HRESULT GameSwapChain::GetRestrictToOutput(IDXGIOutput** output)
{
    return nativeSwapChain1_ != nullptr
        ? nativeSwapChain1_->GetRestrictToOutput(output)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::SetBackgroundColor(const DXGI_RGBA* color)
{
    return nativeSwapChain1_ != nullptr
        ? nativeSwapChain1_->SetBackgroundColor(color)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::GetBackgroundColor(DXGI_RGBA* color)
{
    return nativeSwapChain1_ != nullptr
        ? nativeSwapChain1_->GetBackgroundColor(color)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::SetRotation(DXGI_MODE_ROTATION rotation)
{
    return nativeSwapChain1_ != nullptr
        ? nativeSwapChain1_->SetRotation(rotation)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::GetRotation(DXGI_MODE_ROTATION* rotation)
{
    return nativeSwapChain1_ != nullptr
        ? nativeSwapChain1_->GetRotation(rotation)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::SetSourceSize(UINT width, UINT height)
{
    return nativeSwapChain2_ != nullptr
        ? nativeSwapChain2_->SetSourceSize(width, height)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::GetSourceSize(UINT* width, UINT* height)
{
    return nativeSwapChain2_ != nullptr
        ? nativeSwapChain2_->GetSourceSize(width, height)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::SetMaximumFrameLatency(UINT maximumLatency)
{
    return nativeSwapChain2_ != nullptr
        ? nativeSwapChain2_->SetMaximumFrameLatency(maximumLatency)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::GetMaximumFrameLatency(UINT* maximumLatency)
{
    return nativeSwapChain2_ != nullptr
        ? nativeSwapChain2_->GetMaximumFrameLatency(maximumLatency)
        : DXGI_ERROR_UNSUPPORTED;
}

HANDLE GameSwapChain::GetFrameLatencyWaitableObject()
{
    return nativeSwapChain2_ != nullptr
        ? nativeSwapChain2_->GetFrameLatencyWaitableObject()
        : nullptr;
}

HRESULT GameSwapChain::SetMatrixTransform(const DXGI_MATRIX_3X2_F* matrix)
{
    return nativeSwapChain2_ != nullptr
        ? nativeSwapChain2_->SetMatrixTransform(matrix)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::GetMatrixTransform(DXGI_MATRIX_3X2_F* matrix)
{
    return nativeSwapChain2_ != nullptr
        ? nativeSwapChain2_->GetMatrixTransform(matrix)
        : DXGI_ERROR_UNSUPPORTED;
}

UINT GameSwapChain::GetCurrentBackBufferIndex()
{
    return currentBackBufferIndex();
}

HRESULT GameSwapChain::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE colorSpace, UINT* support)
{
    return nativeSwapChain3_ != nullptr
        ? nativeSwapChain3_->CheckColorSpaceSupport(colorSpace, support)
        : DXGI_ERROR_UNSUPPORTED;
}

HRESULT GameSwapChain::SetColorSpace1(DXGI_COLOR_SPACE_TYPE colorSpace)
{
    const HRESULT result = nativeSwapChain3_ != nullptr
        ? nativeSwapChain3_->SetColorSpace1(colorSpace)
        : DXGI_ERROR_UNSUPPORTED;
    diagnostics::writeFormat(
        L"SetColorSpace1: colorSpace=%u target=native result=0x%08lX",
        static_cast<UINT>(colorSpace),
        static_cast<unsigned long>(result));
    return result;
}

HRESULT GameSwapChain::ResizeBuffers1(
    UINT bufferCount,
    UINT width,
    UINT height,
    DXGI_FORMAT format,
    UINT flags,
    const UINT* creationNodeMask,
    IUnknown* const* presentQueue)
{
    std::scoped_lock lock(presentMutex_);
    diagnostics::writeFormat(
        L"ResizeBuffers1 requested: count=%u width=%u height=%u format=%u flags=0x%08X mode=%s",
        bufferCount,
        width,
        height,
        static_cast<UINT>(format),
        flags,
        sharedD3D12Presenter_ ? L"shared-d3d12-presenter" : L"native-d3d11");
    IDXGISwapChain3* const resizeSwapChain = directFrameGenerationRequested_
        ? nativeSwapChain3_.Get() : presentedSwapChain3_.Get();
    if (resizeSwapChain == nullptr || nativeSwapChain3_ == nullptr)
        return DXGI_ERROR_UNSUPPORTED;
    UINT resizeFlags = flags;
    const UINT* resizeNodeMasks = creationNodeMask;
    IUnknown* const* resizeQueues = presentQueue;
    std::vector<UINT> nodeMasks;
    std::vector<IUnknown*> queues;
    if (sharedD3D12Presenter_) {
        // game queues are swapped for our own queue, one per buffer
        resizeFlags = sharedPresenterResizeFlags(flags);
        DXGI_SWAP_CHAIN_DESC desc{};
        const HRESULT descResult = nativeSwapChain_->GetDesc(&desc);
        if (FAILED(descResult))
            return descResult;
        const UINT queueCount = bufferCount == 0 ? desc.BufferCount : bufferCount;
        try {
            nodeMasks.assign(queueCount, 0);
            queues.assign(
                queueCount,
                directFrameGenerationRequested_
                    ? nativeCommandQueue_.Get()
                    : presentCommandQueue_.Get());
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        if (creationNodeMask != nullptr) {
            for (UINT index = 0; index < queueCount; ++index)
                nodeMasks[index] = creationNodeMask[index];
        }
        resizeNodeMasks = nodeMasks.data();
        resizeQueues = queues.data();
    }

    const HRESULT beginResult = beginBufferResize();
    if (FAILED(beginResult))
        return beginResult;
    const HRESULT resizeResult = resizeSwapChain->ResizeBuffers1(
        bufferCount,
        width,
        height,
        format,
        resizeFlags,
        resizeNodeMasks,
        resizeQueues);
    const HRESULT finishResult = finishBufferResize(resizeResult);
    if (FAILED(finishResult))
        diagnostics::writeError(L"ResizeBuffers1", finishResult);
    else
        diagnostics::write(L"ResizeBuffers1 completed");
    return finishResult;
}

UINT GameSwapChain::sharedPresenterResizeFlags(UINT requestedFlags) const noexcept
{
    if (!sharedD3D12Presenter_)
        return requestedFlags;
    DXGI_SWAP_CHAIN_DESC description{};
    if (FAILED(nativeSwapChain_->GetDesc(&description)))
        return requestedFlags;
    constexpr UINT immutableFlags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING |
        DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    return requestedFlags | (description.Flags & immutableFlags);
}

HRESULT GameSwapChain::SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata)
{
    const HRESULT result = nativeSwapChain4_ != nullptr
        ? nativeSwapChain4_->SetHDRMetaData(type, size, metadata)
        : DXGI_ERROR_UNSUPPORTED;
    diagnostics::writeFormat(
        L"SetHDRMetaData: type=%u size=%u target=native result=0x%08lX",
        static_cast<UINT>(type),
        size,
        static_cast<unsigned long>(result));
    return result;
}

HRESULT GameSwapChain::createBackBuffers() noexcept
{
    IDXGISwapChain4* const bufferSwapChain = directFrameGenerationRequested_
        ? nativeSwapChain4_.Get()
        : presentedSwapChain4_.Get();
    if (bufferSwapChain == nullptr) {
        backBufferStatus_ = DXGI_ERROR_UNSUPPORTED;
        return backBufferStatus_;
    }
    // Streamline supplies the presented buffers; the game renders into a stable d3d11 texture owned
    // by BackBuffers
    std::unique_ptr<BackBuffers> buffers(new (std::nothrow) BackBuffers(
        bufferSwapChain,
        d3d11Device_.Get(),
        immediateContext_.Get(),
        d3d12Device_.Get(),
        nativeCommandQueue_.Get()));
    if (buffers == nullptr) {
        backBufferStatus_ = E_OUTOFMEMORY;
        return E_OUTOFMEMORY;
    }

    const HRESULT result = buffers->create();
    if (FAILED(result)) {
        backBufferStatus_ = result;
        diagnostics::writeError(L"Creating shared-presenter swap-chain buffers", result);
        return result;
    }
    backBuffers_ = std::move(buffers);
    backBufferStatus_ = S_OK;
    return S_OK;
}

HRESULT GameSwapChain::createDirectFrameGeneration() noexcept
{
    if (backBuffers_ == nullptr || d3d12Device_ == nullptr)
        return E_UNEXPECTED;
    ID3D12Resource* const color = backBuffers_->nativeResource(0);
    if (color == nullptr)
        return E_UNEXPECTED;
    std::unique_ptr<DirectFrameGeneration> provider(
        new (std::nothrow) DirectFrameGeneration);
    if (provider == nullptr)
        return E_OUTOFMEMORY;
    const UpscalerBackend backend = upscaling::sessionBackend();
    const std::uint32_t generatedFrames = backend == UpscalerBackend::nvidia ? 5U : 1U;
    const HRESULT result = provider->create(
        backend,
        d3d12Device_.Get(),
        color->GetDesc(),
        generatedFrames);
    if (FAILED(result))
        return result;
    directFrameGeneration_ = std::move(provider);
    directFrameGenerationColor_ = color->GetDesc();
    return S_OK;
}

HRESULT GameSwapChain::recreateDirectFrameGeneration() noexcept
{
    directFrameGeneration_.reset();
    const HRESULT result = createDirectFrameGeneration();
    if (SUCCEEDED(result) && presentationWorker_ != nullptr)
        presentationWorker_->providerResult.store(S_OK, std::memory_order_release);
    return result;
}

void GameSwapChain::applyFrameGenerationPresetChange() noexcept
{
    if (directFrameGeneration_ == nullptr ||
        directFrameGeneration_->backend() != UpscalerBackend::nvidia ||
        !rtx40Mfg::takeFrameGenerationRelatchRequest()) {
        return;
    }
    const rtx40Mfg::FrameGenerationPresetState preset = rtx40Mfg::readFrameGenerationPreset();
    if (!preset.restartRequired || !preset.liveSwitchSupported)
        return;
    // core latches a new preset only while no DLSS-G feature exists, and the generator holds it, so
    // destroy it first
    const HRESULT drainResult = drainPresentationWorker();
    if (FAILED(drainResult)) {
        diagnostics::writeError(
            L"Waiting for direct presents before switching the DLSS-G preset", drainResult);
        return;
    }
    directFrameGeneration_.reset();
    if (!rtx40Mfg::relatchFrameGenerationPreset())
        diagnostics::write(L"The DLSS-G preset change needs a game restart");
    const HRESULT result = recreateDirectFrameGeneration();
    if (FAILED(result)) {
        diagnostics::writeError(L"Restarting direct Frame Generation after a preset change", result);
        return;
    }
    clearPresentationWorkerError();
}

HRESULT GameSwapChain::rebuildNativeBuffers(IDXGISwapChain* swapChain) noexcept
{
    d3d11ContextHooks::releaseCachedViews();
    directFrameGeneration_.reset();
    // finishBufferResize leaves no BackBuffers if recreating failed
    if (backBuffers_ == nullptr)
        return FAILED(backBufferStatus_) ? backBufferStatus_ : E_UNEXPECTED;
    HRESULT result = backBuffers_->resizeNativeBuffers(swapChain);
    if (SUCCEEDED(result) && directFrameGenerationRequested_)
        result = recreateDirectFrameGeneration();
    if (SUCCEEDED(result))
        clearPresentationWorkerError();
    return result;
}

void GameSwapChain::clearPresentationWorkerError() noexcept
{
    if (presentationWorker_ != nullptr)
        presentationWorker_->result.store(S_OK, std::memory_order_release);
}

HRESULT GameSwapChain::beginBufferResize() noexcept
{
    diagnostics::write(L"Swap-chain buffer retirement started");
    d3d11ContextHooks::releaseCachedViews();
    HRESULT result = drainPresentationWorker();
    if (FAILED(result))
        return result;
    if (dlssPass_ != nullptr)
        dlssPass_->reset();
    if (taaStreamlinePass_ != nullptr) {
        result = taaStreamlinePass_->beginResize();
        if (FAILED(result))
            return result;
    }
    if (backBuffers_ != nullptr) {
        result = backBuffers_->releaseForResize();
        if (FAILED(result)) {
            backBuffers_->restoreBindingsAfterPresent();
            if (taaStreamlinePass_ != nullptr)
                taaStreamlinePass_->finishResize();
            return result;
        }
    }
    if (fsr_ != nullptr && taaStreamlinePass_ == nullptr) {
        const HRESULT result = fsr_->retire();
        if (FAILED(result)) {
            if (backBuffers_ != nullptr)
                backBuffers_->restoreBindingsAfterPresent();
            return result;
        }
    }
    reshade_.beforeResize();
    nativeRenderTargets_.clear();
    diagnostics::write(L"Swap-chain buffer retirement completed");
    return S_OK;
}

HRESULT GameSwapChain::finishBufferResize(HRESULT resizeResult) noexcept
{
    HRESULT result = S_OK;
    if (!sharedD3D12Presenter_) {
        result = createNativeRenderTargets();
    } else if (FAILED(resizeResult)) {
        result = backBuffers_ != nullptr
            ? backBuffers_->restoreAfterFailedResize() : E_UNEXPECTED;
        if (SUCCEEDED(result)) {
            backBufferStatus_ = S_OK;
        } else {
            backBufferStatus_ = result;
        }
    } else {
        backBuffers_.reset();
        result = createBackBuffers();
    }
    if (SUCCEEDED(result) && directFrameGenerationRequested_) {
        // upscaling mode switch resizes to the same size so the game rebuilds targets; FG provider
        // holds no swap-chain buffers so keep it, no NGX restart
        ID3D12Resource* const color = backBuffers_ != nullptr
            ? backBuffers_->nativeResource(0) : nullptr;
        D3D12_RESOURCE_DESC colorDescription{};
        if (color != nullptr)
            colorDescription = color->GetDesc();
        if (directFrameGeneration_ == nullptr || color == nullptr ||
            colorDescription.Width != directFrameGenerationColor_.Width ||
            colorDescription.Height != directFrameGenerationColor_.Height ||
            colorDescription.Format != directFrameGenerationColor_.Format) {
            result = recreateDirectFrameGeneration();
        }
    }
    if (FAILED(result)) {
        directFrameGeneration_.reset();
        backBufferStatus_ = result;
    }
    if (SUCCEEDED(result) && taaStreamlinePass_ != nullptr) {
        DXGI_SWAP_CHAIN_DESC description{};
        if (SUCCEEDED(nativeSwapChain_->GetDesc(&description))) {
            taaStreamlinePass_->setOutputSize(description.BufferDesc.Width, description.BufferDesc.Height);
        }
    }
    if (taaStreamlinePass_ != nullptr)
        taaStreamlinePass_->finishResize();
    if (SUCCEEDED(result))
        reshade_.afterResize();
    if (SUCCEEDED(resizeResult) && SUCCEEDED(result))
        clearPresentationWorkerError();
    return FAILED(resizeResult) ? resizeResult : result;
}

HRESULT GameSwapChain::createNativeRenderTargets() noexcept
{
    nativeRenderTargets_.clear();

    DXGI_SWAP_CHAIN_DESC description{};
    HRESULT result = nativeSwapChain_->GetDesc(&description);
    if (FAILED(result)) {
        backBufferStatus_ = result;
        return result;
    }

    const bool flipModel = description.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL ||
        description.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const UINT bufferCount = flipModel ? std::max(description.BufferCount, 1U) : 1U;
    try {
        nativeRenderTargets_.reserve(bufferCount);
    } catch (const std::bad_alloc&) {
        backBufferStatus_ = E_OUTOFMEMORY;
        return E_OUTOFMEMORY;
    }

    for (UINT index = 0; index < bufferCount; ++index) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        result = nativeSwapChain_->GetBuffer(index, IID_PPV_ARGS(&texture));
        if (FAILED(result)) {
            nativeRenderTargets_.clear();
            backBufferStatus_ = result;
            return result;
        }

        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> renderTarget;
        result = d3d11Device_->CreateRenderTargetView(texture.Get(), nullptr, &renderTarget);
        if (FAILED(result)) {
            nativeRenderTargets_.clear();
            backBufferStatus_ = result;
            return result;
        }
        nativeRenderTargets_.push_back(std::move(renderTarget));
    }

    backBufferStatus_ = S_OK;
    diagnostics::writeFormat(
        L"Native D3D11 render targets created: width=%u height=%u format=%u count=%u "
        L"swapEffect=%u flags=0x%08X",
        description.BufferDesc.Width,
        description.BufferDesc.Height,
        static_cast<UINT>(description.BufferDesc.Format),
        bufferCount,
        static_cast<UINT>(description.SwapEffect),
        description.Flags);
    return S_OK;
}

UINT GameSwapChain::currentBackBufferIndex() const noexcept
{
    IDXGISwapChain3* const swapChain = directFrameGeneration_ != nullptr
        ? nativeSwapChain3_.Get()
        : presentedSwapChain3_.Get();
    return swapChain != nullptr
        ? swapChain->GetCurrentBackBufferIndex()
        : 0;
}

void GameSwapChain::temporalAaDraw(ID3D11DeviceContext* context, void* userData) noexcept
{
    GameSwapChain* swapChain = static_cast<GameSwapChain*>(userData);
    if (swapChain == nullptr)
        return;

    std::scoped_lock lock(swapChain->presentMutex_);

    if (swapChain->taaStreamlinePass_ == nullptr)
        return;

    swapChain->taaStreamlinePass_->afterTemporalAaDraw(context);
}

bool GameSwapChain::postTaaDraw(
    ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* sceneView,
    void* userData) noexcept
{
    GameSwapChain* swapChain = static_cast<GameSwapChain*>(userData);
    if (swapChain == nullptr)
        return false;
    std::scoped_lock lock(swapChain->presentMutex_);
    if (swapChain->taaStreamlinePass_ == nullptr)
        return false;
    return swapChain->taaStreamlinePass_->beforeFinalColorDraw(context, sceneView);
}

void GameSwapChain::postTaaDrawCompleted(ID3D11DeviceContext* context, void* userData) noexcept
{
    auto* swapChain = static_cast<GameSwapChain*>(userData);
    if (swapChain == nullptr)
        return;
    std::scoped_lock lock(swapChain->presentMutex_);
    if (swapChain->taaStreamlinePass_ != nullptr)
        swapChain->taaStreamlinePass_->afterFinalColorDraw(context);
}

void GameSwapChain::updateDlss() noexcept
{
    if (upscaling::settings().superResolution == SuperResolutionMode::off) {
        if (ownsDlssCallback_)
            d3d11ContextHooks::unregisterTemporalAaReplacementCallback();
        ownsDlssCallback_ = false;
        dlssPass_.reset();
        dlssSetupFailed_ = false;
        return;
    }
    if (dlssPass_ != nullptr || dlssSetupFailed_)
        return;

    HRESULT result = S_OK;
    if (!ownsFrameCapture_) {
        result = d3d11ContextHooks::attach(immediateContext_.Get());
        if (result == S_OK)
            ownsFrameCapture_ = true;
        else if (result == S_FALSE)
            result = DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    if (SUCCEEDED(result)) {
        dlssPass_.reset(new (std::nothrow) DlssTemporalPass);
        if (dlssPass_ == nullptr)
            result = E_OUTOFMEMORY;
    }
    DXGI_SWAP_CHAIN_DESC description{};
    if (SUCCEEDED(result))
        result = nativeSwapChain_->GetDesc(&description);
    if (SUCCEEDED(result)) {
        dlssPass_->beginPresentedFrame(
            description.BufferDesc.Width, description.BufferDesc.Height);
        result = d3d11ContextHooks::registerTemporalAaReplacementCallback(
            &DlssTemporalPass::beforeDraw, dlssPass_.get(), &DlssTemporalPass::afterDraw);
    }
    if (FAILED(result)) {
        dlssPass_.reset();
        dlssSetupFailed_ = true;
        dlss::reportSetupFailure(result);
        diagnostics::writeError(L"Attaching the DLSS temporal pass", result);
        return;
    }
    ownsDlssCallback_ = true;
    if (!d3d11ContextHooks::temporalAaShaderDiscovered())
        d3d11ContextHooks::restartTemporalAaShaderDiscovery();
    diagnostics::write(L"DLSS temporal pass attached");
}

HRESULT GameSwapChain::startPresentationWorker() noexcept
{
    if (presentationWorker_ != nullptr || directFrameGeneration_ == nullptr ||
        nativeCommandQueue_ == nullptr) {
        return E_UNEXPECTED;
    }
    std::unique_ptr<PresentationWorker> worker(new (std::nothrow) PresentationWorker);
    if (worker == nullptr)
        return E_OUTOFMEMORY;
    QueryPerformanceFrequency(&worker->frequency);
    DXGI_SWAP_CHAIN_DESC description{};
    if (SUCCEEDED(nativeSwapChain_->GetDesc(&description)))
        worker->window = description.OutputWindow;
    worker->pacingTimer = createTimer(worker->pacingTimerHighResolution);
    worker->generationTimer = createTimer(worker->generationTimerHighResolution);
    worker->holdTimer = createTimer(worker->holdTimerHighResolution);
    if (worker->pacingTimer == nullptr || worker->generationTimer == nullptr ||
        worker->holdTimer == nullptr) {
        diagnostics::writeError(
            L"Creating the presentation worker timers; waits will spin on SwitchToThread",
            HRESULT_FROM_WIN32(GetLastError()));
    }
    worker->gpuEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (worker->gpuEvent == nullptr)
        return HRESULT_FROM_WIN32(GetLastError());
    const HRESULT fenceResult =
        worker->presentFence.create(d3d12Device_.Get(), nativeCommandQueue_.Get());
    if (FAILED(fenceResult))
        return fenceResult;

    presentationWorker_ = std::move(worker);
    try {
        presentationWorker_->pacingThread = std::thread([this] { runFramePacing(); });
    } catch (...) {
        presentationWorker_.reset();
        return E_FAIL;
    }
    try {
        presentationWorker_->generationThread = std::thread([this] { runFrameGeneration(); });
    } catch (...) {
        stopPresentationWorker();
        return E_FAIL;
    }
    diagnostics::write(L"Frame Generation generation and pacing threads started");
    return S_OK;
}

void GameSwapChain::stopPresentationWorker() noexcept
{
    if (presentationWorker_ == nullptr)
        return;
    PresentationWorker& worker = *presentationWorker_;
    {
        std::scoped_lock lock(worker.mutex);
        worker.stopping = true;
    }
    worker.ready.notify_all();
    worker.changed.notify_all();
    // generation thread finishes queued jobs, pacing thread presents them and stops when nothing
    // more can be prepared
    if (worker.generationThread.joinable())
        worker.generationThread.join();
    {
        std::scoped_lock lock(worker.mutex);
        worker.generationStopped = true;
    }
    worker.preparedReady.notify_all();
    if (worker.pacingThread.joinable())
        worker.pacingThread.join();
    presentationWorker_.reset();
}

HRESULT GameSwapChain::submitStagedFrame(
    const StagedCopy& colorCopy,
    const DirectFrameGenerationInput& input,
    ID3D12CommandQueue* queue) noexcept
{
    // frame not generated or presented: signal every release even if a wait fails, the next use of
    // each ingress slot queues a d3d11 wait for it
    const HRESULT waitResult = backBuffers_->waitForStaged(colorCopy, queue);
    HRESULT snapshotResult = S_OK;
    if (taaStreamlinePass_ != nullptr && input.snapshotCopy.recorded())
        snapshotResult = taaStreamlinePass_->submitDirectFrame(input.snapshotCopy, queue);
    const HRESULT releaseResult = backBuffers_->releaseStaged(colorCopy);
    if (FAILED(waitResult))
        return waitResult;
    return FAILED(snapshotResult) ? snapshotResult : releaseResult;
}

// FSR FG context kept its textures after FG was turned off and the game stayed slow until restart;
// drain the worker and wait on the queue before destroying, the last generation may still run
void GameSwapChain::releaseFsrFrameGenerationIfOff() noexcept
{
    if (frameGeneration::enabled() || directFrameGeneration_ == nullptr ||
        upscaling::sessionBackend() != UpscalerBackend::fsr ||
        !FsrRuntime::instance().hasFgContext()) {
        return;
    }
    HRESULT result = directFrameGeneration_->retire();
    if (SUCCEEDED(result))
        result = FsrRuntime::instance().releaseFg();
    if (FAILED(result))
        diagnostics::writeError(L"Releasing FSR Frame Generation after it was turned off", result);
}

HRESULT GameSwapChain::drainPresentationWorker() noexcept
{
    if (presentationWorker_ == nullptr)
        return S_OK;
    PresentationWorker& worker = *presentationWorker_;
    std::unique_lock lock(worker.mutex);
    const bool drained = worker.changed.wait_for(
        lock,
        std::chrono::seconds(5),
        [&worker] {
        return worker.jobs.empty() && !worker.generating &&
            !worker.prepared.has_value() && !worker.presenting;
    });
    if (!drained)
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    return S_OK;
}

HRESULT GameSwapChain::presentDirect(
    UINT syncInterval,
    UINT flags,
    const DXGI_PRESENT_PARAMETERS* parameters) noexcept
{
    if (presentationWorker_ == nullptr || backBuffers_ == nullptr)
        return E_UNEXPECTED;
    const HRESULT previousResult =
        presentationWorker_->result.load(std::memory_order_acquire);
    if (FAILED(previousResult))
        return previousResult;
    const HRESULT providerResult =
        presentationWorker_->providerResult.exchange(S_OK, std::memory_order_acq_rel);
    if (FAILED(providerResult) && taaStreamlinePass_ != nullptr)
        taaStreamlinePass_->reportDirectFrameFailure(providerResult);
    const LONGLONG frequency = presentationWorker_->frequency.QuadPart;
    const double gameMilliseconds = presentationWorker_->lastReturn != 0
        ? ticksToMilliseconds(qpcNow() - presentationWorker_->lastReturn, frequency)
        : 0.0;

    std::size_t slot = presentationWorker_->slots.size();
    {
        std::unique_lock workerLock(presentationWorker_->mutex);
        const auto findSlot = [this, &slot] {
            for (std::size_t index = 0; index < presentationWorker_->slots.size(); ++index) {
                if (!presentationWorker_->slots[index]) {
                    slot = index;
                    return true;
                }
            }
            return presentationWorker_->stopping;
        };
        if (!findSlot()) {
            if ((flags & DXGI_PRESENT_DO_NOT_WAIT) != 0)
                return DXGI_ERROR_WAS_STILL_DRAWING;
            presentationWorker_->changed.wait(workerLock, findSlot);
        }
        if (presentationWorker_->stopping)
            return DXGI_ERROR_INVALID_CALL;
        presentationWorker_->slots[slot] = true;
    }

    const auto releaseSlot = [this, slot] {
        std::scoped_lock workerLock(presentationWorker_->mutex);
        presentationWorker_->slots[slot] = false;
        presentationWorker_->changed.notify_all();
    };

    backBuffers_->unbindForPresent();
    StagedCopy colorCopy;
    ID3D12Resource* color = nullptr;
    HRESULT result = backBuffers_->stageForPresent(colorCopy, &color);
    if (FAILED(result)) {
        releaseSlot();
        backBuffers_->restoreBindingsAfterPresent();
        return result;
    }
    // a frame that skips the worker must still submit its copies, their release signals end later
    // d3d11 waits; drain first so they stay behind taken frames
    const auto submitWithoutWorker = [this, &colorCopy](
                                         const DirectFrameGenerationInput& frameInput) {
        static_cast<void>(drainPresentationWorker());
        const HRESULT submitResult =
            submitStagedFrame(colorCopy, frameInput, nativeCommandQueue_.Get());
        if (FAILED(submitResult))
            diagnostics::writeError(L"Submitting direct frame copies", submitResult);
    };

    DirectFrameGenerationInput input;
    if (taaStreamlinePass_ != nullptr) {
        const HRESULT stageResult =
            taaStreamlinePass_->stageDirectFrame(color, colorCopy, input);
        if (FAILED(stageResult) && stageResult != E_PENDING) {
            submitWithoutWorker(input);
            releaseSlot();
            backBuffers_->restoreBindingsAfterPresent();
            return stageResult;
        }
        taaStreamlinePass_->beforePresent();
        taaStreamlinePass_->afterPresent(S_OK);
    }

    PresentationWorker::Job job;
    job.slot = slot;
    job.colorCopy = colorCopy;
    job.color = color;
    job.input = input;
    job.syncInterval = (std::min)(syncInterval, 1U);
    job.flags = flags & ~DXGI_PRESENT_DO_NOT_WAIT;
    job.usePresent1 = parameters != nullptr;
    const LONGLONG enqueued = qpcNow();
    job.enqueued = enqueued;
    job.gameMilliseconds = gameMilliseconds;
    try {
        if (parameters != nullptr && parameters->DirtyRectsCount != 0 &&
            parameters->pDirtyRects != nullptr) {
            job.dirtyRects.assign(
                parameters->pDirtyRects,
                parameters->pDirtyRects + parameters->DirtyRectsCount);
        }
    } catch (const std::bad_alloc&) {
        submitWithoutWorker(input);
        if (taaStreamlinePass_ != nullptr)
            taaStreamlinePass_->finishDirectFrame(input, E_OUTOFMEMORY, nullptr, 0);
        releaseSlot();
        backBuffers_->restoreBindingsAfterPresent();
        return E_OUTOFMEMORY;
    }
    if (parameters != nullptr && parameters->pScrollRect != nullptr) {
        job.scrollRect = *parameters->pScrollRect;
        job.hasScrollRect = true;
    }
    if (parameters != nullptr && parameters->pScrollOffset != nullptr) {
        job.scrollOffset = *parameters->pScrollOffset;
        job.hasScrollOffset = true;
    }
    bool workerStopping = false;
    try {
        std::unique_lock workerLock(presentationWorker_->mutex);
        // wait for the worker to take the pending frame instead of replacing it; replaced frames
        // cost GPU time (4x trace on RTX 4050 Laptop dropped 964 of 2120 frames, ~27 fps shown)
        if ((flags & DXGI_PRESENT_DO_NOT_WAIT) == 0) {
            presentationWorker_->changed.wait(workerLock, [this] {
                return presentationWorker_->jobs.empty() || presentationWorker_->stopping;
            });
        }
        if (presentationWorker_->stopping) {
            workerStopping = true;
        } else if (!presentationWorker_->jobs.empty()) {
            // replaced frame's copies are recorded but not submitted; they move into this job so the
            // worker submits them first
            PresentationWorker::Job& pending = presentationWorker_->jobs.back();
            job.replacedFrames.reserve(pending.replacedFrames.size() + 1U);
            for (const PresentationWorker::ReplacedFrame& frame : pending.replacedFrames)
                job.replacedFrames.push_back(frame);
            job.replacedFrames.push_back({pending.slot, pending.colorCopy, pending.input});
            pending = std::move(job);
            presentationWorker_->dropped.fetch_add(1, std::memory_order_relaxed);
        } else {
            presentationWorker_->jobs.push_back(std::move(job));
        }
    } catch (const std::bad_alloc&) {
        submitWithoutWorker(input);
        if (taaStreamlinePass_ != nullptr)
            taaStreamlinePass_->finishDirectFrame(input, E_OUTOFMEMORY, nullptr, 0);
        releaseSlot();
        backBuffers_->restoreBindingsAfterPresent();
        return E_OUTOFMEMORY;
    }
    if (workerStopping) {
        submitWithoutWorker(input);
        if (taaStreamlinePass_ != nullptr)
            taaStreamlinePass_->finishDirectFrame(input, DXGI_ERROR_INVALID_CALL, nullptr, 0);
        releaseSlot();
        backBuffers_->restoreBindingsAfterPresent();
        return DXGI_ERROR_INVALID_CALL;
    }
    presentationWorker_->ready.notify_one();
    backBuffers_->restoreBindingsAfterPresent(
        (flags & DXGI_PRESENT_DO_NOT_SEQUENCE) != 0);
    if (ownsFrameCapture_)
        d3d11FrameCapture::afterPresent();
    if (taaStreamlinePass_ != nullptr)
        taaStreamlinePass_->beginPresentedFrame();
    updateDlss();
    // DLSS pass evaluates once per presented frame and keeps its TAA substitution until this call
    if (dlssPass_ != nullptr) {
        DXGI_SWAP_CHAIN_DESC description{};
        if (SUCCEEDED(nativeSwapChain_->GetDesc(&description))) {
            dlssPass_->beginPresentedFrame(
                description.BufferDesc.Width, description.BufferDesc.Height);
        }
    }
    // return only after the worker takes this frame; returning early let the game read input while
    // this one sat behind earlier outputs (35 ms queued at 2x, 78 ms at 4x on RTX 4050 Laptop)
    if ((flags & DXGI_PRESENT_DO_NOT_WAIT) == 0) {
        {
            std::unique_lock workerLock(presentationWorker_->mutex);
            presentationWorker_->changed.wait(workerLock, [this] {
                return presentationWorker_->jobs.empty() || presentationWorker_->stopping;
            });
        }
        // generation takes each frame just in time for its first output, so queue time only ages
        // input; hold the game about that long, keeping 1 ms queued so frames aren't late
        const LONGLONG waited = qpcNow() - enqueued;
        const LONGLONG margin = frequency / 1000;
        LONGLONG& hold = presentationWorker_->holdTicks;
        if (waited > margin)
            hold += (waited - margin) / 2;
        else
            hold -= hold / 4 + margin / 4;
        hold = (std::clamp)(hold, 0LL, frequency / 20);
        if (hold > 0) {
            waitUntil(
                presentationWorker_->holdTimer,
                presentationWorker_->holdTimerHighResolution,
                frequency,
                qpcNow() + hold);
        }
    }
    presentationWorker_->lastReturn = qpcNow();
    return S_OK;
}

void GameSwapChain::runFrameGeneration() noexcept
{
    PresentationWorker& worker = *presentationWorker_;
    const LONGLONG frequency = worker.frequency.QuadPart;
    // smoothed time from taking a job to GPU generation finishing
    LONGLONG generationTicks = 0;
    for (;;) {
        PresentationWorker::Job job;
        std::size_t queueDepth = 0;
        UINT64 presentValue = 0;
        {
            std::unique_lock lock(worker.mutex);
            // at most one prepared frame; one generated earlier than due only shows older input
            worker.ready.wait(lock, [&worker] {
                return (!worker.jobs.empty() && !worker.prepared.has_value()) ||
                    (worker.stopping && worker.jobs.empty());
            });
            if (worker.jobs.empty())
                break;
            const LONGLONG start = worker.nextFrameDue - generationTicks - frequency / 500;
            if (!worker.stopping && worker.nextFrameDue != 0 && start > qpcNow()) {
                // game only adds or replaces jobs, so one is still queued after this wait
                lock.unlock();
                waitUntil(
                    worker.generationTimer, worker.generationTimerHighResolution, frequency, start);
                lock.lock();
            }
            job = std::move(worker.jobs.front());
            worker.jobs.pop_front();
            worker.generating = true;
            queueDepth = worker.jobs.size();
            presentValue = worker.slotPresentValue[job.slot];
        }
        worker.changed.notify_all();
        const LONGLONG dequeued = qpcNow();
        ID3D12CommandQueue* const queue = directFrameGeneration_ != nullptr
            ? directFrameGeneration_->queue() : nativeCommandQueue_.Get();
        // replaced frames submit copies here but release colors in the pacing thread: all color
        // releases share one fence, a lower value signaled late would end d3d11 waits on an ingress
        // texture still being copied
        for (const PresentationWorker::ReplacedFrame& frame : job.replacedFrames) {
            HRESULT replacedResult = backBuffers_->waitForStaged(frame.colorCopy, queue);
            if (taaStreamlinePass_ != nullptr && frame.input.snapshotCopy.recorded()) {
                const HRESULT snapshotResult =
                    taaStreamlinePass_->submitDirectFrame(frame.input.snapshotCopy, queue);
                if (SUCCEEDED(replacedResult))
                    replacedResult = snapshotResult;
            }
            if (FAILED(replacedResult))
                diagnostics::writeError(L"Submitting replaced direct frame copies", replacedResult);
            // snapshot copy ran on the generation queue; slot recycles on the present queue after
            // this value
            GeneratedFrameBatch submitted;
            if (directFrameGeneration_ != nullptr)
                static_cast<void>(directFrameGeneration_->signalSubmitted(submitted));
            if (taaStreamlinePass_ != nullptr) {
                taaStreamlinePass_->finishDirectFrame(
                    frame.input, S_FALSE, submitted.completionFence, submitted.completionValue);
            }
        }
        // present queue may still be copying this slot's outputs from its previous frame
        HRESULT stagedResult = presentValue != 0
            ? queue->Wait(worker.presentFence.fence(), presentValue) : S_OK;
        // color release signals on the present queue after the last output copy, the real-frame
        // fallback reads ingress there
        if (SUCCEEDED(stagedResult))
            stagedResult = backBuffers_->waitForStaged(job.colorCopy, queue);
        if (taaStreamlinePass_ != nullptr && job.input.snapshotCopy.recorded()) {
            const HRESULT snapshotResult =
                taaStreamlinePass_->submitDirectFrame(job.input.snapshotCopy, queue);
            if (SUCCEEDED(stagedResult))
                stagedResult = snapshotResult;
        }
        if (FAILED(stagedResult))
            diagnostics::writeError(L"Submitting direct frame copies", stagedResult);
        GeneratedFrameBatch batch;
        HRESULT generationResult = S_FALSE;
        if (SUCCEEDED(stagedResult) && directFrameGeneration_ != nullptr &&
            job.input.valid() &&
            SUCCEEDED(worker.providerResult.load(std::memory_order_acquire))) {
            generationResult = directFrameGeneration_->generate(job.slot, job.input, batch);
        }
        if (FAILED(generationResult)) {
            diagnostics::writeError(L"Generating a direct frame; presenting the real frame", generationResult);
            worker.providerResult.store(generationResult, std::memory_order_release);
            batch = {};
        }
        if (batch.real == nullptr)
            batch.real = job.color;
        if (batch.completionFence == nullptr && directFrameGeneration_ != nullptr) {
            const HRESULT signalResult = directFrameGeneration_->signalSubmitted(batch);
            if (FAILED(signalResult))
                diagnostics::writeError(L"Signaling direct frame copy completion", signalResult);
        }
        // outputs are timed on the CPU; a Present behind unfinished GPU work lands when that work
        // ends, so hand over only once finished
        ID3D12Fence* const readyFence = batch.completionFence != nullptr
            ? batch.completionFence : job.colorCopy.readyFence;
        const UINT64 readyValue = batch.completionFence != nullptr
            ? batch.completionValue : job.colorCopy.readyValue;
        // a leftover registration from a timed-out wait can set the event early, recheck the
        // completed value after each wake
        const ULONGLONG waitStarted = GetTickCount64();
        while (SUCCEEDED(stagedResult) && readyFence != nullptr &&
               readyFence->GetCompletedValue() < readyValue) {
            const ULONGLONG elapsed = GetTickCount64() - waitStarted;
            if (elapsed >= 100 ||
                FAILED(readyFence->SetEventOnCompletion(readyValue, worker.gpuEvent)) ||
                WaitForSingleObject(worker.gpuEvent, static_cast<DWORD>(100 - elapsed)) !=
                    WAIT_OBJECT_0) {
                break;
            }
        }
        const LONGLONG generationReady = qpcNow();
        const LONGLONG generationSample = generationReady - dequeued;
        generationTicks = generationTicks == 0
            ? generationSample
            : generationTicks + (generationSample - generationTicks) / 4;

        PresentationWorker::PreparedFrame prepared;
        prepared.job = std::move(job);
        prepared.batch = batch;
        prepared.stagedResult = stagedResult;
        prepared.dequeued = dequeued;
        prepared.generationReady = generationReady;
        prepared.queueDepth = queueDepth;
        {
            std::scoped_lock lock(worker.mutex);
            worker.prepared = std::move(prepared);
            worker.generating = false;
        }
        worker.preparedReady.notify_one();
        worker.changed.notify_all();
    }
}

void GameSwapChain::runFramePacing() noexcept
{
    PresentationWorker& worker = *presentationWorker_;
    // outputs are timed to fractions of a frame; at normal priority game threads can delay the wake
    // past the target
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    const auto updatePacingTrace = [&worker] {
        const bool requested = upscaling::settings().frameGenerationPacingTrace;
        if (!requested && worker.trace != INVALID_HANDLE_VALUE) {
            CloseHandle(worker.trace);
            worker.trace = INVALID_HANDLE_VALUE;
            return;
        }
        if (!requested || worker.trace != INVALID_HANDLE_VALUE)
            return;
        try {
            std::wstring path = moduleDirectory();
            path.append(L"\\Fallout76_DLSSFrameGen_frame_generation.csv");
            worker.trace = CreateFileW(
                path.c_str(),
                GENERIC_WRITE,
                FILE_SHARE_READ,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
        } catch (const std::bad_alloc&) {
            return;
        }
        if (worker.trace == INVALID_HANDLE_VALUE)
            return;
        constexpr char header[] =
            "frame,generated,output,slot,enqueue,dequeue,generation_ready,target,"
            "present_entry,present_return,hresult,queue_depth,dropped\r\n";
        DWORD written = 0;
        static_cast<void>(WriteFile(
            worker.trace, header, sizeof(header) - 1, &written, nullptr));
    };
    const LONGLONG frequency = worker.frequency.QuadPart;
    std::uint64_t frame = 0;
    LONGLONG nextPresent = 0;
    // smoothed game frame time and generation time in ms, 0 until measured; both exclude waits on
    // this thread so pacing can't hold its own estimate up
    double gameMilliseconds = 0.0;
    double generationMilliseconds = 0.0;
    const auto smooth = [](double& value, double sample) {
        if (sample < 1.0 || sample > 100.0)
            return;
        value = value <= 0.0 ? sample : value + (sample - value) * 0.25;
    };
    // shortest gap between outputs, 0 if uncapped. At refresh rate the swap chain fills and each
    // copyResourceForPresent waits for vblank, G-SYNC stops varying and a 170 Hz trace showed
    // outputs 11-19 ms late. OutputCap=Auto stays under refresh by the Reflex margin, refresh -
    // refresh^2/3600 (162 at 170 Hz), only while presents wait for vblank
    double minimumOutputMilliseconds = 0.0;
    LONGLONG refreshReadAt = 0;
    DWORD refresh = 0;
    FrameOutputCap outputCap = FrameOutputCap::automatic;
    std::uint32_t outputCapFps = 0;
    UINT syncInterval = UINT_MAX;
    // sync interval 0 isn't proof V-Sync is off, the driver can force it, holding presents to
    // refresh. Each second the asked rate is compared with the returned rate; flag stays until
    // refresh or sync interval changes, since capped outputs no longer show it
    bool presentsHeldToRefresh = false;
    std::uint32_t measuredOutputs = 0;
    LONGLONG measuredRequestedTicks = 0;
    LONGLONG measuredWaitTicks = 0;
    LONGLONG firstMeasuredReturn = 0;
    LONGLONG lastMeasuredReturn = 0;

    for (;;) {
        // window can move monitors and the mode can change mid-game
        const LONGLONG now = qpcNow();
        if (refreshReadAt == 0 || now - refreshReadAt >= frequency) {
            refreshReadAt = now;
            const UpscalingSettings settings = upscaling::settings();
            outputCap = settings.frameOutputCap;
            outputCapFps = settings.frameOutputCapFps;
            const DWORD currentRefresh = displayRefreshRate(worker.window);
            if (currentRefresh != refresh) {
                refresh = currentRefresh;
                presentsHeldToRefresh = false;
            } else if (!presentsHeldToRefresh && refresh > 0 &&
                measuredOutputs > refresh / 2 && measuredRequestedTicks > 0 &&
                lastMeasuredReturn > firstMeasuredReturn) {
                const double requestedRate = static_cast<double>(measuredOutputs) *
                    static_cast<double>(frequency) / static_cast<double>(measuredRequestedTicks);
                const double presentedRate = static_cast<double>(measuredOutputs - 1U) *
                    static_cast<double>(frequency) /
                    static_cast<double>(lastMeasuredReturn - firstMeasuredReturn);
                const double refreshRate = static_cast<double>(refresh);
                if (requestedRate > refreshRate * 1.03 &&
                    presentedRate > refreshRate * 0.97 && presentedRate < refreshRate * 1.01) {
                    presentsHeldToRefresh = true;
                    diagnostics::writeFormat(
                        L"Frame Generation presents are held to %lu Hz with sync interval 0: "
                        L"%.0f outputs per second requested, %.0f presented, %.2f ms wait per output",
                        refresh, requestedRate, presentedRate,
                        ticksToMilliseconds(measuredWaitTicks, frequency) /
                            static_cast<double>(measuredOutputs));
                }
            }
            measuredOutputs = 0;
            measuredRequestedTicks = 0;
            measuredWaitTicks = 0;
        }
        PresentationWorker::PreparedFrame prepared;
        LONGLONG step = 0;
        LONGLONG firstTarget = 0;
        {
            std::unique_lock lock(worker.mutex);
            worker.preparedReady.wait(lock, [&worker] {
                return worker.prepared.has_value() || worker.generationStopped;
            });
            if (!worker.prepared.has_value())
                break;
            prepared = std::move(*worker.prepared);
            worker.prepared.reset();
            worker.presenting = true;

            if (prepared.job.syncInterval != syncInterval) {
                syncInterval = prepared.job.syncInterval;
                presentsHeldToRefresh = false;
            }
            double capMilliseconds = 0.0;
            if (outputCap == FrameOutputCap::fixed) {
                capMilliseconds = 1000.0 / static_cast<double>(outputCapFps);
            } else if (outputCap == FrameOutputCap::automatic && refresh > 0 &&
                (syncInterval > 0 || presentsHeldToRefresh)) {
                const double refreshRate = static_cast<double>(refresh);
                capMilliseconds = 1000.0 / (refreshRate - refreshRate * refreshRate / 3600.0);
            }
            if (capMilliseconds != minimumOutputMilliseconds || frame == 0) {
                minimumOutputMilliseconds = capMilliseconds;
                if (capMilliseconds > 0.0) {
                    diagnostics::writeFormat(
                        L"Frame Generation output capped at %.1f fps "
                        L"(OutputCap %ls, refresh %lu Hz, sync interval %u)",
                        1000.0 / capMilliseconds,
                        outputCap == FrameOutputCap::fixed ? L"fixed" : L"Auto",
                        refresh, syncInterval);
                } else {
                    diagnostics::writeFormat(
                        L"Frame Generation output not capped "
                        L"(OutputCap %ls, refresh %lu Hz, sync interval %u)",
                        outputCap == FrameOutputCap::off ? L"Off" : L"Auto",
                        refresh, syncInterval);
                }
            }

            // space outputs over the source frame interval: game frame time or generation time if
            // slower, at least the outputs' share of the cap
            smooth(gameMilliseconds, prepared.job.gameMilliseconds);
            smooth(generationMilliseconds,
                ticksToMilliseconds(prepared.generationReady - prepared.dequeued, frequency));
            double milliseconds = (std::max)(gameMilliseconds, generationMilliseconds);
            if (milliseconds <= 0.0) {
                milliseconds = prepared.job.input.frameMilliseconds > 0.0f
                    ? static_cast<double>(prepared.job.input.frameMilliseconds)
                    : 16.6667;
            }
            const std::uint32_t outputCount = prepared.batch.generatedCount + 1U;
            milliseconds = (std::max)(
                milliseconds, minimumOutputMilliseconds * static_cast<double>(outputCount));
            milliseconds = (std::clamp)(milliseconds, 1.0, 100.0);
            step = static_cast<LONGLONG>(milliseconds * static_cast<double>(frequency) /
                (1000.0 * static_cast<double>(outputCount)));
            firstTarget = (std::max)(nextPresent + step, prepared.generationReady);
            worker.nextFrameDue = firstTarget + step * outputCount;
        }
        worker.ready.notify_one();
        worker.changed.notify_all();
        updatePacingTrace();

        PresentationWorker::Job& job = prepared.job;
        const GeneratedFrameBatch& batch = prepared.batch;
        const std::uint32_t outputCount = batch.generatedCount + 1U;
        HRESULT result = prepared.stagedResult;
        // generation thread's CPU wait gives up after 100 ms; output copies still must not read
        // unfinished generation-queue work
        if (SUCCEEDED(result) && batch.completionFence != nullptr)
            result = nativeCommandQueue_->Wait(batch.completionFence, batch.completionValue);
        const std::uint32_t presentedCount = SUCCEEDED(result) ? outputCount : 0U;
        for (std::uint32_t output = 0; output < presentedCount; ++output) {
            ID3D12Resource* const source = output < batch.generatedCount
                ? batch.generated[output]
                : batch.real;
            nextPresent = output == 0 ? firstTarget : nextPresent + step;
            waitUntil(worker.pacingTimer, worker.pacingTimerHighResolution, frequency, nextPresent);
            const LONGLONG woke = qpcNow();
            const LONGLONG target = nextPresent;
            const UINT nativeIndex = nativeSwapChain3_ != nullptr
                ? nativeSwapChain3_->GetCurrentBackBufferIndex() : 0;
            result = backBuffers_->copyResourceForPresent(source, nativeIndex);
            const LONGLONG presentEntry = qpcNow();
            // a present over 1 ms late (back buffer wait, late wake) moves the schedule; timing from
            // the missed target would present right after this one and generation would never wait
            // for nextFrameDue
            if (presentEntry - target > frequency / 1000)
                nextPresent = presentEntry;
            if (SUCCEEDED(result)) {
                reshade_.beforePresent();
                if (job.usePresent1 && output + 1U == outputCount &&
                    nativeSwapChain1_ != nullptr) {
                    DXGI_PRESENT_PARAMETERS presentParameters{};
                    presentParameters.DirtyRectsCount =
                        static_cast<UINT>(job.dirtyRects.size());
                    presentParameters.pDirtyRects = job.dirtyRects.empty()
                        ? nullptr : job.dirtyRects.data();
                    presentParameters.pScrollRect = job.hasScrollRect
                        ? &job.scrollRect : nullptr;
                    presentParameters.pScrollOffset = job.hasScrollOffset
                        ? &job.scrollOffset : nullptr;
                    result = nativeSwapChain1_->Present1(
                        job.syncInterval, job.flags, &presentParameters);
                } else {
                    result = nativeSwapChain_->Present(job.syncInterval, job.flags);
                }
                reshade_.afterPresent(result);
                if (SUCCEEDED(result))
                    outputFramesPresented.fetch_add(1, std::memory_order_relaxed);
            }
            const LONGLONG presentReturn = qpcNow();
            if (SUCCEEDED(result)) {
                if (measuredOutputs == 0)
                    firstMeasuredReturn = presentReturn;
                lastMeasuredReturn = presentReturn;
                ++measuredOutputs;
                measuredRequestedTicks += step;
                // back-buffer copy waits for the copy that last used the buffer, queued behind a
                // present waiting for vblank
                measuredWaitTicks += presentReturn - woke;
            }
            if (worker.trace != INVALID_HANDLE_VALUE) {
                char line[384]{};
                const int length = std::snprintf(
                    line,
                    sizeof(line),
                    "%llu,%u,%u,%zu,%lld,%lld,%lld,%lld,%lld,%lld,0x%08lX,%zu,%llu\r\n",
                    static_cast<unsigned long long>(frame),
                    output < batch.generatedCount ? 1U : 0U,
                    output,
                    job.slot,
                    job.enqueued,
                    prepared.dequeued,
                    prepared.generationReady,
                    target,
                    presentEntry,
                    presentReturn,
                    static_cast<unsigned long>(result),
                    prepared.queueDepth,
                    static_cast<unsigned long long>(worker.dropped.load(std::memory_order_relaxed)));
                if (length > 0) {
                    DWORD written = 0;
                    static_cast<void>(WriteFile(
                        worker.trace,
                        line,
                        static_cast<DWORD>((std::min)(length,
                            static_cast<int>(sizeof(line) - 1))),
                        &written,
                        nullptr));
                }
            }
            if (FAILED(result))
                break;
        }
        // completion value also covers the snapshot copy when generation failed, so pass it with a
        // success result
        if (taaStreamlinePass_ != nullptr) {
            taaStreamlinePass_->finishDirectFrame(
                job.input,
                S_OK,
                batch.completionFence,
                batch.completionValue);
        }
        for (const PresentationWorker::ReplacedFrame& frame : job.replacedFrames) {
            const HRESULT replacedRelease = backBuffers_->releaseStaged(frame.colorCopy);
            if (FAILED(replacedRelease))
                diagnostics::writeError(L"Releasing a replaced direct frame", replacedRelease);
        }
        const HRESULT releaseResult = backBuffers_->releaseStaged(job.colorCopy);
        if (SUCCEEDED(result))
            result = releaseResult;
        UINT64 presentValue = 0;
        const HRESULT fenceResult = worker.presentFence.signal(&presentValue);
        if (SUCCEEDED(result))
            result = fenceResult;
        if (FAILED(result))
            worker.result.store(result, std::memory_order_release);
        ++frame;
        {
            std::scoped_lock lock(worker.mutex);
            for (const PresentationWorker::ReplacedFrame& frame : job.replacedFrames)
                worker.slots[frame.slot] = false;
            worker.slots[job.slot] = false;
            worker.slotPresentValue[job.slot] = presentValue;
            worker.presenting = false;
        }
        worker.changed.notify_all();
    }
}

HRESULT GameSwapChain::present(
    UINT syncInterval,
    UINT flags,
    const DXGI_PRESENT_PARAMETERS* parameters) noexcept
{
    std::scoped_lock lock(presentMutex_);
    if ((sharedD3D12Presenter_ && backBuffers_ == nullptr) || FAILED(backBufferStatus_))
        return backBufferStatus_;

    UINT presenterSyncInterval = syncInterval;
    const auto presentSwapChain = [&] {
        IDXGISwapChain* const swapChain = directFrameGeneration_ != nullptr
            ? nativeSwapChain_.Get()
            : presentedSwapChain_.Get();
        IDXGISwapChain1* const swapChain1 = directFrameGeneration_ != nullptr
            ? nativeSwapChain1_.Get()
            : presentedSwapChain1_.Get();
        const HRESULT presented = parameters == nullptr
            ? swapChain->Present(presenterSyncInterval, flags)
            : swapChain1 != nullptr
            ? swapChain1->Present1(presenterSyncInterval, flags, parameters)
            : DXGI_ERROR_UNSUPPORTED;
        if (SUCCEEDED(presented) && (flags & DXGI_PRESENT_TEST) == 0)
            outputFramesPresented.fetch_add(1, std::memory_order_relaxed);
        return presented;
    };
    if ((flags & DXGI_PRESENT_TEST) != 0)
        return presentSwapChain();
    DWORD expectedThread = 0;
    static_cast<void>(presentationThreadId_.compare_exchange_strong(
        expectedThread, GetCurrentThreadId(), std::memory_order_release, std::memory_order_relaxed));
    applyFrameGenerationPresetChange();
    const bool presentsDirect = directFrameGeneration_ != nullptr &&
        taaStreamlinePass_ != nullptr && taaStreamlinePass_->directFrameReady();
    // copyReadiness takes copyMutex_, which the worker holds while waiting on a fence; direct path
    // never reads native copy fences and presentDirect returns WAS_STILL_DRAWING itself
    if (sharedD3D12Presenter_ && !presentsDirect && (flags & DXGI_PRESENT_DO_NOT_WAIT) != 0) {
        const HRESULT readiness = backBuffers_->copyReadiness(currentBackBufferIndex());
        if (readiness == S_FALSE)
            return DXGI_ERROR_WAS_STILL_DRAWING;
        if (FAILED(readiness))
            return readiness;
    }

    const bool firstPresent = !presentLogged_;
    presentLogged_ = true;
    const UpscalingSettings upscalingSettings = upscaling::settings();
    creationScale::requestTargetsForMode(upscalingSettings.superResolution, this);
    creationScale::updateTextureMipBias();
    creationScale::Applied scaledTargets;
    if (creationScale::applied(scaledTargets) && upscaling::isUpscalingMode(scaledTargets.mode)) {
        d3d11ContextHooks::setScaledTargetSizes(scaledTargets.nativeWidth, scaledTargets.nativeHeight,
            scaledTargets.renderWidth, scaledTargets.renderHeight);
    } else {
        d3d11ContextHooks::setScaledTargetSizes(0, 0, 0, 0);
    }
    upscaling::saveIfDue();
    if (ownsFrameCapture_)
        d3d11FrameCapture::beforePresent();
    // final-color draw is done; disarm the handoff callback so it doesn't inspect later draws while
    // Present holds the FSR serialization mutex
    if (taaStreamlinePass_ != nullptr) {
        d3d11ContextHooks::setPostTaaDrawCallbackArmed(false);
    }

    if (presentsDirect) {
        const HRESULT result = presentDirect(syncInterval, flags, parameters);
        if (firstPresent && FAILED(result))
            diagnostics::writeError(L"First direct game Present", result);
        logPresentResult(result);
        return result;
    }

    // menus, loading screens and FG off go from direct to this path; the worker may still present
    // the last direct frame's outputs, so let it finish first
    const HRESULT drainResult = drainPresentationWorker();
    if (FAILED(drainResult)) {
        diagnostics::writeError(
            L"Waiting for direct presents before a synchronous Present", drainResult);
        logPresentResult(drainResult);
        return drainResult;
    }
    // direct path unused this frame, so its last present failure no longer applies
    clearPresentationWorkerError();
    releaseFsrFrameGenerationIfOff();

    bool frameGenerationPresentStarted = false;
    if (sharedD3D12Presenter_) {
        backBuffers_->unbindForPresent();
        const UINT nativeIndex = currentBackBufferIndex();
        const HRESULT copyResult = backBuffers_->copyForPresent(nativeIndex);
        if (FAILED(copyResult)) {
            reshade_.afterPresent(copyResult);
            backBufferStatus_ = copyResult;
            if (taaStreamlinePass_ != nullptr) {
                taaStreamlinePass_->finishFrameGenerationPresent(copyResult, false);
                taaStreamlinePass_->afterPresent(copyResult);
            }
            backBuffers_->restoreBindingsAfterPresent();
            diagnostics::writeError(
                L"Copying the game frame to the shared-presenter back buffer", copyResult);
            logPresentResult(copyResult);
            return copyResult;
        }
        reshade_.beforePresent();
        frameGenerationPresentStarted = taaStreamlinePass_ != nullptr &&
            taaStreamlinePass_->beginFrameGenerationPresent(
                backBuffers_->nativeResource(nativeIndex), presentedSwapChain_.Get());
    } else {
        reshade_.beforePresent();
    }

    if (frameGenerationPresentStarted &&
        upscaling::isNvidiaBackend(upscaling::sessionBackend())) {
        presenterSyncInterval = std::min(syncInterval, 1U);
        if (presenterSyncInterval != syncInterval && !syncIntervalNormalizedLogged_) {
            syncIntervalNormalizedLogged_ = true;
        }
    }

    if (taaStreamlinePass_ != nullptr)
        taaStreamlinePass_->beforePresent();
    const HRESULT result = presentSwapChain();
    reshade_.afterPresent(result);
    if (sharedD3D12Presenter_) {
        if (taaStreamlinePass_ != nullptr) {
            taaStreamlinePass_->finishFrameGenerationPresent(
                result,
                frameGenerationPresentStarted);
        }
    }
    if (taaStreamlinePass_ != nullptr)
        taaStreamlinePass_->afterPresent(result);
    if (sharedD3D12Presenter_ && result != DXGI_ERROR_DEVICE_REMOVED &&
        result != DXGI_ERROR_DEVICE_RESET) {
        const bool restoreBindings = result != S_OK ||
            (flags & DXGI_PRESENT_DO_NOT_SEQUENCE) != 0;
        backBuffers_->restoreBindingsAfterPresent(restoreBindings);
    }
    if (result == S_OK) {
        if (ownsFrameCapture_)
            d3d11FrameCapture::afterPresent();
        if (taaStreamlinePass_ != nullptr)
            taaStreamlinePass_->beginPresentedFrame();
        updateDlss();
        if (dlssPass_ != nullptr) {
            DXGI_SWAP_CHAIN_DESC description{};
            if (SUCCEEDED(nativeSwapChain_->GetDesc(&description))) {
                dlssPass_->beginPresentedFrame(
                    description.BufferDesc.Width, description.BufferDesc.Height);
            }
        }
    }
    if (firstPresent && FAILED(result))
        diagnostics::writeError(L"First game Present", result);
    logPresentResult(result);
    return result;
}

void GameSwapChain::logPresentResult(HRESULT result) noexcept
{
    if (presentResultKnown_ && FAILED(previousPresentResult_) && SUCCEEDED(result)) {
        diagnostics::write(L"Game Present recovered after a failure");
    } else if ((!presentResultKnown_ || result != previousPresentResult_) && FAILED(result)) {
        diagnostics::writeError(L"Game Present result changed", result);
#if defined(FALLOUT76_DLSS_FRAME_GEN_ENABLE_DIAGNOSTICS)
        diagnostics::writeError(
            L"D3D11 device removal reason after Present failure",
            d3d11Device_->GetDeviceRemovedReason());
        if (d3d12Device_ != nullptr) {
            diagnostics::writeError(
                L"D3D12 device removal reason after Present failure",
                d3d12Device_->GetDeviceRemovedReason());
        }
#endif
    }
    previousPresentResult_ = result;
    presentResultKnown_ = true;
}

HRESULT GameSwapChain::Present1(
    UINT syncInterval,
    UINT flags,
    const DXGI_PRESENT_PARAMETERS* parameters)
{
    return present(syncInterval, flags, parameters);
}

std::uint64_t outputFramesPresentedCount() noexcept
{
    return outputFramesPresented.load(std::memory_order_relaxed);
}

}
