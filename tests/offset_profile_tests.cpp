#include "config/offsets.hpp"

#include <cstdio>
#include <string_view>

namespace {

int fail(const char* message)
{
    std::fprintf(stderr, "%s\n", message);
    return 1;
}

int32_t __cdecl lookupRva(
    void* context,
    uint64_t id,
    uint64_t* rva)
{
    if (context == nullptr || rva == nullptr ||
        id < XSCAL_ADDRESS_NX_TEMPORAL_AA_RENDER_BEGIN ||
        id > XSCAL_ADDRESS_NX_TARGET_SETUP_POINTER)
        return 0;
    *rva = id + *static_cast<const uint64_t*>(context);
    return 1;
}

// every fake function is 0x100 bytes
bool functionEnd(std::uintptr_t begin, std::uintptr_t& end) noexcept
{
    end = begin + 0x100;
    return true;
}

bool missingFunction(std::uintptr_t, std::uintptr_t&) noexcept
{
    return false;
}

XScalAddressLibraryV1 library(uint64_t& bias)
{
    return {
        sizeof(XScalAddressLibraryV1),
        XSCAL_ADDRESS_LIBRARY_API_VERSION,
        &bias,
        nullptr,
        &lookupRva,
        nullptr,
    };
}

}

int main()
{
    using namespace fallout76::dlssFrameGen::offsets;

    uint64_t steamBias = 10000;
    const auto steamLibrary = library(steamBias);
    if (!load(Profile::steam, steamLibrary, &functionEnd))
        return fail("Steam Address Library values were rejected");
    const std::uintptr_t steamRegistry =
        steamBias + XSCAL_ADDRESS_NX_TARGET_REGISTRY_STATE_BEGIN;
    if (selected().profile != Profile::steam ||
        std::wstring_view{selected().name} != L"Steam Fallout76.exe" ||
        selected().renderer.temporalAaRender.begin !=
            steamBias + XSCAL_ADDRESS_NX_TEMPORAL_AA_RENDER_BEGIN ||
        selected().renderer.temporalAaRender.end !=
            selected().renderer.temporalAaRender.begin + 0x100 ||
        selected().renderer.imageSpaceCompute.end !=
            steamBias + XSCAL_ADDRESS_NX_IMAGE_SPACE_COMPUTE_BEGIN + 0x100 ||
        selected().camera.manager !=
            steamBias + XSCAL_ADDRESS_NX_CAMERA_MANAGER ||
        selected().camera.temporalAaState !=
            steamBias + XSCAL_ADDRESS_NX_TEMPORAL_AA_STATE ||
        selected().creationScale.setupPointer !=
            steamBias + XSCAL_ADDRESS_NX_TARGET_SETUP_POINTER ||
        selected().creationScale.targetRegistry != steamRegistry)
        return fail("Steam Address Library values were not selected");

    uint64_t gamePassBias = 20000;
    const auto gamePassLibrary = library(gamePassBias);
    if (!load(Profile::gamePass, gamePassLibrary, &functionEnd))
        return fail("Game Pass Address Library values were rejected");
    if (!isGamePass() || selected().profile != Profile::gamePass ||
        std::wstring_view{selected().name} !=
            L"Game Pass Project76_GamePass.exe" ||
        selected().renderer.temporalAaRender.begin !=
            gamePassBias + XSCAL_ADDRESS_NX_TEMPORAL_AA_RENDER_BEGIN ||
        selected().camera.manager !=
            gamePassBias + XSCAL_ADDRESS_NX_CAMERA_MANAGER)
        return fail("Game Pass Address Library values were not selected");

    auto incomplete = gamePassLibrary;
    incomplete.lookupRva = nullptr;
    if (load(Profile::gamePass, incomplete, &functionEnd))
        return fail("An incomplete Address Library interface was accepted");
    if (load(Profile::gamePass, gamePassLibrary, &missingFunction))
        return fail("A function start without a .pdata entry was accepted");
    return 0;
}
