#pragma once

#include <windows.h>
#include <d3d11.h>

#include <atomic>

namespace fallout76::dlssFrameGen {

extern std::atomic<bool> reflexAvailable;
extern std::atomic<bool> reflexEnabled;
extern std::atomic<bool> reflexRequired;
extern std::atomic<HRESULT> reflexResult;

bool sameTextureDescription(
    const D3D11_TEXTURE2D_DESC& left,
    const D3D11_TEXTURE2D_DESC& right) noexcept;

}
