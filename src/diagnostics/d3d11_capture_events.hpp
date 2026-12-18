#pragma once

#include <d3d11.h>

#include <cstddef>
#include <span>

namespace fallout76::dlssFrameGen::d3d11FrameCapture {

#if defined(FALLOUT76_DLSS_FRAME_GEN_ENABLE_CAPTURE)
void captureExecution(
    ID3D11DeviceContext* context,
    const char* call,
    ID3D11Resource* source = nullptr,
    ID3D11Resource* destination = nullptr) noexcept;
void rememberMappedConstantBuffer(
    ID3D11Resource* resource,
    UINT subresource,
    D3D11_MAP mapType,
    const D3D11_MAPPED_SUBRESOURCE& mapped) noexcept;
void saveMappedConstantBuffer(ID3D11Resource* resource, UINT subresource) noexcept;
// bytes stay valid until the next captured write or reset; render thread only
[[nodiscard]] std::span<const std::byte> constantBufferBytes(ID3D11Resource* resource) noexcept;
void temporalAaDrawCompleted() noexcept;
void reset() noexcept;
#else
inline void captureExecution(
    ID3D11DeviceContext*,
    const char*,
    ID3D11Resource* = nullptr,
    ID3D11Resource* = nullptr) noexcept {}
inline void rememberMappedConstantBuffer(
    ID3D11Resource*, UINT, D3D11_MAP, const D3D11_MAPPED_SUBRESOURCE&) noexcept {}
inline void saveMappedConstantBuffer(ID3D11Resource*, UINT) noexcept {}
[[nodiscard]] inline std::span<const std::byte> constantBufferBytes(ID3D11Resource*) noexcept
{
    return {};
}
inline void temporalAaDrawCompleted() noexcept {}
inline void reset() noexcept {}
#endif

}
