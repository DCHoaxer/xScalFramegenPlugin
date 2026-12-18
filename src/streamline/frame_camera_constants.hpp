#pragma once

#include "game/scene_camera.hpp"
#include "streamline/streamline_frame_coordinator.hpp"

namespace fallout76::dlssFrameGen {

[[nodiscard]] HRESULT makeFrameCameraConstants(
    const SceneCamera& current,
    const SceneCamera* previous,
    std::uint32_t renderWidth,
    std::uint32_t renderHeight,
    bool reset,
    StreamlineCameraConstants& constants) noexcept;

}
