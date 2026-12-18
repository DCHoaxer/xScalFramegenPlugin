#pragma once

#include <Windows.h>
#include <d3d11.h>

namespace fallout76::dlssFrameGen::d3d11ContextHooks {

using TemporalAaDrawCallback = void (*)(
    ID3D11DeviceContext* context,
    void* userData) noexcept;
// true only after writing the TAA outputs; false runs native TAA. Restore context state before
// returning, failure included.
using TemporalAaReplacementCallback = bool (*)(
    ID3D11DeviceContext* context,
    void* userData) noexcept;
// runs after the matching draw, before the existing temporal AA callback
using TemporalAaReplacementCompletedCallback = void (*)(
    ID3D11DeviceContext* context,
    void* userData) noexcept;
// true disarms the callback and restores PS SRV0 after this draw; false must leave bindings
// unchanged
using PostTaaDrawCallback = bool (*)(
    ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* sceneView,
    void* userData) noexcept;
using PostTaaDrawCompletedCallback = void (*)(
    ID3D11DeviceContext* context,
    void* userData) noexcept;

// attach/detach/table changes run on the context's render thread. A failed detach keeps forwarding
// methods and a context ref alive; feature callbacks are removed.
[[nodiscard]] HRESULT attach(ID3D11DeviceContext* context) noexcept;
[[nodiscard]] HRESULT attachForTest(ID3D11DeviceContext* context) noexcept;
[[nodiscard]] HRESULT detach() noexcept;
[[nodiscard]] bool attached() noexcept;
[[nodiscard]] HRESULT suspendContextInterception(ID3D11DeviceContext* context) noexcept;
[[nodiscard]] HRESULT resumeContextInterception(ID3D11DeviceContext* context) noexcept;

[[nodiscard]] HRESULT registerTemporalAaDrawCallback(
    TemporalAaDrawCallback callback,
    void* userData) noexcept;
void unregisterTemporalAaDrawCallback() noexcept;
[[nodiscard]] HRESULT registerTemporalAaReplacementCallback(
    TemporalAaReplacementCallback callback,
    void* userData,
    TemporalAaReplacementCompletedCallback completedCallback = nullptr) noexcept;
void unregisterTemporalAaReplacementCallback() noexcept;
[[nodiscard]] HRESULT registerPostTaaDrawCallback(
    PostTaaDrawCallback callback,
    void* userData,
    PostTaaDrawCompletedCallback completedCallback = nullptr) noexcept;
void unregisterPostTaaDrawCallback() noexcept;
void setPostTaaDrawCallbackArmed(bool armed) noexcept;
// hand-off when TAA output is smaller than the upscaler output. PSSetShaderResources binds
// `view` wherever `resource` is bound, and Draw/DrawIndexed with RT0 == `resource` also draws into
// `target` with scaled viewports. Context thread; null clears.
void setTaaOutputSubstitution(ID3D11Resource* resource, ID3D11ShaderResourceView* view,
    ID3D11RenderTargetView* target) noexcept;
// swaps the sampler bound via PSSetSamplers (return same pointer to keep). Context thread; null
// stops.
using SamplerSubstitution = ID3D11SamplerState* (*)(ID3D11SamplerState* sampler) noexcept;
void setSamplerSubstitution(SamplerSubstitution substitution) noexcept;
// scene sizes while scaled targets are applied, zero otherwise. Scaleform's render-size targets go
// to native copies.
void setScaledTargetSizes(UINT nativeWidth, UINT nativeHeight, UINT renderWidth, UINT renderHeight) noexcept;
// drops held RTV/DSV refs (back buffer views included); call on the render thread before the back
// buffers are released or recreated
void releaseCachedViews() noexcept;
void restartTemporalAaShaderDiscovery() noexcept;
[[nodiscard]] bool temporalAaShaderDiscovered() noexcept;

// selects the temporary capture table and records a stack-verified TAA shader without owning the
// render callbacks
[[nodiscard]] HRESULT setCaptureEnabled(bool enabled) noexcept;
void recordTemporalAaShader(ID3D11DeviceContext* context) noexcept;

}
