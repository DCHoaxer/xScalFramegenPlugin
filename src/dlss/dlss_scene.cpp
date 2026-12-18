#include "dlss/dlss_scene.hpp"

#include <utility>

namespace fallout76::dlssFrameGen {
namespace {

using Microsoft::WRL::ComPtr;

bool matchesTexture(ID3D11Texture2D* texture, UINT width, UINT height,
    DXGI_FORMAT format, DXGI_FORMAT alternateFormat, bool allowLarger = false) noexcept
{
    D3D11_TEXTURE2D_DESC description{};
    texture->GetDesc(&description);
    const bool matchesExtent = allowLarger
        ? description.Width >= width && description.Height >= height
        : description.Width == width && description.Height == height;
    return matchesExtent &&
        description.ArraySize == 1 && description.SampleDesc.Count == 1 &&
        (description.Format == format || description.Format == alternateFormat);
}

bool matchesInput(ID3D11ShaderResourceView* view, UINT width, UINT height,
    DXGI_FORMAT viewFormat, DXGI_FORMAT resourceFormat,
    DXGI_FORMAT alternateResourceFormat) noexcept
{
    if (view == nullptr)
        return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC description{};
    view->GetDesc(&description);
    if (description.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
        description.Format != viewFormat || description.Texture2D.MostDetailedMip != 0)
        return false;
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    return SUCCEEDED(resource.As(&texture)) && matchesTexture(texture.Get(),
        width, height, resourceFormat, alternateResourceFormat, true);
}

}

DlssSceneMismatch readDlssScene(ID3D11DeviceContext* context,
    UINT width, UINT height, DlssScene& scene) noexcept
{
    return readDlssScene(context, width, height, width, height, scene);
}

DlssSceneMismatch readDlssScene(ID3D11DeviceContext* context,
    UINT renderWidth, UINT renderHeight, UINT outputWidth, UINT outputHeight,
    DlssScene& scene) noexcept
{
    scene = {};
    if (context == nullptr || renderWidth == 0 || renderHeight == 0 ||
        outputWidth == 0 || outputHeight == 0)
        return DlssSceneMismatch::viewport;
    UINT count = 1;
    D3D11_VIEWPORT viewport{};
    context->RSGetViewports(&count, &viewport);
    const bool renderViewport = viewport.Width == static_cast<float>(renderWidth) &&
        viewport.Height == static_cast<float>(renderHeight);
    const bool outputViewport = viewport.Width == static_cast<float>(outputWidth) &&
        viewport.Height == static_cast<float>(outputHeight);
    // fullscreen pass may collapse the depth range; compute conversion only uses x/y
    if (count != 1 || viewport.TopLeftX != 0.0f || viewport.TopLeftY != 0.0f ||
        (!renderViewport && !outputViewport))
        return DlssSceneMismatch::viewport;

    DlssScene candidate;
    context->PSGetShaderResources(0, 1, &candidate.color);
    if (!matchesInput(candidate.color.Get(), renderWidth, renderHeight, DXGI_FORMAT_R11G11B10_FLOAT,
        DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT))
        return DlssSceneMismatch::color;
    context->PSGetShaderResources(2, 1, &candidate.motion);
    if (!matchesInput(candidate.motion.Get(), renderWidth, renderHeight, DXGI_FORMAT_R16G16_FLOAT,
        DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT))
        return DlssSceneMismatch::motion;
    context->PSGetShaderResources(3, 1, &candidate.depth);
    if (!matchesInput(candidate.depth.Get(), renderWidth, renderHeight, DXGI_FORMAT_R24_UNORM_X8_TYPELESS,
        DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS))
        return DlssSceneMismatch::depth;

    ID3D11RenderTargetView* targets[2]{};
    context->OMGetRenderTargets(2, targets, nullptr);
    ComPtr<ID3D11RenderTargetView> history;
    history.Attach(targets[0]);
    ComPtr<ID3D11RenderTargetView> output;
    output.Attach(targets[1]);
    if (output == nullptr)
        return DlssSceneMismatch::output;
    D3D11_RENDER_TARGET_VIEW_DESC outputDescription{};
    output->GetDesc(&outputDescription);
    if (outputDescription.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D ||
        outputDescription.Format != DXGI_FORMAT_R11G11B10_FLOAT ||
        outputDescription.Texture2D.MipSlice != 0)
        return DlssSceneMismatch::output;
    ComPtr<ID3D11Resource> resource;
    output->GetResource(&resource);
    if (FAILED(resource.As(&candidate.output)) || !matchesTexture(candidate.output.Get(),
        outputWidth, outputHeight, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT))
        return DlssSceneMismatch::output;
    candidate.renderWidth = renderWidth;
    candidate.renderHeight = renderHeight;
    candidate.outputWidth = outputWidth;
    candidate.outputHeight = outputHeight;
    scene = std::move(candidate);
    return DlssSceneMismatch::none;
}

const char* dlssSceneMismatchName(DlssSceneMismatch mismatch) noexcept
{
    switch (mismatch) {
    case DlssSceneMismatch::none: return "None";
    case DlssSceneMismatch::viewport: return "Viewport";
    case DlssSceneMismatch::color: return "Scene color (t0)";
    case DlssSceneMismatch::motion: return "Motion vectors (t2)";
    case DlssSceneMismatch::depth: return "Depth (t3)";
    case DlssSceneMismatch::output: return "Scene output (RTV 1)";
    }
    return "Unknown";
}

}
