#include "streamline/rtx40_mfg.hpp"

#include "platform/diagnostics.hpp"
#include "platform/module.hpp"
#include "translation/direct_frame_generation.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <string>

#if defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
extern "C" BOOL WINAPI MfgUnlockNxInitialize(HINSTANCE instance);
extern "C" BOOL WINAPI MfgUnlockNxSetMultiplier(std::uint32_t multiplier);
extern "C" void WINAPI MfgUnlockNxRefresh();
extern "C" BOOL WINAPI MfgUnlockNxProviderPatched();

struct MfgUnlockNxDlssgPresetState {
    std::uint32_t requested;
    std::uint32_t latched;
    std::uint32_t observedPreset;
    BOOL observedPresetValid;
    BOOL selectionFrozen;
    BOOL restartRequired;
    BOOL presetCAvailable;
    BOOL liveSwitchSupported;
    BOOL hookInstalled;
    std::uint32_t failure;
};

extern "C" BOOL WINAPI MfgUnlockNxSetDlssgPreset(std::uint32_t preset);
extern "C" BOOL WINAPI MfgUnlockNxRelatchDlssgPreset();
extern "C" void WINAPI MfgUnlockNxSetDlssgIdleProbe(BOOL(WINAPI* probe)());
extern "C" BOOL WINAPI MfgUnlockNxReadDlssgPresetState(MfgUnlockNxDlssgPresetState* state);
#endif

namespace fallout76::dlssFrameGen::rtx40Mfg {
namespace {

std::atomic<std::uint32_t> activeMultiplier{minimumMultiplier};
#if defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
std::atomic<bool> patchReady{false};
std::atomic<bool> postPresentRefreshPending{false};
std::atomic<bool> presetRelatchRequested{false};

BOOL WINAPI noDirectNvidiaGenerator()
{
    return DirectFrameGeneration::activeBackend() != UpscalerBackend::nvidia ? TRUE : FALSE;
}
#endif

}

bool start(std::uint32_t multiplier, std::uint32_t preset) noexcept
{
    activeMultiplier.store(minimumMultiplier, std::memory_order_release);
    multiplier = std::clamp(multiplier, minimumMultiplier, maximumMultiplier);

#if !defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
    static_cast<void>(preset);
    if (multiplier != minimumMultiplier) {
        diagnostics::write(L"NVIDIA Multi Frame Generation was not included in this build");
        return false;
    }
    return true;
#else
    const std::wstring pluginDirectory = moduleDirectory();
    if (pluginDirectory.empty())
        return false;

    // resolve the core path now, then restore the process value so other components don't inherit it
    constexpr const wchar_t* configPathVariable = L"RTX40_MFG_CONFIG_PATH";
    std::array<wchar_t, 32768> previousConfigPath{};
    SetLastError(ERROR_SUCCESS);
    const DWORD previousLength = GetEnvironmentVariableW(configPathVariable,
        previousConfigPath.data(), static_cast<DWORD>(previousConfigPath.size()));
    bool configPathExisted = previousLength != 0;
    if (previousLength == 0) {
        const DWORD error = GetLastError();
        if (error == ERROR_SUCCESS)
            configPathExisted = true;
        else if (error != ERROR_ENVVAR_NOT_FOUND) {
            diagnostics::writeError(L"Reading the RTX 40 MFG control path",
                HRESULT_FROM_WIN32(error));
            return false;
        }
    } else if (previousLength >= previousConfigPath.size()) {
        diagnostics::writeError(L"Reading the RTX 40 MFG control path",
            HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
        return false;
    }

    const std::wstring controlPath =
        pluginDirectory + L"\\Fallout76_DLSSFrameGen_MFG.internal";
    if (!SetEnvironmentVariableW(configPathVariable, controlPath.c_str())) {
        diagnostics::writeError(L"Setting the RTX 40 MFG control path",
            HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }

    if (MfgUnlockNxSetDlssgPreset(preset) == FALSE)
        diagnostics::writeFormat(L"NVIDIA Frame Generation preset %u was rejected", preset);
    MfgUnlockNxSetDlssgIdleProbe(noDirectNvidiaGenerator);
    const bool initialized = MfgUnlockNxSetMultiplier(multiplier) != FALSE &&
        MfgUnlockNxInitialize(proxyModule()) != FALSE;
    const wchar_t* restoreValue = configPathExisted
        ? previousConfigPath.data() : nullptr;
    const bool restored =
        SetEnvironmentVariableW(configPathVariable, restoreValue) != FALSE;
    if (!restored) {
        diagnostics::writeError(L"Restoring the RTX 40 MFG control path",
            HRESULT_FROM_WIN32(GetLastError()));
    }
    if (!initialized || !restored) {
        diagnostics::write(L"NVIDIA Multi Frame Generation initialization failed");
        return false;
    }

    patchReady.store(true, std::memory_order_release);
    postPresentRefreshPending.store(true, std::memory_order_release);
    activeMultiplier.store(multiplier, std::memory_order_release);
    return true;
#endif
}

bool setMultiplier(std::uint32_t multiplier) noexcept
{
    multiplier = std::clamp(multiplier, minimumMultiplier, maximumMultiplier);
#if !defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
    if (multiplier != minimumMultiplier) {
        diagnostics::write(L"NVIDIA Multi Frame Generation was not included in this build");
        return false;
    }
#else
    if (multiplier != minimumMultiplier &&
        !patchReady.load(std::memory_order_acquire)) {
        diagnostics::write(L"NVIDIA Multi Frame Generation is unavailable for this session");
        return false;
    }
    if (MfgUnlockNxSetMultiplier(multiplier) == FALSE) {
        diagnostics::write(L"NVIDIA Multi Frame Generation rejected the frame multiplier");
        return false;
    }
#endif
    activeMultiplier.store(multiplier, std::memory_order_release);
    return true;
}

std::uint32_t sessionMultiplier() noexcept
{
    return activeMultiplier.load(std::memory_order_acquire);
}

void refresh() noexcept
{
#if defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
    if (patchReady.load(std::memory_order_acquire))
        MfgUnlockNxRefresh();
#endif
}

bool providerPatched() noexcept
{
#if defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
    return patchReady.load(std::memory_order_acquire) && MfgUnlockNxProviderPatched() != FALSE;
#else
    return false;
#endif
}

void refreshAfterFrameGenerationPresent() noexcept
{
#if defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
    if (patchReady.load(std::memory_order_acquire) &&
        postPresentRefreshPending.exchange(false, std::memory_order_acq_rel)) {
        // NGX can load the DLSS-G provider inside the first proxy Present, after the scan; detour it before the retry
        MfgUnlockNxRefresh();
    }
#endif
}

bool setFrameGenerationPreset(std::uint32_t preset) noexcept
{
#if defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
    if (!patchReady.load(std::memory_order_acquire))
        return false;
    if (MfgUnlockNxSetDlssgPreset(preset) == FALSE)
        return false;
    presetRelatchRequested.store(true, std::memory_order_release);
    return true;
#else
    static_cast<void>(preset);
    return false;
#endif
}

FrameGenerationPresetState readFrameGenerationPreset() noexcept
{
    FrameGenerationPresetState state;
#if defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
    MfgUnlockNxDlssgPresetState core{};
    if (!patchReady.load(std::memory_order_acquire) ||
        MfgUnlockNxReadDlssgPresetState(&core) == FALSE) {
        return state;
    }
    state.available = true;
    state.requested = core.requested;
    state.latched = core.latched;
    state.restartRequired = core.restartRequired != FALSE;
    state.presetCAvailable = core.presetCAvailable != FALSE;
    state.liveSwitchSupported = core.liveSwitchSupported != FALSE;
#endif
    return state;
}

bool relatchFrameGenerationPreset() noexcept
{
#if defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
    return patchReady.load(std::memory_order_acquire) &&
        MfgUnlockNxRelatchDlssgPreset() != FALSE;
#else
    return false;
#endif
}

bool takeFrameGenerationRelatchRequest() noexcept
{
#if defined(FALLOUT76_DLSS_FRAME_GEN_HAS_RTX40_MFG)
    return presetRelatchRequested.exchange(false, std::memory_order_acq_rel);
#else
    return false;
#endif
}

}
