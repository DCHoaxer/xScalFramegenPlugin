#include "dlss/dlss_textures.hpp"
#include "test.hpp"

#include <DirectXPackedVector.h>

#include <array>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace {

using namespace fallout76::dlssFrameGen;
using fallout76::dlssFrameGen::tests::require;
using Microsoft::WRL::ComPtr;

struct Input final {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> view;
};

Input createInput(ID3D11Device* device, UINT width, UINT height,
    DXGI_FORMAT format, const void* pixels, UINT pixelBytes)
{
    D3D11_TEXTURE2D_DESC description{};
    description.Width = width;
    description.Height = height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = format;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_IMMUTABLE;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{pixels, width * pixelBytes, 0};
    Input input;
    require(SUCCEEDED(device->CreateTexture2D(&description, &data, &input.texture)),
        "Creating input texture");
    require(SUCCEEDED(device->CreateShaderResourceView(input.texture.Get(), nullptr, &input.view)),
        "Creating input texture view");
    return input;
}

std::vector<std::byte> readTexture(ID3D11Device* device, ID3D11DeviceContext* context,
    ID3D11Texture2D* texture, UINT pixelBytes)
{
    D3D11_TEXTURE2D_DESC description{};
    texture->GetDesc(&description);
    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    description.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    require(SUCCEEDED(device->CreateTexture2D(&description, nullptr, &staging)),
        "Creating readback texture");
    context->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    require(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)),
        "Mapping readback texture");
    const UINT rowBytes = description.Width * pixelBytes;
    std::vector<std::byte> pixels(static_cast<std::size_t>(rowBytes) * description.Height);
    for (UINT row = 0; row < description.Height; ++row)
        std::memcpy(pixels.data() + static_cast<std::size_t>(row) * rowBytes,
            static_cast<const std::byte*>(mapped.pData) + static_cast<std::size_t>(row) * mapped.RowPitch,
            rowBytes);
    context->Unmap(staging.Get(), 0);
    return pixels;
}

float halfAt(const std::vector<std::byte>& pixels, std::size_t index)
{
    DirectX::PackedVector::HALF value;
    std::memcpy(&value, pixels.data() + index * sizeof(value), sizeof(value));
    return DirectX::PackedVector::XMConvertHalfToFloat(value);
}

void testConversion()
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)), "Creating WARP device");
    DlssTextures textures;
    require(FAILED(textures.prepare(device.Get(), 0, 3, 3, 3)), "Zero width was accepted");
    constexpr UINT width = 13;
    constexpr UINT height = 9;
    require(SUCCEEDED(textures.prepare(device.Get(), width, height, width, height)), "Preparing DLSS textures");
    ID3D11Texture2D* originalColor = textures.color();
    require(SUCCEEDED(textures.prepare(device.Get(), width, height, width, height)) &&
        textures.color() == originalColor, "Same-size preparation recreated textures");

    std::vector<std::array<float, 4>> colors(width * height);
    std::vector<float> depths(width * height);
    std::vector<std::array<float, 2>> motions(width * height);
    for (UINT index = 0; index < width * height; ++index) {
        colors[index] = {static_cast<float>(index % 4) * 0.5f,
            2.0f, 0.25f, 1.0f};
        depths[index] = static_cast<float>(index) / 128.0f;
        motions[index] = {-0.5f, static_cast<float>(index % 8) * 0.125f};
    }
    colors[0][0] = -0.5f;
    colors[1][0] = std::numeric_limits<float>::infinity();
    colors[2][0] = std::numeric_limits<float>::quiet_NaN();
    const Input color = createInput(device.Get(), width, height,
        DXGI_FORMAT_R32G32B32A32_FLOAT, colors.data(), sizeof(colors[0]));
    const Input depth = createInput(device.Get(), width, height,
        DXGI_FORMAT_R32_FLOAT, depths.data(), sizeof(depths[0]));
    const Input motion = createInput(device.Get(), width, height,
        DXGI_FORMAT_R32G32_FLOAT, motions.data(), sizeof(motions[0]));
    require(SUCCEEDED(textures.prepareInputs(context.Get(), color.view.Get(),
        depth.view.Get(), motion.view.Get())), "Converting DLSS inputs");
    const auto convertedColors = readTexture(device.Get(), context.Get(), textures.color(), 8);
    const auto convertedDepths = readTexture(device.Get(), context.Get(), textures.depth(), 4);
    const auto convertedMotions = readTexture(device.Get(), context.Get(), textures.motion(), 4);
    for (UINT index = 0; index < width * height; ++index) {
        for (UINT channel = 0; channel < 4; ++channel) {
            const float converted = halfAt(convertedColors, index * 4 + channel);
            require(std::isnan(colors[index][channel]) ? std::isnan(converted)
                : converted == colors[index][channel],
                "Color conversion changed a texel");
        }
        float convertedDepth;
        std::memcpy(&convertedDepth, convertedDepths.data() + index * sizeof(float), sizeof(float));
        require(convertedDepth == depths[index], "Depth conversion changed a texel");
        for (UINT channel = 0; channel < 2; ++channel)
            require(halfAt(convertedMotions, index * 2 + channel) == motions[index][channel],
                "Motion conversion changed a texel");
    }
    require(SUCCEEDED(textures.convertOutput(context.Get(), textures.color())),
        "Converting DLSS output");
    const auto convertedOutput = readTexture(device.Get(), context.Get(), textures.output(), 4);
    for (UINT index = 0; index < width * height; ++index) {
        DirectX::PackedVector::XMFLOAT3PK packed;
        std::memcpy(&packed, convertedOutput.data() + index * sizeof(packed), sizeof(packed));
        DirectX::XMFLOAT3 decoded;
        DirectX::XMStoreFloat3(&decoded, DirectX::PackedVector::XMLoadFloat3PK(&packed));
        const auto expected = [](float value) {
            return std::isnan(value) ? 0.0f : std::clamp(value, 0.0f, 1.0f);
        };
        require(decoded.x == expected(colors[index][0]) && decoded.y == expected(colors[index][1]) &&
            decoded.z == expected(colors[index][2]), "Output conversion did not match native TAA saturation");
    }
    ComPtr<ID3D11ShaderResourceView> boundInput;
    ComPtr<ID3D11UnorderedAccessView> boundOutput;
    context->CSGetShaderResources(0, 1, &boundInput);
    context->CSGetUnorderedAccessViews(0, 1, &boundOutput);
    require(boundInput == nullptr && boundOutput == nullptr,
        "Conversion left a shader resource or unordered access view bound");
    require(FAILED(textures.convertOutput(context.Get(), color.texture.Get())),
        "Output conversion accepted an unsupported format");
    require(SUCCEEDED(textures.prepare(device.Get(), width + 1, height, width + 1, height)),
        "Resizing DLSS textures");
    require(FAILED(textures.prepareInputs(context.Get(), color.view.Get(),
        depth.view.Get(), motion.view.Get())), "Mismatched input extents were accepted");
}

void testRenderRectangle()
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)), "Creating WARP device");
    constexpr UINT renderWidth = 9;
    constexpr UINT renderHeight = 5;
    constexpr UINT outputWidth = 13;
    constexpr UINT outputHeight = 9;
    constexpr UINT allocationWidth = 16;
    constexpr UINT allocationHeight = 12;
    DlssTextures textures;
    require(SUCCEEDED(textures.prepare(device.Get(), renderWidth, renderHeight,
        outputWidth, outputHeight)), "Preparing unequal render and output extents");
    D3D11_TEXTURE2D_DESC description{};
    textures.color()->GetDesc(&description);
    require(description.Width == renderWidth && description.Height == renderHeight,
        "Color allocation did not use the render extent");
    textures.output()->GetDesc(&description);
    require(description.Width == outputWidth && description.Height == outputHeight,
        "Conversion output did not use the display extent");
    std::vector<std::array<float, 4>> colors(allocationWidth * allocationHeight);
    std::vector<float> depths(allocationWidth * allocationHeight);
    std::vector<std::array<float, 2>> motions(allocationWidth * allocationHeight);
    for (UINT y = 0; y < allocationHeight; ++y) {
        for (UINT x = 0; x < allocationWidth; ++x) {
            const UINT index = y * allocationWidth + x;
            colors[index] = {static_cast<float>(x) / 32.0f,
                static_cast<float>(y) / 32.0f, 0.25f, 1.0f};
            depths[index] = static_cast<float>(index) / 256.0f;
            motions[index] = {-static_cast<float>(x) / 32.0f,
                static_cast<float>(y) / 32.0f};
        }
    }
    const Input color = createInput(device.Get(), allocationWidth, allocationHeight,
        DXGI_FORMAT_R32G32B32A32_FLOAT, colors.data(), sizeof(colors[0]));
    const Input depth = createInput(device.Get(), allocationWidth, allocationHeight,
        DXGI_FORMAT_R32_FLOAT, depths.data(), sizeof(depths[0]));
    const Input motion = createInput(device.Get(), allocationWidth, allocationHeight,
        DXGI_FORMAT_R32G32_FLOAT, motions.data(), sizeof(motions[0]));
    require(SUCCEEDED(textures.prepareInputs(context.Get(), color.view.Get(),
        depth.view.Get(), motion.view.Get())), "Copying active render rectangle");
    const auto actualColor = readTexture(device.Get(), context.Get(), textures.color(), 8);
    const auto actualDepth = readTexture(device.Get(), context.Get(), textures.depth(), 4);
    const auto actualMotion = readTexture(device.Get(), context.Get(), textures.motion(), 4);
    for (UINT y = 0; y < renderHeight; ++y) {
        for (UINT x = 0; x < renderWidth; ++x) {
            const UINT inputIndex = y * allocationWidth + x;
            const UINT outputIndex = y * renderWidth + x;
            for (UINT channel = 0; channel < 4; ++channel)
                require(halfAt(actualColor, outputIndex * 4 + channel) == colors[inputIndex][channel],
                    "Color rectangle was resampled instead of copied");
            float copiedDepth;
            std::memcpy(&copiedDepth, actualDepth.data() + outputIndex * sizeof(float), sizeof(float));
            require(copiedDepth == depths[inputIndex], "Depth rectangle was resampled instead of copied");
            for (UINT channel = 0; channel < 2; ++channel)
                require(halfAt(actualMotion, outputIndex * 2 + channel) == motions[inputIndex][channel],
                    "Motion rectangle was resampled instead of copied");
        }
    }
    require(SUCCEEDED(textures.convertOutput(context.Get(), textures.color())),
        "Converting render-sized spatial fallback");
    const auto fallbackOutput = readTexture(device.Get(), context.Get(), textures.output(), 4);
    for (UINT y = 0; y < outputHeight; ++y) {
        for (UINT x = 0; x < outputWidth; ++x) {
            DirectX::PackedVector::XMFLOAT3PK packed;
            std::memcpy(&packed, fallbackOutput.data() + (y * outputWidth + x) * sizeof(packed), sizeof(packed));
            DirectX::XMFLOAT3 decoded;
            DirectX::XMStoreFloat3(&decoded, DirectX::PackedVector::XMLoadFloat3PK(&packed));
            const float expectedX = std::clamp((static_cast<float>(x) + 0.5f) *
                renderWidth / outputWidth - 0.5f, 0.0f, static_cast<float>(renderWidth - 1)) / 32.0f;
            const float expectedY = std::clamp((static_cast<float>(y) + 0.5f) *
                renderHeight / outputHeight - 0.5f, 0.0f, static_cast<float>(renderHeight - 1)) / 32.0f;
            require(std::abs(decoded.x - expectedX) < 0.002f &&
                std::abs(decoded.y - expectedY) < 0.002f && decoded.z == 0.25f,
                "Spatial fallback did not bilinearly interpolate the active color rectangle");
        }
    }
    std::vector<std::array<DirectX::PackedVector::HALF, 4>> displayPixels(outputWidth * outputHeight);
    for (UINT y = 0; y < outputHeight; ++y) {
        for (UINT x = 0; x < outputWidth; ++x) {
            displayPixels[y * outputWidth + x] = {
                DirectX::PackedVector::XMConvertFloatToHalf(static_cast<float>(x) / 16.0f),
                DirectX::PackedVector::XMConvertFloatToHalf(static_cast<float>(y) / 16.0f),
                DirectX::PackedVector::XMConvertFloatToHalf(0.25f),
                DirectX::PackedVector::XMConvertFloatToHalf(1.0f)};
        }
    }
    const Input display = createInput(device.Get(), outputWidth, outputHeight,
        DXGI_FORMAT_R16G16B16A16_FLOAT, displayPixels.data(), sizeof(displayPixels[0]));
    require(SUCCEEDED(textures.convertOutput(context.Get(), display.texture.Get())),
        "Converting display-sized DLSS output");
    const auto convertedOutput = readTexture(device.Get(), context.Get(), textures.output(), 4);
    for (UINT y = 0; y < outputHeight; ++y) {
        for (UINT x = 0; x < outputWidth; ++x) {
            DirectX::PackedVector::XMFLOAT3PK packed;
            std::memcpy(&packed, convertedOutput.data() + (y * outputWidth + x) * sizeof(packed), sizeof(packed));
            DirectX::XMFLOAT3 decoded;
            DirectX::XMStoreFloat3(&decoded, DirectX::PackedVector::XMLoadFloat3PK(&packed));
            require(decoded.x == static_cast<float>(x) / 16.0f &&
                decoded.y == static_cast<float>(y) / 16.0f && decoded.z == 0.25f,
                "Output conversion omitted or resampled display pixels");
        }
    }
}

using HalfColor = std::array<DirectX::PackedVector::HALF, 4>;

HalfColor halfColor(float value)
{
    const auto half = DirectX::PackedVector::XMConvertFloatToHalf(value);
    return {half, half, half, DirectX::PackedVector::XMConvertFloatToHalf(1.0f)};
}

DirectX::XMFLOAT3 outputAt(const std::vector<std::byte>& pixels, std::size_t index)
{
    DirectX::PackedVector::XMFLOAT3PK packed;
    std::memcpy(&packed, pixels.data() + index * sizeof(packed), sizeof(packed));
    DirectX::XMFLOAT3 decoded;
    DirectX::XMStoreFloat3(&decoded, DirectX::PackedVector::XMLoadFloat3PK(&packed));
    return decoded;
}

void testSupersampleAndSharpen()
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)), "Creating WARP device");
    DlssTextures textures;

    require(SUCCEEDED(textures.prepare(device.Get(), 4, 4, 4, 4)), "Preparing Supersample textures");
    const std::vector<HalfColor> enlargedPixels(6 * 6, halfColor(0.5f));
    const Input enlarged = createInput(device.Get(), 6, 6, DXGI_FORMAT_R16G16B16A16_FLOAT,
        enlargedPixels.data(), sizeof(enlargedPixels[0]));
    require(SUCCEEDED(textures.convertOutput(context.Get(), enlarged.texture.Get(), 0.5f)),
        "Resolving Supersample output");
    const auto resolved = readTexture(device.Get(), context.Get(), textures.output(), 4);
    for (std::size_t index = 0; index < 4 * 4; ++index) {
        const DirectX::XMFLOAT3 color = outputAt(resolved, index);
        require(std::abs(color.x - 0.5f) < 0.01f && std::abs(color.y - 0.5f) < 0.01f &&
            std::abs(color.z - 0.5f) < 0.01f, "Supersample resolve changed a uniform image");
    }

    require(SUCCEEDED(textures.prepare(device.Get(), 3, 3, 3, 3)), "Preparing sharpen textures");
    std::vector<HalfColor> pixels(3 * 3, halfColor(0.5f));
    pixels[3] = halfColor(0.25f);
    pixels[5] = halfColor(1.0f);
    const Input source = createInput(device.Get(), 3, 3, DXGI_FORMAT_R16G16B16A16_FLOAT,
        pixels.data(), sizeof(pixels[0]));
    require(FAILED(textures.convertOutput(context.Get(), source.texture.Get(), -1.0f)),
        "A negative sharpen strength was accepted");
    require(SUCCEEDED(textures.convertOutput(context.Get(), source.texture.Get(), 1.0f)),
        "Sharpening DLSS output");
    const auto sharpened = readTexture(device.Get(), context.Get(), textures.output(), 4);
    require(outputAt(sharpened, 4).x == 0.4375f, "Sharpening did not move the center from its neighbors");
    require(outputAt(sharpened, 3).x == 0.25f, "Sharpening went below the local minimum");
    require(outputAt(sharpened, 5).x == 1.0f, "Sharpening went above the local maximum");
}

}

int main()
{
    try {
        testConversion();
        testSupersampleAndSharpen();
        testRenderRectangle();
        return 0;
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "DLSS texture test failed: %s\n", exception.what());
        return 1;
    }
}
