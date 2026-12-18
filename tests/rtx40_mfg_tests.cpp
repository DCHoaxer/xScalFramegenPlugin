#include "streamline/rtx40_mfg.hpp"

#include <Windows.h>

#include <cstdio>
#include <cstdint>
#include <cwchar>

extern "C" std::uint32_t WINAPI MfgUnlockNxMultiplierForTest();
extern "C" BOOL WINAPI MfgUnlockNxIntervalTraceEnabledForTest();

namespace {

int fail(const char* message)
{
    std::fprintf(stderr, "%s\n", message);
    return 1;
}

}

int main()
{
    using namespace fallout76::dlssFrameGen;

    constexpr const wchar_t* configPathVariable = L"RTX40_MFG_CONFIG_PATH";
    constexpr const wchar_t* sentinelPath = L"preserve-this-mfg-path";
    if (!SetEnvironmentVariableW(configPathVariable, sentinelPath))
        return fail("Could not set the MFG path sentinel");

    if (!rtx40Mfg::start(2) || rtx40Mfg::sessionMultiplier() != 2)
        return fail("Normal 2x mode was rejected");
    wchar_t restoredPath[64]{};
    if (GetEnvironmentVariableW(configPathVariable, restoredPath,
            static_cast<DWORD>(sizeof(restoredPath) / sizeof(*restoredPath))) == 0 ||
        wcscmp(restoredPath, sentinelPath) != 0) {
        return fail("Initialization did not restore the existing MFG path");
    }
    if (MfgUnlockNxMultiplierForTest() != 2)
        return fail("The 2x startup multiplier did not reach the embedded patch");
    if (!rtx40Mfg::setMultiplier(3) || rtx40Mfg::sessionMultiplier() != 3)
        return fail("The embedded patch did not accept a live switch to 3x");
    if (MfgUnlockNxMultiplierForTest() != 3)
        return fail("The live 3x multiplier did not reach the embedded patch");

    Sleep(250);
    if (MfgUnlockNxIntervalTraceEnabledForTest() != FALSE)
        return fail("DLSSFrameGen enabled the embedded interval CSV trace");

    if (!rtx40Mfg::setMultiplier(99) || rtx40Mfg::sessionMultiplier() != 6 ||
        MfgUnlockNxMultiplierForTest() != 6) {
        return fail("The live multiplier did not clamp to 6x");
    }
    if (!rtx40Mfg::setMultiplier(1) || rtx40Mfg::sessionMultiplier() != 2 ||
        MfgUnlockNxMultiplierForTest() != 2) {
        return fail("The live multiplier did not clamp to 2x");
    }

    if (!SetEnvironmentVariableW(configPathVariable, nullptr))
        return fail("Could not clear the MFG path sentinel");
    if (!rtx40Mfg::start(4) || MfgUnlockNxMultiplierForTest() != 4)
        return fail("The embedded patch did not accept a second startup value");
    SetLastError(ERROR_SUCCESS);
    if (GetEnvironmentVariableW(configPathVariable, restoredPath,
            static_cast<DWORD>(sizeof(restoredPath) / sizeof(*restoredPath))) != 0 ||
        GetLastError() != ERROR_ENVVAR_NOT_FOUND) {
        return fail("Initialization did not restore an absent MFG path");
    }
    return 0;
}
