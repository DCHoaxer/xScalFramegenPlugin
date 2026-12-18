#include "config/upscaling_settings.hpp"
#include "diagnostics/d3d11_frame_capture.hpp"
#include "dlss/dlss_temporal_pass.hpp"
#include "rendering/d3d11_context_hooks.hpp"
#include "fsr/fsr_runtime.hpp"
#include "platform/diagnostics.hpp"
#include "platform/module.hpp"
#include "plugin_log.hpp"
#include "shim/system_d3d11.hpp"
#include "streamline/streamline_runtime.hpp"
#include "translation/presenter_runtime.hpp"

#include <Windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11on12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

void __cdecl printLog(void*, const char* message)
{
    std::fprintf(stderr, "%s\n", message);
}

struct RequestedSettings final {
    fallout76::dlssFrameGen::UpscalingSettings original = fallout76::dlssFrameGen::upscaling::settings();

    explicit RequestedSettings(bool fsr, bool nativeDlss = false)
    {
        if (nativeDlss) {
            fallout76::dlssFrameGen::upscaling::setSuperResolutionMode(
                fallout76::dlssFrameGen::SuperResolutionMode::off);
            fallout76::dlssFrameGen::upscaling::setReflex(fallout76::dlssFrameGen::NvidiaReflexMode::off);
        }
        if (fsr) {
            fallout76::dlssFrameGen::upscaling::setFrameGenerationBackend(
                fallout76::dlssFrameGen::UpscalerBackend::fsr);
            fallout76::dlssFrameGen::upscaling::setFrameGenerationEnabled(true);
        } else {
            fallout76::dlssFrameGen::upscaling::setFrameGenerationBackend(
                fallout76::dlssFrameGen::UpscalerBackend::off);
            fallout76::dlssFrameGen::upscaling::setFrameGenerationEnabled(false);
        }
    }

    ~RequestedSettings()
    {
        fallout76::dlssFrameGen::upscaling::setFrameGenerationBackend(original.frameGenerationBackend);
        fallout76::dlssFrameGen::upscaling::setFrameGenerationEnabled(original.frameGenerationEnabled);
        fallout76::dlssFrameGen::upscaling::setSuperResolutionMode(original.superResolution);
        fallout76::dlssFrameGen::upscaling::setReflex(original.reflex);
    }
};

LRESULT CALLBACK harnessWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProcW(window, message, wParam, lParam);
}

HRESULT verifyFirstPixel(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* backBuffer,
    const float color[4])
{
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || desc.SampleDesc.Count != 1)
        return E_NOTIMPL;

    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    HRESULT result = device->CreateTexture2D(&desc, nullptr, &staging);
    if (FAILED(result))
        return result;

    context->CopyResource(staging.Get(), backBuffer);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    result = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(result))
        return result;

    const auto* pixel = static_cast<const unsigned char*>(mapped.pData);
    bool matches = true;
    for (std::size_t channel = 0; channel < 4; ++channel) {
        const int expected = static_cast<int>(color[channel] * 255.0f + 0.5f);
        if (std::abs(static_cast<int>(pixel[channel]) - expected) > 2)
            matches = false;
    }
    context->Unmap(staging.Get(), 0);
    return matches ? S_OK : E_FAIL;
}

HRESULT drawAndPresent(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    IDXGISwapChain* swapChain,
    const float color[4])
{
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
    HRESULT result = swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(result))
        return result;

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> renderTarget;
    result = device->CreateRenderTargetView(backBuffer.Get(), nullptr, &renderTarget);
    if (FAILED(result))
        return result;

    context->OMSetRenderTargets(1, renderTarget.GetAddressOf(), nullptr);
    context->ClearRenderTargetView(renderTarget.Get(), color);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    result = verifyFirstPixel(device, context, backBuffer.Get(), color);
    if (FAILED(result))
        return result;
    renderTarget.Reset();
    backBuffer.Reset();
    return swapChain->Present(0, 0);
}

bool declineTemporalReplacement(ID3D11DeviceContext*, void*) noexcept
{
    return false;
}

HRESULT verifyNativeDlssLifecycle(
    ID3D11Device* device, ID3D11DeviceContext* context, IDXGISwapChain* swapChain)
{
    using namespace fallout76::dlssFrameGen;
    const auto check = [](bool condition, const char* message) {
        if (!condition)
            std::fprintf(stderr, "Native DLSS lifecycle: %s\n", message);
        return condition;
    };
    if (!check(!d3d11ContextHooks::attached(), "Off startup attached context hooks"))
        return E_FAIL;
    const UpscalerBackend session = upscaling::sessionBackend();
    const HMODULE ngxModule = GetModuleHandleW(L"_nvngx.dll");
    const HMODULE dlssModule = GetModuleHandleW(L"nvngx_dlss.dll");
    constexpr float color[4] = {0.3f, 0.5f, 0.2f, 1.0f};
    upscaling::setSuperResolutionMode(SuperResolutionMode::dlaa);
    HRESULT result = drawAndPresent(device, context, swapChain, color);
    if (FAILED(result))
        return result;
    if (!check(!d3d11ContextHooks::attached(), "Disabled SR attached context hooks") ||
        !check(dlss::status().state == DlssState::off,
            "Saved SR mode activated DLSS"))
        return E_FAIL;
    result = d3d11ContextHooks::registerTemporalAaReplacementCallback(
        &declineTemporalReplacement, nullptr);
    if (result == S_OK)
        d3d11ContextHooks::unregisterTemporalAaReplacementCallback();
    if (!check(result == S_OK,
            "Disabled SR retained a TAA callback"))
        return E_FAIL;

    context->PSSetShader(nullptr, nullptr, 0);
    context->DrawIndexed(0, 0, 0);
    const UpscalingSettings enabledSettings = upscaling::settings();
    if (!check(enabledSettings.frameGenerationBackend == UpscalerBackend::off &&
            !enabledSettings.frameGenerationEnabled && enabledSettings.reflex == NvidiaReflexMode::off &&
            upscaling::sessionBackend() == session, "SR changed frame generation or Reflex settings") ||
        !check(dlss::status().state == DlssState::off &&
            GetModuleHandleW(L"_nvngx.dll") == ngxModule &&
            GetModuleHandleW(L"nvngx_dlss.dll") == dlssModule,
            "An unverified draw started the DLSS runtime") ||
        !check(!FsrRuntime::instance().hasSwapChain(), "SR created an FSR swap chain"))
        return E_FAIL;
    if (!check(!StreamlineRuntime::instance().active(), "SR started Streamline"))
        return E_FAIL;

    upscaling::setSuperResolutionMode(SuperResolutionMode::off);
    result = drawAndPresent(device, context, swapChain, color);
    if (FAILED(result))
        return result;
    if (!check(dlss::status().state == DlssState::off, "Disabling SR retained its active status"))
        return E_FAIL;
    result = d3d11ContextHooks::registerTemporalAaReplacementCallback(
        &declineTemporalReplacement, nullptr);
    if (!check(result == S_OK, "Disabling SR retained its TAA callback"))
        return E_FAIL;
    d3d11ContextHooks::unregisterTemporalAaReplacementCallback();

    upscaling::setSuperResolutionMode(SuperResolutionMode::dlaa);
    result = drawAndPresent(device, context, swapChain, color);
    if (FAILED(result))
        return result;
    if (!check(!d3d11ContextHooks::attached() &&
            dlss::status().state == DlssState::off,
            "Changing the saved mode activated disabled SR"))
        return E_FAIL;
    result = swapChain->ResizeBuffers(1, 800, 450, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    if (FAILED(result))
        return result;
    result = drawAndPresent(device, context, swapChain, color);
    if (FAILED(result))
        return result;
    return check(!d3d11ContextHooks::attached() &&
        dlss::status().state == DlssState::off,
        "Resize activated disabled SR") ? S_OK : E_FAIL;
}

constexpr std::size_t contextMethodCount = 149;

bool matchesVtableChanges(
    void** original,
    void** replacement,
    const std::array<bool, contextMethodCount>& expectedChanges) noexcept
{
    if (original == nullptr || replacement == nullptr)
        return false;

    for (std::size_t index = 0; index < expectedChanges.size(); ++index) {
        const bool changed = original[index] != replacement[index];
        if (changed != expectedChanges[index])
            return false;
    }
    return true;
}

HRESULT discardBackBufferView(
    ID3D11DeviceContext* context,
    ID3D11Device* device,
    IDXGISwapChain* swapChain)
{
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context1;
    HRESULT result = context->QueryInterface(IID_PPV_ARGS(&context1));
    if (FAILED(result))
        return result;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
    result = swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(result))
        return result;

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> renderTarget;
    result = device->CreateRenderTargetView(backBuffer.Get(), nullptr, &renderTarget);
    if (FAILED(result))
        return result;

    context1->DiscardView(renderTarget.Get());
    return S_OK;
}

}

int main(int argc, char** argv)
{
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    XScalHost host{sizeof(XScalHost), XSCAL_PLUGIN_ABI_VERSION, nullptr, &printLog,
        XSCAL_TARGET_STEAM, nullptr};
    fallout76::dlssFrameGen::setHostLog(&host);
    fallout76::dlssFrameGen::setProxyModule(instance);
    const std::string option = argc == 2 ? argv[1] : "";
    const bool nativeDlss = option == "--native-dlss";
    const bool nativeD3d11 = option == "--native-off" || nativeDlss;
    const bool fsr = option == "--fsr";
    RequestedSettings requestedSettings(fsr, nativeDlss);
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = harnessWindowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = L"Fallout76NxPresenterHarness";
    if (RegisterClassW(&windowClass) == 0) {
        std::fprintf(stderr, "RegisterClassW failed with %lu\n", GetLastError());
        return 1;
    }

    const HWND window = CreateWindowExW(
        0,
        windowClass.lpszClassName,
        L"Fallout76_DLSSFrameGen presenter harness",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        640,
        360,
        nullptr,
        nullptr,
        instance,
        nullptr);
    if (window == nullptr) {
        std::fprintf(stderr, "CreateWindowExW failed with %lu\n", GetLastError());
        return 1;
    }
    DXGI_SWAP_CHAIN_DESC swapChainDesc{};
    swapChainDesc.BufferDesc.Width = 640;
    swapChainDesc.BufferDesc.Height = 360;
    swapChainDesc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapChainDesc.SampleDesc.Count = 1;
    swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapChainDesc.BufferCount = 2;
    swapChainDesc.OutputWindow = window;
    swapChainDesc.Windowed = TRUE;
    swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (nativeD3d11) {
        swapChainDesc.BufferCount = 1;
        swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    }

    Microsoft::WRL::ComPtr<IDXGISwapChain> swapChain;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL selectedFeatureLevel{};
    HRESULT result = fallout76::dlssFrameGen::PresenterRuntime::createDeviceAndSwapChain(
        nullptr,
        nativeD3d11 ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        0,
        nullptr,
        0,
        D3D11_SDK_VERSION,
        &swapChainDesc,
        &swapChain,
        &device,
        &selectedFeatureLevel,
        &context);
    if (FAILED(result)) {
        std::fprintf(stderr, "Presenter creation failed with 0x%08X\n", static_cast<unsigned int>(result));
        DestroyWindow(window);
        return 1;
    }
    if (selectedFeatureLevel < D3D_FEATURE_LEVEL_11_0) {
        std::fprintf(stderr, "Presenter selected an unsupported feature level\n");
        DestroyWindow(window);
        return 1;
    }
    if (fsr && (!fallout76::dlssFrameGen::FsrRuntime::instance().hasSwapChain() ||
            fallout76::dlssFrameGen::upscaling::sessionBackend() != fallout76::dlssFrameGen::UpscalerBackend::fsr)) {
        std::fprintf(stderr, "The FSR probe did not create a FidelityFX swap chain\n");
        DestroyWindow(window);
        return 1;
    }
    if (fsr) {
        constexpr float fsrColor[4] = {0.1f, 0.4f, 0.8f, 1.0f};
        result = drawAndPresent(device.Get(), context.Get(), swapChain.Get(), fsrColor);
        if (FAILED(result)) {
            std::fprintf(stderr, "FSR swap-chain present failed with 0x%08X\n",
                static_cast<unsigned int>(result));
            DestroyWindow(window);
            return 1;
        }
        context->ClearState();
        context->Flush();
        context.Reset();
        device.Reset();
        swapChain.Reset();
        if (fallout76::dlssFrameGen::FsrRuntime::instance().hasSwapChain()) {
            std::fprintf(stderr, "FSR remained active after swap-chain destruction\n");
            DestroyWindow(window);
            return 1;
        }
        DestroyWindow(window);
        UnregisterClassW(windowClass.lpszClassName, instance);
        return 0;
    }

    if (nativeD3d11) {
        if (fallout76::dlssFrameGen::StreamlineRuntime::instance().active()) {
            std::fprintf(stderr, "Streamline started while all rendering features were Off\n");
            DestroyWindow(window);
            return 1;
        }
        Microsoft::WRL::ComPtr<ID3D11On12Device> unexpectedOn12Device;
        if (SUCCEEDED(device.As(&unexpectedOn12Device))) {
            std::fprintf(stderr, "The Off configuration returned a D3D11On12 device\n");
            DestroyWindow(window);
            return 1;
        }
        constexpr float nativeColor[4] = {0.2f, 0.6f, 0.1f, 1.0f};
        result = drawAndPresent(device.Get(), context.Get(), swapChain.Get(), nativeColor);
        if (FAILED(result)) {
            std::fprintf(stderr, "Native Off present failed with 0x%08X\n",
                static_cast<unsigned int>(result));
            DestroyWindow(window);
            return 1;
        }
        if (nativeDlss) {
            result = verifyNativeDlssLifecycle(device.Get(), context.Get(), swapChain.Get());
            if (FAILED(result)) {
                std::fprintf(stderr, "Native DLSS lifecycle failed with HRESULT %ld\n", result);
                DestroyWindow(window);
                return 1;
            }
        }
        context.Reset();
        device.Reset();
        swapChain.Reset();
        if (nativeDlss && fallout76::dlssFrameGen::d3d11ContextHooks::attached()) {
            std::fprintf(stderr, "Native DLSS teardown retained context hooks\n");
            DestroyWindow(window);
            return 1;
        }
        DestroyWindow(window);
        UnregisterClassW(windowClass.lpszClassName, instance);
        return 0;
    }

    if (!fallout76::dlssFrameGen::StreamlineRuntime::instance().active()) {
        std::fprintf(stderr, "Streamline did not initialize using the custom engine identity\n");
        DestroyWindow(window);
        return 1;
    }
    if (fallout76::dlssFrameGen::StreamlineRuntime::instance().start(
            fallout76::dlssFrameGen::StreamlineRenderApi::d3d12)) {
        std::fprintf(stderr, "A second Streamline session was accepted while the first was active\n");
        DestroyWindow(window);
        return 1;
    }

    Microsoft::WRL::ComPtr<ID3D11On12Device> unexpectedOn12Device;
    result = device.As(&unexpectedOn12Device);
    if (SUCCEEDED(result)) {
        std::fprintf(stderr, "Presenter returned a D3D11On12 device\n");
        DestroyWindow(window);
        return 1;
    }

    Microsoft::WRL::ComPtr<IDXGISwapChain4> swapChain4;
    result = swapChain.As(&swapChain4);
    if (FAILED(result)) {
        std::fprintf(stderr, "Returned swap chain does not expose IDXGISwapChain4\n");
        DestroyWindow(window);
        return 1;
    }

    void** const vendorContextVtable = *reinterpret_cast<void***>(context.Get());
    result = fallout76::dlssFrameGen::d3d11ContextHooks::attachForTest(context.Get());
    if (FAILED(result) || !fallout76::dlssFrameGen::d3d11ContextHooks::attached()) {
        std::fprintf(stderr, "D3D11 frame-capture context hook failed with 0x%08X\n", static_cast<unsigned int>(result));
        DestroyWindow(window);
        return 1;
    }

    std::array<bool, contextMethodCount> expectedSteadyHooks{};
    expectedSteadyHooks[9] = true;
    expectedSteadyHooks[12] = true;
    void** const steadyContextVtable = *reinterpret_cast<void***>(context.Get());
    if (!matchesVtableChanges(
            vendorContextVtable,
            steadyContextVtable,
            expectedSteadyHooks)) {
        std::fprintf(stderr, "Steady D3D11 interception replaced unexpected context methods\n");
        DestroyWindow(window);
        return 1;
    }

    result = fallout76::dlssFrameGen::d3d11ContextHooks::suspendContextInterception(context.Get());
    if (FAILED(result)) {
        std::fprintf(stderr, "D3D11 context interception could not be suspended\n");
        DestroyWindow(window);
        return 1;
    }
    if (*reinterpret_cast<void***>(context.Get()) != vendorContextVtable) {
        std::fprintf(stderr, "Steady D3D11 interception did not restore the vendor vtable\n");
        DestroyWindow(window);
        return 1;
    }
    result = discardBackBufferView(context.Get(), device.Get(), swapChain.Get());
    const HRESULT resumeResult =
        fallout76::dlssFrameGen::d3d11ContextHooks::resumeContextInterception(context.Get());
    if (FAILED(result) || FAILED(resumeResult) ||
        *reinterpret_cast<void***>(context.Get()) != steadyContextVtable) {
        std::fprintf(stderr, "D3D11.1 context access failed while interception was suspended\n");
        DestroyWindow(window);
        return 1;
    }

    fallout76::dlssFrameGen::d3d11FrameCapture::request();
    if (*reinterpret_cast<void***>(context.Get()) != steadyContextVtable) {
        std::fprintf(stderr, "D3D11 capture request changed the vtable before Present\n");
        DestroyWindow(window);
        return 1;
    }
    fallout76::dlssFrameGen::d3d11FrameCapture::afterPresent();
    if (fallout76::dlssFrameGen::d3d11FrameCapture::state() !=
        fallout76::dlssFrameGen::d3d11FrameCapture::State::capturing) {
        std::fprintf(stderr, "D3D11 capture did not start after Present\n");
        DestroyWindow(window);
        return 1;
    }

    std::array<bool, contextMethodCount> expectedCaptureHooks{};
    for (const std::size_t index : {
             9U, 12U, 13U, 14U, 15U, 20U, 21U, 38U, 39U,
             40U, 41U, 42U, 46U, 47U, 57U}) {
        expectedCaptureHooks[index] = true;
    }
    void** const captureContextVtable = *reinterpret_cast<void***>(context.Get());
    if (!matchesVtableChanges(
            vendorContextVtable,
            captureContextVtable,
            expectedCaptureHooks)) {
        std::fprintf(stderr, "Bounded capture replaced unexpected D3D11 context methods\n");
        DestroyWindow(window);
        return 1;
    }

    result = fallout76::dlssFrameGen::d3d11ContextHooks::suspendContextInterception(context.Get());
    if (FAILED(result)) {
        std::fprintf(stderr, "Bounded capture interception could not be suspended\n");
        DestroyWindow(window);
        return 1;
    }
    result = discardBackBufferView(context.Get(), device.Get(), swapChain.Get());
    const HRESULT captureResumeResult =
        fallout76::dlssFrameGen::d3d11ContextHooks::resumeContextInterception(context.Get());
    if (FAILED(result) || FAILED(captureResumeResult) ||
        *reinterpret_cast<void***>(context.Get()) != captureContextVtable) {
        std::fprintf(stderr, "D3D11.1 context access failed during bounded capture\n");
        DestroyWindow(window);
        return 1;
    }

    static_cast<void>(fallout76::dlssFrameGen::d3d11ContextHooks::detach());
    if (*reinterpret_cast<void***>(context.Get()) != vendorContextVtable) {
        std::fprintf(stderr, "Capture detach did not restore the vendor D3D11 vtable\n");
        DestroyWindow(window);
        return 1;
    }
    result = fallout76::dlssFrameGen::d3d11ContextHooks::attachForTest(context.Get());
    if (FAILED(result) ||
        *reinterpret_cast<void***>(context.Get()) != steadyContextVtable) {
        std::fprintf(stderr, "Steady D3D11 interception could not be reattached\n");
        DestroyWindow(window);
        return 1;
    }

    constexpr float firstColor[4] = {0.1f, 0.2f, 0.7f, 1.0f};
    result = drawAndPresent(device.Get(), context.Get(), swapChain.Get(), firstColor);
    if (FAILED(result)) {
        std::fprintf(stderr, "First shared-presenter Present failed with 0x%08X\n", static_cast<unsigned int>(result));
        DestroyWindow(window);
        return 1;
    }

    result = swapChain->ResizeBuffers(2, 800, 450, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    if (FAILED(result)) {
        std::fprintf(stderr, "Shared-presenter resize failed with 0x%08X\n", static_cast<unsigned int>(result));
        DestroyWindow(window);
        return 1;
    }

    constexpr float secondColor[4] = {0.6f, 0.1f, 0.2f, 1.0f};
    result = drawAndPresent(device.Get(), context.Get(), swapChain.Get(), secondColor);
    if (FAILED(result)) {
        std::fprintf(stderr, "Second shared-presenter Present failed with 0x%08X\n", static_cast<unsigned int>(result));
        DestroyWindow(window);
        return 1;
    }

    context->ClearState();
    context->Flush();
    static_cast<void>(fallout76::dlssFrameGen::d3d11ContextHooks::detach());
    swapChain4.Reset();
    unexpectedOn12Device.Reset();
    context.Reset();
    device.Reset();
    swapChain.Reset();
    if (fallout76::dlssFrameGen::StreamlineRuntime::instance().active()) {
        std::fprintf(stderr, "Streamline remained active after swap-chain destruction\n");
        DestroyWindow(window);
        return 1;
    }
    DestroyWindow(window);
    UnregisterClassW(windowClass.lpszClassName, instance);
    return 0;
}
