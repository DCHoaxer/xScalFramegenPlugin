#include "streamline/streamline_runtime.hpp"

#include "config/upscaling_settings.hpp"

#include "streamline/rtx40_mfg.hpp"
#include "streamline/streamline_frame_api.hpp"

#include "platform/diagnostics.hpp"
#include "platform/module.hpp"

#include <Windows.h>
#include <softpub.h>
#include <wintrust.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <string_view>

#include <sl.h>
#include <sl_dlss_g.h>
#pragma warning(push, 0)
#include <sl_security.h>
#pragma warning(pop)

namespace fallout76::dlssFrameGen {
namespace {

// release builds drop diagnostics; the last startup error stays for the overlay
std::mutex problemMutex;
std::wstring lastProblem;

void report(std::wstring_view message) noexcept
{
    diagnostics::write(message);
    std::scoped_lock lock(problemMutex);
    try {
        lastProblem.assign(message);
    } catch (...) {
        lastProblem.clear();
    }
}

constexpr char kNgxProjectId[] = "6c9d2f90-89fd-4b20-a2b5-01790a826bc6";
constexpr char kNgxEngineVersion[] = "1.0.0";
const sl::Version kMinimumDlssgKernelDriver{570, 65, 0};
std::atomic<bool> flipQueueWarningWritten{};

std::wstring pathInDirectory(std::wstring_view directory, std::wstring_view name)
{
    std::wstring path(directory);
    path.push_back(L'\\');
    path.append(name);
    return path;
}

template <class Function>
Function* readFunction(HMODULE module, const char* name) noexcept
{
    const FARPROC address = GetProcAddress(module, name);
    Function* function = nullptr;
    static_assert(sizeof(function) == sizeof(address));
    std::memcpy(&function, &address, sizeof(function));
    return function;
}

template <class Function>
Function* functionFromAddress(void* address) noexcept
{
    Function* function = nullptr;
    static_assert(sizeof(function) == sizeof(address));
    std::memcpy(&function, &address, sizeof(function));
    return function;
}

bool verifyAuthenticodeSignature(const wchar_t* path) noexcept
{
    WINTRUST_FILE_INFO file{};
    file.cbStruct = sizeof(file);
    file.pcwszFilePath = path;

    WINTRUST_DATA trust{};
    trust.cbStruct = sizeof(trust);
    trust.dwUIChoice = WTD_UI_NONE;
    trust.fdwRevocationChecks = WTD_REVOKE_NONE;
    trust.dwUnionChoice = WTD_CHOICE_FILE;
    trust.pFile = &file;
    trust.dwStateAction = WTD_STATEACTION_VERIFY;
    trust.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;

    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG result = WinVerifyTrust(nullptr, &policy, &trust);
    trust.dwStateAction = WTD_STATEACTION_CLOSE;
    static_cast<void>(WinVerifyTrust(nullptr, &policy, &trust));
    return result == ERROR_SUCCESS;
}

template <class Function>
Function* readFeatureFunction(
    PFun_slGetFeatureFunction* getFunction,
    sl::Feature feature,
    const char* name) noexcept
{
    void* address = nullptr;
    if (getFunction(feature, name, address) != sl::Result::eOk)
        return nullptr;
    return functionFromAddress<Function>(address);
}

void writeStreamlineMessage(sl::LogType type, const char* message)
{
    if (message == nullptr)
        return;
    if (type == sl::LogType::eInfo)
        return;

    const std::string_view text(message);
    const bool correctedExtent = type == sl::LogType::eWarn &&
        text.find("[sanitizeResourceExtent]") != std::string_view::npos &&
        text.find("Resetting extent to full backbuffer resource size") != std::string_view::npos;
    if (correctedExtent) {
        return;
    }

    const bool flipQueueBackpressure = type == sl::LogType::eWarn &&
        text.find("[throttleFlipQueue]") != std::string_view::npos;
    if (flipQueueBackpressure &&
        flipQueueWarningWritten.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    diagnostics::write(text);
}

bool resultSucceeded(sl::Result result, std::wstring_view operation)
{
    if (result == sl::Result::eOk)
        return true;

    std::array<wchar_t, 160> message{};
    const int length = swprintf_s(
        message.data(),
        message.size(),
        L"%.*s failed (Streamline result %d)",
        static_cast<int>(operation.size()),
        operation.data(),
        static_cast<int>(result));
    if (length > 0)
        report(std::wstring_view(message.data(), static_cast<std::size_t>(length)));
    return false;
}


}

struct StreamlineRuntime::Implementation final {
    mutable std::mutex mutex;
    HMODULE interposer = nullptr;
    bool initialized = false;
    StreamlineRenderApi renderApi = StreamlineRenderApi::d3d11;
    StreamlineFeatureSupport support;
    StreamlineFrameApi frameApi;
    StreamlineFeatureRequest loadedFeatures{false, false};
    PFun_slInit* init = nullptr;
    PFun_slShutdown* stop = nullptr;
    PFun_slUpgradeInterface* upgradeInterface = nullptr;
    PFun_slGetNativeInterface* getNativeInterface = nullptr;
    PFun_slSetD3DDevice* setDevice = nullptr;
    PFun_slGetFeatureRequirements* getFeatureRequirements = nullptr;
    PFun_slIsFeatureSupported* isFeatureSupported = nullptr;
    PFun_slIsFeatureLoaded* isFeatureLoaded = nullptr;
    PFun_slGetFeatureFunction* getFeatureFunction = nullptr;
};

StreamlineRuntime& StreamlineRuntime::instance() noexcept
{
    static StreamlineRuntime runtime;
    return runtime;
}

StreamlineRuntime::StreamlineRuntime() noexcept
{
    static Implementation implementation;
    implementation_ = &implementation;
}

bool StreamlineRuntime::start(
    StreamlineRenderApi renderApi,
    StreamlineFeatureRequest features) noexcept
{
    std::scoped_lock lock(implementation_->mutex);
    if (implementation_->initialized) {
        report(L"A Streamline session is already bound to another presenter swap chain");
        return false;
    }

    std::wstring directory = upscalersDirectory();
    if (!directory.empty())
        directory.append(L"\\dlssg");
    const std::wstring logDirectory = moduleDirectory();
    if (directory.empty() || logDirectory.empty()) {
        report(L"Could not find the Streamline runtime directory");
        return false;
    }

    const auto signedModuleAvailable = [&](std::wstring_view moduleName, bool ngx = false) {
        const std::wstring modulePath = pathInDirectory(directory, moduleName);
        const DWORD attributes = GetFileAttributesW(modulePath.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            std::wstring message(L"Streamline module missing: ");
            message.append(modulePath);
            report(message);
            return false;
        }
        const bool signatureValid = ngx
            ? verifyAuthenticodeSignature(modulePath.c_str())
            : sl::security::verifyEmbeddedSignature(modulePath.c_str());
        if (!signatureValid) {
            std::wstring message(L"Streamline module signature rejected: ");
            message.append(modulePath);
            report(message);
            return false;
        }
        return true;
    };
    if (!signedModuleAvailable(L"sl.interposer.dll") ||
        !signedModuleAvailable(L"sl.common.dll")) {
        return false;
    }

    StreamlineFeatureRequest available{false, false};
    available.reflex = (features.reflex || features.frameGeneration) &&
        signedModuleAvailable(L"sl.reflex.dll") && signedModuleAvailable(L"sl.pcl.dll");
    available.frameGeneration = features.frameGeneration &&
        renderApi == StreamlineRenderApi::d3d12 && available.reflex &&
        signedModuleAvailable(L"sl.dlss_g.dll") && signedModuleAvailable(L"nvngx_dlssg.dll", true);
    if (!available.frameGeneration && !available.reflex) {
        report(L"Streamline startup stopped because no requested feature modules are available");
        return false;
    }

    if (implementation_->interposer == nullptr) {

        const std::wstring interposerPath = pathInDirectory(directory, L"sl.interposer.dll");
        implementation_->interposer = LoadLibraryExW(
            interposerPath.c_str(),
            nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (implementation_->interposer == nullptr) {
            const DWORD error = GetLastError();
            diagnostics::writeError(L"LoadLibraryExW(sl.interposer.dll)", HRESULT_FROM_WIN32(error));
            std::array<wchar_t, 96> message{};
            swprintf_s(message.data(), message.size(),
                L"sl.interposer.dll did not load (Win32 error %lu)", error);
            report(message.data());
            return false;
        }

        implementation_->init = readFunction<PFun_slInit>(implementation_->interposer, "slInit");
        implementation_->stop = readFunction<PFun_slShutdown>(implementation_->interposer, "slShutdown");
        implementation_->upgradeInterface = readFunction<PFun_slUpgradeInterface>(
            implementation_->interposer,
            "slUpgradeInterface");
        implementation_->getNativeInterface = readFunction<PFun_slGetNativeInterface>(
            implementation_->interposer,
            "slGetNativeInterface");
        implementation_->setDevice = readFunction<PFun_slSetD3DDevice>(
            implementation_->interposer,
            "slSetD3DDevice");
        implementation_->getFeatureRequirements = readFunction<PFun_slGetFeatureRequirements>(
            implementation_->interposer,
            "slGetFeatureRequirements");
        implementation_->isFeatureSupported = readFunction<PFun_slIsFeatureSupported>(
            implementation_->interposer,
            "slIsFeatureSupported");
        implementation_->isFeatureLoaded = readFunction<PFun_slIsFeatureLoaded>(
            implementation_->interposer,
            "slIsFeatureLoaded");
        implementation_->getFeatureFunction = readFunction<PFun_slGetFeatureFunction>(
            implementation_->interposer,
            "slGetFeatureFunction");
        if (implementation_->init == nullptr || implementation_->stop == nullptr ||
            implementation_->upgradeInterface == nullptr ||
            implementation_->getNativeInterface == nullptr || implementation_->setDevice == nullptr ||
            implementation_->getFeatureRequirements == nullptr ||
            implementation_->isFeatureSupported == nullptr || implementation_->isFeatureLoaded == nullptr ||
            implementation_->getFeatureFunction == nullptr) {
            report(L"The Streamline interposer is missing a required core export");
            FreeLibrary(implementation_->interposer);
            implementation_->interposer = nullptr;
            return false;
        }
    }

    std::array<sl::Feature, 3> loadedFeatures{};
    std::uint32_t featureCount = 0;
    if (available.frameGeneration)
        loadedFeatures[featureCount++] = sl::kFeatureDLSS_G;
    if (available.reflex) {
        loadedFeatures[featureCount++] = sl::kFeatureReflex;
        loadedFeatures[featureCount++] = sl::kFeaturePCL;
    }
    const wchar_t* pluginPaths[] = {directory.c_str()};
    sl::Preferences preferences{};
    preferences.flags = sl::PreferenceFlags::eUseManualHooking |
        sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    preferences.pathsToPlugins = pluginPaths;
    preferences.numPathsToPlugins = 1;
    const bool logToFile = upscaling::settings().streamlineLogToFile;
    preferences.pathToLogsAndData = logToFile ? logDirectory.c_str() : nullptr;
    preferences.logMessageCallback = writeStreamlineMessage;
    preferences.showConsole = false;
    preferences.featuresToLoad = loadedFeatures.data();
    preferences.numFeaturesToLoad = featureCount;
    preferences.engine = sl::EngineType::eCustom;
    preferences.engineVersion = kNgxEngineVersion;
    preferences.projectId = kNgxProjectId;
    preferences.renderAPI = renderApi == StreamlineRenderApi::d3d12
        ? sl::RenderAPI::eD3D12
        : sl::RenderAPI::eD3D11;

    if (!resultSucceeded(implementation_->init(preferences, sl::kSDKVersion), L"slInit")) {
        FreeLibrary(implementation_->interposer);
        implementation_->interposer = nullptr;
        return false;
    }
    rtx40Mfg::refresh();

    implementation_->initialized = true;
    implementation_->renderApi = renderApi;
    implementation_->loadedFeatures = available;
    return true;
}

bool StreamlineRuntime::active() const noexcept
{
    if (implementation_ == nullptr)
        return false;
    std::scoped_lock lock(implementation_->mutex);
    return implementation_->initialized;
}

StreamlineRenderApi StreamlineRuntime::renderApi() const noexcept
{
    if (implementation_ == nullptr)
        return StreamlineRenderApi::d3d11;
    std::scoped_lock lock(implementation_->mutex);
    return implementation_->renderApi;
}

std::wstring StreamlineRuntime::lastProblem()
{
    std::scoped_lock lock(problemMutex);
    return fallout76::dlssFrameGen::lastProblem;
}

StreamlineFeatureSupport StreamlineRuntime::featureSupport() const noexcept
{
    if (implementation_ == nullptr)
        return {};
    std::scoped_lock lock(implementation_->mutex);
    return implementation_->support;
}

bool StreamlineRuntime::readFrameApi(StreamlineFrameApi& api) const noexcept
{
    std::scoped_lock lock(implementation_->mutex);
    if (!implementation_->initialized)
        return false;
    api = implementation_->frameApi;
    return api.getNewFrameToken != nullptr;
}

HRESULT StreamlineRuntime::deviceForQueue(
    ID3D12Device* nativeDevice,
    ID3D12Device** device) noexcept
{
    if (nativeDevice == nullptr || device == nullptr)
        return E_INVALIDARG;
    *device = nullptr;

    std::scoped_lock lock(implementation_->mutex);
    if (implementation_->initialized) {
        void* interfacePointer = nativeDevice;
        if (!resultSucceeded(
                implementation_->upgradeInterface(&interfacePointer),
                L"slUpgradeInterface(ID3D12Device)")) {
            return E_FAIL;
        }
        *device = static_cast<ID3D12Device*>(interfacePointer);
        return S_OK;
    }

    nativeDevice->AddRef();
    *device = nativeDevice;
    return S_FALSE;
}

HRESULT StreamlineRuntime::factoryForSwapChain(
    IDXGIFactory6* nativeFactory,
    IDXGIFactory6** factory) noexcept
{
    if (nativeFactory == nullptr || factory == nullptr)
        return E_INVALIDARG;
    *factory = nullptr;

    std::scoped_lock lock(implementation_->mutex);
    if (implementation_->initialized) {
        void* interfacePointer = nativeFactory;
        if (!resultSucceeded(
                implementation_->upgradeInterface(&interfacePointer),
                L"slUpgradeInterface(IDXGIFactory)")) {
            return E_FAIL;
        }
        IDXGIFactory* baseFactory = static_cast<IDXGIFactory*>(interfacePointer);
        const HRESULT result = baseFactory->QueryInterface(__uuidof(IDXGIFactory6), reinterpret_cast<void**>(factory));
        baseFactory->Release();
        return result;
    }

    nativeFactory->AddRef();
    *factory = nativeFactory;
    return S_FALSE;
}

HRESULT StreamlineRuntime::swapChainForPresent(
    IDXGISwapChain* nativeSwapChain,
    IDXGISwapChain** swapChain) noexcept
{
    if (nativeSwapChain == nullptr || swapChain == nullptr)
        return E_INVALIDARG;
    *swapChain = nullptr;

    std::scoped_lock lock(implementation_->mutex);
    if (implementation_->initialized) {
        void* interfacePointer = nativeSwapChain;
        if (!resultSucceeded(
                implementation_->upgradeInterface(&interfacePointer),
                L"slUpgradeInterface(IDXGISwapChain)")) {
            return E_FAIL;
        }
        *swapChain = static_cast<IDXGISwapChain*>(interfacePointer);
        return S_OK;
    }

    nativeSwapChain->AddRef();
    *swapChain = nativeSwapChain;
    return S_FALSE;
}

HRESULT StreamlineRuntime::nativeCommandQueue(
    ID3D12CommandQueue* presentedCommandQueue,
    ID3D12CommandQueue** nativeCommandQueue) noexcept
{
    if (presentedCommandQueue == nullptr || nativeCommandQueue == nullptr)
        return E_INVALIDARG;
    *nativeCommandQueue = nullptr;

    std::scoped_lock lock(implementation_->mutex);
    if (implementation_->initialized) {
        void* interfacePointer = nullptr;
        if (!resultSucceeded(
                implementation_->getNativeInterface(presentedCommandQueue, &interfacePointer),
                L"slGetNativeInterface(ID3D12CommandQueue)")) {
            return E_FAIL;
        }
        IUnknown* nativeInterface = static_cast<IUnknown*>(interfacePointer);
        const HRESULT result = nativeInterface->QueryInterface(
            __uuidof(ID3D12CommandQueue),
            reinterpret_cast<void**>(nativeCommandQueue));
        nativeInterface->Release();
        return result;
    }

    presentedCommandQueue->AddRef();
    *nativeCommandQueue = presentedCommandQueue;
    return S_FALSE;
}

HRESULT StreamlineRuntime::setD3D11Device(ID3D11Device* device) noexcept
{
    if (device == nullptr)
        return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT result = device->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    if (FAILED(result))
        return result;

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    result = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(result))
        return result;

    DXGI_ADAPTER_DESC adapterDescription{};
    result = adapter->GetDesc(&adapterDescription);
    if (FAILED(result))
        return result;
    return setD3DDevice(device, adapterDescription.AdapterLuid);
}

HRESULT StreamlineRuntime::setD3D12Device(ID3D12Device* device) noexcept
{
    if (device == nullptr)
        return E_INVALIDARG;
    return setD3DDevice(device, device->GetAdapterLuid());
}

HRESULT StreamlineRuntime::setD3DDevice(IUnknown* device, LUID adapterLuid) noexcept
{
    std::scoped_lock lock(implementation_->mutex);
    if (implementation_->initialized) {
        if (!resultSucceeded(implementation_->setDevice(device), L"slSetD3DDevice"))
            return E_FAIL;

        // slSetD3DDevice brings up NGX, so the DLSS-G provider may load after the earlier scan
        rtx40Mfg::refresh();

        sl::AdapterInfo adapterInfo{};
        adapterInfo.deviceLUID = reinterpret_cast<uint8_t*>(&adapterLuid);
        adapterInfo.deviceLUIDSizeInBytes = sizeof(adapterLuid);

        const auto queryFeature = [&](sl::Feature feature, std::wstring_view name) {
            bool loaded = false;
            const sl::Result supportResult = implementation_->isFeatureSupported(feature, adapterInfo);
            const sl::Result loadedResult = implementation_->isFeatureLoaded(feature, loaded);
            if (supportResult != sl::Result::eOk) {
                std::array<wchar_t, 160> message{};
                const int length = swprintf_s(
                    message.data(), message.size(), L"%.*s unavailable (support=%d)",
                    static_cast<int>(name.size()), name.data(), static_cast<int>(supportResult));
                if (length > 0) {
                    report(std::wstring_view(
                        message.data(), static_cast<std::size_t>(length)));
                }
            } else if (loadedResult != sl::Result::eOk || !loaded) {
                std::array<wchar_t, 176> message{};
                const int length = swprintf_s(
                    message.data(), message.size(),
                    L"%.*s plugin was not reported loaded (result=%d, loaded=%d)",
                    static_cast<int>(name.size()), name.data(),
                    static_cast<int>(loadedResult), loaded ? 1 : 0);
                if (length > 0) {
                    report(std::wstring_view(
                        message.data(), static_cast<std::size_t>(length)));
                }
            }
            // slGetFeatureFunction is the real check; the loaded query can lag
            return supportResult == sl::Result::eOk;
        };

        StreamlineFeatureSupport support;
        sl::FeatureRequirements frameGenerationRequirements{};
        const sl::Result requirementResult = implementation_->loadedFeatures.frameGeneration
            ? implementation_->getFeatureRequirements(sl::kFeatureDLSS_G, frameGenerationRequirements)
            : sl::Result::eErrorFeatureMissing;
        const bool frameGenerationDriverKnown =
            static_cast<bool>(frameGenerationRequirements.driverVersionDetected);
        const bool frameGenerationDriverCompatible = !frameGenerationDriverKnown ||
            frameGenerationRequirements.driverVersionDetected >= kMinimumDlssgKernelDriver;
        support.frameGenerationDriverOutdated =
            frameGenerationDriverKnown && !frameGenerationDriverCompatible;
        support.driverVersionMajor =
            frameGenerationRequirements.driverVersionDetected.major;
        support.driverVersionMinor =
            frameGenerationRequirements.driverVersionDetected.minor;
        support.driverVersionBuild =
            frameGenerationRequirements.driverVersionDetected.build;
        const bool d3d12FrameGeneration = requirementResult == sl::Result::eOk &&
            frameGenerationDriverCompatible &&
            (static_cast<std::uint32_t>(frameGenerationRequirements.flags) &
             static_cast<std::uint32_t>(sl::FeatureRequirementFlags::eD3D12Supported)) != 0;
        support.frameGeneration = implementation_->renderApi == StreamlineRenderApi::d3d12 &&
            d3d12FrameGeneration && queryFeature(
                sl::kFeatureDLSS_G, L"NVIDIA Frame Generation");
        support.reflex = implementation_->loadedFeatures.reflex &&
            queryFeature(sl::kFeatureReflex, L"Reflex");
        support.pcl = implementation_->loadedFeatures.reflex &&
            queryFeature(sl::kFeaturePCL, L"PCL");

        StreamlineFrameApi api;
        api.getNewFrameToken = readFunction<PFun_slGetNewFrameToken>(
            implementation_->interposer, "slGetNewFrameToken");
        api.setTagForFrame = readFunction<PFun_slSetTagForFrame>(
            implementation_->interposer, "slSetTagForFrame");
        api.setConstants = readFunction<PFun_slSetConstants>(
            implementation_->interposer, "slSetConstants");
        api.evaluateFeature = readFunction<PFun_slEvaluateFeature>(
            implementation_->interposer, "slEvaluateFeature");
        const auto getFunction = implementation_->getFeatureFunction;
        if (support.reflex) {
            api.setReflexOptions = readFeatureFunction<PFun_slReflexSetOptions>(
                getFunction, sl::kFeatureReflex, "slReflexSetOptions");
            api.getReflexState = readFeatureFunction<PFun_slReflexGetState>(
                getFunction, sl::kFeatureReflex, "slReflexGetState");
            api.reflexSleep = readFeatureFunction<PFun_slReflexSleep>(
                getFunction, sl::kFeatureReflex, "slReflexSleep");
            support.reflex = api.setReflexOptions != nullptr && api.getReflexState != nullptr &&
                api.reflexSleep != nullptr;
            if (support.reflex) {
                sl::ReflexOptions options{};
                options.mode = sl::ReflexMode::eOff;
                support.reflex = resultSucceeded(api.setReflexOptions(options), L"slReflexSetOptions(eOff)");
                sl::ReflexState state{};
                if (support.reflex && resultSucceeded(api.getReflexState(state), L"slReflexGetState"))
                    support.reflexLowLatencyAvailable = state.lowLatencyAvailable;
            }
        }
        if (support.pcl) {
            api.setPclMarker = readFeatureFunction<PFun_slPCLSetMarker>(
                getFunction, sl::kFeaturePCL, "slPCLSetMarker");
            support.pcl = api.setPclMarker != nullptr;
        }
        if (support.frameGeneration) {
            api.setFrameGenerationOptions = readFeatureFunction<PFun_slDLSSGSetOptions>(
                getFunction, sl::kFeatureDLSS_G, "slDLSSGSetOptions");
            api.getFrameGenerationState = readFeatureFunction<PFun_slDLSSGGetState>(
                getFunction, sl::kFeatureDLSS_G, "slDLSSGGetState");
            if (api.setFrameGenerationOptions == nullptr || api.getFrameGenerationState == nullptr) {
                support.frameGeneration = false;
                report(
                    L"Could not load NVIDIA Frame Generation functions during device startup");
            } else {
                sl::DLSSGOptions options{};
                options.mode = sl::DLSSGMode::eOff;
                const sl::ViewportHandle viewport(0);
                if (!resultSucceeded(
                        api.setFrameGenerationOptions(viewport, options),
                        L"slDLSSGSetOptions(eOff)")) {
                    support.frameGeneration = false;
                }
            }
        }

        if (support.frameGeneration && !support.reflexLowLatencyAvailable)
            report(L"Reflex low-latency mode is not available, which DLSS Frame Generation requires");
        support.frameGeneration = support.frameGeneration && support.reflex && support.pcl &&
            support.reflexLowLatencyAvailable && api.setConstants != nullptr && api.setTagForFrame != nullptr;
        api.support = support;
        implementation_->frameApi = api;
        implementation_->support = support;
        return S_OK;
    }
    static_cast<void>(device);
    static_cast<void>(adapterLuid);
    return S_FALSE;
}

void StreamlineRuntime::shutdown() noexcept
{
    if (implementation_ == nullptr)
        return;

    std::scoped_lock lock(implementation_->mutex);
    if (implementation_->initialized) {
        resultSucceeded(implementation_->stop(), L"slShutdown");
        implementation_->initialized = false;
        implementation_->renderApi = StreamlineRenderApi::d3d11;
        implementation_->support = {};
        implementation_->frameApi = {};
        implementation_->loadedFeatures = {false, false};
    }
}

}
