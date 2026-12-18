#include "shim/system_d3d11.hpp"
#include "translation/back_buffers.hpp"
#include "translation/game_swap_chain.hpp"
#include "translation/queue_fence.hpp"
#include "translation/presenter_runtime.hpp"
#include "config/upscaling_settings.hpp"
#include "streamline/streamline_runtime.hpp"
#include "streamline/taa_streamline_pass.hpp"
#include "streamline/frame_camera_constants.hpp"
#include <DirectXMath.h>
#include "failing_signal_queue.hpp"
#include "fullscreen_swap_chain.hpp"
#include "warp_device.hpp"

#include <dxgi1_6.h>
#include <d3d11sdklayers.h>
#include <d3d12sdklayers.h>
#include <wrl/client.h>

#include <cstdio>
#include <array>
#include <cstring>
#include <string_view>
#include <thread>

namespace {

using namespace fallout76::dlssFrameGen;
using Microsoft::WRL::ComPtr;
using fallout76::dlssFrameGen::tests::require;

struct Window final {
    HWND handle = CreateWindowExW(0, L"STATIC", L"DLSSFrameGen translation test", WS_OVERLAPPEDWINDOW,
        0, 0, 128, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);

    ~Window()
    {
        if (handle != nullptr)
            DestroyWindow(handle);
    }
};

struct WarpQueue final {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Device5> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> gate;

    explicit WarpQueue(bool hardware = false)
    {
        if (hardware) {
            require(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))),
                "Creating diagnostic hardware factory");
            for (UINT index = 0; ; ++index) {
                ComPtr<IDXGIAdapter1> candidate;
                if (factory->EnumAdapters1(index, &candidate) == DXGI_ERROR_NOT_FOUND)
                    break;
                DXGI_ADAPTER_DESC1 description{};
                if (candidate == nullptr || FAILED(candidate->GetDesc1(&description)))
                    continue;
                if ((description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
                    std::wcsstr(description.Description, L"NVIDIA") == nullptr)
                    continue;
                adapter = candidate;
                break;
            }
            require(adapter != nullptr, "Selecting NVIDIA diagnostic adapter");
            require(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                IID_PPV_ARGS(&device))), "Creating NVIDIA diagnostic device");
        } else {
            fallout76::dlssFrameGen::tests::createWarpDevice(factory, device);
            require(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))),
                "Selecting the WARP adapter for native D3D11 sharing");
        }
        queue = fallout76::dlssFrameGen::tests::createDirectQueue(device.Get());
        require(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))),
            "Creating queue gate");
    }

    ~WarpQueue()
    {
        if (gate != nullptr)
            static_cast<void>(gate->Signal(100));
    }
};

void createNativeD3D11Device(
    WarpQueue& warp,
    ComPtr<ID3D11Device>& device,
    ComPtr<ID3D11DeviceContext>& context)
{
    require(SUCCEEDED(SystemD3D11::instance().createDevice(
        warp.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &device, nullptr, &context)),
        "Creating native D3D11 on the WARP adapter");
}

GameSwapChainCreateInfo nativeCreateInfo(
    IDXGISwapChain* swapChain,
    ID3D11Device* device,
    ID3D11DeviceContext* context)
{
    GameSwapChainCreateInfo createInfo;
    createInfo.mode = GameSwapChainMode::nativeD3D11;
    createInfo.nativeSwapChain = swapChain;
    createInfo.presentedSwapChain = swapChain;
    createInfo.d3d11Device = device;
    createInfo.immediateContext = context;
    return createInfo;
}

GameSwapChainCreateInfo sharedPresenterCreateInfo(
    IDXGISwapChain* swapChain,
    IDXGIFactory6* factory,
    ID3D11Device* d3d11Device,
    ID3D11DeviceContext* d3d11Context,
    ID3D12Device* d3d12Device,
    ID3D12CommandQueue* presentQueue,
    ID3D12CommandQueue* nativeQueue)
{
    GameSwapChainCreateInfo createInfo;
    createInfo.mode = GameSwapChainMode::sharedD3D12Presenter;
    createInfo.nativeSwapChain = swapChain;
    createInfo.presentedSwapChain = swapChain;
    createInfo.swapChainFactory = factory;
    createInfo.d3d11Device = d3d11Device;
    createInfo.immediateContext = d3d11Context;
    createInfo.d3d12Device = d3d12Device;
    createInfo.queueCreationDevice = d3d12Device;
    createInfo.presentCommandQueue = presentQueue;
    createInfo.nativeCommandQueue = nativeQueue;
    return createInfo;
}

void testFenceTimeouts()
{
    WarpQueue warp;
    QueueFence fence;
    require(SUCCEEDED(fence.create(warp.device.Get(), warp.queue.Get())), "Creating QueueFence");
    require(SUCCEEDED(fence.waitFor(0, 0)), "Initial fence must be complete");
    require(SUCCEEDED(warp.queue->Wait(warp.gate.Get(), 1)), "Blocking first submission");
    UINT64 first = 0;
    require(SUCCEEDED(fence.signal(&first)), "Signaling first submission");
    require(fence.completionStatus(first) == S_FALSE,
        "Blocked submission must report incomplete without waiting");
    require(fence.waitFor(first, 20) == HRESULT_FROM_WIN32(ERROR_TIMEOUT),
        "Blocked submission must time out");

    ComPtr<ID3D12Fence> marker;
    require(SUCCEEDED(warp.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&marker))),
        "Creating completion marker");
    require(SUCCEEDED(warp.queue->Signal(marker.Get(), 1)), "Queuing completion marker");
    require(SUCCEEDED(warp.queue->Wait(warp.gate.Get(), 2)), "Blocking second submission");
    UINT64 second = 0;
    require(SUCCEEDED(fence.signal(&second)), "Signaling second submission");
    require(SUCCEEDED(warp.gate->Signal(1)), "Completing first submission");
    const ULONGLONG started = GetTickCount64();
    while (marker->GetCompletedValue() < 1 && GetTickCount64() - started < 5000)
        Sleep(1);
    require(marker->GetCompletedValue() == 1, "First submission must complete");
    // first wait is signaled, second GPU submission still blocked
    require(SUCCEEDED(fence.waitFor(first, 0)), "Completed submission must succeed without waiting");
    require(fence.waitFor(second, 30) == HRESULT_FROM_WIN32(ERROR_TIMEOUT),
        "Old event wake must not complete a newer submission");
    require(SUCCEEDED(warp.gate->Signal(2)), "Completing second submission");
    require(SUCCEEDED(fence.waitFor(second)), "Second submission must complete after unblock");
    require(fence.completionStatus(second) == S_OK,
        "Completed submission must report ready");
    require(SUCCEEDED(fence.wait()), "Queue drain must complete");
}

void testFailedSignal()
{
    WarpQueue warp;
    const auto queue = Microsoft::WRL::Make<FailingSignalQueue>(warp.queue.Get());
    require(queue != nullptr, "Creating failing queue wrapper");
    QueueFence fence;
    require(SUCCEEDED(fence.create(warp.device.Get(), queue.Get())), "Creating signal failure fence");
    UINT64 completed = 0;
    require(SUCCEEDED(fence.signal(&completed)), "Signaling earlier submission");
    require(SUCCEEDED(fence.waitFor(completed)), "Completing earlier submission");

    ComPtr<ID3D12CommandAllocator> allocator;
    require(SUCCEEDED(warp.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
        IID_PPV_ARGS(&allocator))), "Creating pending allocator");
    ComPtr<ID3D12GraphicsCommandList> commands;
    require(SUCCEEDED(warp.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        allocator.Get(), nullptr, IID_PPV_ARGS(&commands))), "Creating pending command list");
    require(SUCCEEDED(commands->Close()), "Closing pending command list");
    require(SUCCEEDED(queue->Wait(warp.gate.Get(), 1)), "Blocking submitted work");
    ID3D12CommandList* lists[] = {commands.Get()};
    queue->ExecuteCommandLists(1, lists);

    queue->failNextSignal = true;
    UINT64 pending = completed;
    require(fence.signal(&pending) == E_FAIL, "Injected queue Signal must fail");
    require(pending > completed, "Signal failure must preserve a new pending target");
    require(fence.waitFor(pending, 20) == HRESULT_FROM_WIN32(ERROR_TIMEOUT),
        "Failed signal must not permit allocator reuse");

    UINT64 retirement = 0;
    require(SUCCEEDED(fence.signal(&retirement)), "Queuing a later retirement signal");
    require(retirement > pending, "Retirement must cover the failed signal target");
    require(fence.waitFor(pending, 20) == HRESULT_FROM_WIN32(ERROR_TIMEOUT),
        "Retirement signal must remain pending behind earlier work");
    require(SUCCEEDED(warp.gate->Signal(1)), "Unblocking submitted work");
    require(SUCCEEDED(fence.waitFor(retirement)), "Completing queue retirement");
    require(SUCCEEDED(fence.waitFor(pending, 0)), "Later queue signal must cover earlier work");
    require(SUCCEEDED(allocator->Reset()), "Allocator may reset after retirement completes");
}

void testRemovedDevice()
{
    WarpQueue warp;
    QueueFence fence;
    require(SUCCEEDED(fence.create(warp.device.Get(), warp.queue.Get())), "Creating removal fence");
    warp.device->RemoveDevice();
    require(FAILED(warp.device->GetDeviceRemovedReason()), "Device must report removal");
    require(FAILED(fence.completionStatus(0)),
        "Removal sentinel must not report a ready fence");
    require(FAILED(fence.waitFor(0)), "Removal sentinel must not count as completion");
}

DXGI_SWAP_CHAIN_DESC swapChainDescription(HWND window);

void testPresentCopyFailureLatch()
{
    Window window;
    require(window.handle != nullptr, "Creating copy-failure window");
    WarpQueue warp;
    const auto failingQueue = Microsoft::WRL::Make<FailingSignalQueue>(warp.queue.Get());
    require(failingQueue != nullptr, "Creating copy-failure queue wrapper");

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    createNativeD3D11Device(warp, device, context);

    DXGI_SWAP_CHAIN_DESC description = swapChainDescription(window.handle);
    ComPtr<IDXGISwapChain> native;
    require(SUCCEEDED(warp.factory->CreateSwapChain(
        warp.queue.Get(), &description, &native)), "Creating copy-failure swap chain");
    ComPtr<IDXGISwapChain> wrapper;
    const GameSwapChainCreateInfo createInfo = sharedPresenterCreateInfo(
        native.Get(), warp.factory.Get(), device.Get(), context.Get(), warp.device.Get(),
        warp.queue.Get(), failingQueue.Get());
    require(SUCCEEDED(GameSwapChain::create(createInfo, &wrapper)),
        "Creating copy-failure shared-presenter wrapper");

    failingQueue->failNextSignal = true;
    require(wrapper->Present(0, 0) == E_FAIL,
        "Injected shared-presenter copy failure was not returned");
    const UINT failedSignalCalls = failingQueue->signalCalls;
    require(failedSignalCalls != 0,
        "Shared-presenter Present did not signal its release fence");
    require(wrapper->Present(0, 0) == E_FAIL,
        "Shared-presenter copy failure was not retained");
    require(failingQueue->signalCalls == failedSignalCalls,
        "Retained shared-presenter copy failure submitted another copy");
    require(SUCCEEDED(wrapper->ResizeBuffers(
        2, 160, 80, DXGI_FORMAT_R8G8B8A8_UNORM, 0)),
        "Back-buffer recreation did not clear the shared-presenter copy failure");
    const UINT resizeSignalCalls = failingQueue->signalCalls;
    require(SUCCEEDED(wrapper->Present(0, 0)),
        "Present did not resume after back-buffer recreation");
    require(failingQueue->signalCalls > resizeSignalCalls,
        "Present did not submit a copy after back-buffer recreation");
}

DXGI_SWAP_CHAIN_DESC swapChainDescription(HWND window)
{
    DXGI_SWAP_CHAIN_DESC description{};
    description.BufferDesc.Width = 128;
    description.BufferDesc.Height = 64;
    description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = 2;
    description.OutputWindow = window;
    description.Windowed = TRUE;
    description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    return description;
}

std::array<unsigned char, 4> readFirstPixel(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* texture)
{
    D3D11_TEXTURE2D_DESC description{};
    texture->GetDesc(&description);
    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    description.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    require(SUCCEEDED(device->CreateTexture2D(&description, nullptr, &staging)),
        "Creating pixel readback texture");
    context->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    require(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)),
        "Mapping pixel readback texture");
    std::array<unsigned char, 4> pixel{};
    std::memcpy(pixel.data(), mapped.pData, pixel.size());
    context->Unmap(staging.Get(), 0);
    return pixel;
}

void testFullscreenTarget(bool sharedPresenter)
{
    Window window;
    require(window.handle != nullptr, "Creating fullscreen-target window");
    WarpQueue warp;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    createNativeD3D11Device(warp, device, context);
    DXGI_SWAP_CHAIN_DESC description = swapChainDescription(window.handle);
    if (!sharedPresenter)
        description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ComPtr<IDXGISwapChain> native;
    IUnknown* swapChainDevice = sharedPresenter
        ? static_cast<IUnknown*>(warp.queue.Get()) : static_cast<IUnknown*>(device.Get());
    require(SUCCEEDED(warp.factory->CreateSwapChain(swapChainDevice, &description, &native)),
        "Creating fullscreen-target swap chain");
    ComPtr<IDXGISwapChain4> native4;
    require(SUCCEEDED(native.As(&native4)), "Querying fullscreen-target swap chain");
    ComPtr<IDXGIOutput> output;
    // WARP has no containing output, use the desktop adapter's
    for (UINT adapterIndex = 0; output == nullptr; ++adapterIndex) {
        ComPtr<IDXGIAdapter1> adapter;
        if (warp.factory->EnumAdapters1(adapterIndex, &adapter) == DXGI_ERROR_NOT_FOUND)
            break;
        if (adapter == nullptr)
            break;
        for (UINT outputIndex = 0; ; ++outputIndex) {
            ComPtr<IDXGIOutput> candidate;
            if (adapter->EnumOutputs(outputIndex, &candidate) == DXGI_ERROR_NOT_FOUND)
                break;
            if (candidate == nullptr)
                break;
            DXGI_OUTPUT_DESC outputDescription{};
            if (SUCCEEDED(candidate->GetDesc(&outputDescription)) &&
                outputDescription.Monitor == MonitorFromWindow(window.handle, MONITOR_DEFAULTTONEAREST)) {
                output = candidate;
                break;
            }
        }
    }
    require(output != nullptr, "Reading fullscreen-target desktop output");
    const auto proxy = Microsoft::WRL::Make<FullscreenSwapChain>(native4.Get());
    require(proxy != nullptr, "Creating fullscreen-target proxy");
    const GameSwapChainCreateInfo createInfo = sharedPresenter
        ? sharedPresenterCreateInfo(proxy.Get(), warp.factory.Get(), device.Get(), context.Get(),
            warp.device.Get(), warp.queue.Get(), warp.queue.Get())
        : nativeCreateInfo(proxy.Get(), device.Get(), context.Get());
    ComPtr<IDXGISwapChain> wrapper;
    require(SUCCEEDED(GameSwapChain::create(createInfo, &wrapper)),
        "Creating fullscreen-target wrapper");
    ComPtr<ID3D11Texture2D> originalBuffer;
    require(SUCCEEDED(wrapper->GetBuffer(0, IID_PPV_ARGS(&originalBuffer))),
        "Reading buffer before fullscreen-target transitions");
    require(SUCCEEDED(wrapper->SetFullscreenState(TRUE, output.Get())),
        "Fullscreen transition with an explicit output failed");
    require(proxy->requestedFullscreen && proxy->requestedOutput == output.Get(),
        "Fullscreen transition must retain the requested output");
    require(SUCCEEDED(wrapper->SetFullscreenState(FALSE, output.Get())),
        "Windowed transition with a retained output failed");
    require(!proxy->requestedFullscreen && proxy->requestedOutput == nullptr,
        "Windowed transition must pass a null output to DXGI");
    if (sharedPresenter) {
        require(proxy->bufferResizeCalls == 2,
            "Shared-presenter fullscreen transitions must refresh native buffers");
        ComPtr<ID3D11Texture2D> currentBuffer;
        require(SUCCEEDED(wrapper->GetBuffer(0, IID_PPV_ARGS(&currentBuffer))) &&
            currentBuffer.Get() == originalBuffer.Get(),
            "Fullscreen transitions changed the shared game buffer");
    }
}

void diagnoseReShade(bool hardware, bool streamline = false, bool toggleFrameGeneration = false)
{
    ComPtr<ID3D12Debug> debug;
    const HRESULT debugResult = D3D12GetDebugInterface(IID_PPV_ARGS(&debug));
    std::printf("D3D12 debug interface: %08X\n", static_cast<unsigned>(debugResult));
    if (debug != nullptr)
        debug->EnableDebugLayer();
    Window window;
    require(window.handle != nullptr, "Creating ReShade diagnostic window");
    SetWindowPos(window.handle, nullptr, 0, 0, 660, 400, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(window.handle, SW_SHOWNOACTIVATE);
    WarpQueue warp(hardware);
    DXGI_ADAPTER_DESC adapterDescription{};
    static_cast<void>(warp.adapter->GetDesc(&adapterDescription));
    std::printf("Diagnostic adapter: %ls\n", adapterDescription.Description);
    ComPtr<ID3D12InfoQueue> messages12;
    static_cast<void>(warp.device.As(&messages12));
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    HRESULT deviceResult = SystemD3D11::instance().createDevice(
        warp.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_DEBUG,
        nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
    std::printf("D3D11 debug device: %08X\n", static_cast<unsigned>(deviceResult));
    if (FAILED(deviceResult))
        createNativeD3D11Device(warp, device, context);
    ComPtr<ID3D11InfoQueue> messages11;
    static_cast<void>(device.As(&messages11));
    const auto dumpMessages = [&] {
        if (messages12 != nullptr) {
            const UINT64 count = messages12->GetNumStoredMessagesAllowedByRetrievalFilter();
            for (UINT64 index = 0; index < count && index < 200; ++index) {
                SIZE_T size = 0;
                static_cast<void>(messages12->GetMessage(index, nullptr, &size));
                std::vector<unsigned char> data(size);
                auto* message = reinterpret_cast<D3D12_MESSAGE*>(data.data());
                if (SUCCEEDED(messages12->GetMessage(index, message, &size)) &&
                    message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
                    std::printf("D3D12 severity=%u id=%u: %s\n",
                        message->Severity, message->ID, message->pDescription);
                }
            }
            messages12->ClearStoredMessages();
        }
        if (messages11 != nullptr) {
            const UINT64 count = messages11->GetNumStoredMessagesAllowedByRetrievalFilter();
            for (UINT64 index = 0; index < count && index < 200; ++index) {
                SIZE_T size = 0;
                static_cast<void>(messages11->GetMessage(index, nullptr, &size));
                std::vector<unsigned char> data(size);
                auto* message = reinterpret_cast<D3D11_MESSAGE*>(data.data());
                if (SUCCEEDED(messages11->GetMessage(index, message, &size)) &&
                    message->Severity <= D3D11_MESSAGE_SEVERITY_WARNING) {
                    std::printf("D3D11 severity=%u id=%u: %s\n",
                        message->Severity, message->ID, message->pDescription);
                }
            }
            messages11->ClearStoredMessages();
        }
        std::fflush(stdout);
    };
    DXGI_SWAP_CHAIN_DESC description = swapChainDescription(window.handle);
    description.BufferDesc.Width = 640;
    description.BufferDesc.Height = 360;
    ComPtr<IDXGISwapChain> wrapper;
    ComPtr<FullscreenSwapChain> proxy;
    HRESULT createResult;
    if (streamline) {
        upscaling::setFrameGenerationBackend(UpscalerBackend::nvidia);
        upscaling::setFrameGenerationEnabled(false);
        upscaling::setReflex(NvidiaReflexMode::onWithBoost);
        upscaling::setSuperResolutionMode(SuperResolutionMode::off);
        context.Reset();
        device.Reset();
        createResult = PresenterRuntime::createDeviceAndSwapChain(
            warp.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_DEBUG,
            nullptr, 0, D3D11_SDK_VERSION, &description, &wrapper, &device, nullptr, &context);
        std::printf("Streamline active=%u; session backend=%u\n",
            StreamlineRuntime::instance().active(), upscaling::sessionBackend());
        messages11.Reset();
        if (device != nullptr)
            static_cast<void>(device.As(&messages11));
    } else {
        ComPtr<IDXGISwapChain> native;
        require(SUCCEEDED(warp.factory->CreateSwapChain(warp.queue.Get(), &description, &native)),
            "Creating ReShade diagnostic swap chain");
        ComPtr<IDXGISwapChain4> native4;
        require(SUCCEEDED(native.As(&native4)), "Querying ReShade diagnostic swap chain");
        proxy = Microsoft::WRL::Make<FullscreenSwapChain>(native4.Get());
        const GameSwapChainCreateInfo createInfo = sharedPresenterCreateInfo(
            proxy.Get(), warp.factory.Get(), device.Get(), context.Get(), warp.device.Get(),
            warp.queue.Get(), warp.queue.Get());
        createResult = GameSwapChain::create(createInfo, &wrapper);
    }
    std::printf("GameSwapChain create: %08X; ReShade loaded: %u\n",
        static_cast<unsigned>(createResult), GetModuleHandleW(L"ReShade64.dll") != nullptr);
    dumpMessages();
    require(SUCCEEDED(createResult), "Creating ReShade diagnostic wrapper");
    for (unsigned frame = 0; frame < (toggleFrameGeneration ? 600U : 60U); ++frame) {
        if (toggleFrameGeneration && frame == 10) {
            upscaling::setFrameGenerationEnabled(true);
            frameGeneration::setEnabled(true);
        }
        ComPtr<ID3D11Texture2D> buffer;
        require(SUCCEEDED(wrapper->GetBuffer(0, IID_PPV_ARGS(&buffer))),
            "Reading ReShade diagnostic game buffer");
        ComPtr<ID3D11RenderTargetView> target;
        require(SUCCEEDED(device->CreateRenderTargetView(buffer.Get(), nullptr, &target)),
            "Creating ReShade diagnostic game target");
        const float color[] = {0.2f, 0.4f, 0.6f, 1.0f};
        context->ClearRenderTargetView(target.Get(), color);
        const HRESULT presentResult = wrapper->Present(0, 0);
        std::printf("Frame %u: present=%08X removed12=%08X removed11=%08X\n", frame,
            static_cast<unsigned>(presentResult),
            static_cast<unsigned>(warp.device->GetDeviceRemovedReason()),
            static_cast<unsigned>(device->GetDeviceRemovedReason()));
        if (toggleFrameGeneration && frame % 30 == 0) {
            const auto state = frameGeneration::status();
            std::printf("FG requested=%u state=%u result=%08X (no synthetic TAA inputs)\n",
                frameGeneration::enabled(), state.state, static_cast<unsigned>(state.result));
        }
        dumpMessages();
        require(SUCCEEDED(presentResult) && SUCCEEDED(warp.device->GetDeviceRemovedReason()) &&
            SUCCEEDED(device->GetDeviceRemovedReason()),
            "ReShade diagnostic presentation failed or lost a graphics device");
        Sleep(10);
    }
    const HRESULT fullscreenResult = streamline ? S_FALSE : wrapper->SetFullscreenState(TRUE, nullptr);
    std::printf("Simulated fullscreen/native refresh: %08X; resize calls=%u\n",
        static_cast<unsigned>(fullscreenResult), proxy != nullptr ? proxy->bufferResizeCalls : 0);
    dumpMessages();
    for (unsigned frame = 0; frame < 20; ++frame) {
        const HRESULT result = wrapper->Present(0, 0);
        std::printf("After resize %u: present=%08X removed12=%08X removed11=%08X\n", frame,
            static_cast<unsigned>(result),
            static_cast<unsigned>(warp.device->GetDeviceRemovedReason()),
            static_cast<unsigned>(device->GetDeviceRemovedReason()));
        dumpMessages();
        require(SUCCEEDED(result) && SUCCEEDED(warp.device->GetDeviceRemovedReason()) &&
            SUCCEEDED(device->GetDeviceRemovedReason()),
            "ReShade diagnostic presentation after refresh failed or lost a graphics device");
        Sleep(10);
    }
    wrapper.Reset();
    dumpMessages();
}

void diagnoseSyntheticFrameGeneration()
{
    ComPtr<ID3D12Debug> debug;
    require(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))), "Enabling FG debug layer");
    debug->EnableDebugLayer();
    Window window;
    require(window.handle != nullptr, "Creating synthetic FG window");
    SetWindowPos(window.handle, nullptr, 0, 0, 660, 400, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(window.handle, SW_SHOWNOACTIVATE);
    WarpQueue gpu(true);
    auto& runtime = StreamlineRuntime::instance();
    require(runtime.start(StreamlineRenderApi::d3d12), "Starting synthetic FG Streamline");
    require(SUCCEEDED(runtime.setD3D12Device(gpu.device.Get())), "Registering synthetic FG device");
    {
        ComPtr<ID3D12Device> queueDevice;
        require(SUCCEEDED(runtime.deviceForQueue(gpu.device.Get(), &queueDevice)),
            "Querying synthetic FG device proxy");
        ComPtr<ID3D12CommandQueue> presentQueue = tests::createDirectQueue(queueDevice.Get());
        ComPtr<ID3D12CommandQueue> queue;
        require(SUCCEEDED(runtime.nativeCommandQueue(presentQueue.Get(), &queue)),
            "Querying synthetic FG native game queue");
        ComPtr<IDXGIFactory6> factory;
        require(SUCCEEDED(runtime.factoryForSwapChain(gpu.factory.Get(), &factory)),
            "Querying synthetic FG factory");
        DXGI_SWAP_CHAIN_DESC description = swapChainDescription(window.handle);
        description.BufferDesc.Width = 640;
        description.BufferDesc.Height = 360;
        description.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        ComPtr<IDXGISwapChain> swapChain;
        require(SUCCEEDED(factory->CreateSwapChain(presentQueue.Get(), &description, &swapChain)),
            "Creating synthetic FG swap chain");
        ComPtr<IDXGISwapChain3> swapChain3;
        require(SUCCEEDED(swapChain.As(&swapChain3)), "Querying synthetic FG buffer index");
        ComPtr<ID3D12InfoQueue> messages;
        require(SUCCEEDED(gpu.device.As(&messages)), "Querying synthetic FG debug messages");
        const auto dumpErrors = [&] {
            const UINT64 count = messages->GetNumStoredMessagesAllowedByRetrievalFilter();
            for (UINT64 index = 0; index < count && index < 100; ++index) {
                SIZE_T size = 0;
                static_cast<void>(messages->GetMessage(index, nullptr, &size));
                std::vector<unsigned char> data(size);
                auto* message = reinterpret_cast<D3D12_MESSAGE*>(data.data());
                if (SUCCEEDED(messages->GetMessage(index, message, &size)) &&
                    message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
                    std::printf("D3D12 severity=%u id=%u: %s\n",
                        message->Severity, message->ID, message->pDescription);
            }
            messages->ClearStoredMessages();
            std::fflush(stdout);
        };
        std::array<ComPtr<ID3D12Resource>, 3> inputs;
        const DXGI_FORMAT formats[] = {
            DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM};
        D3D12_DESCRIPTOR_HEAP_DESC heapDescription{};
        heapDescription.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDescription.NumDescriptors = 3;
        ComPtr<ID3D12DescriptorHeap> heap;
        require(SUCCEEDED(gpu.device->CreateDescriptorHeap(&heapDescription, IID_PPV_ARGS(&heap))),
            "Creating synthetic FG clear descriptors");
        ComPtr<ID3D12CommandAllocator> allocator;
        require(SUCCEEDED(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(&allocator))), "Creating synthetic FG initialization allocator");
        ComPtr<ID3D12GraphicsCommandList> commands;
        require(SUCCEEDED(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator.Get(), nullptr, IID_PPV_ARGS(&commands))), "Creating synthetic FG initialization commands");
        auto descriptor = heap->GetCPUDescriptorHandleForHeapStart();
        const UINT descriptorSize = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for (unsigned index = 0; index < inputs.size(); ++index) {
            D3D12_HEAP_PROPERTIES properties{};
            properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC resource{};
            resource.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            resource.Width = 640;
            resource.Height = 360;
            resource.DepthOrArraySize = 1;
            resource.MipLevels = 1;
            resource.Format = formats[index];
            resource.SampleDesc.Count = 1;
            resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            require(SUCCEEDED(gpu.device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE,
                &resource, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&inputs[index]))),
                "Creating synthetic FG input");
            gpu.device->CreateRenderTargetView(inputs[index].Get(), nullptr, descriptor);
            const float clear[] = {index == 0 ? 0.5f : 0.0f, 0.0f, 0.0f, 1.0f};
            commands->ClearRenderTargetView(descriptor, clear, 0, nullptr);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = inputs[index].Get();
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            commands->ResourceBarrier(1, &barrier);
            descriptor.ptr += descriptorSize;
        }
        require(SUCCEEDED(commands->Close()), "Closing synthetic FG initialization commands");
        ID3D12CommandList* lists[] = {commands.Get()};
        queue->ExecuteCommandLists(1, lists);
        QueueFence completion;
        require(SUCCEEDED(completion.create(gpu.device.Get(), queue.Get())) &&
            SUCCEEDED(completion.wait()), "Waiting for synthetic FG input initialization");
        ComPtr<ID3D12Fence> ready;
        ComPtr<ID3D12Fence> released;
        require(SUCCEEDED(gpu.device->CreateFence(1, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ready))) &&
            SUCCEEDED(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&released))),
            "Creating synthetic FG ingress fences");
        FrameGenerationIngressFrame ingress;
        ingress.depth = {inputs[0].Get(), D3D12_RESOURCE_STATE_COMMON, {0, 0, 640, 360}};
        ingress.motionVectors = {inputs[1].Get(), D3D12_RESOURCE_STATE_COMMON, {0, 0, 640, 360}};
        ingress.hudLessColor = {inputs[2].Get(), D3D12_RESOURCE_STATE_COMMON, {0, 0, 640, 360}};
        ingress.readyFence = ready.Get();
        ingress.readyValue = 1;
        ingress.releaseFence = released.Get();
        ingress.releaseValue = 1;
        FrameGenerationPresent present;
        require(SUCCEEDED(present.create(gpu.device.Get(), queue.Get())), "Creating synthetic FG submission");
        StreamlineFrameCoordinator coordinator(0);
        require(coordinator.start() == StreamlineFrameResult::completed, "Starting synthetic FG coordinator");
        StreamlineFrameSettings settings;
        settings.frameGeneration.enabled = true;
        settings.frameGeneration.framesToGenerate = 1;
        settings.frameGeneration.backBufferCount = 2;
        settings.reflex.enabled = true;
        settings.reflex.boost = true;
        require(coordinator.applySettings(settings) == StreamlineFrameResult::completed,
            "Enabling synthetic frame generation");
        SceneCamera camera;
        DirectX::XMFLOAT4X4 matrix;
        DirectX::XMStoreFloat4x4(&matrix, DirectX::XMMatrixIdentity());
        std::memcpy(camera.view.data(), &matrix, sizeof(matrix));
        DirectX::XMStoreFloat4x4(&matrix, DirectX::XMMatrixPerspectiveFovLH(1.0f, 640.0f / 360.0f, 0.1f, 1000.0f));
        std::memcpy(camera.projection.data(), &matrix, sizeof(matrix));
        camera.viewProjection = camera.projection;
        camera.nearPlane = 0.1f;
        camera.farPlane = 1000.0f;
        camera.verticalFov = 1.0f;
        camera.aspectRatio = 640.0f / 360.0f;
        unsigned generatedFrames = 0;
        for (unsigned frame = 0; frame < 1200; ++frame) {
            require(coordinator.beginFrameToken(frame) == StreamlineFrameResult::completed,
                "Beginning synthetic FG frame token");
            static_cast<void>(coordinator.sleepForReflex());
            static_cast<void>(coordinator.markReflex(StreamlineReflexMarker::simulationStart));
            StreamlineCameraConstants constants;
            require(SUCCEEDED(makeFrameCameraConstants(camera, frame == 0 ? nullptr : &camera,
                640, 360, frame == 0, constants)), "Creating synthetic FG camera constants");
            require(coordinator.setConstants(constants) == StreamlineFrameResult::completed,
                "Submitting synthetic FG camera constants");
            static_cast<void>(coordinator.markReflex(StreamlineReflexMarker::simulationEnd));
            static_cast<void>(coordinator.markReflex(StreamlineReflexMarker::renderSubmitStart));
            ComPtr<ID3D12Resource> buffer;
            require(SUCCEEDED(swapChain->GetBuffer(swapChain3->GetCurrentBackBufferIndex(),
                IID_PPV_ARGS(&buffer))), "Reading synthetic FG game back buffer");
            FrameGenerationSubmission submission;
            ingress.releaseValue = frame + 1;
            const HRESULT submitResult = present.submit(coordinator, ingress,
                {buffer.Get(), D3D12_RESOURCE_STATE_PRESENT, {0, 0, 640, 360}}, false, submission);
            static_cast<void>(coordinator.markReflex(StreamlineReflexMarker::renderSubmitEnd));
            static_cast<void>(coordinator.markReflex(StreamlineReflexMarker::presentStart));
            const HRESULT presentResult = SUCCEEDED(submitResult) ? swapChain->Present(0, 0) : submitResult;
            static_cast<void>(coordinator.markReflex(StreamlineReflexMarker::presentEnd));
            StreamlineFrameGenerationState state;
            const auto stateResult = coordinator.readFrameGenerationState(state);
            const HRESULT retireResult = submission.valid() ? present.completePresent(submission,
                state.inputsProcessingCompletionFence, state.inputsProcessingCompletionFenceValue) : E_FAIL;
            coordinator.finishFrame();
            if (state.presentedFrames > 1)
                ++generatedFrames;
            if (frame % 30 == 0 || FAILED(presentResult) || FAILED(retireResult))
                std::printf("Synthetic FG frame=%u submit=%08X present=%08X retire=%08X stateResult=%u status=%u presented=%u removed=%08X\n",
                    frame, static_cast<unsigned>(submitResult), static_cast<unsigned>(presentResult),
                    static_cast<unsigned>(retireResult), stateResult, state.status, state.presentedFrames,
                    static_cast<unsigned>(gpu.device->GetDeviceRemovedReason()));
            dumpErrors();
            require(SUCCEEDED(presentResult) && SUCCEEDED(retireResult) &&
                SUCCEEDED(gpu.device->GetDeviceRemovedReason()), "Synthetic FG submission failed");
            Sleep(5);
        }
        std::printf("Synthetic frames with interpolation: %u\n", generatedFrames);
        require(SUCCEEDED(present.retire()), "Retiring synthetic FG submissions");
        static_cast<void>(coordinator.disableFrameGeneration());
        require(generatedFrames != 0, "Synthetic FG did not report any interpolated presents");
    }
    runtime.shutdown();
}

void testNativeResizeFailure()
{
    Window window;
    require(window.handle != nullptr, "Creating native test window");
    DXGI_SWAP_CHAIN_DESC description = swapChainDescription(window.handle);
    description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ComPtr<IDXGISwapChain> native;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    require(SUCCEEDED(SystemD3D11::instance().createDeviceAndSwapChain(nullptr,
        D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &description,
        &native, &device, nullptr, &context)), "Creating native WARP swap chain");
    ComPtr<IDXGISwapChain> wrapper;
    const GameSwapChainCreateInfo createInfo =
        nativeCreateInfo(native.Get(), device.Get(), context.Get());
    require(SUCCEEDED(GameSwapChain::create(createInfo, &wrapper)),
        "Creating native wrapper");
    ComPtr<IDXGISwapChain> secondary;
    require(SUCCEEDED(GameSwapChain::create(createInfo, &secondary)),
        "Creating secondary wrapper");
    secondary.Reset();
    ComPtr<ID3D11Texture2D> retainedBuffer;
    require(SUCCEEDED(wrapper->GetBuffer(0, IID_PPV_ARGS(&retainedBuffer))), "Retaining old buffer");
    require(FAILED(wrapper->ResizeBuffers(2, 256, 128, DXGI_FORMAT_UNKNOWN, 0)),
        "Outstanding buffer must reject resize");
    ComPtr<IDXGISwapChain3> wrapper3;
    require(SUCCEEDED(wrapper.As(&wrapper3)), "Querying ResizeBuffers1");
    require(FAILED(wrapper3->ResizeBuffers1(2, 256, 128, DXGI_FORMAT_UNKNOWN, 0, nullptr, nullptr)),
        "Outstanding buffer must reject ResizeBuffers1");
    retainedBuffer.Reset();
    require(SUCCEEDED(wrapper->Present(0, DXGI_PRESENT_TEST)), "Old swap chain must remain usable");
    wrapper3.Reset();
    wrapper.Reset();
}

void testOffThreadFinalRelease()
{
    Window window;
    require(window.handle != nullptr, "Creating release-affinity test window");
    DXGI_SWAP_CHAIN_DESC description = swapChainDescription(window.handle);
    description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ComPtr<IDXGISwapChain> native;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    require(SUCCEEDED(SystemD3D11::instance().createDeviceAndSwapChain(nullptr,
        D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &description,
        &native, &device, nullptr, &context)), "Creating release-affinity swap chain");
    ComPtr<IDXGISwapChain> wrapper;
    const GameSwapChainCreateInfo createInfo =
        nativeCreateInfo(native.Get(), device.Get(), context.Get());
    require(SUCCEEDED(GameSwapChain::create(createInfo, &wrapper)),
        "Creating release-affinity wrapper");
    require(SUCCEEDED(wrapper->Present(0, 0)), "Recording the presentation thread");

    IDXGISwapChain* finalReference = wrapper.Detach();
    std::thread releaseThread([finalReference] {
        static_cast<void>(finalReference->Release());
    });
    releaseThread.join();
    require(GameSwapChain::creationStatus() == DXGI_ERROR_DEVICE_HUNG,
        "Off-thread final Release must retain the renderer and disable DLSSFrameGen creation");
}

void testBackBufferCacheAndRetirement(bool retainStalledRenderer)
{
    Window window;
    require(window.handle != nullptr, "Creating shared-presenter test window");
    WarpQueue warp;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    createNativeD3D11Device(warp, device, context);
    DXGI_SWAP_CHAIN_DESC description = swapChainDescription(window.handle);
    description.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    BOOL allowTearing = FALSE;
    if (!retainStalledRenderer && SUCCEEDED(warp.factory->CheckFeatureSupport(
            DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing))) && allowTearing) {
        description.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
    ComPtr<IDXGISwapChain> native;
    require(SUCCEEDED(warp.factory->CreateSwapChain(warp.queue.Get(), &description, &native)),
        "Creating shared-presenter swap chain");
    ComPtr<IDXGISwapChain4> native4;
    require(SUCCEEDED(native.As(&native4)), "Querying shared-presenter swap chain");
    const GameSwapChainCreateInfo createInfo = sharedPresenterCreateInfo(
        native.Get(), warp.factory.Get(), device.Get(), context.Get(), warp.device.Get(),
        warp.queue.Get(), warp.queue.Get());
    GameSwapChainCreateInfo incompleteCreateInfo = createInfo;
    incompleteCreateInfo.nativeCommandQueue = nullptr;
    ComPtr<IDXGISwapChain> invalidWrapper;
    require(GameSwapChain::create(incompleteCreateInfo, &invalidWrapper) == E_INVALIDARG,
        "Incomplete shared-presenter objects must be rejected");
    require(invalidWrapper == nullptr,
        "Rejected shared-presenter objects must not return a wrapper");
    GameSwapChainCreateInfo mismatchedMode = createInfo;
    mismatchedMode.mode = GameSwapChainMode::nativeD3D11;
    require(GameSwapChain::create(mismatchedMode, &invalidWrapper) == E_INVALIDARG,
        "Native mode must reject shared-presenter objects");
    if (!retainStalledRenderer) {
        {
            BackBuffers buffers(
                native4.Get(), device.Get(), context.Get(), warp.device.Get(), warp.queue.Get());
            require(SUCCEEDED(buffers.create()), "Creating game back buffer");
            ComPtr<ID3D11RenderTargetView> first;
            ComPtr<ID3D11RenderTargetView> second;
            require(SUCCEEDED(buffers.renderTarget(&first)), "Creating first RTV");
            require(SUCCEEDED(buffers.renderTarget(&second)), "Getting cached RTV");
            require(first.Get() == second.Get(), "Back buffer must reuse its RTV");

            ComPtr<ID3D11Texture2D> retainedTexture;
            require(SUCCEEDED(buffers.get(0, IID_PPV_ARGS(&retainedTexture))),
                "Retaining the game buffer before native refresh");
            context->OMSetRenderTargets(1, first.GetAddressOf(), nullptr);
            const float red[] = {1.0f, 0.0f, 0.0f, 1.0f};
            context->ClearRenderTargetView(first.Get(), red);
            buffers.unbindForPresent();
            require(SUCCEEDED(buffers.copyForPresent(native4->GetCurrentBackBufferIndex())),
                "Submitting a copy before native refresh");
            buffers.restoreBindingsAfterPresent();

            context->OMSetRenderTargets(1, first.GetAddressOf(), nullptr);
            require(SUCCEEDED(buffers.resizeNativeBuffers(native.Get())),
                "Refreshing native buffers with a retained game texture and bound RTV");
            ComPtr<ID3D11Texture2D> refreshedTexture;
            require(SUCCEEDED(buffers.get(0, IID_PPV_ARGS(&refreshedTexture))),
                "Reading game buffer after native refresh");
            require(refreshedTexture.Get() == retainedTexture.Get(),
                "Native refresh must preserve game buffer identity");
            ComPtr<ID3D11RenderTargetView> refreshedTarget;
            require(SUCCEEDED(buffers.renderTarget(&refreshedTarget)),
                "Reading RTV after native refresh");
            require(refreshedTarget.Get() == first.Get(),
                "Native refresh must preserve cached RTV identity");
            ComPtr<ID3D11RenderTargetView> boundTarget;
            context->OMGetRenderTargets(1, &boundTarget, nullptr);
            require(boundTarget.Get() == first.Get(),
                "Native refresh must preserve the game's bound RTV");
            DXGI_SWAP_CHAIN_DESC refreshedDescription{};
            require(SUCCEEDED(native->GetDesc(&refreshedDescription)),
                "Reading refreshed swap-chain dimensions");
            require(refreshedDescription.BufferDesc.Width == description.BufferDesc.Width &&
                refreshedDescription.BufferDesc.Height == description.BufferDesc.Height &&
                refreshedDescription.BufferDesc.Format == description.BufferDesc.Format &&
                refreshedDescription.Flags == description.Flags,
                "Native refresh must preserve buffer dimensions, format and flags");

            D3D11_TEXTURE2D_DESC stagingDescription{};
            retainedTexture->GetDesc(&stagingDescription);
            stagingDescription.Usage = D3D11_USAGE_STAGING;
            stagingDescription.BindFlags = 0;
            stagingDescription.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            stagingDescription.MiscFlags = 0;
            ComPtr<ID3D11Texture2D> staging;
            require(SUCCEEDED(device->CreateTexture2D(&stagingDescription, nullptr, &staging)),
                "Creating game-buffer readback texture");
            context->CopyResource(staging.Get(), retainedTexture.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            require(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)),
                "Reading game-buffer pixels after native refresh");
            std::array<unsigned char, 4> pixel{};
            std::memcpy(pixel.data(), mapped.pData, pixel.size());
            context->Unmap(staging.Get(), 0);
            require(pixel == std::array<unsigned char, 4>{255, 0, 0, 255},
                "Native refresh must preserve the game's rendered pixels");

            // outstanding native resource blocks resize, old buffers stay usable
            ComPtr<ID3D12Resource> retainedNative;
            require(SUCCEEDED(native->GetBuffer(0, IID_PPV_ARGS(&retainedNative))),
                "Retaining a native buffer to reject refresh");
            require(FAILED(buffers.resizeNativeBuffers(native.Get())),
                "Outstanding native reference must reject the refresh");
            refreshedTexture.Reset();
            require(SUCCEEDED(buffers.get(0, IID_PPV_ARGS(&refreshedTexture))) &&
                refreshedTexture.Get() == retainedTexture.Get(),
                "Rejected refresh must preserve the game buffer");
            retainedNative.Reset();
            buffers.unbindForPresent();
            require(SUCCEEDED(buffers.copyForPresent(native4->GetCurrentBackBufferIndex())),
                "Rejected refresh must restore usable native copy buffers");
            buffers.restoreBindingsAfterPresent();

            const UINT pendingIndex = native4->GetCurrentBackBufferIndex();
            require(SUCCEEDED(warp.queue->Wait(warp.gate.Get(), 1)),
                "Blocking a shared-presenter copy submission");
            buffers.unbindForPresent();
            require(SUCCEEDED(buffers.copyForPresent(pendingIndex)),
                "Submitting the blocked shared-presenter copy");
            require(buffers.copyReadiness(pendingIndex) == S_FALSE,
                "Blocked shared-presenter copy must report incomplete without waiting");
            require(SUCCEEDED(warp.gate->Signal(1)),
                "Releasing the shared-presenter copy");
            const ULONGLONG copyStarted = GetTickCount64();
            while (buffers.copyReadiness(pendingIndex) == S_FALSE &&
                GetTickCount64() - copyStarted < 5000) {
                Sleep(1);
            }
            require(buffers.copyReadiness(pendingIndex) == S_OK,
                "Shared-presenter copy did not become ready after releasing its queue gate");
            buffers.restoreBindingsAfterPresent();

            first.Reset();
            second.Reset();
            require(SUCCEEDED(buffers.releaseForResize()), "Releasing cached back buffer");
        }

        ComPtr<IDXGISwapChain> wrapper;
        require(SUCCEEDED(GameSwapChain::create(createInfo, &wrapper)),
            "Creating plain shared-presenter wrapper");
        ComPtr<IDXGISwapChain1> wrapper1;
        require(SUCCEEDED(wrapper.As(&wrapper1)), "Querying shared-presenter Present1");
        ComPtr<ID3D11Texture2D> firstBuffer;
        require(SUCCEEDED(wrapper->GetBuffer(0, IID_PPV_ARGS(&firstBuffer))),
            "Reading stable shared-presenter buffer");
        ComPtr<ID3D11RenderTargetView> target;
        require(SUCCEEDED(device->CreateRenderTargetView(firstBuffer.Get(), nullptr, &target)),
            "Creating shared-presenter target");
        const float color[] = {0.25f, 0.5f, 0.75f, 1.0f};
        context->ClearRenderTargetView(target.Get(), color);
        const auto originalPixel = readFirstPixel(device.Get(), context.Get(), firstBuffer.Get());

        ComPtr<ID3D11Device> returnedD3D11Device;
        require(SUCCEEDED(wrapper->GetDevice(IID_PPV_ARGS(&returnedD3D11Device))) &&
            returnedD3D11Device.Get() == device.Get(),
            "Shared-presenter GetDevice must return the game-facing D3D11 device");
        ComPtr<ID3D12Device> unrelatedD3D12Device;
        require(wrapper->GetDevice(IID_PPV_ARGS(&unrelatedD3D12Device)) == E_NOINTERFACE &&
            unrelatedD3D12Device == nullptr,
            "Shared-presenter GetDevice must not expose the D3D12 device");

        ComPtr<IDXGISwapChain2> wrapper2;
        require(SUCCEEDED(wrapper.As(&wrapper2)) &&
            wrapper2->GetFrameLatencyWaitableObject() != nullptr,
            "Shared-presenter swap chain lost its frame-latency waitable object");
        ComPtr<IDXGISwapChain3> wrapper3;
        require(SUCCEEDED(wrapper.As(&wrapper3)), "Querying shared-presenter ResizeBuffers1");
        require(FAILED(wrapper->ResizeBuffers(1, 160, 80, DXGI_FORMAT_UNKNOWN, 0)),
            "Invalid shared-presenter ResizeBuffers must be rejected");
        ComPtr<ID3D11Texture2D> bufferAfterRejectedResize;
        require(SUCCEEDED(wrapper->GetBuffer(0, IID_PPV_ARGS(&bufferAfterRejectedResize))) &&
            bufferAfterRejectedResize.Get() == firstBuffer.Get(),
            "Rejected shared-presenter ResizeBuffers changed the game buffer identity");
        require(readFirstPixel(device.Get(), context.Get(), bufferAfterRejectedResize.Get()) ==
            originalPixel,
            "Rejected shared-presenter ResizeBuffers changed game-buffer contents");
        require(FAILED(wrapper3->ResizeBuffers1(
            1, 160, 80, DXGI_FORMAT_UNKNOWN, 0, nullptr, nullptr)),
            "Invalid shared-presenter ResizeBuffers1 must be rejected");
        bufferAfterRejectedResize.Reset();
        require(SUCCEEDED(wrapper->GetBuffer(0, IID_PPV_ARGS(&bufferAfterRejectedResize))) &&
            bufferAfterRejectedResize.Get() == firstBuffer.Get(),
            "Rejected shared-presenter ResizeBuffers1 changed the game buffer identity");
        require(readFirstPixel(device.Get(), context.Get(), bufferAfterRejectedResize.Get()) ==
            originalPixel,
            "Rejected shared-presenter ResizeBuffers1 changed game-buffer contents");

        const auto targetIsBound = [&] {
            ComPtr<ID3D11RenderTargetView> bound;
            context->OMGetRenderTargets(1, &bound, nullptr);
            return bound.Get() == target.Get();
        };
        const UINT bufferIndex = native4->GetCurrentBackBufferIndex();
        DXGI_PRESENT_PARAMETERS parameters{};
        context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        const HRESULT testPresentResult = wrapper->Present(0, DXGI_PRESENT_TEST);
        require(SUCCEEDED(testPresentResult), "Testing shared-presenter Present");
        require(targetIsBound(), "DXGI_PRESENT_TEST changed the game-buffer binding");
        require(SUCCEEDED(wrapper1->Present1(0, DXGI_PRESENT_TEST, &parameters)),
            "Testing shared-presenter Present1");
        require(targetIsBound(), "DXGI Present1 TEST changed the game-buffer binding");
        require(native4->GetCurrentBackBufferIndex() == bufferIndex,
            "TEST presentations must preserve the current buffer");
        const HRESULT presentResult = wrapper->Present(0, 0);
        require(SUCCEEDED(presentResult), "Presenting a plain shared-presenter frame");
        require(targetIsBound() == (presentResult != S_OK),
            "Shared-presenter Present restored the wrong game-buffer binding");
        context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        const HRESULT present1Result = wrapper1->Present1(0, 0, &parameters);
        require(SUCCEEDED(present1Result), "Presenting shared-presenter Present1");
        require(targetIsBound() == (present1Result != S_OK),
            "Shared-presenter Present1 restored the wrong game-buffer binding");
        context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        require(SUCCEEDED(wrapper->Present(0, DXGI_PRESENT_DO_NOT_SEQUENCE)),
            "Presenting shared-presenter buffer without sequencing");
        require(targetIsBound(), "DO_NOT_SEQUENCE did not preserve the game-buffer binding");
        ComPtr<ID3D11Texture2D> nextBuffer;
        require(SUCCEEDED(wrapper->GetBuffer(0, IID_PPV_ARGS(&nextBuffer))),
            "Reading shared-presenter buffer after presentation");
        require(nextBuffer.Get() == firstBuffer.Get(),
            "Shared-presenter presents must preserve application buffer identity");
        const UINT presentationFlags = (description.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0
            ? DXGI_PRESENT_ALLOW_TEARING : 0;
        require(SUCCEEDED(wrapper->Present(0, presentationFlags)),
            "Presenting a shared-presenter frame before resize");
        context->ClearState();
        nextBuffer.Reset();
        bufferAfterRejectedResize.Reset();
        firstBuffer.Reset();
        target.Reset();
        require(SUCCEEDED(wrapper->ResizeBuffers(0, 160, 80, DXGI_FORMAT_UNKNOWN, 0)),
            "Resizing a shared-presenter swap chain with game flags zero");
        DXGI_SWAP_CHAIN_DESC resized{};
        require(SUCCEEDED(native->GetDesc(&resized)), "Reading resized swap-chain flags");
        require((resized.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0,
            "Shared-presenter ResizeBuffers lost the frame-latency waitable-object flag");
        if ((description.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0) {
            require((resized.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0,
                "Shared-presenter ResizeBuffers must preserve the creation tearing flag");
        }
        require(resized.BufferDesc.Width == 160 && resized.BufferDesc.Height == 80,
            "Shared-presenter ResizeBuffers must apply the requested dimensions");
        require(SUCCEEDED(wrapper->Present(0, presentationFlags)),
            "Presenting after shared-presenter ResizeBuffers");

        require(SUCCEEDED(wrapper3->ResizeBuffers1(
            0, 128, 64, DXGI_FORMAT_UNKNOWN, 0, nullptr, nullptr)),
            "Resizing shared-presenter buffers and queues with game flags zero");
        require(SUCCEEDED(native->GetDesc(&resized)), "Reading ResizeBuffers1 flags");
        require((resized.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0,
            "Shared-presenter ResizeBuffers1 lost the frame-latency waitable-object flag");
        if ((description.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0) {
            require((resized.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0,
                "Shared-presenter ResizeBuffers1 must preserve the creation tearing flag");
        }
        require(resized.BufferDesc.Width == 128 && resized.BufferDesc.Height == 64,
            "Shared-presenter ResizeBuffers1 must apply the requested dimensions");
        require(SUCCEEDED(wrapper1->Present1(0, presentationFlags, &parameters)),
            "Presenting after shared-presenter ResizeBuffers1");
        return;
    }

    ComPtr<IDXGISwapChain> wrapper;
    require(SUCCEEDED(GameSwapChain::create(createInfo, &wrapper)),
        "Creating shared-presenter wrapper");
    require(SUCCEEDED(warp.queue->Wait(warp.gate.Get(), 1)), "Stalling renderer retirement");
    wrapper.Reset();
    require(GameSwapChain::creationStatus() == DXGI_ERROR_DEVICE_HUNG,
        "Timed-out renderer must block further DLSSFrameGen creation");
    ComPtr<IDXGISwapChain> rejected;
    require(GameSwapChain::create(createInfo, &rejected) == DXGI_ERROR_DEVICE_HUNG,
        "Creation must preserve retirement failure");
    require(rejected == nullptr, "Rejected creation must not return a wrapper");
    require(SUCCEEDED(warp.gate->Signal(1)), "Unblocking retained renderer before process exit");
}

}

int main(int argc, char** argv)
{
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--retention") {
            testBackBufferCacheAndRetirement(true);
        } else if (argc == 2 && std::string_view(argv[1]) == "--reshade-debug") {
            diagnoseReShade(false);
        } else if (argc == 2 && std::string_view(argv[1]) == "--reshade-debug-hardware") {
            diagnoseReShade(true);
        } else if (argc == 2 && std::string_view(argv[1]) == "--reshade-debug-streamline") {
            diagnoseReShade(true, true);
        } else if (argc == 2 && std::string_view(argv[1]) == "--frame-generation-toggle") {
            diagnoseReShade(true, true, true);
        } else if (argc == 2 && std::string_view(argv[1]) == "--synthetic-frame-generation") {
            diagnoseSyntheticFrameGeneration();
        } else if (argc == 2 && std::string_view(argv[1]) == "--fullscreen-target") {
            testFullscreenTarget(false);
            testFullscreenTarget(true);
        } else if (argc == 2 && std::string_view(argv[1]) == "--off-thread-release") {
            testOffThreadFinalRelease();
        } else {
            testFenceTimeouts();
            testFailedSignal();
            testRemovedDevice();
            testPresentCopyFailureLatch();
            testNativeResizeFailure();
            testBackBufferCacheAndRetirement(false);
        }
        return 0;
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "Translation lifetime test failed: %s\n", exception.what());
        return 1;
    }
}
