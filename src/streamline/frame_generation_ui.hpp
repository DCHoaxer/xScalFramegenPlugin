#pragma once

#include <d3d12.h>
#include <wrl/client.h>

namespace fallout76::dlssFrameGen {

class FrameGenerationUi final {
public:
    [[nodiscard]] HRESULT create(ID3D12Device* device) noexcept;

    // backbuffer is PRESENT, hud-less is COMMON; both restored, UI output left in COMMON
    [[nodiscard]] HRESULT record(
        ID3D12GraphicsCommandList* commandList,
        ID3D12Resource* backBuffer,
        ID3D12Resource* hudless) noexcept;

    [[nodiscard]] ID3D12Resource* uiColorAndAlpha() const noexcept;

private:
    [[nodiscard]] HRESULT createTextures(const D3D12_RESOURCE_DESC& description) noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> descriptors_;
    Microsoft::WRL::ComPtr<ID3D12Resource> finalCopy_;
    Microsoft::WRL::ComPtr<ID3D12Resource> ui_;
    UINT descriptorSize_ = 0;
};

}
