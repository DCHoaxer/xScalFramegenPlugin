#include "config/upscaling_settings.hpp"
#include "platform/module.hpp"
#include "test.hpp"

#include <Windows.h>

#include <array>
#include <string>

namespace {

using namespace fallout76::dlssFrameGen;
using fallout76::dlssFrameGen::tests::require;

struct SettingsFiles final {
    std::wstring directory;
    std::wstring modulePath;
    std::wstring iniPath;
    std::wstring workingDirectory;
    std::wstring originalDirectory;
    HMODULE originalModule = proxyModule();
    HMODULE module = nullptr;

    SettingsFiles()
    {
        std::array<wchar_t, 32768> path{};
        DWORD length = GetCurrentDirectoryW(
            static_cast<DWORD>(path.size()), path.data());
        require(length != 0 && length < path.size(),
            "Reading original working directory");
        originalDirectory.assign(path.data(), length);
        length = GetTempPathW(static_cast<DWORD>(path.size()), path.data());
        require(length != 0 && length < path.size(), "Reading temporary directory");
        directory.assign(path.data(), length);
        directory += L"Fallout76_DLSSFrameGen_settings_" +
            std::to_wstring(GetCurrentProcessId()) + L"_" +
            std::to_wstring(GetTickCount64());
        modulePath = directory + L"\\NX_path_fixture.exe";
        iniPath = directory + L"\\Fallout76_DLSSFrameGen.ini";
        workingDirectory = directory + L"\\cwd";
        require(CreateDirectoryW(directory.c_str(), nullptr) != FALSE,
            "Creating isolated settings directory");
    }

    ~SettingsFiles()
    {
        setProxyModule(originalModule);
        SetCurrentDirectoryW(originalDirectory.c_str());
        if (module != nullptr)
            FreeLibrary(module);
        DeleteFileW(iniPath.c_str());
        DeleteFileW(modulePath.c_str());
        RemoveDirectoryW(workingDirectory.c_str());
        RemoveDirectoryW(directory.c_str());
    }
};

std::wstring readSetting(const wchar_t* section, const wchar_t* key, const std::wstring& path)
{
    std::array<wchar_t, 32> value{};
    GetPrivateProfileStringW(section, key, L"missing", value.data(),
        static_cast<DWORD>(value.size()), path.c_str());
    return value.data();
}

void write(const wchar_t* section, const wchar_t* key, const wchar_t* value, const std::wstring& path)
{
    require(WritePrivateProfileStringW(section, key, value, path.c_str()) != FALSE,
        "Writing a legacy setting");
}

void flushSettings()
{
    Sleep(600);
    upscaling::saveIfDue();
}

void testPathsAndSettings()
{
    SettingsFiles files;
    std::array<wchar_t, 32768> executable{};
    const DWORD length = GetModuleFileNameW(
        nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    require(length != 0 && length < executable.size(),
        "Reading test executable path");
    require(CopyFileW(executable.data(), files.modulePath.c_str(), TRUE) != FALSE,
        "Copying the isolated path fixture");
    files.module = LoadLibraryExW(
        files.modulePath.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    require(files.module != nullptr, "Mapping the isolated path fixture");
    setProxyModule(files.module);
    require(moduleDirectory() == files.directory,
        "Module directory differs from the mapped fixture");
    require(upscalersDirectory() == files.directory + L"\\upscalers",
        "Runtime directory must be beside the mapped fixture");

    require(CreateDirectoryW(files.workingDirectory.c_str(), nullptr) != FALSE,
        "Creating alternate working directory");
    require(SetCurrentDirectoryW(files.workingDirectory.c_str()) != FALSE,
        "Selecting alternate working directory");
    require(moduleDirectory() == files.directory &&
        upscalersDirectory() == files.directory + L"\\upscalers",
        "Working directory changed module-relative paths");

    // ini from before the provider layout: out-of-range values, no FrameGenerationEnabled key
    const std::wstring& ini = files.iniPath;
    write(L"Upscaling", L"SuperResolution", L"dLaA", ini);
    write(L"Upscaling", L"DLSSPreset", L"12", ini);
    write(L"Upscaling", L"DLSSSharpness", L"0.5", ini);
    write(L"Upscaling", L"FrameGeneration", L"FSR", ini);
    write(L"Upscaling", L"FrameMultiplier", L"9", ini);
    write(L"Upscaling", L"Reflex", L"7", ini);
    write(L"Streamline", L"UIRecomposition", L"0", ini);
    write(L"DLSS5", L"Style", L"2abc", ini);
    write(L"DLSS5", L"Enabled", L"2", ini);
    write(L"NVIDIA", L"StreamlineLog", L"-1", ini);
    write(L"FrameGeneration", L"OutputCap", L"20", ini);

    const UpscalingSettings loaded = upscaling::settings();
    require(loaded.neural.style == 0 && !loaded.neural.enabled && !loaded.streamlineLogToFile,
        "Invalid numbers and flags must use the default");
    flushSettings();
    require(loaded.provider == UpscalingProvider::dlss &&
        loaded.superResolution == SuperResolutionMode::dlaa && loaded.dlssPreset == 12 &&
        loaded.sharpness == 0.5f, "Legacy upscaling settings were not converted");
    require(loaded.frameGenerationProviderOverridden &&
        loaded.frameGenerationProvider == UpscalingProvider::fsr &&
        loaded.frameGenerationEnabled && loaded.frameGenerationBackend == UpscalerBackend::fsr,
        "A legacy Frame Generation backend must enable Frame Generation from that provider");
    require(loaded.frameMultiplier == 6 && loaded.reflex == NvidiaReflexMode::onWithBoost &&
        !loaded.recomposeUserInterface, "Legacy values were not clamped or converted");
    require(readSetting(L"Upscaling", L"Mode", ini) == L"Native" &&
        readSetting(L"FrameGeneration", L"Provider", ini) == L"FSR" &&
        readSetting(L"FrameGeneration", L"Enabled", ini) == L"1" &&
        readSetting(L"NVIDIA", L"SeparateHud", ini) == L"0",
        "The INI was not rewritten in the provider layout");
    require(readSetting(L"Upscaling", L"SuperResolution", ini) == L"missing" &&
        readSetting(L"Upscaling", L"FrameGeneration", ini) == L"missing" &&
        readSetting(L"Streamline", L"UIRecomposition", ini) == L"missing",
        "Legacy keys were not removed");
    require(loaded.frameOutputCap == FrameOutputCap::fixed && loaded.frameOutputCapFps == 30 &&
        readSetting(L"FrameGeneration", L"OutputCap", ini) == L"30",
        "A fixed output cap below 30 was not clamped and saved");

    upscaling::setProvider(UpscalingProvider::fsr);
    UpscalingSettings changed = upscaling::settings();
    flushSettings();
    require(!changed.frameGenerationProviderOverridden &&
        changed.frameGenerationBackend == UpscalerBackend::fsr && changed.dlssPreset == 0 &&
        readSetting(L"FrameGeneration", L"Provider", ini).empty(),
        "Selecting the Frame Generation provider for upscaling did not clear the override");
    upscaling::setProvider(UpscalingProvider::xess);
    require(upscaling::settings().frameGenerationBackend == UpscalerBackend::off,
        "XeSS must not select a Frame Generation presenter");
    upscaling::setFrameGenerationProvider(UpscalingProvider::dlss);
    changed = upscaling::settings();
    require(changed.frameGenerationProviderOverridden &&
        changed.frameGenerationBackend == UpscalerBackend::nvidia,
        "A Frame Generation provider override was not applied");
    upscaling::setFrameGenerationEnabled(false);
    require(upscaling::settings().frameGenerationBackend == UpscalerBackend::off,
        "Disabled Frame Generation must not create a presenter");
    upscaling::setFrameGenerationPreset(3);
    flushSettings();
    require(upscaling::settings().frameGenerationPreset == 3 &&
        readSetting(L"NVIDIA", L"FrameGenerationPreset", ini) == L"3",
        "The Frame Generation preset was not saved");
    upscaling::setFrameGenerationPreset(7);
    flushSettings();
    require(upscaling::settings().frameGenerationPreset == 0 &&
        readSetting(L"NVIDIA", L"FrameGenerationPreset", ini) == L"0",
        "An unknown Frame Generation preset did not fall back to Default");
    upscaling::setSuperResolutionMode(static_cast<SuperResolutionMode>(99));
    flushSettings();
    require(upscaling::settings().superResolution == SuperResolutionMode::off &&
        readSetting(L"Upscaling", L"Mode", ini) == L"Off",
        "An unknown upscaling mode did not turn upscaling off");
}

}

int main()
{
    try {
        testPathsAndSettings();
        return 0;
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "Settings test failed: %s\n", exception.what());
        return 1;
    }
}
