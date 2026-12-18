#pragma once

#include "upscaling/d3d12_interop.hpp"
#include "upscaling/super_resolution_backend.hpp"

#include <Windows.h>

#include <cstdint>
#include <memory>

namespace fallout76::dlssFrameGen {

// Intel XeSS SR via D3D12 libxess.dll (SDK 3.0.2, XeSS-SR 2.0.2); Intel GPUs and others with SM 6.4 + DP4a.
// libxess_dx11.dll is Intel Arc only, so D3D12Interop is used everywhere.
class XessUpscaler final : public SuperResolutionBackend {
public:
    XessUpscaler();
    ~XessUpscaler() override;
    [[nodiscard]] HRESULT initialize(ID3D11Device* device) noexcept override;
    [[nodiscard]] HRESULT optimalRenderSize(std::uint32_t outputWidth, std::uint32_t outputHeight,
        SuperResolutionMode mode, std::uint32_t& renderWidth,
        std::uint32_t& renderHeight) noexcept override;
    [[nodiscard]] HRESULT inputTargets(std::uint32_t renderWidth, std::uint32_t renderHeight,
        SuperResolutionInputTargets& targets) noexcept override;
    [[nodiscard]] HRESULT evaluate(ID3D11DeviceContext* context,
        const SuperResolutionFrame& frame, ID3D11Texture2D** output) noexcept override;
    void shutdown() noexcept override;

private:
    struct Implementation;
    [[nodiscard]] HRESULT initializeContext(const SuperResolutionFrame& frame) noexcept;

    std::unique_ptr<Implementation> implementation_;
    D3D12UpscaleTextures textures_;
    bool initialized_ = false;
};

}
