#include "streamline/streamline_frame_coordinator.hpp"

#include "platform/diagnostics.hpp"
#include "streamline/streamline_runtime.hpp"
#include "streamline/streamline_frame_api.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <new>

namespace fallout76::dlssFrameGen {
namespace {

sl::Boolean toStreamlineBoolean(bool value) noexcept
{
    return value ? sl::Boolean::eTrue : sl::Boolean::eFalse;
}

sl::float4x4 toStreamlineMatrix(const StreamlineMatrix& source) noexcept
{
    sl::float4x4 matrix{};
    for (std::size_t row = 0; row < 4; ++row) {
        const std::size_t offset = row * 4;
        matrix.row[row] = {
            source.values[offset],
            source.values[offset + 1],
            source.values[offset + 2],
            source.values[offset + 3],
        };
    }
    return matrix;
}

sl::Constants toStreamlineConstants(const StreamlineCameraConstants& source) noexcept
{
    sl::Constants constants{};
    constants.cameraViewToClip = toStreamlineMatrix(source.cameraViewToClip);
    constants.clipToCameraView = toStreamlineMatrix(source.clipToCameraView);
    constants.clipToLensClip = toStreamlineMatrix(source.clipToLensClip);
    constants.clipToPrevClip = toStreamlineMatrix(source.clipToPreviousClip);
    constants.prevClipToClip = toStreamlineMatrix(source.previousClipToClip);
    constants.jitterOffset = {source.jitterOffset[0], source.jitterOffset[1]};
    constants.mvecScale = {source.motionVectorScale[0], source.motionVectorScale[1]};
    constants.cameraPinholeOffset = {
        source.cameraPinholeOffset[0],
        source.cameraPinholeOffset[1],
    };
    constants.cameraPos = {
        source.cameraPosition[0],
        source.cameraPosition[1],
        source.cameraPosition[2],
    };
    constants.cameraUp = {source.cameraUp[0], source.cameraUp[1], source.cameraUp[2]};
    constants.cameraRight = {
        source.cameraRight[0],
        source.cameraRight[1],
        source.cameraRight[2],
    };
    constants.cameraFwd = {
        source.cameraForward[0],
        source.cameraForward[1],
        source.cameraForward[2],
    };
    constants.cameraNear = source.cameraNear;
    constants.cameraFar = source.cameraFar;
    constants.cameraFOV = source.cameraVerticalFovRadians;
    constants.cameraAspectRatio = source.cameraAspectRatio;
    constants.motionVectorsInvalidValue = source.motionVectorsInvalidValue;
    constants.depthInverted = toStreamlineBoolean(source.depthInverted);
    constants.cameraMotionIncluded = toStreamlineBoolean(source.cameraMotionIncluded);
    constants.motionVectors3D = toStreamlineBoolean(source.motionVectors3D);
    constants.reset = toStreamlineBoolean(source.reset);
    constants.orthographicProjection = toStreamlineBoolean(source.orthographicProjection);
    constants.motionVectorsDilated = toStreamlineBoolean(source.motionVectorsDilated);
    constants.motionVectorsJittered = toStreamlineBoolean(source.motionVectorsJittered);
    return constants;
}

sl::PCLMarker toStreamlineMarker(StreamlineReflexMarker marker) noexcept
{
    switch (marker) {
    case StreamlineReflexMarker::simulationStart:
        return sl::PCLMarker::eSimulationStart;
    case StreamlineReflexMarker::simulationEnd:
        return sl::PCLMarker::eSimulationEnd;
    case StreamlineReflexMarker::renderSubmitStart:
        return sl::PCLMarker::eRenderSubmitStart;
    case StreamlineReflexMarker::renderSubmitEnd:
        return sl::PCLMarker::eRenderSubmitEnd;
    case StreamlineReflexMarker::presentStart:
        return sl::PCLMarker::ePresentStart;
    case StreamlineReflexMarker::presentEnd:
        return sl::PCLMarker::ePresentEnd;
    case StreamlineReflexMarker::controllerInputSample:
        return sl::PCLMarker::eControllerInputSample;
    case StreamlineReflexMarker::cameraConstructed:
        return sl::PCLMarker::eCameraConstructed;
    }
    return sl::PCLMarker::eMaximum;
}

struct FrameGenerationOptionsKey final {
    sl::DLSSGMode mode = sl::DLSSGMode::eOff;
    std::uint32_t framesToGenerate = 1;
    std::uint32_t flags = 0;
    std::uint32_t dynamicWidth = 0;
    std::uint32_t dynamicHeight = 0;
    std::uint32_t backBufferCount = 0;
    std::uint32_t motionDepthWidth = 0;
    std::uint32_t motionDepthHeight = 0;
    std::uint32_t colorWidth = 0;
    std::uint32_t colorHeight = 0;
    std::uint32_t colorFormat = 0;
    std::uint32_t motionFormat = 0;
    std::uint32_t depthFormat = 0;
    std::uint32_t hudLessFormat = 0;
    std::uint32_t userInterfaceFormat = 0;
    sl::PFunOnAPIErrorCallback* errorCallback = nullptr;
    std::uint32_t queueParallelismMode = 0;
    bool recomposeUserInterface = false;

    [[nodiscard]] bool operator==(const FrameGenerationOptionsKey& other) const noexcept = default;
};

FrameGenerationOptionsKey frameGenerationOptionsKey(const sl::DLSSGOptions& options) noexcept
{
    FrameGenerationOptionsKey key;
    key.mode = options.mode;
    key.framesToGenerate = options.numFramesToGenerate;
    key.flags = static_cast<std::uint32_t>(options.flags);
    key.dynamicWidth = options.dynamicResWidth;
    key.dynamicHeight = options.dynamicResHeight;
    key.backBufferCount = options.numBackBuffers;
    key.motionDepthWidth = options.mvecDepthWidth;
    key.motionDepthHeight = options.mvecDepthHeight;
    key.colorWidth = options.colorWidth;
    key.colorHeight = options.colorHeight;
    key.colorFormat = options.colorBufferFormat;
    key.motionFormat = options.mvecBufferFormat;
    key.depthFormat = options.depthBufferFormat;
    key.hudLessFormat = options.hudLessBufferFormat;
    key.userInterfaceFormat = options.uiBufferFormat;
    key.errorCallback = options.onErrorCallback;
    key.queueParallelismMode = static_cast<std::uint32_t>(options.queueParallelismMode);
    key.recomposeUserInterface = options.enableUserInterfaceRecomposition == sl::Boolean::eTrue;
    return key;
}

bool resourceMatchesExtent(const StreamlineD3D12Resource& resource) noexcept
{
    if (!resource.valid())
        return false;

    const D3D12_RESOURCE_DESC description = resource.resource->GetDesc();
    if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
        return false;
    if (resource.extent.left > description.Width ||
        resource.extent.width > description.Width - resource.extent.left) {
        return false;
    }
    if (resource.extent.top > description.Height ||
        resource.extent.height > description.Height - resource.extent.top) {
        return false;
    }
    return true;
}

void setNativeResource(
    sl::Resource& destination,
    const StreamlineD3D12Resource& source) noexcept
{
    const D3D12_RESOURCE_DESC description = source.resource->GetDesc();
    destination.type = sl::ResourceType::eTex2d;
    destination.native = source.resource;
    destination.memory = nullptr;
    destination.view = nullptr;
    destination.state = static_cast<std::uint32_t>(source.state);
    destination.width = static_cast<std::uint32_t>(description.Width);
    destination.height = description.Height;
    destination.nativeFormat = static_cast<std::uint32_t>(description.Format);
    destination.mipLevels = description.MipLevels;
    destination.arrayLayers = description.DepthOrArraySize;
    destination.gpuVirtualAddress = 0;
    destination.flags = 0;
    destination.usage = 0;
    destination.reserved = 0;
}

template <std::size_t Size>
void appendTag(
    std::array<sl::Resource, Size>& nativeResources,
    std::array<sl::ResourceTag, Size>& tags,
    std::uint32_t& count,
    const StreamlineD3D12Resource& source,
    sl::BufferType type,
    sl::ResourceLifecycle lifecycle) noexcept
{
    sl::Resource& nativeResource = nativeResources[count];
    setNativeResource(nativeResource, source);

    sl::ResourceTag& tag = tags[count];
    tag.resource = &nativeResource;
    tag.type = type;
    tag.lifecycle = lifecycle;
    tag.extent = {
        source.extent.top,
        source.extent.left,
        source.extent.width,
        source.extent.height,
    };
    ++count;
}


}

bool StreamlineExtent::valid() const noexcept
{
    return width != 0 && height != 0;
}

bool StreamlineD3D12Resource::valid() const noexcept
{
    return resource != nullptr && extent.valid();
}

bool StreamlineFrameResources::hasFrameGenerationResources() const noexcept
{
    return backBuffer.valid() && depth.valid() && motionVectors.valid();
}

bool StreamlineFrameGenerationSettings::valid() const noexcept
{
    return !enabled || framesToGenerate != 0;
}

bool StreamlineFrameSettings::valid() const noexcept
{
    if (!frameGeneration.valid())
        return false;
    return !frameGeneration.enabled || reflex.enabled;
}

struct StreamlineFrameCoordinator::Implementation final {
    StreamlineFrameSettings settings;
    bool started = false;
    bool settingsApplied = false;
    bool reflexSettingsApplied = false;
    bool frameOpen = false;
    bool resizePending = false;
    bool frameGenerationActive = false;
    bool frameGenerationOptionFailureLogged = false;
    bool invalidFrameGenerationResourcesLogged = false;
    std::uint32_t maximumGeneratedFrames = 0;
    std::int32_t lastResult = 0;

    FrameGenerationOptionsKey acceptedFrameGenerationOptions;
    bool hasAcceptedFrameGenerationOptions = false;
    sl::ViewportHandle viewport;
    sl::FrameToken* frameToken = nullptr;
    StreamlineFrameApi api;

    explicit Implementation(std::uint32_t viewportId) noexcept : viewport(viewportId) {}
};

StreamlineFrameCoordinator::StreamlineFrameCoordinator(std::uint32_t viewportId) noexcept
    : viewportId_(viewportId)
{}

StreamlineFrameCoordinator::~StreamlineFrameCoordinator()
{
    if (implementation_ != nullptr) {
        if (implementation_->frameGenerationActive)
            static_cast<void>(disableFrameGeneration());
        delete implementation_;
    }
}

StreamlineFrameResult StreamlineFrameCoordinator::start() noexcept
{
    if (implementation_ != nullptr && implementation_->started)
        return StreamlineFrameResult::completed;

    StreamlineRuntime& runtime = StreamlineRuntime::instance();
    if (!runtime.active())
        return StreamlineFrameResult::runtimeInactive;

    StreamlineFrameApi api;
    if (!runtime.readFrameApi(api))
        return StreamlineFrameResult::missingFunction;

    return start(api);
}

StreamlineFrameResult StreamlineFrameCoordinator::start(const StreamlineFrameApi& api) noexcept
{
    if (implementation_ == nullptr) {
        implementation_ = new (std::nothrow) Implementation(viewportId_);
        if (implementation_ == nullptr)
            return StreamlineFrameResult::callFailed;
    }
    if (implementation_->started)
        return StreamlineFrameResult::completed;
    if (api.getNewFrameToken == nullptr ||
        (api.support.frameGeneration &&
         (api.setTagForFrame == nullptr || api.setConstants == nullptr))) {
        return StreamlineFrameResult::missingFunction;
    }
    implementation_->api = api;
    implementation_->started = true;
    return StreamlineFrameResult::completed;
}

StreamlineFrameResult StreamlineFrameCoordinator::applySettings(
    const StreamlineFrameSettings& settings) noexcept
{
    if (!settings.frameGeneration.valid())
        return StreamlineFrameResult::invalidArgument;
    if (implementation_ == nullptr || !implementation_->started)
        return StreamlineFrameResult::runtimeInactive;

    if (settings.frameGeneration.enabled && !implementation_->api.support.frameGeneration)
        return StreamlineFrameResult::featureUnavailable;
    const StreamlineReflexSettings reflex = implementation_->reflexSettingsApplied
        ? implementation_->settings.reflex : settings.reflex;
    if (settings.frameGeneration.enabled && !reflex.enabled)
        return StreamlineFrameResult::invalidArgument;

    if (!implementation_->reflexSettingsApplied &&
        ((implementation_->api.support.reflex && implementation_->api.support.pcl) || reflex.enabled)) {
        const StreamlineFrameResult result = applyReflexSettings(reflex);
        if (result != StreamlineFrameResult::completed)
            return result;
    }

    if (implementation_->frameGenerationActive && !settings.frameGeneration.enabled) {
        const StreamlineFrameResult result = disableFrameGeneration();
        if (result == StreamlineFrameResult::callFailed)
            return result;
    }

    implementation_->settings.frameGeneration = settings.frameGeneration;
    implementation_->settingsApplied = true;
    return StreamlineFrameResult::completed;
}

StreamlineFrameResult StreamlineFrameCoordinator::applyReflexSettings(
    const StreamlineReflexSettings& settings) noexcept
{
    if (implementation_ == nullptr || !implementation_->started)
        return StreamlineFrameResult::runtimeInactive;
    if (!implementation_->api.support.reflex || !implementation_->api.support.pcl)
        return StreamlineFrameResult::featureUnavailable;
    if (implementation_->api.setReflexOptions == nullptr)
        return StreamlineFrameResult::missingFunction;
    if (!settings.enabled && implementation_->frameGenerationActive)
        return StreamlineFrameResult::invalidArgument;
    if (settings.enabled) {
        StreamlineReflexState state;
        const StreamlineFrameResult stateResult = readReflexState(state);
        if (stateResult != StreamlineFrameResult::completed)
            return stateResult;
        if (!state.lowLatencyAvailable)
            return StreamlineFrameResult::featureUnavailable;
    }
    sl::ReflexOptions options{};
    options.mode = !settings.enabled ? sl::ReflexMode::eOff : settings.boost
        ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
    options.frameLimitUs = settings.frameLimitMicroseconds;
    const sl::Result result = implementation_->api.setReflexOptions(options);
    implementation_->lastResult = static_cast<std::int32_t>(result);
    if (result != sl::Result::eOk)
        return StreamlineFrameResult::callFailed;
    implementation_->settings.reflex = settings;
    implementation_->reflexSettingsApplied = true;
    implementation_->settingsApplied = true;
    return StreamlineFrameResult::completed;
}

StreamlineFrameResult StreamlineFrameCoordinator::readReflexState(
    StreamlineReflexState& state) noexcept
{
    state = {};
    if (implementation_ == nullptr || !implementation_->started)
        return StreamlineFrameResult::runtimeInactive;
    if (!implementation_->api.support.reflex)
        return StreamlineFrameResult::featureUnavailable;
    if (implementation_->api.getReflexState == nullptr)
        return StreamlineFrameResult::missingFunction;
    sl::ReflexState sdkState{};
    const sl::Result result = implementation_->api.getReflexState(sdkState);
    implementation_->lastResult = static_cast<std::int32_t>(result);
    if (result != sl::Result::eOk)
        return StreamlineFrameResult::callFailed;
    state.lowLatencyAvailable = sdkState.lowLatencyAvailable;
    return StreamlineFrameResult::completed;
}

StreamlineFrameResult StreamlineFrameCoordinator::beginFrameToken(
    std::uint32_t frameIndex) noexcept
{
    if (implementation_ == nullptr || !implementation_->started)
        return StreamlineFrameResult::runtimeInactive;
    if (!implementation_->settingsApplied || implementation_->frameOpen)
        return StreamlineFrameResult::invalidArgument;
    if (implementation_->resizePending)
        return StreamlineFrameResult::disabled;

    sl::FrameToken* token = nullptr;
    sl::Result result = implementation_->api.getNewFrameToken(token, &frameIndex);
    implementation_->lastResult = static_cast<std::int32_t>(result);
    if (result != sl::Result::eOk || token == nullptr)
        return StreamlineFrameResult::callFailed;

    implementation_->frameToken = token;
    implementation_->frameOpen = true;
    return StreamlineFrameResult::completed;
}

StreamlineFrameResult StreamlineFrameCoordinator::setConstants(
    const StreamlineCameraConstants& constants) noexcept
{
    if (implementation_ == nullptr || !implementation_->started)
        return StreamlineFrameResult::runtimeInactive;
    if (!implementation_->frameOpen)
        return StreamlineFrameResult::frameNotStarted;

    const bool constantsRequired = implementation_->settings.frameGeneration.enabled;
    if (constantsRequired) {
        const sl::Constants streamlineConstants = toStreamlineConstants(constants);
        const sl::Result result = implementation_->api.setConstants(
            streamlineConstants,
            *implementation_->frameToken,
            implementation_->viewport);
        implementation_->lastResult = static_cast<std::int32_t>(result);
        if (result != sl::Result::eOk) {
            static_cast<void>(disableFrameGeneration());
            finishFrame();
            return StreamlineFrameResult::callFailed;
        }
    }
    return StreamlineFrameResult::completed;
}

StreamlineFrameResult StreamlineFrameCoordinator::tagFrameGenerationResources(
    const StreamlineFrameResources& resources,
    ID3D12GraphicsCommandList* commandList) noexcept
{
    if (implementation_ == nullptr || !implementation_->started)
        return StreamlineFrameResult::runtimeInactive;
    if (!implementation_->frameOpen)
        return StreamlineFrameResult::frameNotStarted;
    if (implementation_->resizePending)
        return StreamlineFrameResult::disabled;

    if (!implementation_->settings.frameGeneration.enabled)
        return StreamlineFrameResult::disabled;
    if (!implementation_->settings.reflex.enabled)
        return StreamlineFrameResult::frameGenerationDisabled;
    if (commandList == nullptr)
        return StreamlineFrameResult::invalidArgument;

    const bool hudLessColorValid = resources.hudLessColor.resource == nullptr ||
        resourceMatchesExtent(resources.hudLessColor);
    const bool userInterfaceColorValid = resources.uiColorAndAlpha.resource == nullptr ||
        resourceMatchesExtent(resources.uiColorAndAlpha);
    bool frameGenerationResourcesValid =
        (resources.hasFrameGenerationResources() && resourceMatchesExtent(resources.backBuffer) &&
         resourceMatchesExtent(resources.depth) && resourceMatchesExtent(resources.motionVectors) &&
         resources.depth.extent.width == resources.motionVectors.extent.width &&
         resources.depth.extent.height == resources.motionVectors.extent.height &&
         hudLessColorValid && userInterfaceColorValid);
    if (frameGenerationResourcesValid &&
        implementation_->settings.frameGeneration.recomposeUserInterface) {
        frameGenerationResourcesValid = resourceMatchesExtent(resources.hudLessColor) &&
            resourceMatchesExtent(resources.uiColorAndAlpha);
    }

    if (frameGenerationResourcesValid) {
        implementation_->invalidFrameGenerationResourcesLogged = false;
        if (implementation_->api.setFrameGenerationOptions == nullptr ||
            implementation_->api.getFrameGenerationState == nullptr) {
            static_cast<void>(disableFrameGeneration());
            frameGenerationResourcesValid = false;
        } else {
            const D3D12_RESOURCE_DESC backBufferDescription = resources.backBuffer.resource->GetDesc();
            const D3D12_RESOURCE_DESC motionDescription = resources.motionVectors.resource->GetDesc();
            const D3D12_RESOURCE_DESC depthDescription = resources.depth.resource->GetDesc();
            sl::DLSSGOptions options{};
            options.mode = sl::DLSSGMode::eOn;
            options.numFramesToGenerate = implementation_->settings.frameGeneration.framesToGenerate;
            options.numBackBuffers = implementation_->settings.frameGeneration.backBufferCount;
            options.mvecDepthWidth = resources.depth.extent.width;
            options.mvecDepthHeight = resources.depth.extent.height;
            options.colorWidth = resources.backBuffer.extent.width;
            options.colorHeight = resources.backBuffer.extent.height;
            options.colorBufferFormat = static_cast<std::uint32_t>(backBufferDescription.Format);
            options.mvecBufferFormat = static_cast<std::uint32_t>(motionDescription.Format);
            options.depthBufferFormat = static_cast<std::uint32_t>(depthDescription.Format);
            if (resources.hudLessColor.valid()) {
                options.hudLessBufferFormat = static_cast<std::uint32_t>(
                    resources.hudLessColor.resource->GetDesc().Format);
            }
            if (resources.uiColorAndAlpha.valid()) {
                options.uiBufferFormat = static_cast<std::uint32_t>(
                    resources.uiColorAndAlpha.resource->GetDesc().Format);
            }
            options.enableUserInterfaceRecomposition = toStreamlineBoolean(
                implementation_->settings.frameGeneration.recomposeUserInterface);
            if (implementation_->settings.frameGeneration.recomposeUserInterface) {
                options.flags |= sl::DLSSGFlags::eEnableFullscreenMenuDetection;
            }

            sl::DLSSGState state{};
            sl::Result result = sl::Result::eOk;
            // some runtimes return the prior sample from both GetState forms; cache this so later frames only query after Present
            if (implementation_->maximumGeneratedFrames == 0) {
                result = implementation_->api.getFrameGenerationState(
                    implementation_->viewport,
                    state,
                    &options);
                implementation_->lastResult = static_cast<std::int32_t>(result);
                if (result == sl::Result::eOk && state.status == sl::DLSSGStatus::eOk &&
                    state.numFramesToGenerateMax != 0) {
                    implementation_->maximumGeneratedFrames =
                        state.numFramesToGenerateMax;
                } else if (result == sl::Result::eOk) {
                    implementation_->lastResult = static_cast<std::int32_t>(state.status);
                    result = sl::Result::eErrorFeatureFailedToLoad;
                }
            }
            if (result == sl::Result::eOk) {
                options.numFramesToGenerate = std::min(
                    options.numFramesToGenerate,
                    implementation_->maximumGeneratedFrames);
                const FrameGenerationOptionsKey optionsKey = frameGenerationOptionsKey(options);
                if (!implementation_->hasAcceptedFrameGenerationOptions ||
                    !(implementation_->acceptedFrameGenerationOptions == optionsKey)) {
                    result = implementation_->api.setFrameGenerationOptions(
                        implementation_->viewport,
                        options);
                    implementation_->lastResult = static_cast<std::int32_t>(result);
                    if (result == sl::Result::eOk) {
                        implementation_->acceptedFrameGenerationOptions = optionsKey;
                        implementation_->hasAcceptedFrameGenerationOptions = true;
                    }
                }
            }
            if (result != sl::Result::eOk) {
                if (!implementation_->frameGenerationOptionFailureLogged) {
                    diagnostics::writeFormat(
                        L"NVIDIA Frame Generation option/state query failed: callResult=%d "
                        L"status=%u maximumFrames=%u presentedFrames=%u",
                        static_cast<std::int32_t>(result),
                        static_cast<std::uint32_t>(state.status),
                        implementation_->maximumGeneratedFrames,
                        state.numFramesActuallyPresented);
                    implementation_->frameGenerationOptionFailureLogged = true;
                }
                static_cast<void>(disableFrameGeneration());
                frameGenerationResourcesValid = false;
            } else {
                implementation_->frameGenerationOptionFailureLogged = false;
                implementation_->frameGenerationActive = true;
            }
        }
    } else {
        if (!implementation_->invalidFrameGenerationResourcesLogged) {
            diagnostics::write(L"NVIDIA Frame Generation resources do not match the required extents");
            implementation_->invalidFrameGenerationResourcesLogged = true;
        }
        static_cast<void>(disableFrameGeneration());
    }

    if (!frameGenerationResourcesValid)
        return StreamlineFrameResult::frameGenerationDisabled;

    std::array<sl::Resource, 5> nativeResources{};
    std::array<sl::ResourceTag, 5> tags{};
    std::uint32_t tagCount = 0;
    appendTag(
        nativeResources,
        tags,
        tagCount,
        resources.depth,
        sl::kBufferTypeDepth,
        sl::ResourceLifecycle::eValidUntilPresent);
    appendTag(
        nativeResources,
        tags,
        tagCount,
        resources.motionVectors,
        sl::kBufferTypeMotionVectors,
        sl::ResourceLifecycle::eValidUntilPresent);

    {
        appendTag(
            nativeResources,
            tags,
            tagCount,
            resources.backBuffer,
            sl::kBufferTypeBackbuffer,
            sl::ResourceLifecycle::eValidUntilPresent);
        if (resources.hudLessColor.valid()) {
            appendTag(
                nativeResources,
                tags,
                tagCount,
                resources.hudLessColor,
                sl::kBufferTypeHUDLessColor,
                sl::ResourceLifecycle::eValidUntilPresent);
        }
        if (resources.uiColorAndAlpha.valid()) {
            appendTag(
                nativeResources,
                tags,
                tagCount,
                resources.uiColorAndAlpha,
                sl::kBufferTypeUIColorAndAlpha,
                sl::ResourceLifecycle::eValidUntilPresent);
        }
    }

    const sl::Result result = implementation_->api.setTagForFrame(
        *implementation_->frameToken,
        implementation_->viewport,
        tags.data(),
        tagCount,
        static_cast<sl::CommandBuffer*>(commandList));
    implementation_->lastResult = static_cast<std::int32_t>(result);
    if (result != sl::Result::eOk) {
        static_cast<void>(disableFrameGeneration());
        return StreamlineFrameResult::callFailed;
    }

    return StreamlineFrameResult::completed;
}

StreamlineFrameResult StreamlineFrameCoordinator::sleepForReflex() noexcept
{
    if (implementation_ == nullptr || !implementation_->started)
        return StreamlineFrameResult::runtimeInactive;
    if (!implementation_->frameOpen)
        return StreamlineFrameResult::frameNotStarted;
    if (!implementation_->api.support.reflex)
        return StreamlineFrameResult::disabled;

    if (implementation_->api.reflexSleep == nullptr) {
        if (implementation_->frameGenerationActive)
            static_cast<void>(disableFrameGeneration());
        return StreamlineFrameResult::missingFunction;
    }
    const sl::Result result = implementation_->api.reflexSleep(*implementation_->frameToken);
    implementation_->lastResult = static_cast<std::int32_t>(result);
    if (result != sl::Result::eOk) {
        static_cast<void>(disableFrameGeneration());
        return StreamlineFrameResult::callFailed;
    }
    return StreamlineFrameResult::completed;
}

StreamlineFrameResult StreamlineFrameCoordinator::markReflex(
    StreamlineReflexMarker marker) noexcept
{
    if (implementation_ == nullptr || !implementation_->started)
        return StreamlineFrameResult::runtimeInactive;
    if (!implementation_->frameOpen)
        return StreamlineFrameResult::frameNotStarted;
    if (!implementation_->api.support.pcl)
        return StreamlineFrameResult::disabled;

    if (implementation_->api.setPclMarker == nullptr) {
        if (implementation_->frameGenerationActive)
            static_cast<void>(disableFrameGeneration());
        return StreamlineFrameResult::missingFunction;
    }
    const sl::PCLMarker streamlineMarker = toStreamlineMarker(marker);
    if (streamlineMarker == sl::PCLMarker::eMaximum)
        return StreamlineFrameResult::invalidArgument;
    const sl::Result result = implementation_->api.setPclMarker(
        streamlineMarker,
        *implementation_->frameToken);
    implementation_->lastResult = static_cast<std::int32_t>(result);
    if (result != sl::Result::eOk) {
        static_cast<void>(disableFrameGeneration());
        return StreamlineFrameResult::callFailed;
    }
    return StreamlineFrameResult::completed;
}

StreamlineFrameResult StreamlineFrameCoordinator::disableFrameGeneration() noexcept
{
    if (implementation_ == nullptr || !implementation_->started)
        return StreamlineFrameResult::runtimeInactive;

    if (!implementation_->api.support.frameGeneration)
        return StreamlineFrameResult::featureUnavailable;
    if (implementation_->api.setFrameGenerationOptions == nullptr)
        return StreamlineFrameResult::missingFunction;

    const std::int32_t tagResult = clearFrameGenerationTags();
    sl::DLSSGOptions options{};
    options.mode = sl::DLSSGMode::eOff;
    const FrameGenerationOptionsKey optionsKey = frameGenerationOptionsKey(options);
    sl::Result result = sl::Result::eOk;
    if (!implementation_->hasAcceptedFrameGenerationOptions ||
        !(implementation_->acceptedFrameGenerationOptions == optionsKey)) {
        result = implementation_->api.setFrameGenerationOptions(
            implementation_->viewport,
            options);
        if (result == sl::Result::eOk) {
            implementation_->acceptedFrameGenerationOptions = optionsKey;
            implementation_->hasAcceptedFrameGenerationOptions = true;
        }
    }
    // don't mask the original SDK failure
    if (implementation_->lastResult == 0) {
        implementation_->lastResult = tagResult != 0
            ? tagResult : static_cast<std::int32_t>(result);
    }
    if (result == sl::Result::eOk)
        implementation_->frameGenerationActive = false;
    return result == sl::Result::eOk && tagResult == 0
        ? StreamlineFrameResult::disabled
        : StreamlineFrameResult::callFailed;
}

StreamlineFrameResult StreamlineFrameCoordinator::readFrameGenerationState(
    StreamlineFrameGenerationState& state) noexcept
{
    state = {};
    if (implementation_ == nullptr || !implementation_->started)
        return StreamlineFrameResult::runtimeInactive;
    if (!implementation_->api.support.frameGeneration ||
        implementation_->api.getFrameGenerationState == nullptr) {
        return StreamlineFrameResult::featureUnavailable;
    }

    sl::DLSSGState streamlineState{};
    const sl::Result result = implementation_->api.getFrameGenerationState(
        implementation_->viewport,
        streamlineState,
        nullptr);
    implementation_->lastResult = static_cast<std::int32_t>(result);
    if (result != sl::Result::eOk)
        return StreamlineFrameResult::callFailed;

    state.status = static_cast<std::uint32_t>(streamlineState.status);
    state.presentedFrames = streamlineState.numFramesActuallyPresented;
    state.maximumGeneratedFrames = streamlineState.numFramesToGenerateMax;
    state.inputsProcessingCompletionFence = static_cast<ID3D12Fence*>(
        streamlineState.inputsProcessingCompletionFence);
    state.inputsProcessingCompletionFenceValue =
        streamlineState.lastPresentInputsProcessingCompletionFenceValue;
    if (streamlineState.numFramesToGenerateMax != 0) {
        implementation_->maximumGeneratedFrames =
            streamlineState.numFramesToGenerateMax;
    }
    return StreamlineFrameResult::completed;
}

void StreamlineFrameCoordinator::beginResize() noexcept
{
    if (implementation_ == nullptr)
        return;
    implementation_->resizePending = true;
    implementation_->maximumGeneratedFrames = 0;
    if (implementation_->frameGenerationActive)
        static_cast<void>(disableFrameGeneration());
    finishFrame();
}

void StreamlineFrameCoordinator::finishResize() noexcept
{
    if (implementation_ != nullptr)
        implementation_->resizePending = false;
}

void StreamlineFrameCoordinator::finishFrame() noexcept
{
    if (implementation_ == nullptr)
        return;
    implementation_->frameToken = nullptr;
    implementation_->frameOpen = false;
}

std::int32_t StreamlineFrameCoordinator::clearFrameGenerationTags() noexcept
{
    if (implementation_ != nullptr && implementation_->frameOpen &&
        implementation_->frameToken != nullptr && implementation_->api.setTagForFrame != nullptr) {
        constexpr std::array<sl::BufferType, 5> types = {
            sl::kBufferTypeDepth,
            sl::kBufferTypeMotionVectors,
            sl::kBufferTypeBackbuffer,
            sl::kBufferTypeHUDLessColor,
            sl::kBufferTypeUIColorAndAlpha,
        };
        std::array<sl::ResourceTag, types.size()> tags{};
        for (std::size_t index = 0; index < tags.size(); ++index) {
            tags[index].resource = nullptr;
            tags[index].type = types[index];
            tags[index].lifecycle = sl::ResourceLifecycle::eValidUntilPresent;
        }
        return static_cast<std::int32_t>(implementation_->api.setTagForFrame(
            *implementation_->frameToken,
            implementation_->viewport,
            tags.data(),
            static_cast<std::uint32_t>(tags.size()),
            nullptr));
    }
    return 0;
}

bool StreamlineFrameCoordinator::frameGenerationActive() const noexcept
{
    return implementation_ != nullptr && implementation_->frameGenerationActive;
}

std::int32_t StreamlineFrameCoordinator::lastStreamlineResult() const noexcept
{
    return implementation_ != nullptr ? implementation_->lastResult : 0;
}

}
