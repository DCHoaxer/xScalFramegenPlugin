#include "streamline/frame_generation_ui.hpp"
#include "translation/queue_fence.hpp"
#include "warp_device.hpp"

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using fallout76::dlssFrameGen::tests::require;
using Pixel = std::array<unsigned char, 4>;

ComPtr<ID3D12Resource> createTexture(
    ID3D12Device* device,
    UINT width,
    UINT height,
    D3D12_RESOURCE_FLAGS flags)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = width;
    description.Height = height;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Flags = flags;
    ComPtr<ID3D12Resource> texture;
    require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &description, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture))),
        "RGBA8 texture creation failed");
    return texture;
}

ComPtr<ID3D12Resource> createBuffer(ID3D12Device* device, UINT64 size, D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = size;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &description, type == D3D12_HEAP_TYPE_UPLOAD
            ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&buffer))), "Transfer buffer creation failed");
    return buffer;
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

ComPtr<ID3D12Resource> uploadTexture(ID3D12Device* device, ID3D12GraphicsCommandList* list,
    ID3D12Resource* texture, const std::vector<Pixel>& pixels)
{
    const D3D12_RESOURCE_DESC description = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 size = 0;
    device->GetCopyableFootprints(&description, 0, 1, 0, &footprint, nullptr, nullptr, &size);
    ComPtr<ID3D12Resource> upload = createBuffer(device, size, D3D12_HEAP_TYPE_UPLOAD);
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    require(SUCCEEDED(upload->Map(0, &noRead, &mapped)), "Input upload map failed");
    for (UINT row = 0; row < description.Height; ++row) {
        std::memcpy(static_cast<unsigned char*>(mapped) + row * footprint.Footprint.RowPitch,
            pixels.data() + row * static_cast<std::size_t>(description.Width),
            static_cast<std::size_t>(description.Width) * sizeof(Pixel));
    }
    upload->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = upload.Get();
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = texture;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    transition(list, texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    transition(list, texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    return upload;
}

void testExtraction()
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<ID3D12Device> device;
    fallout76::dlssFrameGen::tests::createWarpDevice(factory, device);
    ComPtr<ID3D12CommandQueue> queue = fallout76::dlssFrameGen::tests::createDirectQueue(device.Get());
    fallout76::dlssFrameGen::QueueFence fence;
    require(SUCCEEDED(fence.create(device.Get(), queue.Get())), "Queue fence creation failed");
    ComPtr<ID3D12CommandAllocator> allocator;
    require(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
        IID_PPV_ARGS(&allocator))), "Command allocator creation failed");
    ComPtr<ID3D12GraphicsCommandList> list;
    require(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        allocator.Get(), nullptr, IID_PPV_ARGS(&list))), "Command list creation failed");
    require(SUCCEEDED(list->Close()), "Initial command list close failed");
    fallout76::dlssFrameGen::FrameGenerationUi ui;
    require(ui.create(nullptr) == E_INVALIDARG, "Null device was accepted");
    require(SUCCEEDED(ui.create(device.Get())), "UI extraction pipeline creation failed");
    require(ui.uiColorAndAlpha() == nullptr, "UI texture exists before the first record");

    constexpr std::array<std::array<UINT, 2>, 3> extents = {{{9, 3}, {9, 3}, {3, 2}}};
    ComPtr<ID3D12Resource> previousOutput;
    for (std::size_t cycle = 0; cycle < extents.size(); ++cycle) {
        const UINT width = extents[cycle][0];
        const UINT height = extents[cycle][1];
        const unsigned char baseRed = static_cast<unsigned char>(20 + cycle);
        std::vector<Pixel> hudlessPixels(static_cast<std::size_t>(width) * height,
            Pixel{baseRed, 40, 60, 0});
        std::vector<Pixel> finalPixels = hudlessPixels;
        finalPixels[0][3] = 255;
        ++finalPixels[1][0];
        finalPixels[2] = {0, 0, 0, 0};
        finalPixels[3] = {120, 80, 30, 0};
        finalPixels.back() = {255, 255, 255, 127};
        ComPtr<ID3D12Resource> backBuffer = createTexture(device.Get(), width, height,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        ComPtr<ID3D12Resource> hudless = createTexture(device.Get(), width, height,
            D3D12_RESOURCE_FLAG_NONE);
        ComPtr<ID3D12Resource> differentSize = createTexture(device.Get(), width + 1, height,
            D3D12_RESOURCE_FLAG_NONE);
        require(SUCCEEDED(allocator->Reset()), "Command allocator reset failed");
        require(SUCCEEDED(list->Reset(allocator.Get(), nullptr)), "Command list reset failed");
        ComPtr<ID3D12Resource> finalUpload = uploadTexture(
            device.Get(), list.Get(), backBuffer.Get(), finalPixels);
        ComPtr<ID3D12Resource> hudlessUpload = uploadTexture(
            device.Get(), list.Get(), hudless.Get(), hudlessPixels);
        require(ui.record(nullptr, backBuffer.Get(), hudless.Get()) == E_INVALIDARG,
            "Null command list was accepted");
        require(ui.record(list.Get(), backBuffer.Get(), backBuffer.Get()) == E_INVALIDARG,
            "Aliased input textures were accepted");
        require(ui.record(list.Get(), backBuffer.Get(), differentSize.Get()) == E_INVALIDARG,
            "Different-sized input textures were accepted");
        require(SUCCEEDED(ui.record(list.Get(), backBuffer.Get(), hudless.Get())),
            "UI extraction recording failed");
        ID3D12Resource* output = ui.uiColorAndAlpha();
        require(output != nullptr, "UI extraction output is missing");
        if (cycle == 1)
            require(output == previousOutput.Get(), "Equal-sized output was not reused");
        if (cycle == 2)
            require(output != previousOutput.Get(), "Resized output was not recreated");
        const D3D12_RESOURCE_DESC outputDescription = output->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64 size = 0;
        device->GetCopyableFootprints(&outputDescription, 0, 1, 0,
            &footprint, nullptr, nullptr, &size);
        ComPtr<ID3D12Resource> readback = createBuffer(device.Get(), size, D3D12_HEAP_TYPE_READBACK);
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = output;
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = readback.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = footprint;
        transition(list.Get(), output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        transition(list.Get(), output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        require(SUCCEEDED(list->Close()), "Extraction command list close failed");
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        require(SUCCEEDED(fence.wait()), "UI extraction did not finish within the queue timeout");
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0, static_cast<SIZE_T>(size)};
        require(SUCCEEDED(readback->Map(0, &readRange, &mapped)), "UI output readback map failed");
        bool matches = true;
        for (UINT row = 0; row < height; ++row) {
            const auto* pixels = static_cast<const unsigned char*>(mapped) + row * footprint.Footprint.RowPitch;
            for (UINT column = 0; column < width; ++column) {
                const std::size_t index = static_cast<std::size_t>(row) * width + column;
                const bool changed = finalPixels[index][0] != hudlessPixels[index][0] ||
                    finalPixels[index][1] != hudlessPixels[index][1] ||
                    finalPixels[index][2] != hudlessPixels[index][2];
                const Pixel expected = changed ? Pixel{finalPixels[index][0],
                    finalPixels[index][1], finalPixels[index][2], 255} : Pixel{};
                matches = matches && std::memcmp(pixels + column * sizeof(Pixel),
                    expected.data(), sizeof(Pixel)) == 0;
            }
        }
        const D3D12_RANGE noWrite{0, 0};
        readback->Unmap(0, &noWrite);
        require(matches, "Extracted UI differs from the expected opaque RGB coverage");
        previousOutput = output;
    }
}

}

int main()
{
    try {
        testExtraction();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Frame Generation UI test: %s\n", error.what());
        return 1;
    }
    return 0;
}
