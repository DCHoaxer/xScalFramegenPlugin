#include "streamline/taa_streamline_pass.hpp"
#include "streamline/rtx40_mfg.hpp"
#include "streamline/taa_streamline_internal.hpp"

#include "platform/diagnostics.hpp"
#include "rendering/d3d11_context_hooks.hpp"
#include "streamline/frame_camera_constants.hpp"
#include "streamline/streamline_runtime.hpp"

#include "depth_conversion_shader.hpp"

#include <dxgi1_2.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <new>

namespace fallout76::dlssFrameGen {
namespace {

std::atomic<bool> frameGenerationRequested{false};
std::atomic<FrameGenerationState> frameGenerationState{FrameGenerationState::unavailable};
std::atomic<HRESULT> frameGenerationResult{S_OK};

// DLSS-G reports non-zero status for the first frames after a mode/option change; past 8 frames FG is turned off
constexpr std::uint32_t maximumConsecutiveBadStates = 8;

template <typename View>
Microsoft::WRL::ComPtr<ID3D11Resource> resourceFromView(View* view) noexcept
{
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    if (view != nullptr)
        view->GetResource(&resource);
    return resource;
}

bool textureDescription(
    ID3D11Resource* resource,
    D3D11_TEXTURE2D_DESC& description) noexcept
{
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (resource == nullptr || FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture))))
        return false;
    texture->GetDesc(&description);
    return true;
}

bool sameObject(IUnknown* left, IUnknown* right) noexcept
{
    if (left == nullptr || right == nullptr)
        return false;

    Microsoft::WRL::ComPtr<IUnknown> leftIdentity;
    Microsoft::WRL::ComPtr<IUnknown> rightIdentity;
    if (FAILED(left->QueryInterface(IID_PPV_ARGS(&leftIdentity))) ||
        FAILED(right->QueryInterface(IID_PPV_ARGS(&rightIdentity)))) {
        return left == right;
    }
    return leftIdentity.Get() == rightIdentity.Get();
}

bool isViewport(
    ID3D11DeviceContext* context,
    std::uint32_t outputWidth,
    std::uint32_t outputHeight) noexcept
{
    D3D11_VIEWPORT viewport{};
    UINT viewportCount = 1;
    context->RSGetViewports(&viewportCount, &viewport);
    return viewportCount == 1 && std::isfinite(viewport.Width) &&
        std::isfinite(viewport.Height) &&
        static_cast<std::uint32_t>(std::lround(viewport.Width)) == outputWidth &&
        static_cast<std::uint32_t>(std::lround(viewport.Height)) == outputHeight;
}

StreamlineExtent taaViewportExtent(
    ID3D11DeviceContext* context,
    std::uint32_t outputWidth,
    std::uint32_t outputHeight) noexcept
{
    if (outputWidth == 0 || outputHeight == 0)
        return {};

    D3D11_VIEWPORT viewport{};
    UINT viewportCount = 1;
    context->RSGetViewports(&viewportCount, &viewport);
    if (viewportCount == 0 || !std::isfinite(viewport.Width) ||
        !std::isfinite(viewport.Height) || viewport.Width < 1.0f || viewport.Height < 1.0f) {
        return {0, 0, outputWidth, outputHeight};
    }

    const auto roundedWidth = static_cast<std::uint32_t>(std::lround(viewport.Width));
    const auto roundedHeight = static_cast<std::uint32_t>(std::lround(viewport.Height));
    return {
        0,
        0,
        std::clamp(roundedWidth, 1U, outputWidth),
        std::clamp(roundedHeight, 1U, outputHeight),
    };
}

bool matchesTemporalAaResources(
    const D3D11_TEXTURE2D_DESC& input,
    const D3D11_TEXTURE2D_DESC& historyInput,
    const D3D11_TEXTURE2D_DESC& motion,
    const D3D11_TEXTURE2D_DESC& depth,
    const D3D11_TEXTURE2D_DESC& auxiliaryColor,
    const D3D11_TEXTURE2D_DESC& auxiliaryMaterial,
    const D3D11_TEXTURE2D_DESC& historyOutput,
    const D3D11_TEXTURE2D_DESC& output,
    const StreamlineExtent& inputExtent) noexcept
{
    if (inputExtent.width == 0 || inputExtent.height == 0)
        return false;
    if (input.Format != DXGI_FORMAT_R11G11B10_FLOAT ||
        historyInput.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS ||
        output.Format != DXGI_FORMAT_R11G11B10_FLOAT ||
        motion.Format != DXGI_FORMAT_R16G16_TYPELESS ||
        depth.Format != DXGI_FORMAT_R24G8_TYPELESS ||
        auxiliaryColor.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS ||
        auxiliaryMaterial.Format != DXGI_FORMAT_R10G10B10A2_TYPELESS ||
        historyOutput.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS) {
        return false;
    }
    const auto matchesInputExtent = [&inputExtent](const D3D11_TEXTURE2D_DESC& description) {
        return description.Width == inputExtent.width && description.Height == inputExtent.height;
    };
    return matchesInputExtent(input) && matchesInputExtent(historyInput) &&
        matchesInputExtent(motion) && matchesInputExtent(depth) &&
        matchesInputExtent(auxiliaryColor) && matchesInputExtent(auxiliaryMaterial) &&
        matchesInputExtent(historyOutput) && matchesInputExtent(output) &&
        input.SampleDesc.Count == 1 && historyInput.SampleDesc.Count == 1 &&
        motion.SampleDesc.Count == 1 && depth.SampleDesc.Count == 1 &&
        auxiliaryColor.SampleDesc.Count == 1 && auxiliaryMaterial.SampleDesc.Count == 1 &&
        historyOutput.SampleDesc.Count == 1 && output.SampleDesc.Count == 1;
}

}

std::atomic<bool> reflexAvailable{false};
std::atomic<bool> reflexEnabled{false};
std::atomic<bool> reflexRequired{false};
std::atomic<HRESULT> reflexResult{S_OK};

bool sameTextureDescription(
    const D3D11_TEXTURE2D_DESC& left,
    const D3D11_TEXTURE2D_DESC& right) noexcept
{
    return left.Width == right.Width && left.Height == right.Height &&
        left.MipLevels == right.MipLevels && left.ArraySize == right.ArraySize &&
        left.Format == right.Format && left.SampleDesc.Count == right.SampleDesc.Count &&
        left.SampleDesc.Quality == right.SampleDesc.Quality;
}

bool frameGeneration::enabled() noexcept
{
    return frameGenerationRequested.load(std::memory_order_acquire);
}

void frameGeneration::setEnabled(bool enabled) noexcept
{
    const FrameGenerationState current = frameGenerationState.load(std::memory_order_acquire);
    if (current == FrameGenerationState::unavailable) {
        frameGenerationRequested.store(false, std::memory_order_release);
        return;
    }
    const bool wasEnabled = frameGenerationRequested.exchange(
        enabled, std::memory_order_acq_rel);
    if (enabled && !wasEnabled)
        d3d11ContextHooks::restartTemporalAaShaderDiscovery();
    frameGenerationResult.store(S_OK, std::memory_order_release);
    frameGenerationState.store(
        enabled ? FrameGenerationState::waitingForTemporalAa : FrameGenerationState::disabled,
        std::memory_order_release);
}

FrameGenerationStatus frameGeneration::status() noexcept
{
    return {
        frameGenerationState.load(std::memory_order_acquire),
        frameGenerationResult.load(std::memory_order_acquire),
    };
}

ReflexStatus reflex::status() noexcept
{
    return {
        reflexAvailable.load(std::memory_order_acquire),
        reflexEnabled.load(std::memory_order_acquire),
        reflexRequired.load(std::memory_order_acquire),
        reflexResult.load(std::memory_order_acquire),
    };
}

HRESULT TaaStreamlinePass::create(
    ID3D11DeviceContext* immediateContext,
    std::uint32_t outputWidth,
    std::uint32_t outputHeight,
    ID3D12Device* d3d12Device,
    ID3D12CommandQueue* commandQueue,
    bool directFrameGeneration,
    std::unique_ptr<TaaStreamlinePass>& pass) noexcept
{
    pass.reset();
    if (immediateContext == nullptr || outputWidth == 0 || outputHeight == 0)
        return E_INVALIDARG;

    const StreamlineFeatureSupport support = StreamlineRuntime::instance().featureSupport();
    const bool sidecar = d3d12Device != nullptr && commandQueue != nullptr;
    const bool fsr = sidecar && upscaling::sessionBackend() == UpscalerBackend::fsr;
    const bool streamlineActive = StreamlineRuntime::instance().active();
    const bool frameGenerationAvailable = sidecar && (fsr
        ? FsrRuntime::instance().supportsFg() &&
            (directFrameGeneration || FsrRuntime::instance().hasSwapChain())
        : streamlineActive && support.reflex && support.pcl &&
            (directFrameGeneration || support.frameGeneration));
    const bool hasReflex = streamlineActive && support.reflex && support.pcl;
    if (!frameGenerationAvailable && !hasReflex) {
        frameGenerationState.store(FrameGenerationState::unavailable, std::memory_order_release);
        return S_FALSE;
    }

    std::unique_ptr<TaaStreamlinePass> created(
        new (std::nothrow) TaaStreamlinePass(
            immediateContext,
            outputWidth,
            outputHeight,
            d3d12Device,
            commandQueue,
            directFrameGeneration));
    if (created == nullptr)
        return E_OUTOFMEMORY;

    const HRESULT result = created->initialize();
    if (FAILED(result)) {
        frameGenerationRequested.store(false, std::memory_order_release);
        frameGenerationResult.store(result, std::memory_order_release);
        frameGenerationState.store(FrameGenerationState::unavailable, std::memory_order_release);
        return result;
    }

    frameGenerationState.store(
        frameGenerationAvailable ? FrameGenerationState::disabled
                                 : FrameGenerationState::unavailable,
        std::memory_order_release);
    const UpscalingSettings requested = upscaling::settings();
    const UpscalerBackend backend = upscaling::sessionBackend();
    frameGeneration::setEnabled(frameGenerationAvailable &&
        requested.frameGenerationEnabled &&
        upscaling::frameGenerationBackendFor(requested.frameGenerationProvider) == backend &&
        backend != UpscalerBackend::off);
    created->beginPresentedFrame();
    pass = std::move(created);
    return S_OK;
}

TaaStreamlinePass::TaaStreamlinePass(
    ID3D11DeviceContext* immediateContext,
    std::uint32_t outputWidth,
    std::uint32_t outputHeight,
    ID3D12Device* d3d12Device,
    ID3D12CommandQueue* commandQueue,
    bool directFrameGeneration) noexcept
    : immediateContext_(immediateContext),
      d3d12Device_(d3d12Device),
      commandQueue_(commandQueue),
      targetWidth_(outputWidth),
      targetHeight_(outputHeight),
      directFrameGeneration_(directFrameGeneration)
{
}

TaaStreamlinePass::~TaaStreamlinePass()
{
    d3d11ContextHooks::setPostTaaDrawCallbackArmed(false);
    coordinator_.finishFrame();
    reflexAvailable.store(false, std::memory_order_release);
    reflexEnabled.store(false, std::memory_order_release);
    reflexRequired.store(false, std::memory_order_release);
    const FrameGenerationState state = frameGenerationState.load(std::memory_order_acquire);
    if (state != FrameGenerationState::unavailable && state != FrameGenerationState::failed)
        frameGenerationState.store(FrameGenerationState::disabled, std::memory_order_release);
    if (releaseEvent_ != nullptr)
        CloseHandle(releaseEvent_);
}

HRESULT TaaStreamlinePass::retire() noexcept
{
    d3d11ContextHooks::setPostTaaDrawCallbackArmed(false);
    // a rejected DLSS-G off call must not skip the release; the flush and fence wait still make freeing safe
    if (backend_ != UpscalerBackend::fsr && (coordinator_.frameGenerationActive() ||
        frameGenerationFrameStarted_ || frameGenerationFrameReady_)) {
        const StreamlineFrameResult result = coordinator_.disableFrameGeneration();
        if (result != StreamlineFrameResult::disabled &&
            result != StreamlineFrameResult::completed) {
            diagnostics::writeFormat(L"Frame Generation: turning DLSS-G off before release failed "
                L"(result %u); releasing anyway", static_cast<unsigned>(result));
        }
    }
    coordinator_.finishFrame();
    streamlineFrameOpen_ = false;
    immediateContext_->Flush();
    if (queueFenceReady_) {
        const HRESULT result = queueFence_.wait();
        if (FAILED(result)) {
            diagnostics::writeError(L"Frame Generation release: waiting for the queue fence", result);
            return result;
        }
    }
    if (backend_ == UpscalerBackend::fsr && !directFrameGeneration_) {
        const HRESULT result = FsrRuntime::instance().retire();
        if (FAILED(result)) {
            diagnostics::writeError(L"Frame Generation release: retiring FSR", result);
            return result;
        }
    }
    HRESULT result = frameGenerationPresent_.retire();
    if (FAILED(result)) {
        diagnostics::writeError(L"Frame Generation release: retiring the presenter", result);
        return result;
    }
    result = retireIngress();
    if (FAILED(result)) {
        diagnostics::writeError(L"Frame Generation release: retiring the ingress textures", result);
        return result;
    }
    if (d3d12Device_ != nullptr)
        stopFrameGeneration(S_OK, FrameGenerationState::disabled);
    return S_OK;
}

HRESULT TaaStreamlinePass::initialize() noexcept
{
    backend_ = upscaling::sessionBackend();
    QueryPerformanceFrequency(&timerFrequency_);
    immediateContext_->GetDevice(&d3d11Device_);
    if (d3d11Device_ == nullptr)
        return E_NOINTERFACE;

    if (StreamlineRuntime::instance().active()) {
        const StreamlineFrameResult startResult = coordinator_.start();
        streamlineStarted_ = startResult == StreamlineFrameResult::completed;
        if (!streamlineStarted_ && backend_ != UpscalerBackend::fsr)
            return E_FAIL;
        const StreamlineFeatureSupport support = StreamlineRuntime::instance().featureSupport();
        reflexMarkers_ = streamlineStarted_ && support.reflex && support.pcl;
        reflexAvailable.store(
            reflexMarkers_ && support.reflexLowLatencyAvailable,
            std::memory_order_release);
    }

    if (d3d12Device_ == nullptr || commandQueue_ == nullptr)
        return S_OK;

    HRESULT result = S_OK;
    const StreamlineFeatureSupport support = StreamlineRuntime::instance().featureSupport();
    const bool nvidiaFrameGeneration = backend_ == UpscalerBackend::nvidia &&
        support.reflex && support.pcl &&
        (directFrameGeneration_ || support.frameGeneration);
    const bool fsrFrameGeneration = backend_ == UpscalerBackend::fsr &&
        FsrRuntime::instance().supportsFg() &&
        (directFrameGeneration_ || FsrRuntime::instance().hasSwapChain());
    if (nvidiaFrameGeneration || fsrFrameGeneration) {
        result = d3d11Device_.As(&d3d11Device5_);
        if (FAILED(result))
            return result;
        result = immediateContext_.As(&immediateContext4_);
        if (FAILED(result))
            return result;
        result = createDepthConversionShader();
        if (FAILED(result))
            return result;
        result = frameGenerationPresent_.create(d3d12Device_.Get(), commandQueue_.Get());
        if (FAILED(result))
            return result;
        result = createSharedFence(readyFenceD3d12_, readyFenceD3d11_);
        if (FAILED(result))
            return result;
        result = createSharedFence(releaseFenceD3d12_, releaseFenceD3d11_);
        if (FAILED(result))
            return result;
        releaseEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (releaseEvent_ == nullptr)
            return HRESULT_FROM_WIN32(GetLastError());
    }

    if (!fsrFrameGeneration || directFrameGeneration_)
        return S_OK;
    result = queueFence_.create(d3d12Device_.Get(), commandQueue_.Get());
    if (FAILED(result))
        return result;
    queueFenceReady_ = true;
    for (auto& slot : frameCommandSlots_) {
        result = d3d12Device_->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
        if (FAILED(result))
            return result;
    }
    result = d3d12Device_->CreateCommandList(
        0,
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        frameCommandSlots_[0].allocator.Get(),
        nullptr,
        IID_PPV_ARGS(&frameCommandList_));
    if (FAILED(result))
        return result;
    return frameCommandList_->Close();
}

HRESULT TaaStreamlinePass::createDepthConversionShader() noexcept
{
    const HRESULT result = d3d11Device_->CreateComputeShader(
        depthConversionShaderBytecode,
        sizeof(depthConversionShaderBytecode),
        nullptr,
        &depthConversionShader_);
    if (FAILED(result))
        diagnostics::writeError(L"Creating the Frame Generation depth conversion shader", result);
    return result;
}

HRESULT TaaStreamlinePass::resetFrameCommandList(FrameCommandSlot*& slot) noexcept
{
    slot = &frameCommandSlots_[nextFrameCommandSlot_];
    if (slot->fenceValue != 0) {
        const HRESULT waitResult = queueFence_.waitFor(slot->fenceValue);
        if (FAILED(waitResult))
            return waitResult;
    }
    HRESULT result = slot->allocator->Reset();
    if (SUCCEEDED(result))
        result = frameCommandList_->Reset(slot->allocator.Get(), nullptr);
    return result;
}

HRESULT TaaStreamlinePass::executeFrameCommandList(FrameCommandSlot& slot) noexcept
{
    ID3D12CommandList* lists[] = {frameCommandList_.Get()};
    commandQueue_->ExecuteCommandLists(1, lists);
    const HRESULT result = queueFence_.signal(&slot.fenceValue);
    nextFrameCommandSlot_ = (nextFrameCommandSlot_ + 1U) % frameCommandSlots_.size();
    return result;
}

HRESULT TaaStreamlinePass::readFrameCamera(
    const StreamlineExtent& inputExtent,
    SceneCamera& camera,
    StreamlineCameraConstants& constants) noexcept
{
    HRESULT result = readSceneCamera(camera);
    if (FAILED(result))
        return result;
    return makeFrameCameraConstants(
        camera,
        hasPreviousCamera_ ? &previousCamera_ : nullptr,
        inputExtent.width,
        inputExtent.height,
        temporalResetRequired(camera),
        constants);
}

bool TaaStreamlinePass::temporalResetRequired(const SceneCamera& camera) const noexcept
{
    if (historyResetPending_ || !hasPreviousCamera_ || camera.resetHistory)
        return true;
    const bool signatureChanged =
        currentTemporalSignature_.renderWidth != previousTemporalSignature_.renderWidth ||
        currentTemporalSignature_.renderHeight != previousTemporalSignature_.renderHeight ||
        currentTemporalSignature_.displayWidth != previousTemporalSignature_.displayWidth ||
        currentTemporalSignature_.displayHeight != previousTemporalSignature_.displayHeight ||
        currentTemporalSignature_.colorFormat != previousTemporalSignature_.colorFormat ||
        currentTemporalSignature_.depthFormat != previousTemporalSignature_.depthFormat ||
        currentTemporalSignature_.motionFormat != previousTemporalSignature_.motionFormat ||
        currentTemporalSignature_.sceneFormat != previousTemporalSignature_.sceneFormat;
    if (signatureChanged)
        return true;
    if (presentedFrameSequence_ > previousTemporalFrameSequence_ &&
        presentedFrameSequence_ - previousTemporalFrameSequence_ > 2) {
        return true;
    }
    return cameraDiscontinuity(camera, previousCamera_);
}

void TaaStreamlinePass::commitTemporalHistory(const SceneCamera& camera) noexcept
{
    previousCamera_ = camera;
    previousTemporalSignature_ = currentTemporalSignature_;
    previousTemporalFrameSequence_ = presentedFrameSequence_;
    hasPreviousCamera_ = true;
    historyResetPending_ = false;
}

void TaaStreamlinePass::captureFrameGeneration(
    ID3D11ShaderResourceView* depth,
    const D3D11_TEXTURE2D_DESC& depthDescription,
    ID3D11Resource* motion,
    const D3D11_TEXTURE2D_DESC& motionDescription,
    const StreamlineExtent& inputExtent) noexcept
{
    if (!frameGenerationFrameStarted_)
        return;
    frameGenerationFrameReady_ = false;
    currentIngressSlot_ = ingressSlotCount;

    HRESULT result = copyDepthAndMotion(
        depth, depthDescription, motion, motionDescription);
    if (FAILED(result)) {
        stopFrameGeneration(result, FrameGenerationState::failed);
        diagnostics::writeError(L"Copying Frame Generation depth and motion inputs", result);
        return;
    }

    if (backend_ == UpscalerBackend::fsr) {
        result = readFsrFrame(inputExtent);
        if (FAILED(result)) {
            stopFrameGeneration(result, FrameGenerationState::failed);
            diagnostics::writeError(L"Capturing FSR Frame Generation inputs", result);
            return;
        }
        frameGenerationInputExtent_ = inputExtent;
        frameGenerationFrameReady_ = true;
        frameGenerationState.store(
            FrameGenerationState::readyForPresent, std::memory_order_release);
        return;
    }

    SceneCamera camera;
    StreamlineCameraConstants constants;
    result = readFrameCamera(inputExtent, camera, constants);
    if (FAILED(result)) {
        stopFrameGeneration(result, FrameGenerationState::failed);
        diagnostics::writeError(L"Reading the Frame Generation camera transforms", result);
        return;
    }

    currentFrameConstants_ = constants;
    if (directFrameGeneration_) {
        commitTemporalHistory(camera);
        frameGenerationInputExtent_ = inputExtent;
        frameGenerationFrameReady_ = true;
        frameGenerationResult.store(S_OK, std::memory_order_release);
        frameGenerationState.store(
            FrameGenerationState::readyForPresent, std::memory_order_release);
        return;
    }

    StreamlineFrameResult frameResult = coordinator_.setConstants(constants);
    if (frameResult == StreamlineFrameResult::completed) {
        frameResult = coordinator_.markReflex(
            StreamlineReflexMarker::cameraConstructed);
    }
    if (frameResult != StreamlineFrameResult::completed) {
        stopFrameGeneration(E_FAIL, FrameGenerationState::failed);
        diagnostics::write(L"Updating the Frame Generation frame constants failed");
        return;
    }

    commitTemporalHistory(camera);
    frameGenerationInputExtent_ = inputExtent;
    frameGenerationFrameReady_ = true;
    frameGenerationResult.store(S_OK, std::memory_order_release);
    if (frameGenerationState.load(std::memory_order_acquire) != FrameGenerationState::active) {
        frameGenerationState.store(
            FrameGenerationState::readyForPresent,
            std::memory_order_release);
    }
}

void TaaStreamlinePass::stopFrameGeneration(
    HRESULT result,
    FrameGenerationState state) noexcept
{
    if (backend_ == UpscalerBackend::fsr) {
        const HRESULT disableResult = FsrRuntime::instance().disableFg();
        if (FAILED(disableResult)) {
            if (SUCCEEDED(result))
                result = disableResult;
            state = FrameGenerationState::failed;
        }
    } else if (coordinator_.frameGenerationActive()) {
        const StreamlineFrameResult disableResult = coordinator_.disableFrameGeneration();
        if (disableResult != StreamlineFrameResult::completed &&
            disableResult != StreamlineFrameResult::disabled) {
            if (SUCCEEDED(result))
                result = E_FAIL;
            state = FrameGenerationState::failed;
        }
    }
    clearFrameGenerationFrame();
    frameGenerationSettingsApplied_ = false;
    consecutiveBadStates_ = 0;
    if (state == FrameGenerationState::failed)
        frameGenerationRequested.store(false, std::memory_order_release);
    frameGenerationResult.store(result, std::memory_order_release);
    frameGenerationState.store(state, std::memory_order_release);
}

void TaaStreamlinePass::clearFrameGenerationFrame() noexcept
{
    coordinator_.finishFrame();
    streamlineFrameOpen_ = false;
    reflexPresentStarted_ = false;
    frameGenerationFrameStarted_ = false;
    frameGenerationFrameReady_ = false;
    hudlessReady_ = false;
    pendingHudlessSource_.Reset();
    currentIngressSlot_ = ingressSlotCount;
    hasPreviousCamera_ = false;
    historyResetPending_ = true;
}

void TaaStreamlinePass::skipFrameGeneration(HRESULT result) noexcept
{
    // FSR keeps its frame inside the runtime, so switch FG off when none was prepared; DLSS-G uses per-frame tags
    if (backend_ == UpscalerBackend::fsr) {
        stopFrameGeneration(result, FrameGenerationState::waitingForTemporalAa);
        return;
    }
    clearFrameGenerationFrame();
    frameGenerationResult.store(result, std::memory_order_release);
    frameGenerationState.store(
        FrameGenerationState::waitingForTemporalAa, std::memory_order_release);
}

void TaaStreamlinePass::afterTemporalAaDraw(ID3D11DeviceContext* context) noexcept
{
    if (failed_)
        return;
    markRenderSubmission();
    const bool frameGenerationEnabled = frameGeneration::enabled() &&
        immediateContext4_ != nullptr && readyFenceD3d11_ != nullptr;
    if (!frameGenerationEnabled) {
        d3d11ContextHooks::setPostTaaDrawCallbackArmed(false);
        const FrameGenerationState state =
            frameGenerationState.load(std::memory_order_acquire);
        if (immediateContext4_ != nullptr &&
            (state == FrameGenerationState::waitingForTemporalAa ||
             state == FrameGenerationState::readyForPresent ||
             state == FrameGenerationState::active)) {
            stopFrameGeneration(S_OK, FrameGenerationState::disabled);
        }
        return;
    }
    if (resizePending_ || context != immediateContext_.Get() ||
        taaDrawHandledThisPresentedFrame_) {
        return;
    }

    const StreamlineExtent viewportExtent = taaViewportExtent(
        context, targetWidth_, targetHeight_);
    std::array<ID3D11ShaderResourceView*, 6> rawShaderResources{};
    context->PSGetShaderResources(
        0,
        static_cast<UINT>(rawShaderResources.size()),
        rawShaderResources.data());
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 6> shaderResources;
    for (std::size_t index = 0; index < shaderResources.size(); ++index)
        shaderResources[index].Attach(rawShaderResources[index]);

    std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT>
        rawRenderTargets{};
    context->OMGetRenderTargets(
        static_cast<UINT>(rawRenderTargets.size()),
        rawRenderTargets.data(),
        nullptr);
    std::array<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>,
        D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> renderTargets;
    for (std::size_t index = 0; index < renderTargets.size(); ++index)
        renderTargets[index].Attach(rawRenderTargets[index]);

    const Microsoft::WRL::ComPtr<ID3D11Resource> input =
        resourceFromView(shaderResources[0].Get());
    const Microsoft::WRL::ComPtr<ID3D11Resource> historyInput =
        resourceFromView(shaderResources[1].Get());
    const Microsoft::WRL::ComPtr<ID3D11Resource> motion =
        resourceFromView(shaderResources[2].Get());
    const Microsoft::WRL::ComPtr<ID3D11Resource> depth =
        resourceFromView(shaderResources[3].Get());
    const Microsoft::WRL::ComPtr<ID3D11Resource> auxiliaryColor =
        resourceFromView(shaderResources[4].Get());
    const Microsoft::WRL::ComPtr<ID3D11Resource> auxiliaryMaterial =
        resourceFromView(shaderResources[5].Get());
    const Microsoft::WRL::ComPtr<ID3D11Resource> historyOutput =
        resourceFromView(renderTargets[0].Get());
    const Microsoft::WRL::ComPtr<ID3D11Resource> output =
        resourceFromView(renderTargets[1].Get());

    D3D11_TEXTURE2D_DESC inputDescription{};
    D3D11_TEXTURE2D_DESC historyInputDescription{};
    D3D11_TEXTURE2D_DESC motionDescription{};
    D3D11_TEXTURE2D_DESC depthDescription{};
    D3D11_TEXTURE2D_DESC auxiliaryColorDescription{};
    D3D11_TEXTURE2D_DESC auxiliaryMaterialDescription{};
    D3D11_TEXTURE2D_DESC historyOutputDescription{};
    D3D11_TEXTURE2D_DESC outputDescription{};
    if (!textureDescription(input.Get(), inputDescription) ||
        !textureDescription(historyInput.Get(), historyInputDescription) ||
        !textureDescription(motion.Get(), motionDescription) ||
        !textureDescription(depth.Get(), depthDescription) ||
        !textureDescription(auxiliaryColor.Get(), auxiliaryColorDescription) ||
        !textureDescription(auxiliaryMaterial.Get(), auxiliaryMaterialDescription) ||
        !textureDescription(historyOutput.Get(), historyOutputDescription) ||
        !textureDescription(output.Get(), outputDescription) ||
        sameObject(input.Get(), output.Get()) ||
        sameObject(historyInput.Get(), historyOutput.Get())) {
        return;
    }

    const StreamlineExtent inputExtent = {
        0,
        0,
        std::min({
            viewportExtent.width,
            inputDescription.Width,
            historyInputDescription.Width,
            motionDescription.Width,
            depthDescription.Width,
            auxiliaryColorDescription.Width,
            auxiliaryMaterialDescription.Width,
            historyOutputDescription.Width,
            outputDescription.Width,
        }),
        std::min({
            viewportExtent.height,
            inputDescription.Height,
            historyInputDescription.Height,
            motionDescription.Height,
            depthDescription.Height,
            auxiliaryColorDescription.Height,
            auxiliaryMaterialDescription.Height,
            historyOutputDescription.Height,
            outputDescription.Height,
        }),
    };
    if (!matchesTemporalAaResources(
            inputDescription,
            historyInputDescription,
            motionDescription,
            depthDescription,
            auxiliaryColorDescription,
            auxiliaryMaterialDescription,
            historyOutputDescription,
            outputDescription,
            inputExtent)) {
        return;
    }

    taaDrawHandledThisPresentedFrame_ = true;
    currentTemporalSignature_ = {
        inputExtent.width,
        inputExtent.height,
        targetWidth_,
        targetHeight_,
        inputDescription.Format,
        depthDescription.Format,
        motionDescription.Format,
        outputDescription.Format,
    };
    captureFrameGeneration(
        shaderResources[3].Get(),
        depthDescription,
        motion.Get(),
        motionDescription,
        inputExtent);
    if (frameGenerationFrameReady_ &&
        (backend_ == UpscalerBackend::fsr || frameGenerationSettingsUiRecomposition_)) {
        d3d11ContextHooks::setPostTaaDrawCallbackArmed(true);
    }
}

void TaaStreamlinePass::beginPresentedFrame() noexcept
{
    ++presentedFrameSequence_;
    hudlessReady_ = false;
    pendingHudlessSource_.Reset();
    d3d11ContextHooks::setPostTaaDrawCallbackArmed(false);
    taaDrawHandledThisPresentedFrame_ = false;

    LARGE_INTEGER now{};
    if (QueryPerformanceCounter(&now) && timerFrequency_.QuadPart > 0) {
        if (frameStartTime_.QuadPart != 0) {
            frameMilliseconds_ = static_cast<float>(
                static_cast<double>(now.QuadPart - frameStartTime_.QuadPart) * 1000.0 /
                static_cast<double>(timerFrequency_.QuadPart));
        }
        frameStartTime_ = now;
    }
    if (resizePending_)
        return;
    if (streamlineFrameOpen_) {
        coordinator_.finishFrame();
        streamlineFrameOpen_ = false;
    }
    reflexPresentStarted_ = false;
    reflexSubmissionStarted_ = false;
    if (!frameGeneration::enabled() && (frameGenerationFrameStarted_ ||
        frameGenerationFrameReady_ || coordinator_.frameGenerationActive())) {
        stopFrameGeneration(S_OK, FrameGenerationState::disabled);
    }
    const bool frameGenerationInputsAvailable = backend_ == UpscalerBackend::fsr ||
        d3d11ContextHooks::temporalAaShaderDiscovered();
    updateReflex();

    const bool fg = !failed_ && immediateContext4_ != nullptr &&
        frameGeneration::enabled() && frameGenerationInputsAvailable;
    const bool reflexFrame = reflexMarkers_;
    frameGenerationFrameStarted_ = false;
    frameGenerationFrameReady_ = false;
    const std::uint32_t multiplier = rtx40Mfg::sessionMultiplier();
    const bool recomposeUserInterface =
        upscaling::settings().recomposeUserInterface;
    if (fg && !directFrameGeneration_ && backend_ != UpscalerBackend::fsr &&
        (!frameGenerationSettingsApplied_ ||
         frameGenerationSettingsMultiplier_ != multiplier ||
         frameGenerationSettingsUiRecomposition_ != recomposeUserInterface)) {
        if (!applyNvidiaFrameGenerationSettings(multiplier, recomposeUserInterface)) {
            stopFrameGeneration(E_FAIL, FrameGenerationState::failed);
            diagnostics::write(L"Applying NVIDIA Frame Generation settings failed");
            return;
        }
    }

    frameGenerationTokenIndex_ = frameIndex_++;
    if (streamlineStarted_ &&
        (reflexFrame || (fg && backend_ != UpscalerBackend::fsr))) {
        StreamlineFrameResult result =
            coordinator_.beginFrameToken(frameGenerationTokenIndex_);
        streamlineFrameOpen_ = result == StreamlineFrameResult::completed;
        if (streamlineFrameOpen_ && reflexFrame) {
            result = coordinator_.sleepForReflex();
            if (result == StreamlineFrameResult::completed) {
                result = coordinator_.markReflex(
                    StreamlineReflexMarker::simulationStart);
            }
        }
        if (result != StreamlineFrameResult::completed) {
            reflexResult.store(E_FAIL, std::memory_order_release);
            coordinator_.finishFrame();
            streamlineFrameOpen_ = false;
            if (fg && backend_ != UpscalerBackend::fsr)
                stopFrameGeneration(E_FAIL, FrameGenerationState::failed);
        }
    }
    frameGenerationFrameStarted_ = fg && (directFrameGeneration_ ||
        backend_ == UpscalerBackend::fsr || streamlineFrameOpen_);
    if (frameGenerationFrameStarted_) {
        frameGenerationState.store(
            FrameGenerationState::waitingForTemporalAa,
            std::memory_order_release);
    }
}

bool TaaStreamlinePass::applyNvidiaFrameGenerationSettings(
    std::uint32_t multiplier,
    bool recomposeUserInterface) noexcept
{
    StreamlineFrameSettings settings;
    settings.frameGeneration.enabled = true;
    settings.frameGeneration.framesToGenerate = multiplier - 1;
    settings.frameGeneration.recomposeUserInterface = recomposeUserInterface;
    settings.reflex.enabled = true;
    if (coordinator_.applySettings(settings) != StreamlineFrameResult::completed)
        return false;

    frameGenerationSettingsMultiplier_ = multiplier;
    frameGenerationSettingsUiRecomposition_ = recomposeUserInterface;
    frameGenerationSettingsApplied_ = true;
    return true;
}

HRESULT TaaStreamlinePass::readFsrFrame(
    const StreamlineExtent& inputExtent) noexcept
{
    fsrFrame_ = {};
    HRESULT result = readSceneCamera(fsrFrame_.camera);
    if (FAILED(result))
        return result;
    fsrFrame_.renderWidth = inputExtent.width;
    fsrFrame_.renderHeight = inputExtent.height;
    fsrFrame_.displayWidth = targetWidth_;
    fsrFrame_.displayHeight = targetHeight_;
    fsrFrame_.frameMilliseconds = frameMilliseconds_;
    fsrFrame_.reset = temporalResetRequired(fsrFrame_.camera);
    fsrFrame_.frameId = frameGenerationTokenIndex_;
    fsrFrame_.depth = {};
    fsrFrame_.motionVectors = {};
    return S_OK;
}

HRESULT TaaStreamlinePass::recordFsrFrame(
    IDXGISwapChain* presentedSwapChain,
    ID3D12Resource* hudlessColor) noexcept
{
    FrameCommandSlot* commandSlot = nullptr;
    HRESULT result = resetFrameCommandList(commandSlot);
    if (FAILED(result))
        return result;
    result = FsrRuntime::instance().prepareFg(
        frameCommandList_.Get(), fsrFrame_, presentedSwapChain, hudlessColor);
    const HRESULT closeResult = frameCommandList_->Close();
    if (FAILED(result))
        return result;
    if (FAILED(closeResult))
        return closeResult;
    return executeFrameCommandList(*commandSlot);
}

HRESULT TaaStreamlinePass::stageDirectFrame(
    ID3D12Resource* color,
    const StagedCopy& colorCopy,
    DirectFrameGenerationInput& input) noexcept
{
    input = {};
    if (!directFrameGeneration_ || color == nullptr || !colorCopy.recorded())
        return E_INVALIDARG;
    if (!frameGeneration::enabled() || !frameGenerationFrameReady_)
        return S_FALSE;
    if (currentIngressSlot_ >= ingressSlots_.size() || !hudlessReady_)
        return E_PENDING;

    IngressSlot& ingressSlot = ingressSlots_[currentIngressSlot_];
    const UINT64 releaseValue = nextReleaseValue_++;

    FrameGenerationIngressFrame ingress;
    ingress.depth = {
        ingressSlot.depth.d3d12Resource.Get(),
        D3D12_RESOURCE_STATE_COMMON,
        frameGenerationInputExtent_,
    };
    ingress.motionVectors = {
        ingressSlot.motionVectors.d3d12Resource.Get(),
        D3D12_RESOURCE_STATE_COMMON,
        frameGenerationInputExtent_,
    };
    ingress.hudLessColor = {
        ingressSlot.hudLessColor.d3d12Resource.Get(),
        D3D12_RESOURCE_STATE_COMMON,
        {0, 0, targetWidth_, targetHeight_},
    };
    ingress.readyFence = colorCopy.readyFence;
    ingress.readyValue = colorCopy.readyValue;
    ingress.releaseFence = releaseFenceD3d12_.Get();
    ingress.releaseValue = releaseValue;
    ingress.slotIndex = static_cast<std::uint32_t>(currentIngressSlot_);
    ingressSlot.releaseValue = releaseValue;

    HRESULT result = frameGenerationPresent_.copyIngress(
        ingress, input.snapshotSubmission, input.snapshots, true, &input.snapshotCopy);
    if (FAILED(result))
        return result;

    input.color = color;
    input.camera = currentFrameConstants_;
    input.fsr = fsrFrame_;
    input.frameId = frameGenerationTokenIndex_;
    input.frameMilliseconds = frameMilliseconds_;
    input.reset = backend_ == UpscalerBackend::fsr
        ? fsrFrame_.reset
        : currentFrameConstants_.reset;
    ingressCopiesQueued_ = false;
    nextIngressSlot_ = (currentIngressSlot_ + 1U) % ingressSlots_.size();
    currentIngressSlot_ = ingressSlotCount;
    if (backend_ == UpscalerBackend::fsr)
        commitTemporalHistory(fsrFrame_.camera);
    frameGenerationFrameStarted_ = false;
    frameGenerationFrameReady_ = false;
    frameGenerationResult.store(S_OK, std::memory_order_release);
    frameGenerationState.store(FrameGenerationState::active, std::memory_order_release);
    return S_OK;
}

HRESULT TaaStreamlinePass::submitDirectFrame(
    const StagedCopy& snapshotCopy,
    ID3D12CommandQueue* queue) noexcept
{
    return frameGenerationPresent_.submitStaged(snapshotCopy, queue);
}

void TaaStreamlinePass::finishDirectFrame(
    const DirectFrameGenerationInput& input,
    HRESULT result,
    ID3D12Fence* completionFence,
    std::uint64_t completionValue) noexcept
{
    if (!input.snapshotSubmission.valid())
        return;
    const HRESULT completionResult = frameGenerationPresent_.completePresent(
        input.snapshotSubmission,
        SUCCEEDED(result) ? completionFence : nullptr,
        SUCCEEDED(result) ? completionValue : 0);
    if (FAILED(completionResult)) {
        diagnostics::writeError(
            L"Retiring direct Frame Generation inputs", completionResult);
        return;
    }
}

void TaaStreamlinePass::reportDirectFrameFailure(HRESULT result) noexcept
{
    if (FAILED(result))
        stopFrameGeneration(result, FrameGenerationState::failed);
}

bool TaaStreamlinePass::directFrameReady() const noexcept
{
    return directFrameGeneration_ && frameGeneration::enabled() &&
        frameGenerationFrameReady_ && hudlessReady_ &&
        currentIngressSlot_ < ingressSlots_.size();
}

bool TaaStreamlinePass::beginFrameGenerationPresent(
    ID3D12Resource* backBuffer,
    IDXGISwapChain* presentedSwapChain) noexcept
{
    if (immediateContext4_ == nullptr)
        return false;
    if (!frameGeneration::enabled()) {
        if (frameGenerationFrameStarted_ || frameGenerationFrameReady_ ||
            coordinator_.frameGenerationActive()) {
            stopFrameGeneration(S_OK, FrameGenerationState::disabled);
        }
        return false;
    }
    if (!frameGenerationFrameReady_) {
        if (frameGenerationFrameStarted_ || coordinator_.frameGenerationActive()) {
            skipFrameGeneration(E_INVALIDARG);
        }
        return false;
    }
    if (currentIngressSlot_ >= ingressSlots_.size()) {
        stopFrameGeneration(E_UNEXPECTED, FrameGenerationState::failed);
        return false;
    }
    if (backBuffer == nullptr) {
        stopFrameGeneration(E_INVALIDARG, FrameGenerationState::failed);
        return false;
    }
    if ((backend_ == UpscalerBackend::fsr || frameGenerationSettingsUiRecomposition_) &&
        !hudlessReady_) {
        skipFrameGeneration(E_PENDING);
        return false;
    }

    if (backend_ != UpscalerBackend::fsr) {
        const std::uint32_t multiplier = rtx40Mfg::sessionMultiplier();
        if (frameGenerationSettingsMultiplier_ != multiplier &&
            !applyNvidiaFrameGenerationSettings(
                multiplier,
                frameGenerationSettingsUiRecomposition_)) {
            stopFrameGeneration(E_FAIL, FrameGenerationState::failed);
            diagnostics::write(L"Applying the live NVIDIA frame multiplier failed");
            return false;
        }
    }

    IngressSlot& ingressSlot = ingressSlots_[currentIngressSlot_];
    const UINT64 readyValue = nextReadyValue_++;
    const UINT64 releaseValue = nextReleaseValue_++;
    HRESULT result = immediateContext4_->Signal(readyFenceD3d11_.Get(), readyValue);
    immediateContext_->Flush();
    if (FAILED(result)) {
        stopFrameGeneration(result, FrameGenerationState::failed);
        diagnostics::writeError(L"Signaling Frame Generation input readiness", result);
        return false;
    }

    FrameGenerationIngressFrame ingress;
    ingress.depth = {
        ingressSlot.depth.d3d12Resource.Get(),
        D3D12_RESOURCE_STATE_COMMON,
        frameGenerationInputExtent_,
    };
    ingress.motionVectors = {
        ingressSlot.motionVectors.d3d12Resource.Get(),
        D3D12_RESOURCE_STATE_COMMON,
        frameGenerationInputExtent_,
    };
    if (backend_ == UpscalerBackend::fsr || frameGenerationSettingsUiRecomposition_) {
        ingress.hudLessColor = {
            ingressSlot.hudLessColor.d3d12Resource.Get(),
            D3D12_RESOURCE_STATE_COMMON,
            {0, 0, targetWidth_, targetHeight_},
        };
    }
    ingress.readyFence = readyFenceD3d12_.Get();
    ingress.readyValue = readyValue;
    ingress.releaseFence = releaseFenceD3d12_.Get();
    ingress.releaseValue = releaseValue;
    ingress.slotIndex = static_cast<std::uint32_t>(currentIngressSlot_);
    ingressSlot.releaseValue = releaseValue;

    if (backend_ == UpscalerBackend::fsr) {
        FrameGenerationSnapshotResources snapshots;
        FrameGenerationSubmission submission;
        result = frameGenerationPresent_.copyIngress(ingress, submission, snapshots);
        if (SUCCEEDED(result)) {
            frameGenerationSubmission_ = submission;
            fsrFrame_.depth = {
                snapshots.depth.resource, snapshots.depth.state};
            fsrFrame_.motionVectors = {
                snapshots.motionVectors.resource, snapshots.motionVectors.state};
            result = recordFsrFrame(
                presentedSwapChain, snapshots.hudLessColor.resource);
        }
        if (FAILED(result)) {
            if (frameGenerationSubmission_.valid()) {
                static_cast<void>(frameGenerationPresent_.completePresent(
                    frameGenerationSubmission_));
                frameGenerationSubmission_ = {};
            }
            stopFrameGeneration(result, FrameGenerationState::failed);
            diagnostics::writeError(L"Preparing FSR Frame Generation presentation", result);
            return false;
        }
        ingressCopiesQueued_ = false;
        nextIngressSlot_ = (currentIngressSlot_ + 1U) % ingressSlots_.size();
        currentIngressSlot_ = ingressSlotCount;
        commitTemporalHistory(fsrFrame_.camera);
        return true;
    }

    const StreamlineD3D12Resource backBufferResource = {
        backBuffer,
        D3D12_RESOURCE_STATE_PRESENT,
        {0, 0, targetWidth_, targetHeight_},
    };

    FrameGenerationSubmission submission;
    result = frameGenerationPresent_.submit(
        coordinator_,
        ingress,
        backBufferResource,
        frameGenerationSettingsUiRecomposition_,
        submission);
    if (FAILED(result)) {
        stopFrameGeneration(result, FrameGenerationState::failed);
        diagnostics::writeError(L"Submitting NVIDIA Frame Generation resources", result);
        return false;
    }
    ingressCopiesQueued_ = false;
    frameGenerationSubmission_ = submission;
    nextIngressSlot_ = (currentIngressSlot_ + 1U) % ingressSlots_.size();
    currentIngressSlot_ = ingressSlotCount;
    return true;
}

void TaaStreamlinePass::finishFrameGenerationPresent(
    HRESULT presentResult,
    bool presentStarted) noexcept
{
    if (immediateContext4_ == nullptr)
        return;
    if (!presentStarted) {
        if (frameGenerationSubmission_.valid()) {
            const HRESULT completionResult = frameGenerationPresent_.completePresent(
                frameGenerationSubmission_);
            frameGenerationSubmission_ = {};
            if (FAILED(completionResult)) {
                stopFrameGeneration(completionResult, FrameGenerationState::failed);
                return;
            }
        }
        if (frameGenerationFrameStarted_ || frameGenerationFrameReady_) {
            if (FAILED(presentResult)) {
                stopFrameGeneration(presentResult, FrameGenerationState::failed);
            } else {
                skipFrameGeneration(S_OK);
            }
        }
        return;
    }

    if (backend_ != UpscalerBackend::fsr)
        rtx40Mfg::refreshAfterFrameGenerationPresent();

    StreamlineFrameGenerationState state;
    StreamlineFrameResult markerResult = StreamlineFrameResult::completed;
    StreamlineFrameResult stateResult = StreamlineFrameResult::completed;
    if (backend_ != UpscalerBackend::fsr) {
        markerResult = coordinator_.markReflex(StreamlineReflexMarker::presentEnd);
        reflexPresentStarted_ = false;
        stateResult = coordinator_.readFrameGenerationState(state);
    }
    const HRESULT completionResult = frameGenerationPresent_.completePresent(
        frameGenerationSubmission_,
        stateResult == StreamlineFrameResult::completed
            ? state.inputsProcessingCompletionFence : nullptr,
        stateResult == StreamlineFrameResult::completed
            ? state.inputsProcessingCompletionFenceValue : 0);
    frameGenerationSubmission_ = {};
    if (FAILED(completionResult)) {
        stopFrameGeneration(completionResult, FrameGenerationState::failed);
        diagnostics::writeError(
            L"Retiring Frame Generation presentation resources", completionResult);
        return;
    }

    if (presentResult != S_OK && SUCCEEDED(presentResult)) {
        frameGenerationFrameStarted_ = false;
        frameGenerationFrameReady_ = false;
        frameGenerationResult.store(presentResult, std::memory_order_release);
        frameGenerationState.store(
            FrameGenerationState::waitingForTemporalAa,
            std::memory_order_release);
        return;
    }

    if (backend_ == UpscalerBackend::fsr) {
        frameGenerationFrameStarted_ = false;
        frameGenerationFrameReady_ = false;
        if (FAILED(presentResult)) {
            stopFrameGeneration(presentResult, FrameGenerationState::failed);
            return;
        }
        frameGenerationResult.store(S_OK, std::memory_order_release);
        frameGenerationState.store(
            FrameGenerationState::active, std::memory_order_release);
        return;
    }

    const bool stateValid = SUCCEEDED(presentResult) &&
        markerResult == StreamlineFrameResult::completed &&
        stateResult == StreamlineFrameResult::completed && state.status == 0;

    if (!stateValid) {
        if (FAILED(presentResult)) {
            stopFrameGeneration(presentResult, FrameGenerationState::failed);
            diagnostics::writeError(L"Presenting with NVIDIA Frame Generation", presentResult);
            return;
        }
        ++consecutiveBadStates_;
        diagnostics::writeFormat(
            L"NVIDIA Frame Generation did not report an interpolated present: "
            L"status=%u markerResult=%d stateResult=%d badFrames=%u",
            state.status,
            static_cast<std::int32_t>(markerResult),
            static_cast<std::int32_t>(stateResult),
            consecutiveBadStates_);
        if (consecutiveBadStates_ >= maximumConsecutiveBadStates) {
            stopFrameGeneration(E_FAIL, FrameGenerationState::failed);
            return;
        }
        skipFrameGeneration(E_FAIL);
        return;
    }
    consecutiveBadStates_ = 0;

    frameGenerationFrameStarted_ = false;
    frameGenerationFrameReady_ = false;
    frameGenerationResult.store(S_OK, std::memory_order_release);
    frameGenerationState.store(
        state.presentedFrames > 1
            ? FrameGenerationState::active
            : FrameGenerationState::waitingForTemporalAa,
        std::memory_order_release);
    if (state.presentedFrames > 1 && !firstGeneratedFrameLogged_) {
        firstGeneratedFrameLogged_ = true;
        diagnostics::write(L"NVIDIA Frame Generation active");
    }
}

bool TaaStreamlinePass::beforeFinalColorDraw(
    ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* sceneView) noexcept
{
    if (!frameGenerationFrameReady_ || !frameGeneration::enabled() ||
        !hudlessColorRequired() ||
        failed_ || resizePending_ || context != immediateContext_.Get()) {
        return false;
    }

    const Microsoft::WRL::ComPtr<ID3D11Resource> sceneResource =
        resourceFromView(sceneView);

    ID3D11RenderTargetView* rawFinalTarget = nullptr;
    context->OMGetRenderTargets(1, &rawFinalTarget, nullptr);
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> finalTarget;
    finalTarget.Attach(rawFinalTarget);
    const Microsoft::WRL::ComPtr<ID3D11Resource> finalResource =
        resourceFromView(finalTarget.Get());

    D3D11_TEXTURE2D_DESC sceneDescription{};
    D3D11_TEXTURE2D_DESC finalDescription{};
    D3D11_RENDER_TARGET_VIEW_DESC finalViewDescription{};
    if (finalTarget == nullptr ||
        !textureDescription(sceneResource.Get(), sceneDescription) ||
        !textureDescription(finalResource.Get(), finalDescription)) {
        return false;
    }
    finalTarget->GetDesc(&finalViewDescription);
    if (sceneDescription.Format != DXGI_FORMAT_R11G11B10_FLOAT ||
        sceneDescription.SampleDesc.Count != 1 || sceneDescription.ArraySize != 1 ||
        !isViewport(context, targetWidth_, targetHeight_) ||
        finalDescription.Width != targetWidth_ ||
        finalDescription.Height != targetHeight_ ||
        finalDescription.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
        finalViewDescription.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
        finalDescription.BindFlags != D3D11_BIND_RENDER_TARGET) {
        return false;
    }

    pendingHudlessSource_ = finalResource;
    return true;
}

void TaaStreamlinePass::afterFinalColorDraw(ID3D11DeviceContext* context) noexcept
{
    if (pendingHudlessSource_ == nullptr || context != immediateContext_.Get())
        return;

    D3D11_TEXTURE2D_DESC description{};
    HRESULT result = currentIngressSlot_ < ingressSlots_.size() &&
            textureDescription(pendingHudlessSource_.Get(), description) &&
            sameTextureDescription(
                ingressSlots_[currentIngressSlot_].hudLessColor.description,
                description)
        ? S_OK
        : E_INVALIDARG;
    if (SUCCEEDED(result)) {
        context->CopyResource(
            ingressSlots_[currentIngressSlot_].hudLessColor.d3d11Resource.Get(),
            pendingHudlessSource_.Get());
        hudlessReady_ = true;
    }
    pendingHudlessSource_.Reset();
    if (FAILED(result)) {
        stopFrameGeneration(result, FrameGenerationState::failed);
        diagnostics::writeError(
            L"Capturing the Frame Generation HUD-free scene", result);
    }
}

HRESULT TaaStreamlinePass::beginResize() noexcept
{
    resizePending_ = true;
    const HRESULT result = retire();
    if (FAILED(result)) {
        // stays unusable until finishResize(); state is failed, not unavailable, so the checkbox can re-enable it
        failed_ = true;
        frameGenerationRequested.store(false, std::memory_order_release);
        frameGenerationResult.store(result, std::memory_order_release);
        frameGenerationState.store(FrameGenerationState::failed, std::memory_order_release);
        diagnostics::writeError(
            L"Waiting for Frame Generation resources before resize", result);
        return result;
    }
    resetAfterRelease();
    return S_OK;
}

void TaaStreamlinePass::resetAfterRelease() noexcept
{
    clearIngress();
    hudlessReady_ = false;
    pendingHudlessSource_.Reset();
    hasPreviousCamera_ = false;
    coordinator_.beginResize();
    d3d11ContextHooks::setPostTaaDrawCallbackArmed(false);
    frameGenerationSettingsApplied_ = false;
    frameGenerationFrameStarted_ = false;
    frameGenerationFrameReady_ = false;
    frameGenerationInputExtent_ = {};
    frameGenerationSubmission_ = {};
    frameGenerationState.store(
        frameGeneration::enabled()
            ? FrameGenerationState::waitingForTemporalAa
            : FrameGenerationState::disabled,
        std::memory_order_release);
    historyResetPending_ = true;
}

void TaaStreamlinePass::finishResize() noexcept
{
    // retry a failed release now that targets are rebuilt and queues drained
    if (failed_ && SUCCEEDED(retire())) {
        failed_ = false;
        resetAfterRelease();
        diagnostics::write(L"Frame Generation: resources released after the resize; it can be "
            L"turned on again");
    }
    coordinator_.finishResize();
    resizePending_ = false;
}

void TaaStreamlinePass::setOutputSize(
    std::uint32_t width,
    std::uint32_t height) noexcept
{
    if (width == 0 || height == 0)
        return;
    targetWidth_ = width;
    targetHeight_ = height;
}

}
