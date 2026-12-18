#pragma once

#include "config/upscaling_settings.hpp"
#include "upscaling/d3d12_interop.hpp"

#include <d3d11.h>

#include <memory>
#include <string>

namespace fallout76::dlssFrameGen {

// DLSS 5 neural rendering: nvngx_dlssnr.dll feature 18 on D3D12, run on the DLSS SR output. The DLL
// is user-supplied and goes in Plugins\upscalers\dlss_nr, beside the nvngx.dll bridge; xScal loads
// every DLL directly in Plugins, so keep it out of there. Lifecycle calls go through the bridge
// because the runtime checks its immediate caller.
class NeuralRenderer final {
public:
    struct Frame final {
        ID3D11Texture2D* color = nullptr;
        ID3D11Texture2D* depth = nullptr;
        ID3D11Texture2D* motion = nullptr;
        // color and output size
        UINT width = 0;
        UINT height = 0;
        // depth and motion size (<= color); read from the top-left rect
        UINT guideWidth = 0;
        UINT guideHeight = 0;
        // motion-texture pixels per unit of the stored vector
        float motionScaleX = 1.0f;
        float motionScaleY = 1.0f;
        bool reset = false;
        bool depthInverted = false;
        NeuralRenderingSettings settings;
    };

    // full path of Plugins\upscalers\dlss_nr\nvngx_dlssnr.dll, empty if missing; checked once per
    // process
    [[nodiscard]] static const std::wstring& runtimePath() noexcept;

    NeuralRenderer();
    ~NeuralRenderer();
    NeuralRenderer(const NeuralRenderer&) = delete;
    NeuralRenderer& operator=(const NeuralRenderer&) = delete;

    [[nodiscard]] HRESULT initialize(ID3D11Device* device) noexcept;
    // writes an image of the color's size/format; later D3D11 work on `context` waits for it
    [[nodiscard]] HRESULT evaluate(ID3D11DeviceContext* context, const Frame& frame,
        ID3D11Texture2D** output) noexcept;
    void shutdown() noexcept;

private:
    struct Implementation;
    // views applyGamma made for one source/target pair; textures held so a new one can't reuse the
    // address
    struct GammaViews final {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> source;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> target;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sourceView;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> targetView;
    };
    [[nodiscard]] HRESULT createFeature(ID3D11DeviceContext* context, const Frame& frame,
        DXGI_FORMAT format) noexcept;
    // pow(saturate(source.rgb), exponent) into `target`, alpha kept; `views` rebuilt when the pair
    // changes
    [[nodiscard]] HRESULT applyGamma(ID3D11DeviceContext* context, ID3D11Texture2D* source,
        ID3D11Texture2D* target, UINT width, UINT height, float exponent, GammaViews& views) noexcept;
    void releaseFeature() noexcept;

    std::unique_ptr<Implementation> implementation_;
    D3D12Interop interop_;
    D3D12Interop::SharedTexture color_;
    D3D12Interop::SharedTexture depth_;
    D3D12Interop::SharedTexture motion_;
    D3D12Interop::SharedTexture output_;
    GammaViews encodeViews_;
    GammaViews decodeViews_;
};

}
