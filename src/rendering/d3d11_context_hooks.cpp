#include "rendering/d3d11_context_hooks.hpp"
#include "config/offsets.hpp"

#include "diagnostics/d3d11_capture_events.hpp"
#include "platform/diagnostics.hpp"
#include "ui_layer_scale_shader.hpp"

#include <Psapi.h>
#include <intrin.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace fallout76::dlssFrameGen::d3d11ContextHooks {
namespace {

// Context4 adds Signal/Wait at 147 and 148, which the shared presenter calls.
constexpr std::size_t baseContextMethodCount = 115;
constexpr std::size_t context1MethodCount = 134;
constexpr std::size_t context2MethodCount = 144;
constexpr std::size_t context3MethodCount = 147;
constexpr std::size_t context4MethodCount = 149;
constexpr std::size_t maximumStackFrames = 20;
constexpr std::size_t temporalAaShaderCapacity = 6;
constexpr ULONGLONG temporalAaDiscoveryWindowMilliseconds = 1000;

constexpr std::size_t psSetShaderResourcesIndex = 8;
constexpr std::size_t psSetShaderIndex = 9;
constexpr std::size_t psSetSamplersIndex = 10;
constexpr std::size_t drawIndexedIndex = 12;
constexpr std::size_t drawIndex = 13;
constexpr std::size_t mapIndex = 14;
constexpr std::size_t unmapIndex = 15;
constexpr std::size_t drawIndexedInstancedIndex = 20;
constexpr std::size_t drawInstancedIndex = 21;
constexpr std::size_t omSetRenderTargetsIndex = 33;
constexpr std::size_t omSetRenderTargetsAndUavsIndex = 34;
constexpr std::size_t clearRenderTargetViewIndex = 50;
constexpr std::size_t clearDepthStencilViewIndex = 53;
constexpr std::size_t executeCommandListIndex = 58;
constexpr std::size_t clearStateIndex = 110;
constexpr std::size_t drawAutoIndex = 38;
constexpr std::size_t drawIndexedInstancedIndirectIndex = 39;
constexpr std::size_t drawInstancedIndirectIndex = 40;
constexpr std::size_t dispatchIndex = 41;
constexpr std::size_t dispatchIndirectIndex = 42;
constexpr std::size_t copySubresourceRegionIndex = 46;
constexpr std::size_t copyResourceIndex = 47;
constexpr std::size_t resolveSubresourceIndex = 57;

struct HookData final {
    ID3D11DeviceContext* context = nullptr;
    void** originalVtable = nullptr;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> temporalAaPixelShader;
    std::array<Microsoft::WRL::ComPtr<ID3D11PixelShader>, temporalAaShaderCapacity>
        temporalAaShaders;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> postTaaPixelShader;
    TemporalAaDrawCallback temporalAaDrawCallback = nullptr;
    void* temporalAaDrawUserData = nullptr;
    TemporalAaReplacementCallback temporalAaReplacementCallback = nullptr;
    TemporalAaReplacementCompletedCallback temporalAaReplacementCompletedCallback = nullptr;
    void* temporalAaReplacementUserData = nullptr;
    PostTaaDrawCallback postTaaDrawCallback = nullptr;
    PostTaaDrawCompletedCallback postTaaDrawCompletedCallback = nullptr;
    void* postTaaDrawUserData = nullptr;
    std::size_t callbacksInFlight = 0;
    std::array<void*, context4MethodCount> steadyVtable{};
    std::array<void*, context4MethodCount> captureVtable{};
    void** selectedVtable = nullptr;
    bool contextVtableWritable = false;
};

HookData& hookData() noexcept
{
    static HookData data;
    return data;
}

std::mutex& hookMutex() noexcept
{
    static std::mutex mutex;
    return mutex;
}

std::condition_variable& callbackCondition() noexcept
{
    static std::condition_variable condition;
    return condition;
}

std::atomic<bool> contextAttached{false};
std::atomic<ID3D11DeviceContext*> attachedContext{nullptr};
std::atomic<ID3D11PixelShader*> currentPixelShader{nullptr};
std::atomic<ID3D11PixelShader*> temporalAaPixelShader{nullptr};
std::array<std::atomic<ID3D11PixelShader*>, temporalAaShaderCapacity>
    knownTemporalAaShaders{};
std::atomic<ULONGLONG> lastTemporalAaShaderDiscovery{0};
std::atomic<ULONGLONG> lastTemporalAaDiscoveryAttempt{0};
std::atomic<bool> temporalAaShaderDiscoveryComplete{false};
std::atomic<bool> postTaaDrawCallbackArmed{false};
std::atomic<ID3D11PixelShader*> postTaaPixelShader{nullptr};
std::atomic<bool> postTaaPixelShaderSeen{false};

// hand-off of a display-sized upscaler output when TAA output is render-sized. Context
// thread only.
struct TaaOutputSubstitution final {
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
    UINT sourceWidth = 0;
    UINT sourceHeight = 0;
    UINT targetWidth = 0;
    UINT targetHeight = 0;
    std::uint64_t mirroredDraws = 0;
};

TaaOutputSubstitution& taaOutputSubstitution() noexcept
{
    static TaaOutputSubstitution substitution;
    return substitution;
}

std::atomic<bool> taaOutputSubstitutionActive{false};
// bumped on substitution change so cached matches get rechecked
std::atomic<std::uint64_t> taaOutputGeneration{0};

// first RTV the game bound, tracked in OM*SetRenderTargets so draws skip the query. Held by ref
// because implicit unbinds go unseen. known=false after an unseen bind.
struct BoundFirstTarget final {
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> view;
    bool known = false;
    bool matchChecked = false;
    bool matchesTaaOutput = false;
    std::uint64_t matchGeneration = 0;
};

BoundFirstTarget& boundFirstTarget() noexcept
{
    static BoundFirstTarget bound;
    return bound;
}

// native-size depth bound in place of a smaller one. Context thread only.
// decision per (RTV, DSV) pair; held by ref so a freed view can't reuse the address.
struct DepthDecision final {
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depth;
    bool substituted = false;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT textureFormat = DXGI_FORMAT_UNKNOWN;
    D3D11_DEPTH_STENCIL_VIEW_DESC viewDescription{};
};

struct DepthSubstitution final {
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> view;
    std::array<DepthDecision, 4> decisions;
    std::size_t nextDecision = 0;
    std::uint64_t decisionGeneration = 0;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT textureFormat = DXGI_FORMAT_UNKNOWN;
    D3D11_DEPTH_STENCIL_VIEW_DESC viewDescription{};
    std::uint64_t substitutions = 0;
    bool skipLogged = false;
};

DepthSubstitution& depthSubstitution() noexcept
{
    static DepthSubstitution substitution;
    return substitution;
}

// scene sizes in Quality/Balanced/Performance as width << 32 | height, 0 otherwise. Set from
// Present.
std::atomic<std::uint64_t> nativeTargetSize{0};
std::atomic<std::uint64_t> renderTargetSize{0};
// bumped when scaled sizes change; render thread drops cached depth decisions
std::atomic<std::uint64_t> depthDecisionGeneration{0};

// native-size copy of a render-size target Scaleform draws into. The loading menu uses color target
// 3, which the scene also uses at render size, so only Scaleform binds use the copy. Context thread
// only.
struct UserInterfaceLayer final {
    Microsoft::WRL::ComPtr<ID3D11Resource> source;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
    D3D11_RENDER_TARGET_VIEW_DESC targetDescription{};
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    D3D11_SHADER_RESOURCE_VIEW_DESC viewDescription{};
    // stretch source over the copy before Scaleform draws; null if no UAV, then it's cleared
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sourceView;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> output;
    Microsoft::WRL::ComPtr<ID3D11Buffer> dimensions;
    // copy holds Scaleform's latest output; cleared when the game writes the source. A bind alone
    // isn't a write, the engine rebinds between passes.
    bool active = false;
    // engine (not Scaleform) has the source bound; next draw goes to the copy if Scaleform issues
    // it, else copy is stale
    bool sourceBound = false;
    // engine's view of the source and its depth view, address compare only
    ID3D11RenderTargetView* sourceTarget = nullptr;
    ID3D11DepthStencilView* boundDepth = nullptr;
    std::uint64_t redirects = 0;
};

UserInterfaceLayer& userInterfaceLayer() noexcept
{
    static UserInterfaceLayer layer;
    return layer;
}

std::uintptr_t scaleformSetRenderTarget = 0;
ULONGLONG scaleformResolveAttempt = 0;
Microsoft::WRL::ComPtr<ID3D11ComputeShader> layerScaleShader;
std::atomic<SamplerSubstitution> samplerSubstitution{nullptr};

template <typename Interface>
bool contextSharesVtable(ID3D11DeviceContext* context) noexcept
{
    Microsoft::WRL::ComPtr<Interface> extended;
    return SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&extended))) &&
        static_cast<ID3D11DeviceContext*>(extended.Get()) == context;
}

std::size_t contextVtableMethodCount(ID3D11DeviceContext* context) noexcept
{
    if (contextSharesVtable<ID3D11DeviceContext4>(context))
        return context4MethodCount;
    if (contextSharesVtable<ID3D11DeviceContext3>(context))
        return context3MethodCount;
    if (contextSharesVtable<ID3D11DeviceContext2>(context))
        return context2MethodCount;
    if (contextSharesVtable<ID3D11DeviceContext1>(context))
        return context1MethodCount;
    return baseContextMethodCount;
}

template <typename Function>
Function originalMethod(std::size_t index) noexcept
{
    return reinterpret_cast<Function>(hookData().originalVtable[index]);
}

bool isKnownTemporalAaShader(ID3D11PixelShader* shader) noexcept
{
    if (shader == nullptr)
        return false;
    for (const auto& known : knownTemporalAaShaders) {
        if (known.load(std::memory_order_acquire) == shader)
            return true;
    }
    return false;
}

void clearTemporalAaShaders(HookData& data) noexcept
{
    temporalAaPixelShader.store(nullptr, std::memory_order_release);
    lastTemporalAaShaderDiscovery.store(0, std::memory_order_release);
    lastTemporalAaDiscoveryAttempt.store(0, std::memory_order_release);
    temporalAaShaderDiscoveryComplete.store(false, std::memory_order_release);
    postTaaPixelShader.store(nullptr, std::memory_order_release);
    postTaaPixelShaderSeen.store(false, std::memory_order_release);
    for (auto& shader : knownTemporalAaShaders)
        shader.store(nullptr, std::memory_order_release);
    data.temporalAaPixelShader.Reset();
    data.temporalAaShaders = {};
    data.postTaaPixelShader.Reset();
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

bool stackContainsTemporalAa() noexcept
{
    std::array<void*, maximumStackFrames> frames{};
    const USHORT count = CaptureStackBackTrace(
        1,
        static_cast<DWORD>(frames.size()),
        frames.data(),
        nullptr);
    const offsets::AddressRange range = offsets::selected().renderer.temporalAaRender;
    for (USHORT index = 0; index < count; ++index) {
        std::uintptr_t rva = 0;
        if (!imageRva(frames[index], rva))
            continue;
        if (rva >= range.begin && rva < range.end)
            return true;
    }
    return false;
}

using DrawIndexed = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using PSSetShader = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11PixelShader*,
    ID3D11ClassInstance* const*,
    UINT);
using PSSetShaderResources = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    UINT,
    UINT,
    ID3D11ShaderResourceView* const*);
using PSSetSamplers = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    UINT,
    UINT,
    ID3D11SamplerState* const*);
using Draw = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using Map = HRESULT (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Resource*,
    UINT,
    D3D11_MAP,
    UINT,
    D3D11_MAPPED_SUBRESOURCE*);
using Unmap = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using DrawIndexedInstanced = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using DrawInstanced = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using OMSetRenderTargets = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    UINT,
    ID3D11RenderTargetView* const*,
    ID3D11DepthStencilView*);
using ClearRenderTargetView = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11RenderTargetView*,
    const FLOAT[4]);
using ClearDepthStencilView = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11DepthStencilView*,
    UINT,
    FLOAT,
    UINT8);
using OMSetRenderTargetsAndUnorderedAccessViews = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    UINT,
    ID3D11RenderTargetView* const*,
    ID3D11DepthStencilView*,
    UINT,
    UINT,
    ID3D11UnorderedAccessView* const*,
    const UINT*);
using ClearState = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using ExecuteCommandList = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using DrawAuto = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using DrawIndexedInstancedIndirect = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using DrawInstancedIndirect = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using Dispatch = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using DispatchIndirect = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using CopySubresourceRegion = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Resource*,
    UINT,
    UINT,
    UINT,
    UINT,
    ID3D11Resource*,
    UINT,
    const D3D11_BOX*);
using CopyResource = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Resource*,
    ID3D11Resource*);
using ResolveSubresource = void (STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*,
    ID3D11Resource*,
    UINT,
    ID3D11Resource*,
    UINT,
    DXGI_FORMAT);


void STDMETHODCALLTYPE capturePSSetShader(
    ID3D11DeviceContext* context,
    ID3D11PixelShader* shader,
    ID3D11ClassInstance* const* classInstances,
    UINT classInstanceCount)
{
    originalMethod<PSSetShader>(psSetShaderIndex)(
        context,
        shader,
        classInstances,
        classInstanceCount);
    if (attachedContext.load(std::memory_order_relaxed) == context) {
        currentPixelShader.store(shader, std::memory_order_release);
        if (isKnownTemporalAaShader(shader))
            temporalAaPixelShader.store(shader, std::memory_order_release);
    }
}

void discoverTemporalAaShader(ID3D11DeviceContext* context) noexcept
{
    if (attachedContext.load(std::memory_order_relaxed) != context) {
        return;
    }
    ID3D11PixelShader* const shader = currentPixelShader.load(std::memory_order_acquire);
    if (shader == nullptr || shader == temporalAaPixelShader.load(std::memory_order_acquire))
        return;
    if (isKnownTemporalAaShader(shader)) {
        temporalAaPixelShader.store(shader, std::memory_order_release);
        return;
    }
    if (temporalAaShaderDiscoveryComplete.load(std::memory_order_acquire))
        return;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG lastDiscovery =
        lastTemporalAaShaderDiscovery.load(std::memory_order_acquire);
    if (lastDiscovery != 0 &&
        now - lastDiscovery >= temporalAaDiscoveryWindowMilliseconds) {
        temporalAaShaderDiscoveryComplete.store(true, std::memory_order_release);
        return;
    }
    if (lastTemporalAaDiscoveryAttempt.exchange(now, std::memory_order_acq_rel) == now)
        return;

    {
        // known shaders matched above without the lock; just check a callback exists
        std::scoped_lock lock(hookMutex());
        const HookData& data = hookData();
        if (data.context != context ||
            (data.temporalAaDrawCallback == nullptr &&
             data.temporalAaReplacementCallback == nullptr))
            return;
    }

    // TAA alternates history shaders, so check the two-output layout instead of pinning the first
    std::array<ID3D11RenderTargetView*, 2> rawTargets{};
    context->OMGetRenderTargets(static_cast<UINT>(rawTargets.size()), rawTargets.data(), nullptr);
    std::array<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>, 2> targets;
    for (std::size_t index = 0; index < targets.size(); ++index)
        targets[index].Attach(rawTargets[index]);
    if (targets[0] == nullptr || targets[1] == nullptr)
        return;
    D3D11_RENDER_TARGET_VIEW_DESC historyDescription{};
    D3D11_RENDER_TARGET_VIEW_DESC sceneDescription{};
    targets[0]->GetDesc(&historyDescription);
    targets[1]->GetDesc(&sceneDescription);
    if (historyDescription.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
        sceneDescription.Format != DXGI_FORMAT_R11G11B10_FLOAT || !stackContainsTemporalAa()) {
        return;
    }

    {
        std::scoped_lock lock(hookMutex());
        HookData& data = hookData();
        if (data.context == context &&
            (data.temporalAaDrawCallback != nullptr ||
             data.temporalAaReplacementCallback != nullptr) &&
            currentPixelShader.load(std::memory_order_relaxed) == shader) {
            const auto slot = std::find_if(
                data.temporalAaShaders.begin(), data.temporalAaShaders.end(),
                [](const auto& value) { return value == nullptr; });
            if (slot == data.temporalAaShaders.end()) {
                temporalAaShaderDiscoveryComplete.store(true, std::memory_order_release);
                return;
            }
            *slot = shader;
            const std::size_t index = static_cast<std::size_t>(
                slot - data.temporalAaShaders.begin());
            knownTemporalAaShaders[index].store(shader, std::memory_order_release);
            lastTemporalAaShaderDiscovery.store(GetTickCount64(), std::memory_order_release);
            data.temporalAaPixelShader = shader;
            temporalAaPixelShader.store(shader, std::memory_order_release);
        }
    }
}

struct TemporalAaReplacementCall {
    TemporalAaReplacementCompletedCallback completedCallback = nullptr;
    void* userData = nullptr;
    bool active = false;
    bool replaced = false;
};

void invokeTemporalAaReplacementCallback(
    ID3D11DeviceContext* context,
    TemporalAaReplacementCall& call) noexcept
{
    ID3D11PixelShader* const temporalShader =
        temporalAaPixelShader.load(std::memory_order_acquire);
    if (attachedContext.load(std::memory_order_relaxed) != context ||
        temporalShader == nullptr ||
        currentPixelShader.load(std::memory_order_relaxed) != temporalShader) {
        return;
    }

    TemporalAaReplacementCallback callback = nullptr;
    {
        std::scoped_lock lock(hookMutex());
        HookData& data = hookData();
        const bool shaderOwned = data.temporalAaPixelShader.Get() == temporalShader ||
            std::any_of(data.temporalAaShaders.begin(), data.temporalAaShaders.end(),
                [temporalShader](const auto& known) {
                    return known.Get() == temporalShader;
                });
        if (data.context != context || data.temporalAaReplacementCallback == nullptr ||
            !shaderOwned) {
            return;
        }
        callback = data.temporalAaReplacementCallback;
        call.completedCallback = data.temporalAaReplacementCompletedCallback;
        call.userData = data.temporalAaReplacementUserData;
        call.active = true;
        ++data.callbacksInFlight;
    }

    call.replaced = callback(context, call.userData);
}

void finishTemporalAaReplacementCallback(
    ID3D11DeviceContext* context,
    TemporalAaReplacementCall& call) noexcept
{
    if (!call.active)
        return;
    if (call.completedCallback != nullptr)
        call.completedCallback(context, call.userData);

    std::scoped_lock lock(hookMutex());
    HookData& data = hookData();
    --data.callbacksInFlight;
    if (data.callbacksInFlight == 0)
        callbackCondition().notify_all();
}

void invokeTemporalAaDrawCallback(ID3D11DeviceContext* context) noexcept
{
    ID3D11PixelShader* const temporalShader =
        temporalAaPixelShader.load(std::memory_order_acquire);
    if (attachedContext.load(std::memory_order_relaxed) != context ||
        temporalShader == nullptr ||
        currentPixelShader.load(std::memory_order_relaxed) != temporalShader) {
        return;
    }

    TemporalAaDrawCallback callback = nullptr;
    void* userData = nullptr;
    {
        std::scoped_lock lock(hookMutex());
        HookData& data = hookData();
        const bool shaderOwned = data.temporalAaPixelShader.Get() == temporalShader ||
            std::any_of(data.temporalAaShaders.begin(), data.temporalAaShaders.end(),
                [temporalShader](const auto& known) {
                    return known.Get() == temporalShader;
                });
        if (data.context != context || data.temporalAaDrawCallback == nullptr || !shaderOwned) {
            return;
        }
        callback = data.temporalAaDrawCallback;
        userData = data.temporalAaDrawUserData;
        ++data.callbacksInFlight;
    }

    callback(context, userData);
    d3d11FrameCapture::temporalAaDrawCompleted();

    {
        std::scoped_lock lock(hookMutex());
        HookData& data = hookData();
        --data.callbacksInFlight;
        if (data.callbacksInFlight == 0)
            callbackCondition().notify_all();
    }
}

struct PostTaaDrawCall {
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sceneView;
    PostTaaDrawCompletedCallback completedCallback = nullptr;
    void* userData = nullptr;
    bool inFlight = false;
    bool matched = false;
};

void invokePostTaaDrawCallback(
    ID3D11DeviceContext* context,
    PostTaaDrawCall& call) noexcept
{
    if (attachedContext.load(std::memory_order_relaxed) != context ||
        !postTaaDrawCallbackArmed.load(std::memory_order_acquire)) {
        return;
    }

    ID3D11PixelShader* const currentShader =
        currentPixelShader.load(std::memory_order_acquire);
    ID3D11PixelShader* const cachedShader =
        postTaaPixelShader.load(std::memory_order_acquire);
    if (cachedShader != nullptr && currentShader != cachedShader)
        return;
    if (cachedShader != nullptr)
        postTaaPixelShaderSeen.store(true, std::memory_order_release);

    PostTaaDrawCallback callback = nullptr;
    {
        std::scoped_lock lock(hookMutex());
        HookData& data = hookData();
        if (data.context != context || data.postTaaDrawCallback == nullptr)
            return;
        callback = data.postTaaDrawCallback;
        call.completedCallback = data.postTaaDrawCompletedCallback;
        call.userData = data.postTaaDrawUserData;
        call.inFlight = true;
        ++data.callbacksInFlight;
    }

    context->PSGetShaderResources(0, 1, call.sceneView.GetAddressOf());
    call.matched = callback(context, call.sceneView.Get(), call.userData);
    if (call.matched) {
        if (cachedShader == nullptr && currentShader != nullptr) {
            std::scoped_lock lock(hookMutex());
            HookData& data = hookData();
            if (data.context == context && data.postTaaDrawCallback == callback) {
                data.postTaaPixelShader = currentShader;
                postTaaPixelShader.store(currentShader, std::memory_order_release);
                postTaaPixelShaderSeen.store(true, std::memory_order_release);
            }
        }
        postTaaDrawCallbackArmed.store(false, std::memory_order_release);
    }
}

void finishPostTaaDrawCallback(ID3D11DeviceContext* context, PostTaaDrawCall& call) noexcept
{
    if (!call.inFlight)
        return;
    if (call.matched) {
        context->PSSetShaderResources(0, 1, call.sceneView.GetAddressOf());
        if (call.completedCallback != nullptr)
            call.completedCallback(context, call.userData);
    }
    {
        std::scoped_lock lock(hookMutex());
        HookData& data = hookData();
        --data.callbacksInFlight;
        if (data.callbacksInFlight == 0)
            callbackCondition().notify_all();
    }
}

bool refersTo(ID3D11View* view, ID3D11Resource* resource) noexcept
{
    Microsoft::WRL::ComPtr<ID3D11Resource> viewed;
    view->GetResource(&viewed);
    return viewed.Get() == resource;
}

void noteSourceWrite(ID3D11Resource* destination) noexcept;

void STDMETHODCALLTYPE substituteCopySubresourceRegion(
    ID3D11DeviceContext* context,
    ID3D11Resource* destination,
    UINT destinationSubresource,
    UINT destinationX,
    UINT destinationY,
    UINT destinationZ,
    ID3D11Resource* source,
    UINT sourceSubresource,
    const D3D11_BOX* sourceBox)
{
    noteSourceWrite(destination);
    originalMethod<CopySubresourceRegion>(copySubresourceRegionIndex)(context, destination,
        destinationSubresource, destinationX, destinationY, destinationZ, source, sourceSubresource, sourceBox);
}

void STDMETHODCALLTYPE substituteCopyResource(
    ID3D11DeviceContext* context,
    ID3D11Resource* destination,
    ID3D11Resource* source)
{
    noteSourceWrite(destination);
    originalMethod<CopyResource>(copyResourceIndex)(context, destination, source);
}

ID3D11ShaderResourceView* userInterfaceView(ID3D11DeviceContext* context, ID3D11ShaderResourceView* view) noexcept;

// bind the substitute in every slot holding a view of the TAA output
void STDMETHODCALLTYPE substitutePSSetShaderResources(
    ID3D11DeviceContext* context,
    UINT startSlot,
    UINT count,
    ID3D11ShaderResourceView* const* views)
{
    const auto original = originalMethod<PSSetShaderResources>(psSetShaderResourcesIndex);
    const bool taaOutput = taaOutputSubstitutionActive.load(std::memory_order_acquire);
    const bool userInterface = userInterfaceLayer().active;
    if ((!taaOutput && !userInterface) || views == nullptr ||
        attachedContext.load(std::memory_order_relaxed) != context ||
        count > D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) {
        original(context, startSlot, count, views);
        return;
    }
    const TaaOutputSubstitution& substitution = taaOutputSubstitution();
    // only [0, count) is written and passed on, no zero fill
    std::array<ID3D11ShaderResourceView*, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> replaced;
    bool matched = false;
    for (UINT index = 0; index < count; ++index) {
        replaced[index] = views[index];
        if (views[index] == nullptr)
            continue;
        if (taaOutput && views[index] != substitution.view.Get() &&
            refersTo(views[index], substitution.resource.Get())) {
            replaced[index] = substitution.view.Get();
            matched = true;
        } else if (userInterface) {
            if (ID3D11ShaderResourceView* const copy = userInterfaceView(context, views[index])) {
                replaced[index] = copy;
                matched = true;
            }
        }
    }
    original(context, startSlot, count, matched ? replaced.data() : views);
}

void STDMETHODCALLTYPE substitutePSSetSamplers(
    ID3D11DeviceContext* context,
    UINT startSlot,
    UINT count,
    ID3D11SamplerState* const* samplers)
{
    const auto original = originalMethod<PSSetSamplers>(psSetSamplersIndex);
    const SamplerSubstitution substitute = samplerSubstitution.load(std::memory_order_acquire);
    if (substitute == nullptr || samplers == nullptr ||
        count > D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT ||
        attachedContext.load(std::memory_order_relaxed) != context) {
        original(context, startSlot, count, samplers);
        return;
    }
    std::array<ID3D11SamplerState*, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> replaced{};
    for (UINT index = 0; index < count; ++index)
        replaced[index] = samplers[index] != nullptr ? substitute(samplers[index]) : nullptr;
    original(context, startSlot, count, replaced.data());
}

bool viewTexture(ID3D11View* view, D3D11_TEXTURE2D_DESC& description) noexcept
{
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return false;
    static_cast<ID3D11Texture2D*>(resource.Get())->GetDesc(&description);
    return true;
}

// native-size depth view matching depth's format/flags, or null
ID3D11DepthStencilView* substituteDepth(
    ID3D11DeviceContext* context,
    ID3D11RenderTargetView* target,
    ID3D11DepthStencilView* depth) noexcept
{
    DepthSubstitution& substitution = depthSubstitution();
    const std::uint64_t generation = depthDecisionGeneration.load(std::memory_order_relaxed);
    if (substitution.decisionGeneration != generation) {
        substitution.decisions = {};
        substitution.nextDecision = 0;
        substitution.decisionGeneration = generation;
    }
    for (const DepthDecision& decision : substitution.decisions) {
        if (decision.target.Get() != target || decision.depth.Get() != depth)
            continue;
        if (!decision.substituted)
            return nullptr;
        // recreated on size or format change, reuse only while it matches
        if (substitution.view != nullptr && substitution.width == decision.width &&
            substitution.height == decision.height &&
            substitution.textureFormat == decision.textureFormat &&
            std::memcmp(&substitution.viewDescription, &decision.viewDescription,
                sizeof(decision.viewDescription)) == 0) {
            return substitution.view.Get();
        }
        break;
    }
    const auto remember = [&](bool substituted, UINT width, UINT height, DXGI_FORMAT format,
                              const D3D11_DEPTH_STENCIL_VIEW_DESC& description) {
        DepthDecision& decision = substitution.decisions[substitution.nextDecision];
        substitution.nextDecision = (substitution.nextDecision + 1) % substitution.decisions.size();
        decision.target = target;
        decision.depth = depth;
        decision.substituted = substituted;
        decision.width = width;
        decision.height = height;
        decision.textureFormat = format;
        decision.viewDescription = description;
    };
    D3D11_TEXTURE2D_DESC targetTexture{};
    D3D11_TEXTURE2D_DESC depthTexture{};
    if (!viewTexture(target, targetTexture) || !viewTexture(depth, depthTexture))
        return nullptr;
    D3D11_DEPTH_STENCIL_VIEW_DESC depthView{};
    depth->GetDesc(&depthView);
    // DXVK and D3D11 accept depth larger than color, but drop the whole binding when smaller
    if (targetTexture.Width <= depthTexture.Width && targetTexture.Height <= depthTexture.Height) {
        remember(false, 0, 0, DXGI_FORMAT_UNKNOWN, depthView);
        return nullptr;
    }
    D3D11_RENDER_TARGET_VIEW_DESC targetView{};
    target->GetDesc(&targetView);
    if (targetView.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D ||
        targetView.Texture2D.MipSlice != 0 ||
        depthView.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D ||
        depthView.Texture2D.MipSlice != 0 ||
        targetTexture.SampleDesc.Count != depthTexture.SampleDesc.Count) {
        if (!substitution.skipLogged) {
            substitution.skipLogged = true;
            diagnostics::writeFormat(
                L"Depth target substitution: skipped %ux%u render target (view %u, samples %u) "
                L"with %ux%u depth (view %u, samples %u)",
                targetTexture.Width, targetTexture.Height,
                static_cast<UINT>(targetView.ViewDimension), targetTexture.SampleDesc.Count,
                depthTexture.Width, depthTexture.Height,
                static_cast<UINT>(depthView.ViewDimension), depthTexture.SampleDesc.Count);
        }
        remember(false, 0, 0, DXGI_FORMAT_UNKNOWN, depthView);
        return nullptr;
    }

    if (substitution.view == nullptr || substitution.width != targetTexture.Width ||
        substitution.height != targetTexture.Height ||
        substitution.textureFormat != depthTexture.Format ||
        std::memcmp(&substitution.viewDescription, &depthView, sizeof(depthView)) != 0) {
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        D3D11_TEXTURE2D_DESC description = depthTexture;
        description.Width = targetTexture.Width;
        description.Height = targetTexture.Height;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.CPUAccessFlags = 0;
        description.MiscFlags = 0;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> view;
        HRESULT result = device->CreateTexture2D(&description, nullptr, &texture);
        if (SUCCEEDED(result))
            result = device->CreateDepthStencilView(texture.Get(), &depthView, &view);
        if (FAILED(result)) {
            if (substitution.substitutions == 0)
                diagnostics::writeError(L"Creating the native-size depth target", result);
            return nullptr;
        }
        // game's depth contents don't carry over; the UI using this pair masks via stencil and
        // clears it
        context->ClearDepthStencilView(view.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
        substitution.view = view;
        substitution.width = targetTexture.Width;
        substitution.height = targetTexture.Height;
        substitution.textureFormat = depthTexture.Format;
        substitution.viewDescription = depthView;
    }
    if (substitution.substitutions++ == 0) {
        diagnostics::writeFormat(
            L"Depth target substitution: bound %ux%u depth (format %u, flags 0x%X) for a %ux%u "
            L"render target with %ux%u depth",
            substitution.width, substitution.height, static_cast<UINT>(depthView.Format),
            depthView.Flags, targetTexture.Width, targetTexture.Height,
            depthTexture.Width, depthTexture.Height);
    }
    remember(true, targetTexture.Width, targetTexture.Height, depthTexture.Format, depthView);
    return substitution.view.Get();
}

// pointer-sized read, false if unreadable. ReadProcessMemory fails without faulting; VirtualQuery
// measures the whole region on native Windows (up to 0.6 ms) and this runs up to 5 times per 100 ms.
bool readPointer(const void* address, const void*& value) noexcept
{
    if (address == nullptr)
        return false;
    SIZE_T copied = 0;
    return ReadProcessMemory(GetCurrentProcess(), address, &value, sizeof(value), &copied) !=
            FALSE &&
        copied == sizeof(value);
}

// Scaleform HAL clears and binds RT in one function, vtable entry
// offsets::scaleformManager::halSetRenderTargetVtableOffset. Address comes from the UI renderer,
// walked at most once per 100 ms until it lands in the exe, then cached.
bool calledFromScaleform(void* caller) noexcept
{
    if (scaleformSetRenderTarget == 0) {
        const ULONGLONG now = GetTickCount64();
        if (now - scaleformResolveAttempt < 100)
            return false;
        scaleformResolveAttempt = now;
        const std::uintptr_t pointerRva = offsets::selected().creationScale.uiManagerPointer;
        const ImageRange& range = executableImageRange();
        if (pointerRva == 0 || range.begin == 0)
            return false;
        const void* manager = nullptr;
        const void* renderer = nullptr;
        const void* hal = nullptr;
        const void* vtable = nullptr;
        const void* function = nullptr;
        if (!readPointer(reinterpret_cast<const void*>(range.begin + pointerRva), manager) ||
            !readPointer(static_cast<const std::byte*>(manager) + offsets::scaleformManager::uiRenderer,
                renderer) ||
            !readPointer(static_cast<const std::byte*>(renderer) + offsets::scaleformManager::halObject,
                hal) ||
            !readPointer(hal, vtable) ||
            !readPointer(static_cast<const std::byte*>(vtable) +
                offsets::scaleformManager::halSetRenderTargetVtableOffset, function)) {
            return false;
        }
        const auto address = reinterpret_cast<std::uintptr_t>(function);
        if (address < range.begin || address >= range.end)
            return false;
        scaleformSetRenderTarget = address;
        diagnostics::writeFormat(L"Scaleform SetRenderTarget resolved at executable offset 0x%llX",
            static_cast<unsigned long long>(address - range.begin));
    }
    const auto address = reinterpret_cast<std::uintptr_t>(caller);
    return address >= scaleformSetRenderTarget &&
        address < scaleformSetRenderTarget + offsets::scaleformManager::halSetRenderTargetLength;
}

// native copy's view for a render-size target Scaleform binds or clears, null for other sizes
ID3D11RenderTargetView* userInterfaceTarget(ID3D11DeviceContext* context, ID3D11RenderTargetView* target,
    bool& filled) noexcept
{
    filled = false;
    const std::uint64_t render = renderTargetSize.load(std::memory_order_relaxed);
    const std::uint64_t native = nativeTargetSize.load(std::memory_order_relaxed);
    if (render == 0 || native == 0 || render == native)
        return nullptr;
    D3D11_TEXTURE2D_DESC texture{};
    if (!viewTexture(target, texture) ||
        ((static_cast<std::uint64_t>(texture.Width) << 32) | texture.Height) != render)
        return nullptr;
    D3D11_RENDER_TARGET_VIEW_DESC targetView{};
    target->GetDesc(&targetView);
    if (targetView.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || targetView.Texture2D.MipSlice != 0)
        return nullptr;
    Microsoft::WRL::ComPtr<ID3D11Resource> source;
    target->GetResource(&source);

    UserInterfaceLayer& layer = userInterfaceLayer();
    const UINT nativeWidth = static_cast<UINT>(native >> 32);
    const UINT nativeHeight = static_cast<UINT>(native & 0xFFFFFFFFU);
    if (layer.texture == nullptr || layer.source != source) {
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        D3D11_TEXTURE2D_DESC description = texture;
        description.Width = nativeWidth;
        description.Height = nativeHeight;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE |
            D3D11_BIND_UNORDERED_ACCESS;
        description.CPUAccessFlags = 0;
        description.MiscFlags = 0;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
        HRESULT result = device->CreateTexture2D(&description, nullptr, &copy);
        if (FAILED(result)) {
            description.BindFlags &= ~D3D11_BIND_UNORDERED_ACCESS;
            result = device->CreateTexture2D(&description, nullptr, &copy);
        }
        if (FAILED(result)) {
            if (layer.redirects == 0)
                diagnostics::writeError(L"Creating the native-size UI layer", result);
            return nullptr;
        }
        layer = {};
        layer.source = source;
        layer.texture = copy;
        layer.sourceTarget = target;
        if ((description.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0) {
            if (layerScaleShader == nullptr)
                static_cast<void>(device->CreateComputeShader(userInterfaceLayerScaleShaderBytecode,
                    sizeof(userInterfaceLayerScaleShaderBytecode), nullptr, &layerScaleShader));
            D3D11_SHADER_RESOURCE_VIEW_DESC sourceDescription{};
            sourceDescription.Format = targetView.Format;
            sourceDescription.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sourceDescription.Texture2D.MipLevels = 1;
            D3D11_UNORDERED_ACCESS_VIEW_DESC outputDescription{};
            outputDescription.Format = targetView.Format;
            outputDescription.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            const std::uint32_t size[4] = {nativeWidth, nativeHeight, 0, 0};
            D3D11_BUFFER_DESC bufferDescription{};
            bufferDescription.ByteWidth = sizeof(size);
            bufferDescription.Usage = D3D11_USAGE_IMMUTABLE;
            bufferDescription.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            const D3D11_SUBRESOURCE_DATA sizeData{size, 0, 0};
            if (layerScaleShader == nullptr ||
                FAILED(device->CreateBuffer(&bufferDescription, &sizeData, &layer.dimensions)) ||
                FAILED(device->CreateShaderResourceView(source.Get(), &sourceDescription, &layer.sourceView)) ||
                FAILED(device->CreateUnorderedAccessView(copy.Get(), &outputDescription, &layer.output))) {
                layer.sourceView.Reset();
                layer.output.Reset();
                layer.dimensions.Reset();
            }
        }
        diagnostics::writeFormat(L"UI layer: copy format %u, stretch %s", static_cast<UINT>(targetView.Format),
            layer.output != nullptr ? L"on" : L"off (cleared instead)");
    }
    if (layer.target == nullptr ||
        std::memcmp(&layer.targetDescription, &targetView, sizeof(targetView)) != 0) {
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        layer.target.Reset();
        if (FAILED(device->CreateRenderTargetView(layer.texture.Get(), &targetView, &layer.target)))
            return nullptr;
        layer.targetDescription = targetView;
    }
    filled = !layer.active;
    layer.active = true;
    if (layer.redirects++ == 0) {
        diagnostics::writeFormat(L"UI layer: drawing a %ux%u Scaleform target at %ux%u",
            texture.Width, texture.Height, nativeWidth, nativeHeight);
    }
    return layer.target.Get();
}

// stretch source over the copy so Scaleform draws over what the engine drew; runs before its bind
// with no RT bound
void fillUserInterfaceLayer(ID3D11DeviceContext* context) noexcept
{
    UserInterfaceLayer& layer = userInterfaceLayer();
    if (layer.output == nullptr || layer.sourceView == nullptr) {
        constexpr FLOAT transparent[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        originalMethod<ClearRenderTargetView>(clearRenderTargetViewIndex)(context, layer.target.Get(), transparent);
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
    context->CSGetShader(&shader, nullptr, nullptr);
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    context->CSGetShaderResources(0, 1, &view);
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> output;
    context->CSGetUnorderedAccessViews(0, 1, &output);
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants;
    context->CSGetConstantBuffers(0, 1, &constants);
    originalMethod<OMSetRenderTargets>(omSetRenderTargetsIndex)(context, 0, nullptr, nullptr);

    D3D11_TEXTURE2D_DESC description{};
    layer.texture->GetDesc(&description);
    ID3D11ShaderResourceView* const sourceView = layer.sourceView.Get();
    ID3D11UnorderedAccessView* const layerOutput = layer.output.Get();
    context->CSSetShader(layerScaleShader.Get(), nullptr, 0);
    context->CSSetShaderResources(0, 1, &sourceView);
    context->CSSetUnorderedAccessViews(0, 1, &layerOutput, nullptr);
    ID3D11Buffer* const layerDimensions = layer.dimensions.Get();
    context->CSSetConstantBuffers(0, 1, &layerDimensions);
    originalMethod<Dispatch>(dispatchIndex)(context, (description.Width + 7) / 8, (description.Height + 7) / 8, 1);

    ID3D11ShaderResourceView* const restoredView = view.Get();
    ID3D11UnorderedAccessView* const restoredOutput = output.Get();
    constexpr UINT keepCounter = static_cast<UINT>(-1);
    context->CSSetUnorderedAccessViews(0, 1, &restoredOutput, &keepCounter);
    context->CSSetShaderResources(0, 1, &restoredView);
    ID3D11Buffer* const restoredConstants = constants.Get();
    context->CSSetConstantBuffers(0, 1, &restoredConstants);
    context->CSSetShader(shader.Get(), nullptr, 0);
}

// loading-screen pass draws its first batch into whatever the engine bound, no bind of its own.
// Draws from Scaleform's HAL go to the copy, any other draw with the source bound is the engine's
// and makes the copy stale.
void noteSourceDraw(ID3D11DeviceContext* context, void* caller) noexcept
{
    constexpr std::uintptr_t scaleformCodeRange = offsets::scaleformManager::halDrawCodeRange;
    UserInterfaceLayer& layer = userInterfaceLayer();
    if (!layer.sourceBound)
        return;
    layer.sourceBound = false;
    const auto address = reinterpret_cast<std::uintptr_t>(caller);
    if (scaleformSetRenderTarget == 0 || attachedContext.load(std::memory_order_relaxed) != context ||
        address + scaleformCodeRange < scaleformSetRenderTarget ||
        address >= scaleformSetRenderTarget + scaleformCodeRange || layer.target == nullptr) {
        layer.active = false;
        return;
    }
    const bool stale = !layer.active;
    layer.active = true;
    if (stale)
        fillUserInterfaceLayer(context);
    ID3D11RenderTargetView* const copy = layer.target.Get();
    ID3D11DepthStencilView* depth = layer.boundDepth;
    if (depth != nullptr) {
        ID3D11DepthStencilView* const substitute = substituteDepth(context, copy, depth);
        depth = substitute != nullptr ? substitute : depth;
    }
    originalMethod<OMSetRenderTargets>(omSetRenderTargetsIndex)(context, 1, &copy, depth);
}

// game wrote the source, copy is stale
void noteSourceWrite(ID3D11Resource* destination) noexcept
{
    UserInterfaceLayer& layer = userInterfaceLayer();
    if (layer.active && destination != nullptr && destination == layer.source.Get())
        layer.active = false;
}

// copy's SRV for a view of the layer's source, or null
ID3D11ShaderResourceView* userInterfaceView(ID3D11DeviceContext* context, ID3D11ShaderResourceView* view) noexcept
{
    UserInterfaceLayer& layer = userInterfaceLayer();
    if (!layer.active || view == layer.view.Get() || !refersTo(view, layer.source.Get()))
        return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC description{};
    view->GetDesc(&description);
    if (description.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
        return nullptr;
    description.Texture2D.MostDetailedMip = 0;
    description.Texture2D.MipLevels = 1;
    if (layer.view == nullptr ||
        std::memcmp(&layer.viewDescription, &description, sizeof(description)) != 0) {
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        layer.view.Reset();
        if (FAILED(device->CreateShaderResourceView(layer.texture.Get(), &description, &layer.view)))
            return nullptr;
        layer.viewDescription = description;
    }
    return layer.view.Get();
}

void STDMETHODCALLTYPE substituteClearRenderTargetView(
    ID3D11DeviceContext* context,
    ID3D11RenderTargetView* target,
    const FLOAT color[4])
{
    const auto original = originalMethod<ClearRenderTargetView>(clearRenderTargetViewIndex);
    if (target != nullptr && attachedContext.load(std::memory_order_relaxed) == context) {
        if (calledFromScaleform(_ReturnAddress())) {
            bool filled = false;
            if (ID3D11RenderTargetView* const copy = userInterfaceTarget(context, target, filled)) {
                original(context, copy, color);
                return;
            }
        } else if (userInterfaceLayer().active && refersTo(target, userInterfaceLayer().source.Get())) {
            userInterfaceLayer().active = false;
        }
    }
    original(context, target, color);
}

// engine clears its own depth view, not the native one substituteDepth bound. Interface3D item
// previews clear depth to 1.0 before drawing; without the same clear the model fails the depth test
// against last frame.
void STDMETHODCALLTYPE substituteClearDepthStencilView(
    ID3D11DeviceContext* context,
    ID3D11DepthStencilView* depth,
    UINT flags,
    FLOAT depthValue,
    UINT8 stencilValue)
{
    const auto original = originalMethod<ClearDepthStencilView>(clearDepthStencilViewIndex);
    original(context, depth, flags, depthValue, stencilValue);
    if (depth == nullptr || attachedContext.load(std::memory_order_relaxed) != context)
        return;
    const DepthSubstitution& substitution = depthSubstitution();
    if (substitution.view == nullptr ||
        substitution.decisionGeneration != depthDecisionGeneration.load(std::memory_order_relaxed))
        return;
    for (const DepthDecision& decision : substitution.decisions) {
        if (!decision.substituted || decision.depth.Get() != depth)
            continue;
        if (decision.width == substitution.width && decision.height == substitution.height)
            original(context, substitution.view.Get(), flags, depthValue, stencilValue);
        return;
    }
}

void noteFirstTarget(UINT count, ID3D11RenderTargetView* const* targets) noexcept
{
    BoundFirstTarget& bound = boundFirstTarget();
    bound.view = count != 0 && targets != nullptr ? targets[0] : nullptr;
    bound.known = true;
    bound.matchChecked = false;
}

// loading screen composite binds the back buffer with the scene depth. That depth is render-sized
// when scaled, so D3D11 bound nothing and the screen kept its last image.
void STDMETHODCALLTYPE substituteOMSetRenderTargets(
    ID3D11DeviceContext* context,
    UINT count,
    ID3D11RenderTargetView* const* targets,
    ID3D11DepthStencilView* depth)
{
    const auto original = originalMethod<OMSetRenderTargets>(omSetRenderTargetsIndex);
    ID3D11DepthStencilView* bound = depth;
    std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> redirected{};
    if (count == 0 || targets == nullptr || targets[0] == nullptr)
        userInterfaceLayer().sourceBound = false;
    if (count != 0 && count <= redirected.size() && targets != nullptr && targets[0] != nullptr &&
        attachedContext.load(std::memory_order_relaxed) == context) {
        if (calledFromScaleform(_ReturnAddress())) {
            userInterfaceLayer().sourceBound = false;
            bool filled = false;
            if (ID3D11RenderTargetView* const copy = userInterfaceTarget(context, targets[0], filled)) {
                if (filled)
                    fillUserInterfaceLayer(context);
                std::copy_n(targets, count, redirected.begin());
                redirected[0] = copy;
                targets = redirected.data();
            }
        } else if (UserInterfaceLayer& layer = userInterfaceLayer(); layer.sourceTarget != nullptr) {
            layer.sourceBound = false;
            for (UINT index = 0; index < count; ++index) {
                if (targets[index] == layer.sourceTarget)
                    layer.sourceBound = true;
            }
            layer.boundDepth = depth;
        }
    }
    // depth is only smaller when scaled targets are applied
    const std::uint64_t renderSize = renderTargetSize.load(std::memory_order_relaxed);
    const std::uint64_t nativeSize = nativeTargetSize.load(std::memory_order_relaxed);
    const bool scaledTargets = renderSize != 0 && nativeSize != 0 && renderSize != nativeSize;
    if (scaledTargets && depth != nullptr && count != 0 && targets != nullptr && targets[0] != nullptr &&
        attachedContext.load(std::memory_order_relaxed) == context) {
        if (ID3D11DepthStencilView* const substitute = substituteDepth(context, targets[0], depth))
            bound = substitute;
    }
    noteFirstTarget(count, targets);
    original(context, count, targets, bound);
}

void STDMETHODCALLTYPE substituteOMSetRenderTargetsAndUnorderedAccessViews(
    ID3D11DeviceContext* context,
    UINT renderTargetCount,
    ID3D11RenderTargetView* const* targets,
    ID3D11DepthStencilView* depth,
    UINT uavStartSlot,
    UINT uavCount,
    ID3D11UnorderedAccessView* const* uavs,
    const UINT* initialCounts)
{
    if (renderTargetCount != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
        noteFirstTarget(renderTargetCount, targets);
    originalMethod<OMSetRenderTargetsAndUnorderedAccessViews>(omSetRenderTargetsAndUavsIndex)(
        context, renderTargetCount, targets, depth, uavStartSlot, uavCount, uavs, initialCounts);
}

void STDMETHODCALLTYPE substituteClearState(ID3D11DeviceContext* context)
{
    boundFirstTarget().known = false;
    originalMethod<ClearState>(clearStateIndex)(context);
}

void STDMETHODCALLTYPE substituteExecuteCommandList(
    ID3D11DeviceContext* context,
    ID3D11CommandList* commandList,
    BOOL restoreContextState)
{
    boundFirstTarget().known = false;
    originalMethod<ExecuteCommandList>(executeCommandListIndex)(context, commandList, restoreContextState);
}

// passes blending into the render-sized TAA output (DoF) also draw into the substitute with scaled
// viewports/scissors
template <typename DrawFunction>
void mirrorTaaOutputDraw(ID3D11DeviceContext* context, DrawFunction&& draw) noexcept
{
    if (!taaOutputSubstitutionActive.load(std::memory_order_acquire) ||
        attachedContext.load(std::memory_order_relaxed) != context)
        return;
    TaaOutputSubstitution& substitution = taaOutputSubstitution();
    // most draws here target something else; first target comes from the bind hooks, match looked up
    // once per bind/substitution
    BoundFirstTarget& bound = boundFirstTarget();
    if (bound.known) {
        if (bound.view == nullptr)
            return;
        const std::uint64_t generation = taaOutputGeneration.load(std::memory_order_acquire);
        if (!bound.matchChecked || bound.matchGeneration != generation) {
            bound.matchesTaaOutput = refersTo(bound.view.Get(), substitution.resource.Get());
            bound.matchGeneration = generation;
            bound.matchChecked = true;
        }
        if (!bound.matchesTaaOutput)
            return;
    } else {
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> firstTarget;
        context->OMGetRenderTargets(1, &firstTarget, nullptr);
        if (firstTarget == nullptr || !refersTo(firstTarget.Get(), substitution.resource.Get()))
            return;
    }
    std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
    ID3D11DepthStencilView* depth = nullptr;
    context->OMGetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), &depth);
    std::array<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> ownedTargets;
    for (std::size_t index = 0; index < targets.size(); ++index)
        ownedTargets[index].Attach(targets[index]);
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> ownedDepth;
    ownedDepth.Attach(depth);

    std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
    UINT viewportCount = static_cast<UINT>(viewports.size());
    context->RSGetViewports(&viewportCount, viewports.data());
    std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors{};
    UINT scissorCount = static_cast<UINT>(scissors.size());
    context->RSGetScissorRects(&scissorCount, scissors.data());
    std::array<ID3D11ShaderResourceView*, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> resources{};
    context->PSGetShaderResources(0, static_cast<UINT>(resources.size()), resources.data());
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> ownedResources;
    for (std::size_t index = 0; index < resources.size(); ++index)
        ownedResources[index].Attach(resources[index]);

    const float scaleX = static_cast<float>(substitution.targetWidth) / static_cast<float>(substitution.sourceWidth);
    const float scaleY = static_cast<float>(substitution.targetHeight) / static_cast<float>(substitution.sourceHeight);
    auto scaledViewports = viewports;
    for (UINT index = 0; index < viewportCount; ++index) {
        scaledViewports[index].TopLeftX *= scaleX;
        scaledViewports[index].TopLeftY *= scaleY;
        scaledViewports[index].Width *= scaleX;
        scaledViewports[index].Height *= scaleY;
    }
    auto scaledScissors = scissors;
    for (UINT index = 0; index < scissorCount; ++index) {
        scaledScissors[index].left = static_cast<LONG>(static_cast<float>(scissors[index].left) * scaleX);
        scaledScissors[index].top = static_cast<LONG>(static_cast<float>(scissors[index].top) * scaleY);
        scaledScissors[index].right = static_cast<LONG>(static_cast<float>(scissors[index].right) * scaleX);
        scaledScissors[index].bottom = static_cast<LONG>(static_cast<float>(scissors[index].bottom) * scaleY);
    }
    // original methods so the bind hooks don't record the substitute or swap depth
    const auto setRenderTargets = originalMethod<OMSetRenderTargets>(omSetRenderTargetsIndex);
    ID3D11RenderTargetView* target = substitution.target.Get();
    setRenderTargets(context, 1, &target, nullptr);
    context->RSSetViewports(viewportCount, scaledViewports.data());
    if (scissorCount != 0)
        context->RSSetScissorRects(scissorCount, scaledScissors.data());
    draw();
    setRenderTargets(context, static_cast<UINT>(targets.size()), targets.data(), depth);
    context->RSSetViewports(viewportCount, viewports.data());
    if (scissorCount != 0)
        context->RSSetScissorRects(scissorCount, scissors.data());
    // binding the substitute as RT unbound its SRVs
    context->PSSetShaderResources(0, static_cast<UINT>(resources.size()), resources.data());
    if (substitution.mirroredDraws++ == 0)
        diagnostics::write(L"TAA output substitution: mirrored the first draw into the TAA output");
}

void drawIndexed(
    ID3D11DeviceContext* context,
    UINT indexCount,
    UINT startIndex,
    INT baseVertex)
{
    mirrorTaaOutputDraw(context, [&] {
        originalMethod<DrawIndexed>(drawIndexedIndex)(context, indexCount, startIndex, baseVertex);
    });
    PostTaaDrawCall call;
    invokePostTaaDrawCallback(context, call);
    TemporalAaReplacementCall replacement;
    invokeTemporalAaReplacementCallback(context, replacement);
    if (!replacement.replaced)
        originalMethod<DrawIndexed>(drawIndexedIndex)(context, indexCount, startIndex, baseVertex);
    finishPostTaaDrawCallback(context, call);
    finishTemporalAaReplacementCallback(context, replacement);
    invokeTemporalAaDrawCallback(context);
}

void STDMETHODCALLTYPE captureDrawIndexed(
    ID3D11DeviceContext* context,
    UINT indexCount,
    UINT startIndex,
    INT baseVertex)
{
    discoverTemporalAaShader(context);
    d3d11FrameCapture::captureExecution(context, "DrawIndexed");
    noteSourceDraw(context, _ReturnAddress());
    drawIndexed(context, indexCount, startIndex, baseVertex);
}

void STDMETHODCALLTYPE steadyDrawIndexed(
    ID3D11DeviceContext* context,
    UINT indexCount,
    UINT startIndex,
    INT baseVertex)
{
    discoverTemporalAaShader(context);
    noteSourceDraw(context, _ReturnAddress());
    drawIndexed(context, indexCount, startIndex, baseVertex);
}

void STDMETHODCALLTYPE steadyDraw(ID3D11DeviceContext* context, UINT vertexCount, UINT startVertex)
{
    noteSourceDraw(context, _ReturnAddress());
    mirrorTaaOutputDraw(context, [&] {
        originalMethod<Draw>(drawIndex)(context, vertexCount, startVertex);
    });
    originalMethod<Draw>(drawIndex)(context, vertexCount, startVertex);
}

void STDMETHODCALLTYPE captureDraw(ID3D11DeviceContext* context, UINT vertexCount, UINT startVertex)
{
    d3d11FrameCapture::captureExecution(context, "Draw");
    steadyDraw(context, vertexCount, startVertex);
}

HRESULT STDMETHODCALLTYPE captureMap(
    ID3D11DeviceContext* context,
    ID3D11Resource* resource,
    UINT subresource,
    D3D11_MAP mapType,
    UINT mapFlags,
    D3D11_MAPPED_SUBRESOURCE* mapped)
{
    const HRESULT result = originalMethod<Map>(mapIndex)(
        context,
        resource,
        subresource,
        mapType,
        mapFlags,
        mapped);
    if (SUCCEEDED(result) && mapped != nullptr)
        d3d11FrameCapture::rememberMappedConstantBuffer(resource, subresource, mapType, *mapped);
    return result;
}

void STDMETHODCALLTYPE captureUnmap(
    ID3D11DeviceContext* context,
    ID3D11Resource* resource,
    UINT subresource)
{
    d3d11FrameCapture::saveMappedConstantBuffer(resource, subresource);
    originalMethod<Unmap>(unmapIndex)(context, resource, subresource);
}

void STDMETHODCALLTYPE steadyDrawIndexedInstanced(
    ID3D11DeviceContext* context,
    UINT indexCount,
    UINT instanceCount,
    UINT startIndex,
    INT baseVertex,
    UINT startInstance)
{
    noteSourceDraw(context, _ReturnAddress());
    originalMethod<DrawIndexedInstanced>(drawIndexedInstancedIndex)(
        context, indexCount, instanceCount, startIndex, baseVertex, startInstance);
}

void STDMETHODCALLTYPE steadyDrawInstanced(
    ID3D11DeviceContext* context,
    UINT vertexCount,
    UINT instanceCount,
    UINT startVertex,
    UINT startInstance)
{
    noteSourceDraw(context, _ReturnAddress());
    originalMethod<DrawInstanced>(drawInstancedIndex)(context, vertexCount, instanceCount, startVertex, startInstance);
}

void STDMETHODCALLTYPE captureDrawIndexedInstanced(
    ID3D11DeviceContext* context,
    UINT indexCount,
    UINT instanceCount,
    UINT startIndex,
    INT baseVertex,
    UINT startInstance)
{
    d3d11FrameCapture::captureExecution(context, "DrawIndexedInstanced");
    noteSourceDraw(context, _ReturnAddress());
    originalMethod<DrawIndexedInstanced>(drawIndexedInstancedIndex)(
        context,
        indexCount,
        instanceCount,
        startIndex,
        baseVertex,
        startInstance);
}

void STDMETHODCALLTYPE captureDrawInstanced(
    ID3D11DeviceContext* context,
    UINT vertexCount,
    UINT instanceCount,
    UINT startVertex,
    UINT startInstance)
{
    d3d11FrameCapture::captureExecution(context, "DrawInstanced");
    noteSourceDraw(context, _ReturnAddress());
    originalMethod<DrawInstanced>(drawInstancedIndex)(
        context,
        vertexCount,
        instanceCount,
        startVertex,
        startInstance);
}

void STDMETHODCALLTYPE captureDrawAuto(ID3D11DeviceContext* context)
{
    d3d11FrameCapture::captureExecution(context, "DrawAuto");
    originalMethod<DrawAuto>(drawAutoIndex)(context);
}

void STDMETHODCALLTYPE captureDrawIndexedInstancedIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* arguments,
    UINT offset)
{
    d3d11FrameCapture::captureExecution(context, "DrawIndexedInstancedIndirect");
    originalMethod<DrawIndexedInstancedIndirect>(drawIndexedInstancedIndirectIndex)(
        context,
        arguments,
        offset);
}

void STDMETHODCALLTYPE captureDrawInstancedIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* arguments,
    UINT offset)
{
    d3d11FrameCapture::captureExecution(context, "DrawInstancedIndirect");
    originalMethod<DrawInstancedIndirect>(drawInstancedIndirectIndex)(context, arguments, offset);
}

void STDMETHODCALLTYPE captureDispatch(
    ID3D11DeviceContext* context,
    UINT groupX,
    UINT groupY,
    UINT groupZ)
{
    d3d11FrameCapture::captureExecution(context, "Dispatch");
    originalMethod<Dispatch>(dispatchIndex)(context, groupX, groupY, groupZ);
}

void STDMETHODCALLTYPE captureDispatchIndirect(
    ID3D11DeviceContext* context,
    ID3D11Buffer* arguments,
    UINT offset)
{
    d3d11FrameCapture::captureExecution(context, "DispatchIndirect");
    originalMethod<DispatchIndirect>(dispatchIndirectIndex)(context, arguments, offset);
}


void STDMETHODCALLTYPE captureCopySubresourceRegion(
    ID3D11DeviceContext* context,
    ID3D11Resource* destination,
    UINT destinationSubresource,
    UINT destinationX,
    UINT destinationY,
    UINT destinationZ,
    ID3D11Resource* source,
    UINT sourceSubresource,
    const D3D11_BOX* sourceBox)
{
    d3d11FrameCapture::captureExecution(context, "CopySubresourceRegion", source, destination);
    originalMethod<CopySubresourceRegion>(copySubresourceRegionIndex)(
        context,
        destination,
        destinationSubresource,
        destinationX,
        destinationY,
        destinationZ,
        source,
        sourceSubresource,
        sourceBox);
}

void STDMETHODCALLTYPE captureCopyResource(
    ID3D11DeviceContext* context,
    ID3D11Resource* destination,
    ID3D11Resource* source)
{
    d3d11FrameCapture::captureExecution(context, "CopyResource", source, destination);
    originalMethod<CopyResource>(copyResourceIndex)(context, destination, source);
}

void STDMETHODCALLTYPE captureResolveSubresource(
    ID3D11DeviceContext* context,
    ID3D11Resource* destination,
    UINT destinationSubresource,
    ID3D11Resource* source,
    UINT sourceSubresource,
    DXGI_FORMAT format)
{
    d3d11FrameCapture::captureExecution(context, "ResolveSubresource", source, destination);
    originalMethod<ResolveSubresource>(resolveSubresourceIndex)(
        context,
        destination,
        destinationSubresource,
        source,
        sourceSubresource,
        format);
}


HRESULT replaceContextVtable(
    ID3D11DeviceContext* context,
    void** expected,
    void** replacement) noexcept
{
    auto* vtableAddress = reinterpret_cast<void* volatile*>(context);
    DWORD previousProtect = 0;
    const bool changeProtection = !hookData().contextVtableWritable;
    if (changeProtection &&
        !VirtualProtect(context, sizeof(void*), PAGE_READWRITE, &previousProtect)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    void* const observed = InterlockedCompareExchangePointer(
        vtableAddress,
        replacement,
        expected);
    const HRESULT result = observed == expected ? S_OK : E_UNEXPECTED;
    DWORD ignored = 0;
    if (changeProtection &&
        !VirtualProtect(context, sizeof(void*), previousProtect, &ignored)) {
        diagnostics::writeError(
            L"Restoring D3D11 context object memory protection",
            HRESULT_FROM_WIN32(GetLastError()));
    }
    return result;
}

HRESULT selectContextVtable(HookData& data, void** replacement) noexcept
{
    if (data.context == nullptr || data.originalVtable == nullptr ||
        data.selectedVtable == nullptr || replacement == nullptr) {
        return E_UNEXPECTED;
    }
    if (data.selectedVtable == replacement)
        return S_FALSE;

    auto*** vtableAddress = reinterpret_cast<void***>(data.context);
    if (*vtableAddress == data.originalVtable) {
        data.selectedVtable = replacement;
        return S_FALSE;
    }
    const HRESULT result = replaceContextVtable(
        data.context,
        data.selectedVtable,
        replacement);
    if (SUCCEEDED(result))
        data.selectedVtable = replacement;
    return result;
}

HRESULT attachContext(ID3D11DeviceContext* context) noexcept
{
    std::scoped_lock lock(hookMutex());
    HookData& data = hookData();
    if (data.context == context)
        return S_FALSE;
    if (data.context != nullptr)
        return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);

    clearTemporalAaShaders(data);
    postTaaDrawCallbackArmed.store(false, std::memory_order_release);

    Microsoft::WRL::ComPtr<ID3D11PixelShader> boundPixelShader;
    context->PSGetShader(&boundPixelShader, nullptr, nullptr);
    currentPixelShader.store(
        boundPixelShader.Get(),
        std::memory_order_release);

    auto*** vtableAddress = reinterpret_cast<void***>(context);
    void** originalVtable = *vtableAddress;
    if (originalVtable == nullptr)
        return E_NOINTERFACE;
    data.steadyVtable.fill(nullptr);
    const std::size_t methodCount = contextVtableMethodCount(context);
    for (std::size_t index = 0; index < methodCount; ++index)
        data.steadyVtable[index] = originalVtable[index];

    data.steadyVtable[psSetShaderIndex] = reinterpret_cast<void*>(&capturePSSetShader);
    data.steadyVtable[drawIndexedIndex] = reinterpret_cast<void*>(&steadyDrawIndexed);
    data.steadyVtable[psSetShaderResourcesIndex] =
        reinterpret_cast<void*>(&substitutePSSetShaderResources);
    data.steadyVtable[psSetSamplersIndex] = reinterpret_cast<void*>(&substitutePSSetSamplers);
    data.steadyVtable[drawIndex] = reinterpret_cast<void*>(&steadyDraw);
    data.steadyVtable[drawIndexedInstancedIndex] = reinterpret_cast<void*>(&steadyDrawIndexedInstanced);
    data.steadyVtable[drawInstancedIndex] = reinterpret_cast<void*>(&steadyDrawInstanced);
    data.steadyVtable[omSetRenderTargetsIndex] =
        reinterpret_cast<void*>(&substituteOMSetRenderTargets);
    data.steadyVtable[omSetRenderTargetsAndUavsIndex] =
        reinterpret_cast<void*>(&substituteOMSetRenderTargetsAndUnorderedAccessViews);
    data.steadyVtable[clearStateIndex] = reinterpret_cast<void*>(&substituteClearState);
    data.steadyVtable[executeCommandListIndex] =
        reinterpret_cast<void*>(&substituteExecuteCommandList);
    data.steadyVtable[clearRenderTargetViewIndex] =
        reinterpret_cast<void*>(&substituteClearRenderTargetView);
    data.steadyVtable[clearDepthStencilViewIndex] =
        reinterpret_cast<void*>(&substituteClearDepthStencilView);
    data.steadyVtable[copySubresourceRegionIndex] = reinterpret_cast<void*>(&substituteCopySubresourceRegion);
    data.steadyVtable[copyResourceIndex] = reinterpret_cast<void*>(&substituteCopyResource);

    data.captureVtable = data.steadyVtable;
    data.captureVtable[drawIndexedIndex] = reinterpret_cast<void*>(&captureDrawIndexed);
    data.captureVtable[drawIndex] = reinterpret_cast<void*>(&captureDraw);
    data.captureVtable[mapIndex] = reinterpret_cast<void*>(&captureMap);
    data.captureVtable[unmapIndex] = reinterpret_cast<void*>(&captureUnmap);
    data.captureVtable[drawIndexedInstancedIndex] =
        reinterpret_cast<void*>(&captureDrawIndexedInstanced);
    data.captureVtable[drawInstancedIndex] = reinterpret_cast<void*>(&captureDrawInstanced);
    data.captureVtable[drawAutoIndex] = reinterpret_cast<void*>(&captureDrawAuto);
    data.captureVtable[drawIndexedInstancedIndirectIndex] =
        reinterpret_cast<void*>(&captureDrawIndexedInstancedIndirect);
    data.captureVtable[drawInstancedIndirectIndex] =
        reinterpret_cast<void*>(&captureDrawInstancedIndirect);
    data.captureVtable[dispatchIndex] = reinterpret_cast<void*>(&captureDispatch);
    data.captureVtable[dispatchIndirectIndex] = reinterpret_cast<void*>(&captureDispatchIndirect);
    data.captureVtable[copySubresourceRegionIndex] =
        reinterpret_cast<void*>(&captureCopySubresourceRegion);
    data.captureVtable[copyResourceIndex] = reinterpret_cast<void*>(&captureCopyResource);
    data.captureVtable[resolveSubresourceIndex] =
        reinterpret_cast<void*>(&captureResolveSubresource);

    context->AddRef();
    data.context = context;
    data.originalVtable = originalVtable;
    data.selectedVtable = data.steadyVtable.data();
    MEMORY_BASIC_INFORMATION contextMemory{};
    if (VirtualQuery(context, &contextMemory, sizeof(contextMemory)) == sizeof(contextMemory) &&
        contextMemory.State == MEM_COMMIT &&
        (contextMemory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0) {
        const DWORD access = contextMemory.Protect & 0xffU;
        data.contextVtableWritable = access == PAGE_READWRITE || access == PAGE_WRITECOPY ||
            access == PAGE_EXECUTE_READWRITE || access == PAGE_EXECUTE_WRITECOPY;
    }
    const HRESULT result = replaceContextVtable(
        context,
        data.originalVtable,
        data.selectedVtable);
    if (FAILED(result)) {
        data.context = nullptr;
        data.originalVtable = nullptr;
        data.selectedVtable = nullptr;
        data.contextVtableWritable = false;
        clearTemporalAaShaders(data);
        currentPixelShader.store(nullptr, std::memory_order_release);
        context->Release();
        return result;
    }

    attachedContext.store(context, std::memory_order_release);
    contextAttached.store(true, std::memory_order_release);
    return S_OK;
}

}

HRESULT attach(ID3D11DeviceContext* context) noexcept
{
    if (context == nullptr)
        return E_INVALIDARG;
    return attachContext(context);
}

HRESULT attachForTest(ID3D11DeviceContext* context) noexcept
{
    if (context == nullptr)
        return E_INVALIDARG;
    return attachContext(context);
}

HRESULT detach() noexcept
{
    std::unique_lock lock(hookMutex());
    HookData& data = hookData();
    data.temporalAaDrawCallback = nullptr;
    data.temporalAaDrawUserData = nullptr;
    data.postTaaDrawCallback = nullptr;
    data.temporalAaReplacementCallback = nullptr;
    data.temporalAaReplacementCompletedCallback = nullptr;
    data.temporalAaReplacementUserData = nullptr;
    data.postTaaDrawCompletedCallback = nullptr;
    data.postTaaDrawUserData = nullptr;
    postTaaDrawCallbackArmed.store(false, std::memory_order_release);
    taaOutputSubstitutionActive.store(false, std::memory_order_release);
    taaOutputSubstitution() = {};
    depthSubstitution() = {};
    boundFirstTarget() = {};
    userInterfaceLayer() = {};
    layerScaleShader.Reset();
    scaleformSetRenderTarget = 0;
    callbackCondition().wait(lock, [&data] { return data.callbacksInFlight == 0; });

    if (data.context == nullptr)
        return S_FALSE;

    void** const installedVtable = *reinterpret_cast<void***>(data.context);
    HRESULT result = S_OK;
    if (installedVtable == data.steadyVtable.data() ||
        installedVtable == data.captureVtable.data()) {
        result = replaceContextVtable(data.context, installedVtable, data.originalVtable);
    } else if (installedVtable != data.originalVtable) {
        result = E_UNEXPECTED;
    }
    if (FAILED(result)) {
        // another hook may still call us; keep the context ref and forwarding tables until a later
        // detach restores the vendor table
        lock.unlock();
        d3d11FrameCapture::reset();
        diagnostics::writeError(L"Restoring the D3D11 context vtable", result);
        return result;
    }

    attachedContext.store(nullptr, std::memory_order_release);
    currentPixelShader.store(nullptr, std::memory_order_release);
    ID3D11DeviceContext* context = data.context;
    data.context = nullptr;
    // a hook on another thread may still forward through this; it points into the driver vtable,
    // which outlives the restore
    data.selectedVtable = nullptr;
    data.contextVtableWritable = false;
    clearTemporalAaShaders(data);
    contextAttached.store(false, std::memory_order_release);
    lock.unlock();
    d3d11FrameCapture::reset();
    context->Release();
    return S_OK;
}

HRESULT suspendContextInterception(ID3D11DeviceContext* context) noexcept
{
    if (context == nullptr)
        return E_INVALIDARG;

    std::scoped_lock lock(hookMutex());
    HookData& data = hookData();
    if (data.context != context || data.originalVtable == nullptr)
        return E_INVALIDARG;

    auto*** vtableAddress = reinterpret_cast<void***>(context);
    if (*vtableAddress == data.originalVtable)
        return S_FALSE;
    if (data.selectedVtable == nullptr || *vtableAddress != data.selectedVtable)
        return E_UNEXPECTED;
    return replaceContextVtable(context, data.selectedVtable, data.originalVtable);
}

HRESULT resumeContextInterception(ID3D11DeviceContext* context) noexcept
{
    if (context == nullptr)
        return E_INVALIDARG;

    std::scoped_lock lock(hookMutex());
    HookData& data = hookData();
    if (data.context != context || data.originalVtable == nullptr)
        return E_INVALIDARG;

    auto*** vtableAddress = reinterpret_cast<void***>(context);
    if (data.selectedVtable == nullptr)
        return E_UNEXPECTED;
    if (*vtableAddress == data.selectedVtable)
        return S_FALSE;
    if (*vtableAddress != data.originalVtable)
        return E_UNEXPECTED;
    const HRESULT result = replaceContextVtable(context, data.originalVtable, data.selectedVtable);
    if (SUCCEEDED(result)) {
        Microsoft::WRL::ComPtr<ID3D11PixelShader> shader;
        context->PSGetShader(&shader, nullptr, nullptr);
        currentPixelShader.store(shader.Get(), std::memory_order_release);
    }
    return result;
}

HRESULT registerTemporalAaDrawCallback(
    TemporalAaDrawCallback callback,
    void* userData) noexcept
{
    if (callback == nullptr)
        return E_INVALIDARG;

    std::scoped_lock lock(hookMutex());
    HookData& data = hookData();
    if (data.temporalAaDrawCallback == callback &&
        data.temporalAaDrawUserData == userData) {
        return S_FALSE;
    }
    if (data.temporalAaDrawCallback != nullptr)
        return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);

    data.temporalAaDrawCallback = callback;
    data.temporalAaDrawUserData = userData;
    return S_OK;
}

void unregisterTemporalAaDrawCallback() noexcept
{
    std::unique_lock lock(hookMutex());
    HookData& data = hookData();
    data.temporalAaDrawCallback = nullptr;
    data.temporalAaDrawUserData = nullptr;
    callbackCondition().wait(lock, [&data] { return data.callbacksInFlight == 0; });
}

HRESULT registerTemporalAaReplacementCallback(
    TemporalAaReplacementCallback callback,
    void* userData,
    TemporalAaReplacementCompletedCallback completedCallback) noexcept
{
    if (callback == nullptr)
        return E_INVALIDARG;

    std::scoped_lock lock(hookMutex());
    HookData& data = hookData();
    if (data.temporalAaReplacementCallback == callback &&
        data.temporalAaReplacementUserData == userData &&
        data.temporalAaReplacementCompletedCallback == completedCallback) {
        return S_FALSE;
    }
    if (data.temporalAaReplacementCallback != nullptr)
        return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);

    data.temporalAaReplacementCallback = callback;
    data.temporalAaReplacementCompletedCallback = completedCallback;
    data.temporalAaReplacementUserData = userData;
    return S_OK;
}

void unregisterTemporalAaReplacementCallback() noexcept
{
    std::unique_lock lock(hookMutex());
    HookData& data = hookData();
    data.temporalAaReplacementCallback = nullptr;
    data.temporalAaReplacementCompletedCallback = nullptr;
    data.temporalAaReplacementUserData = nullptr;
    callbackCondition().wait(lock, [&data] { return data.callbacksInFlight == 0; });
}

HRESULT registerPostTaaDrawCallback(
    PostTaaDrawCallback callback,
    void* userData,
    PostTaaDrawCompletedCallback completedCallback) noexcept
{
    if (callback == nullptr)
        return E_INVALIDARG;

    std::scoped_lock lock(hookMutex());
    HookData& data = hookData();
    if (data.postTaaDrawCallback == callback && data.postTaaDrawUserData == userData &&
        data.postTaaDrawCompletedCallback == completedCallback) {
        return S_FALSE;
    }
    if (data.postTaaDrawCallback != nullptr)
        return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);

    data.postTaaDrawCallback = callback;
    data.postTaaDrawCompletedCallback = completedCallback;
    data.postTaaDrawUserData = userData;
    return S_OK;
}

void unregisterPostTaaDrawCallback() noexcept
{
    std::unique_lock lock(hookMutex());
    HookData& data = hookData();
    data.postTaaDrawCallback = nullptr;
    data.postTaaDrawCompletedCallback = nullptr;
    data.postTaaDrawUserData = nullptr;
    data.postTaaPixelShader.Reset();
    postTaaPixelShader.store(nullptr, std::memory_order_release);
    postTaaPixelShaderSeen.store(false, std::memory_order_release);
    postTaaDrawCallbackArmed.store(false, std::memory_order_release);
    callbackCondition().wait(lock, [&data] { return data.callbacksInFlight == 0; });
}

void setTaaOutputSubstitution(ID3D11Resource* resource, ID3D11ShaderResourceView* view,
    ID3D11RenderTargetView* target) noexcept
{
    taaOutputSubstitutionActive.store(false, std::memory_order_release);
    taaOutputGeneration.fetch_add(1, std::memory_order_release);
    TaaOutputSubstitution& substitution = taaOutputSubstitution();
    const std::uint64_t mirroredDraws = substitution.mirroredDraws;
    substitution = {};
    substitution.mirroredDraws = mirroredDraws;
    if (resource == nullptr || view == nullptr || target == nullptr)
        return;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> source;
    Microsoft::WRL::ComPtr<ID3D11Resource> targetResource;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> targetTexture;
    target->GetResource(&targetResource);
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&source))) ||
        FAILED(targetResource.As(&targetTexture)))
        return;
    D3D11_TEXTURE2D_DESC sourceDescription{};
    D3D11_TEXTURE2D_DESC targetDescription{};
    source->GetDesc(&sourceDescription);
    targetTexture->GetDesc(&targetDescription);
    substitution.resource = resource;
    substitution.view = view;
    substitution.target = target;
    substitution.sourceWidth = sourceDescription.Width;
    substitution.sourceHeight = sourceDescription.Height;
    substitution.targetWidth = targetDescription.Width;
    substitution.targetHeight = targetDescription.Height;
    taaOutputSubstitutionActive.store(true, std::memory_order_release);
}

void setSamplerSubstitution(SamplerSubstitution substitution) noexcept
{
    samplerSubstitution.store(substitution, std::memory_order_release);
}

void setScaledTargetSizes(UINT nativeWidth, UINT nativeHeight, UINT renderWidth, UINT renderHeight) noexcept
{
    const std::uint64_t native = (static_cast<std::uint64_t>(nativeWidth) << 32) | nativeHeight;
    const std::uint64_t render = (static_cast<std::uint64_t>(renderWidth) << 32) | renderHeight;
    if (nativeTargetSize.load(std::memory_order_relaxed) != native ||
        renderTargetSize.load(std::memory_order_relaxed) != render) {
        depthDecisionGeneration.fetch_add(1, std::memory_order_relaxed);
    }
    nativeTargetSize.store(native, std::memory_order_relaxed);
    renderTargetSize.store(render, std::memory_order_relaxed);
}

void releaseCachedViews() noexcept
{
    DepthSubstitution& substitution = depthSubstitution();
    substitution.decisions = {};
    substitution.nextDecision = 0;
    boundFirstTarget() = {};
    // layer holds the old render-size target and a native copy; neither is replaced for Off/Native,
    // so release now and recreate on the next scaled bind
    userInterfaceLayer() = {};
}

void setPostTaaDrawCallbackArmed(bool armed) noexcept
{
    if (!armed) {
        const bool wasArmed = postTaaDrawCallbackArmed.exchange(
            false, std::memory_order_acq_rel);
        const bool cachedShaderSeen = postTaaPixelShaderSeen.exchange(
            false, std::memory_order_acq_rel);
        if (wasArmed && !cachedShaderSeen &&
            postTaaPixelShader.load(std::memory_order_acquire) != nullptr) {
            std::scoped_lock lock(hookMutex());
            HookData& data = hookData();
            data.postTaaPixelShader.Reset();
            postTaaPixelShader.store(nullptr, std::memory_order_release);
        }
        return;
    }

    std::scoped_lock lock(hookMutex());
    const HookData& data = hookData();
    postTaaPixelShaderSeen.store(false, std::memory_order_release);
    postTaaDrawCallbackArmed.store(
        data.context != nullptr && data.postTaaDrawCallback != nullptr,
        std::memory_order_release);
}

void restartTemporalAaShaderDiscovery() noexcept
{
    std::scoped_lock lock(hookMutex());
    HookData& data = hookData();
    clearTemporalAaShaders(data);
}


bool temporalAaShaderDiscovered() noexcept
{
    return temporalAaPixelShader.load(std::memory_order_acquire) != nullptr;
}


bool attached() noexcept
{
    return contextAttached.load(std::memory_order_acquire);
}

HRESULT setCaptureEnabled(bool enabled) noexcept
{
    std::scoped_lock lock(hookMutex());
    HookData& data = hookData();
    return selectContextVtable(data,
        enabled ? data.captureVtable.data() : data.steadyVtable.data());
}

void recordTemporalAaShader(ID3D11DeviceContext* context) noexcept
{
    std::scoped_lock lock(hookMutex());
    HookData& data = hookData();
    if (data.context != context)
        return;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> shader;
    context->PSGetShader(&shader, nullptr, nullptr);
    if (shader != nullptr) {
        data.temporalAaPixelShader = shader;
        temporalAaPixelShader.store(shader.Get(), std::memory_order_release);
    }
}

}
