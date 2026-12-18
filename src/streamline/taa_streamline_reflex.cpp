#include "streamline/taa_streamline_pass.hpp"
#include "streamline/taa_streamline_internal.hpp"

#include "platform/diagnostics.hpp"
#include "rendering/d3d11_context_hooks.hpp"

namespace fallout76::dlssFrameGen {

void TaaStreamlinePass::updateReflex() noexcept
{
    const bool required =
        upscaling::isNvidiaBackend(backend_) && frameGeneration::enabled() &&
        d3d11ContextHooks::temporalAaShaderDiscovered();
    reflexRequired.store(required, std::memory_order_release);
    const bool available = reflexAvailable.load(std::memory_order_acquire);
    if (required && !available) {
        stopFrameGeneration(E_NOINTERFACE, FrameGenerationState::failed);
        reflexRequired.store(false, std::memory_order_release);
    }
    if (!reflexMarkers_)
        return;

    const NvidiaReflexMode requestedMode = upscaling::settings().reflex;
    const bool requiredAndEnabled = required && frameGeneration::enabled();
    const bool enabled = available &&
        (requestedMode != NvidiaReflexMode::off || requiredAndEnabled);
    const bool boost = enabled && requestedMode == NvidiaReflexMode::onWithBoost;
    if (reflexOptionsApplied_ && appliedReflexMode_ == requestedMode &&
        appliedReflexRequired_ == requiredAndEnabled) {
        return;
    }

    StreamlineReflexSettings settings;
    settings.enabled = enabled;
    settings.boost = boost;
    const StreamlineFrameResult result = coordinator_.applyReflexSettings(settings);
    const bool previousFailure = reflexFailed_;
    reflexOptionsApplied_ = result == StreamlineFrameResult::completed;
    appliedReflexMode_ = requestedMode;
    appliedReflexRequired_ = requiredAndEnabled;
    reflexFailed_ = result != StreamlineFrameResult::completed;
    reflexEnabled.store(enabled && !reflexFailed_, std::memory_order_release);
    reflexResult.store(reflexFailed_ ? E_FAIL : S_OK, std::memory_order_release);
    if (reflexFailed_) {
        if (!previousFailure)
            diagnostics::write(L"Applying NVIDIA Reflex mode failed");
        if (required)
            stopFrameGeneration(E_FAIL, FrameGenerationState::failed);
    }
}

void TaaStreamlinePass::markRenderSubmission() noexcept
{
    if (!streamlineFrameOpen_ || !reflexMarkers_ || reflexSubmissionStarted_)
        return;
    const StreamlineFrameResult simulation =
        coordinator_.markReflex(StreamlineReflexMarker::simulationEnd);
    const StreamlineFrameResult submission =
        coordinator_.markReflex(StreamlineReflexMarker::renderSubmitStart);
    reflexSubmissionStarted_ = true;
    if (simulation != StreamlineFrameResult::completed ||
        submission != StreamlineFrameResult::completed) {
        reflexResult.store(E_FAIL, std::memory_order_release);
    }
}

void TaaStreamlinePass::beforePresent() noexcept
{
    if (!streamlineFrameOpen_ || !reflexMarkers_)
        return;
    markRenderSubmission();
    const StreamlineFrameResult submission =
        coordinator_.markReflex(StreamlineReflexMarker::renderSubmitEnd);
    const StreamlineFrameResult present =
        coordinator_.markReflex(StreamlineReflexMarker::presentStart);
    reflexPresentStarted_ = present == StreamlineFrameResult::completed;
    if (submission != StreamlineFrameResult::completed || !reflexPresentStarted_)
        reflexResult.store(E_FAIL, std::memory_order_release);
}

void TaaStreamlinePass::afterPresent(HRESULT result) noexcept
{
    if (streamlineFrameOpen_ && reflexPresentStarted_) {
        if (coordinator_.markReflex(StreamlineReflexMarker::presentEnd) !=
            StreamlineFrameResult::completed) {
            reflexResult.store(E_FAIL, std::memory_order_release);
        }
    }
    if (streamlineFrameOpen_)
        coordinator_.finishFrame();
    streamlineFrameOpen_ = false;
    reflexPresentStarted_ = false;
    if (result != S_OK)
        historyResetPending_ = true;
}

}
