#include "dlss/dlss_temporal_pass.hpp"

#include "config/upscaling_settings.hpp"
#include "dlss/neural_renderer.hpp"
#include "translation/presenter_runtime.hpp"
#include "game/creation_scale.hpp"
#include "platform/diagnostics.hpp"
#include "rendering/d3d11_context_hooks.hpp"
#include "streamline/frame_camera_constants.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <new>

namespace fallout76::dlssFrameGen {
namespace {

using Microsoft::WRL::ComPtr;
std::mutex statusMutex;
DlssStatus currentStatus;

void unbindDlssResources(ID3D11DeviceContext* context, D3D_FEATURE_LEVEL featureLevel) noexcept
{
    const UINT uavCount = featureLevel >= D3D_FEATURE_LEVEL_11_1
        ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
    std::array<ID3D11UnorderedAccessView*, D3D11_1_UAV_SLOT_COUNT> emptyUavs{};
    std::array<ID3D11ShaderResourceView*, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> emptyInputs{};
    context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr,
        0, uavCount, emptyUavs.data(), nullptr);
    context->CSSetUnorderedAccessViews(0, uavCount, emptyUavs.data(), nullptr);
    context->CSSetShaderResources(0, static_cast<UINT>(emptyInputs.size()), emptyInputs.data());
}

std::atomic<bool> neuralActive{false};
std::atomic<HRESULT> neuralLastResult{S_OK};

void setStatus(DlssState state, HRESULT result = S_OK,
    const char* detail = "TAA draw", UINT renderWidth = 0, UINT renderHeight = 0,
    UINT outputWidth = 0, UINT outputHeight = 0, UINT reconstructionWidth = 0,
    UINT reconstructionHeight = 0) noexcept
{
    std::scoped_lock lock(statusMutex);
    currentStatus = {state, result, detail, renderWidth, renderHeight, outputWidth, outputHeight,
        reconstructionWidth, reconstructionHeight};
}

void logSceneBindings(ID3D11DeviceContext* context, UINT width, UINT height) noexcept
{
    D3D11_VIEWPORT viewport{};
    UINT count = 1;
    context->RSGetViewports(&count, &viewport);
    diagnostics::writeFormat(
        L"DLSS: expected=%ux%u viewportCount=%u viewport=(%g,%g %gx%g depth=%g..%g)",
        width, height, count, viewport.TopLeftX, viewport.TopLeftY,
        viewport.Width, viewport.Height, viewport.MinDepth, viewport.MaxDepth);
    for (const UINT slot : {0U, 2U, 3U}) {
        ComPtr<ID3D11ShaderResourceView> view;
        context->PSGetShaderResources(slot, 1, &view);
        if (view == nullptr) {
            diagnostics::writeFormat(L"DLSS: PS t%u is unbound", slot);
            continue;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC viewDescription{};
        view->GetDesc(&viewDescription);
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        ComPtr<ID3D11Texture2D> texture;
        D3D11_TEXTURE2D_DESC description{};
        if (SUCCEEDED(resource.As(&texture)))
            texture->GetDesc(&description);
        diagnostics::writeFormat(
            L"DLSS: PS t%u viewFormat=%u viewDimension=%u firstMip=%u viewMips=%u "
            L"texture=%ux%u format=%u mips=%u array=%u samples=%u",
            slot, static_cast<UINT>(viewDescription.Format),
            static_cast<UINT>(viewDescription.ViewDimension),
            viewDescription.Texture2D.MostDetailedMip, viewDescription.Texture2D.MipLevels,
            description.Width, description.Height, static_cast<UINT>(description.Format),
            description.MipLevels, description.ArraySize, description.SampleDesc.Count);
    }
    ID3D11RenderTargetView* rawTargets[2]{};
    context->OMGetRenderTargets(2, rawTargets, nullptr);
    ComPtr<ID3D11RenderTargetView> history;
    ComPtr<ID3D11RenderTargetView> output;
    history.Attach(rawTargets[0]);
    output.Attach(rawTargets[1]);
    if (output == nullptr) {
        diagnostics::write(L"DLSS: scene RTV1 is unbound");
        return;
    }
    D3D11_RENDER_TARGET_VIEW_DESC viewDescription{};
    output->GetDesc(&viewDescription);
    ComPtr<ID3D11Resource> resource;
    output->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC description{};
    if (SUCCEEDED(resource.As(&texture)))
        texture->GetDesc(&description);
    diagnostics::writeFormat(
        L"DLSS: RTV1 viewFormat=%u viewDimension=%u mip=%u "
        L"texture=%ux%u format=%u mips=%u array=%u samples=%u",
        static_cast<UINT>(viewDescription.Format), static_cast<UINT>(viewDescription.ViewDimension),
        viewDescription.Texture2D.MipSlice, description.Width, description.Height,
        static_cast<UINT>(description.Format), description.MipLevels,
        description.ArraySize, description.SampleDesc.Count);
}

}

namespace dlss {

DlssStatus status() noexcept
{
    if (upscaling::settings().superResolution == SuperResolutionMode::off)
        return {};
    std::scoped_lock lock(statusMutex);
    return currentStatus;
}

NeuralStatus neuralStatus() noexcept
{
    return {neuralActive.load(std::memory_order_acquire), neuralLastResult.load(std::memory_order_acquire)};
}

bool isNeuralRenderingAvailable() noexcept
{
    return PresenterRuntime::mayUseNvidiaFeatures() && !NeuralRenderer::runtimePath().empty();
}

void reportSetupFailure(HRESULT result) noexcept
{
    setStatus(DlssState::failed, result);
}

}

DlssTemporalPass::~DlssTemporalPass()
{
    reset();
}

void DlssTemporalPass::reset() noexcept
{
    d3d11ContextHooks::setTaaOutputSubstitution(nullptr, nullptr, nullptr);
    scene_.Reset();
    // NGX destruction can touch immediate-context state
    const bool suspended = context_ &&
        d3d11ContextHooks::suspendContextInterception(context_.Get()) == S_OK;
    const bool saved = context_ && SUCCEEDED(pipelineState_.save(context_.Get()));
    // DlssTextures holds a view of the backend's output
    textures_ = {};
    if (backend_ != nullptr)
        backend_->shutdown();
    backend_.reset();
    // with DLSS 5 off nothing calls the renderer, so it would hold its D3D12 device, feature and
    // textures until the pass dies; kept across resizes while on
    if (!neuralSettings_.enabled)
        neural_.reset();
    if (saved)
        pipelineState_.restore();
    if (suspended)
        static_cast<void>(d3d11ContextHooks::resumeContextInterception(context_.Get()));
    context_.Reset();
    device_.Reset();
    outputReady_ = false;
    completedFrame_ = false;
    hasPreviousCamera_ = false;
    resetPending_ = true;
    width_ = 0;
    height_ = 0;
    renderWidth_ = 0;
    renderHeight_ = 0;
    loggedSceneMismatches_ = 0;
    targetMismatchLogged_ = false;
    // a DLSS 5 failure retries after off/on or a mode, preset, provider or size change
    neuralFailed_ = false;
    neuralLastResult.store(S_OK, std::memory_order_release);
    cameraFailureLogged_ = false;
    framesWithoutTaa_ = 0;
    sawTaaDraw_ = false;
}

void DlssTemporalPass::beginPresentedFrame(std::uint32_t width, std::uint32_t height) noexcept
{
    const UpscalingSettings settings = upscaling::settings();
    const bool enabled = settings.superResolution != SuperResolutionMode::off;
    const bool neuralEnabled = settings.neural.enabled && settings.provider == UpscalingProvider::dlss &&
        dlss::isNeuralRenderingAvailable();
    const bool settingsChanged = mode_ != settings.superResolution ||
        preset_ != settings.dlssPreset || provider_ != settings.provider ||
        neuralSettings_.enabled != neuralEnabled;
    // sharpening and DLSS 5 style/strengths are per-frame, no history reset
    sharpness_ = settings.sharpness;
    neuralSettings_ = settings.neural;
    neuralSettings_.enabled = neuralEnabled;
    if (settingsChanged || width_ != width || height_ != height) {
        reset();
        failed_ = false;
    }
    if (!completedFrame_)
        resetPending_ = true;
    if (enabled && !failed_ && !sawTaaDraw_) {
        if (framesWithoutTaa_ < 120 && ++framesWithoutTaa_ == 120) {
            diagnostics::writeFormat(
                L"DLSS: no TAA draw reached the SR callback for 120 frames; shaderDiscovered=%u",
                d3d11ContextHooks::temporalAaShaderDiscovered() ? 1U : 0U);
        }
    } else {
        framesWithoutTaa_ = 0;
    }
    sawTaaDraw_ = false;
    scene_.Reset();
    d3d11ContextHooks::setTaaOutputSubstitution(nullptr, nullptr, nullptr);
    outputReady_ = false;
    attempted_ = false;
    completedFrame_ = false;
    enabled_ = enabled;
    mode_ = settings.superResolution;
    preset_ = settings.dlssPreset;
    provider_ = settings.provider;
    width_ = width;
    height_ = height;
    if (!enabled_)
        setStatus(DlssState::off);
    else if (!failed_ && resetPending_)
        setStatus(DlssState::waitingForTemporalAa);
}

void DlssTemporalPass::fail(HRESULT result) noexcept
{
    d3d11ContextHooks::setTaaOutputSubstitution(nullptr, nullptr, nullptr);
    failed_ = true;
    outputReady_ = false;
    scene_.Reset();
    resetPending_ = true;
    setStatus(DlssState::failed, result);
    diagnostics::writeFormat(L"DLSS: temporal pass failed (HRESULT %ld)", result);
}

void DlssTemporalPass::reportSceneMismatch(
    ID3D11DeviceContext* context, DlssSceneMismatch mismatch) noexcept
{
    const char* reason = dlssSceneMismatchName(mismatch);
    setStatus(DlssState::waitingForTemporalAa, S_OK, reason);
    const std::uint32_t bit = 1U << static_cast<std::uint32_t>(mismatch);
    if ((loggedSceneMismatches_ & bit) != 0)
        return;
    loggedSceneMismatches_ |= bit;
    diagnostics::writeFormat(L"DLSS: scene rejected: %hs", reason);
    logSceneBindings(context, width_, height_);
}

HRESULT DlssTemporalPass::prepareContext(ID3D11DeviceContext* context) noexcept
{
    if (context_ != nullptr)
        return context_.Get() == context ? S_OK : E_INVALIDARG;
    context->GetDevice(&device_);
    return context->QueryInterface(IID_PPV_ARGS(&context_));
}

bool DlssTemporalPass::beforeDraw(ID3D11DeviceContext* context, void* userData) noexcept
{
    static_cast<DlssTemporalPass*>(userData)->evaluate(context);
    return false;
}

void DlssTemporalPass::afterDraw(ID3D11DeviceContext* context, void* userData) noexcept
{
    static_cast<DlssTemporalPass*>(userData)->copyScene(context);
}

// keeps interception suspended and pipeline state saved between begin() and end(); destructor ends
// it
class DlssTemporalPass::StateScope final {
public:
    StateScope(ID3D11DeviceContext* context, ID3D11DeviceContext1* context1,
        DlssPipelineState& state) noexcept
        : context_(context), context1_(context1), state_(state) {}
    StateScope(const StateScope&) = delete;
    StateScope& operator=(const StateScope&) = delete;
    ~StateScope() { static_cast<void>(end()); }

    HRESULT begin() noexcept
    {
        const HRESULT suspendResult = d3d11ContextHooks::suspendContextInterception(context_);
        if (suspendResult != S_OK)
            return FAILED(suspendResult) ? suspendResult : E_UNEXPECTED;
        suspended_ = true;
        const HRESULT saveResult = state_.save(context1_);
        if (FAILED(saveResult))
            return saveResult;
        saved_ = true;
        return S_OK;
    }

    // restores saved state, resumes interception, returns the resume result
    HRESULT end() noexcept
    {
        if (!suspended_)
            return S_OK;
        if (saved_)
            state_.restore();
        saved_ = false;
        suspended_ = false;
        return d3d11ContextHooks::resumeContextInterception(context_);
    }

private:
    ID3D11DeviceContext* context_;
    ID3D11DeviceContext1* context1_;
    DlssPipelineState& state_;
    bool suspended_ = false;
    bool saved_ = false;
};

bool DlssTemporalPass::selectRenderSize(UINT& activeWidth, UINT& activeHeight) noexcept
{
    // Quality/Balanced/Performance render at the size the engine made its targets with, no
    // downsampling of native inputs. If they don't match the mode, native TAA stays until the engine
    // rebuilds them (creationScale::requestTargetsForMode).
    activeWidth = width_;
    activeHeight = height_;
    creationScale::Applied scaled;
    const bool reducedTargets = creationScale::applied(scaled) && upscaling::isUpscalingMode(scaled.mode);
    if (upscaling::isUpscalingMode(mode_) != reducedTargets ||
        (reducedTargets && (scaled.mode != mode_ || scaled.nativeWidth != width_ ||
            scaled.nativeHeight != height_))) {
        resetPending_ = true;
        const bool rebuild = creationScale::canRecreateTargets();
        setStatus(DlssState::waitingForTemporalAa, S_OK, rebuild
            ? "waiting for the game to rebuild its render targets"
            : upscaling::isUpscalingMode(mode_)
            ? "restart the game to render at this mode's resolution"
            : "restart the game to render at native resolution");
        if (!targetMismatchLogged_) {
            targetMismatchLogged_ = true;
            diagnostics::writeFormat(L"DLSS: %hs %s; the game's targets were created for %hs",
                upscaling::superResolutionModeName(mode_),
                rebuild ? L"waits for a target rebuild" : L"needs a restart",
                upscaling::superResolutionModeName(reducedTargets ? scaled.mode : SuperResolutionMode::dlaa));
        }
        return false;
    }
    if (reducedTargets) {
        activeWidth = scaled.renderWidth;
        activeHeight = scaled.renderHeight;
    }
    return true;
}

bool DlssTemporalPass::readSceneInputs(ID3D11DeviceContext* context, UINT activeWidth,
    UINT activeHeight, DlssScene& scene) noexcept
{
    // reduced targets make the TAA output render-sized too
    const DlssSceneMismatch mismatch = readDlssScene(context, activeWidth, activeHeight,
        activeWidth, activeHeight, scene);
    if (mismatch != DlssSceneMismatch::none) {
        resetPending_ = true;
        reportSceneMismatch(context, mismatch);
        return false;
    }
    const HRESULT result = readSceneCamera(pendingCamera_);
    if (FAILED(result)) {
        resetPending_ = true;
        setStatus(DlssState::waitingForTemporalAa, result, "scene camera");
        if (!cameraFailureLogged_) {
            cameraFailureLogged_ = true;
            diagnostics::writeFormat(L"DLSS: scene camera read failed (HRESULT %ld)", result);
        }
        return false;
    }
    return true;
}

SuperResolutionFrame DlssTemporalPass::makeFrame() noexcept
{
    SuperResolutionFrame frame;
    frame.renderWidth = renderWidth_;
    frame.renderHeight = renderHeight_;
    if (mode_ == SuperResolutionMode::supersample) {
        // reconstruct 1.5x native, rounded half up, and resolves back in convertOutput
        frame.outputWidth = (width_ * 3 + 1) / 2;
        frame.outputHeight = (height_ * 3 + 1) / 2;
        reconstructionWidth_ = frame.outputWidth;
        reconstructionHeight_ = frame.outputHeight;
    } else {
        frame.outputWidth = width_;
        frame.outputHeight = height_;
        reconstructionWidth_ = 0;
        reconstructionHeight_ = 0;
    }
    frame.mode = mode_;
    frame.jitterX = pendingCamera_.clipJitter[0] * static_cast<float>(renderWidth_) * 0.5f;
    frame.jitterY = -pendingCamera_.clipJitter[1] * static_cast<float>(renderHeight_) * 0.5f;
    // geometry packs NDC displacement with allocation-size factors; UnpackGBufferMotionVectors
    // cancels them. Convert the UV displacement to pixels in the active viewport.
    frame.motionScaleX = static_cast<float>(renderWidth_);
    frame.motionScaleY = static_cast<float>(renderHeight_);
    frame.reset = resetPending_ || !hasPreviousCamera_ || pendingCamera_.resetHistory ||
        (hasPreviousCamera_ &&
            (cameraDiscontinuity(pendingCamera_, previousCamera_) ||
                std::abs(pendingCamera_.verticalFov - previousCamera_.verticalFov) > 0.01f));
    frame.depthInverted = pendingCamera_.depthInverted;
    frame.preset = preset_;
    frame.nearPlane = pendingCamera_.nearPlane;
    frame.farPlane = pendingCamera_.farPlane;
    frame.verticalFov = pendingCamera_.verticalFov;
    LARGE_INTEGER now{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    if (previousEvaluation_.QuadPart != 0 && frequency.QuadPart != 0)
        frame.frameMilliseconds = static_cast<float>(
            static_cast<double>(now.QuadPart - previousEvaluation_.QuadPart) * 1000.0 /
            static_cast<double>(frequency.QuadPart));
    previousEvaluation_ = now;
    return frame;
}

CameraMotion DlssTemporalPass::makeCameraMotion(bool reset) const noexcept
{
    CameraMotion motion;
    if (reset || !hasPreviousCamera_ || pendingCamera_.orthographic)
        return motion;
    StreamlineCameraConstants constants;
    if (FAILED(makeFrameCameraConstants(pendingCamera_, &previousCamera_,
            renderWidth_, renderHeight_, false, constants)))
        return motion;
    motion.clipToPreviousClip = constants.clipToPreviousClip.values;
    motion.clipJitter = pendingCamera_.clipJitter;
    // one 10-bit packing step is 511 / 2046 render pixels (~0.25). Tolerance covers half-step
    // rounding, the split Y encoding offset and depth precision; moving objects differ by more and
    // keep the game's vector.
    motion.tolerancePixels = 1.5f * 511.0f / 2046.0f;
    motion.refine = 1;
    return motion;
}

HRESULT DlssTemporalPass::upscale(ID3D11DeviceContext* context, const DlssScene& scene) noexcept
{
    HRESULT result = S_OK;
    if (backend_ == nullptr) {
        try {
            backend_ = createSuperResolutionBackend(provider_);
        } catch (const std::bad_alloc&) {
            result = E_OUTOFMEMORY;
        }
    }
    if (backend_ != nullptr)
        result = backend_->initialize(device_.Get());
    if (SUCCEEDED(result))
        result = textures_.prepare(device_.Get(), renderWidth_, renderHeight_, width_, height_);
    // a backend with shared textures takes converted inputs directly; failure here just means
    // conversion goes to DlssTextures and the backend copies, evaluate reports real errors
    SuperResolutionInputTargets targets;
    bool directInputs = false;
    if (SUCCEEDED(result))
        directInputs = backend_->inputTargets(renderWidth_, renderHeight_, targets) == S_OK;
    SuperResolutionFrame frame = makeFrame();
    const CameraMotion cameraMotion = makeCameraMotion(frame.reset);
    if (SUCCEEDED(result))
        result = textures_.prepareInputs(context, scene.color.Get(), scene.depth.Get(),
            scene.motion.Get(), directInputs ? &targets : nullptr, &cameraMotion);
    frame.color = directInputs ? targets.color : textures_.color();
    frame.depth = directInputs ? targets.depth : textures_.depth();
    frame.motion = directInputs ? targets.motion : textures_.motion();
    ID3D11Texture2D* output = nullptr;
    if (SUCCEEDED(result))
        result = backend_->evaluate(context, frame, &output);
    if (FAILED(result))
        return result;
    // NGX may leave its output bound for writing; unbind before the format-conversion shader reads
    // it
    unbindDlssResources(context, device_->GetFeatureLevel());
    context->SetPredication(nullptr, FALSE);
    if (neuralSettings_.enabled && !neuralFailed_)
        output = applyNeuralRendering(context, frame, output);
    else if (!neuralSettings_.enabled)
        neuralActive.store(false, std::memory_order_release);
    // Supersample resolve is always sharpened (baseline 0.5 at sharpness 0); other modes
    // only above 0
    const float sharpenStrength = mode_ == SuperResolutionMode::supersample
        ? 0.5f + 0.5f * sharpness_ : sharpness_;
    return textures_.convertOutput(context, output, sharpenStrength);
}

void DlssTemporalPass::evaluate(ID3D11DeviceContext* context) noexcept
{
    sawTaaDraw_ = true;
    if (!enabled_ || failed_ || attempted_ || width_ == 0 || height_ == 0)
        return;
    outputReady_ = false;
    scene_.Reset();

    UINT activeWidth = 0;
    UINT activeHeight = 0;
    DlssScene scene;
    if (!selectRenderSize(activeWidth, activeHeight) ||
        !readSceneInputs(context, activeWidth, activeHeight, scene))
        return;
    attempted_ = true;
    HRESULT result = prepareContext(context);
    if (FAILED(result)) {
        fail(result);
        return;
    }
    renderWidth_ = activeWidth;
    renderHeight_ = activeHeight;
    HRESULT restoreResult = S_OK;
    {
        StateScope stateScope(context, context_.Get(), pipelineState_);
        result = stateScope.begin();
        if (FAILED(result)) {
            fail(result);
            return;
        }
        unbindDlssResources(context, device_->GetFeatureLevel());
        context->SetPredication(nullptr, FALSE);
        result = upscale(context, scene);
        if (SUCCEEDED(result))
            result = device_->GetDeviceRemovedReason();
        restoreResult = stateScope.end();
    }
    if (FAILED(restoreResult))
        result = restoreResult;
    if (result == HRESULT_FROM_WIN32(ERROR_TIMEOUT)) {
        // shared D3D12 slot still busy: use the game's TAA output this frame, history restarts next
        resetPending_ = true;
        return;
    }
    if (FAILED(result)) {
        fail(result);
        return;
    }
    scene_ = scene.output;
    outputReady_ = true;
}

ID3D11Texture2D* DlssTemporalPass::applyNeuralRendering(ID3D11DeviceContext* context,
    const SuperResolutionFrame& frame, ID3D11Texture2D* upscaled) noexcept
{
    HRESULT result = S_OK;
    if (neural_ == nullptr) {
        neural_.reset(new (std::nothrow) NeuralRenderer);
        result = neural_ == nullptr ? E_OUTOFMEMORY : neural_->initialize(device_.Get());
    }
    // upscaled image is anti-aliased and unjittered; depth and motion stay render-size. Runtime
    // divides motion scale by the motion texture size, so the DLSS SR render-size scale passes UV
    // displacement through.
    D3D11_TEXTURE2D_DESC upscaledDescription{};
    upscaled->GetDesc(&upscaledDescription);
    NeuralRenderer::Frame neuralFrame;
    neuralFrame.color = upscaled;
    neuralFrame.depth = frame.depth;
    neuralFrame.motion = frame.motion;
    neuralFrame.width = upscaledDescription.Width;
    neuralFrame.height = upscaledDescription.Height;
    neuralFrame.guideWidth = frame.renderWidth;
    neuralFrame.guideHeight = frame.renderHeight;
    neuralFrame.motionScaleX = frame.motionScaleX;
    neuralFrame.motionScaleY = frame.motionScaleY;
    neuralFrame.reset = frame.reset;
    neuralFrame.depthInverted = frame.depthInverted;
    neuralFrame.settings = neuralSettings_;
    ID3D11Texture2D* neuralColor = nullptr;
    if (SUCCEEDED(result))
        result = neural_->evaluate(context, neuralFrame, &neuralColor);
    if (SUCCEEDED(result) && neuralColor != nullptr) {
        neuralActive.store(true, std::memory_order_release);
        return neuralColor;
    }
    // DLSS SR output stays in use until DLSS 5 is toggled or mode/size changes; the renderer is then
    // recreated so a failed init reruns
    neural_.reset();
    neuralFailed_ = true;
    neuralResult_ = FAILED(result) ? result : E_FAIL;
    neuralActive.store(false, std::memory_order_release);
    neuralLastResult.store(neuralResult_, std::memory_order_release);
    diagnostics::writeFormat(L"DLSS 5: neural rendering stopped (HRESULT 0x%08lX); DLSS continues without it",
        static_cast<unsigned long>(neuralResult_));
    return upscaled;
}

void DlssTemporalPass::copyScene(ID3D11DeviceContext* context) noexcept
{
    if (!outputReady_)
        return;
    outputReady_ = false;
    ComPtr<ID3D11Texture2D> scene;
    scene.Swap(scene_);
    HRESULT result = d3d11ContextHooks::suspendContextInterception(context);
    if (result != S_OK) {
        fail(FAILED(result) ? result : E_UNEXPECTED);
        return;
    }
    D3D11_TEXTURE2D_DESC sceneDescription{};
    scene->GetDesc(&sceneDescription);
    if (sceneDescription.Width == width_ && sceneDescription.Height == height_) {
        // copy changes no pipeline binding so game state stays bound; predication would skip it, so
        // clear it around the copy
        ComPtr<ID3D11Predicate> predicate;
        BOOL predicateValue = FALSE;
        context->GetPredication(&predicate, &predicateValue);
        context->SetPredication(nullptr, FALSE);
        context->CopySubresourceRegion(scene.Get(), 0, 0, 0, 0, textures_.output(), 0, nullptr);
        context->SetPredication(predicate.Get(), predicateValue);
    } else {
        // hand the display-sized output to post-TAA passes by substituting it for the
        // render-size TAA output until frame end
        d3d11ContextHooks::setTaaOutputSubstitution(scene.Get(), textures_.outputView(),
            textures_.outputTarget());
    }
    if (SUCCEEDED(result))
        result = device_->GetDeviceRemovedReason();
    const HRESULT resumeResult = d3d11ContextHooks::resumeContextInterception(context);
    if (FAILED(resumeResult))
        result = resumeResult;
    if (FAILED(result)) {
        fail(result);
        return;
    }
    previousCamera_ = pendingCamera_;
    hasPreviousCamera_ = true;
    resetPending_ = false;
    completedFrame_ = true;
    setStatus(DlssState::active, S_OK, "TAA draw", renderWidth_, renderHeight_, width_, height_,
        reconstructionWidth_, reconstructionHeight_);
}

}
