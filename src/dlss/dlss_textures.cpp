#include "dlss/dlss_textures.hpp"

#include "dlss_inputs_shader.hpp"
#include "dlss_output_shader.hpp"
#include "dlss_resolve_shader.hpp"
#include "dlss_sharpen_shader.hpp"

#include <cmath>
#include <utility>

namespace fallout76::dlssFrameGen {

HRESULT DlssTextures::createTexture(ID3D11Device* device, DXGI_FORMAT format,
    UINT width, UINT height, Texture& texture, bool renderTarget) noexcept
{
    UINT support = 0;
    HRESULT result = device->CheckFormatSupport(format, &support);
    if (FAILED(result))
        return result;
    constexpr UINT required = D3D11_FORMAT_SUPPORT_TEXTURE2D |
        D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
    if ((support & required) != required)
        return DXGI_ERROR_UNSUPPORTED;
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 typedSupport{format, 0};
    result = device->CheckFeatureSupport(
        D3D11_FEATURE_FORMAT_SUPPORT2, &typedSupport, sizeof(typedSupport));
    if (FAILED(result))
        return result;
    if ((typedSupport.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0)
        return DXGI_ERROR_UNSUPPORTED;
    D3D11_TEXTURE2D_DESC description{};
    description.Width = width;
    description.Height = height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = format;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS |
        (renderTarget ? D3D11_BIND_RENDER_TARGET : 0U);
    Texture created;
    result = device->CreateTexture2D(&description, nullptr, &created.resource);
    if (FAILED(result))
        return result;
    result = device->CreateShaderResourceView(created.resource.Get(), nullptr, &created.srv);
    if (FAILED(result))
        return result;
    result = device->CreateUnorderedAccessView(created.resource.Get(), nullptr, &created.uav);
    if (FAILED(result))
        return result;
    if (renderTarget) {
        result = device->CreateRenderTargetView(created.resource.Get(), nullptr, &created.rtv);
        if (FAILED(result))
            return result;
    }
    texture = std::move(created);
    return S_OK;
}

HRESULT DlssTextures::prepare(ID3D11Device* device, UINT renderWidth,
    UINT renderHeight, UINT outputWidth, UINT outputHeight) noexcept
{
    if (device == nullptr || renderWidth == 0 || renderHeight == 0 ||
        outputWidth == 0 || outputHeight == 0 || renderWidth > outputWidth ||
        renderHeight > outputHeight ||
        outputWidth > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        outputHeight > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return E_INVALIDARG;
    if (device_.Get() == device && renderWidth_ == renderWidth && renderHeight_ == renderHeight &&
        outputWidth_ == outputWidth && outputHeight_ == outputHeight)
        return S_OK;

    // shaders depend only on the device, reused on resize
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> inputsShader;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> outputShader;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> resolveShader;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> sharpenShader;
    HRESULT result = S_OK;
    if (device_.Get() == device && inputsShader_ != nullptr) {
        inputsShader = inputsShader_;
        outputShader = outputShader_;
        resolveShader = resolveShader_;
        sharpenShader = sharpenShader_;
    } else {
        result = device->CreateComputeShader(dlssInputsShaderBytecode,
            sizeof(dlssInputsShaderBytecode), nullptr, &inputsShader);
        if (FAILED(result))
            return result;
        result = device->CreateComputeShader(dlssOutputShaderBytecode,
            sizeof(dlssOutputShaderBytecode), nullptr, &outputShader);
        if (FAILED(result))
            return result;
        result = device->CreateComputeShader(dlssResolveShaderBytecode,
            sizeof(dlssResolveShaderBytecode), nullptr, &resolveShader);
        if (FAILED(result))
            return result;
        result = device->CreateComputeShader(dlssSharpenShaderBytecode,
            sizeof(dlssSharpenShaderBytecode), nullptr, &sharpenShader);
        if (FAILED(result))
            return result;
    }

    const std::array<UINT, 4> dimensions{
        renderWidth, renderHeight, outputWidth, outputHeight};
    D3D11_BUFFER_DESC bufferDescription{};
    bufferDescription.ByteWidth = sizeof(dimensions);
    bufferDescription.Usage = D3D11_USAGE_IMMUTABLE;
    bufferDescription.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA bufferData{};
    bufferData.pSysMem = dimensions.data();
    Microsoft::WRL::ComPtr<ID3D11Buffer> conversionDimensions;
    result = device->CreateBuffer(
        &bufferDescription, &bufferData, &conversionDimensions);
    if (FAILED(result))
        return result;
    // resolve source size and sharpen strength change per frame
    bufferDescription.Usage = D3D11_USAGE_DEFAULT;
    Microsoft::WRL::ComPtr<ID3D11Buffer> resolveDimensions;
    result = device->CreateBuffer(&bufferDescription, nullptr, &resolveDimensions);
    if (FAILED(result))
        return result;
    Microsoft::WRL::ComPtr<ID3D11Buffer> sharpenConstants;
    result = device->CreateBuffer(&bufferDescription, nullptr, &sharpenConstants);
    if (FAILED(result))
        return result;
    bufferDescription.ByteWidth = sizeof(CameraMotion);
    Microsoft::WRL::ComPtr<ID3D11Buffer> cameraMotion;
    result = device->CreateBuffer(&bufferDescription, nullptr, &cameraMotion);
    if (FAILED(result))
        return result;

    constexpr std::array formats{DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT,
        DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT};
    std::array<Texture, 4> textures;
    for (std::size_t index = 0; index < textures.size(); ++index) {
        result = createTexture(device, formats[index],
            index == 3 ? outputWidth : renderWidth,
            index == 3 ? outputHeight : renderHeight, textures[index], index == 3);
        if (FAILED(result))
            return result;
    }
    device_ = device;
    inputsShader_ = std::move(inputsShader);
    outputShader_ = std::move(outputShader);
    resolveShader_ = std::move(resolveShader);
    sharpenShader_ = std::move(sharpenShader);
    conversionDimensions_ = std::move(conversionDimensions);
    cameraMotion_ = std::move(cameraMotion);
    resolveDimensions_ = std::move(resolveDimensions);
    sharpenConstants_ = std::move(sharpenConstants);
    textures_ = std::move(textures);
    resolved_ = {};
    outputSource_ = {};
    checkedInputs_ = {};
    renderWidth_ = renderWidth;
    renderHeight_ = renderHeight;
    outputWidth_ = outputWidth;
    outputHeight_ = outputHeight;
    return S_OK;
}

bool DlssTextures::matchesContext(ID3D11DeviceContext* context) const noexcept
{
    if (context == nullptr || device_ == nullptr)
        return false;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    return device.Get() == device_.Get();
}

bool DlssTextures::matchesInput(ID3D11ShaderResourceView* view, std::size_t slot) noexcept
{
    if (view == nullptr)
        return false;
    // view desc and texture never change; holding the view stops its address being reused
    if (checkedInputs_[slot].Get() == view)
        return true;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    view->GetDevice(&device);
    if (device.Get() != device_.Get())
        return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC viewDescription{};
    view->GetDesc(&viewDescription);
    if (viewDescription.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
        viewDescription.Texture2D.MostDetailedMip != 0)
        return false;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(resource.As(&texture)))
        return false;
    D3D11_TEXTURE2D_DESC description{};
    texture->GetDesc(&description);
    if (description.Width < renderWidth_ || description.Height < renderHeight_ ||
        description.ArraySize != 1 || description.SampleDesc.Count != 1)
        return false;
    checkedInputs_[slot] = view;
    return true;
}

HRESULT DlssTextures::prepareInputs(ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* colorView, ID3D11ShaderResourceView* depthView,
    ID3D11ShaderResourceView* motionView,
    const SuperResolutionInputTargets* targets, const CameraMotion* cameraMotion) noexcept
{
    if (!matchesContext(context) || !matchesInput(colorView, 0) ||
        !matchesInput(depthView, 1) || !matchesInput(motionView, 2))
        return E_INVALIDARG;
    ID3D11ShaderResourceView* inputs[]{colorView, depthView, motionView};
    ID3D11UnorderedAccessView* outputs[]{textures_[0].uav.Get(),
        textures_[1].uav.Get(), textures_[2].uav.Get()};
    if (targets != nullptr) {
        outputs[0] = targets->colorView;
        outputs[1] = targets->depthView;
        outputs[2] = targets->motionView;
    }
    const CameraMotion motionConstants = cameraMotion != nullptr ? *cameraMotion : CameraMotion{};
    context->UpdateSubresource(cameraMotion_.Get(), 0, nullptr, &motionConstants, 0, 0);
    context->CSSetShader(inputsShader_.Get(), nullptr, 0);
    ID3D11Buffer* constants[]{conversionDimensions_.Get(), cameraMotion_.Get()};
    context->CSSetConstantBuffers(0, 2, constants);
    context->CSSetShaderResources(0, 3, inputs);
    context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
    context->Dispatch((renderWidth_ + 7) / 8, (renderHeight_ + 7) / 8, 1);
    ID3D11ShaderResourceView* emptyInputs[3]{};
    ID3D11UnorderedAccessView* emptyOutputs[3]{};
    context->CSSetShaderResources(0, 3, emptyInputs);
    context->CSSetUnorderedAccessViews(0, 3, emptyOutputs, nullptr);
    ID3D11Buffer* emptyConstants[2]{};
    context->CSSetConstantBuffers(0, 2, emptyConstants);
    context->CSSetShader(nullptr, nullptr, 0);
    return S_OK;
}

void DlssTextures::dispatch(ID3D11DeviceContext* context, ID3D11ComputeShader* shader,
    ID3D11Buffer* constants, ID3D11ShaderResourceView* source,
    ID3D11UnorderedAccessView* target) const noexcept
{
    context->CSSetShader(shader, nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &constants);
    context->CSSetShaderResources(0, 1, &source);
    context->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
    context->Dispatch((outputWidth_ + 7) / 8, (outputHeight_ + 7) / 8, 1);
    source = nullptr;
    target = nullptr;
    constants = nullptr;
    context->CSSetShaderResources(0, 1, &source);
    context->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
    context->CSSetConstantBuffers(0, 1, &constants);
    context->CSSetShader(nullptr, nullptr, 0);
}

HRESULT DlssTextures::convertOutput(ID3D11DeviceContext* context,
    ID3D11Texture2D* outputTexture, float sharpenStrength) noexcept
{
    if (!matchesContext(context) || outputTexture == nullptr ||
        !std::isfinite(sharpenStrength) || sharpenStrength < 0.0f)
        return E_INVALIDARG;
    D3D11_TEXTURE2D_DESC description{};
    outputTexture->GetDesc(&description);
    const bool displaySize = description.Width == outputWidth_ && description.Height == outputHeight_;
    const bool renderColor = outputTexture == textures_[0].resource.Get() &&
        description.Width == renderWidth_ && description.Height == renderHeight_;
    const bool enlarged = description.Width > outputWidth_ && description.Height > outputHeight_;
    if (description.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        (!displaySize && !renderColor && !enlarged))
        return E_INVALIDARG;
    HRESULT result = S_OK;
    // backend returns the same output texture every frame, so make the view once; hold the texture
    // so a new one can't reuse the address
    if (outputSource_.resource.Get() != outputTexture) {
        Texture created;
        result = device_->CreateShaderResourceView(outputTexture, nullptr, &created.srv);
        if (FAILED(result))
            return result;
        if (!matchesInput(created.srv.Get(), 3))
            return E_INVALIDARG;
        created.resource = outputTexture;
        outputSource_ = std::move(created);
    }
    ID3D11ShaderResourceView* source = outputSource_.srv.Get();
    if (enlarged) {
        // resolve into R11G11B10, so negative Lanczos2 lobes clamp to zero before
        // sharpening
        if (resolved_.resource == nullptr) {
            result = createTexture(device_.Get(), DXGI_FORMAT_R11G11B10_FLOAT,
                outputWidth_, outputHeight_, resolved_);
            if (FAILED(result))
                return result;
        }
        const std::array<UINT, 4> dimensions{
            description.Width, description.Height, outputWidth_, outputHeight_};
        context->UpdateSubresource(resolveDimensions_.Get(), 0, nullptr, dimensions.data(), 0, 0);
        dispatch(context, resolveShader_.Get(), resolveDimensions_.Get(), source,
            resolved_.uav.Get());
        source = resolved_.srv.Get();
    }
    // render-size fallback is a plain resample, not DLSS output, converted without sharpening
    if (sharpenStrength > 0.0f && !renderColor) {
        const std::array<float, 4> constants{sharpenStrength, 0.0f, 0.0f, 0.0f};
        context->UpdateSubresource(sharpenConstants_.Get(), 0, nullptr, constants.data(), 0, 0);
        dispatch(context, sharpenShader_.Get(), sharpenConstants_.Get(), source,
            textures_[3].uav.Get());
    } else {
        dispatch(context, outputShader_.Get(), conversionDimensions_.Get(), source,
            textures_[3].uav.Get());
    }
    return S_OK;
}

ID3D11Texture2D* DlssTextures::color() const noexcept { return textures_[0].resource.Get(); }
ID3D11Texture2D* DlssTextures::depth() const noexcept { return textures_[1].resource.Get(); }
ID3D11Texture2D* DlssTextures::motion() const noexcept { return textures_[2].resource.Get(); }
ID3D11Texture2D* DlssTextures::output() const noexcept { return textures_[3].resource.Get(); }
ID3D11ShaderResourceView* DlssTextures::outputView() const noexcept { return textures_[3].srv.Get(); }
ID3D11RenderTargetView* DlssTextures::outputTarget() const noexcept { return textures_[3].rtv.Get(); }

}
