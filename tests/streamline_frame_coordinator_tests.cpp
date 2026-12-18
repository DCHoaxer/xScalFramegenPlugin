#include "streamline/streamline_frame_coordinator.hpp"

#include "test.hpp"

#include "streamline/streamline_frame_api.hpp"
#include "warp_device.hpp"

#include <algorithm>
#include <cstdint>
#include <wrl/client.h>

namespace {

fallout76::dlssFrameGen::StreamlineD3D12Resource testResource() noexcept
{
    static int storage = 0;
    fallout76::dlssFrameGen::StreamlineD3D12Resource resource;
    resource.resource = reinterpret_cast<ID3D12Resource*>(&storage);
    resource.extent.width = 1920;
    resource.extent.height = 1080;
    return resource;
}


class TestFrameToken final : public sl::FrameToken {
public:
    void setFrameIndex(std::uint32_t frameIndex) noexcept
    {
        frameIndex_ = frameIndex;
    }

    operator std::uint32_t() const override
    {
        return frameIndex_;
    }

private:
    std::uint32_t frameIndex_ = 0;
};

struct StreamlineCalls final {
    static inline TestFrameToken frameToken;
    static inline std::uint32_t tagCalls = 0;
    static inline std::uint32_t nullTagCalls = 0;
    static inline std::uint32_t disabledOptions = 0;

    static void reset() noexcept
    {
        tagCalls = 0;
        nullTagCalls = 0;
        disabledOptions = 0;
    }

    static sl::Result getNewFrameToken(
        sl::FrameToken*& token,
        const std::uint32_t* frameIndex)
    {
        frameToken.setFrameIndex(frameIndex != nullptr ? *frameIndex : 0);
        token = &frameToken;
        return sl::Result::eOk;
    }

    static sl::Result setTagForFrame(
        const sl::FrameToken&,
        const sl::ViewportHandle&,
        const sl::ResourceTag* tags,
        std::uint32_t tagCount,
        sl::CommandBuffer*)
    {
        ++tagCalls;
        if (tags != nullptr && std::all_of(
                tags,
                tags + tagCount,
                [](const sl::ResourceTag& tag) { return tag.resource == nullptr; })) {
            ++nullTagCalls;
        }
        return sl::Result::eOk;
    }

    static sl::Result setConstants(
        const sl::Constants&,
        const sl::FrameToken&,
        const sl::ViewportHandle&)
    {
        return sl::Result::eOk;
    }

    static sl::Result setFrameGenerationOptions(
        const sl::ViewportHandle&,
        const sl::DLSSGOptions& options)
    {
        if (options.mode == sl::DLSSGMode::eOff)
            ++disabledOptions;
        return sl::Result::eOk;
    }

    static sl::Result getFrameGenerationState(
        const sl::ViewportHandle&,
        sl::DLSSGState& state,
        const sl::DLSSGOptions*)
    {
        state.status = sl::DLSSGStatus::eOk;
        state.numFramesToGenerateMax = 1;
        return sl::Result::eOk;
    }

    static sl::Result setReflexOptions(const sl::ReflexOptions&)
    {
        return sl::Result::eOk;
    }

    static sl::Result getReflexState(sl::ReflexState& state)
    {
        state.lowLatencyAvailable = true;
        return sl::Result::eOk;
    }
};

Microsoft::WRL::ComPtr<ID3D12Resource> createTexture(
    ID3D12Device* device,
    DXGI_FORMAT format)
{
    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = 64;
    description.Height = 64;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.Format = format;
    description.SampleDesc.Count = 1;

    Microsoft::WRL::ComPtr<ID3D12Resource> texture;
    fallout76::dlssFrameGen::tests::require(SUCCEEDED(device->CreateCommittedResource(
        &heapProperties,
        D3D12_HEAP_FLAG_NONE,
        &description,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(&texture))), "Creating a Streamline test texture");
    return texture;
}

fallout76::dlssFrameGen::StreamlineD3D12Resource frameResource(ID3D12Resource* resource) noexcept
{
    fallout76::dlssFrameGen::StreamlineD3D12Resource frameResource;
    frameResource.resource = resource;
    frameResource.state = D3D12_RESOURCE_STATE_COMMON;
    frameResource.extent.width = 64;
    frameResource.extent.height = 64;
    return frameResource;
}

void testFrameTagLifetime(int& failures)
{
    using Microsoft::WRL::ComPtr;
    using namespace fallout76::dlssFrameGen;

    ComPtr<IDXGIFactory6> factory;
    ComPtr<ID3D12Device> device;
    tests::createWarpDevice(factory, device);
    const ComPtr<ID3D12Resource> backBuffer =
        createTexture(device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
    const ComPtr<ID3D12Resource> depth =
        createTexture(device.Get(), DXGI_FORMAT_R32_FLOAT);
    const ComPtr<ID3D12Resource> motion =
        createTexture(device.Get(), DXGI_FORMAT_R16G16_FLOAT);

    StreamlineFrameApi api;
    api.support.frameGeneration = true;
    api.support.reflex = true;
    api.support.pcl = true;
    api.getNewFrameToken = StreamlineCalls::getNewFrameToken;
    api.setTagForFrame = StreamlineCalls::setTagForFrame;
    api.setConstants = StreamlineCalls::setConstants;
    api.setFrameGenerationOptions = StreamlineCalls::setFrameGenerationOptions;
    api.getFrameGenerationState = StreamlineCalls::getFrameGenerationState;
    api.setReflexOptions = StreamlineCalls::setReflexOptions;
    api.getReflexState = StreamlineCalls::getReflexState;

    StreamlineFrameCoordinator coordinator(0);
    NX_CHECK(coordinator.start(api) == StreamlineFrameResult::completed);

    StreamlineFrameSettings settings;
    settings.frameGeneration.enabled = true;
    settings.frameGeneration.framesToGenerate = 1;
    settings.reflex.enabled = true;
    NX_CHECK(coordinator.applySettings(settings) == StreamlineFrameResult::completed);
    NX_CHECK(coordinator.beginFrameToken(12) == StreamlineFrameResult::completed);

    StreamlineFrameResources resources;
    resources.backBuffer = frameResource(backBuffer.Get());
    resources.depth = frameResource(depth.Get());
    resources.motionVectors = frameResource(motion.Get());
    StreamlineCalls::reset();
    NX_CHECK(coordinator.tagFrameGenerationResources(
        resources,
        reinterpret_cast<ID3D12GraphicsCommandList*>(backBuffer.Get())) ==
        StreamlineFrameResult::completed);
    NX_CHECK(StreamlineCalls::tagCalls == 1);
    NX_CHECK(StreamlineCalls::nullTagCalls == 0);

    coordinator.finishFrame();
    NX_CHECK(StreamlineCalls::tagCalls == 1);
    NX_CHECK(StreamlineCalls::nullTagCalls == 0);

    NX_CHECK(coordinator.beginFrameToken(13) == StreamlineFrameResult::completed);
    NX_CHECK(coordinator.disableFrameGeneration() == StreamlineFrameResult::disabled);
    NX_CHECK(StreamlineCalls::tagCalls == 2);
    NX_CHECK(StreamlineCalls::nullTagCalls == 1);
    NX_CHECK(StreamlineCalls::disabledOptions == 1);
}


}

int runStreamlineFrameCoordinatorTests()
{
    int failures = 0;

    fallout76::dlssFrameGen::StreamlineExtent extent;
    NX_CHECK(!extent.valid());
    extent.width = 1920;
    extent.height = 1080;
    NX_CHECK(extent.valid());

    fallout76::dlssFrameGen::StreamlineFrameResources resources;
    NX_CHECK(!resources.hasFrameGenerationResources());

    resources.depth = testResource();
    resources.motionVectors = testResource();
    NX_CHECK(!resources.hasFrameGenerationResources());

    resources.backBuffer = testResource();
    NX_CHECK(resources.hasFrameGenerationResources());

    fallout76::dlssFrameGen::StreamlineFrameSettings settings;
    NX_CHECK(settings.valid());

    settings.frameGeneration.enabled = true;
    NX_CHECK(!settings.valid());
    settings.reflex.enabled = true;
    NX_CHECK(settings.valid());
    settings.frameGeneration.framesToGenerate = 0;
    NX_CHECK(!settings.valid());

    testFrameTagLifetime(failures);

    return failures == 0 ? 0 : 1;
}
