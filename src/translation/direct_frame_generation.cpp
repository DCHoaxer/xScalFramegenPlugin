#include "translation/direct_frame_generation.hpp"

#include "config/upscaling_settings.hpp"
#include "dlss/ngx_d3d12_session.hpp"
#include "platform/diagnostics.hpp"
#include "platform/module.hpp"
#include "streamline/rtx40_mfg.hpp"

#include <atomic>
#include <algorithm>
#include <cmath>
#include <new>
#include <string>

#pragma warning(push, 0)
#include <nvsdk_ngx.h>
#pragma warning(pop)

namespace fallout76::dlssFrameGen {

namespace {

// live backend; overlay reads it since direct FG skips the Streamline status
std::atomic<UpscalerBackend> activeDirectBackend{UpscalerBackend::off};

}
namespace {

constexpr char ngxProjectId[] = "81b8c7e3-aa82-4413-94d9-4c6b81cfb52c";

bool ngxSucceeded(NVSDK_NGX_Result result) noexcept
{
    constexpr std::uint32_t resultMask = 0xFFF00000U;
    return (static_cast<std::uint32_t>(result) & resultMask) !=
        static_cast<std::uint32_t>(NVSDK_NGX_Result_Fail);
}

HRESULT ngxResult(const wchar_t* operation, NVSDK_NGX_Result result) noexcept
{
    if (ngxSucceeded(result))
        return S_OK;
    diagnostics::writeFormat(
        L"Direct DLSS-G: %s returned NGX status %u",
        operation,
        static_cast<unsigned int>(result));
    return E_FAIL;
}

void NVSDK_CONV ngxLog(
    const char* message,
    NVSDK_NGX_Logging_Level,
    NVSDK_NGX_Feature source) noexcept
{
    if (message != nullptr) {
        diagnostics::writeFormat(
            L"Direct DLSS-G NGX [%u]: %hs",
            static_cast<unsigned int>(source),
            message);
    }
}

bool textureMatches(
    ID3D12Resource* resource,
    const D3D12_RESOURCE_DESC& expected) noexcept
{
    if (resource == nullptr)
        return false;
    const D3D12_RESOURCE_DESC description = resource->GetDesc();
    return description.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        description.Width == expected.Width && description.Height == expected.Height &&
        description.Format == expected.Format && description.SampleDesc.Count == 1;
}

}

bool DirectFrameGenerationInput::valid() const noexcept
{
    return color != nullptr && snapshots.depth.valid() &&
        snapshots.motionVectors.valid() && snapshotSubmission.valid() &&
        std::isfinite(frameMilliseconds) && frameMilliseconds > 0.0f;
}

DirectFrameGeneration::~DirectFrameGeneration()
{
    shutdown();
}

HRESULT DirectFrameGeneration::create(
    UpscalerBackend backend,
    ID3D12Device* device,
    const D3D12_RESOURCE_DESC& colorDescription,
    std::uint32_t requestedGeneratedFrames) noexcept
{
    shutdown();
    if (backend == UpscalerBackend::off || device == nullptr ||
        colorDescription.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        colorDescription.Width == 0 || colorDescription.Height == 0 ||
        colorDescription.SampleDesc.Count != 1) {
        return E_INVALIDARG;
    }

    D3D12_COMMAND_QUEUE_DESC queueDescription{};
    queueDescription.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const HRESULT queueResult = device->CreateCommandQueue(
        &queueDescription, IID_PPV_ARGS(&queue_));
    if (FAILED(queueResult))
        return queueResult;
    static_cast<void>(queue_->SetName(L"DLSSFrameGen generation queue"));
    device_ = device;
    backend_ = backend;
    colorDescription_ = colorDescription;
    colorDescription_.Alignment = 0;
    colorDescription_.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    colorDescription_.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    // FSR makes one interpolated frame per dispatch, so it stays 2x
    generatedCount_ = backend == UpscalerBackend::fsr
        ? 1U
        : std::clamp(requestedGeneratedFrames, 1U, 5U);

    HRESULT result = fence_.create(device_.Get(), queue_.Get());
    if (SUCCEEDED(result))
        result = createCommandSlots();
    if (SUCCEEDED(result) && backend_ == UpscalerBackend::nvidia)
        result = createRealTextures();
    if (SUCCEEDED(result) && backend_ == UpscalerBackend::nvidia) {
        for (CommandSlot& slot : slots_) {
            result = slot.ui.create(device_.Get());
            if (FAILED(result))
                break;
        }
    }
    if (SUCCEEDED(result) && backend_ == UpscalerBackend::nvidia)
        result = createNvidia();
    if (FAILED(result))
        shutdown();
    else
        activeDirectBackend.store(backend_, std::memory_order_release);
    return result;
}

UpscalerBackend DirectFrameGeneration::activeBackend() noexcept
{
    return activeDirectBackend.load(std::memory_order_acquire);
}

HRESULT DirectFrameGeneration::createCommandSlots() noexcept
{
    for (CommandSlot& slot : slots_) {
        HRESULT result = device_->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
        if (FAILED(result))
            return result;
        result = device_->CreateCommandList(
            0,
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            slot.allocator.Get(),
            nullptr,
            IID_PPV_ARGS(&slot.commandList));
        if (FAILED(result))
            return result;
        result = slot.commandList->Close();
        if (FAILED(result))
            return result;
    }
    return S_OK;
}

HRESULT DirectFrameGeneration::createOutputTexture(
    Microsoft::WRL::ComPtr<ID3D12Resource>& texture) noexcept
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    return device_->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &colorDescription_,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(&texture));
}

HRESULT DirectFrameGeneration::createRealTextures() noexcept
{
    for (CommandSlot& slot : slots_) {
        const HRESULT result = createOutputTexture(slot.real);
        if (FAILED(result))
            return result;
    }
    return S_OK;
}

HRESULT DirectFrameGeneration::createGeneratedTextures(
    std::size_t slotIndex,
    std::uint32_t count) noexcept
{
    CommandSlot& slot = slots_[slotIndex];
    for (std::uint32_t index = 0; index < count; ++index) {
        if (slot.generated[index] != nullptr)
            continue;
        const HRESULT result = createOutputTexture(slot.generated[index]);
        if (FAILED(result)) {
            diagnostics::writeFormat(
                L"Direct frame generation: creating generated texture %u of slot %u failed with 0x%08lX",
                index,
                static_cast<unsigned int>(slotIndex),
                static_cast<unsigned long>(result));
            return result;
        }
    }
    return S_OK;
}

HRESULT DirectFrameGeneration::createNvidia() noexcept
{
    std::wstring runtimeDirectory;
    std::wstring dataDirectory;
    try {
        runtimeDirectory = upscalersDirectory() + L"\\dlssg";
        dataDirectory = moduleDirectory();
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    const wchar_t* paths[] = {runtimeDirectory.c_str()};
    NVSDK_NGX_FeatureCommonInfo information{};
    information.PathListInfo.Path = paths;
    information.PathListInfo.Length = 1;
    information.LoggingInfo.LoggingCallback = &ngxLog;
    information.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
    // DLSS 5 can share the device's NGX session (ngx_d3d12_session.hpp)
    HRESULT result = ngxResult(
        L"D3D12_Init_with_ProjectID",
        ngxD3D12Session::acquire(device_.Get(), ngxProjectId, "ZFE 0.12.21",
            dataDirectory.c_str(), &information));
    if (FAILED(result))
        return result;
    ngxInitialized_ = true;

    result = ngxResult(
        L"D3D12_GetCapabilityParameters",
        NVSDK_NGX_D3D12_GetCapabilityParameters(&ngxCapabilities_));
    if (FAILED(result))
        return result;
    int available = 0;
    result = ngxResult(
        L"FrameGeneration.Available",
        ngxCapabilities_->Get("FrameGeneration.Available", &available));
    if (FAILED(result) || available == 0)
        return DXGI_ERROR_UNSUPPORTED;
    unsigned int maximumGeneratedFrames = 1;
    const bool reported = ngxSucceeded(ngxCapabilities_->Get(
        "DLSSG.MultiFrameCountMax", &maximumGeneratedFrames));
    // NGX loads nvngx_dlssg.dll at init, after the RTX 40 unlock last scanned modules; patch before
    // CreateFeature, otherwise capability stays 1 on RTX 40
    rtx40Mfg::refresh();
    const bool unlocked = rtx40Mfg::providerPatched();
    const rtx40Mfg::FrameGenerationPresetState preset = rtx40Mfg::readFrameGenerationPreset();
    presetCActive_ = preset.available && preset.presetCAvailable && preset.latched == 3;
    if (!unlocked)
        generatedCount_ = reported
            ? std::min(generatedCount_, std::clamp(maximumGeneratedFrames, 1U, 5U)) : 1U;
    diagnostics::writeFormat(
        L"Direct DLSS-G: MultiFrameCountMax=%u providerPatched=%u generatedFrames=%u preset=%u presetC=%u",
        reported ? maximumGeneratedFrames : 0U, unlocked ? 1U : 0U, generatedCount_,
        preset.available ? preset.latched : 0U, presetCActive_ ? 1U : 0U);

    result = ngxResult(
        L"D3D12_AllocateParameters",
        NVSDK_NGX_D3D12_AllocateParameters(&ngxParameters_));
    if (FAILED(result))
        return result;
    ngxParameters_->Set("DLSSG.Width", static_cast<unsigned int>(colorDescription_.Width));
    ngxParameters_->Set("DLSSG.Height", colorDescription_.Height);
    ngxParameters_->Set("DLSSG.InternalWidth", static_cast<unsigned int>(colorDescription_.Width));
    ngxParameters_->Set("DLSSG.InternalHeight", colorDescription_.Height);
    ngxParameters_->Set("DLSSG.BackbufferFormat", static_cast<unsigned int>(colorDescription_.Format));
    ngxParameters_->Set("DLSSG.MultiFrameCount", generatedCount_);
    ngxParameters_->Set("DLSSG.StreamlineMode", 1U);
    // fixed between frames; generateNvidia rejects a color texture that doesn't match
    // colorDescription_
    const DXGI_FORMAT format = colorDescription_.Format;
    const unsigned int hdr = format == DXGI_FORMAT_R10G10B10A2_UNORM ||
        format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1U : 0U;
    ngxParameters_->Set("DLSSG.ColorBuffersHDR", hdr);
    ngxParameters_->Set("DLSSG.NotRenderingGameFrames", 0U);
    ngxParameters_->Set("DLSSG.UseReflexMatrices", 0U);
    // NGX reads this only at feature creation. Stays on; generateNvidia passes null DLSSG.UI when
    // Separate HUD is off. Preset C has no UI model so it's turned off
    ngxParameters_->Set("DLSSG.UserInterfaceRecompositionEnabled", presetCActive_ ? 0U : 1U);

    CommandSlot& slot = slots_.front();
    result = slot.allocator->Reset();
    if (SUCCEEDED(result))
        result = slot.commandList->Reset(slot.allocator.Get(), nullptr);
    if (FAILED(result))
        return result;
    result = ngxResult(
        L"D3D12_CreateFeature",
        NVSDK_NGX_D3D12_CreateFeature(
            slot.commandList.Get(),
            NVSDK_NGX_Feature_FrameGeneration,
            ngxParameters_,
            &ngxFeature_));
    HRESULT closeResult = slot.commandList->Close();
    if (FAILED(result) && SUCCEEDED(closeResult) && generatedCount_ > 1) {
        // provider without the multi-frame patch rejects counts above its capability; fall back to 1
        diagnostics::writeFormat(L"Direct DLSS-G: %u generated frames were rejected; using 1",
            generatedCount_);
        generatedCount_ = 1;
        ngxParameters_->Set("DLSSG.MultiFrameCount", generatedCount_);
        result = slot.allocator->Reset();
        if (SUCCEEDED(result))
            result = slot.commandList->Reset(slot.allocator.Get(), nullptr);
        if (FAILED(result))
            return result;
        result = ngxResult(
            L"D3D12_CreateFeature",
            NVSDK_NGX_D3D12_CreateFeature(
                slot.commandList.Get(),
                NVSDK_NGX_Feature_FrameGeneration,
                ngxParameters_,
                &ngxFeature_));
        closeResult = slot.commandList->Close();
    }
    if (FAILED(result))
        return result;
    if (FAILED(closeResult))
        return closeResult;
    ID3D12CommandList* lists[] = {slot.commandList.Get()};
    queue_->ExecuteCommandLists(1, lists);
    result = fence_.signal(&slot.fenceValue);
    if (SUCCEEDED(result))
        result = fence_.waitFor(slot.fenceValue);
    if (SUCCEEDED(result)) {
        diagnostics::writeFormat(
            L"Direct DLSS-G ready: generatedFrames=%u size=%llux%u format=%u",
            generatedCount_,
            static_cast<unsigned long long>(colorDescription_.Width),
            colorDescription_.Height,
            static_cast<unsigned int>(colorDescription_.Format));
    }
    return result;
}

HRESULT DirectFrameGeneration::generateNvidia(
    CommandSlot& slot,
    const DirectFrameGenerationInput& input,
    std::uint32_t generatedCount,
    bool recomposeUserInterface) noexcept
{
    if (ngxFeature_ == nullptr || ngxParameters_ == nullptr ||
        !textureMatches(input.color, colorDescription_)) {
        return E_INVALIDARG;
    }
    ngxParameters_->Set("DLSSG.Backbuffer", input.color);
    ngxParameters_->Set("DLSSG.Depth", input.snapshots.depth.resource);
    ngxParameters_->Set("DLSSG.MVecs", input.snapshots.motionVectors.resource);
    // feature is created with back-buffer size as internal size; with reduced render size the
    // depth/mvec snapshots are smaller, so without subrects NGX reads past their end (Proton died
    // seconds after switching to Quality etc)
    const StreamlineExtent& depth = input.snapshots.depth.extent;
    const StreamlineExtent& motion = input.snapshots.motionVectors.extent;
    ngxParameters_->Set("DLSSG.DepthSubrectBaseX", depth.left);
    ngxParameters_->Set("DLSSG.DepthSubrectBaseY", depth.top);
    ngxParameters_->Set("DLSSG.DepthSubrectWidth", depth.width);
    ngxParameters_->Set("DLSSG.DepthSubrectHeight", depth.height);
    ngxParameters_->Set("DLSSG.MVecsSubrectBaseX", motion.left);
    ngxParameters_->Set("DLSSG.MVecsSubrectBaseY", motion.top);
    ngxParameters_->Set("DLSSG.MVecsSubrectWidth", motion.width);
    ngxParameters_->Set("DLSSG.MVecsSubrectHeight", motion.height);
    ngxParameters_->Set("DLSSG.OutputReal", slot.real.Get());
    ngxParameters_->Set("DLSSG.BackbufferFrameID", input.frameId);
    ngxParameters_->Set("DLSSG.MultiFrameCount", generatedCount);
    ngxParameters_->Set("DLSSG.Reset", input.reset ? 1U : 0U);
    ngxParameters_->Set("DLSSG.JitterOffsetX", input.camera.jitterOffset[0]);
    ngxParameters_->Set("DLSSG.JitterOffsetY", input.camera.jitterOffset[1]);
    // NGX wants the scale in pixels (mvecScale times mvec extent, like sl.dlss_g); {1,1} made it
    // read UV-space vectors as sub-pixel motion
    ngxParameters_->Set("DLSSG.MvecScaleX",
        input.camera.motionVectorScale[0] * static_cast<float>(motion.width));
    ngxParameters_->Set("DLSSG.MvecScaleY",
        input.camera.motionVectorScale[1] * static_cast<float>(motion.height));
    ngxParameters_->Set("DLSSG.CameraNear", input.camera.cameraNear);
    ngxParameters_->Set("DLSSG.CameraFar", input.camera.cameraFar);
    ngxParameters_->Set("DLSSG.CameraFOV", input.camera.cameraVerticalFovRadians);
    ngxParameters_->Set("DLSSG.CameraAspectRatio", input.camera.cameraAspectRatio);
    ngxParameters_->Set("DLSSG.DepthInverted", input.camera.depthInverted ? 1U : 0U);
    ngxParameters_->Set(
        "DLSSG.CameraMotionIncluded", input.camera.cameraMotionIncluded ? 1U : 0U);
    ngxParameters_->Set("DLSSG.MvecDilated", input.camera.motionVectorsDilated ? 1U : 0U);
    ngxParameters_->Set("DLSSG.MvecJittered", input.camera.motionVectorsJittered ? 1U : 0U);
    ngxParameters_->Set("DLSSG.CameraViewToClip",
        static_cast<void*>(const_cast<float*>(input.camera.cameraViewToClip.values.data())));
    ngxParameters_->Set("DLSSG.ClipToCameraView",
        static_cast<void*>(const_cast<float*>(input.camera.clipToCameraView.values.data())));
    ngxParameters_->Set("DLSSG.ClipToPrevClip",
        static_cast<void*>(const_cast<float*>(input.camera.clipToPreviousClip.values.data())));
    ngxParameters_->Set("DLSSG.PrevClipToClip",
        static_cast<void*>(const_cast<float*>(input.camera.previousClipToClip.values.data())));
    ngxParameters_->Set("DLSSG.CameraPosX", input.camera.cameraPosition[0]);
    ngxParameters_->Set("DLSSG.CameraPosY", input.camera.cameraPosition[1]);
    ngxParameters_->Set("DLSSG.CameraPosZ", input.camera.cameraPosition[2]);
    ngxParameters_->Set("DLSSG.CameraUpX", input.camera.cameraUp[0]);
    ngxParameters_->Set("DLSSG.CameraUpY", input.camera.cameraUp[1]);
    ngxParameters_->Set("DLSSG.CameraUpZ", input.camera.cameraUp[2]);
    ngxParameters_->Set("DLSSG.CameraRightX", input.camera.cameraRight[0]);
    ngxParameters_->Set("DLSSG.CameraRightY", input.camera.cameraRight[1]);
    ngxParameters_->Set("DLSSG.CameraRightZ", input.camera.cameraRight[2]);
    ngxParameters_->Set("DLSSG.CameraFwdX", input.camera.cameraForward[0]);
    ngxParameters_->Set("DLSSG.CameraFwdY", input.camera.cameraForward[1]);
    ngxParameters_->Set("DLSSG.CameraFwdZ", input.camera.cameraForward[2]);
    ngxParameters_->Set("DLSSG.HUDLess", input.snapshots.hudLessColor.resource);

    // without DLSSG.UI the HUD gets warped with the scene; layer is final color wherever it differs
    // from the HUD-less snapshot (frame_generation_ui.hlsl)
    ID3D12Resource* userInterface = nullptr;
    if (recomposeUserInterface && input.snapshots.hudLessColor.resource != nullptr) {
        const HRESULT uiResult = slot.ui.record(
            slot.commandList.Get(), input.color, input.snapshots.hudLessColor.resource);
        if (SUCCEEDED(uiResult)) {
            userInterface = slot.ui.uiColorAndAlpha();
        } else if (!uiLayerErrorLogged_) {
            diagnostics::writeError(
                L"Recording the direct DLSS-G UI layer; generated frames warp the HUD",
                uiResult);
            uiLayerErrorLogged_ = true;
        }
    }
    const auto width = static_cast<unsigned int>(colorDescription_.Width);
    const unsigned int height = colorDescription_.Height;
    ngxParameters_->Set("DLSSG.UI", userInterface);
    ngxParameters_->Set("DLSSG.UISubrectBaseX", 0U);
    ngxParameters_->Set("DLSSG.UISubrectBaseY", 0U);
    ngxParameters_->Set("DLSSG.UISubrectWidth", width);
    ngxParameters_->Set("DLSSG.UISubrectHeight", height);
    // UI layer has its own alpha; sl.dlss_g passes UIAlpha only for a separate UIAlpha tag
    ngxParameters_->Set("DLSSG.UIAlpha", static_cast<ID3D12Resource*>(nullptr));

    for (std::uint32_t index = 0; index < generatedCount; ++index) {
        ngxParameters_->Set("DLSSG.MultiFrameIndex", index + 1U);
        ngxParameters_->Set("DLSSG.OutputInterpolated", slot.generated[index].Get());
        const HRESULT result = ngxResult(
            L"D3D12_EvaluateFeature",
            NVSDK_NGX_D3D12_EvaluateFeature(
                slot.commandList.Get(), ngxFeature_, ngxParameters_, nullptr));
        if (FAILED(result))
            return result;
    }
    return S_OK;
}

HRESULT DirectFrameGeneration::generateFsr(
    CommandSlot& slot,
    const DirectFrameGenerationInput& input,
    std::uint32_t generatedCount) noexcept
{
    FsrFrame frame = input.fsr;
    frame.color = {input.color, D3D12_RESOURCE_STATE_COMMON};
    frame.depth = {
        input.snapshots.depth.resource,
        input.snapshots.depth.state,
    };
    frame.motionVectors = {
        input.snapshots.motionVectors.resource,
        input.snapshots.motionVectors.state,
    };
    std::array<ID3D12Resource*, 4> outputs{};
    for (std::uint32_t index = 0; index < generatedCount; ++index)
        outputs[index] = slot.generated[index].Get();
    frame.output = {outputs[0], D3D12_RESOURCE_STATE_COMMON};
    return FsrRuntime::instance().generate(
        slot.commandList.Get(),
        frame,
        input.snapshots.hudLessColor.resource,
        outputs.data(),
        generatedCount);
}

HRESULT DirectFrameGeneration::generate(
    std::size_t slotIndex,
    const DirectFrameGenerationInput& input,
    GeneratedFrameBatch& batch) noexcept
{
    batch = {};
    if (!ready() || slotIndex >= slots_.size() || !input.valid())
        return E_INVALIDARG;
    CommandSlot& slot = slots_[slotIndex];
    const UpscalingSettings settings = upscaling::settings();
    const std::uint32_t activeGeneratedCount = (std::min)(
        settings.frameMultiplier - 1U, generatedCount_);

    // one generated texture per evaluation, so create missing ones here when the multiplier goes up;
    // only the worker calls this and it holds the slot, so no earlier GPU use
    HRESULT result = createGeneratedTextures(slotIndex, activeGeneratedCount);
    if (FAILED(result))
        return result;

    if (slot.fenceValue != 0) {
        const HRESULT waitResult = fence_.waitFor(slot.fenceValue);
        if (FAILED(waitResult))
            return waitResult;
    }
    result = slot.allocator->Reset();
    if (SUCCEEDED(result))
        result = slot.commandList->Reset(slot.allocator.Get(), nullptr);
    if (FAILED(result))
        return result;

    if (backend_ == UpscalerBackend::nvidia) {
        result = activeGeneratedCount != 0
            ? generateNvidia(slot, input, activeGeneratedCount,
                settings.recomposeUserInterface && !presetCActive_)
            : S_OK;
    } else if (activeGeneratedCount != 0) {
        result = generateFsr(slot, input, activeGeneratedCount);
    } else {
        result = S_OK;
    }
    const HRESULT closeResult = slot.commandList->Close();
    if (FAILED(result))
        return result;
    if (FAILED(closeResult))
        return closeResult;
    ID3D12CommandList* lists[] = {slot.commandList.Get()};
    queue_->ExecuteCommandLists(1, lists);
    result = fence_.signal(&slot.fenceValue);
    if (FAILED(result))
        return result;

    batch.generatedCount = activeGeneratedCount;
    for (std::uint32_t index = 0; index < activeGeneratedCount; ++index)
        batch.generated[index] = slot.generated[index].Get();
    batch.real = backend_ == UpscalerBackend::nvidia && activeGeneratedCount != 0
        ? slot.real.Get() : input.color;
    batch.completionFence = fence_.fence();
    batch.completionValue = slot.fenceValue;
    return S_OK;
}

HRESULT DirectFrameGeneration::signalSubmitted(GeneratedFrameBatch& batch) noexcept
{
    UINT64 value = 0;
    const HRESULT result = fence_.signal(&value);
    if (FAILED(result))
        return result;
    batch.completionFence = fence_.fence();
    batch.completionValue = value;
    return S_OK;
}

HRESULT DirectFrameGeneration::retire() noexcept
{
    return fence_.wait();
}

void DirectFrameGeneration::releaseNvidia() noexcept
{
    if (ngxFeature_ != nullptr)
        static_cast<void>(NVSDK_NGX_D3D12_ReleaseFeature(ngxFeature_));
    ngxFeature_ = nullptr;
    if (ngxParameters_ != nullptr)
        static_cast<void>(NVSDK_NGX_D3D12_DestroyParameters(ngxParameters_));
    ngxParameters_ = nullptr;
    if (ngxCapabilities_ != nullptr)
        static_cast<void>(NVSDK_NGX_D3D12_DestroyParameters(ngxCapabilities_));
    ngxCapabilities_ = nullptr;
    if (ngxInitialized_ && device_ != nullptr)
        ngxD3D12Session::release(device_.Get());
    ngxInitialized_ = false;
}

void DirectFrameGeneration::shutdown() noexcept
{
    activeDirectBackend.store(UpscalerBackend::off, std::memory_order_release);
    if (queue_ != nullptr)
        static_cast<void>(retire());
    releaseNvidia();
    slots_ = {};
    queue_.Reset();
    device_.Reset();
    colorDescription_ = {};
    backend_ = UpscalerBackend::off;
    generatedCount_ = 0;
    uiLayerErrorLogged_ = false;
}

bool DirectFrameGeneration::ready() const noexcept
{
    if (device_ == nullptr || queue_ == nullptr || generatedCount_ == 0)
        return false;
    return backend_ == UpscalerBackend::fsr || ngxFeature_ != nullptr;
}

UpscalerBackend DirectFrameGeneration::backend() const noexcept
{
    return backend_;
}

}
