#pragma once

#include "upscaling/super_resolution_backend.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>

namespace fallout76::dlssFrameGen {

// b1 of dlss_inputs.hlsl. With refine set, camera motion is rebuilt from depth and used where within
// tolerancePixels of the game's quantized vector.
struct CameraMotion final {
    // row-major, row-vector (StreamlineCameraConstants layout)
    std::array<float, 16> clipToPreviousClip{};
    std::array<float, 2> clipJitter{};
    float tolerancePixels = 0.0f;
    std::uint32_t refine = 0;
};
static_assert(sizeof(CameraMotion) % 16 == 0);

class DlssTextures final {
public:
    [[nodiscard]] HRESULT prepare(ID3D11Device* device, UINT renderWidth,
        UINT renderHeight, UINT outputWidth, UINT outputHeight) noexcept;
    // caller isolates context state and unbinds conflicts. Inputs may be larger allocations but the
    // top-left render rect must hold the scene. Texels copy 1:1 into `targets` if given, else
    // color()/depth()/motion(). Motion is unchanged unless cameraMotion is given with refine set.
    [[nodiscard]] HRESULT prepareInputs(ID3D11DeviceContext* context,
        ID3D11ShaderResourceView* color, ID3D11ShaderResourceView* depth,
        ID3D11ShaderResourceView* motion,
        const SuperResolutionInputTargets* targets = nullptr,
        const CameraMotion* cameraMotion = nullptr) noexcept;
    // output may be display-sized, the render-size color fallback, or larger than display
    // (Supersample, resolved with Lanczos2 first). Strength above zero sharpens the display-sized
    // image in the final conversion.
    [[nodiscard]] HRESULT convertOutput(ID3D11DeviceContext* context,
        ID3D11Texture2D* output, float sharpenStrength = 0.0f) noexcept;
    [[nodiscard]] ID3D11Texture2D* color() const noexcept;
    [[nodiscard]] ID3D11Texture2D* depth() const noexcept;
    [[nodiscard]] ID3D11Texture2D* motion() const noexcept;
    [[nodiscard]] ID3D11Texture2D* output() const noexcept;
    // display-sized output also has an RTV
    [[nodiscard]] ID3D11ShaderResourceView* outputView() const noexcept;
    [[nodiscard]] ID3D11RenderTargetView* outputTarget() const noexcept;

private:
    struct Texture final {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> resource;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
    };
    [[nodiscard]] static HRESULT createTexture(ID3D11Device* device, DXGI_FORMAT format,
        UINT width, UINT height, Texture& texture, bool renderTarget = false) noexcept;
    void dispatch(ID3D11DeviceContext* context, ID3D11ComputeShader* shader,
        ID3D11Buffer* constants, ID3D11ShaderResourceView* source,
        ID3D11UnorderedAccessView* target) const noexcept;
    [[nodiscard]] bool matchesContext(ID3D11DeviceContext* context) const noexcept;
    [[nodiscard]] bool matchesInput(ID3D11ShaderResourceView* view, std::size_t slot) noexcept;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> inputsShader_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> outputShader_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> resolveShader_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> sharpenShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> conversionDimensions_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cameraMotion_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> resolveDimensions_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> sharpenConstants_;
    std::array<Texture, 4> textures_;
    // display-sized Supersample resolve target, created on first use
    Texture resolved_;
    // last texture passed to convertOutput and its SRV; cleared when prepare() recreates textures
    Texture outputSource_;
    // views matchesInput() last accepted (color, depth, motion, output source); cleared like above
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 4> checkedInputs_;
    UINT renderWidth_ = 0;
    UINT renderHeight_ = 0;
    UINT outputWidth_ = 0;
    UINT outputHeight_ = 0;
};

}
