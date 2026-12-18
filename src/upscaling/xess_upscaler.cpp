#include "upscaling/xess_upscaler.hpp"

#include "platform/diagnostics.hpp"
#include "platform/module.hpp"

#include <xess/xess_d3d12.h>

#include <array>
#include <cmath>
#include <cstring>
#include <new>
#include <string>

namespace fallout76::dlssFrameGen {
namespace {

template<class Function>
void readExport(HMODULE module, const char* name, Function& function) noexcept
{
    const FARPROC address = GetProcAddress(module, name);
    static_assert(sizeof(address) == sizeof(function));
    std::memcpy(&function, &address, sizeof(function));
}

// XeSS returns warnings as positive values and errors as negative values.
HRESULT xessResult(xess_result_t result) noexcept
{
    if (result >= XESS_RESULT_SUCCESS)
        return S_OK;
    switch (result) {
    case XESS_RESULT_ERROR_UNSUPPORTED_DEVICE:
    case XESS_RESULT_ERROR_UNSUPPORTED_DRIVER:
        return DXGI_ERROR_UNSUPPORTED;
    case XESS_RESULT_ERROR_INVALID_ARGUMENT:
        return E_INVALIDARG;
    default:
        return E_FAIL;
    }
}

xess_quality_settings_t qualityFor(SuperResolutionMode mode) noexcept
{
    switch (mode) {
    case SuperResolutionMode::quality: return XESS_QUALITY_SETTING_QUALITY;
    case SuperResolutionMode::balanced: return XESS_QUALITY_SETTING_BALANCED;
    case SuperResolutionMode::performance: return XESS_QUALITY_SETTING_PERFORMANCE;
    default: return XESS_QUALITY_SETTING_AA;
    }
}

void transition(ID3D12GraphicsCommandList* list, std::array<ID3D12Resource*, 4> resources,
    bool toXess) noexcept
{
    std::array<D3D12_RESOURCE_BARRIER, 4> barriers{};
    for (std::size_t index = 0; index < barriers.size(); ++index) {
        // Index 3 is the output; the others are shader inputs.
        const D3D12_RESOURCE_STATES used = index == 3
            ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
            : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        barriers[index].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[index].Transition.pResource = resources[index];
        barriers[index].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barriers[index].Transition.StateBefore = toXess ? D3D12_RESOURCE_STATE_COMMON : used;
        barriers[index].Transition.StateAfter = toXess ? used : D3D12_RESOURCE_STATE_COMMON;
    }
    list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
}

}

struct XessUpscaler::Implementation final {
    HMODULE module = nullptr;
    decltype(&xessD3D12CreateContext) createContext = nullptr;
    decltype(&xessD3D12Init) init = nullptr;
    decltype(&xessD3D12Execute) execute = nullptr;
    decltype(&xessDestroyContext) destroyContext = nullptr;
    decltype(&xessGetOptimalInputResolution) optimalInput = nullptr;
    decltype(&xessSetVelocityScale) setVelocityScale = nullptr;
    xess_context_handle_t context = nullptr;
    xess_quality_settings_t quality = XESS_QUALITY_SETTING_AA;
};

XessUpscaler::XessUpscaler() : implementation_(std::make_unique<Implementation>()) {}

XessUpscaler::~XessUpscaler()
{
    shutdown();
}

HRESULT XessUpscaler::initialize(ID3D11Device* device) noexcept
{
    if (device == nullptr || implementation_ == nullptr)
        return E_INVALIDARG;
    Implementation& xess = *implementation_;
    if (xess.context != nullptr)
        return S_OK;
    HRESULT result = textures_.interop().initialize(device);
    if (FAILED(result))
        return result;
    if (xess.module == nullptr) {
        try {
            const std::wstring path = upscalersDirectory() + L"\\xess\\libxess.dll";
            xess.module = LoadLibraryExW(path.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        if (xess.module == nullptr) {
            const DWORD error = GetLastError();
            diagnostics::writeFormat(L"XeSS: libxess.dll did not load (Win32 error %lu)", error);
            return HRESULT_FROM_WIN32(error);
        }
        readExport(xess.module, "xessD3D12CreateContext", xess.createContext);
        readExport(xess.module, "xessD3D12Init", xess.init);
        readExport(xess.module, "xessD3D12Execute", xess.execute);
        readExport(xess.module, "xessDestroyContext", xess.destroyContext);
        readExport(xess.module, "xessGetOptimalInputResolution", xess.optimalInput);
        readExport(xess.module, "xessSetVelocityScale", xess.setVelocityScale);
    }
    if (!xess.createContext || !xess.init || !xess.execute || !xess.destroyContext ||
        !xess.optimalInput || !xess.setVelocityScale)
        return E_NOINTERFACE;
    result = xessResult(xess.createContext(textures_.interop().device(), &xess.context));
    if (FAILED(result)) {
        xess.context = nullptr;
        diagnostics::writeError(L"XeSS: creating the context", result);
    }
    return result;
}

HRESULT XessUpscaler::optimalRenderSize(std::uint32_t outputWidth, std::uint32_t outputHeight,
    SuperResolutionMode mode, std::uint32_t& renderWidth, std::uint32_t& renderHeight) noexcept
{
    if (implementation_ == nullptr || implementation_->context == nullptr)
        return E_UNEXPECTED;
    const xess_2d_t outputSize{outputWidth, outputHeight};
    xess_2d_t optimal{};
    xess_2d_t minimum{};
    xess_2d_t maximum{};
    const HRESULT result = xessResult(implementation_->optimalInput(implementation_->context,
        &outputSize, qualityFor(mode), &optimal, &minimum, &maximum));
    if (FAILED(result))
        return result;
    renderWidth = optimal.x;
    renderHeight = optimal.y;
    return renderWidth != 0 && renderHeight != 0 ? S_OK : E_FAIL;
}

HRESULT XessUpscaler::initializeContext(const SuperResolutionFrame& frame) noexcept
{
    Implementation& xess = *implementation_;
    const xess_2d_t outputSize{frame.outputWidth, frame.outputHeight};
    xess_quality_settings_t quality = qualityFor(frame.mode);
    if (frame.mode == SuperResolutionMode::supersample) {
        // Native input with a 1.5x output: use the first preset whose input
        // range contains the render size.
        quality = XESS_QUALITY_SETTING_ULTRA_QUALITY;
        for (const xess_quality_settings_t candidate : {XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS,
            XESS_QUALITY_SETTING_ULTRA_QUALITY, XESS_QUALITY_SETTING_QUALITY}) {
            xess_2d_t optimal{};
            xess_2d_t minimum{};
            xess_2d_t maximum{};
            if (SUCCEEDED(xessResult(xess.optimalInput(xess.context, &outputSize, candidate,
                    &optimal, &minimum, &maximum))) &&
                minimum.x <= frame.renderWidth && frame.renderWidth <= maximum.x &&
                minimum.y <= frame.renderHeight && frame.renderHeight <= maximum.y) {
                quality = candidate;
                break;
            }
        }
    }
    xess_d3d12_init_params_t parameters{};
    parameters.outputResolution = outputSize;
    parameters.qualitySetting = quality;
    // FO76 tonemaps before TAA, so color is display-range, not the linear HDR auto exposure expects.
    parameters.initFlags = XESS_INIT_FLAG_LDR_INPUT_COLOR |
        (frame.depthInverted ? XESS_INIT_FLAG_INVERTED_DEPTH : 0u);
    const HRESULT result = xessResult(xess.init(xess.context, &parameters));
    if (FAILED(result)) {
        diagnostics::writeError(L"XeSS: initializing the context", result);
        initialized_ = false;
        return result;
    }
    xess.quality = quality;
    textures_.recordContext(frame);
    initialized_ = true;
    diagnostics::writeFormat(L"XeSS: initialized render=%ux%u output=%ux%u quality=%d",
        frame.renderWidth, frame.renderHeight, frame.outputWidth, frame.outputHeight,
        static_cast<int>(quality));
    return S_OK;
}

HRESULT XessUpscaler::evaluate(ID3D11DeviceContext* context, const SuperResolutionFrame& frame,
    ID3D11Texture2D** output) noexcept
{
    if (output == nullptr)
        return E_POINTER;
    *output = nullptr;
    if (context == nullptr || implementation_ == nullptr || implementation_->context == nullptr ||
        frame.color == nullptr || frame.depth == nullptr || frame.motion == nullptr ||
        frame.renderWidth == 0 || frame.renderHeight == 0 ||
        frame.renderWidth > frame.outputWidth || frame.renderHeight > frame.outputHeight ||
        !std::isfinite(frame.jitterX) || !std::isfinite(frame.jitterY))
        return E_INVALIDARG;
    Implementation& xess = *implementation_;
    HRESULT result = textures_.prepare(frame);
    if (FAILED(result))
        return result;
    bool reset = frame.reset;
    if (!initialized_ || !textures_.contextMatches(frame)) {
        result = initializeContext(frame);
        if (FAILED(result))
            return result;
        reset = true;
    }
    // Motion is UV displacement; XeSS expects input pixels by default.
    result = xessResult(xess.setVelocityScale(xess.context, frame.motionScaleX, frame.motionScaleY));
    if (FAILED(result))
        return result;
    result = textures_.run(context, frame, [&](ID3D12GraphicsCommandList* commandList) noexcept {
        const std::array<ID3D12Resource*, 4> resources{textures_.colorResource(),
            textures_.motionResource(), textures_.depthResource(), textures_.outputResource()};
        transition(commandList, resources, true);
        xess_d3d12_execute_params_t parameters{};
        parameters.pColorTexture = textures_.colorResource();
        parameters.pVelocityTexture = textures_.motionResource();
        parameters.pDepthTexture = textures_.depthResource();
        parameters.pOutputTexture = textures_.outputResource();
        parameters.jitterOffsetX = frame.jitterX;
        parameters.jitterOffsetY = frame.jitterY;
        parameters.exposureScale = 1.0f;
        parameters.resetHistory = reset ? 1u : 0u;
        parameters.inputWidth = frame.renderWidth;
        parameters.inputHeight = frame.renderHeight;
        const HRESULT executeResult = xessResult(xess.execute(xess.context, commandList, &parameters));
        if (FAILED(executeResult)) {
            diagnostics::writeError(L"XeSS: execute", executeResult);
            return executeResult;
        }
        transition(commandList, resources, false);
        return S_OK;
    });
    if (FAILED(result))
        return result;
    *output = textures_.output();
    return S_OK;
}

HRESULT XessUpscaler::inputTargets(std::uint32_t renderWidth, std::uint32_t renderHeight,
    SuperResolutionInputTargets& targets) noexcept
{
    return textures_.inputTargets(renderWidth, renderHeight, targets);
}

void XessUpscaler::shutdown() noexcept
{
    // The XeSS context is destroyed after the D3D12 queue finished with it
    // and before its device is released.
    const bool idle = textures_.interop().waitIdle();
    if (implementation_ != nullptr && implementation_->context != nullptr) {
        if (idle)
            implementation_->destroyContext(implementation_->context);
        implementation_->context = nullptr;
    }
    textures_.shutdown();
    initialized_ = false;
}

}
