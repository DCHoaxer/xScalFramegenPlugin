#pragma once

#include <Windows.h>

namespace fallout76::dlssFrameGen::d3d11FrameCapture {

enum class State {
    idle,
    requested,
    capturing,
    writing,
    complete,
    failed,
};

// only linked in with FALLOUT76_DLSS_FRAME_GEN_ENABLE_CAPTURE (tests); empty otherwise
#if defined(FALLOUT76_DLSS_FRAME_GEN_ENABLE_CAPTURE)
void request() noexcept;
void beforePresent() noexcept;
void afterPresent() noexcept;

[[nodiscard]] State state() noexcept;
[[nodiscard]] HRESULT result() noexcept;
#else
inline void request() noexcept {}
inline void beforePresent() noexcept {}
inline void afterPresent() noexcept {}

[[nodiscard]] inline State state() noexcept { return State::idle; }
[[nodiscard]] inline HRESULT result() noexcept { return S_OK; }
#endif

}
