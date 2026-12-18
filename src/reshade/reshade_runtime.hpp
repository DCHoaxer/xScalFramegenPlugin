#pragma once

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>

#include <cstdint>
#include <string>

namespace fallout76::dlssFrameGen {

class ReShadeRuntime final {
public:
    ReShadeRuntime() = default;
    ~ReShadeRuntime();

    ReShadeRuntime(const ReShadeRuntime&) = delete;
    ReShadeRuntime& operator=(const ReShadeRuntime&) = delete;

    void initialize(
        ID3D11Device* d3d11Device,
        ID3D11DeviceContext* d3d11Context,
        ID3D12Device* d3d12Device,
        ID3D12CommandQueue* d3d12Queue,
        IDXGISwapChain* swapChain) noexcept;
    void beforePresent() noexcept;
    void afterPresent(HRESULT result) noexcept;
    void beforeResize() noexcept;
    void afterResize() noexcept;
    void stop() noexcept;

    // device chaining for add-ons like Shader Toggler: ReShade only sends draw events for a D3D11
    // device made through its own wrapper, so with ReShade64.dll, ReShade.ini and an add-on present
    // it loads before the game's device and detours d3d11.dll's exports. our D3D12 swap chain is not
    // wrapped (non-proxy ReShade64.dll doesn't hook dxgi), effects still run on the managed runtime.
    // call before every game device creation, only the first call loads
    static void loadForDeviceChaining() noexcept;
    // True when ReShade was loaded by loadForDeviceChaining.
    [[nodiscard]] static bool isDeviceChained() noexcept;

    enum class DeviceApi : std::uint32_t {
        d3d11 = 0xb000,
        d3d12 = 0xc000,
    };

    using CreateEffectRuntime = bool (__cdecl *)(
        DeviceApi, void*, void*, void*, const char*, void**);
    using DestroyEffectRuntime = void (__cdecl *)(void*);
    using UpdateEffectRuntime = void (__cdecl *)(void*);
    using LogMessage = void (__cdecl *)(void*, int, const char*);

private:
    [[nodiscard]] bool load() noexcept;
    [[nodiscard]] bool resolveExports(HMODULE module) noexcept;
    [[nodiscard]] bool create() noexcept;
    void destroy() noexcept;
    void reportDeviceFailure(const char* operation, HRESULT result) noexcept;

    HMODULE module_ = nullptr;
    CreateEffectRuntime createEffectRuntime_ = nullptr;
    DestroyEffectRuntime destroyEffectRuntime_ = nullptr;
    UpdateEffectRuntime updateEffectRuntime_ = nullptr;
    LogMessage logMessage_ = nullptr;
    void* effectRuntime_ = nullptr;
    void* device_ = nullptr;
    void* queue_ = nullptr;
    IDXGISwapChain* swapChain_ = nullptr;
    DeviceApi api_ = DeviceApi::d3d11;
    std::string configPath_;
    bool requested_ = false;
    bool loaded_ = false;
    bool failed_ = false;
    bool firstUpdateLogged_ = false;
    bool deviceFailureLogged_ = false;
};

}
