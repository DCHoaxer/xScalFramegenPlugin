#include "dlss/dlss_pipeline_state.hpp"

namespace fallout76::dlssFrameGen {
namespace {

template<class Interface, std::size_t Count>
void attach(std::array<Microsoft::WRL::ComPtr<Interface>, Count>& objects,
    const std::array<Interface*, Count>& pointers) noexcept
{
    for (std::size_t index = 0; index < Count; ++index)
        objects[index].Attach(pointers[index]);
}

template<class Interface, std::size_t Count>
std::array<Interface*, Count> pointers(
    const std::array<Microsoft::WRL::ComPtr<Interface>, Count>& objects) noexcept
{
    std::array<Interface*, Count> result{};
    for (std::size_t index = 0; index < Count; ++index)
        result[index] = objects[index].Get();
    return result;
}

}

DlssPipelineState::~DlssPipelineState()
{
    restore();
}

HRESULT DlssPipelineState::save(ID3D11DeviceContext1* context) noexcept
{
    if (context_)
        return E_UNEXPECTED;
    if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return E_INVALIDARG;
    context_ = context;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    uavCount_ = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1
        ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;

#define SAVE_SHADER_STAGE(stage, saved) \
    { \
        std::array<ID3D11ClassInstance*, 256> instances{}; \
        saved.instanceCount = static_cast<UINT>(instances.size()); \
        context->stage##GetShader(&saved.shader, instances.data(), &saved.instanceCount); \
        attach(saved.instances, instances); \
        std::array<ID3D11Buffer*, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> buffers{}; \
        context->stage##GetConstantBuffers1(0, static_cast<UINT>(buffers.size()), \
            buffers.data(), saved.firstConstants.data(), saved.constantCounts.data()); \
        attach(saved.buffers, buffers); \
        std::array<ID3D11ShaderResourceView*, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> resources{}; \
        context->stage##GetShaderResources(0, static_cast<UINT>(resources.size()), resources.data()); \
        attach(saved.resources, resources); \
        std::array<ID3D11SamplerState*, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> samplers{}; \
        context->stage##GetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data()); \
        attach(saved.samplers, samplers); \
    }
    SAVE_SHADER_STAGE(VS, vertex_)
    SAVE_SHADER_STAGE(HS, hull_)
    SAVE_SHADER_STAGE(DS, domain_)
    SAVE_SHADER_STAGE(GS, geometry_)
    SAVE_SHADER_STAGE(PS, pixel_)
    SAVE_SHADER_STAGE(CS, compute_)
#undef SAVE_SHADER_STAGE

    std::array<ID3D11Buffer*, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertices{};
    context->IAGetVertexBuffers(0, static_cast<UINT>(vertices.size()),
        vertices.data(), strides_.data(), offsets_.data());
    attach(vertices_, vertices);
    context->IAGetIndexBuffer(&indices_, &indexFormat_, &indexOffset_);
    context->IAGetInputLayout(&layout_);
    context->IAGetPrimitiveTopology(&topology_);
    std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
    std::array<ID3D11UnorderedAccessView*, D3D11_1_UAV_SLOT_COUNT> outputUavs{};
    context->OMGetRenderTargetsAndUnorderedAccessViews(static_cast<UINT>(targets.size()),
        targets.data(), &depthView_, 0, uavCount_, outputUavs.data());
    attach(targets_, targets);
    attach(outputUavs_, outputUavs);
    std::array<ID3D11UnorderedAccessView*, D3D11_1_UAV_SLOT_COUNT> computeUavs{};
    context->CSGetUnorderedAccessViews(0, uavCount_, computeUavs.data());
    attach(computeUavs_, computeUavs);
    context->OMGetBlendState(&blend_, blendFactor_.data(), &sampleMask_);
    context->OMGetDepthStencilState(&depthState_, &stencilReference_);
    context->RSGetState(&rasterizer_);
    viewportCount_ = static_cast<UINT>(viewports_.size());
    context->RSGetViewports(&viewportCount_, viewports_.data());
    scissorCount_ = static_cast<UINT>(scissors_.size());
    context->RSGetScissorRects(&scissorCount_, scissors_.data());
    std::array<ID3D11Buffer*, D3D11_SO_BUFFER_SLOT_COUNT> streamOutput{};
    context->SOGetTargets(static_cast<UINT>(streamOutput.size()), streamOutput.data());
    attach(streamOutput_, streamOutput);
    context->GetPredication(&predicate_, &predicateValue_);
    return S_OK;
}

void DlssPipelineState::restore() noexcept
{
    if (!context_)
        return;
    auto* context = context_.Get();

    // unbind the pass's bindings first, or an output that is still an input makes D3D11 null the
    // binding
    std::array<ID3D11ShaderResourceView*, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> emptyResources{};
    context->VSSetShaderResources(0, static_cast<UINT>(emptyResources.size()), emptyResources.data());
    context->HSSetShaderResources(0, static_cast<UINT>(emptyResources.size()), emptyResources.data());
    context->DSSetShaderResources(0, static_cast<UINT>(emptyResources.size()), emptyResources.data());
    context->GSSetShaderResources(0, static_cast<UINT>(emptyResources.size()), emptyResources.data());
    context->PSSetShaderResources(0, static_cast<UINT>(emptyResources.size()), emptyResources.data());
    context->CSSetShaderResources(0, static_cast<UINT>(emptyResources.size()), emptyResources.data());
    std::array<ID3D11UnorderedAccessView*, D3D11_1_UAV_SLOT_COUNT> emptyUavs{};
    std::array<UINT, D3D11_1_UAV_SLOT_COUNT> keepCounts;
    keepCounts.fill(UINT(-1));
    context->CSSetUnorderedAccessViews(0, uavCount_, emptyUavs.data(), keepCounts.data());
    context->OMSetRenderTargetsAndUnorderedAccessViews(
        0, nullptr, nullptr, 0, uavCount_, emptyUavs.data(), keepCounts.data());
    context->SOSetTargets(0, nullptr, nullptr);
    std::array<ID3D11Buffer*, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> emptyVertices{};
    std::array<UINT, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> zeros{};
    context->IASetVertexBuffers(0, static_cast<UINT>(emptyVertices.size()),
        emptyVertices.data(), zeros.data(), zeros.data());
    context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);

    const auto targets = pointers(targets_);
    const auto outputUavs = pointers(outputUavs_);
    UINT targetCount = 0;
    for (UINT index = 0; index < targets.size(); ++index) {
        if (targets[index])
            targetCount = index + 1;
    }
    // RTVs and pixel UAVs share slots; start UAVs after the last RTV and keep the original UAV
    // counters
    if (targetCount < uavCount_) {
        context->OMSetRenderTargetsAndUnorderedAccessViews(targetCount, targets.data(),
            depthView_.Get(), targetCount, uavCount_ - targetCount,
            outputUavs.data() + targetCount, keepCounts.data() + targetCount);
    } else {
        context->OMSetRenderTargets(targetCount, targets.data(), depthView_.Get());
    }
    const auto computeUavs = pointers(computeUavs_);
    context->CSSetUnorderedAccessViews(0, uavCount_, computeUavs.data(), keepCounts.data());
    const auto streamOutput = pointers(streamOutput_);
    std::array<UINT, D3D11_SO_BUFFER_SLOT_COUNT> appendOffsets;
    appendOffsets.fill(UINT(-1));
    // SOGetTargets gives no offsets; Append resumes each buffer's cursor. The TAA draw normally has
    // no SO targets.
    context->SOSetTargets(static_cast<UINT>(streamOutput.size()),
        streamOutput.data(), appendOffsets.data());

    const auto vertices = pointers(vertices_);
    context->IASetVertexBuffers(0, static_cast<UINT>(vertices.size()),
        vertices.data(), strides_.data(), offsets_.data());
    context->IASetIndexBuffer(indices_.Get(), indexFormat_, indexOffset_);
    context->IASetInputLayout(layout_.Get());
    context->IASetPrimitiveTopology(topology_);
    context->OMSetBlendState(blend_.Get(), blendFactor_.data(), sampleMask_);
    context->OMSetDepthStencilState(depthState_.Get(), stencilReference_);
    context->RSSetState(rasterizer_.Get());
    context->RSSetViewports(viewportCount_, viewports_.data());
    context->RSSetScissorRects(scissorCount_, scissors_.data());

#define RESTORE_SHADER_STAGE(stage, saved) \
    { \
        const auto instances = pointers(saved.instances); \
        context->stage##SetShader(saved.shader.Get(), instances.data(), saved.instanceCount); \
        const auto buffers = pointers(saved.buffers); \
        context->stage##SetConstantBuffers1(0, static_cast<UINT>(buffers.size()), buffers.data(), \
            saved.firstConstants.data(), saved.constantCounts.data()); \
        const auto resources = pointers(saved.resources); \
        context->stage##SetShaderResources(0, static_cast<UINT>(resources.size()), resources.data()); \
        const auto samplers = pointers(saved.samplers); \
        context->stage##SetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data()); \
    }
    RESTORE_SHADER_STAGE(VS, vertex_)
    RESTORE_SHADER_STAGE(HS, hull_)
    RESTORE_SHADER_STAGE(DS, domain_)
    RESTORE_SHADER_STAGE(GS, geometry_)
    RESTORE_SHADER_STAGE(PS, pixel_)
    RESTORE_SHADER_STAGE(CS, compute_)
#undef RESTORE_SHADER_STAGE
    context->SetPredication(predicate_.Get(), predicateValue_);
    release();
}

void DlssPipelineState::release() noexcept
{
    vertex_ = {};
    hull_ = {};
    domain_ = {};
    geometry_ = {};
    pixel_ = {};
    compute_ = {};
    vertices_ = {};
    indices_.Reset();
    layout_.Reset();
    targets_ = {};
    depthView_.Reset();
    outputUavs_ = {};
    computeUavs_ = {};
    blend_.Reset();
    depthState_.Reset();
    rasterizer_.Reset();
    streamOutput_ = {};
    predicate_.Reset();
    context_.Reset();
}

}
