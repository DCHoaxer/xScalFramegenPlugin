#include "diagnostics/d3d11_capture_events.hpp"
#include "diagnostics/d3d11_frame_capture.hpp"
#include "rendering/d3d11_context_hooks.hpp"
#include "warp_device.hpp"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <set>
#include <string>

namespace {
std::atomic<bool> failNextAllocation{false};
}

void* operator new(std::size_t size)
{
    if (failNextAllocation.exchange(false, std::memory_order_relaxed))
        throw std::bad_alloc();
    if (void* memory = std::malloc(size == 0 ? 1 : size))
        return memory;
    throw std::bad_alloc();
}

void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

void operator delete(void* memory) noexcept
{
    std::free(memory);
}

void operator delete[](void* memory) noexcept
{
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept
{
    std::free(memory);
}

void operator delete[](void* memory, std::size_t) noexcept
{
    std::free(memory);
}

namespace {

using Microsoft::WRL::ComPtr;
using fallout76::dlssFrameGen::tests::require;
namespace capture = fallout76::dlssFrameGen::d3d11FrameCapture;
namespace hooks = fallout76::dlssFrameGen::d3d11ContextHooks;

bool setVtable(ID3D11DeviceContext* context, void** table) noexcept
{
    DWORD previous = 0;
    if (!VirtualProtect(context, sizeof(void*), PAGE_READWRITE, &previous))
        return false;
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(context), table);
    DWORD ignored = 0;
    return VirtualProtect(context, sizeof(void*), previous, &ignored) != FALSE;
}

bool countPostTaaDraw(
    ID3D11DeviceContext*,
    ID3D11ShaderResourceView*,
    void* userData) noexcept
{
    ++*static_cast<UINT*>(userData);
    return false;
}

struct TemporalAaProbe {
    std::array<int, 8> events{};
    std::size_t count = 0;
    bool replace = false;
};

TemporalAaProbe* temporalAaProbe = nullptr;

void STDMETHODCALLTYPE recordNativeDraw(ID3D11DeviceContext*, UINT, UINT, INT)
{
    temporalAaProbe->events[temporalAaProbe->count++] = 2;
}

bool prepareTemporalAa(ID3D11DeviceContext*, void* userData) noexcept
{
    auto& probe = *static_cast<TemporalAaProbe*>(userData);
    probe.events[probe.count++] = 1;
    return probe.replace;
}

void finishTemporalAa(ID3D11DeviceContext*, void* userData) noexcept
{
    auto& probe = *static_cast<TemporalAaProbe*>(userData);
    probe.events[probe.count++] = 3;
}

void recordTemporalAa(ID3D11DeviceContext*, void* userData) noexcept
{
    auto& probe = *static_cast<TemporalAaProbe*>(userData);
    probe.events[probe.count++] = 4;
}

void testTemporalAaReplacement(ID3D11Device* device, ID3D11DeviceContext* context)
{
    constexpr char shaderSource[] = "float4 main() : SV_Target { return 1; }";
    ComPtr<ID3DBlob> bytecode;
    require(SUCCEEDED(D3DCompile(shaderSource, sizeof(shaderSource), nullptr, nullptr,
        nullptr, "main", "ps_5_0", 0, 0, &bytecode, nullptr)),
        "TAA test shader compilation failed");
    ComPtr<ID3D11PixelShader> shader;
    require(SUCCEEDED(device->CreatePixelShader(bytecode->GetBufferPointer(),
        bytecode->GetBufferSize(), nullptr, &shader)), "TAA test shader creation failed");

    void** const vendorTable = *reinterpret_cast<void***>(context);
    std::array<void*, 149> drawTable{};
    std::copy_n(vendorTable, drawTable.size(), drawTable.begin());
    drawTable[12] = reinterpret_cast<void*>(&recordNativeDraw);
    require(setVtable(context, drawTable.data()), "TAA test draw table installation failed");
    struct RestoreTable {
        ID3D11DeviceContext* context;
        void** table;
        ~RestoreTable()
        {
            static_cast<void>(hooks::detach());
            static_cast<void>(setVtable(context, table));
            temporalAaProbe = nullptr;
        }
    } restore{context, vendorTable};
    require(hooks::attachForTest(context) == S_OK, "TAA test attachment failed");
    TemporalAaProbe probe;
    temporalAaProbe = &probe;
    require(hooks::registerTemporalAaReplacementCallback(nullptr, &probe) == E_INVALIDARG,
        "Null TAA replacement callback was accepted");
    require(hooks::registerTemporalAaReplacementCallback(
        &prepareTemporalAa, &probe, &finishTemporalAa) == S_OK,
        "TAA replacement registration failed");
    require(hooks::registerTemporalAaReplacementCallback(
        &prepareTemporalAa, &probe, &finishTemporalAa) == S_FALSE,
        "Repeated TAA replacement registration changed its result");
    TemporalAaProbe otherProbe;
    require(hooks::registerTemporalAaReplacementCallback(
        &prepareTemporalAa, &otherProbe, &finishTemporalAa) ==
        HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS),
        "TAA replacement registration replaced another owner's userdata");
    context->PSSetShader(shader.Get(), nullptr, 0);
    context->DrawIndexed(0, 0, 0);
    require(probe.count == 1 && probe.events[0] == 2,
        "Unverified shader invoked the TAA replacement");
    hooks::recordTemporalAaShader(context);
    probe.count = 0;
    context->DrawIndexed(0, 0, 0);
    require(probe.count == 3 && probe.events[0] == 1 && probe.events[1] == 2 &&
        probe.events[2] == 3, "SR-only TAA callbacks did not surround native TAA");

    require(hooks::registerTemporalAaDrawCallback(&recordTemporalAa, &probe) == S_OK,
        "Existing TAA callback registration failed");
    probe.count = 0;
    context->DrawIndexed(0, 0, 0);
    require(probe.count == 4 && probe.events[0] == 1 && probe.events[1] == 2 &&
        probe.events[2] == 3 && probe.events[3] == 4,
        "Replacement completion did not precede the existing TAA callback");
    probe.count = 0;
    probe.replace = true;
    context->DrawIndexed(0, 0, 0);
    require(probe.count == 3 && probe.events[0] == 1 && probe.events[1] == 3 &&
        probe.events[2] == 4, "Accepted TAA replacement still invoked the native draw");

    hooks::unregisterTemporalAaReplacementCallback();
    probe.count = 0;
    context->DrawIndexed(0, 0, 0);
    require(probe.count == 2 && probe.events[0] == 2 && probe.events[1] == 4,
        "Replacement removal changed the existing TAA callback");
    require(hooks::registerTemporalAaReplacementCallback(
        &prepareTemporalAa, &probe, &finishTemporalAa) == S_OK,
        "TAA replacement could not be registered after removal");
    require(hooks::detach() == S_OK, "TAA replacement detach failed");
    require(hooks::registerTemporalAaReplacementCallback(
        &prepareTemporalAa, &otherProbe, &finishTemporalAa) == S_OK,
        "Detach retained TAA replacement registration");
    hooks::unregisterTemporalAaReplacementCallback();
    context->PSSetShader(nullptr, nullptr, 0);
}

struct PostTaaProbe final {
    ID3D11ShaderResourceView* expectedSceneView = nullptr;
    UINT callbackCalls = 0;
    UINT completedCalls = 0;
    bool receivedSceneView = false;
};

bool acceptPostTaaDraw(
    ID3D11DeviceContext*,
    ID3D11ShaderResourceView* sceneView,
    void* userData) noexcept
{
    auto& probe = *static_cast<PostTaaProbe*>(userData);
    ++probe.callbackCalls;
    probe.receivedSceneView = sceneView == probe.expectedSceneView;
    return true;
}

void completePostTaaDraw(ID3D11DeviceContext*, void* userData) noexcept
{
    ++static_cast<PostTaaProbe*>(userData)->completedCalls;
}

void testPostTaaSceneView(
    ID3D11Device* device,
    ID3D11DeviceContext* context)
{
    require(hooks::attachForTest(context) == S_OK, "Post-TAA attachment failed");
    D3D11_TEXTURE2D_DESC textureDescription{};
    textureDescription.Width = 4;
    textureDescription.Height = 4;
    textureDescription.MipLevels = 1;
    textureDescription.ArraySize = 1;
    textureDescription.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    textureDescription.SampleDesc.Count = 1;
    textureDescription.Usage = D3D11_USAGE_DEFAULT;
    textureDescription.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> texture;
    require(SUCCEEDED(device->CreateTexture2D(&textureDescription, nullptr, &texture)),
        "Post-TAA scene texture creation failed");
    ComPtr<ID3D11ShaderResourceView> sceneView;
    require(SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, &sceneView)),
        "Post-TAA scene view creation failed");
    ID3D11ShaderResourceView* rawSceneView = sceneView.Get();
    context->PSSetShaderResources(0, 1, &rawSceneView);

    PostTaaProbe probe{sceneView.Get()};
    require(hooks::registerPostTaaDrawCallback(
        &acceptPostTaaDraw, &probe, &completePostTaaDraw) == S_OK,
        "Post-TAA callback registration failed");
    hooks::setPostTaaDrawCallbackArmed(true);
    context->DrawIndexed(0, 0, 0);
    require(probe.callbackCalls == 1 && probe.receivedSceneView,
        "Post-TAA callback did not receive the already-queried scene view");
    require(probe.completedCalls == 1,
        "Post-TAA completion callback did not run after the accepted draw");

    ComPtr<ID3D11ShaderResourceView> reboundSceneView;
    context->PSGetShaderResources(0, 1, &reboundSceneView);
    require(reboundSceneView.Get() == sceneView.Get(),
        "Post-TAA draw did not restore the scene view binding");
    rawSceneView = nullptr;
    context->PSSetShaderResources(0, 1, &rawSceneView);
    require(hooks::detach() == S_OK, "Post-TAA detach failed");
}

void testContext4FenceMethods(
    ID3D11Device* device,
    ID3D11DeviceContext* context)
{
    ComPtr<ID3D11Device5> device5;
    ComPtr<ID3D11DeviceContext4> context4;
    require(SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device5))),
        "ID3D11Device5 is unavailable");
    require(SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&context4))),
        "ID3D11DeviceContext4 is unavailable");
    ComPtr<ID3D11Fence> fence;
    require(SUCCEEDED(device5->CreateFence(
        0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))),
        "D3D11 fence creation failed");

    require(hooks::attachForTest(context) == S_OK,
        "Context4 attachment failed");
    require(SUCCEEDED(context4->Signal(fence.Get(), 1)),
        "Context4 Signal failed while interception was attached");
    require(SUCCEEDED(context4->Wait(fence.Get(), 1)),
        "Context4 Wait failed while interception was attached");
    context->Flush();

    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    require(event != nullptr, "Fence event creation failed");
    const HRESULT eventResult = fence->SetEventOnCompletion(1, event);
    const DWORD waitResult = SUCCEEDED(eventResult)
        ? WaitForSingleObject(event, 5000) : WAIT_FAILED;
    CloseHandle(event);
    require(SUCCEEDED(eventResult) && waitResult == WAIT_OBJECT_0,
        "Context4 Signal did not complete");
    require(hooks::detach() == S_OK, "Context4 detach failed");
}

void testFailedDetach(ID3D11Device* device, ID3D11DeviceContext* context, bool capturing)
{
    void** const vendorTable = *reinterpret_cast<void***>(context);
    require(hooks::attachForTest(context) == S_OK, "Context attachment failed");
    if (capturing) {
        capture::request();
        capture::afterPresent();
        require(capture::state() == capture::State::capturing,
            "Capture did not start before detach failure");
    }
    void** const hookTable = *reinterpret_cast<void***>(context);
    UINT callbackCalls = 0;
    require(hooks::registerPostTaaDrawCallback(&countPostTaaDraw, &callbackCalls) == S_OK,
        "Post-TAA callback registration failed");
    hooks::setPostTaaDrawCallbackArmed(true);

    // a later hook can clone our vtable and still forward through us
    std::array<void*, 149> laterTable{};
    std::copy_n(hookTable, laterTable.size(), laterTable.begin());
    require(setVtable(context, laterTable.data()), "Could not install the later hook table");
    struct RestoreTable {
        ID3D11DeviceContext* context;
        void** table;
        ~RestoreTable() { static_cast<void>(setVtable(context, table)); }
    } restore{context, hookTable};

    require(hooks::detach() == E_UNEXPECTED, "Detach did not reject the later hook table");
    require(hooks::attached(), "Failed detach discarded the attached context");
    require(capture::state() == capture::State::idle,
        "Failed detach left diagnostic recording active");
    context->PSSetShader(nullptr, nullptr, 0);
    context->DrawIndexed(0, 0, 0);
    require(callbackCalls == 0, "Failed detach retained callback userdata");

    ComPtr<ID3D11DeviceContext> otherContext;
    require(SUCCEEDED(device->CreateDeferredContext(0, &otherContext)),
        "Could not create another context");
    require(hooks::attachForTest(otherContext.Get()) == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS),
        "A second attachment replaced failed-detach forwarding state");
    require(setVtable(context, hookTable), "Could not restore our hook table");
    require(hooks::detach() == S_OK, "Detach retry failed");
    require(!hooks::attached() && *reinterpret_cast<void***>(context) == vendorTable,
        "Detach retry did not restore the vendor table");
    restore.table = vendorTable;
}

void beginCapture()
{
    capture::request();
    capture::afterPresent();
    require(capture::state() == capture::State::capturing, "Capture did not start");
}

void waitForReport()
{
    constexpr unsigned int maximumWaitMilliseconds = 5000;
    for (unsigned int elapsed = 0; elapsed < maximumWaitMilliseconds; ++elapsed) {
        if (capture::state() != capture::State::writing)
            return;
        Sleep(1);
    }
    require(false, "Capture report writer did not finish");
}

void writeBuffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer, unsigned char value)
{
    D3D11_MAPPED_SUBRESOURCE mapped{};
    require(SUCCEEDED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)),
        "Constant-buffer map failed");
    std::memset(mapped.pData, value, 16);
    context->Unmap(buffer, 0);
}

void testCaptureFreshness(ID3D11Device* device, ID3D11DeviceContext* context)
{
    require(hooks::attachForTest(context) == S_OK, "Capture attachment failed");
    D3D11_BUFFER_DESC description{};
    description.ByteWidth = 16;
    description.Usage = D3D11_USAGE_DYNAMIC;
    description.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> buffer;
    require(SUCCEEDED(device->CreateBuffer(&description, nullptr, &buffer)),
        "Constant-buffer creation failed");

    beginCapture();
    writeBuffer(context, buffer.Get(), 17);
    auto bytes = capture::constantBufferBytes(buffer.Get());
    require(bytes.size() == 16 && bytes.front() == std::byte{17},
        "Capture did not record written constant bytes");
    capture::beforePresent();
    waitForReport();
    require(capture::state() == capture::State::complete, "First report failed");

    writeBuffer(context, buffer.Get(), 34);
    beginCapture();
    require(capture::constantBufferBytes(buffer.Get()).empty(),
        "A new capture reported bytes from the previous capture");
    writeBuffer(context, buffer.Get(), 51);
    bytes = capture::constantBufferBytes(buffer.Get());
    require(bytes.size() == 16 && bytes.front() == std::byte{51},
        "The second capture did not record its own write");

    ID3D11Buffer* retained = buffer.Get();
    buffer.Reset();
    retained->GetDesc(&description);
    require(description.ByteWidth == 16 && !capture::constantBufferBytes(retained).empty(),
        "Captured bytes did not retain their resource identity");
    require(hooks::detach() == S_OK, "Capture detach failed");
}

std::filesystem::path executableDirectory()
{
    std::array<wchar_t, 32768> path{};
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    require(length != 0 && length < path.size(), "Executable path is unavailable");
    return std::filesystem::path(path.data()).parent_path();
}

std::set<std::filesystem::path> reports(const std::filesystem::path& directory)
{
    std::set<std::filesystem::path> found;
    const std::wstring process = L"_" + std::to_wstring(GetCurrentProcessId()) + L"_";
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        const std::wstring filename = entry.path().filename().wstring();
        if (filename.starts_with(L"Fallout76_DLSSFrameGen_frame_capture_") &&
            filename.find(process) != std::wstring::npos && entry.path().extension() == L".txt")
            found.insert(entry.path());
    }
    return found;
}

void testReports(ID3D11DeviceContext* context)
{
    require(hooks::attachForTest(context) == S_OK, "Report attachment failed");
    const auto directory = executableDirectory();
    const auto before = reports(directory);
    for (int index = 0; index < 2; ++index) {
        beginCapture();
        capture::beforePresent();
        waitForReport();
        require(capture::state() == capture::State::complete, "Report writing failed");
    }
    const auto after = reports(directory);
    require(after.size() == before.size() + 2, "Two captures overwrote the same report");
    for (const auto& path : after) {
        if (before.contains(path))
            continue;
        std::ifstream file(path, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(file)),
            std::istreambuf_iterator<char>());
        require(text.find("Frames=1") != std::string::npos,
            "Completed report omitted the captured frame count");
        file.close();
        std::filesystem::remove(path);
    }

    beginCapture();
    failNextAllocation.store(true, std::memory_order_relaxed);
    capture::beforePresent();
    waitForReport();
    require(!failNextAllocation.load(std::memory_order_relaxed),
        "Allocation failure was not exercised");
    require(capture::state() == capture::State::failed && capture::result() == E_OUTOFMEMORY,
        "Report allocation failure was not returned to its caller");
    require(hooks::detach() == S_OK, "Report detach failed");
}

}

int main()
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    try {
        fallout76::dlssFrameGen::tests::createWarpD3d11Device(device, context);
        const auto directory = executableDirectory();
        const auto originalReports = reports(directory);
        testContext4FenceMethods(device.Get(), context.Get());
        testTemporalAaReplacement(device.Get(), context.Get());
        testPostTaaSceneView(device.Get(), context.Get());
        testFailedDetach(device.Get(), context.Get(), false);
        testFailedDetach(device.Get(), context.Get(), true);
        testCaptureFreshness(device.Get(), context.Get());
        testReports(context.Get());
        for (const auto& path : reports(directory)) {
            if (!originalReports.contains(path))
                std::filesystem::remove(path);
        }
    } catch (const std::exception& error) {
        failNextAllocation.store(false, std::memory_order_relaxed);
        static_cast<void>(hooks::detach());
        std::fprintf(stderr, "D3D11 capture test: %s\n", error.what());
        return 1;
    }
    return 0;
}
