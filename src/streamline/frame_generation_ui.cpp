#include "streamline/frame_generation_ui.hpp"

#include "frame_generation_ui_shader.hpp"

#include <array>
#include <utility>

namespace fallout76::dlssFrameGen {
namespace {

bool supportedTexture(const D3D12_RESOURCE_DESC& description) noexcept
{
    return description.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        description.Width != 0 &&
        description.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        description.Height != 0 &&
        description.Height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        description.DepthOrArraySize == 1 && description.MipLevels == 1 &&
        description.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
        description.SampleDesc.Count == 1 && description.SampleDesc.Quality == 0;
}

D3D12_RESOURCE_BARRIER transition(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

}

HRESULT FrameGenerationUi::create(ID3D12Device* device) noexcept
{
    if (device == nullptr)
        return E_INVALIDARG;
    if (device_.Get() == device && pipeline_ != nullptr)
        return S_OK;

    std::array<D3D12_DESCRIPTOR_RANGE, 2> ranges{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 2;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].OffsetInDescriptorsFromTableStart = 2;
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = static_cast<UINT>(ranges.size());
    parameter.DescriptorTable.pDescriptorRanges = ranges.data();
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rootDescription{};
    rootDescription.NumParameters = 1;
    rootDescription.pParameters = &parameter;
    Microsoft::WRL::ComPtr<ID3DBlob> serialized;
    HRESULT result = D3D12SerializeRootSignature(
        &rootDescription, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr);
    if (FAILED(result))
        return result;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature;
    result = device->CreateRootSignature(0, serialized->GetBufferPointer(),
        serialized->GetBufferSize(), IID_PPV_ARGS(&rootSignature));
    if (FAILED(result))
        return result;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDescription{};
    pipelineDescription.pRootSignature = rootSignature.Get();
    pipelineDescription.CS = {
        frameGenerationUiShaderBytecode,
        sizeof(frameGenerationUiShaderBytecode),
    };
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    result = device->CreateComputePipelineState(&pipelineDescription, IID_PPV_ARGS(&pipeline));
    if (FAILED(result))
        return result;

    D3D12_DESCRIPTOR_HEAP_DESC descriptorDescription{};
    descriptorDescription.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    descriptorDescription.NumDescriptors = 3;
    descriptorDescription.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> descriptors;
    result = device->CreateDescriptorHeap(&descriptorDescription, IID_PPV_ARGS(&descriptors));
    if (FAILED(result))
        return result;

    device_ = device;
    rootSignature_ = std::move(rootSignature);
    pipeline_ = std::move(pipeline);
    descriptors_ = std::move(descriptors);
    descriptorSize_ = device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    finalCopy_.Reset();
    ui_.Reset();
    return S_OK;
}

HRESULT FrameGenerationUi::createTextures(const D3D12_RESOURCE_DESC& description) noexcept
{
    if (finalCopy_ != nullptr) {
        const D3D12_RESOURCE_DESC current = finalCopy_->GetDesc();
        if (current.Width == description.Width && current.Height == description.Height)
            return S_OK;
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC textureDescription = description;
    textureDescription.Alignment = 0;
    textureDescription.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    textureDescription.Flags = D3D12_RESOURCE_FLAG_NONE;
    Microsoft::WRL::ComPtr<ID3D12Resource> finalCopy;
    HRESULT result = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &textureDescription, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&finalCopy));
    if (FAILED(result))
        return result;
    textureDescription.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Microsoft::WRL::ComPtr<ID3D12Resource> ui;
    result = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &textureDescription, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&ui));
    if (FAILED(result))
        return result;
    finalCopy_ = std::move(finalCopy);
    ui_ = std::move(ui);
    return S_OK;
}

HRESULT FrameGenerationUi::record(
    ID3D12GraphicsCommandList* commandList,
    ID3D12Resource* backBuffer,
    ID3D12Resource* hudless) noexcept
{
    if (commandList == nullptr || backBuffer == nullptr || hudless == nullptr ||
        backBuffer == hudless) {
        return E_INVALIDARG;
    }
    if (device_ == nullptr)
        return E_UNEXPECTED;
    const D3D12_RESOURCE_DESC backBufferDescription = backBuffer->GetDesc();
    const D3D12_RESOURCE_DESC hudlessDescription = hudless->GetDesc();
    if (!supportedTexture(backBufferDescription) || !supportedTexture(hudlessDescription) ||
        backBufferDescription.Width != hudlessDescription.Width ||
        backBufferDescription.Height != hudlessDescription.Height ||
        (hudlessDescription.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) {
        return E_INVALIDARG;
    }
    HRESULT result = createTextures(backBufferDescription);
    if (FAILED(result))
        return result;

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDescription{};
    srvDescription.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvDescription.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDescription.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDescription.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE descriptor = descriptors_->GetCPUDescriptorHandleForHeapStart();
    device_->CreateShaderResourceView(finalCopy_.Get(), &srvDescription, descriptor);
    descriptor.ptr += descriptorSize_;
    device_->CreateShaderResourceView(hudless, &srvDescription, descriptor);
    descriptor.ptr += descriptorSize_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDescription{};
    uavDescription.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uavDescription.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device_->CreateUnorderedAccessView(ui_.Get(), nullptr, &uavDescription, descriptor);

    std::array<D3D12_RESOURCE_BARRIER, 2> copyBarriers = {
        transition(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(finalCopy_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    commandList->ResourceBarrier(static_cast<UINT>(copyBarriers.size()), copyBarriers.data());
    // swap-chain buffer may not allow SRVs, so the compute pass samples this copy
    commandList->CopyResource(finalCopy_.Get(), backBuffer);
    std::array<D3D12_RESOURCE_BARRIER, 4> computeBarriers = {
        transition(backBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT),
        transition(finalCopy_.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        transition(hudless, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        transition(ui_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
    };
    commandList->ResourceBarrier(static_cast<UINT>(computeBarriers.size()), computeBarriers.data());
    ID3D12DescriptorHeap* heaps[] = {descriptors_.Get()};
    commandList->SetDescriptorHeaps(1, heaps);
    commandList->SetComputeRootSignature(rootSignature_.Get());
    commandList->SetPipelineState(pipeline_.Get());
    commandList->SetComputeRootDescriptorTable(0, descriptors_->GetGPUDescriptorHandleForHeapStart());
    commandList->Dispatch((static_cast<UINT>(backBufferDescription.Width) + 7) / 8,
        (backBufferDescription.Height + 7) / 8, 1);

    std::array<D3D12_RESOURCE_BARRIER, 3> finishBarriers = {
        transition(finalCopy_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON),
        transition(hudless, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
        transition(ui_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
    };
    commandList->ResourceBarrier(static_cast<UINT>(finishBarriers.size()), finishBarriers.data());
    return S_OK;
}

ID3D12Resource* FrameGenerationUi::uiColorAndAlpha() const noexcept
{
    return ui_.Get();
}

}
