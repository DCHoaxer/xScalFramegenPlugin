#pragma once

#include <d3d12.h>

#include <array>
#include <cstdint>

namespace fallout76::dlssFrameGen {

struct StreamlineExtent final {
    std::uint32_t left = 0;
    std::uint32_t top = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;

    [[nodiscard]] bool valid() const noexcept;
};

struct StreamlineD3D12Resource final {
    // must be in the state the tag command list sees when it executes
    ID3D12Resource* resource = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    StreamlineExtent extent;

    [[nodiscard]] bool valid() const noexcept;
};

struct StreamlineFrameResources final {
    StreamlineD3D12Resource depth;
    StreamlineD3D12Resource motionVectors;
    StreamlineD3D12Resource backBuffer;
    StreamlineD3D12Resource hudLessColor;
    StreamlineD3D12Resource uiColorAndAlpha;

    [[nodiscard]] bool hasFrameGenerationResources() const noexcept;
};

struct StreamlineMatrix final {
    std::array<float, 16> values{};
};

struct StreamlineCameraConstants final {
    StreamlineMatrix cameraViewToClip;
    StreamlineMatrix clipToCameraView;
    StreamlineMatrix clipToLensClip;
    StreamlineMatrix clipToPreviousClip;
    StreamlineMatrix previousClipToClip;
    std::array<float, 2> jitterOffset{};
    std::array<float, 2> motionVectorScale{};
    std::array<float, 2> cameraPinholeOffset{};
    std::array<float, 3> cameraPosition{};
    std::array<float, 3> cameraUp{};
    std::array<float, 3> cameraRight{};
    std::array<float, 3> cameraForward{};
    float cameraNear = 0.0f;
    float cameraFar = 0.0f;
    float cameraVerticalFovRadians = 0.0f;
    float cameraAspectRatio = 0.0f;
    float motionVectorsInvalidValue = 0.0f;
    bool depthInverted = false;
    bool cameraMotionIncluded = false;
    bool motionVectors3D = false;
    bool reset = false;
    bool orthographicProjection = false;
    bool motionVectorsDilated = false;
    bool motionVectorsJittered = false;
};

struct StreamlineFrameGenerationSettings final {
    bool enabled = false;
    std::uint32_t framesToGenerate = 1;
    std::uint32_t backBufferCount = 0;
    bool recomposeUserInterface = false;

    [[nodiscard]] bool valid() const noexcept;
};

struct StreamlineReflexSettings final {
    bool enabled = false;
    bool boost = false;
    std::uint32_t frameLimitMicroseconds = 0;
};

struct StreamlineReflexState final {
    bool lowLatencyAvailable = false;
};

struct StreamlineFrameSettings final {
    StreamlineFrameGenerationSettings frameGeneration;
    StreamlineReflexSettings reflex;

    [[nodiscard]] bool valid() const noexcept;
};

enum class StreamlineFrameResult {
    completed,
    disabled,
    frameGenerationDisabled,
    runtimeInactive,
    featureUnavailable,
    invalidArgument,
    missingResource,
    missingFunction,
    callFailed,
    frameNotStarted,
};

enum class StreamlineReflexMarker {
    simulationStart,
    simulationEnd,
    renderSubmitStart,
    renderSubmitEnd,
    presentStart,
    presentEnd,
    controllerInputSample,
    cameraConstructed,
};

struct StreamlineFrameGenerationState final {
    std::uint32_t status = 0;
    std::uint32_t presentedFrames = 0;
    std::uint32_t maximumGeneratedFrames = 0;
    ID3D12Fence* inputsProcessingCompletionFence = nullptr;
    std::uint64_t inputsProcessingCompletionFenceValue = 0;
};

struct StreamlineFrameApi;

class StreamlineFrameCoordinator final {
public:
    explicit StreamlineFrameCoordinator(std::uint32_t viewportId) noexcept;
    ~StreamlineFrameCoordinator();

    StreamlineFrameCoordinator(const StreamlineFrameCoordinator&) = delete;
    StreamlineFrameCoordinator& operator=(const StreamlineFrameCoordinator&) = delete;

    [[nodiscard]] StreamlineFrameResult start() noexcept;
    [[nodiscard]] StreamlineFrameResult start(const StreamlineFrameApi& api) noexcept;
    [[nodiscard]] StreamlineFrameResult applySettings(
        const StreamlineFrameSettings& settings) noexcept;
    [[nodiscard]] StreamlineFrameResult applyReflexSettings(
        const StreamlineReflexSettings& settings) noexcept;
    [[nodiscard]] StreamlineFrameResult readReflexState(
        StreamlineReflexState& state) noexcept;

    [[nodiscard]] StreamlineFrameResult beginFrameToken(
        std::uint32_t frameIndex) noexcept;
    [[nodiscard]] StreamlineFrameResult setConstants(
        const StreamlineCameraConstants& constants) noexcept;
    [[nodiscard]] StreamlineFrameResult tagFrameGenerationResources(
        const StreamlineFrameResources& resources,
        ID3D12GraphicsCommandList* commandList) noexcept;
    [[nodiscard]] StreamlineFrameResult sleepForReflex() noexcept;
    [[nodiscard]] StreamlineFrameResult markReflex(
        StreamlineReflexMarker marker) noexcept;
    [[nodiscard]] StreamlineFrameResult readFrameGenerationState(
        StreamlineFrameGenerationState& state) noexcept;

    [[nodiscard]] StreamlineFrameResult disableFrameGeneration() noexcept;
    void beginResize() noexcept;
    void finishResize() noexcept;
    void finishFrame() noexcept;

    [[nodiscard]] bool frameGenerationActive() const noexcept;
    [[nodiscard]] std::int32_t lastStreamlineResult() const noexcept;

private:
    [[nodiscard]] std::int32_t clearFrameGenerationTags() noexcept;
    struct Implementation;
    Implementation* implementation_ = nullptr;
    std::uint32_t viewportId_ = 0;
};

}
