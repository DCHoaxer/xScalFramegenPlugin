#pragma once

#include <d3d11.h>
#include <wrl/client.h>

namespace fallout76::dlssFrameGen {

enum class DlssSceneMismatch {
    none,
    viewport,
    color,
    motion,
    depth,
    output,
};

struct DlssScene final {
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> color;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depth;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> output;
    UINT renderWidth = 0;
    UINT renderHeight = 0;
    UINT outputWidth = 0;
    UINT outputHeight = 0;
};

[[nodiscard]] DlssSceneMismatch readDlssScene(ID3D11DeviceContext* context,
    UINT renderWidth, UINT renderHeight, UINT outputWidth, UINT outputHeight,
    DlssScene& scene) noexcept;
[[nodiscard]] DlssSceneMismatch readDlssScene(ID3D11DeviceContext* context,
    UINT width, UINT height, DlssScene& scene) noexcept;
[[nodiscard]] const char* dlssSceneMismatchName(DlssSceneMismatch mismatch) noexcept;

}
