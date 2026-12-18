#pragma once

#include <Windows.h>

#include <nvsdk_ngx.h>

struct ID3D12Device;

// the driver's NGX core keeps one session per D3D12 device and Shutdown1 ends it for everyone.
// Direct Frame Generation and DLSS 5 share one device, and DLSS 5's shutdown used to kill the DLSS-G
// session. Both go through these: first acquire inits NGX, last release shuts it down.
namespace fallout76::dlssFrameGen::ngxD3D12Session {

// inits NGX on device, or counts another user of the open session (args then unused); returns the
// NGX init result
[[nodiscard]] NVSDK_NGX_Result acquire(ID3D12Device* device, const char* projectId,
    const char* engineVersion, const wchar_t* dataDirectory,
    const NVSDK_NGX_FeatureCommonInfo* information) noexcept;

// drops one user; the last calls NVSDK_NGX_D3D12_Shutdown1
void release(ID3D12Device* device) noexcept;

}
