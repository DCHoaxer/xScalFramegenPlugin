#include "dlss/dlss_d3d11.hpp"

#include "platform/diagnostics.hpp"
#include "platform/module.hpp"

#include <cmath>
#include <new>

#pragma warning(push, 0)
#include <nvsdk_ngx.h>
#pragma warning(pop)

namespace fallout76::dlssFrameGen {
namespace {

// same project identity as the separate presenter; D3D11 NGX registers no Streamline device
constexpr char kNgxProjectId[] = "6c9d2f90-89fd-4b20-a2b5-01790a826bc6";

bool ngxSucceeded(NVSDK_NGX_Result result) noexcept
{
    constexpr std::uint32_t resultMask = 0xFFF00000U;
    return (static_cast<std::uint32_t>(result) & resultMask) !=
        static_cast<std::uint32_t>(NVSDK_NGX_Result_Fail);
}

void NVSDK_CONV ngxLog(const char* message, NVSDK_NGX_Logging_Level,
    NVSDK_NGX_Feature source) noexcept
{
    if (message != nullptr)
        diagnostics::writeFormat(L"DLSS NGX [%u]: %hs", static_cast<unsigned int>(source), message);
}

HRESULT ngxResult(const wchar_t* operation, NVSDK_NGX_Result result) noexcept
{
    if (ngxSucceeded(result))
        return S_OK;
    diagnostics::writeFormat(L"DLSS: %s returned NGX status %u (%s)",
        operation, static_cast<unsigned int>(result), GetNGXResultAsString(result));
    return E_FAIL;
}

bool ngxQuality(SuperResolutionMode mode, NVSDK_NGX_PerfQuality_Value& quality) noexcept
{
    switch (mode) {
    case SuperResolutionMode::dlaa:
        quality = NVSDK_NGX_PerfQuality_Value_DLAA;
        return true;
    case SuperResolutionMode::quality:
    // Supersample is Quality with a 1.5x output
    case SuperResolutionMode::supersample:
        quality = NVSDK_NGX_PerfQuality_Value_MaxQuality;
        return true;
    case SuperResolutionMode::balanced:
        quality = NVSDK_NGX_PerfQuality_Value_Balanced;
        return true;
    case SuperResolutionMode::performance:
        quality = NVSDK_NGX_PerfQuality_Value_MaxPerf;
        return true;
    default:
        return false;
    }
}

const wchar_t* qualityName(SuperResolutionMode mode) noexcept
{
    switch (mode) {
    case SuperResolutionMode::dlaa: return L"DLAA";
    case SuperResolutionMode::quality: return L"Quality";
    case SuperResolutionMode::balanced: return L"Balanced";
    case SuperResolutionMode::performance: return L"Performance";
    case SuperResolutionMode::supersample: return L"Supersample";
    default: return L"Off";
    }
}

bool matchesInput(ID3D11Texture2D* texture, ID3D11Device* device,
    std::uint32_t width, std::uint32_t height, DXGI_FORMAT format) noexcept
{
    if (!texture)
        return false;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    Microsoft::WRL::ComPtr<ID3D11Device> textureDevice;
    texture->GetDevice(&textureDevice);
    return textureDevice.Get() == device && desc.Width == width &&
        desc.Height == height && desc.ArraySize == 1 && desc.MipLevels == 1 &&
        desc.SampleDesc.Count == 1 && desc.Format == format &&
        (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
}

}

DlssD3D11::~DlssD3D11()
{
    shutdown();
}

HRESULT DlssD3D11::initialize(ID3D11Device* device) noexcept
{
    HRESULT result = initializeNgx(device);
    if (result == DXGI_ERROR_UNSUPPORTED) {
        // under Proton the first NGX init can report SuperSampling FeatureNotFound and the next
        // loads nvngx_dlss.dll fine, so retry once
        diagnostics::write(L"DLSS: NGX reported Super Resolution unavailable; initializing again");
        result = initializeNgx(device);
    }
    return result;
}

HRESULT DlssD3D11::initializeNgx(ID3D11Device* device) noexcept
{
    if (!device)
        return E_INVALIDARG;
    if (initialized_ && device_.Get() == device)
        return S_OK;
    shutdown();
    std::wstring runtimePath;
    try {
        runtimeDirectory_ = upscalersDirectory() + L"\\dlss";
        runtimePath = runtimeDirectory_ + L"\\nvngx_dlss.dll";
        dataDirectory_ = moduleDirectory();
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    WIN32_FILE_ATTRIBUTE_DATA runtimeFile{};
    if (!GetFileAttributesExW(runtimePath.c_str(), GetFileExInfoStandard, &runtimeFile)) {
        const DWORD error = GetLastError();
        diagnostics::writeFormat(L"DLSS: cannot find SR runtime %s (Win32 error %lu)",
            runtimePath.c_str(), error);
        return HRESULT_FROM_WIN32(error);
    }
    if ((runtimeFile.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        diagnostics::writeFormat(L"DLSS: SR runtime path is a directory: %s", runtimePath.c_str());
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }
    ULARGE_INTEGER runtimeBytes{};
    runtimeBytes.HighPart = runtimeFile.nFileSizeHigh;
    runtimeBytes.LowPart = runtimeFile.nFileSizeLow;
    diagnostics::writeFormat(L"DLSS: SR runtime=%s bytes=%llu dataDirectory=%s",
        runtimePath.c_str(), runtimeBytes.QuadPart, dataDirectory_.c_str());
    const wchar_t* paths[] = {runtimeDirectory_.c_str()};
    NVSDK_NGX_FeatureCommonInfo info{};
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    info.LoggingInfo.LoggingCallback = &ngxLog;
    info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
    info.LoggingInfo.DisableOtherLoggingSinks = false;
    HRESULT result = ngxResult(L"D3D11_Init_with_ProjectID",
        NVSDK_NGX_D3D11_Init_with_ProjectID(kNgxProjectId,
            NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0.0", dataDirectory_.c_str(),
            device, &info, NVSDK_NGX_Version_API));
    if (FAILED(result))
        return result;
    device_ = device;
    initialized_ = true;
    result = ngxResult(L"D3D11_GetCapabilityParameters",
        NVSDK_NGX_D3D11_GetCapabilityParameters(&parameters_));
    if (FAILED(result)) {
        shutdown();
        return result;
    }
    int available = 0;
    const auto availability = parameters_->Get(
        NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    if (!ngxSucceeded(availability) || !available) {
        diagnostics::writeFormat(L"DLSS: availability query status=%u value=%d",
            static_cast<unsigned int>(availability), available);
        int featureResult = 0;
        int needsDriver = 0;
        unsigned int driverMajor = 0;
        unsigned int driverMinor = 0;
        const auto featureQuery = parameters_->Get(
            NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &featureResult);
        const auto driverQuery = parameters_->Get(
            NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
        const auto majorQuery = parameters_->Get(
            NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &driverMajor);
        const auto minorQuery = parameters_->Get(
            NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &driverMinor);
        diagnostics::writeFormat(L"DLSS: feature-init query status=%u value=%u (%s)",
            static_cast<unsigned int>(featureQuery), static_cast<unsigned int>(featureResult),
            ngxSucceeded(featureQuery)
                ? GetNGXResultAsString(static_cast<NVSDK_NGX_Result>(featureResult)) : L"not reported");
        diagnostics::writeFormat(L"DLSS: needs-driver query status=%u value=%d; "
            L"minimum-driver major=%u (query=%u) minor=%u (query=%u)",
            static_cast<unsigned int>(driverQuery), needsDriver,
            driverMajor, static_cast<unsigned int>(majorQuery),
            driverMinor, static_cast<unsigned int>(minorQuery));
        shutdown();
        return !ngxSucceeded(availability) ? E_FAIL : DXGI_ERROR_UNSUPPORTED;
    }
    diagnostics::write(L"DLSS: initialized native D3D11 NGX");
    return S_OK;
}

HRESULT DlssD3D11::optimalRenderSize(std::uint32_t outputWidth,
    std::uint32_t outputHeight, SuperResolutionMode mode,
    std::uint32_t& renderWidth, std::uint32_t& renderHeight) noexcept
{
    renderWidth = 0;
    renderHeight = 0;
    if (!initialized_)
        return E_UNEXPECTED;
    NVSDK_NGX_PerfQuality_Value quality{};
    if (!ngxQuality(mode, quality) || outputWidth == 0 || outputHeight == 0 ||
        outputWidth > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        outputHeight > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return E_INVALIDARG;
    // callback overwrites Width/Height/OutWidth/OutHeight, so keep a separate param map from the
    // existing feature's
    if (!optimalParameters_) {
        const HRESULT result = ngxResult(L"D3D11_GetCapabilityParameters for optimal size",
            NVSDK_NGX_D3D11_GetCapabilityParameters(&optimalParameters_));
        if (FAILED(result))
            return result;
    }
    void* callbackAddress = nullptr;
    HRESULT result = ngxResult(L"Get DLSSOptimalSettingsCallback",
        optimalParameters_->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callbackAddress));
    if (FAILED(result))
        return result;
    if (!callbackAddress)
        return DXGI_ERROR_UNSUPPORTED;
    optimalParameters_->Set(NVSDK_NGX_Parameter_Width, outputWidth);
    optimalParameters_->Set(NVSDK_NGX_Parameter_Height, outputHeight);
    optimalParameters_->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(quality));
    optimalParameters_->Set(NVSDK_NGX_Parameter_RTXValue, 0);
    const auto callback = reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback>(callbackAddress);
    result = ngxResult(L"DLSSOptimalSettingsCallback", callback(optimalParameters_));
    if (FAILED(result))
        return result;
    unsigned int width = 0;
    unsigned int height = 0;
    result = ngxResult(L"Get optimal render width",
        optimalParameters_->Get(NVSDK_NGX_Parameter_OutWidth, &width));
    if (SUCCEEDED(result))
        result = ngxResult(L"Get optimal render height",
            optimalParameters_->Get(NVSDK_NGX_Parameter_OutHeight, &height));
    if (FAILED(result))
        return result;
    const bool nativeSize = width == outputWidth && height == outputHeight;
    const bool reducedSize = width < outputWidth && height < outputHeight;
    if (width == 0 || height == 0 ||
        (mode == SuperResolutionMode::dlaa ? !nativeSize : !reducedSize)) {
        diagnostics::writeFormat(L"DLSS: %s returned invalid optimal size %ux%u for output %ux%u",
            qualityName(mode), width, height, outputWidth, outputHeight);
        return DXGI_ERROR_UNSUPPORTED;
    }
    renderWidth = width;
    renderHeight = height;
    return S_OK;
}

HRESULT DlssD3D11::evaluate(ID3D11DeviceContext* context,
    const SuperResolutionFrame& inputs, ID3D11Texture2D** output) noexcept
{
    if (!output)
        return E_POINTER;
    *output = nullptr;
    if (!initialized_)
        return E_UNEXPECTED;
    if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
        inputs.renderWidth == 0 || inputs.renderHeight == 0 ||
        inputs.outputWidth == 0 || inputs.outputHeight == 0 ||
        inputs.outputWidth > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        inputs.outputHeight > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        !std::isfinite(inputs.jitterX) || !std::isfinite(inputs.jitterY) ||
        !std::isfinite(inputs.motionScaleX) || !std::isfinite(inputs.motionScaleY)) {
        return E_INVALIDARG;
    }
    NVSDK_NGX_PerfQuality_Value quality{};
    if (!ngxQuality(inputs.mode, quality))
        return E_INVALIDARG;
    const bool nativeSize = inputs.renderWidth == inputs.outputWidth &&
        inputs.renderHeight == inputs.outputHeight;
    const bool reducedSize = inputs.renderWidth < inputs.outputWidth &&
        inputs.renderHeight < inputs.outputHeight;
    if (inputs.mode == SuperResolutionMode::dlaa ? !nativeSize : !reducedSize)
        return E_INVALIDARG;
    Microsoft::WRL::ComPtr<ID3D11Device> contextDevice;
    context->GetDevice(&contextDevice);
    if (contextDevice.Get() != device_.Get())
        return E_INVALIDARG;
    if (inputs.preset != NVSDK_NGX_DLSS_Hint_Render_Preset_Default &&
        inputs.preset != NVSDK_NGX_DLSS_Hint_Render_Preset_K &&
        inputs.preset != NVSDK_NGX_DLSS_Hint_Render_Preset_L &&
        inputs.preset != NVSDK_NGX_DLSS_Hint_Render_Preset_M) {
        return E_INVALIDARG;
    }
    // descriptions never change, check the three inputs once per texture set; refs stop a freed
    // address matching a new texture
    const bool inputsChecked = checkedColor_.Get() == inputs.color &&
        checkedDepth_.Get() == inputs.depth && checkedMotion_.Get() == inputs.motion &&
        checkedWidth_ == inputs.renderWidth && checkedHeight_ == inputs.renderHeight;
    if (!inputsChecked) {
        const bool colorMatches = matchesInput(inputs.color, device_.Get(),
            inputs.renderWidth, inputs.renderHeight, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
            matchesInput(inputs.color, device_.Get(), inputs.renderWidth, inputs.renderHeight,
                DXGI_FORMAT_R11G11B10_FLOAT);
        if (!colorMatches || !matchesInput(inputs.depth, device_.Get(),
                inputs.renderWidth, inputs.renderHeight, DXGI_FORMAT_R32_FLOAT) ||
            !matchesInput(inputs.motion, device_.Get(), inputs.renderWidth, inputs.renderHeight,
                DXGI_FORMAT_R16G16_FLOAT)) {
            return E_INVALIDARG;
        }
        checkedColor_ = inputs.color;
        checkedDepth_ = inputs.depth;
        checkedMotion_ = inputs.motion;
        checkedWidth_ = inputs.renderWidth;
        checkedHeight_ = inputs.renderHeight;
    }
    if (renderWidth_ != inputs.renderWidth || renderHeight_ != inputs.renderHeight ||
        outputWidth_ != inputs.outputWidth || outputHeight_ != inputs.outputHeight ||
        mode_ != inputs.mode || depthInverted_ != inputs.depthInverted || preset_ != inputs.preset) {
        releaseFeature();
    }
    if (!feature_) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = inputs.outputWidth;
        desc.Height = inputs.outputHeight;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        HRESULT result = device_->CreateTexture2D(&desc, nullptr,
            output_.ReleaseAndGetAddressOf());
        if (FAILED(result))
            return result;
        int flags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR |
            NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
            NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        if (inputs.depthInverted)
            flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        parameters_->Set(NVSDK_NGX_Parameter_Width, inputs.renderWidth);
        parameters_->Set(NVSDK_NGX_Parameter_Height, inputs.renderHeight);
        parameters_->Set(NVSDK_NGX_Parameter_OutWidth, inputs.outputWidth);
        parameters_->Set(NVSDK_NGX_Parameter_OutHeight, inputs.outputHeight);
        parameters_->Set(NVSDK_NGX_Parameter_PerfQualityValue,
            static_cast<int>(quality));
        parameters_->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        parameters_->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
        // Supersample falls back to preset K when none is set
        const unsigned int preset = inputs.mode == SuperResolutionMode::supersample &&
                inputs.preset == NVSDK_NGX_DLSS_Hint_Render_Preset_Default
            ? NVSDK_NGX_DLSS_Hint_Render_Preset_K : inputs.preset;
        parameters_->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, preset);
        parameters_->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, preset);
        parameters_->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, preset);
        parameters_->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, preset);
        result = ngxResult(L"D3D11_CreateFeature",
            NVSDK_NGX_D3D11_CreateFeature(context,
                NVSDK_NGX_Feature_SuperSampling, parameters_, &feature_));
        if (FAILED(result)) {
            releaseFeature();
            return result;
        }
        renderWidth_ = inputs.renderWidth;
        renderHeight_ = inputs.renderHeight;
        outputWidth_ = inputs.outputWidth;
        outputHeight_ = inputs.outputHeight;
        mode_ = inputs.mode;
        depthInverted_ = inputs.depthInverted;
        preset_ = inputs.preset;
        resetPending_ = true;
        diagnostics::writeFormat(L"DLSS: created %s render=%ux%u output=%ux%u, preset %u",
            qualityName(mode_), renderWidth_, renderHeight_, outputWidth_, outputHeight_, preset_);
    }
    parameters_->Set(NVSDK_NGX_Parameter_Color,
        static_cast<ID3D11Resource*>(inputs.color));
    parameters_->Set(NVSDK_NGX_Parameter_Depth,
        static_cast<ID3D11Resource*>(inputs.depth));
    parameters_->Set(NVSDK_NGX_Parameter_MotionVectors,
        static_cast<ID3D11Resource*>(inputs.motion));
    parameters_->Set(NVSDK_NGX_Parameter_Output,
        static_cast<ID3D11Resource*>(output_.Get()));
    parameters_->Set(NVSDK_NGX_Parameter_ExposureTexture,
        static_cast<ID3D11Resource*>(nullptr));
    parameters_->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, inputs.jitterX);
    parameters_->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, inputs.jitterY);
    parameters_->Set(NVSDK_NGX_Parameter_MV_Scale_X, inputs.motionScaleX);
    parameters_->Set(NVSDK_NGX_Parameter_MV_Scale_Y, inputs.motionScaleY);
    parameters_->Set(NVSDK_NGX_Parameter_Reset,
        static_cast<int>(inputs.reset || resetPending_));
    parameters_->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width,
        inputs.renderWidth);
    parameters_->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height,
        inputs.renderHeight);
    parameters_->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
    parameters_->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
    const HRESULT result = ngxResult(L"D3D11_EvaluateFeature",
        NVSDK_NGX_D3D11_EvaluateFeature(context, feature_, parameters_, nullptr));
    resetPending_ = FAILED(result);
    if (FAILED(result))
        return result;
    *output = output_.Get();
    return S_OK;
}

void DlssD3D11::releaseFeature() noexcept
{
    if (feature_)
        (void)ngxResult(L"D3D11_ReleaseFeature",
            NVSDK_NGX_D3D11_ReleaseFeature(feature_));
    feature_ = nullptr;
    output_.Reset();
    renderWidth_ = 0;
    renderHeight_ = 0;
    outputWidth_ = 0;
    outputHeight_ = 0;
    mode_ = SuperResolutionMode::off;
    resetPending_ = true;
}

void DlssD3D11::shutdown() noexcept
{
    releaseFeature();
    if (parameters_)
        (void)ngxResult(L"D3D11_DestroyParameters",
            NVSDK_NGX_D3D11_DestroyParameters(parameters_));
    if (optimalParameters_)
        (void)ngxResult(L"D3D11_DestroyParameters for optimal size",
            NVSDK_NGX_D3D11_DestroyParameters(optimalParameters_));
    if (initialized_)
        (void)ngxResult(L"D3D11_Shutdown1",
            NVSDK_NGX_D3D11_Shutdown1(device_.Get()));
    parameters_ = nullptr;
    optimalParameters_ = nullptr;
    initialized_ = false;
    checkedColor_.Reset();
    checkedDepth_.Reset();
    checkedMotion_.Reset();
    device_.Reset();
    runtimeDirectory_.clear();
    dataDirectory_.clear();
}

}
