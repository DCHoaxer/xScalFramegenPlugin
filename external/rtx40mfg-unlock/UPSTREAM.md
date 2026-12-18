# RTX40MFG-Unlock source

Source: <https://github.com/dashdogy/RTX40MFG-Unlock>

Imported commit: `4e776d068f91b4a665425542bb005dd57cc3d891`

NX compiles the core sources into `Fallout76_NX.dll`. The standalone core DLL,
ASI loader, and ReShade frontend are not built or loaded. NX starts the embedded
core before initializing Streamline, including when the configured multiplier
is 2, so a later overlay change can be submitted without restarting the game.

The imported `entry_detour.cpp` reads the XFG mitigation bit from `Flags`
instead of the newer SDK-only `EnableXfg` bit-field name. The bit and runtime
test are unchanged; this lets the source compile against the Windows 10.0.19041
SDK used by xScal.

## Backported from later upstream releases

The rest of the tree stays at the imported v1.2 commit. Only the DLSS-G
provider support below was taken from v1.6.1 (`29504cd`):

- `dlssg_provider_policy.h` accepts 310.9.1 and 310.9.16 (upstream `7296840`
  and `e932fae`).
- `midpoint_fix.cpp` maps 310.9.1 to the 310.9 temporal profile and adds the
  310.9.16 profile. 310.9.16 registers `BlendCandidatesFGLite` at slot 1, so
  its named table has 26 entries and `EstimateIntermMvecsScatter` moves to
  slot 10. The temporal fatbin and payload hashes are the same as in 310.9.
  Upstream's `outputPullSlot` field is not included because the output pull
  mask code is not imported.
- DLSS-G Frame Generation presets (A, B, C) from v1.6.1:
  - `dlssg_preset.cpp/.h`, `dlssg_preset_policy.h`, `dlssg_preset_config.h` and
    `provider_image.h`. The NvAPI `NvAPI_DRS_GetSetting` detour answers DRS
    setting `0x10E41DF1` for supported DLSS-G providers. The provider's cached
    preset reader and endpoint Create/Evaluate are hooked so `RelatchPending`
    can switch while no frame-generation feature exists. Preset C reaches only
    310.9.16 and newer (`ImplementsPresetC`).
  - `entry_detour.h/.cpp`: new kinds `eDlssgPresetBootstrap`, `eDlssgPresetRead`,
    `eDlssgCachedPresetRead`, `eDlssgEndpointCreate` and `eDlssgEndpointEvaluate`
    (numbered 17 to 21, not upstream's 17 to 19 and 34/35), `ForwardGate`,
    `InstallOptions::nonBlocking`, `Snapshot::forwarding`, and the deferred
    release of the owner reference taken after the install lock is dropped.
  - `dlssg_provider_policy.h/.cpp`: `IsSupportedRetainedProvider`,
    `ProviderImplementsPresetC`, `ImplementsPresetC`.
  - Default selection is 0 (game/driver), not upstream's B, and no initial
    selection loader is installed. The plugin sets the selection with
    `MfgUnlockNxSetDlssgPreset`.
  - `patcher.cpp` calls `Prepare()` from `InitializeCore` (NX static build only,
    never from DllMain) and from `MfgUnlockNxRefresh`, and `ObserveProvider()` for
    every recorded DLSS-G provider in `InspectLoadedModule`. The NX API in
    `nx_dlssg_preset_api.h` is local: `MfgUnlockNxSetDlssgPreset`,
    `MfgUnlockNxRelatchDlssgPreset`, `MfgUnlockNxSetDlssgIdleProbe` and
    `MfgUnlockNxReadDlssgPresetState`.

Not backported:

- Preset code for other routes: the RTX 30/20 route reader (`AdoptRouteReader`,
  `RecordRouteRead`, `SetNvapiFrameGenerationReads`), the DLSS SR/RR setting
  filter (`SetSettingFilter`), `FindPresetReader`, the Vulkan export entries in
  `ObserveProvider`, the Ampere/OptiScaler/Reflex/Vulkan/SR detour kinds,
  `IsSupportedAmpere*`, and `dlssg_preset_switch_policy.h` (the drain state
  machine upstream's patcher uses; the plugin drives its own re-create).
- `process_mitigations.h`: `entry_detour.cpp` keeps the local
  `MitigationPolicySupported` with the `EnableXfg` bit test.
- The file-based initial-selection loader, status files and overlay UI.

- The NGX device-support gate keeps the six-byte NOP. Upstream writes `EB 04`
  over the `je` instead; both land on `mov esi, 5`. The `test dl, dl; je` site
  matches once in 310.7.0, 310.9.1 and 310.9.16.
- The ReleaseFeature VRAM leak fix (`931f10d`) changes only the RTX 30
  backend, which this tree does not contain. v1.2 does not hook ReleaseFeature.
- RTX 50 detection (`29504cd`) delays the wrapper and NGX patches until a
  D3D12 device is observed through `slSetD3DDevice`. NX's direct DLSS-G path
  initializes NGX itself and checks `MfgUnlockNxProviderPatched` before any
  such device is seen, so the RTX 40 direct path would lose MFG.

Original source is MIT licensed. See `LICENSE`. The vendored MinHook source
retains its own license under `source/native/third_party/minhook/LICENSE.txt`.
