#include "fsr/fsr_runtime.hpp"

#include "platform/diagnostics.hpp"
#include "platform/module.hpp"


#include <api/include/dx12/ffx_api_dx12.h>
#include <framegeneration/include/dx12/ffx_api_framegeneration_dx12.h>
#include <framegeneration/include/ffx_framegeneration.h>

#include <DirectXMath.h>
#include <algorithm>
#include <array>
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

bool completeApi(const FsrApi& api) noexcept
{
    return api.create && api.destroy && api.configure && api.query && api.dispatch;
}

template<class Function>
void readExport(HMODULE module, const char* name, Function& function) noexcept
{
    const FARPROC address = GetProcAddress(module, name);
    static_assert(sizeof(address) == sizeof(function));
    std::memcpy(&function, &address, sizeof(function));
}

bool fileExists(const std::wstring& path) noexcept
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool hasProvider(const FsrApi& api, ID3D12Device* device, ffxStructType_t type) noexcept
{
    uint64_t count = 0;
    ffxQueryDescGetVersions query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType = type;
    query.device = device;
    query.outputCount = &count;
    return api.query(nullptr, &query.header) == FFX_API_RETURN_OK && count != 0;
}

bool resourceState(D3D12_RESOURCE_STATES state, uint32_t& result) noexcept
{
    switch (static_cast<UINT>(state)) {
    case D3D12_RESOURCE_STATE_COMMON: result = FFX_API_RESOURCE_STATE_COMMON; return true;
    case D3D12_RESOURCE_STATE_UNORDERED_ACCESS: result = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS; return true;
    case D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE: result = FFX_API_RESOURCE_STATE_COMPUTE_READ; return true;
    case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE: result = FFX_API_RESOURCE_STATE_PIXEL_READ; return true;
    case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE:
        result = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ; return true;
    case D3D12_RESOURCE_STATE_COPY_SOURCE: result = FFX_API_RESOURCE_STATE_COPY_SRC; return true;
    case D3D12_RESOURCE_STATE_COPY_DEST: result = FFX_API_RESOURCE_STATE_COPY_DEST; return true;
    case D3D12_RESOURCE_STATE_RENDER_TARGET: result = FFX_API_RESOURCE_STATE_RENDER_TARGET; return true;
    case D3D12_RESOURCE_STATE_DEPTH_WRITE: result = FFX_API_RESOURCE_STATE_DEPTH_ATTACHMENT; return true;
    default: return false;
    }
}

bool describeResource(const FsrResource& input, FfxApiResource& output) noexcept
{
    uint32_t state = 0;
    if (!input.resource || !resourceState(input.state, state))
        return false;
    output = ffxApiGetResourceDX12(input.resource, state);
    return output.description.type == FFX_API_RESOURCE_TYPE_TEXTURE2D;
}

bool validFrame(const FsrFrame& frame) noexcept
{
    return frame.renderWidth != 0 && frame.renderHeight != 0 &&
        frame.displayWidth >= frame.renderWidth && frame.displayHeight >= frame.renderHeight &&
        frame.displayWidth <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        frame.displayHeight <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        std::isfinite(frame.frameMilliseconds) && frame.frameMilliseconds > 0.0f &&
        std::isfinite(frame.viewSpaceToMeters) && frame.viewSpaceToMeters > 0.0f &&
        std::isfinite(frame.camera.nearPlane) && frame.camera.nearPlane > 0.0f &&
        std::isfinite(frame.camera.farPlane) && frame.camera.farPlane > frame.camera.nearPlane &&
        std::isfinite(frame.camera.verticalFov) && frame.camera.verticalFov > 0.0f &&
        frame.camera.verticalFov < DirectX::XM_PI && !frame.camera.orthographic &&
        std::isfinite(frame.camera.clipJitter[0]) && std::isfinite(frame.camera.clipJitter[1]);
}

FfxApiFloatCoords2D jitter(const FsrFrame& frame) noexcept
{
    return {frame.camera.clipJitter[0] * static_cast<float>(frame.renderWidth) * 0.5f,
        -frame.camera.clipJitter[1] * static_cast<float>(frame.renderHeight) * 0.5f};
}

bool cameraVectors(const SceneCamera& camera, ffxDispatchDescFrameGenerationPrepareV2& dispatch) noexcept
{
    DirectX::XMFLOAT4X4 view{};
    std::memcpy(&view, camera.view.data(), sizeof(view));
    DirectX::XMFLOAT4X4 inverse{};
    DirectX::XMStoreFloat4x4(&inverse, DirectX::XMMatrixInverse(nullptr, DirectX::XMLoadFloat4x4(&view)));
    for (std::size_t index = 0; index != 3; ++index) {
        dispatch.cameraPosition[index] = camera.position[index];
        dispatch.cameraRight[index] = inverse.m[0][index];
        dispatch.cameraUp[index] = inverse.m[1][index];
        dispatch.cameraForward[index] = inverse.m[2][index];
        if (!std::isfinite(dispatch.cameraPosition[index]) || !std::isfinite(dispatch.cameraRight[index]) ||
            !std::isfinite(dispatch.cameraUp[index]) || !std::isfinite(dispatch.cameraForward[index]))
            return false;
    }
    return true;
}

}

FsrRuntime& FsrRuntime::instance() noexcept
{
    static FsrRuntime runtime;
    return runtime;
}

FsrRuntime::FsrRuntime(const FsrApi& api) noexcept : api_(api), injected_(true)
{
}

bool FsrRuntime::installed() noexcept
{
    try {
        std::wstring directory = upscalersDirectory();
        if (directory.empty())
            return false;
        directory.append(L"\\fsr");
        return fileExists(directory + L"\\amd_fidelityfx_loader_dx12.dll") &&
            fileExists(directory + L"\\amd_fidelityfx_framegeneration_dx12.dll");
    } catch (...) {
        return false;
    }
}

HRESULT FsrRuntime::load() noexcept
{
    if (completeApi(api_))
        return S_OK;
    if (injected_)
        return E_NOINTERFACE;
    try {
        std::wstring directory = upscalersDirectory();
        if (directory.empty())
            return HRESULT_FROM_WIN32(ERROR_BAD_PATHNAME);
        directory.append(L"\\fsr");
        // Keep all modules resident: the swapchain can own SDK worker threads.
        for (const wchar_t* name : {L"amd_fidelityfx_framegeneration_dx12.dll"}) {
            const std::wstring path = directory + L"\\" + name;
            if (fileExists(path))
                LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (!module_) {
            const std::wstring path = directory + L"\\amd_fidelityfx_loader_dx12.dll";
            module_ = LoadLibraryExW(path.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!module_)
                return HRESULT_FROM_WIN32(GetLastError());
        }
        readExport(module_, "ffxCreateContext", api_.create);
        readExport(module_, "ffxDestroyContext", api_.destroy);
        readExport(module_, "ffxConfigure", api_.configure);
        readExport(module_, "ffxQuery", api_.query);
        readExport(module_, "ffxDispatch", api_.dispatch);
        return completeApi(api_) ? S_OK : E_NOINTERFACE;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT FsrRuntime::start(ID3D12Device* device, ID3D12CommandQueue* queue) noexcept
{
    diagnostics::writeFormat(L"FSR startup requested: device=%p queue=%p", device, queue);
    if (!device || !queue)
        return result_ = E_INVALIDARG;
    if (device_)
        return result_ = device_.Get() == device && queue_.Get() == queue ? S_OK : DXGI_ERROR_INVALID_CALL;
    result_ = load();
    if (FAILED(result_)) {
        diagnostics::writeError(L"Loading the FSR runtime", result_);
        return result_;
    }
    fgSupported_ = hasProvider(api_, device, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION);
    if (!fgSupported_) {
        diagnostics::write(L"FSR runtime does not report a frame-generation provider");
        return result_ = DXGI_ERROR_UNSUPPORTED;
    }
    device_ = device;
    queue_ = queue;
    retired_ = true;
    diagnostics::write(L"FSR runtime started with frame-generation support");
    return result_ = S_OK;
}

bool FsrRuntime::supportsFg() const noexcept
{
    return fgSupported_.load(std::memory_order_acquire);
}

bool FsrRuntime::hasSwapChain() const noexcept
{
    return swapChainReady_.load(std::memory_order_acquire);
}

HRESULT FsrRuntime::lastResult() const noexcept
{
    return result_.load(std::memory_order_acquire);
}

HRESULT FsrRuntime::createSwapChain(IDXGIFactory* factory,
    const DXGI_SWAP_CHAIN_DESC& description, IDXGISwapChain** swapChain) noexcept
{
    if (!factory || !swapChain)
        return result_ = E_INVALIDARG;
    *swapChain = nullptr;
    if (!fgSupported_ || !device_ || swapChainContext_)
        return result_ = DXGI_ERROR_INVALID_CALL;
    DXGI_SWAP_CHAIN_DESC desc = description;
    IDXGISwapChain4* created = nullptr;
    ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
    version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
    ffxCreateContextDescFrameGenerationSwapChainNewDX12 create{};
    create.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12, &version.header};
    create.swapchain = &created;
    create.desc = &desc;
    create.dxgiFactory = factory;
    create.gameQueue = queue_.Get();
    result_ = apiResult(api_.create(&swapChainContext_, &create.header, nullptr));
    if (FAILED(result_))
        return result_;
    if (!created)
        return result_ = E_UNEXPECTED;
    *swapChain = created;
    swapChain_ = created;
    swapChainFormat_ = description.BufferDesc.Format;
    retired_ = false;
    swapChainReady_.store(true, std::memory_order_release);
    diagnostics::writeFormat(
        L"FSR swap chain created: swapChain=%p width=%u height=%u format=%u buffers=%u "
        L"swapEffect=%u flags=0x%08X",
        created,
        description.BufferDesc.Width,
        description.BufferDesc.Height,
        static_cast<UINT>(description.BufferDesc.Format),
        description.BufferCount,
        static_cast<UINT>(description.SwapEffect),
        description.Flags);
    return S_OK;
}

HRESULT FsrRuntime::createFg(const FsrFrame& frame) noexcept
{
    if (fg_)
        return fgWidth_ == frame.displayWidth && fgHeight_ == frame.displayHeight &&
            fgDepthInverted_ == frame.camera.depthInverted ? S_OK : DXGI_ERROR_INVALID_CALL;
    if (swapChain_ != nullptr) {
        DXGI_SWAP_CHAIN_DESC swapDescription{};
        const HRESULT descriptionResult = swapChain_->GetDesc(&swapDescription);
        if (FAILED(descriptionResult))
            return descriptionResult;
        if (swapDescription.BufferDesc.Width != frame.displayWidth ||
            swapDescription.BufferDesc.Height != frame.displayHeight) {
            return E_INVALIDARG;
        }
        swapChainFormat_ = swapDescription.BufferDesc.Format;
    } else {
        if (frame.color.resource == nullptr)
            return E_INVALIDARG;
        const D3D12_RESOURCE_DESC colorDescription = frame.color.resource->GetDesc();
        if (colorDescription.Width != frame.displayWidth ||
            colorDescription.Height != frame.displayHeight) {
            return E_INVALIDARG;
        }
        swapChainFormat_ = colorDescription.Format;
    }
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device_.Get();
    ffxCreateContextDescFrameGenerationVersion version{};
    version.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, &backend.header};
    version.version = FFX_FRAMEGENERATION_VERSION;
    ffxCreateContextDescFrameGeneration create{};
    create.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &version.header};
    if (frame.camera.depthInverted)
        create.flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
    create.displaySize = {frame.displayWidth, frame.displayHeight};
    create.maxRenderSize = create.displaySize;
    create.backBufferFormat = ffxApiGetSurfaceFormatDX12(swapChainFormat_);
    const HRESULT result = apiResult(api_.create(&fg_, &create.header, nullptr));
    if (SUCCEEDED(result)) {
        fgWidth_ = frame.displayWidth;
        fgHeight_ = frame.displayHeight;
        fgDepthInverted_ = frame.camera.depthInverted;
        retired_ = false;
        diagnostics::writeFormat(
            L"FSR frame-generation context created: display=%ux%u format=%u depthInverted=%u",
            fgWidth_,
            fgHeight_,
            static_cast<UINT>(swapChainFormat_),
            fgDepthInverted_ ? 1U : 0U);
    }
    return result;
}

HRESULT FsrRuntime::configureFg(
    ID3D12Resource* hudlessColor,
    UINT64 frameId,
    bool enabled,
    bool directDispatch) noexcept
{
    if (!fg_)
        return enabled ? DXGI_ERROR_INVALID_CALL : S_OK;
    ffxConfigureDescFrameGeneration configure{};
    configure.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    configure.swapChain = swapChain_;
    configure.frameGenerationEnabled = enabled;
    configure.frameID = frameId;
    configure.generationRect = {0, 0, static_cast<int32_t>(fgWidth_), static_cast<int32_t>(fgHeight_)};
    if (directDispatch)
        configure.flags |= FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    if (enabled) {
        if (!directDispatch) {
            configure.frameGenerationCallback = [](ffxDispatchDescFrameGeneration* desc, void* context) -> ffxReturnCode_t {
                auto& runtime = *static_cast<FsrRuntime*>(context);
                return runtime.api_.dispatch(&runtime.fg_, &desc->header);
            };
            configure.frameGenerationCallbackUserContext = this;
        }
        configure.HUDLessColor = ffxApiGetResourceDX12(hudlessColor, FFX_API_RESOURCE_STATE_COMMON);
    }
    // a failed enable may still have changed SDK state, retire has to disable it anyway
    if (enabled)
        fgEnabled_ = true;
    const HRESULT result = apiResult(api_.configure(&fg_, &configure.header));
    if (SUCCEEDED(result)) {
        fgEnabled_ = enabled;
        directDispatch_ = enabled && directDispatch;
    }
    return result;
}

HRESULT FsrRuntime::prepareFg(
    ID3D12GraphicsCommandList* commandList,
    const FsrFrame& frame,
    IDXGISwapChain* swapChain,
    ID3D12Resource* hudlessColor) noexcept
{
    framePrepared_ = false;
    if (!fgSupported_)
        return result_ = DXGI_ERROR_UNSUPPORTED;
    if (!commandList || !validFrame(frame) || swapChain != swapChain_)
        return result_ = E_INVALIDARG;
    ffxDispatchDescFrameGenerationPrepareV2 dispatch{};
    if (!describeResource(frame.depth, dispatch.depth) || !describeResource(frame.motionVectors, dispatch.motionVectors) ||
        !cameraVectors(frame.camera, dispatch))
        return result_ = E_INVALIDARG;
    const bool newContext = fg_ == nullptr;
    result_ = createFg(frame);
    if (FAILED(result_))
        return result_;
    if (hudlessColor) {
        const D3D12_RESOURCE_DESC description = hudlessColor->GetDesc();
        if (description.Width != fgWidth_ || description.Height != fgHeight_ ||
            description.Format != swapChainFormat_) {
            return result_ = E_INVALIDARG;
        }
    }
    result_ = configureFg(hudlessColor, frame.frameId, true);
    if (FAILED(result_))
        return result_;
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    dispatch.frameID = frame.frameId;
    dispatch.commandList = commandList;
    dispatch.renderSize = {frame.renderWidth, frame.renderHeight};
    dispatch.jitterOffset = jitter(frame);
    dispatch.motionVectorScale = {static_cast<float>(frame.renderWidth), static_cast<float>(frame.renderHeight)};
    dispatch.frameTimeDelta = frame.frameMilliseconds;
    dispatch.reset = newContext || frame.reset || frame.camera.resetHistory;
    dispatch.cameraNear = frame.camera.nearPlane;
    dispatch.cameraFar = frame.camera.farPlane;
    dispatch.cameraFovAngleVertical = frame.camera.verticalFov;
    dispatch.viewSpaceToMetersFactor = frame.viewSpaceToMeters;
    result_ = apiResult(api_.dispatch(&fg_, &dispatch.header));
    if (SUCCEEDED(result_)) {
        preparedFrame_ = frame.frameId;
        framePrepared_ = true;
        if (!firstPreparedFrameLogged_) {
            diagnostics::writeFormat(
                L"First FSR frame prepared: frame=%llu render=%ux%u display=%ux%u "
                L"frameMs=%.3f reset=%u hudless=%u",
                static_cast<unsigned long long>(frame.frameId),
                frame.renderWidth,
                frame.renderHeight,
                frame.displayWidth,
                frame.displayHeight,
                frame.frameMilliseconds,
                dispatch.reset ? 1U : 0U,
                hudlessColor != nullptr ? 1U : 0U);
            firstPreparedFrameLogged_ = true;
        }
    }
    return result_;
}

HRESULT FsrRuntime::generate(
    ID3D12GraphicsCommandList* commandList,
    const FsrFrame& frame,
    ID3D12Resource* hudlessColor,
    ID3D12Resource* const* outputs,
    std::uint32_t outputCount) noexcept
{
    framePrepared_ = false;
    if (!fgSupported_)
        return result_ = DXGI_ERROR_UNSUPPORTED;
    if (commandList == nullptr || !validFrame(frame) ||
        frame.color.resource == nullptr || outputs == nullptr ||
        outputCount != 1) {
        return result_ = E_INVALIDARG;
    }
    const D3D12_RESOURCE_DESC colorDescription = frame.color.resource->GetDesc();
    if (colorDescription.Width != frame.displayWidth ||
        colorDescription.Height != frame.displayHeight) {
        return result_ = E_INVALIDARG;
    }
    for (std::uint32_t index = 0; index < outputCount; ++index) {
        if (outputs[index] == nullptr)
            return result_ = E_INVALIDARG;
        const D3D12_RESOURCE_DESC outputDescription = outputs[index]->GetDesc();
        if (outputDescription.Width != frame.displayWidth ||
            outputDescription.Height != frame.displayHeight ||
            outputDescription.Format != colorDescription.Format) {
            return result_ = E_INVALIDARG;
        }
    }

    const bool newContext = fg_ == nullptr;
    result_ = createFg(frame);
    if (FAILED(result_))
        return result_;
    result_ = configureFg(hudlessColor, frame.frameId, true, true);
    if (FAILED(result_))
        return result_;

    ffxDispatchDescFrameGenerationPrepareV2 prepare{};
    if (!describeResource(frame.depth, prepare.depth) ||
        !describeResource(frame.motionVectors, prepare.motionVectors) ||
        !cameraVectors(frame.camera, prepare)) {
        return result_ = E_INVALIDARG;
    }
    prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prepare.frameID = frame.frameId;
    prepare.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    prepare.commandList = commandList;
    prepare.renderSize = {frame.renderWidth, frame.renderHeight};
    prepare.jitterOffset = jitter(frame);
    prepare.motionVectorScale = {
        static_cast<float>(frame.renderWidth),
        static_cast<float>(frame.renderHeight),
    };
    prepare.frameTimeDelta = frame.frameMilliseconds;
    prepare.reset = newContext || frame.reset || frame.camera.resetHistory;
    prepare.cameraNear = frame.camera.nearPlane;
    prepare.cameraFar = frame.camera.farPlane;
    prepare.cameraFovAngleVertical = frame.camera.verticalFov;
    prepare.viewSpaceToMetersFactor = frame.viewSpaceToMeters;
    result_ = apiResult(api_.dispatch(&fg_, &prepare.header));
    if (FAILED(result_))
        return result_;

    ffxDispatchDescFrameGeneration dispatch{};
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    dispatch.commandList = commandList;
    if (!describeResource(frame.color, dispatch.presentColor)) {
        return result_ = E_INVALIDARG;
    }
    for (std::uint32_t index = 0; index < outputCount; ++index) {
        const FsrResource output = {outputs[index], D3D12_RESOURCE_STATE_COMMON};
        if (!describeResource(output, dispatch.outputs[index]))
            return result_ = E_INVALIDARG;
    }
    // amd_fidelityfx_framegeneration_dx12.dll 4.0.1 writes outputs[0] only and
    // never reads numGeneratedFrames or outputs[1..3].
    dispatch.numGeneratedFrames = outputCount;
    dispatch.reset = prepare.reset;
    dispatch.backbufferTransferFunction =
        colorDescription.Format == DXGI_FORMAT_R16G16B16A16_FLOAT
        ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB
        : colorDescription.Format == DXGI_FORMAT_R10G10B10A2_UNORM
        ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ
        : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    dispatch.minMaxLuminance[0] = 0.0f;
    dispatch.minMaxLuminance[1] = 1000.0f;
    dispatch.generationRect = {
        0,
        0,
        static_cast<int32_t>(frame.displayWidth),
        static_cast<int32_t>(frame.displayHeight),
    };
    dispatch.frameID = frame.frameId;
    result_ = apiResult(api_.dispatch(&fg_, &dispatch.header));
    if (SUCCEEDED(result_)) {
        preparedFrame_ = frame.frameId;
        framePrepared_ = true;
    }
    return result_;
}

HRESULT FsrRuntime::disableFg() noexcept
{
    framePrepared_ = false;
    if (!fgEnabled_)
        return result_ = S_OK;
    result_ = configureFg(nullptr, preparedFrame_, false, directDispatch_);
    if (SUCCEEDED(result_))
        diagnostics::write(L"FSR frame generation disabled");
    else
        diagnostics::writeError(L"Disabling FSR frame generation", result_);
    return result_;
}

bool FsrRuntime::hasFgContext() const noexcept
{
    return fg_ != nullptr;
}

HRESULT FsrRuntime::releaseFg() noexcept
{
    if (!fg_)
        return S_OK;
    HRESULT result = disableFg();
    if (FAILED(result))
        return result;
    result = apiResult(api_.destroy(&fg_, nullptr));
    if (FAILED(result)) {
        diagnostics::writeError(L"Releasing the FSR frame-generation context", result);
        return result_ = result;
    }
    fg_ = nullptr;
    fgWidth_ = 0;
    fgHeight_ = 0;
    diagnostics::write(L"FSR frame-generation context released because Frame Generation was turned off");
    return result_ = S_OK;
}

HRESULT FsrRuntime::retire() noexcept
{
    diagnostics::write(L"FSR presentation retirement started");
    result_ = disableFg();
    if (FAILED(result_))
        return result_;
    if (swapChainContext_) {
        ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
        wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
        result_ = apiResult(api_.dispatch(&swapChainContext_, &wait.header));
        if (FAILED(result_))
            return result_;
    }
    if (fg_) {
        result_ = apiResult(api_.destroy(&fg_, nullptr));
        if (FAILED(result_))
            return result_;
        fg_ = nullptr;
    }
    retired_ = true;
    diagnostics::write(L"FSR presentation retirement completed");
    return result_ = S_OK;
}

void FsrRuntime::shutdown() noexcept
{
    if (!retired_)
        return;
    swapChainReady_.store(false, std::memory_order_release);
    if (swapChainContext_) {
        result_ = apiResult(api_.destroy(&swapChainContext_, nullptr));
        if (FAILED(result_)) {
            swapChainReady_.store(swapChain_ != nullptr, std::memory_order_release);
            return;
        }
        swapChainContext_ = nullptr;
    }
    swapChain_ = nullptr;
    queue_.Reset();
    device_.Reset();
    fgSupported_ = false;
    directDispatch_ = false;
    firstPreparedFrameLogged_ = false;
    diagnostics::write(L"FSR runtime stopped");
}

}

