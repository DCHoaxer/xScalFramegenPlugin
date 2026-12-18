#pragma once

#include <Windows.h>

#include <cstdint>

// DLSS-G Frame Generation preset control for the statically linked NX build.
// Presets: 0 game/driver default, 1 A, 2 B, 3 C (Preset C needs DLSS-G 310.9.16 or newer).
struct MfgUnlockNxDlssgPresetState
{
    uint32_t requested;
    // The selection providers receive.
    uint32_t latched;
    // Last value a provider read; valid when observedPresetValid is set.
    uint32_t observedPreset;
    BOOL observedPresetValid;
    BOOL selectionFrozen;
    // requested differs from latched after the selection froze.
    BOOL restartRequired;
    // The loaded nvngx_dlssg.dll implements Preset C.
    BOOL presetCAvailable;
    // Every provider that read the preset can be switched without a restart.
    BOOL liveSwitchSupported;
    // The NvAPI read hook is installed.
    BOOL hookInstalled;
    uint32_t failure;
};

extern "C" BOOL WINAPI MfgUnlockNxSetDlssgPreset(uint32_t preset);
extern "C" BOOL WINAPI MfgUnlockNxRelatchDlssgPreset();
// The probe returns TRUE while no DLSS-G feature exists. It must be read-only and must not block.
extern "C" void WINAPI MfgUnlockNxSetDlssgIdleProbe(BOOL(WINAPI* probe)());
extern "C" BOOL WINAPI MfgUnlockNxReadDlssgPresetState(MfgUnlockNxDlssgPresetState* state);
