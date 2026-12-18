#pragma once

#include <d3d12.h>

namespace fallout76::dlssFrameGen {

// d3d12 copies for a direct FG frame, recorded by the game thread and submitted by the worker at job
// start. If the game thread submitted them, the queue Wait on the d3d11 copy would land between
// outputs the worker is still presenting for the previous frame. commandList is null when recording
// failed and only the ingress release remains.
struct StagedCopy final {
    ID3D12Fence* readyFence = nullptr;
    UINT64 readyValue = 0;
    ID3D12CommandList* commandList = nullptr;
    ID3D12Fence* releaseFence = nullptr;
    UINT64 releaseValue = 0;

    [[nodiscard]] bool recorded() const noexcept { return releaseFence != nullptr; }
};

}
