#pragma once

#include <Windows.h>

#include <array>

namespace fallout76::dlssFrameGen {

struct SceneCamera final {
    std::array<float, 16> view{};
    std::array<float, 16> projection{};
    std::array<float, 16> viewProjection{};
    std::array<float, 3> position{};
    std::array<float, 2> clipJitter{};
    float nearPlane = 0.0f;
    float farPlane = 0.0f;
    float verticalFov = 0.0f;
    float aspectRatio = 0.0f;
    bool orthographic = false;
    bool depthInverted = false;
    bool resetHistory = false;
};

// Call on the render thread after scene rendering, while camera records are
// no longer being updated. Fullscreen camera state is not a fallback.
[[nodiscard]] HRESULT readSceneCamera(SceneCamera& camera) noexcept;

// Camera cut test shared by the upscaler and Frame Generation history resets:
// a jump over 500 units, a turn past about 75 degrees, or an orthographic or
// depth-direction change. FOV is not compared: aiming animates it every frame,
// and a reset per frame would drop Frame Generation history during the zoom.
[[nodiscard]] bool cameraDiscontinuity(
    const SceneCamera& current, const SceneCamera& previous) noexcept;

}
