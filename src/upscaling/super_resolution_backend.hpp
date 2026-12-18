#pragma once

#include "config/upscaling_settings.hpp"

#include <d3d11.h>

#include <cstdint>
#include <memory>

namespace fallout76::dlssFrameGen {

// one frame of temporal upscaler input from DlssTextures. all three inputs are render size:
// color RGBA16F (or R11G11B10), depth R32F, motion RG16F as screen-space UV displacement.
struct SuperResolutionFrame final {
    ID3D11Texture2D* color = nullptr;
    ID3D11Texture2D* depth = nullptr;
    ID3D11Texture2D* motion = nullptr;
    std::uint32_t renderWidth = 0;
    std::uint32_t renderHeight = 0;
    std::uint32_t outputWidth = 0;
    std::uint32_t outputHeight = 0;
    SuperResolutionMode mode = SuperResolutionMode::dlaa;
    // DLSS convention: input pixels, +x right, +y down.
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    // Multiplies the motion values into input pixels.
    float motionScaleX = 1.0f;
    float motionScaleY = 1.0f;
    bool reset = false;
    bool depthInverted = false;
    unsigned int preset = 0;  // DLSS render preset hint; 0 is the default.
    float nearPlane = 0.0f;
    float farPlane = 0.0f;
    float verticalFov = 0.0f;  // Radians.
    float frameMilliseconds = 0.0f;
};

// Render-size textures a backend owns, with unordered access views, so the
// input conversion writes into them and the backend does not copy the inputs.
struct SuperResolutionInputTargets final {
    ID3D11Texture2D* color = nullptr;
    ID3D11Texture2D* depth = nullptr;
    ID3D11Texture2D* motion = nullptr;
    ID3D11UnorderedAccessView* colorView = nullptr;
    ID3D11UnorderedAccessView* depthView = nullptr;
    ID3D11UnorderedAccessView* motionView = nullptr;
};

// A temporal upscaler running on the game's D3D11 device. The render thread
// owns it. The caller saves and restores the D3D11 context state.
class SuperResolutionBackend {
public:
    virtual ~SuperResolutionBackend() = default;
    [[nodiscard]] virtual HRESULT initialize(ID3D11Device* device) noexcept = 0;
    // Native and Supersample render at the output size; this is only used for
    // Quality, Balanced and Performance.
    [[nodiscard]] virtual HRESULT optimalRenderSize(std::uint32_t outputWidth,
        std::uint32_t outputHeight, SuperResolutionMode mode,
        std::uint32_t& renderWidth, std::uint32_t& renderHeight) noexcept = 0;
    // fills `targets` with textures the converted inputs can be written to directly (S_OK).
    // S_FALSE: backend reads the frame's textures and copies itself.
    [[nodiscard]] virtual HRESULT inputTargets(std::uint32_t renderWidth, std::uint32_t renderHeight,
        SuperResolutionInputTargets& targets) noexcept
    {
        static_cast<void>(renderWidth);
        static_cast<void>(renderHeight);
        targets = {};
        return S_FALSE;
    }
    // On success `output` borrows an RGBA16F texture of the output size until
    // the next evaluate or shutdown.
    [[nodiscard]] virtual HRESULT evaluate(ID3D11DeviceContext* context,
        const SuperResolutionFrame& frame, ID3D11Texture2D** output) noexcept = 0;
    virtual void shutdown() noexcept = 0;
};

[[nodiscard]] std::unique_ptr<SuperResolutionBackend> createSuperResolutionBackend(
    UpscalingProvider provider);

}
