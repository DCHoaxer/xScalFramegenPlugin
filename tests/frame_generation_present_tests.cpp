#include "streamline/frame_generation_present.hpp"
#include "shim/system_d3d11.hpp"
#include "test.hpp"
#include "warp_device.hpp"

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "depth_conversion_shader.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <thread>

namespace {

using namespace fallout76::dlssFrameGen;
using Microsoft::WRL::ComPtr;
using fallout76::dlssFrameGen::tests::require;

constexpr UINT textureWidth = 4;
constexpr UINT textureHeight = 4;

struct Devices final {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Device5> d3d12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D11Device> d3d11;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Device5> d3d11Device5;
    ComPtr<ID3D11DeviceContext4> context4;

    Devices()
    {
        fallout76::dlssFrameGen::tests::createWarpDevice(factory, d3d12);
        require(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))),
            "Selecting the WARP adapter for the shared-input test");
        queue = fallout76::dlssFrameGen::tests::createDirectQueue(d3d12.Get());
        require(SUCCEEDED(SystemD3D11::instance().createDevice(
            adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &d3d11, nullptr, &context)),
            "Creating native D3D11 on the WARP adapter");
        require(SUCCEEDED(d3d11.As(&d3d11Device5)),
            "Querying ID3D11Device5");
        require(SUCCEEDED(context.As(&context4)),
            "Querying ID3D11DeviceContext4");
    }
};

struct SharedFence final {
    ComPtr<ID3D12Fence> d3d12;
    ComPtr<ID3D11Fence> d3d11;
};

struct SharedTexture final {
    ComPtr<ID3D11Texture2D> d3d11;
    ComPtr<ID3D12Resource> d3d12;
};

std::array<std::uint8_t, 4> readFirstPixel(
    Devices& devices,
    ID3D12Resource* texture);

SharedFence createSharedFence(Devices& devices)
{
    SharedFence fence;
    require(SUCCEEDED(devices.d3d12->CreateFence(
        0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence.d3d12))),
        "Creating a shared D3D12 fence");
    HANDLE sharedHandle = nullptr;
    require(SUCCEEDED(devices.d3d12->CreateSharedHandle(
        fence.d3d12.Get(), nullptr, GENERIC_ALL, nullptr, &sharedHandle)),
        "Exporting a shared D3D12 fence");
    const HRESULT result = devices.d3d11Device5->OpenSharedFence(
        sharedHandle, IID_PPV_ARGS(&fence.d3d11));
    CloseHandle(sharedHandle);
    require(SUCCEEDED(result), "Opening a D3D12 fence on D3D11");
    return fence;
}

SharedTexture createSharedTexture(Devices& devices, std::uint32_t pixel)
{
    D3D11_TEXTURE2D_DESC description{};
    description.Width = textureWidth;
    description.Height = textureHeight;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.MiscFlags =
        D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    SharedTexture texture;
    require(SUCCEEDED(devices.d3d11->CreateTexture2D(
        &description, nullptr, &texture.d3d11)),
        "Creating a native-D3D11 shared input texture");
    ComPtr<IDXGIResource1> sharedResource;
    require(SUCCEEDED(texture.d3d11.As(&sharedResource)),
        "Querying the shared input's DXGI interface");
    HANDLE sharedHandle = nullptr;
    require(SUCCEEDED(sharedResource->CreateSharedHandle(
        nullptr,
        DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
        nullptr,
        &sharedHandle)),
        "Exporting a native-D3D11 input texture");
    const HRESULT result = devices.d3d12->OpenSharedHandle(
        sharedHandle, IID_PPV_ARGS(&texture.d3d12));
    CloseHandle(sharedHandle);
    require(SUCCEEDED(result), "Opening a native-D3D11 input texture on D3D12");

    std::array<std::uint32_t, textureWidth * textureHeight> pixels;
    pixels.fill(pixel);
    devices.context->UpdateSubresource(
        texture.d3d11.Get(), 0, nullptr, pixels.data(),
        textureWidth * sizeof(std::uint32_t), 0);
    return texture;
}

SharedTexture createSharedCarrier(
    Devices& devices,
    DXGI_FORMAT format,
    UINT bindFlags)
{
    D3D11_TEXTURE2D_DESC description{};
    description.Width = textureWidth;
    description.Height = textureHeight;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = format;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = bindFlags;
    description.MiscFlags =
        D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    SharedTexture texture;
    require(SUCCEEDED(devices.d3d11->CreateTexture2D(
        &description, nullptr, &texture.d3d11)),
        "Creating a format-specific D3D11 shared carrier");
    ComPtr<IDXGIResource1> sharedResource;
    require(SUCCEEDED(texture.d3d11.As(&sharedResource)),
        "Querying the format-specific carrier's DXGI interface");
    HANDLE sharedHandle = nullptr;
    require(SUCCEEDED(sharedResource->CreateSharedHandle(
        nullptr,
        DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
        nullptr,
        &sharedHandle)),
        "Exporting a format-specific D3D11 shared carrier");
    const HRESULT result = devices.d3d12->OpenSharedHandle(
        sharedHandle, IID_PPV_ARGS(&texture.d3d12));
    CloseHandle(sharedHandle);
    require(SUCCEEDED(result),
        "Opening a format-specific D3D11 carrier on D3D12");
    return texture;
}

ComPtr<ID3D11ShaderResourceView> createSourceView(
    Devices& devices,
    DXGI_FORMAT resourceFormat,
    DXGI_FORMAT viewFormat,
    std::uint32_t pixel)
{
    std::array<std::uint32_t, textureWidth * textureHeight> pixels;
    pixels.fill(pixel);
    D3D11_SUBRESOURCE_DATA initialData{};
    initialData.pSysMem = pixels.data();
    initialData.SysMemPitch = textureWidth * sizeof(std::uint32_t);

    D3D11_TEXTURE2D_DESC textureDescription{};
    textureDescription.Width = textureWidth;
    textureDescription.Height = textureHeight;
    textureDescription.MipLevels = 1;
    textureDescription.ArraySize = 1;
    textureDescription.Format = resourceFormat;
    textureDescription.SampleDesc.Count = 1;
    textureDescription.Usage = D3D11_USAGE_DEFAULT;
    textureDescription.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> texture;
    require(SUCCEEDED(devices.d3d11->CreateTexture2D(
        &textureDescription, &initialData, &texture)),
        "Creating a typeless TAA input texture");

    D3D11_SHADER_RESOURCE_VIEW_DESC viewDescription{};
    viewDescription.Format = viewFormat;
    viewDescription.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    viewDescription.Texture2D.MostDetailedMip = 0;
    viewDescription.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> view;
    require(SUCCEEDED(devices.d3d11->CreateShaderResourceView(
        texture.Get(), &viewDescription, &view)),
        "Creating a typed view of a typeless TAA input");
    return view;
}

ComPtr<ID3D11ComputeShader> createDepthConversionShader(Devices& devices)
{
    ComPtr<ID3D11ComputeShader> shader;
    require(SUCCEEDED(devices.d3d11->CreateComputeShader(
        depthConversionShaderBytecode,
        sizeof(depthConversionShaderBytecode),
        nullptr,
        &shader)),
        "Creating the depth ingress conversion shader");
    return shader;
}

void testDepthAndMotionIngress(Devices& devices)
{
    const ComPtr<ID3D11ShaderResourceView> depthView = createSourceView(
        devices,
        DXGI_FORMAT_R24G8_TYPELESS,
        DXGI_FORMAT_R24_UNORM_X8_TYPELESS,
        0x00FFFFFFU);
    const ComPtr<ID3D11ShaderResourceView> motionView = createSourceView(
        devices,
        DXGI_FORMAT_R16G16_TYPELESS,
        DXGI_FORMAT_R16G16_FLOAT,
        0xC0003C00U);
    SharedTexture depth = createSharedCarrier(
        devices,
        DXGI_FORMAT_R32_FLOAT,
        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    SharedTexture motion = createSharedCarrier(
        devices, DXGI_FORMAT_R16G16_TYPELESS, 0);

    ComPtr<ID3D11UnorderedAccessView> depthUav;
    require(SUCCEEDED(devices.d3d11->CreateUnorderedAccessView(
        depth.d3d11.Get(), nullptr, &depthUav)),
        "Creating the shared depth conversion UAV");
    const ComPtr<ID3D11ComputeShader> shader = createDepthConversionShader(devices);

    ID3D11ShaderResourceView* sourceDepth = depthView.Get();
    ID3D11UnorderedAccessView* sharedDepth = depthUav.Get();
    devices.context->CSSetShader(shader.Get(), nullptr, 0);
    devices.context->CSSetShaderResources(0, 1, &sourceDepth);
    devices.context->CSSetUnorderedAccessViews(0, 1, &sharedDepth, nullptr);
    devices.context->Dispatch(
        (textureWidth + 7) / 8,
        (textureHeight + 7) / 8,
        1);

    ComPtr<ID3D11Resource> motionSource;
    motionView->GetResource(&motionSource);
    devices.context->CopyResource(motion.d3d11.Get(), motionSource.Get());

    ID3D11ShaderResourceView* noSource = nullptr;
    ID3D11UnorderedAccessView* noDestination = nullptr;
    devices.context->CSSetShaderResources(0, 1, &noSource);
    devices.context->CSSetUnorderedAccessViews(0, 1, &noDestination, nullptr);
    devices.context->CSSetShader(nullptr, nullptr, 0);

    SharedFence ready = createSharedFence(devices);
    require(SUCCEEDED(devices.context4->Signal(ready.d3d11.Get(), 1)),
        "Signaling converted TAA ingress");
    devices.context->Flush();
    require(SUCCEEDED(devices.queue->Wait(ready.d3d12.Get(), 1)),
        "Waiting for converted TAA ingress on D3D12");

    require(depth.d3d12->GetDesc().Format == DXGI_FORMAT_R32_FLOAT,
        "The shared depth carrier has the wrong D3D12 format");
    require(motion.d3d12->GetDesc().Format == DXGI_FORMAT_R16G16_TYPELESS,
        "The shared motion carrier did not preserve its typeless format");
    require(readFirstPixel(devices, depth.d3d12.Get()) ==
            std::array<std::uint8_t, 4>{0x00, 0x00, 0x80, 0x3F},
        "The shared depth carrier differs from the R24 depth input");
    require(readFirstPixel(devices, motion.d3d12.Get()) ==
            std::array<std::uint8_t, 4>{0x00, 0x3C, 0x00, 0xC0},
        "The shared motion carrier differs from the R16G16 input");
}

void waitForFence(ID3D12Fence* fence, UINT64 value)
{
    if (fence->GetCompletedValue() >= value)
        return;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    require(event != nullptr, "Creating a fence event");
    const HRESULT result = fence->SetEventOnCompletion(value, event);
    const DWORD waitResult = SUCCEEDED(result)
        ? WaitForSingleObject(event, 5000) : WAIT_FAILED;
    CloseHandle(event);
    require(SUCCEEDED(result) && waitResult == WAIT_OBJECT_0,
        "Waiting for a D3D12 fence");
}

D3D12_RESOURCE_BARRIER transition(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

std::array<std::uint8_t, 4> readFirstPixel(
    Devices& devices,
    ID3D12Resource* texture)
{
    const D3D12_RESOURCE_DESC textureDescription = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 readbackSize = 0;
    devices.d3d12->GetCopyableFootprints(
        &textureDescription, 0, 1, 0, &footprint, nullptr, nullptr, &readbackSize);

    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC readbackDescription{};
    readbackDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    readbackDescription.Width = readbackSize;
    readbackDescription.Height = 1;
    readbackDescription.DepthOrArraySize = 1;
    readbackDescription.MipLevels = 1;
    readbackDescription.SampleDesc.Count = 1;
    readbackDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    require(SUCCEEDED(devices.d3d12->CreateCommittedResource(
        &heapProperties,
        D3D12_HEAP_FLAG_NONE,
        &readbackDescription,
        D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr,
        IID_PPV_ARGS(&readback))),
        "Creating a snapshot readback buffer");

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commandList;
    require(SUCCEEDED(devices.d3d12->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))),
        "Creating a snapshot readback allocator");
    require(SUCCEEDED(devices.d3d12->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
        IID_PPV_ARGS(&commandList))),
        "Creating a snapshot readback command list");
    D3D12_RESOURCE_BARRIER begin = transition(
        texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commandList->ResourceBarrier(1, &begin);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = texture;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    D3D12_RESOURCE_BARRIER finish = transition(
        texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    commandList->ResourceBarrier(1, &finish);
    require(SUCCEEDED(commandList->Close()),
        "Closing the snapshot readback command list");
    ID3D12CommandList* lists[] = {commandList.Get()};
    devices.queue->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> completion;
    require(SUCCEEDED(devices.d3d12->CreateFence(
        0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&completion))),
        "Creating a snapshot readback fence");
    require(SUCCEEDED(devices.queue->Signal(completion.Get(), 1)),
        "Signaling snapshot readback completion");
    waitForFence(completion.Get(), 1);

    void* mappedData = nullptr;
    D3D12_RANGE readRange{footprint.Offset, footprint.Offset + 4};
    require(SUCCEEDED(readback->Map(0, &readRange, &mappedData)),
        "Mapping a snapshot readback buffer");
    const auto* mapped = static_cast<const std::uint8_t*>(mappedData);
    std::array<std::uint8_t, 4> pixel{};
    std::copy_n(mapped + footprint.Offset, pixel.size(), pixel.begin());
    D3D12_RANGE writtenRange{};
    readback->Unmap(0, &writtenRange);
    return pixel;
}

FrameGenerationIngressFrame ingressFrame(
    const SharedTexture& depth,
    const SharedTexture& motion,
    const SharedTexture& hudLess,
    const SharedFence& ready,
    const SharedFence& release,
    UINT64 value)
{
    const StreamlineExtent extent{0, 0, textureWidth, textureHeight};
    FrameGenerationIngressFrame frame;
    frame.depth = {depth.d3d12.Get(), D3D12_RESOURCE_STATE_COMMON, extent};
    frame.motionVectors = {motion.d3d12.Get(), D3D12_RESOURCE_STATE_COMMON, extent};
    frame.hudLessColor = {hudLess.d3d12.Get(), D3D12_RESOURCE_STATE_COMMON, extent};
    frame.readyFence = ready.d3d12.Get();
    frame.readyValue = value;
    frame.releaseFence = release.d3d12.Get();
    frame.releaseValue = value;
    frame.slotIndex = static_cast<std::uint32_t>(value % 4);
    return frame;
}

void runTest()
{
    Devices devices;
    testDepthAndMotionIngress(devices);
    SharedFence ready = createSharedFence(devices);
    SharedFence release = createSharedFence(devices);
    SharedTexture depth = createSharedTexture(devices, 0x44332211U);
    SharedTexture motion = createSharedTexture(devices, 0x88776655U);
    SharedTexture hudLess = createSharedTexture(devices, 0xCCBBAA99U);

    FrameGenerationPresent present;
    require(SUCCEEDED(present.create(devices.d3d12.Get(), devices.queue.Get())),
        "Creating the frame-generation presentation copier");

    FrameGenerationIngressFrame first = ingressFrame(
        depth, motion, hudLess, ready, release, 1);
    FrameGenerationSubmission firstSubmission;
    FrameGenerationSnapshotResources firstSnapshots;
    require(SUCCEEDED(present.copyIngress(
        first, firstSubmission, firstSnapshots)),
        "Submitting inputs before their ready signal");
    require(release.d3d12->GetCompletedValue() < 1,
        "D3D12 released ingress before the D3D11 ready signal");
    require(SUCCEEDED(devices.context4->Signal(ready.d3d11.Get(), 1)),
        "Signaling the first nonzero input-ready value");
    devices.context->Flush();
    waitForFence(release.d3d12.Get(), 1);
    require(readFirstPixel(devices, firstSnapshots.depth.resource) ==
            std::array<std::uint8_t, 4>{0x11, 0x22, 0x33, 0x44},
        "The private depth snapshot differs from D3D11 ingress");
    require(readFirstPixel(devices, firstSnapshots.motionVectors.resource) ==
            std::array<std::uint8_t, 4>{0x55, 0x66, 0x77, 0x88},
        "The private motion snapshot differs from D3D11 ingress");
    require(readFirstPixel(devices, firstSnapshots.hudLessColor.resource) ==
            std::array<std::uint8_t, 4>{0x99, 0xAA, 0xBB, 0xCC},
        "The private HUD-less snapshot differs from D3D11 ingress");
    require(SUCCEEDED(present.completePresent(firstSubmission)),
        "Completing the first snapshot submission");

    ComPtr<ID3D12Fence> providerFence;
    require(SUCCEEDED(devices.d3d12->CreateFence(
        0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&providerFence))),
        "Creating a provider completion fence");

    for (UINT64 value = 2; value <= 5; ++value) {
        require(SUCCEEDED(devices.context4->Signal(ready.d3d11.Get(), value)),
            "Signaling another input-ready value");
        devices.context->Flush();
        FrameGenerationSubmission submission;
        FrameGenerationSnapshotResources snapshots;
        require(SUCCEEDED(present.copyIngress(
            ingressFrame(depth, motion, hudLess, ready, release, value),
            submission,
            snapshots)),
            "Submitting another snapshot slot");
        const HRESULT result = value == 2
            ? present.completePresent(submission, providerFence.Get(), 1)
            : present.completePresent(submission);
        require(SUCCEEDED(result), "Completing another snapshot submission");
    }

    require(SUCCEEDED(devices.context4->Signal(ready.d3d11.Get(), 6)),
        "Signaling the wrapped input-ready value");
    devices.context->Flush();
    FrameGenerationSubmission wrappedSubmission;
    FrameGenerationSnapshotResources wrappedSnapshots;
    std::atomic<bool> copyStarted{false};
    std::atomic<bool> copyFinished{false};
    HRESULT wrappedResult = E_FAIL;
    std::thread wrappedCopy([&] {
        copyStarted.store(true, std::memory_order_release);
        wrappedResult = present.copyIngress(
            ingressFrame(depth, motion, hudLess, ready, release, 6),
            wrappedSubmission,
            wrappedSnapshots);
        copyFinished.store(true, std::memory_order_release);
    });
    while (!copyStarted.load(std::memory_order_acquire))
        std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const bool providerFenceBlockedReuse =
        !copyFinished.load(std::memory_order_acquire);
    require(SUCCEEDED(providerFence->Signal(1)),
        "Signaling provider input completion");
    wrappedCopy.join();
    require(providerFenceBlockedReuse,
        "A private snapshot slot was reused before provider completion");
    require(SUCCEEDED(wrappedResult),
        "Reusing a snapshot slot after provider completion");
    require(SUCCEEDED(present.completePresent(wrappedSubmission)),
        "Completing the wrapped snapshot submission");
    waitForFence(release.d3d12.Get(), 6);

    std::array<FrameGenerationSubmission, 4> pendingSubmissions;
    for (std::size_t index = 0; index < pendingSubmissions.size(); ++index) {
        const UINT64 value = 7 + index;
        require(SUCCEEDED(devices.context4->Signal(ready.d3d11.Get(), value)),
            "Signaling an input-ready value for a pending Present");
        devices.context->Flush();
        FrameGenerationSnapshotResources snapshots;
        require(SUCCEEDED(present.copyIngress(
            ingressFrame(depth, motion, hudLess, ready, release, value),
            pendingSubmissions[index],
            snapshots)),
            "Filling a pending Present slot");
    }

    require(SUCCEEDED(devices.context4->Signal(ready.d3d11.Get(), 11)),
        "Signaling the input-ready value for a full submission ring");
    devices.context->Flush();
    FrameGenerationSubmission rejectedSubmission;
    FrameGenerationSnapshotResources rejectedSnapshots;
    require(present.copyIngress(
        ingressFrame(depth, motion, hudLess, ready, release, 11),
        rejectedSubmission,
        rejectedSnapshots) == E_PENDING,
        "Accepting ingress while every Present slot is pending");
    waitForFence(release.d3d12.Get(), 11);
    require(!rejectedSubmission.valid(),
        "A rejected ingress frame returned a submission token");
    require(present.retire() == E_PENDING,
        "Retiring while provider Presents are pending");
    require(present.completePresent(
        pendingSubmissions[0], nullptr, 1) == E_INVALIDARG,
        "Accepting a provider completion value without its fence");

    for (const FrameGenerationSubmission& submission : pendingSubmissions) {
        require(SUCCEEDED(present.completePresent(submission)),
            "Completing a pending Present slot");
    }
    require(SUCCEEDED(present.retire()),
        "Retiring frame-generation presentation work");
}

}

int main()
{
    try {
        runTest();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
