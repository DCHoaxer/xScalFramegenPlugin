#include "streamline/frame_camera_constants.hpp"

#include <DirectXMath.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fallout76::dlssFrameGen {
namespace {

DirectX::XMMATRIX loadMatrix(const std::array<float, 16>& values) noexcept
{
    DirectX::XMFLOAT4X4 matrix;
    std::memcpy(&matrix, values.data(), sizeof(matrix));
    return DirectX::XMLoadFloat4x4(&matrix);
}

StreamlineMatrix storeMatrix(const DirectX::XMMATRIX& matrix) noexcept
{
    DirectX::XMFLOAT4X4 stored;
    DirectX::XMStoreFloat4x4(&stored, matrix);
    StreamlineMatrix result;
    std::memcpy(result.values.data(), &stored, sizeof(stored));
    return result;
}

bool finite(const StreamlineMatrix& matrix) noexcept
{
    return std::all_of(matrix.values.begin(), matrix.values.end(),
        [](float value) { return std::isfinite(value); });
}

}

HRESULT makeFrameCameraConstants(
    const SceneCamera& current,
    const SceneCamera* previous,
    std::uint32_t renderWidth,
    std::uint32_t renderHeight,
    bool reset,
    StreamlineCameraConstants& constants) noexcept
{
    if (renderWidth == 0 || renderHeight == 0)
        return E_INVALIDARG;
    constants = {};
    const DirectX::XMMATRIX projection = loadMatrix(current.projection);
    const DirectX::XMMATRIX viewProjection = loadMatrix(current.viewProjection);
    const StreamlineMatrix inverseView = storeMatrix(
        DirectX::XMMatrixInverse(nullptr, loadMatrix(current.view)));
    constants.cameraViewToClip.values = current.projection;
    constants.clipToCameraView = storeMatrix(DirectX::XMMatrixInverse(nullptr, projection));
    constants.clipToLensClip = storeMatrix(DirectX::XMMatrixIdentity());
    constants.clipToPreviousClip = constants.clipToLensClip;
    constants.previousClipToClip = constants.clipToLensClip;
    constants.reset = reset || current.resetHistory || previous == nullptr;
    if (!constants.reset) {
        // camera pos is stored apart from the rotation-only view matrix; shift origins before the old VP
        const DirectX::XMMATRIX originDelta = DirectX::XMMatrixTranslation(
            current.position[0] - previous->position[0],
            current.position[1] - previous->position[1],
            current.position[2] - previous->position[2]);
        const DirectX::XMMATRIX toPrevious =
            DirectX::XMMatrixInverse(nullptr, viewProjection) * originDelta *
            loadMatrix(previous->viewProjection);
        constants.clipToPreviousClip = storeMatrix(toPrevious);
        constants.previousClipToClip = storeMatrix(
            DirectX::XMMatrixInverse(nullptr, toPrevious));
    }
    if (!finite(constants.cameraViewToClip) || !finite(constants.clipToCameraView) ||
        !finite(constants.clipToPreviousClip) || !finite(constants.previousClipToClip) ||
        !finite(inverseView)) {
        return E_INVALIDARG;
    }
    constants.jitterOffset = {
        current.clipJitter[0] * static_cast<float>(renderWidth) * 0.5f,
        -current.clipJitter[1] * static_cast<float>(renderHeight) * 0.5f};
    constants.motionVectorScale = {1.0f, 1.0f};
    constants.cameraMotionIncluded = true;
    constants.cameraPosition = current.position;
    constants.cameraRight = {
        inverseView.values[0], inverseView.values[1], inverseView.values[2]};
    constants.cameraUp = {
        inverseView.values[4], inverseView.values[5], inverseView.values[6]};
    constants.cameraForward = {
        inverseView.values[8], inverseView.values[9], inverseView.values[10]};
    constants.cameraNear = current.nearPlane;
    constants.cameraFar = current.farPlane;
    constants.cameraVerticalFovRadians = current.verticalFov;
    constants.cameraAspectRatio = current.aspectRatio;
    constants.depthInverted = current.depthInverted;
    constants.orthographicProjection = current.orthographic;
    return S_OK;
}

}
