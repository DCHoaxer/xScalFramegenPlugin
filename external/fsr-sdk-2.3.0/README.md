# AMD FSR SDK headers

These unmodified headers come from the official [FSR SDK v2.3.0 release](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases/tag/v2.3.0), commit `60f4ea81909200d8542eca14dccb2628b763a9a3`. The paths below this directory preserve the layout under upstream `Kits/FidelityFX/`. Each header contains AMD's copyright and MIT license notice.

The `docs` directory contains upstream references inspected for this integration. `fsrapirendermodule.cpp` comes from `Samples/Upscalers/FidelityFX_FSR/dx12/`; `ffx_dx12.cpp` comes from `Kits/FidelityFX/backend/dx12/`. These files are reference material and are not compiled into NX.

The `signedbin` directory contains the official v2.3.0 DX12 loader and frame-
generation runtime used by NX. Keep these files from the same SDK release as
the headers. The v2.3 headers request frame-generation swap-chain API 3.1.7;
the v2.2 provider supports only through 3.1.6 and rejects context creation.
The build copies these files into the plugin's `upscalers/fsr` directory:

- `amd_fidelityfx_loader_dx12.dll`
- `amd_fidelityfx_framegeneration_dx12.dll` for frame generation and its DXGI swapchain
- `amd_fidelityfx_upscaler_dx12.dll` for FSR Upscaling 4.1.1

Runtime SHA-256 hashes:

```text
E2D85AA05A9BD9ED8B38935FDF5199372CCA6F74C12015143BB6F945EE1608AA  amd_fidelityfx_loader_dx12.dll
02297BEEDD285E822D3A64F314CF00FAF378DCEC0EDC47FF0C4DD71B3A8C2F18  amd_fidelityfx_framegeneration_dx12.dll
D0DCCCC74A43C44BA435B7A369B456E0970D8A4464E4BD683119B374F2C9FB46  amd_fidelityfx_upscaler_dx12.dll
```

`amd_fidelityfx_upscaler_dx12.dll` (FSR Upscaling 4.1.1, file version
4.1.1.2740) was added on 2026-10-09 from `Kits/FidelityFX/signedbin` at the
v2.3.0 tag; it matched that path's git blob hash. NX's FSR upscaler
(`src/upscaling/fsr_upscaler.cpp`) loads it beside the loader.

NX calls the five exported FSR API functions through function pointers. It does not link an AMD import library. `ffxQuery` enumerates providers for the actual D3D12 device; files being present does not establish GPU support. Context descriptors include the API-version extensions from these pinned headers.

Header SHA-256 hashes:

```text
E1A9D1B559EAF75F4CB401F1C43A66E2F3DC9621ABFEB58B9C6FAC56443177FD  api/include/ffx_api.h
18D1901DBBC881E8131B91C65AD44BB3B4A1DE6C31435D5B75236F16727BA80E  api/include/ffx_api_loader.h
CC0ADC0FFC804DD7CD03C39C15581B575E416383177FFE95060201D52CC0FC49  api/include/ffx_api_types.h
C9AFBC3C4C673723E9E5369A666F0FF54560543B5A93537F8FF453BF1C3BF530  api/include/dx12/ffx_api_dx12.h
E6C42F8A38AAB2C7C4FC6931545A8E5463FDF87349902EC9687D9FE4949A0566  framegeneration/include/ffx_framegeneration.h
396596AF3DF63310674E8036ABD2AD0FCD061E61334E7A2C76653A2BE3C686B4  framegeneration/include/ffx_framegeneration_api_types.h
D533810BBD6FD4F87DFA2C1657C1457C7B1597B66345827D375B081D67127F66  framegeneration/include/dx12/ffx_api_framegeneration_dx12.h
65BE36D5653EB71C10379E0204F7BB7CD6A8AEEC96E6F8CFFC5F59FFEB1F89BF  upscalers/include/ffx_upscale.h
```
