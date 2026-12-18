# NVIDIA DLSS SDK 310.9.1

The headers, static x64 libraries and runtime DLLs in this directory come from
the official [NVIDIA/DLSS v310.9.1 release](https://github.com/NVIDIA/DLSS/tree/v310.9.1).
`LICENSE.txt` is the license supplied with that release. Every file matched the
git blob hash of the same path at the v310.9.1 tag when it was downloaded.

The plugin DLL links `lib/nvsdk_ngx_d.lib`, built for the dynamic C runtime,
and `lib/nvsdk_ngx_d_dbg.lib` for Debug. The tests link the static C runtime
builds `lib/nvsdk_ngx_s.lib` and `lib/nvsdk_ngx_s_dbg.lib`. CMake copies
`bin/nvngx_dlss.dll` to
`upscalers/dlss`.

DLSS Frame Generation stays at the 310.7.0 `nvngx_dlssg.dll` from
`../streamline-sdk-2.12.0/bin/x64`. The RTX 40 MFG patcher accepts only the
provider versions listed in
`../rtx40mfg-unlock/source/native/dlssg_provider_policy.h` (310.1.0 to 310.7.0)
and rejected 310.9.1, which disabled NVIDIA Frame Generation in game.

Files downloaded on 2026-10-09:

- `include/nvsdk_ngx.h`
- `include/nvsdk_ngx_defs.h`
- `include/nvsdk_ngx_params.h`
- `lib/Windows_x86_64/x64/nvsdk_ngx_s.lib` (stored in `lib`)
- `lib/Windows_x86_64/x64/nvsdk_ngx_s_dbg.lib` (stored in `lib`)
- `lib/Windows_x86_64/x64/nvsdk_ngx_d.lib` (stored in `lib`, downloaded on
  2026-10-27)
- `lib/Windows_x86_64/x64/nvsdk_ngx_d_dbg.lib` (stored in `lib`, downloaded on
  2026-10-27)
- `lib/Windows_x86_64/rel/nvngx_dlss.dll` (stored in `bin`, version 310.9.1.0)
- `LICENSE.txt`

Compared with 310.7.0, `nvsdk_ngx_defs.h` and `nvsdk_ngx_params.h` are
unchanged. `nvsdk_ngx.h` only adds includes under `NVSDK_NGX_HEADER_ONLY`,
which NX does not define.
