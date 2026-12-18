#include "upscaling/fsr_upscaler.hpp"

#include "platform/diagnostics.hpp"
#include "platform/module.hpp"

#include "fsr/fsr_api.hpp"

#include <api/include/dx12/ffx_api_dx12.h>
#include <upscalers/include/ffx_upscale.h>

#include <cmath>
#include <cstring>
#include <new>
#include <string>

namespace fallout76::dlssFrameGen {


namespace {

HRESULT apiResult(ffxReturnCode_t result) noexcept
{
    switch (result) {
    case FFX_API_RETURN_OK: return S_OK;
    case FFX_API_RETURN_ERROR_MEMORY: return E_OUTOFMEMORY;
    case FFX_API_RETURN_ERROR_PARAMETER: return E_INVALIDARG;
    case FFX_API_RETURN_NO_PROVIDER: return DXGI_ERROR_UNSUPPORTED;
    default: return E_FAIL;
    }
}

template<class Function>
void readExport(HMODULE module, const char* name, Function& function) noexcept
{
    const FARPROC address = GetProcAddress(module, name);
    static_assert(sizeof(address) == sizeof(function));
    std::memcpy(&function, &address, sizeof(function));
}

// FFX per-dimension ratios for the quality modes DLSSFrameGen exposes.
float upscaleRatio(SuperResolutionMode mode) noexcept
{
    switch (mode) {
    case SuperResolutionMode::quality: return 1.5f;
    case SuperResolutionMode::balanced: return 1.7f;
    case SuperResolutionMode::performance: return 2.0f;
    default: return 1.0f;
    }
}

}

struct FsrUpscaler::Implementation final {
    HMODULE loader = nullptr;
    FsrApi api;
    ffxContext context = nullptr;
};

FsrUpscaler::FsrUpscaler() : implementation_(std::make_unique<Implementation>()) {}

FsrUpscaler::~FsrUpscaler()
{
    shutdown();
}

HRESULT FsrUpscaler::initialize(ID3D11Device* device) noexcept
{
    if (device == nullptr || implementation_ == nullptr)
        return E_INVALIDARG;
    if (implementation_->api.dispatch != nullptr && textures_.interop().device() != nullptr)
        return S_OK;
    HRESULT result = textures_.interop().initialize(device);
    if (FAILED(result))
        return result;
    if (implementation_->loader == nullptr) {
        try {
            const std::wstring directory = upscalersDirectory() + L"\\fsr\\";
            // The loader finds the effect provider in the DLL already loaded.
            if (LoadLibraryExW((directory + L"amd_fidelityfx_upscaler_dx12.dll").c_str(), nullptr,
                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32) == nullptr) {
                const DWORD error = GetLastError();
                diagnostics::writeFormat(L"FSR upscaling: amd_fidelityfx_upscaler_dx12.dll did not load "
                    L"(Win32 error %lu)", error);
                return HRESULT_FROM_WIN32(error);
            }
            implementation_->loader = LoadLibraryExW(
                (directory + L"amd_fidelityfx_loader_dx12.dll").c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        if (implementation_->loader == nullptr)
            return HRESULT_FROM_WIN32(GetLastError());
    }
    FsrApi& api = implementation_->api;
    readExport(implementation_->loader, "ffxCreateContext", api.create);
    readExport(implementation_->loader, "ffxDestroyContext", api.destroy);
    readExport(implementation_->loader, "ffxConfigure", api.configure);
    readExport(implementation_->loader, "ffxQuery", api.query);
    readExport(implementation_->loader, "ffxDispatch", api.dispatch);
    if (!api.create || !api.destroy || !api.query || !api.dispatch)
        return E_NOINTERFACE;
    std::uint64_t providers = 0;
    ffxQueryDescGetVersions versions{};
    versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    versions.device = textures_.interop().device();
    versions.outputCount = &providers;
    if (api.query(nullptr, &versions.header) != FFX_API_RETURN_OK || providers == 0) {
        diagnostics::write(L"FSR upscaling: no upscaler provider supports this GPU");
        return DXGI_ERROR_UNSUPPORTED;
    }
    diagnostics::writeFormat(L"FSR upscaling: %llu upscaler providers available",
        static_cast<unsigned long long>(providers));
    return S_OK;
}

HRESULT FsrUpscaler::optimalRenderSize(std::uint32_t outputWidth, std::uint32_t outputHeight,
    SuperResolutionMode mode, std::uint32_t& renderWidth, std::uint32_t& renderHeight) noexcept
{
    // ffxQueryDescUpscaleGetRenderResolutionFromQualityMode divides the same way.
    const float ratio = upscaleRatio(mode);
    renderWidth = static_cast<std::uint32_t>(static_cast<float>(outputWidth) / ratio);
    renderHeight = static_cast<std::uint32_t>(static_cast<float>(outputHeight) / ratio);
    if (renderWidth == 0 || renderHeight == 0)
        return E_INVALIDARG;
    return S_OK;
}

HRESULT FsrUpscaler::createContext(const SuperResolutionFrame& frame) noexcept
{
    destroyContext();
    ffxCreateContextDescUpscale create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    // FO76 tonemaps before TAA so color is display-range. the HDR/auto-exposure flags
    // are for linear input; with them FSR ran exposure and tonemap on a tonemapped image.
    create.flags = frame.depthInverted ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0u;
    create.maxRenderSize = {frame.renderWidth, frame.renderHeight};
    create.maxUpscaleSize = {frame.outputWidth, frame.outputHeight};
    ffxCreateContextDescUpscaleVersion version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    version.version = FFX_UPSCALER_VERSION;
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = textures_.interop().device();
    create.header.pNext = &version.header;
    version.header.pNext = &backend.header;
    const HRESULT result = apiResult(
        implementation_->api.create(&implementation_->context, &create.header, nullptr));
    if (FAILED(result)) {
        implementation_->context = nullptr;
        diagnostics::writeError(L"FSR upscaling: creating the upscale context", result);
        return result;
    }
    textures_.recordContext(frame);
    diagnostics::writeFormat(L"FSR upscaling: created render=%ux%u output=%ux%u",
        frame.renderWidth, frame.renderHeight, frame.outputWidth, frame.outputHeight);
    return S_OK;
}

void FsrUpscaler::destroyContext() noexcept
{
    if (implementation_ != nullptr && implementation_->context != nullptr) {
        implementation_->api.destroy(&implementation_->context, nullptr);
        implementation_->context = nullptr;
    }
}

HRESULT FsrUpscaler::evaluate(ID3D11DeviceContext* context, const SuperResolutionFrame& frame,
    ID3D11Texture2D** output) noexcept
{
    if (output == nullptr)
        return E_POINTER;
    *output = nullptr;
    if (context == nullptr || implementation_ == nullptr || implementation_->api.dispatch == nullptr ||
        frame.color == nullptr || frame.depth == nullptr || frame.motion == nullptr ||
        frame.renderWidth == 0 || frame.renderHeight == 0 ||
        frame.renderWidth > frame.outputWidth || frame.renderHeight > frame.outputHeight ||
        !std::isfinite(frame.jitterX) || !std::isfinite(frame.jitterY))
        return E_INVALIDARG;
    HRESULT result = textures_.prepare(frame);
    if (FAILED(result))
        return result;
    bool reset = frame.reset;
    if (implementation_->context == nullptr || !textures_.contextMatches(frame)) {
        result = createContext(frame);
        if (FAILED(result))
            return result;
        reset = true;
    }
    result = textures_.run(context, frame, [&](ID3D12GraphicsCommandList* commandList) noexcept {
        ffxDispatchDescUpscale dispatch{};
        dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        dispatch.commandList = commandList;
        // FFX moves the resources out of COMMON for its passes and back afterward.
        dispatch.color = ffxApiGetResourceDX12(textures_.colorResource(), FFX_API_RESOURCE_STATE_COMMON);
        dispatch.depth = ffxApiGetResourceDX12(textures_.depthResource(), FFX_API_RESOURCE_STATE_COMMON);
        dispatch.motionVectors = ffxApiGetResourceDX12(textures_.motionResource(), FFX_API_RESOURCE_STATE_COMMON);
        dispatch.output = ffxApiGetResourceDX12(textures_.outputResource(), FFX_API_RESOURCE_STATE_COMMON);
        // FFX wants the jitter with the DLSS sign. AMD's sample passes -jitter only because it
        // also offsets its projection by (-2 * jitterX / width, 2 * jitterY / height).
        dispatch.jitterOffset = {frame.jitterX, frame.jitterY};
        dispatch.motionVectorScale = {frame.motionScaleX, frame.motionScaleY};
        dispatch.renderSize = {frame.renderWidth, frame.renderHeight};
        dispatch.upscaleSize = {frame.outputWidth, frame.outputHeight};
        // DLSSFrameGen applies its own sharpening after every provider.
        dispatch.enableSharpening = false;
        dispatch.frameTimeDelta = frame.frameMilliseconds > 0.0f ? frame.frameMilliseconds : 16.6f;
        dispatch.preExposure = 1.0f;
        dispatch.reset = reset;
        dispatch.cameraNear = frame.nearPlane;
        dispatch.cameraFar = frame.farPlane;
        dispatch.cameraFovAngleVertical = frame.verticalFov;
        dispatch.viewSpaceToMetersFactor = 1.0f;
        const HRESULT dispatchResult = apiResult(
            implementation_->api.dispatch(&implementation_->context, &dispatch.header));
        if (FAILED(dispatchResult))
            diagnostics::writeError(L"FSR upscaling: dispatch", dispatchResult);
        return dispatchResult;
    });
    if (FAILED(result))
        return result;
    *output = textures_.output();
    return S_OK;
}

HRESULT FsrUpscaler::inputTargets(std::uint32_t renderWidth, std::uint32_t renderHeight,
    SuperResolutionInputTargets& targets) noexcept
{
    return textures_.inputTargets(renderWidth, renderHeight, targets);
}

void FsrUpscaler::shutdown() noexcept
{
    // free the FFX context and shared textures only after the D3D12 queue is done; FFX frees without waiting.
    if (textures_.interop().waitIdle())
        destroyContext();
    // after a timed-out wait the context leaks with the D3D12 objects. the destructor calls
    // shutdown() again with api cleared, so a context left here would be destroyed via a null pointer.
    if (implementation_ != nullptr)
        implementation_->context = nullptr;
    textures_.shutdown();
    if (implementation_ != nullptr)
        implementation_->api = {};
}


}
