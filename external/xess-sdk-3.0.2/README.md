# Intel XeSS SDK 3.0.2

`inc/xess/xess.h`, `inc/xess/xess_d3d12.h`, `bin/libxess.dll`, `LICENSE.txt` and
`third-party-programs.txt` come unmodified from the official
[intel/xess v3.0.2 release](https://github.com/intel/xess/tree/v3.0.2). Each file
matched the git blob hash of its path at that tag when downloaded on
2026-10-09.

`libxess.dll` is XeSS Super Resolution 2.0.2.68 for D3D12. NX loads it at
runtime from `upscalers/xess` (`src/upscaling/xess_upscaler.cpp`) and does not
link an import library. CMake copies it with `LICENSE.txt` and
`third-party-programs.txt`, as the Intel Simplified Software License requires
for redistribution. The DLL imports the Visual C++ 2015-2022 runtime
(`MSVCP140.dll`, `VCRUNTIME140.dll`, `VCRUNTIME140_1.dll`).

The D3D11 `libxess_dx11.dll` is not used: it runs only on Intel Arc GPUs. XeSS
Frame Generation (`libxess_fg.dll`) and XeLL are not used.

SHA-256:

```text
251659DD84A3E84DE67C886A4186E01F3ECA49B00641906FE38BB6B807E5D5B7  bin/libxess.dll
98DC435F5AED252D83A161FC1F86223F20C67EB863214FE3B5CB215A3F6E3319  inc/xess/xess.h
A582A60C3E39EE6FD6AA4871E23082CFB5EC510F98A19FC04ACF7A7EDB2F6B6C  inc/xess/xess_d3d12.h
```
