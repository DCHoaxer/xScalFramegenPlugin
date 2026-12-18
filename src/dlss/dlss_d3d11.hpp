#pragma once

#include "upscaling/super_resolution_backend.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

namespace fallout76::dlssFrameGen {

// render thread owns this. NGX changes context state, so the caller unbinds conflicts and restores
// full D3D11 state.
class DlssD3D11 final : public SuperResolutionBackend {
public:
    DlssD3D11() = default;
    ~DlssD3D11() override;
    DlssD3D11(const DlssD3D11&) = delete;
    DlssD3D11& operator=(const DlssD3D11&) = delete;

    [[nodiscard]] HRESULT initialize(ID3D11Device* device) noexcept override;
    // query after init; apply these dimensions to scene rendering before evaluating
    [[nodiscard]] HRESULT optimalRenderSize(std::uint32_t outputWidth,
        std::uint32_t outputHeight, SuperResolutionMode mode,
        std::uint32_t& renderWidth, std::uint32_t& renderHeight) noexcept override;
    // jitter and motion scales in input pixels. Color is pre-TAA HDR; depth and motion cover the
    // same render-size rect. Output borrows our RGBA16F texture until recreation/shutdown. DLAA
    // needs equal extents, SR smaller inputs, Supersample native inputs with a larger output the
    // caller resolves to display size.
    [[nodiscard]] HRESULT evaluate(ID3D11DeviceContext* context,
        const SuperResolutionFrame& inputs, ID3D11Texture2D** output) noexcept override;
    void shutdown() noexcept override;

private:
    [[nodiscard]] HRESULT initializeNgx(ID3D11Device* device) noexcept;
    void releaseFeature() noexcept;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output_;
    // inputs evaluate() last validated, and the render size they were validated for
    Microsoft::WRL::ComPtr<ID3D11Texture2D> checkedColor_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> checkedDepth_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> checkedMotion_;
    std::uint32_t checkedWidth_ = 0;
    std::uint32_t checkedHeight_ = 0;
    NVSDK_NGX_Parameter* parameters_ = nullptr;
    NVSDK_NGX_Parameter* optimalParameters_ = nullptr;
    NVSDK_NGX_Handle* feature_ = nullptr;
    std::wstring runtimeDirectory_;
    std::wstring dataDirectory_;
    std::uint32_t renderWidth_ = 0;
    std::uint32_t renderHeight_ = 0;
    std::uint32_t outputWidth_ = 0;
    std::uint32_t outputHeight_ = 0;
    SuperResolutionMode mode_ = SuperResolutionMode::off;
    unsigned int preset_ = 0;
    bool depthInverted_ = false;
    bool initialized_ = false;
    bool resetPending_ = true;
};

}
