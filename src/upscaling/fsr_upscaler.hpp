#pragma once

#include "upscaling/d3d12_interop.hpp"
#include "upscaling/super_resolution_backend.hpp"

#include <Windows.h>

#include <cstdint>
#include <memory>

namespace fallout76::dlssFrameGen {

// AMD FSR Upscaling (FFX API 4.1.1) via amd_fidelityfx_upscaler_dx12.dll. RX 7000/9000 get the FSR 4
// model, other GPUs the FSR 3.1.5 analytical one. FFX is D3D12 only, so frames go through D3D12Interop.
class FsrUpscaler final : public SuperResolutionBackend {
public:
    FsrUpscaler();
    ~FsrUpscaler() override;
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
    [[nodiscard]] HRESULT createContext(const SuperResolutionFrame& frame) noexcept;
    void destroyContext() noexcept;

    std::unique_ptr<Implementation> implementation_;
    D3D12UpscaleTextures textures_;
};

}
