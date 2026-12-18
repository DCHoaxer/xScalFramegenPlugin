#include "reshade/reshade_runtime.hpp"

#include "platform/diagnostics.hpp"
#include "platform/module.hpp"

#include <Windows.h>
#include <Psapi.h>

#include <array>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace fallout76::dlssFrameGen {
namespace {

enum class RequestedMode {
    off,
    automatic,
    on,
};

enum class ExternalReShadeStatus {
    notLoaded,
    loaded,
    unavailable,
};

std::mutex& environmentMutex() noexcept
{
    static std::mutex mutex;
    return mutex;
}

class EnvironmentOverride final {
public:
    [[nodiscard]] bool set(const wchar_t* name, const wchar_t* value) noexcept
    {
        name_ = name;
        SetLastError(ERROR_SUCCESS);
        const DWORD length = GetEnvironmentVariableW(
            name_, previousValue_.data(), static_cast<DWORD>(previousValue_.size()));
        if (length == 0) {
            const DWORD error = GetLastError();
            if (error != ERROR_SUCCESS && error != ERROR_ENVVAR_NOT_FOUND) {
                error_ = error;
                return false;
            }
            hadValue_ = error == ERROR_SUCCESS;
            previousValue_[0] = L'\0';
        } else if (length >= previousValue_.size()) {
            error_ = ERROR_INSUFFICIENT_BUFFER;
            return false;
        } else {
            hadValue_ = true;
        }

        if (!SetEnvironmentVariableW(name_, value)) {
            error_ = GetLastError();
            return false;
        }
        active_ = true;
        return true;
    }

    [[nodiscard]] bool restore() noexcept
    {
        if (!active_)
            return true;
        if (!SetEnvironmentVariableW(name_, hadValue_ ? previousValue_.data() : nullptr)) {
            error_ = GetLastError();
            return false;
        }
        active_ = false;
        return true;
    }

    [[nodiscard]] DWORD error() const noexcept { return error_; }

    ~EnvironmentOverride()
    {
        if (active_)
            static_cast<void>(SetEnvironmentVariableW(
                name_, hadValue_ ? previousValue_.data() : nullptr));
    }

private:
    const wchar_t* name_ = nullptr;
    std::array<wchar_t, 32768> previousValue_{};
    DWORD error_ = ERROR_SUCCESS;
    bool hadValue_ = false;
    bool active_ = false;
};

std::wstring processDirectory()
{
    std::array<wchar_t, 32768> path{};
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size())
        return {};
    std::wstring directory(path.data(), length);
    const std::size_t separator = directory.find_last_of(L"\\/");
    if (separator == std::wstring::npos)
        return {};
    directory.resize(separator);
    return directory;
}

std::string utf8(const std::wstring& value)
{
    if (value.empty())
        return {};
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        nullptr, 0, nullptr, nullptr);
    if (length <= 0)
        return {};
    std::string converted(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
            converted.data(), length, nullptr, nullptr) != length) {
        return {};
    }
    return converted;
}

bool regularFile(const std::wstring& path) noexcept
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

RequestedMode requestedMode(const std::wstring& path) noexcept
{
    std::array<wchar_t, 16> value{};
    GetPrivateProfileStringW(L"ReShade", L"Mode", L"Auto", value.data(),
        static_cast<DWORD>(value.size()), path.c_str());
    if (_wcsicmp(value.data(), L"Off") == 0)
        return RequestedMode::off;
    if (_wcsicmp(value.data(), L"On") == 0)
        return RequestedMode::on;
    return RequestedMode::automatic;
}

ExternalReShadeStatus externalReShadeStatus() noexcept
{
    try {
        std::vector<HMODULE> modules(256);
        for (;;) {
            DWORD required = 0;
            const DWORD bytes = static_cast<DWORD>(modules.size() * sizeof(HMODULE));
            if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(), bytes, &required))
                return ExternalReShadeStatus::unavailable;
            if (required > bytes) {
                modules.resize(required / sizeof(HMODULE) + 1);
                continue;
            }
            const std::size_t count = required / sizeof(HMODULE);
            for (std::size_t index = 0; index < count; ++index) {
                if (GetProcAddress(modules[index], "ReShadeVersion") != nullptr)
                    return ExternalReShadeStatus::loaded;
            }
            return ExternalReShadeStatus::notLoaded;
        }
    } catch (...) {
        return ExternalReShadeStatus::unavailable;
    }
}

HMODULE chainedModule = nullptr;
bool chainingAttempted = false;

bool hasAddonFile(const std::wstring& directory) noexcept
{
    for (const wchar_t* pattern : {L"\\*.addon64", L"\\*.addon"}) {
        WIN32_FIND_DATAW found{};
        const HANDLE search = FindFirstFileW((directory + pattern).c_str(), &found);
        if (search == INVALID_HANDLE_VALUE)
            continue;
        FindClose(search);
        return true;
    }
    return false;
}

// add-ons load from [ADDON] AddonPath in ReShade.ini, default is ReShade64.dll's folder
bool addonsInstalled(const std::wstring& directory, const std::wstring& configPath) noexcept
{
    if (hasAddonFile(directory))
        return true;
    std::array<wchar_t, MAX_PATH> addonPath{};
    GetPrivateProfileStringW(L"ADDON", L"AddonPath", L"", addonPath.data(),
        static_cast<DWORD>(addonPath.size()), configPath.c_str());
    std::wstring path = addonPath.data();
    if (path.empty())
        return false;
    if (path.size() < 2 || (path[1] != L':' && path[0] != L'\\' && path[0] != L'/'))
        path = directory + L"\\" + path;
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/'))
        path.pop_back();
    return hasAddonFile(path);
}

bool callCreate(
    ReShadeRuntime::CreateEffectRuntime function,
    ReShadeRuntime::DeviceApi api,
    void* device,
    void* queue,
    IDXGISwapChain* swapChain,
    const char* configPath,
    void** runtime) noexcept
{
    __try {
        return function(api, device, queue, swapChain, configPath, runtime);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool callUpdate(ReShadeRuntime::UpdateEffectRuntime function, void* runtime) noexcept
{
    __try {
        function(runtime);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool callDestroy(ReShadeRuntime::DestroyEffectRuntime function, void* runtime) noexcept
{
    __try {
        function(runtime);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}

ReShadeRuntime::~ReShadeRuntime()
{
    stop();
}

void ReShadeRuntime::loadForDeviceChaining() noexcept
{
    if (chainingAttempted)
        return;
    chainingAttempted = true;
    try {
        if (requestedMode(moduleDirectory() + L"\\Fallout76_DLSSFrameGen.ini") == RequestedMode::off)
            return;
        const std::wstring directory = processDirectory();
        const std::wstring runtimePath = directory + L"\\ReShade64.dll";
        const std::wstring configPath = directory + L"\\ReShade.ini";
        if (!regularFile(runtimePath) || !regularFile(configPath) || !addonsInstalled(directory, configPath))
            return;
        std::scoped_lock lock(environmentMutex());
        if (externalReShadeStatus() != ExternalReShadeStatus::notLoaded)
            return;
        // without RESHADE_DISABLE_GRAPHICS_HOOK ReShade detours d3d11.dll's create exports on load
        if (GetEnvironmentVariableW(L"RESHADE_DISABLE_GRAPHICS_HOOK", nullptr, 0) != 0) {
            diagnostics::write(L"ReShade add-ons found, but RESHADE_DISABLE_GRAPHICS_HOOK is set; "
                L"add-ons will not see the game's draws");
            return;
        }
        HMODULE module = LoadLibraryExW(runtimePath.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (module == nullptr) {
            diagnostics::writeError(L"Loading ReShade64.dll for add-ons", HRESULT_FROM_WIN32(GetLastError()));
            return;
        }
        HMODULE pinned = nullptr;
        static_cast<void>(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(module), &pinned));
        chainedModule = module;
        diagnostics::write(L"ReShade add-ons found: ReShade64.dll loaded with its D3D11 hooks before "
            L"the game's device, so add-ons see the game's draws");
    } catch (...) {
    }
}

bool ReShadeRuntime::isDeviceChained() noexcept
{
    return chainedModule != nullptr;
}

void ReShadeRuntime::initialize(
    ID3D11Device* d3d11Device,
    ID3D11DeviceContext* d3d11Context,
    ID3D12Device* d3d12Device,
    ID3D12CommandQueue* d3d12Queue,
    IDXGISwapChain* swapChain) noexcept
{
    if (swapChain == nullptr || (d3d11Device == nullptr && d3d12Device == nullptr))
        return;
    if (chainedModule != nullptr && d3d12Device == nullptr) {
        // native swap chain came from ReShade's D3D11CreateDeviceAndSwapChain wrapper, which runs effects
        diagnostics::write(L"ReShade runs on the game's D3D11 swap chain itself; managed hosting skipped");
        return;
    }
    if (d3d12Device != nullptr) {
        api_ = DeviceApi::d3d12;
        device_ = d3d12Device;
        queue_ = d3d12Queue;
    } else {
        api_ = DeviceApi::d3d11;
        device_ = d3d11Device;
        queue_ = d3d11Context;
    }
    swapChain_ = swapChain;

    const std::wstring pluginConfig = moduleDirectory() + L"\\Fallout76_DLSSFrameGen.ini";
    const RequestedMode mode = requestedMode(pluginConfig);
    requested_ = mode != RequestedMode::off;
    if (!requested_) {
        diagnostics::write(L"Managed ReShade hosting disabled by configuration");
        return;
    }

    const std::wstring directory = processDirectory();
    const std::wstring runtimePath = directory + L"\\ReShade64.dll";
    const std::wstring configPath = directory + L"\\ReShade.ini";
    if (!regularFile(runtimePath)) {
        if (mode == RequestedMode::on)
            diagnostics::write(L"ReShade64.dll is missing beside the game executable");
        requested_ = false;
        return;
    }
    if (!regularFile(configPath)) {
        diagnostics::write(L"ReShade.ini is missing beside the game executable");
        requested_ = false;
        return;
    }
    configPath_ = utf8(configPath);
    if (configPath_.empty()) {
        diagnostics::write(L"The ReShade configuration path could not be converted to UTF-8");
        requested_ = false;
        return;
    }
    if (load())
        static_cast<void>(create());
}

bool ReShadeRuntime::load() noexcept
{
    if (!requested_ || failed_)
        return false;
    if (loaded_)
        return true;
    std::scoped_lock lock(environmentMutex());
    if (chainedModule != nullptr)
        return resolveExports(chainedModule);
    const ExternalReShadeStatus externalStatus = externalReShadeStatus();
    if (externalStatus == ExternalReShadeStatus::loaded) {
        diagnostics::writeFormat(
            L"External ReShade detected; managed hosting disabled for api=%s",
            api_ == DeviceApi::d3d12 ? L"d3d12" : L"d3d11");
        failed_ = true;
        return false;
    }
    if (externalStatus == ExternalReShadeStatus::unavailable) {
        diagnostics::write(L"Could not enumerate process modules while checking for external ReShade");
        failed_ = true;
        return false;
    }

    const std::wstring runtimePath = processDirectory() + L"\\ReShade64.dll";
    constexpr wchar_t environmentName[] = L"RESHADE_DISABLE_GRAPHICS_HOOK";
    EnvironmentOverride environment;
    if (!environment.set(environmentName, L"1")) {
        diagnostics::writeError(
            L"Selecting managed ReShade mode", HRESULT_FROM_WIN32(environment.error()));
        failed_ = true;
        return false;
    }
    module_ = LoadLibraryExW(runtimePath.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    const DWORD loadError = module_ == nullptr ? GetLastError() : ERROR_SUCCESS;
    if (!environment.restore()) {
        diagnostics::writeError(
            L"Restoring RESHADE_DISABLE_GRAPHICS_HOOK",
            HRESULT_FROM_WIN32(environment.error()));
        if (module_ != nullptr) {
            FreeLibrary(module_);
            module_ = nullptr;
        }
        failed_ = true;
        return false;
    }
    if (module_ == nullptr) {
        diagnostics::writeError(L"Loading ReShade64.dll", HRESULT_FROM_WIN32(loadError));
        failed_ = true;
        return false;
    }

    return resolveExports(module_);
}

bool ReShadeRuntime::resolveExports(HMODULE module) noexcept
{
    module_ = module;
    createEffectRuntime_ = reinterpret_cast<CreateEffectRuntime>(
        GetProcAddress(module_, "ReShadeCreateEffectRuntime"));
    destroyEffectRuntime_ = reinterpret_cast<DestroyEffectRuntime>(
        GetProcAddress(module_, "ReShadeDestroyEffectRuntime"));
    updateEffectRuntime_ = reinterpret_cast<UpdateEffectRuntime>(
        GetProcAddress(module_, "ReShadeUpdateAndPresentEffectRuntime"));
    logMessage_ = reinterpret_cast<LogMessage>(GetProcAddress(module_, "ReShadeLogMessage"));
    if (createEffectRuntime_ == nullptr || destroyEffectRuntime_ == nullptr ||
        updateEffectRuntime_ == nullptr) {
        diagnostics::write(L"ReShade64.dll does not export the managed effect-runtime API");
        FreeLibrary(module_);
        module_ = nullptr;
        createEffectRuntime_ = nullptr;
        destroyEffectRuntime_ = nullptr;
        updateEffectRuntime_ = nullptr;
        failed_ = true;
        return false;
    }
    HMODULE pinned = nullptr;
    static_cast<void>(GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(createEffectRuntime_), &pinned));
    loaded_ = true;
    diagnostics::writeFormat(
        L"Managed ReShade hosting enabled: api=%s module=%p%s",
        api_ == DeviceApi::d3d12 ? L"d3d12" : L"d3d11",
        module_, chainedModule != nullptr ? L" (device chained for add-ons)" : L"");
    return true;
}

bool ReShadeRuntime::create() noexcept
{
    if (effectRuntime_ != nullptr)
        return true;
    if (!loaded_ || device_ == nullptr || queue_ == nullptr || swapChain_ == nullptr)
        return false;
    if (!callCreate(createEffectRuntime_, api_, device_, queue_, swapChain_,
            configPath_.c_str(), &effectRuntime_) || effectRuntime_ == nullptr) {
        diagnostics::write(L"ReShade effect-runtime creation failed");
        failed_ = true;
        return false;
    }
    diagnostics::write(api_ == DeviceApi::d3d12
        ? L"ReShade effect runtime created on the D3D12 display swap chain"
        : L"ReShade effect runtime created on the D3D11 display swap chain");
    firstUpdateLogged_ = false;
    return true;
}

void ReShadeRuntime::beforePresent() noexcept
{
    if (!requested_ || failed_ || effectRuntime_ == nullptr)
        return;
    reportDeviceFailure("before ReShade update", S_OK);
    if (!callUpdate(updateEffectRuntime_, effectRuntime_)) {
        reportDeviceFailure("ReShade update exception", E_FAIL);
        diagnostics::write(L"ReShade effect runtime faulted and was disabled");
        failed_ = true;
    } else if (!firstUpdateLogged_) {
        diagnostics::writeFormat(
            L"First ReShade effect update completed: api=%s swapChain=%p",
            api_ == DeviceApi::d3d12 ? L"d3d12" : L"d3d11",
            swapChain_);
        firstUpdateLogged_ = true;
    }
    reportDeviceFailure("after ReShade update", S_OK);
}

void ReShadeRuntime::afterPresent(HRESULT result) noexcept
{
    if (FAILED(result))
        reportDeviceFailure("DLSSFrameGen presentation", result);
}

void ReShadeRuntime::reportDeviceFailure(const char* operation, HRESULT result) noexcept
{
    if (deviceFailureLogged_ || !loaded_ || logMessage_ == nullptr || device_ == nullptr)
        return;
    const HRESULT removedReason = api_ == DeviceApi::d3d12
        ? static_cast<ID3D12Device*>(device_)->GetDeviceRemovedReason()
        : static_cast<ID3D11Device*>(device_)->GetDeviceRemovedReason();
    if (SUCCEEDED(result) && SUCCEEDED(removedReason))
        return;
    deviceFailureLogged_ = true;
    char message[256]{};
    std::snprintf(message, sizeof(message),
        "DLSSFrameGen %s failed: result=0x%08X deviceRemovedReason=0x%08X api=%s",
        operation, static_cast<unsigned>(result), static_cast<unsigned>(removedReason),
        api_ == DeviceApi::d3d12 ? "D3D12" : "D3D11");
    logMessage_(nullptr, 1, message);
}

void ReShadeRuntime::destroy() noexcept
{
    if (effectRuntime_ == nullptr || destroyEffectRuntime_ == nullptr)
        return;
    void* runtime = effectRuntime_;
    effectRuntime_ = nullptr;
    firstUpdateLogged_ = false;
    if (!callDestroy(destroyEffectRuntime_, runtime)) {
        diagnostics::write(L"ReShade effect-runtime teardown faulted");
        failed_ = true;
    }
}

void ReShadeRuntime::beforeResize() noexcept
{
    if (effectRuntime_ != nullptr)
        diagnostics::write(L"ReShade effect runtime stopping for swap-chain resize");
    destroy();
}

void ReShadeRuntime::afterResize() noexcept
{
    if (requested_ && !failed_)
        static_cast<void>(create());
}

void ReShadeRuntime::stop() noexcept
{
    const bool wasActive = requested_ || loaded_ || effectRuntime_ != nullptr;
    destroy();
    requested_ = false;
    device_ = nullptr;
    queue_ = nullptr;
    swapChain_ = nullptr;
    if (wasActive)
        diagnostics::write(L"ReShade integration stopped");
}

}
