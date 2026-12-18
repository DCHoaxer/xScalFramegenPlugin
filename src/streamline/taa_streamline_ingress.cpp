#include "streamline/taa_streamline_pass.hpp"
#include "streamline/taa_streamline_internal.hpp"

#include "platform/diagnostics.hpp"

#include <dxgi1_2.h>

#include <algorithm>
#include <array>

namespace fallout76::dlssFrameGen {
namespace {

constexpr UINT depthConversionThreads = 8;

struct ComputeShaderBindings final {
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
    std::array<Microsoft::WRL::ComPtr<ID3D11ClassInstance>,
        D3D11_SHADER_MAX_INTERFACES> classInstances;
    UINT classInstanceCount = 0;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> shaderResource;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> unorderedAccess;
};

ComputeShaderBindings readComputeShaderBindings(ID3D11DeviceContext* context) noexcept
{
    ComputeShaderBindings bindings;
    ID3D11ComputeShader* shader = nullptr;
    std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> classInstances{};
    bindings.classInstanceCount = static_cast<UINT>(classInstances.size());
    context->CSGetShader(
        &shader, classInstances.data(), &bindings.classInstanceCount);
    bindings.shader.Attach(shader);
    for (UINT index = 0; index < bindings.classInstanceCount; ++index)
        bindings.classInstances[index].Attach(classInstances[index]);

    ID3D11ShaderResourceView* shaderResource = nullptr;
    context->CSGetShaderResources(0, 1, &shaderResource);
    bindings.shaderResource.Attach(shaderResource);
    ID3D11UnorderedAccessView* unorderedAccess = nullptr;
    context->CSGetUnorderedAccessViews(0, 1, &unorderedAccess);
    bindings.unorderedAccess.Attach(unorderedAccess);
    return bindings;
}

void restoreComputeShaderBindings(
    ID3D11DeviceContext* context,
    const ComputeShaderBindings& bindings) noexcept
{
    std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> classInstances{};
    for (UINT index = 0; index < bindings.classInstanceCount; ++index)
        classInstances[index] = bindings.classInstances[index].Get();
    context->CSSetShader(
        bindings.shader.Get(), classInstances.data(), bindings.classInstanceCount);
    ID3D11ShaderResourceView* shaderResource = bindings.shaderResource.Get();
    context->CSSetShaderResources(0, 1, &shaderResource);
    ID3D11UnorderedAccessView* unorderedAccess = bindings.unorderedAccess.Get();
    context->CSSetUnorderedAccessViews(0, 1, &unorderedAccess, nullptr);
}

}

HRESULT TaaStreamlinePass::createSharedFence(
    Microsoft::WRL::ComPtr<ID3D12Fence>& d3d12Fence,
    Microsoft::WRL::ComPtr<ID3D11Fence>& d3d11Fence) noexcept
{
    if (d3d12Device_ == nullptr || d3d11Device5_ == nullptr)
        return E_INVALIDARG;
    Microsoft::WRL::ComPtr<ID3D12Fence> createdD3d12;
    HRESULT result = d3d12Device_->CreateFence(
        0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&createdD3d12));
    if (FAILED(result))
        return result;

    HANDLE sharedHandle = nullptr;
    result = d3d12Device_->CreateSharedHandle(
        createdD3d12.Get(), nullptr, GENERIC_ALL, nullptr, &sharedHandle);
    if (FAILED(result))
        return result;
    Microsoft::WRL::ComPtr<ID3D11Fence> createdD3d11;
    result = d3d11Device5_->OpenSharedFence(
        sharedHandle, IID_PPV_ARGS(&createdD3d11));
    CloseHandle(sharedHandle);
    if (FAILED(result))
        return result;

    d3d12Fence = std::move(createdD3d12);
    d3d11Fence = std::move(createdD3d11);
    return S_OK;
}

HRESULT TaaStreamlinePass::createIngressTexture(
    const D3D11_TEXTURE2D_DESC& description,
    IngressTexture& texture) noexcept
{
    if (texture.d3d11Resource != nullptr &&
        sameTextureDescription(texture.description, description)) {
        return S_OK;
    }
    if (d3d11Device_ == nullptr || d3d12Device_ == nullptr ||
        description.Width == 0 || description.Height == 0 ||
        description.MipLevels == 0 || description.ArraySize == 0) {
        return E_INVALIDARG;
    }

    D3D11_TEXTURE2D_DESC sharedDescription = description;
    sharedDescription.Usage = D3D11_USAGE_DEFAULT;
    sharedDescription.CPUAccessFlags = 0;
    sharedDescription.MiscFlags =
        D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    IngressTexture created;
    HRESULT result = d3d11Device_->CreateTexture2D(
        &sharedDescription, nullptr, &created.d3d11Resource);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating a D3D11 Frame Generation ingress texture", result);
        return result;
    }

    if ((sharedDescription.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0) {
        result = d3d11Device_->CreateUnorderedAccessView(
            created.d3d11Resource.Get(), nullptr, &created.d3d11UnorderedAccess);
        if (FAILED(result)) {
            diagnostics::writeError(
                L"Creating a Frame Generation ingress unordered-access view", result);
            return result;
        }
    }

    Microsoft::WRL::ComPtr<IDXGIResource1> dxgiResource;
    result = created.d3d11Resource.As(&dxgiResource);
    if (FAILED(result)) {
        diagnostics::writeError(L"Querying a Frame Generation ingress DXGI resource", result);
        return result;
    }
    HANDLE sharedHandle = nullptr;
    result = dxgiResource->CreateSharedHandle(
        nullptr,
        DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
        nullptr,
        &sharedHandle);
    if (FAILED(result)) {
        diagnostics::writeError(L"Exporting a D3D11 Frame Generation ingress texture", result);
        return result;
    }
    result = d3d12Device_->OpenSharedHandle(
        sharedHandle, IID_PPV_ARGS(&created.d3d12Resource));
    CloseHandle(sharedHandle);
    if (FAILED(result)) {
        diagnostics::writeError(L"Opening a Frame Generation ingress texture on D3D12", result);
        return result;
    }

    created.description = description;
    texture = std::move(created);
    return S_OK;
}

HRESULT TaaStreamlinePass::waitForD3d11Copies() noexcept
{
    if (d3d11Device_ == nullptr || immediateContext_ == nullptr)
        return E_UNEXPECTED;
    D3D11_QUERY_DESC description{};
    description.Query = D3D11_QUERY_EVENT;
    Microsoft::WRL::ComPtr<ID3D11Query> query;
    HRESULT result = d3d11Device_->CreateQuery(&description, &query);
    if (FAILED(result))
        return result;
    immediateContext_->End(query.Get());
    immediateContext_->Flush();

    const ULONGLONG started = GetTickCount64();
    for (;;) {
        result = immediateContext_->GetData(query.Get(), nullptr, 0, 0);
        if (result == S_OK)
            return S_OK;
        if (FAILED(result))
            return result;
        if (GetTickCount64() - started >= 5000)
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        Sleep(1);
    }
}

HRESULT TaaStreamlinePass::waitForIngressRelease(UINT64 value) noexcept
{
    if (value == 0)
        return S_OK;
    if (releaseFenceD3d12_ == nullptr || releaseEvent_ == nullptr || d3d12Device_ == nullptr)
        return E_UNEXPECTED;

    const ULONGLONG started = GetTickCount64();
    bool registered = false;
    for (;;) {
        const UINT64 completed = releaseFenceD3d12_->GetCompletedValue();
        if (completed == (std::numeric_limits<UINT64>::max)()) {
            const HRESULT reason = d3d12Device_->GetDeviceRemovedReason();
            return FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED;
        }
        if (completed >= value)
            return S_OK;
        const ULONGLONG elapsed = GetTickCount64() - started;
        if (elapsed >= 5000)
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        if (!registered) {
            const HRESULT result = releaseFenceD3d12_->SetEventOnCompletion(
                value, releaseEvent_);
            if (FAILED(result))
                return result;
            registered = true;
        }
        const DWORD remaining = 5000 - static_cast<DWORD>(elapsed);
        const DWORD waitResult = WaitForSingleObject(releaseEvent_, remaining);
        if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_TIMEOUT)
            continue;
        if (waitResult == WAIT_FAILED)
            return HRESULT_FROM_WIN32(GetLastError());
        return E_FAIL;
    }
}

bool TaaStreamlinePass::hudlessColorRequired() const noexcept
{
    return backend_ == UpscalerBackend::fsr || directFrameGeneration_ ||
        frameGenerationSettingsUiRecomposition_;
}

HRESULT TaaStreamlinePass::prepareIngressSlot(
    const D3D11_TEXTURE2D_DESC& depthDescription,
    const D3D11_TEXTURE2D_DESC& motionDescription) noexcept
{
    if (immediateContext4_ == nullptr || nextIngressSlot_ >= ingressSlots_.size())
        return E_UNEXPECTED;
    IngressSlot& slot = ingressSlots_[nextIngressSlot_];

    // R24G8_TYPELESS can't cross the D3D11/D3D12 share, so depth is sampled into a single-channel copy
    D3D11_TEXTURE2D_DESC sharedDepthDescription{};
    sharedDepthDescription.Width = depthDescription.Width;
    sharedDepthDescription.Height = depthDescription.Height;
    sharedDepthDescription.MipLevels = 1;
    sharedDepthDescription.ArraySize = 1;
    sharedDepthDescription.Format = DXGI_FORMAT_R32_FLOAT;
    sharedDepthDescription.SampleDesc.Count = 1;
    sharedDepthDescription.BindFlags =
        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    D3D11_TEXTURE2D_DESC sharedMotionDescription = motionDescription;
    sharedMotionDescription.BindFlags = 0;

    D3D11_TEXTURE2D_DESC hudLessDescription{};
    hudLessDescription.Width = targetWidth_;
    hudLessDescription.Height = targetHeight_;
    hudLessDescription.MipLevels = 1;
    hudLessDescription.ArraySize = 1;
    hudLessDescription.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    hudLessDescription.SampleDesc.Count = 1;

    const bool descriptionsChanged =
        (slot.depth.d3d11Resource != nullptr &&
         !sameTextureDescription(slot.depth.description, sharedDepthDescription)) ||
        (slot.motionVectors.d3d11Resource != nullptr &&
         !sameTextureDescription(slot.motionVectors.description, sharedMotionDescription)) ||
        (slot.hudLessColor.d3d11Resource != nullptr &&
         !sameTextureDescription(slot.hudLessColor.description, hudLessDescription)) ||
        (!hudlessColorRequired() && slot.hudLessColor.d3d11Resource != nullptr);
    if (descriptionsChanged) {
        HRESULT result = waitForIngressRelease(slot.releaseValue);
        if (SUCCEEDED(result))
            result = waitForD3d11Copies();
        if (FAILED(result))
            return result;
        slot.releaseValue = 0;
        ingressCopiesQueued_ = false;
        if (!hudlessColorRequired())
            slot.hudLessColor = {};
    }

    HRESULT result = createIngressTexture(sharedDepthDescription, slot.depth);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the Frame Generation depth ingress", result);
        return result;
    }
    result = createIngressTexture(sharedMotionDescription, slot.motionVectors);
    if (FAILED(result)) {
        diagnostics::writeError(L"Creating the Frame Generation motion ingress", result);
        return result;
    }
    if (hudlessColorRequired()) {
        result = createIngressTexture(hudLessDescription, slot.hudLessColor);
        if (FAILED(result)) {
            diagnostics::writeError(L"Creating the Frame Generation HUD-free ingress", result);
            return result;
        }
    }

    if (slot.releaseValue != 0) {
        result = immediateContext4_->Wait(releaseFenceD3d11_.Get(), slot.releaseValue);
        if (FAILED(result))
            return result;
    }
    currentIngressSlot_ = nextIngressSlot_;
    return S_OK;
}

HRESULT TaaStreamlinePass::retireIngress() noexcept
{
    if (ingressCopiesQueued_) {
        const HRESULT result = waitForD3d11Copies();
        if (FAILED(result))
            return result;
        ingressCopiesQueued_ = false;
    }
    currentIngressSlot_ = ingressSlotCount;
    UINT64 lastReleaseValue = 0;
    for (const IngressSlot& slot : ingressSlots_)
        lastReleaseValue = (std::max)(lastReleaseValue, slot.releaseValue);
    return waitForIngressRelease(lastReleaseValue);
}

void TaaStreamlinePass::clearIngress() noexcept
{
    for (IngressSlot& slot : ingressSlots_)
        slot = {};
    currentIngressSlot_ = ingressSlotCount;
    nextIngressSlot_ = 0;
    ingressCopiesQueued_ = false;
}

HRESULT TaaStreamlinePass::copyDepthAndMotion(
    ID3D11ShaderResourceView* depth,
    const D3D11_TEXTURE2D_DESC& depthDescription,
    ID3D11Resource* motion,
    const D3D11_TEXTURE2D_DESC& motionDescription) noexcept
{
    if (depth == nullptr || motion == nullptr || depthConversionShader_ == nullptr)
        return E_INVALIDARG;
    HRESULT result = prepareIngressSlot(depthDescription, motionDescription);
    if (FAILED(result))
        return result;
    IngressSlot& slot = ingressSlots_[currentIngressSlot_];
    if (slot.depth.d3d11UnorderedAccess == nullptr)
        return E_UNEXPECTED;

    const ComputeShaderBindings bindings = readComputeShaderBindings(immediateContext_.Get());
    immediateContext_->CSSetShader(depthConversionShader_.Get(), nullptr, 0);
    immediateContext_->CSSetShaderResources(0, 1, &depth);
    ID3D11UnorderedAccessView* convertedDepth = slot.depth.d3d11UnorderedAccess.Get();
    immediateContext_->CSSetUnorderedAccessViews(0, 1, &convertedDepth, nullptr);
    immediateContext_->Dispatch(
        (depthDescription.Width + depthConversionThreads - 1) / depthConversionThreads,
        (depthDescription.Height + depthConversionThreads - 1) / depthConversionThreads,
        1);
    ID3D11ShaderResourceView* noShaderResource = nullptr;
    immediateContext_->CSSetShaderResources(0, 1, &noShaderResource);
    ID3D11UnorderedAccessView* noUnorderedAccess = nullptr;
    immediateContext_->CSSetUnorderedAccessViews(0, 1, &noUnorderedAccess, nullptr);
    restoreComputeShaderBindings(immediateContext_.Get(), bindings);

    immediateContext_->CopyResource(slot.motionVectors.d3d11Resource.Get(), motion);
    ingressCopiesQueued_ = true;
    return S_OK;
}

}
