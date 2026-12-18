#include "diagnostics/d3d11_frame_capture.hpp"
#include "config/offsets.hpp"

#include "diagnostics/constant_buffer_capture.hpp"
#include "diagnostics/d3d11_capture_events.hpp"
#include "platform/diagnostics.hpp"
#include "platform/module.hpp"
#include "rendering/d3d11_context_hooks.hpp"

#include <Psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <memory>
#include <mutex>
#include <new>
#include <sstream>
#include <string>

namespace fallout76::dlssFrameGen::d3d11FrameCapture {
namespace {

constexpr std::size_t maximumEvents = 256;
constexpr std::size_t maximumBindings = 72;
constexpr std::size_t maximumStackFrames = 20;
constexpr std::size_t maximumConstantBufferBindings = 16;
constexpr UINT capturedShaderResourceSlots = 16;
constexpr UINT capturedConstantBufferSlots = 8;
constexpr UINT capturedFrames = 1;

enum class Pass : std::uint8_t {
    preTemporalAAImageSpace,
    temporalAA,
    postTemporalAA,
};

enum class Binding : std::uint8_t {
    pixelShaderResource,
    computeShaderResource,
    computeUnorderedAccess,
    renderTarget,
    depthTarget,
    pixelConstantBuffer,
    computeConstantBuffer,
    copySource,
    copyDestination,
};

struct ResourceBinding final {
    Binding binding{};
    UINT slot = 0;
    std::uintptr_t view = 0;
    std::uintptr_t resource = 0;
    D3D11_RESOURCE_DIMENSION resourceDimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    UINT viewDimension = 0;
    D3D11_TEXTURE2D_DESC texture{};
    D3D11_BUFFER_DESC buffer{};
    bool hasTextureDesc = false;
    bool hasBufferDesc = false;
};

struct ConstantBufferData final {
    Binding binding{};
    UINT slot = 0;
    std::uintptr_t resource = 0;
    std::unique_ptr<std::byte[]> bytes;
    std::size_t byteCount = 0;
};


struct ExecutionEvent final {
    Pass pass{};
    const char* call = nullptr;
    UINT frame = 0;
    std::uintptr_t vertexShader = 0;
    std::uintptr_t pixelShader = 0;
    std::uintptr_t computeShader = 0;
    std::array<std::uintptr_t, maximumStackFrames> stack{};
    std::size_t stackCount = 0;
    std::array<ResourceBinding, maximumBindings> bindings{};
    std::size_t bindingCount = 0;
    std::array<ConstantBufferData, maximumConstantBufferBindings> constantBuffers{};
    std::size_t constantBufferCount = 0;
    std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
    UINT viewportCount = 0;
    std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors{};
    UINT scissorCount = 0;
};

struct StackClassification final {
    Pass pass{};
    std::array<std::uintptr_t, maximumStackFrames> stack{};
    std::size_t stackCount = 0;
};


struct CaptureData final {
    diagnostics::ConstantBufferCapture constantBuffers;
    std::array<ExecutionEvent, maximumEvents> events{};
    std::size_t eventCount = 0;
    UINT finishedFrames = 0;
    bool truncated = false;

    void clear() noexcept
    {
        constantBuffers.clear();
        for (ExecutionEvent& event : events)
            event = {};
        eventCount = 0;
        finishedFrames = 0;
        truncated = false;
    }
};

CaptureData& captureData() noexcept
{
    static CaptureData data;
    return data;
}

std::mutex& captureMutex() noexcept
{
    static std::mutex mutex;
    return mutex;
}

std::atomic<State> captureState{State::idle};
std::atomic<HRESULT> captureResult{S_OK};
std::atomic<bool> captureAfterTemporalAa{false};

std::uintptr_t canonicalIdentity(IUnknown* object) noexcept
{
    if (object == nullptr)
        return 0;

    IUnknown* identity = nullptr;
    const HRESULT result = object->QueryInterface(IID_PPV_ARGS(&identity));
    if (FAILED(result))
        return reinterpret_cast<std::uintptr_t>(object);

    const std::uintptr_t value = reinterpret_cast<std::uintptr_t>(identity);
    identity->Release();
    return value;
}

std::size_t constantBufferByteCount(ID3D11Resource* resource) noexcept
{
    Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
    if (resource == nullptr || FAILED(resource->QueryInterface(IID_PPV_ARGS(&buffer))))
        return 0;

    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    if ((desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) == 0 ||
        desc.ByteWidth > diagnostics::ConstantBufferCapture::maximumBytes) {
        return 0;
    }
    return desc.ByteWidth;
}

bool writableMap(D3D11_MAP mapType) noexcept
{
    return mapType == D3D11_MAP_WRITE || mapType == D3D11_MAP_WRITE_DISCARD ||
        mapType == D3D11_MAP_WRITE_NO_OVERWRITE;
}


}

void rememberMappedConstantBuffer(
    ID3D11Resource* resource,
    UINT subresource,
    D3D11_MAP mapType,
    const D3D11_MAPPED_SUBRESOURCE& mapped) noexcept
{
    if (captureState.load(std::memory_order_acquire) != State::capturing ||
        !writableMap(mapType) || mapped.pData == nullptr)
        return;
    const std::size_t byteCount = constantBufferByteCount(resource);
    if (byteCount == 0)
        return;
    std::scoped_lock lock(captureMutex());
    captureData().constantBuffers.rememberMap(resource, subresource, mapped.pData, byteCount);
}

void saveMappedConstantBuffer(ID3D11Resource* resource, UINT subresource) noexcept
{
    if (captureState.load(std::memory_order_acquire) != State::capturing)
        return;
    std::scoped_lock lock(captureMutex());
    captureData().constantBuffers.saveMap(resource, subresource);
}

std::span<const std::byte> constantBufferBytes(ID3D11Resource* resource) noexcept
{
    return captureData().constantBuffers.bytes(resource);
}

namespace {

void readConstantBufferData(
    ExecutionEvent& event,
    ID3D11Buffer* buffer,
    Binding binding,
    UINT slot) noexcept
{
    if (event.constantBufferCount >= event.constantBuffers.size())
        return;

    const std::uintptr_t identity = canonicalIdentity(buffer);
    std::scoped_lock lock(captureMutex());
    const auto cached = constantBufferBytes(buffer);
    if (cached.empty())
        return;
    std::unique_ptr<std::byte[]> bytes(new (std::nothrow) std::byte[cached.size()]);
    if (bytes == nullptr)
        return;
    ConstantBufferData& destination = event.constantBuffers[event.constantBufferCount++];
    destination.binding = binding;
    destination.slot = slot;
    destination.resource = identity;
    destination.byteCount = cached.size();
    std::memcpy(bytes.get(), cached.data(), cached.size());
    destination.bytes = std::move(bytes);
}

struct ImageRange final {
    std::uintptr_t begin = 0;
    std::uintptr_t end = 0;
};

const ImageRange& executableImageRange() noexcept
{
    static const ImageRange range = [] {
        const HMODULE executable = GetModuleHandleW(nullptr);
        MODULEINFO information{};
        if (executable == nullptr || !K32GetModuleInformation(
            GetCurrentProcess(), executable, &information,
            static_cast<DWORD>(sizeof(information)))) {
            return ImageRange{};
        }
        const auto begin = reinterpret_cast<std::uintptr_t>(information.lpBaseOfDll);
        return ImageRange{begin, begin + information.SizeOfImage};
    }();
    return range;
}

bool imageRva(void* runtimeAddress, std::uintptr_t& rva) noexcept
{
    rva = 0;
    const ImageRange& range = executableImageRange();
    const auto address = reinterpret_cast<std::uintptr_t>(runtimeAddress);
    if (address < range.begin || address >= range.end)
        return false;
    rva = address - range.begin;
    return true;
}

bool readPassFromStack(StackClassification& classification) noexcept
{
    std::array<void*, maximumStackFrames> frames{};
    const USHORT count = CaptureStackBackTrace(
        1,
        static_cast<DWORD>(frames.size()),
        frames.data(),
        nullptr);

    bool temporalAa = false;
    bool imageSpace = false;
    const offsets::RendererOffsets& renderer = offsets::selected().renderer;
    for (USHORT index = 0; index < count; ++index) {
        std::uintptr_t rva = 0;
        if (!imageRva(frames[index], rva))
            continue;
        if (classification.stackCount < classification.stack.size())
            classification.stack[classification.stackCount++] = rva;
        if (rva >= renderer.temporalAaRender.begin &&
            rva < renderer.temporalAaRender.end) {
            temporalAa = true;
        }
        if ((rva >= renderer.imageSpaceRaster.begin && rva < renderer.imageSpaceRaster.end) ||
            (rva >= renderer.imageSpaceCompute.begin && rva < renderer.imageSpaceCompute.end))
            imageSpace = true;
    }
    if (temporalAa) {
        classification.pass = Pass::temporalAA;
        return true;
    }
    if (imageSpace && !captureAfterTemporalAa.load(std::memory_order_acquire)) {
        classification.pass = Pass::preTemporalAAImageSpace;
        return true;
    }
    return false;
}

void readResource(ResourceBinding& binding, ID3D11Resource* resource) noexcept
{
    if (resource == nullptr)
        return;

    binding.resource = canonicalIdentity(resource);
    resource->GetType(&binding.resourceDimension);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) {
        texture->GetDesc(&binding.texture);
        binding.hasTextureDesc = true;
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
    if (SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&buffer)))) {
        buffer->GetDesc(&binding.buffer);
        binding.hasBufferDesc = true;
    }
}

ResourceBinding* addBinding(ExecutionEvent& event, Binding type, UINT slot) noexcept
{
    if (event.bindingCount >= event.bindings.size())
        return nullptr;
    ResourceBinding& binding = event.bindings[event.bindingCount++];
    binding.binding = type;
    binding.slot = slot;
    return &binding;
}

void readShaderResourceViews(
    ExecutionEvent& event,
    ID3D11DeviceContext* context,
    bool compute) noexcept
{
    std::array<ID3D11ShaderResourceView*, capturedShaderResourceSlots> views{};
    if (compute) {
        context->CSGetShaderResources(0, static_cast<UINT>(views.size()), views.data());
    } else {
        context->PSGetShaderResources(0, static_cast<UINT>(views.size()), views.data());
    }

    for (UINT slot = 0; slot < static_cast<UINT>(views.size()); ++slot) {
        ID3D11ShaderResourceView* view = views[slot];
        if (view == nullptr)
            continue;
        ResourceBinding* binding = addBinding(
            event,
            compute ? Binding::computeShaderResource : Binding::pixelShaderResource,
            slot);
        if (binding != nullptr) {
            binding->view = canonicalIdentity(view);
            D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
            view->GetDesc(&desc);
            binding->viewFormat = desc.Format;
            binding->viewDimension = static_cast<UINT>(desc.ViewDimension);
            ID3D11Resource* resource = nullptr;
            view->GetResource(&resource);
            readResource(*binding, resource);
            if (resource != nullptr)
                resource->Release();
        }
        view->Release();
    }
}

void readComputeUnorderedAccessViews(
    ExecutionEvent& event,
    ID3D11DeviceContext* context) noexcept
{
    std::array<ID3D11UnorderedAccessView*, D3D11_PS_CS_UAV_REGISTER_COUNT> views{};
    context->CSGetUnorderedAccessViews(0, static_cast<UINT>(views.size()), views.data());
    for (UINT slot = 0; slot < static_cast<UINT>(views.size()); ++slot) {
        ID3D11UnorderedAccessView* view = views[slot];
        if (view == nullptr)
            continue;
        ResourceBinding* binding = addBinding(event, Binding::computeUnorderedAccess, slot);
        if (binding != nullptr) {
            binding->view = canonicalIdentity(view);
            D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
            view->GetDesc(&desc);
            binding->viewFormat = desc.Format;
            binding->viewDimension = static_cast<UINT>(desc.ViewDimension);
            ID3D11Resource* resource = nullptr;
            view->GetResource(&resource);
            readResource(*binding, resource);
            if (resource != nullptr)
                resource->Release();
        }
        view->Release();
    }
}

void readOutputTargets(ExecutionEvent& event, ID3D11DeviceContext* context) noexcept
{
    std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
    ID3D11DepthStencilView* depth = nullptr;
    context->OMGetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), &depth);

    for (UINT slot = 0; slot < static_cast<UINT>(targets.size()); ++slot) {
        ID3D11RenderTargetView* view = targets[slot];
        if (view == nullptr)
            continue;
        ResourceBinding* binding = addBinding(event, Binding::renderTarget, slot);
        if (binding != nullptr) {
            binding->view = canonicalIdentity(view);
            D3D11_RENDER_TARGET_VIEW_DESC desc{};
            view->GetDesc(&desc);
            binding->viewFormat = desc.Format;
            binding->viewDimension = static_cast<UINT>(desc.ViewDimension);
            ID3D11Resource* resource = nullptr;
            view->GetResource(&resource);
            readResource(*binding, resource);
            if (resource != nullptr)
                resource->Release();
        }
        view->Release();
    }

    if (depth != nullptr) {
        ResourceBinding* binding = addBinding(event, Binding::depthTarget, 0);
        if (binding != nullptr) {
            binding->view = canonicalIdentity(depth);
            D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
            depth->GetDesc(&desc);
            binding->viewFormat = desc.Format;
            binding->viewDimension = static_cast<UINT>(desc.ViewDimension);
            ID3D11Resource* resource = nullptr;
            depth->GetResource(&resource);
            readResource(*binding, resource);
            if (resource != nullptr)
                resource->Release();
        }
        depth->Release();
    }
}

void readConstantBuffers(
    ExecutionEvent& event,
    ID3D11DeviceContext* context,
    bool compute) noexcept
{
    std::array<ID3D11Buffer*, capturedConstantBufferSlots> buffers{};
    if (compute) {
        context->CSGetConstantBuffers(0, static_cast<UINT>(buffers.size()), buffers.data());
    } else {
        context->PSGetConstantBuffers(0, static_cast<UINT>(buffers.size()), buffers.data());
    }

    for (UINT slot = 0; slot < static_cast<UINT>(buffers.size()); ++slot) {
        ID3D11Buffer* buffer = buffers[slot];
        if (buffer == nullptr)
            continue;
        const Binding bindingType = compute
            ? Binding::computeConstantBuffer
            : Binding::pixelConstantBuffer;
        ResourceBinding* binding = addBinding(
            event,
            bindingType,
            slot);
        if (binding != nullptr)
            readResource(*binding, buffer);
        readConstantBufferData(event, buffer, bindingType, slot);
        buffer->Release();
    }
}

void readRasterizerState(ExecutionEvent& event, ID3D11DeviceContext* context) noexcept
{
    event.viewportCount = static_cast<UINT>(event.viewports.size());
    context->RSGetViewports(&event.viewportCount, event.viewports.data());
    event.scissorCount = static_cast<UINT>(event.scissors.size());
    context->RSGetScissorRects(&event.scissorCount, event.scissors.data());
}

void readShaders(ExecutionEvent& event, ID3D11DeviceContext* context) noexcept
{
    ID3D11VertexShader* vertex = nullptr;
    ID3D11PixelShader* pixel = nullptr;
    ID3D11ComputeShader* compute = nullptr;
    context->VSGetShader(&vertex, nullptr, nullptr);
    context->PSGetShader(&pixel, nullptr, nullptr);
    context->CSGetShader(&compute, nullptr, nullptr);
    event.vertexShader = canonicalIdentity(vertex);
    event.pixelShader = canonicalIdentity(pixel);
    event.computeShader = canonicalIdentity(compute);
    if (vertex != nullptr)
        vertex->Release();
    if (pixel != nullptr)
        pixel->Release();
    if (compute != nullptr)
        compute->Release();
}


}

void captureExecution(
    ID3D11DeviceContext* context,
    const char* call,
    ID3D11Resource* source,
    ID3D11Resource* destination) noexcept
{
    if (captureState.load(std::memory_order_acquire) != State::capturing)
        return;
    if (captureAfterTemporalAa.load(std::memory_order_acquire))
        return;

    StackClassification classification;
    if (!readPassFromStack(classification))
        return;

    ExecutionEvent event;
    event.pass = classification.pass;
    event.stack = classification.stack;
    event.stackCount = classification.stackCount;
    event.call = call;

    {
        std::scoped_lock lock(captureMutex());
        CaptureData& data = captureData();
        if (data.eventCount >= data.events.size()) {
            data.truncated = true;
            if (event.pass != Pass::temporalAA)
                return;
        }
    }
    if (event.pass == Pass::temporalAA)
        d3d11ContextHooks::recordTemporalAaShader(context);

    readShaders(event, context);
    readShaderResourceViews(event, context, false);
    readShaderResourceViews(event, context, true);
    readComputeUnorderedAccessViews(event, context);
    readOutputTargets(event, context);
    readConstantBuffers(event, context, false);
    readConstantBuffers(event, context, true);
    readRasterizerState(event, context);
    if (source != nullptr) {
        ResourceBinding* binding = addBinding(event, Binding::copySource, 0);
        if (binding != nullptr)
            readResource(*binding, source);
    }
    if (destination != nullptr) {
        ResourceBinding* binding = addBinding(event, Binding::copyDestination, 0);
        if (binding != nullptr)
            readResource(*binding, destination);
    }

    std::scoped_lock lock(captureMutex());
    CaptureData& data = captureData();
    if (captureState.load(std::memory_order_relaxed) != State::capturing)
        return;
    event.frame = data.finishedFrames + 1;
    if (data.eventCount >= data.events.size()) {
        data.truncated = true;
        // keep the boundary event even if image-space passes fill the array
        if (event.pass == Pass::temporalAA)
            data.events.back() = std::move(event);
        return;
    }
    data.events[data.eventCount++] = std::move(event);
}


namespace {

const char* passName(Pass pass) noexcept
{
    switch (pass) {
    case Pass::preTemporalAAImageSpace:
        return "PreTemporalAAImageSpace";
    case Pass::temporalAA:
        return "TemporalAA";
    case Pass::postTemporalAA:
        return "PostTemporalAA";
    }
    return "Unknown";
}

const char* bindingName(Binding binding) noexcept
{
    switch (binding) {
    case Binding::pixelShaderResource:
        return "PS_SRV";
    case Binding::computeShaderResource:
        return "CS_SRV";
    case Binding::computeUnorderedAccess:
        return "CS_UAV";
    case Binding::renderTarget:
        return "RTV";
    case Binding::depthTarget:
        return "DSV";
    case Binding::pixelConstantBuffer:
        return "PS_CB";
    case Binding::computeConstantBuffer:
        return "CS_CB";
    case Binding::copySource:
        return "COPY_SOURCE";
    case Binding::copyDestination:
        return "COPY_DESTINATION";
    }
    return "Unknown";
}

std::wstring capturePath()
{
    std::wstring path = moduleDirectory();
    if (path.empty())
        return {};
    path.push_back(L'\\');

    SYSTEMTIME time{};
    GetSystemTime(&time);
    std::array<wchar_t, 128> name{};
    static std::atomic<unsigned long long> sequence{0};
    const int nameLength = swprintf_s(
        name.data(),
        name.size(),
        L"Fallout76_DLSSFrameGen_frame_capture_%04u%02u%02u_%02u%02u%02u_%lu_%llu.txt",
        static_cast<unsigned int>(time.wYear),
        static_cast<unsigned int>(time.wMonth),
        static_cast<unsigned int>(time.wDay),
        static_cast<unsigned int>(time.wHour),
        static_cast<unsigned int>(time.wMinute),
        static_cast<unsigned int>(time.wSecond),
        GetCurrentProcessId(),
        sequence.fetch_add(1, std::memory_order_relaxed));
    if (nameLength <= 0)
        return {};
    path.append(name.data(), static_cast<std::size_t>(nameLength));
    return path;
}

HRESULT writeCaptureReport(std::wstring& path)
{
    CaptureData& data = captureData();
    std::ostringstream report;
    report.exceptions(std::ios::badbit | std::ios::failbit);
    report << "Fallout76_DLSSFrameGen bounded D3D11 frame capture\r\n";
    report << "Target="
        << (!offsets::isGamePass()
            ? "Steam Fallout76.exe"
            : "Game Pass Project76_GamePass.exe")
        << "\r\n";
    report << "Frames=" << data.finishedFrames << "\r\n";
    report << "Events=" << data.eventCount << "\r\n";
    report << "Truncated=" << (data.truncated ? 1 : 0) << "\r\n";
    report << std::hex << std::uppercase;

    for (std::size_t eventIndex = 0; eventIndex < data.eventCount; ++eventIndex) {
        const ExecutionEvent& event = data.events[eventIndex];
        report << "\r\n[Event " << std::dec << eventIndex << "]\r\n";
        report << "Frame=" << event.frame << "\r\n";
        report << "Pass=" << passName(event.pass) << "\r\n";
        report << "Call=" << event.call << "\r\n";
        report << std::hex << std::uppercase;
        report << "VS=0x" << event.vertexShader << "\r\n";
        report << "PS=0x" << event.pixelShader << "\r\n";
        report << "CS=0x" << event.computeShader << "\r\n";
        for (std::size_t stackIndex = 0; stackIndex < event.stackCount; ++stackIndex)
            report << "StackRva" << std::dec << stackIndex << "=0x" << std::hex << event.stack[stackIndex] << "\r\n";

        for (UINT viewportIndex = 0; viewportIndex < event.viewportCount; ++viewportIndex) {
            const D3D11_VIEWPORT& viewport = event.viewports[viewportIndex];
            report << std::dec << "Viewport" << viewportIndex;
            report << " Left=" << viewport.TopLeftX;
            report << " Top=" << viewport.TopLeftY;
            report << " Width=" << viewport.Width;
            report << " Height=" << viewport.Height;
            report << " MinDepth=" << viewport.MinDepth;
            report << " MaxDepth=" << viewport.MaxDepth << "\r\n";
        }
        for (UINT scissorIndex = 0; scissorIndex < event.scissorCount; ++scissorIndex) {
            const D3D11_RECT& scissor = event.scissors[scissorIndex];
            report << "Scissor" << scissorIndex;
            report << " Left=" << scissor.left;
            report << " Top=" << scissor.top;
            report << " Right=" << scissor.right;
            report << " Bottom=" << scissor.bottom << "\r\n";
        }

        for (std::size_t bindingIndex = 0; bindingIndex < event.bindingCount; ++bindingIndex) {
            const ResourceBinding& binding = event.bindings[bindingIndex];
            report << "Binding" << std::dec << bindingIndex << '=' << bindingName(binding.binding);
            report << " Slot=" << binding.slot;
            report << std::hex << std::uppercase;
            report << " View=0x" << binding.view;
            report << " Resource=0x" << binding.resource;
            report << std::dec;
            report << " ResourceDimension=" << static_cast<UINT>(binding.resourceDimension);
            report << " ViewFormat=" << static_cast<UINT>(binding.viewFormat);
            report << " ViewDimension=" << binding.viewDimension;
            if (binding.hasTextureDesc) {
                report << " Texture2D=" << binding.texture.Width << 'x' << binding.texture.Height;
                report << " Mips=" << binding.texture.MipLevels;
                report << " Array=" << binding.texture.ArraySize;
                report << " Format=" << static_cast<UINT>(binding.texture.Format);
                report << " Samples=" << binding.texture.SampleDesc.Count;
                report << " BindFlags=0x" << std::hex << binding.texture.BindFlags << std::dec;
                report << " MiscFlags=0x" << std::hex << binding.texture.MiscFlags << std::dec;
            } else if (binding.hasBufferDesc) {
                report << " BufferBytes=" << binding.buffer.ByteWidth;
                report << " Usage=" << static_cast<UINT>(binding.buffer.Usage);
                report << " BindFlags=0x" << std::hex << binding.buffer.BindFlags << std::dec;
                report << " CPUAccess=0x" << std::hex << binding.buffer.CPUAccessFlags << std::dec;
                report << " MiscFlags=0x" << std::hex << binding.buffer.MiscFlags << std::dec;
                report << " Stride=" << binding.buffer.StructureByteStride;
            }
            report << "\r\n";
        }

        for (std::size_t constantIndex = 0;
             constantIndex < event.constantBufferCount;
             ++constantIndex) {
            const ConstantBufferData& constant = event.constantBuffers[constantIndex];
            report << "Constant" << std::dec << constantIndex << '=';
            report << bindingName(constant.binding);
            report << " Slot=" << constant.slot;
            report << std::hex << std::uppercase;
            report << " Resource=0x" << constant.resource;
            report << std::dec << " Bytes=" << constant.byteCount;
            report << " Data=" << std::hex << std::setfill('0');
            for (std::size_t byteIndex = 0; byteIndex < constant.byteCount; ++byteIndex) {
                report << std::setw(2) << std::to_integer<unsigned int>(constant.bytes[byteIndex]);
            }
            report << std::setfill(' ') << "\r\n";
        }
    }

    const std::string bytes = report.str();
    path = capturePath();
    if (path.empty())
        return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);

    HANDLE file = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return HRESULT_FROM_WIN32(GetLastError());

    DWORD written = 0;
    const BOOL succeeded = bytes.size() <= MAXDWORD && WriteFile(
        file,
        bytes.data(),
        static_cast<DWORD>(bytes.size()),
        &written,
        nullptr);
    const DWORD error = succeeded ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    if (!succeeded || written != bytes.size())
        return HRESULT_FROM_WIN32(error == ERROR_SUCCESS ? ERROR_WRITE_FAULT : error);
    return S_OK;
}

void CALLBACK writeCaptureReportCallback(PTP_CALLBACK_INSTANCE, void*) noexcept
{
    std::unique_lock lock(captureMutex());
    if (captureState.load(std::memory_order_relaxed) != State::writing)
        return;

    std::wstring path;
    HRESULT writeResult = E_FAIL;
    try {
        writeResult = writeCaptureReport(path);
    } catch (const std::bad_alloc&) {
        writeResult = E_OUTOFMEMORY;
    } catch (...) {
        writeResult = E_FAIL;
    }
    captureResult.store(writeResult, std::memory_order_release);
    captureState.store(SUCCEEDED(writeResult) ? State::complete : State::failed,
        std::memory_order_release);
    lock.unlock();
    if (SUCCEEDED(writeResult)) {
        std::wstring message(L"Wrote bounded D3D11 frame capture to ");
        message.append(path);
        diagnostics::write(message);
    } else {
        diagnostics::writeError(L"Writing the bounded D3D11 frame capture", writeResult);
    }
}


}

void request() noexcept
{
    if (!d3d11ContextHooks::attached()) {
        captureResult.store(E_NOINTERFACE, std::memory_order_release);
        captureState.store(State::failed, std::memory_order_release);
        return;
    }

    std::scoped_lock lock(captureMutex());
    const State current = captureState.load(std::memory_order_relaxed);
    if (current == State::requested || current == State::capturing || current == State::writing)
        return;
    captureAfterTemporalAa.store(false, std::memory_order_release);
    captureResult.store(S_OK, std::memory_order_release);
    captureState.store(State::requested, std::memory_order_release);
}

void beforePresent() noexcept
{
    if (captureState.load(std::memory_order_acquire) != State::capturing)
        return;

    std::unique_lock lock(captureMutex());
    CaptureData& data = captureData();
    if (captureState.load(std::memory_order_relaxed) != State::capturing)
        return;
    ++data.finishedFrames;
    if (data.finishedFrames < capturedFrames)
        return;

    const HRESULT vtableResult = d3d11ContextHooks::setCaptureEnabled(false);
    if (FAILED(vtableResult)) {
        captureResult.store(vtableResult, std::memory_order_release);
        captureState.store(State::failed, std::memory_order_release);
        lock.unlock();
        diagnostics::writeError(L"Restoring steady D3D11 interception after capture", vtableResult);
        return;
    }

    captureState.store(State::writing, std::memory_order_release);
    if (!TrySubmitThreadpoolCallback(&writeCaptureReportCallback, nullptr, nullptr)) {
        const DWORD error = GetLastError();
        const HRESULT result = HRESULT_FROM_WIN32(
            error == ERROR_SUCCESS ? ERROR_NOT_ENOUGH_MEMORY : error);
        captureResult.store(result, std::memory_order_release);
        captureState.store(State::failed, std::memory_order_release);
        lock.unlock();
        diagnostics::writeError(L"Starting the bounded D3D11 report writer", result);
    }
}

void afterPresent() noexcept
{
    if (captureState.load(std::memory_order_acquire) != State::requested)
        return;

    std::unique_lock lock(captureMutex());
    if (captureState.load(std::memory_order_relaxed) != State::requested)
        return;
    captureData().clear();
    captureAfterTemporalAa.store(false, std::memory_order_release);
    const HRESULT vtableResult = d3d11ContextHooks::setCaptureEnabled(true);
    if (FAILED(vtableResult)) {
        captureResult.store(vtableResult, std::memory_order_release);
        captureState.store(State::failed, std::memory_order_release);
        lock.unlock();
        diagnostics::writeError(L"Enabling bounded D3D11 capture interception", vtableResult);
        return;
    }
    captureState.store(State::capturing, std::memory_order_release);
    lock.unlock();
    diagnostics::write(L"Bounded D3D11 frame capture started for the next frame");
}

State state() noexcept
{
    return captureState.load(std::memory_order_acquire);
}

HRESULT result() noexcept
{
    return captureResult.load(std::memory_order_acquire);
}


void temporalAaDrawCompleted() noexcept
{
    if (captureState.load(std::memory_order_acquire) == State::capturing)
        captureAfterTemporalAa.store(true, std::memory_order_release);
}

void reset() noexcept
{
    std::scoped_lock lock(captureMutex());
    captureData().clear();
    captureAfterTemporalAa.store(false, std::memory_order_release);
    captureState.store(State::idle, std::memory_order_release);
}

}
