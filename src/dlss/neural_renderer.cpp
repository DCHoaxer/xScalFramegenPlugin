#include "dlss/neural_renderer.hpp"

#include "dlss/ngx_d3d12_session.hpp"
#include "platform/diagnostics.hpp"
#include "platform/module.hpp"

#include <array>
#include <cstdint>
#include <new>
#include <string>
#include <utility>

#include <d3d12.h>
#pragma warning(push, 0)
#include <nvsdk_ngx.h>
#pragma warning(pop)

#include "neural_gamma_shader.hpp"

namespace fallout76::dlssFrameGen {

namespace {

// NX project identity, shared with the D3D11 NGX session
constexpr char kNgxProjectId[] = "6c9d2f90-89fd-4b20-a2b5-01790a826bc6";
// app ID the neural runtime is initialized with; its own exported identity (0x0E658703) is not used
constexpr std::uintptr_t kNeuralApplicationId = 0x0876232C;
constexpr std::uintptr_t kNeuralFeature = 18;
// see shaders/neural_gamma.hlsl
constexpr float kEncodeExponent = 1.0f / 2.2f;
constexpr float kDecodeExponent = 2.2f;

using BridgeCall = std::intptr_t(__cdecl*)(void*, std::uintptr_t, std::uintptr_t,
    std::uintptr_t, std::uintptr_t, std::uintptr_t);

// the four subrect parameter names of one resource, so evaluate() builds no strings
struct SubrectKeys final {
    const char* baseX;
    const char* baseY;
    const char* width;
    const char* height;
};
constexpr SubrectKeys colorSubrect{"DLSSNR.ColorSubrectBaseX", "DLSSNR.ColorSubrectBaseY",
    "DLSSNR.ColorSubrectWidth", "DLSSNR.ColorSubrectHeight"};
constexpr SubrectKeys outputSubrect{"DLSSNR.OutputSubrectBaseX", "DLSSNR.OutputSubrectBaseY",
    "DLSSNR.OutputSubrectWidth", "DLSSNR.OutputSubrectHeight"};
constexpr SubrectKeys motionSubrect{"DLSSNR.MVecSubrectBaseX", "DLSSNR.MVecSubrectBaseY",
    "DLSSNR.MVecSubrectWidth", "DLSSNR.MVecSubrectHeight"};
constexpr SubrectKeys depthSubrect{"DLSSNR.DepthSubrectBaseX", "DLSSNR.DepthSubrectBaseY",
    "DLSSNR.DepthSubrectWidth", "DLSSNR.DepthSubrectHeight"};

bool ngxSucceeded(std::uint32_t result) noexcept
{
    return (result & 0xFFF00000U) != static_cast<std::uint32_t>(NVSDK_NGX_Result_Fail);
}

HRESULT ngxResult(const wchar_t* operation, std::intptr_t value) noexcept
{
    const auto result = static_cast<std::uint32_t>(value);
    if (ngxSucceeded(result))
        return S_OK;
    diagnostics::writeFormat(L"DLSS 5: %s failed (NGX 0x%08X)", operation, result);
    return E_FAIL;
}

std::wstring existingFile(std::initializer_list<std::wstring> candidates) noexcept
{
    for (const std::wstring& candidate : candidates) {
        const DWORD attributes = GetFileAttributesW(candidate.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            return candidate;
    }
    return {};
}

void transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after, std::array<D3D12_RESOURCE_BARRIER, 4>& barriers, UINT& count) noexcept
{
    D3D12_RESOURCE_BARRIER& barrier = barriers[count++];
    barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
}

}

struct NeuralRenderer::Implementation final {
    HMODULE bridge = nullptr;
    HMODULE runtime = nullptr;
    BridgeCall call = nullptr;
    void* initExt = nullptr;
    void* populateParameters = nullptr;
    void* createFeature = nullptr;
    void* evaluateFeature = nullptr;
    void* releaseFeature = nullptr;
    std::wstring runtimePath;
    bool coreInitialized = false;
    bool runtimeInitialized = false;
    NVSDK_NGX_Parameter* parameters = nullptr;
    NVSDK_NGX_Handle* feature = nullptr;
    UINT width = 0;
    UINT height = 0;
    UINT guideWidth = 0;
    UINT guideHeight = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> gammaShader;
    Microsoft::WRL::ComPtr<ID3D11Buffer> gammaConstants;
    // decoded neural output, read by passes after DLSS
    Microsoft::WRL::ComPtr<ID3D11Texture2D> decoded;

    std::intptr_t invoke(void* function, std::uintptr_t first = 0, std::uintptr_t second = 0,
        std::uintptr_t third = 0, std::uintptr_t fourth = 0, std::uintptr_t fifth = 0) const noexcept
    {
        return call(function, first, second, third, fourth, fifth);
    }
};

NeuralRenderer::NeuralRenderer() = default;

NeuralRenderer::~NeuralRenderer()
{
    shutdown();
}

const std::wstring& NeuralRenderer::runtimePath() noexcept
{
    // built from the plugin dir; upscalersDirectory() extracts the runtime pack on first call
    static const std::wstring path = existingFile(
        {moduleDirectory() + L"\\upscalers\\dlss_nr\\nvngx_dlssnr.dll"});
    return path;
}

HRESULT NeuralRenderer::initialize(ID3D11Device* device) noexcept
{
    if (implementation_ != nullptr && implementation_->runtimeInitialized)
        return S_OK;
    if (device == nullptr)
        return E_INVALIDARG;
    shutdown();
    implementation_.reset(new (std::nothrow) Implementation);
    if (implementation_ == nullptr)
        return E_OUTOFMEMORY;
    Implementation& neural = *implementation_;

    neural.runtimePath = runtimePath();
    const std::wstring bridgePath = existingFile({upscalersDirectory() + L"\\dlss_nr\\nvngx.dll"});
    if (neural.runtimePath.empty() || bridgePath.empty()) {
        diagnostics::writeFormat(L"DLSS 5: %s not found; place nvngx_dlssnr.dll in Plugins\\upscalers\\dlss_nr",
            neural.runtimePath.empty() ? L"nvngx_dlssnr.dll" : L"the nvngx.dll bridge");
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }
    neural.bridge = LoadLibraryExW(bridgePath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    neural.runtime = LoadLibraryExW(neural.runtimePath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (neural.bridge == nullptr || neural.runtime == nullptr) {
        const HRESULT result = HRESULT_FROM_WIN32(GetLastError());
        diagnostics::writeError(L"DLSS 5: loading the neural renderer", result);
        return result;
    }
    neural.call = reinterpret_cast<BridgeCall>(GetProcAddress(neural.bridge, "XScalNgxCall"));
    neural.initExt = reinterpret_cast<void*>(GetProcAddress(neural.runtime, "NVSDK_NGX_D3D12_Init_Ext"));
    neural.populateParameters = reinterpret_cast<void*>(
        GetProcAddress(neural.runtime, "NVSDK_NGX_D3D12_PopulateParameters_Impl"));
    neural.createFeature = reinterpret_cast<void*>(GetProcAddress(neural.runtime, "NVSDK_NGX_D3D12_CreateFeature"));
    neural.evaluateFeature = reinterpret_cast<void*>(
        GetProcAddress(neural.runtime, "NVSDK_NGX_D3D12_EvaluateFeature"));
    neural.releaseFeature = reinterpret_cast<void*>(
        GetProcAddress(neural.runtime, "NVSDK_NGX_D3D12_ReleaseFeature"));
    if (neural.call == nullptr || neural.initExt == nullptr || neural.populateParameters == nullptr ||
        neural.createFeature == nullptr || neural.evaluateFeature == nullptr || neural.releaseFeature == nullptr) {
        diagnostics::write(L"DLSS 5: the neural renderer or bridge lacks a required export");
        return E_NOINTERFACE;
    }

    HRESULT result = device->CreateComputeShader(neuralGammaShaderBytecode,
        sizeof(neuralGammaShaderBytecode), nullptr, &neural.gammaShader);
    if (SUCCEEDED(result)) {
        D3D11_BUFFER_DESC bufferDescription{};
        bufferDescription.ByteWidth = 16;
        bufferDescription.Usage = D3D11_USAGE_DEFAULT;
        bufferDescription.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        result = device->CreateBuffer(&bufferDescription, nullptr, &neural.gammaConstants);
    }
    if (FAILED(result)) {
        diagnostics::writeError(L"DLSS 5: creating the gamma shader", result);
        return result;
    }
    result = interop_.initialize(device);
    if (FAILED(result)) {
        diagnostics::writeError(L"DLSS 5: creating the D3D12 device", result);
        return result;
    }
    // driver NGX core gives the parameter object. D3D12CreateDevice returned the device direct Frame
    // Generation uses, so the session is shared. If this opens first it also sets the DLSS-G search
    // path.
    const std::wstring dataDirectory = moduleDirectory();
    const std::wstring frameGenerationDirectory = upscalersDirectory() + L"\\dlssg";
    const wchar_t* paths[] = {frameGenerationDirectory.c_str()};
    NVSDK_NGX_FeatureCommonInfo information{};
    information.PathListInfo.Path = paths;
    information.PathListInfo.Length = 1;
    result = ngxResult(L"D3D12 NGX initialization", ngxD3D12Session::acquire(interop_.device(),
        kNgxProjectId, "1.0.0", dataDirectory.c_str(), &information));
    if (FAILED(result))
        return result;
    neural.coreInitialized = true;
    result = ngxResult(L"D3D12 GetCapabilityParameters",
        NVSDK_NGX_D3D12_GetCapabilityParameters(&neural.parameters));
    if (FAILED(result))
        return result;

    result = ngxResult(L"neural renderer Init_Ext", neural.invoke(neural.initExt, kNeuralApplicationId,
        reinterpret_cast<std::uintptr_t>(neural.runtimePath.c_str()),
        reinterpret_cast<std::uintptr_t>(interop_.device()), NVSDK_NGX_Version_API, 0));
    if (FAILED(result))
        return result;
    neural.runtimeInitialized = true;
    result = ngxResult(L"neural renderer PopulateParameters",
        neural.invoke(neural.populateParameters, reinterpret_cast<std::uintptr_t>(neural.parameters)));
    if (FAILED(result))
        return result;
    diagnostics::writeFormat(L"DLSS 5: neural renderer %s initialized", neural.runtimePath.c_str());
    return S_OK;
}

HRESULT NeuralRenderer::createFeature(ID3D11DeviceContext* context, const Frame& frame,
    DXGI_FORMAT format) noexcept
{
    Implementation& neural = *implementation_;
    releaseFeature();
    NVSDK_NGX_Parameter* parameters = neural.parameters;
    // Reset drops the callbacks PopulateParameters installs, so install them again
    parameters->Reset();
    HRESULT result = ngxResult(L"neural renderer PopulateParameters",
        neural.invoke(neural.populateParameters, reinterpret_cast<std::uintptr_t>(parameters)));
    if (FAILED(result))
        return result;
    // creation (RVA 0x17E20 in 310.8) reads only node masks, DLSSNR.Width/Height and the preset;
    // style and strengths are read per evaluation
    parameters->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1U);
    parameters->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1U);
    parameters->Set("DLSSNR.Width", frame.width);
    parameters->Set("DLSSNR.Height", frame.height);
    // preset picks the network weights; 0 is the runtime default
    parameters->Set("DLSSNR.Hint.Render.Preset", 0);

    ID3D12GraphicsCommandList* commandList = nullptr;
    result = interop_.begin(&commandList);
    if (FAILED(result))
        return result;
    NVSDK_NGX_Handle* feature = nullptr;
    result = ngxResult(L"neural renderer CreateFeature", neural.invoke(neural.createFeature,
        reinterpret_cast<std::uintptr_t>(commandList), kNeuralFeature,
        reinterpret_cast<std::uintptr_t>(parameters), reinterpret_cast<std::uintptr_t>(&feature)));
    if (FAILED(result) || feature == nullptr) {
        interop_.abandon();
        return FAILED(result) ? result : E_FAIL;
    }
    result = interop_.submit(context);
    if (FAILED(result)) {
        neural.feature = feature;
        return result;
    }
    // feature creation finishes on the GPU before the first evaluation
    interop_.waitIdle();
    neural.feature = feature;
    neural.width = frame.width;
    neural.height = frame.height;
    neural.guideWidth = frame.guideWidth;
    neural.guideHeight = frame.guideHeight;
    neural.format = format;
    diagnostics::writeFormat(L"DLSS 5: created feature %ux%u", frame.width, frame.height);
    return S_OK;
}

HRESULT NeuralRenderer::evaluate(ID3D11DeviceContext* context, const Frame& frame,
    ID3D11Texture2D** output) noexcept
{
    if (output == nullptr)
        return E_POINTER;
    *output = nullptr;
    if (implementation_ == nullptr || !implementation_->runtimeInitialized)
        return E_UNEXPECTED;
    if (context == nullptr || frame.color == nullptr || frame.depth == nullptr ||
        frame.motion == nullptr || frame.width == 0 || frame.height == 0 ||
        frame.guideWidth == 0 || frame.guideHeight == 0 ||
        frame.guideWidth > frame.width || frame.guideHeight > frame.height)
        return E_INVALIDARG;
    Implementation& neural = *implementation_;
    D3D11_TEXTURE2D_DESC colorDescription{};
    frame.color->GetDesc(&colorDescription);
    D3D11_TEXTURE2D_DESC depthDescription{};
    frame.depth->GetDesc(&depthDescription);
    D3D11_TEXTURE2D_DESC motionDescription{};
    frame.motion->GetDesc(&motionDescription);
    HRESULT result = interop_.prepare(frame.width, frame.height, colorDescription.Format, true, color_);
    if (SUCCEEDED(result))
        result = interop_.prepare(frame.guideWidth, frame.guideHeight, depthDescription.Format, false, depth_);
    if (SUCCEEDED(result))
        result = interop_.prepare(frame.guideWidth, frame.guideHeight, motionDescription.Format, false, motion_);
    if (SUCCEEDED(result))
        result = interop_.prepare(frame.width, frame.height, colorDescription.Format, true, output_);
    if (FAILED(result))
        return result;
    bool reset = frame.reset;
    if (neural.feature == nullptr || neural.width != frame.width || neural.height != frame.height ||
        neural.guideWidth != frame.guideWidth || neural.guideHeight != frame.guideHeight ||
        neural.format != colorDescription.Format) {
        result = createFeature(context, frame, colorDescription.Format);
        if (FAILED(result))
            return result;
        reset = true;
    }

    result = applyGamma(context, frame.color, color_.d3d11.Get(), frame.width, frame.height,
        kEncodeExponent, encodeViews_);
    if (FAILED(result))
        return result;
    context->CopyResource(depth_.d3d11.Get(), frame.depth);
    context->CopyResource(motion_.d3d11.Get(), frame.motion);

    // eval parser (RVA 0x19F30) reads only DLSSNR.* keys, one getter type each: int for
    // flags/subrects, uint for Style, float for strengths and motion scale
    NVSDK_NGX_Parameter* parameters = neural.parameters;
    parameters->Set("DLSSNR.Color", color_.d3d12.Get());
    parameters->Set("DLSSNR.Output", output_.d3d12.Get());
    parameters->Set("DLSSNR.Depth", depth_.d3d12.Get());
    parameters->Set("DLSSNR.MVec", motion_.d3d12.Get());
    parameters->Set("DLSSNR.ControlMask", static_cast<ID3D12Resource*>(nullptr));
    const struct {
        SubrectKeys keys;
        UINT width;
        UINT height;
    } subrects[]{
        {colorSubrect, frame.width, frame.height},
        {outputSubrect, frame.width, frame.height},
        {motionSubrect, frame.guideWidth, frame.guideHeight},
        {depthSubrect, frame.guideWidth, frame.guideHeight},
    };
    for (const auto& subrect : subrects) {
        parameters->Set(subrect.keys.baseX, 0);
        parameters->Set(subrect.keys.baseY, 0);
        parameters->Set(subrect.keys.width, static_cast<int>(subrect.width));
        parameters->Set(subrect.keys.height, static_cast<int>(subrect.height));
    }
    parameters->Set("DLSSNR.Enabled", 1);
    parameters->Set("DLSSNR.Reset", reset ? 1 : 0);
    parameters->Set("DLSSNR.DepthInverted", frame.depthInverted ? 1 : 0);
    // runtime multiplies vectors by MVecScale / MVecSubrectWidth (and height), so the scale is in
    // motion-texture pixels
    parameters->Set("DLSSNR.MVecScaleX", frame.motionScaleX);
    parameters->Set("DLSSNR.MVecScaleY", frame.motionScaleY);
    parameters->Set("DLSSNR.Style", frame.settings.style);
    parameters->Set("DLSSNR.Intensity", frame.settings.intensity);
    parameters->Set("DLSSNR.LocalToneStrength", frame.settings.localTone);
    parameters->Set("DLSSNR.LocalStructureStrength", frame.settings.localStructure);
    // skin and local structure only apply while UseAutoMask is nonzero
    parameters->Set("DLSSNR.SkinStructureStrength", frame.settings.skinStructure);
    parameters->Set("DLSSNR.UseAutoMask", 1);
    parameters->Set("DLSSNR.UICorrection", 0);

    ID3D12GraphicsCommandList* commandList = nullptr;
    result = interop_.begin(&commandList);
    if (FAILED(result))
        return result;
    std::array<D3D12_RESOURCE_BARRIER, 4> barriers{};
    UINT count = 0;
    for (ID3D12Resource* input : {color_.d3d12.Get(), depth_.d3d12.Get(), motion_.d3d12.Get()})
        transition(input, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, barriers, count);
    transition(output_.d3d12.Get(), D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, barriers, count);
    commandList->ResourceBarrier(count, barriers.data());
    result = ngxResult(L"neural renderer EvaluateFeature", neural.invoke(neural.evaluateFeature,
        reinterpret_cast<std::uintptr_t>(commandList), reinterpret_cast<std::uintptr_t>(neural.feature),
        reinterpret_cast<std::uintptr_t>(parameters), 0));
    if (FAILED(result)) {
        interop_.abandon();
        return result;
    }
    count = 0;
    for (ID3D12Resource* input : {color_.d3d12.Get(), depth_.d3d12.Get(), motion_.d3d12.Get()})
        transition(input, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON, barriers, count);
    transition(output_.d3d12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_COMMON, barriers, count);
    commandList->ResourceBarrier(count, barriers.data());
    result = interop_.submit(context);
    if (FAILED(result))
        return result;
    D3D11_TEXTURE2D_DESC decodedDescription{};
    if (neural.decoded != nullptr)
        neural.decoded->GetDesc(&decodedDescription);
    if (neural.decoded == nullptr || decodedDescription.Width != frame.width ||
        decodedDescription.Height != frame.height || decodedDescription.Format != colorDescription.Format) {
        neural.decoded.Reset();
        D3D11_TEXTURE2D_DESC description = colorDescription;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.SampleDesc = {1, 0};
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        description.CPUAccessFlags = 0;
        description.MiscFlags = 0;
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        result = device->CreateTexture2D(&description, nullptr, &neural.decoded);
        if (FAILED(result))
            return result;
    }
    result = applyGamma(context, output_.d3d11.Get(), neural.decoded.Get(), frame.width, frame.height,
        kDecodeExponent, decodeViews_);
    if (FAILED(result))
        return result;
    *output = neural.decoded.Get();
    return S_OK;
}

HRESULT NeuralRenderer::applyGamma(ID3D11DeviceContext* context, ID3D11Texture2D* source,
    ID3D11Texture2D* target, UINT width, UINT height, float exponent, GammaViews& views) noexcept
{
    Implementation& neural = *implementation_;
    if (views.source.Get() != source || views.target.Get() != target) {
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        GammaViews created;
        HRESULT result = device->CreateShaderResourceView(source, nullptr, &created.sourceView);
        if (SUCCEEDED(result))
            result = device->CreateUnorderedAccessView(target, nullptr, &created.targetView);
        if (FAILED(result)) {
            diagnostics::writeError(L"DLSS 5: creating the gamma views", result);
            return result;
        }
        created.source = source;
        created.target = target;
        views = std::move(created);
    }
    struct {
        UINT width;
        UINT height;
        float exponent;
        float unused;
    } constants{width, height, exponent, 0.0f};
    context->UpdateSubresource(neural.gammaConstants.Get(), 0, nullptr, &constants, 0, 0);
    ID3D11Buffer* buffer = neural.gammaConstants.Get();
    ID3D11ShaderResourceView* sourceBinding = views.sourceView.Get();
    ID3D11UnorderedAccessView* targetBinding = views.targetView.Get();
    context->CSSetShader(neural.gammaShader.Get(), nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &buffer);
    context->CSSetShaderResources(0, 1, &sourceBinding);
    context->CSSetUnorderedAccessViews(0, 1, &targetBinding, nullptr);
    context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    buffer = nullptr;
    sourceBinding = nullptr;
    targetBinding = nullptr;
    context->CSSetShaderResources(0, 1, &sourceBinding);
    context->CSSetUnorderedAccessViews(0, 1, &targetBinding, nullptr);
    context->CSSetConstantBuffers(0, 1, &buffer);
    context->CSSetShader(nullptr, nullptr, 0);
    return S_OK;
}

void NeuralRenderer::releaseFeature() noexcept
{
    if (implementation_ == nullptr || implementation_->feature == nullptr)
        return;
    Implementation& neural = *implementation_;
    interop_.waitIdle();
    static_cast<void>(ngxResult(L"neural renderer ReleaseFeature",
        neural.invoke(neural.releaseFeature, reinterpret_cast<std::uintptr_t>(neural.feature))));
    neural.feature = nullptr;
}

void NeuralRenderer::shutdown() noexcept
{
    if (implementation_ == nullptr)
        return;
    releaseFeature();
    // neural Shutdown1 is not called, it can block after a rejected evaluation. Runtime and bridge
    // stay loaded; only the driver core session we opened ends.
    if (implementation_->parameters != nullptr)
        static_cast<void>(NVSDK_NGX_D3D12_DestroyParameters(implementation_->parameters));
    if (implementation_->coreInitialized)
        ngxD3D12Session::release(interop_.device());
    encodeViews_ = {};
    decodeViews_ = {};
    for (D3D12Interop::SharedTexture* texture : {&color_, &depth_, &motion_, &output_})
        interop_.release(*texture);
    interop_.shutdown();
    implementation_.reset();
}


}
