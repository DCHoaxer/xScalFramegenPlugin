#pragma once

#include <Windows.h>

#include <string_view>

namespace fallout76::dlssFrameGen::diagnostics {

#if defined(FALLOUT76_DLSS_FRAME_GEN_ENABLE_DIAGNOSTICS)
void write(std::wstring_view) noexcept;
void write(std::string_view) noexcept;
void writeFormat(const wchar_t*, ...) noexcept;
void writeError(std::wstring_view, HRESULT) noexcept;
// Logs fatal exceptions and process termination with their stacks.
void installCrashLog() noexcept;
#else
inline void write(std::wstring_view) noexcept {}
inline void write(std::string_view) noexcept {}
inline void writeFormat(const wchar_t*, ...) noexcept {}
inline void writeError(std::wstring_view, HRESULT) noexcept {}
inline void installCrashLog() noexcept {}
#endif

}
