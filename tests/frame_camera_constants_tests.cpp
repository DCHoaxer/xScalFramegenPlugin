#include "streamline/frame_camera_constants.hpp"

#include "test.hpp"

#include <array>
#include <cmath>

namespace {

using fallout76::dlssFrameGen::SceneCamera;
using fallout76::dlssFrameGen::StreamlineCameraConstants;
using fallout76::dlssFrameGen::makeFrameCameraConstants;

constexpr std::array<float, 16> identity{
    1, 0, 0, 0,
    0, 1, 0, 0,
    0, 0, 1, 0,
    0, 0, 0, 1};

bool close(float actual, float expected) noexcept
{
    return std::abs(actual - expected) < 0.0001f;
}

template <std::size_t Size>
bool close(const std::array<float, Size>& actual, const std::array<float, Size>& expected) noexcept
{
    for (std::size_t index = 0; index < Size; ++index) {
        if (!close(actual[index], expected[index]))
            return false;
    }
    return true;
}

std::array<float, 4> transform(
    const std::array<float, 4>& point,
    const std::array<float, 16>& matrix) noexcept
{
    std::array<float, 4> result{};
    for (std::size_t column = 0; column < 4; ++column) {
        for (std::size_t row = 0; row < 4; ++row)
            result[column] += point[row] * matrix[row * 4 + column];
    }
    return result;
}

SceneCamera perspectiveCamera() noexcept
{
    SceneCamera camera;
    camera.view = identity;
    camera.projection = {
        2, 0, 0, 0,
        0, 3, 0, 0,
        0, 0, 10.0f / 9.0f, 1,
        0, 0, -10.0f / 9.0f, 0};
    camera.viewProjection = camera.projection;
    camera.nearPlane = 1;
    camera.farPlane = 10;
    camera.verticalFov = 2.0f * std::atan(1.0f / 3.0f);
    camera.aspectRatio = 1.5f;
    return camera;
}

}

int runDlssCameraConstantsTests()
{
    int failures = 0;
    SceneCamera camera = perspectiveCamera();
    StreamlineCameraConstants constants;
    NX_CHECK(SUCCEEDED(makeFrameCameraConstants(camera, nullptr, 1000, 500, false, constants)));
    NX_CHECK(constants.reset);
    NX_CHECK(constants.cameraViewToClip.values == camera.projection);
    const std::array<float, 16> inverseProjection{
        0.5f, 0, 0, 0,
        0, 1.0f / 3.0f, 0, 0,
        0, 0, 0, -0.9f,
        0, 0, 1, 1};
    NX_CHECK(close(constants.clipToCameraView.values, inverseProjection));
    NX_CHECK(close(constants.clipToPreviousClip.values, identity));
    NX_CHECK(close(constants.previousClipToClip.values, identity));
    NX_CHECK(close(constants.clipToLensClip.values, identity));
    NX_CHECK(close(constants.cameraNear, camera.nearPlane));
    NX_CHECK(close(constants.cameraFar, camera.farPlane));
    NX_CHECK(close(constants.cameraVerticalFovRadians, camera.verticalFov));
    NX_CHECK(close(constants.cameraAspectRatio, camera.aspectRatio));
    NX_CHECK(!constants.depthInverted);
    NX_CHECK(!constants.orthographicProjection);

    camera.clipJitter = {0.001f, 0.002f};
    NX_CHECK(SUCCEEDED(makeFrameCameraConstants(camera, nullptr, 1000, 500, true, constants)));
    NX_CHECK(close(constants.jitterOffset[0], 0.5f));
    NX_CHECK(close(constants.jitterOffset[1], -0.5f));
    NX_CHECK(SUCCEEDED(makeFrameCameraConstants(camera, nullptr, 500, 250, true, constants)));
    NX_CHECK(close(constants.jitterOffset[0], 0.25f));
    NX_CHECK(close(constants.jitterOffset[1], -0.25f));

    SceneCamera previous = perspectiveCamera();
    previous.position = {1, 2, 3};
    camera.position = {4, 5, 6};
    NX_CHECK(SUCCEEDED(makeFrameCameraConstants(camera, &previous, 1000, 500, false, constants)));
    NX_CHECK(!constants.reset);
    NX_CHECK(constants.cameraPosition == camera.position);
    const std::array<float, 4> currentPoint{2, 3, 8, 1};
    const std::array<float, 4> previousPoint{5, 6, 11, 1};
    const auto currentClip = transform(currentPoint, camera.viewProjection);
    const auto previousClip = transform(previousPoint, previous.viewProjection);
    NX_CHECK(close(transform(currentClip, constants.clipToPreviousClip.values), previousClip));
    NX_CHECK(close(transform(previousClip, constants.previousClipToClip.values), currentClip));
    NX_CHECK(SUCCEEDED(makeFrameCameraConstants(camera, &previous, 1000, 500, true, constants)));
    NX_CHECK(constants.reset);
    NX_CHECK(close(constants.clipToPreviousClip.values, identity));
    NX_CHECK(close(constants.previousClipToClip.values, identity));

    camera.resetHistory = true;
    NX_CHECK(SUCCEEDED(makeFrameCameraConstants(camera, &previous, 1000, 500, false, constants)));
    NX_CHECK(constants.reset);
    NX_CHECK(close(constants.clipToPreviousClip.values, identity));

    camera = perspectiveCamera();
    previous = perspectiveCamera();
    camera.view = {
        0, 0, -1, 0,
        0, 1, 0, 0,
        1, 0, 0, 0,
        0, 0, 0, 1};
    camera.viewProjection = {
        0, 0, -10.0f / 9.0f, -1,
        0, 3, 0, 0,
        2, 0, 0, 0,
        0, 0, -10.0f / 9.0f, 0};
    NX_CHECK(SUCCEEDED(makeFrameCameraConstants(camera, &previous, 1000, 500, false, constants)));
    const std::array<float, 3> right{0, 0, 1};
    const std::array<float, 3> up{0, 1, 0};
    const std::array<float, 3> forward{-1, 0, 0};
    NX_CHECK(close(constants.cameraRight, right));
    NX_CHECK(close(constants.cameraUp, up));
    NX_CHECK(close(constants.cameraForward, forward));
    const std::array<float, 4> worldPoint{-8, 3, 2, 1};
    const auto rotatedClip = transform(worldPoint, camera.viewProjection);
    const auto unrotatedClip = transform(worldPoint, previous.viewProjection);
    NX_CHECK(close(transform(rotatedClip, constants.clipToPreviousClip.values), unrotatedClip));
    NX_CHECK(close(transform(unrotatedClip, constants.previousClipToClip.values), rotatedClip));

    camera = perspectiveCamera();
    camera.depthInverted = true;
    camera.projection[10] = -1.0f / 9.0f;
    camera.projection[14] = 10.0f / 9.0f;
    camera.viewProjection = camera.projection;
    NX_CHECK(SUCCEEDED(makeFrameCameraConstants(camera, nullptr, 1000, 500, true, constants)));
    NX_CHECK(constants.depthInverted);
    NX_CHECK(constants.cameraViewToClip.values == camera.projection);
    const std::array<float, 4> nearPoint{0, 0, 1, 1};
    const std::array<float, 4> farPoint{0, 0, 10, 1};
    const auto nearClip = transform(nearPoint, constants.cameraViewToClip.values);
    const auto farClip = transform(farPoint, constants.cameraViewToClip.values);
    NX_CHECK(close(nearClip[2] / nearClip[3], 1.0f));
    NX_CHECK(close(farClip[2] / farClip[3], 0.0f));
    NX_CHECK(close(transform(nearClip, constants.clipToCameraView.values), nearPoint));
    NX_CHECK(close(transform(farClip, constants.clipToCameraView.values), farPoint));

    camera = perspectiveCamera();
    camera.projection = {};
    NX_CHECK(FAILED(makeFrameCameraConstants(camera, nullptr, 1000, 500, true, constants)));
    camera = perspectiveCamera();
    camera.view = {};
    NX_CHECK(FAILED(makeFrameCameraConstants(camera, nullptr, 1000, 500, true, constants)));
    camera = perspectiveCamera();
    camera.viewProjection = {};
    NX_CHECK(FAILED(makeFrameCameraConstants(camera, &previous, 1000, 500, false, constants)));
    camera = perspectiveCamera();
    previous.viewProjection = {};
    NX_CHECK(FAILED(makeFrameCameraConstants(camera, &previous, 1000, 500, false, constants)));
    NX_CHECK(FAILED(makeFrameCameraConstants(camera, nullptr, 0, 500, true, constants)));
    NX_CHECK(FAILED(makeFrameCameraConstants(camera, nullptr, 1000, 0, true, constants)));
    return failures == 0 ? 0 : 1;
}

