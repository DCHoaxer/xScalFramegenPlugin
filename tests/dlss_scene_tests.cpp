#include "dlss/dlss_scene.hpp"
#include "test.hpp"

#include <limits>

namespace {

using namespace fallout76::dlssFrameGen;
using fallout76::dlssFrameGen::tests::require;
using Microsoft::WRL::ComPtr;

constexpr UINT width = 32;
constexpr UINT height = 24;

ComPtr<ID3D11Texture2D> createTexture(ID3D11Device* device, DXGI_FORMAT format,
    UINT bindFlags, UINT textureWidth = width, UINT textureHeight = height,
    UINT mips = 3, UINT samples = 1)
{
    D3D11_TEXTURE2D_DESC description{};
    description.Width = textureWidth;
    description.Height = textureHeight;
    description.MipLevels = mips;
    description.ArraySize = 1;
    description.Format = format;
    description.SampleDesc.Count = samples;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = bindFlags;
    ComPtr<ID3D11Texture2D> texture;
    require(SUCCEEDED(device->CreateTexture2D(&description, nullptr, &texture)),
        "Creating scene texture");
    return texture;
}

ComPtr<ID3D11ShaderResourceView> createInput(ID3D11Device* device,
    ID3D11Texture2D* texture, DXGI_FORMAT format, UINT mip = 0, bool multisampled = false)
{
    D3D11_SHADER_RESOURCE_VIEW_DESC description{};
    description.Format = format;
    description.ViewDimension = multisampled
        ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
    if (!multisampled) {
        description.Texture2D.MostDetailedMip = mip;
        description.Texture2D.MipLevels = std::numeric_limits<UINT>::max();
    }
    ComPtr<ID3D11ShaderResourceView> view;
    require(SUCCEEDED(device->CreateShaderResourceView(texture, &description, &view)),
        "Creating scene input view");
    return view;
}

ComPtr<ID3D11RenderTargetView> createOutput(ID3D11Device* device,
    ID3D11Texture2D* texture, UINT mip = 0)
{
    D3D11_RENDER_TARGET_VIEW_DESC description{};
    description.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    description.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    description.Texture2D.MipSlice = mip;
    ComPtr<ID3D11RenderTargetView> view;
    require(SUCCEEDED(device->CreateRenderTargetView(texture, &description, &view)),
        "Creating scene output view");
    return view;
}

struct SceneFixture final {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> color;
    ComPtr<ID3D11Texture2D> motion;
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11Texture2D> output;
    ComPtr<ID3D11ShaderResourceView> colorView;
    ComPtr<ID3D11ShaderResourceView> motionView;
    ComPtr<ID3D11ShaderResourceView> depthView;
    ComPtr<ID3D11RenderTargetView> outputView;

    SceneFixture()
    {
        require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)), "Creating WARP device");
        color = createTexture(device.Get(), DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE);
        motion = createTexture(device.Get(), DXGI_FORMAT_R16G16_TYPELESS, D3D11_BIND_SHADER_RESOURCE);
        depth = createTexture(device.Get(), DXGI_FORMAT_R24G8_TYPELESS,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
        output = createTexture(device.Get(), DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_RENDER_TARGET);
        colorView = createInput(device.Get(), color.Get(), DXGI_FORMAT_R11G11B10_FLOAT);
        motionView = createInput(device.Get(), motion.Get(), DXGI_FORMAT_R16G16_FLOAT);
        depthView = createInput(device.Get(), depth.Get(), DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
        outputView = createOutput(device.Get(), output.Get());
        bind();
    }

    void bind()
    {
        D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width),
            static_cast<float>(height), 0.5f, 0.5f};
        context->RSSetViewports(1, &viewport);
        ID3D11ShaderResourceView* inputs[]{colorView.Get(), nullptr, motionView.Get(), depthView.Get()};
        context->PSSetShaderResources(0, 4, inputs);
        ID3D11RenderTargetView* outputs[]{nullptr, outputView.Get()};
        context->OMSetRenderTargets(2, outputs, nullptr);
    }

    void expect(DlssSceneMismatch mismatch, const char* message)
    {
        DlssScene scene;
        require(readDlssScene(context.Get(), width, height, scene) == mismatch, message);
        if (mismatch == DlssSceneMismatch::none) {
            require(scene.color.Get() == colorView.Get() && scene.depth.Get() == depthView.Get() &&
                scene.motion.Get() == motionView.Get() && scene.output.Get() == output.Get(),
                "Scene reader did not retain the selected resources");
        } else {
            require(scene.color == nullptr && scene.depth == nullptr &&
                scene.motion == nullptr && scene.output == nullptr,
                "Scene mismatch returned partial resources");
        }
    }
};

void testSceneInputs()
{
    SceneFixture fixture;
    fixture.expect(DlssSceneMismatch::none,
        "Multi-mip scene with collapsed depth range and no history target was rejected");
    auto typedMotion = createTexture(fixture.device.Get(), DXGI_FORMAT_R16G16_FLOAT,
        D3D11_BIND_SHADER_RESOURCE);
    fixture.motionView = createInput(fixture.device.Get(), typedMotion.Get(), DXGI_FORMAT_R16G16_FLOAT);
    fixture.bind();
    fixture.expect(DlssSceneMismatch::none, "Typed floating-point motion resource was rejected");

    const auto originalColorView = fixture.colorView;
    auto narrowColor = createTexture(fixture.device.Get(), DXGI_FORMAT_R11G11B10_FLOAT,
        D3D11_BIND_SHADER_RESOURCE, width - 1);
    fixture.colorView = createInput(fixture.device.Get(), narrowColor.Get(), DXGI_FORMAT_R11G11B10_FLOAT);
    fixture.bind();
    fixture.expect(DlssSceneMismatch::color, "Incorrect color dimensions were accepted");
    fixture.colorView = createInput(fixture.device.Get(), fixture.color.Get(), DXGI_FORMAT_R11G11B10_FLOAT, 1);
    fixture.bind();
    fixture.expect(DlssSceneMismatch::color, "Color mip 1 was accepted");
    fixture.colorView = originalColorView;

    fixture.motionView = createInput(fixture.device.Get(), fixture.motion.Get(), DXGI_FORMAT_R16G16_UNORM);
    fixture.bind();
    fixture.expect(DlssSceneMismatch::motion, "Normalized integer motion view was accepted");
    auto msaaMotion = createTexture(fixture.device.Get(), DXGI_FORMAT_R16G16_FLOAT,
        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, width, height, 1, 4);
    fixture.motionView = createInput(fixture.device.Get(), msaaMotion.Get(), DXGI_FORMAT_R16G16_FLOAT, 0, true);
    fixture.bind();
    fixture.expect(DlssSceneMismatch::motion, "Multisampled motion was accepted");
    fixture.motionView = createInput(fixture.device.Get(), fixture.motion.Get(), DXGI_FORMAT_R16G16_FLOAT);

    fixture.depthView = nullptr;
    fixture.bind();
    fixture.expect(DlssSceneMismatch::depth, "Missing depth view was accepted");
    fixture.depthView = createInput(fixture.device.Get(), fixture.depth.Get(), DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
    fixture.outputView = createOutput(fixture.device.Get(), fixture.output.Get(), 1);
    fixture.bind();
    fixture.expect(DlssSceneMismatch::output, "Output mip 1 was accepted");
    fixture.outputView = nullptr;
    fixture.bind();
    fixture.expect(DlssSceneMismatch::output, "Missing output was accepted");
    fixture.outputView = createOutput(fixture.device.Get(), fixture.output.Get());
    fixture.bind();
    D3D11_VIEWPORT offset{1.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    fixture.context->RSSetViewports(1, &offset);
    fixture.expect(DlssSceneMismatch::viewport, "Offset viewport was accepted");
    offset.TopLeftX = 0.0f;
    offset.Width -= 1.0f;
    fixture.context->RSSetViewports(1, &offset);
    fixture.expect(DlssSceneMismatch::viewport, "Incorrect viewport dimensions were accepted");
    fixture.context->RSSetViewports(0, nullptr);
    fixture.expect(DlssSceneMismatch::viewport, "Missing viewport was accepted");
    fixture.bind();
    fixture.expect(DlssSceneMismatch::none, "Valid scene after mismatches was rejected");
}

void testCroppedScene()
{
    SceneFixture fixture;
    constexpr UINT renderWidth = 21;
    constexpr UINT renderHeight = 16;
    DlssScene scene;
    require(readDlssScene(fixture.context.Get(), renderWidth, renderHeight, width, height, scene) ==
        DlssSceneMismatch::none, "Cropped scene at output-size viewport was rejected");
    require(scene.renderWidth == renderWidth && scene.renderHeight == renderHeight &&
        scene.outputWidth == width && scene.outputHeight == height,
        "Cropped scene did not retain render and output dimensions");
    D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(renderWidth),
        static_cast<float>(renderHeight), 0.5f, 0.5f};
    fixture.context->RSSetViewports(1, &viewport);
    require(readDlssScene(fixture.context.Get(), renderWidth, renderHeight, width, height, scene) ==
        DlssSceneMismatch::none, "Cropped scene at render-size viewport was rejected");
    viewport.Width = static_cast<float>(width);
    fixture.context->RSSetViewports(1, &viewport);
    require(readDlssScene(fixture.context.Get(), renderWidth, renderHeight, width, height, scene) ==
        DlssSceneMismatch::viewport, "Mixed render/output viewport dimensions were accepted");

    auto smallColor = createTexture(fixture.device.Get(), DXGI_FORMAT_R11G11B10_FLOAT,
        D3D11_BIND_SHADER_RESOURCE, renderWidth - 1);
    fixture.colorView = createInput(fixture.device.Get(), smallColor.Get(), DXGI_FORMAT_R11G11B10_FLOAT);
    fixture.bind();
    require(readDlssScene(fixture.context.Get(), renderWidth, renderHeight, width, height, scene) ==
        DlssSceneMismatch::color, "Color allocation smaller than the render rectangle was accepted");
    fixture.colorView = createInput(fixture.device.Get(), fixture.color.Get(), DXGI_FORMAT_R11G11B10_FLOAT);
    auto smallMotion = createTexture(fixture.device.Get(), DXGI_FORMAT_R16G16_FLOAT,
        D3D11_BIND_SHADER_RESOURCE, width, renderHeight - 1);
    fixture.motionView = createInput(fixture.device.Get(), smallMotion.Get(), DXGI_FORMAT_R16G16_FLOAT);
    fixture.bind();
    require(readDlssScene(fixture.context.Get(), renderWidth, renderHeight, width, height, scene) ==
        DlssSceneMismatch::motion, "Motion allocation smaller than the render rectangle was accepted");
    fixture.motionView = createInput(fixture.device.Get(), fixture.motion.Get(), DXGI_FORMAT_R16G16_FLOAT);
    auto smallDepth = createTexture(fixture.device.Get(), DXGI_FORMAT_R24G8_TYPELESS,
        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL, renderWidth - 1);
    fixture.depthView = createInput(fixture.device.Get(), smallDepth.Get(), DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
    fixture.bind();
    require(readDlssScene(fixture.context.Get(), renderWidth, renderHeight, width, height, scene) ==
        DlssSceneMismatch::depth, "Depth allocation smaller than the render rectangle was accepted");
    fixture.depthView = createInput(fixture.device.Get(), fixture.depth.Get(), DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
    auto oversizedOutput = createTexture(fixture.device.Get(), DXGI_FORMAT_R11G11B10_FLOAT,
        D3D11_BIND_RENDER_TARGET, width + 1);
    fixture.outputView = createOutput(fixture.device.Get(), oversizedOutput.Get());
    fixture.bind();
    require(readDlssScene(fixture.context.Get(), renderWidth, renderHeight, width, height, scene) ==
        DlssSceneMismatch::output, "Output allocation did not require exact display dimensions");
    require(scene.color == nullptr && scene.renderWidth == 0 && scene.outputWidth == 0,
        "Rejected cropped scene retained partial resources or dimensions");
    require(readDlssScene(fixture.context.Get(), renderWidth, renderHeight, 0, height, scene) ==
        DlssSceneMismatch::viewport, "Zero output width was accepted");
}

}

int main()
{
    try {
        testSceneInputs();
        testCroppedScene();
        return 0;
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "DLSS scene test failed: %s\n", exception.what());
        return 1;
    }
}
