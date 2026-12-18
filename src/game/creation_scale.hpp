#pragma once

#include "config/upscaling_settings.hpp"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <cstdint>

// internal resolution for Quality/Balanced/Performance. Swaps the pointer the
// engine calls its target setup function through; the replacement scales qualifying
// registry entries and writes render size into the width/height globals for the call.
// Renderer::Init and ResizeSwapchain both go through it; a mode change triggers a
// ResizeSwapchain. Swapchain stays native, no code patched.
namespace fallout76::dlssFrameGen::creationScale {

// ratios: Quality 2/3, Balanced 58/100, Performance 1/2.
[[nodiscard]] bool ratio(SuperResolutionMode mode, std::uint32_t& numerator,
    std::uint32_t& denominator) noexcept;
// floor((value * numerator + denominator / 2) / denominator), at least 1.
[[nodiscard]] std::uint32_t scale(std::uint32_t value, std::uint32_t numerator,
    std::uint32_t denominator) noexcept;
// replaces the setup pointer. call after app init wrote it and before Renderer::Init
// uses it (from the D3D11CreateDeviceAndSwapChain hook). first run uses `startupMode`;
// Off, DLAA and Supersample create native size.
HRESULT install(SuperResolutionMode startupMode) noexcept;

// true when the pointer is replaced and the renderer/UI release addresses are known,
// so a mode change rebuilds targets without a restart.
[[nodiscard]] bool canRecreateTargets() noexcept;

// called from the swap chain's Present, render thread. if `mode` needs different
// target sizes, sets the pending-resize fields so Present runs ResizeSwapchain (and
// setup again). does nothing while a request is outstanding.
void requestTargetsForMode(SuperResolutionMode mode, const IDXGISwapChain* gameSwapChain) noexcept;

struct Applied final {
    // Off when the targets were created at native size.
    SuperResolutionMode mode = SuperResolutionMode::off;
    std::uint32_t nativeWidth = 0;
    std::uint32_t nativeHeight = 0;
    std::uint32_t renderWidth = 0;
    std::uint32_t renderHeight = 0;
};
// The mode and dimensions the engine last created its targets with. Returns
// false before the first setup run, and when the replacement was not
// installed or failed.
[[nodiscard]] bool applied(Applied& result) noexcept;
// auto mip bias: while targets are reduced, material samplers the game
// binds (aniso, wrap, mips) become copies with log2(render/native) added to MipLODBias.
// render thread, from Present; applies from the next bind.
void updateTextureMipBias() noexcept;

}
