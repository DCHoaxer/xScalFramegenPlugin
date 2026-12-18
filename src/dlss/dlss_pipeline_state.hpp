#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>

#include <array>

namespace fallout76::dlssFrameGen {

// capture/restore on the render thread while interception is suspended; destructor restores an
// unrestored capture
class DlssPipelineState final {
public:
    DlssPipelineState() = default;
    ~DlssPipelineState();
    DlssPipelineState(const DlssPipelineState&) = delete;
    DlssPipelineState& operator=(const DlssPipelineState&) = delete;

    [[nodiscard]] HRESULT save(ID3D11DeviceContext1* context) noexcept;
    void restore() noexcept;

private:
    template<class Shader>
    struct ShaderStage final {
        Microsoft::WRL::ComPtr<Shader> shader;
        std::array<Microsoft::WRL::ComPtr<ID3D11ClassInstance>, 256> instances;
        UINT instanceCount = 0;
        std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> buffers;
        std::array<UINT, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> firstConstants{};
        std::array<UINT, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> constantCounts{};
        std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> resources;
        std::array<Microsoft::WRL::ComPtr<ID3D11SamplerState>, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> samplers;
    };

    void release() noexcept;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    ShaderStage<ID3D11VertexShader> vertex_;
    ShaderStage<ID3D11HullShader> hull_;
    ShaderStage<ID3D11DomainShader> domain_;
    ShaderStage<ID3D11GeometryShader> geometry_;
    ShaderStage<ID3D11PixelShader> pixel_;
    ShaderStage<ID3D11ComputeShader> compute_;
    std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertices_;
    std::array<UINT, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> strides_{};
    std::array<UINT, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> offsets_{};
    Microsoft::WRL::ComPtr<ID3D11Buffer> indices_;
    DXGI_FORMAT indexFormat_ = DXGI_FORMAT_UNKNOWN;
    UINT indexOffset_ = 0;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> layout_;
    D3D11_PRIMITIVE_TOPOLOGY topology_ = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    std::array<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depthView_;
    std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, D3D11_1_UAV_SLOT_COUNT> outputUavs_;
    std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, D3D11_1_UAV_SLOT_COUNT> computeUavs_;
    UINT uavCount_ = 0;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blend_;
    std::array<FLOAT, 4> blendFactor_{};
    UINT sampleMask_ = 0;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depthState_;
    UINT stencilReference_ = 0;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;
    std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports_{};
    UINT viewportCount_ = 0;
    std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors_{};
    UINT scissorCount_ = 0;
    std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, D3D11_SO_BUFFER_SLOT_COUNT> streamOutput_;
    Microsoft::WRL::ComPtr<ID3D11Predicate> predicate_;
    BOOL predicateValue_ = FALSE;
};

}
