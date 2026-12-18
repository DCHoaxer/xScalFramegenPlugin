#include "game/scene_camera.hpp"
#include "config/offsets.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <span>

namespace fallout76::dlssFrameGen {
namespace {

namespace layout = offsets::camera;
std::uintptr_t imageBase = 0;
HRESULT readImageBase() noexcept
{
    if (imageBase == 0)
        imageBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    return imageBase != 0 ? S_OK : HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
}

bool readBytes(std::uintptr_t address, void* destination, std::size_t size) noexcept
{
#if defined(_MSC_VER)
    // offset profile points into this process, so copy directly: no kernel call per
    // field, and still reports failure if the camera object is swapped mid-read.
    __try {
        std::memcpy(destination, reinterpret_cast<const void*>(address), size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#else
    SIZE_T bytesRead = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
        destination, size, &bytesRead) && bytesRead == size;
#endif
}

bool allFinite(std::span<const float> values) noexcept
{
    return std::all_of(values.begin(), values.end(), [](float value) {
        return std::isfinite(value);
    });
}

bool isSceneCameraRecord(
    const std::array<std::byte, layout::recordStride>& record,
    std::uintptr_t sceneCamera) noexcept
{
    std::uintptr_t recordCamera = 0;
    std::memcpy(&recordCamera, record.data() + layout::recordCamera, sizeof(recordCamera));
    return recordCamera == sceneCamera &&
        record[layout::recordMatchFlag1] == std::byte{1} &&
        record[layout::recordMatchFlag2] == std::byte{1};
}

}

HRESULT readSceneCamera(SceneCamera& camera) noexcept
{
    const HRESULT imageBaseResult = readImageBase();
    if (FAILED(imageBaseResult))
        return imageBaseResult;

    const offsets::CameraOffsets& addresses = offsets::selected().camera;
    const std::uintptr_t state = imageBase + addresses.temporalAaState;
    std::uintptr_t manager = 0;
    std::uintptr_t sceneCamera = 0;
    std::uintptr_t records = 0;
    std::uint32_t count = 0;
    if (!readBytes(imageBase + addresses.manager, &manager, sizeof(manager)) ||
        manager == 0 ||
        !readBytes(manager + layout::sceneCamera, &sceneCamera, sizeof(sceneCamera)) || sceneCamera == 0) {
        return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
    }

    // same temporal-AA state object; reading through recordCount grabs the jitter fields too.
    std::array<std::byte, layout::recordCount + sizeof(count)> temporalState{};
    if (!readBytes(state, temporalState.data(), temporalState.size()))
        return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
    std::memcpy(&records, temporalState.data() + layout::records, sizeof(records));
    std::memcpy(&count, temporalState.data() + layout::recordCount, sizeof(count));
    if (records == 0 || count == 0)
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);

    // the array moves when a camera registers; reload each frame and keep only a checked index.
    constexpr std::uint32_t noRecordIndex = std::numeric_limits<std::uint32_t>::max();
    thread_local std::uint32_t matchingRecordIndex = noRecordIndex;
    std::array<std::byte, layout::recordStride> record{};
    bool found = false;
    if (matchingRecordIndex < count) {
        const std::uintptr_t address = records +
            static_cast<std::uintptr_t>(matchingRecordIndex) * record.size();
        if (readBytes(address, record.data(), record.size()))
            found = isSceneCameraRecord(record, sceneCamera);
    }
    if (!found)
        matchingRecordIndex = noRecordIndex;
    for (std::uint32_t index = 0; !found && index < count; ++index) {
        if (index == matchingRecordIndex)
            continue;
        const std::uintptr_t address = records + static_cast<std::uintptr_t>(index) * record.size();
        if (!readBytes(address, record.data(), record.size()))
            return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
        if (isSceneCameraRecord(record, sceneCamera)) {
            matchingRecordIndex = index;
            found = true;
            break;
        }
    }
    if (!found)
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);

    SceneCamera snapshot{};
    std::memcpy(snapshot.view.data(), record.data() + layout::view, sizeof(snapshot.view));
    std::memcpy(snapshot.projection.data(), record.data() + layout::projection, sizeof(snapshot.projection));
    std::memcpy(snapshot.viewProjection.data(), record.data() + layout::viewProjection, sizeof(snapshot.viewProjection));
    std::memcpy(snapshot.position.data(), record.data() + layout::position, sizeof(snapshot.position));

    std::array<float, 6> frustum{};
    unsigned char orthographic = 0;
    unsigned char resetHistory = 0;
    std::array<std::byte,
        layout::orthographic - layout::frustum + sizeof(orthographic)> cameraState{};
    if (!readBytes(sceneCamera + layout::frustum, cameraState.data(), cameraState.size()) ||
        !readBytes(imageBase + addresses.resetTemporalHistory, &resetHistory, sizeof(resetHistory))) {
        return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
    }
    std::memcpy(frustum.data(), cameraState.data(), sizeof(frustum));
    std::memcpy(&orthographic,
        cameraState.data() + layout::orthographic - layout::frustum,
        sizeof(orthographic));
    if (temporalState[layout::jitterEnabled] != std::byte{0}) {
        std::memcpy(snapshot.clipJitter.data(),
            temporalState.data() + layout::clipJitter,
            sizeof(snapshot.clipJitter));
    }
    if (!allFinite(frustum) || !allFinite(snapshot.view) ||
        !allFinite(snapshot.projection) || !allFinite(snapshot.viewProjection) ||
        !allFinite(snapshot.position) || !allFinite(snapshot.clipJitter) ||
        frustum[1] <= frustum[0] || frustum[2] <= frustum[3] ||
        frustum[4] <= 0.0f || frustum[5] <= 0.0f || frustum[4] == frustum[5]) {
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    // engine postmultiplies projection by clip translation; the saved viewProjection already excludes it.
    for (std::size_t row = 0; row < 4; ++row) {
        snapshot.projection[row * 4] -= snapshot.projection[row * 4 + 3] * snapshot.clipJitter[0];
        snapshot.projection[row * 4 + 1] -= snapshot.projection[row * 4 + 3] * snapshot.clipJitter[1];
    }
    snapshot.orthographic = orthographic != 0;
    snapshot.resetHistory = resetHistory != 0;
    snapshot.depthInverted = frustum[4] > frustum[5];
    snapshot.nearPlane = std::min(frustum[4], frustum[5]);
    snapshot.farPlane = std::max(frustum[4], frustum[5]);
    snapshot.aspectRatio = (frustum[1] - frustum[0]) / (frustum[2] - frustum[3]);
    if (!snapshot.orthographic)
        snapshot.verticalFov = std::atan(frustum[2]) - std::atan(frustum[3]);
    if (!allFinite(snapshot.projection) || !std::isfinite(snapshot.aspectRatio) ||
        snapshot.aspectRatio <= 0.0f || (!snapshot.orthographic &&
            (!std::isfinite(snapshot.verticalFov) || snapshot.verticalFov <= 0.0f ||
                snapshot.verticalFov >= std::numbers::pi_v<float>))) {
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    camera = snapshot;
    return S_OK;
}

bool cameraDiscontinuity(const SceneCamera& current, const SceneCamera& previous) noexcept
{
    float distanceSquared = 0.0f;
    float dot = 0.0f;
    float currentLength = 0.0f;
    float previousLength = 0.0f;
    for (std::size_t index = 0; index < current.position.size(); ++index) {
        const float delta = current.position[index] - previous.position[index];
        distanceSquared += delta * delta;
        const float currentForward = current.view[index * 4 + 2];
        const float previousForward = previous.view[index * 4 + 2];
        dot += currentForward * previousForward;
        currentLength += currentForward * currentForward;
        previousLength += previousForward * previousForward;
    }
    if (!std::isfinite(distanceSquared) || distanceSquared > 250000.0f ||
        !std::isfinite(currentLength) || !std::isfinite(previousLength) ||
        currentLength < 0.25f || previousLength < 0.25f)
        return true;
    const float direction = dot / std::sqrt(currentLength * previousLength);
    return !std::isfinite(direction) || direction < 0.25f ||
        current.orthographic != previous.orthographic ||
        current.depthInverted != previous.depthInverted;
}

}
