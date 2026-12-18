// built as nvngx.dll; nvngx_dlssnr.dll only takes lifecycle calls when the caller's return address
// lies in a module with "nvngx.dll" in its path. Optimization is off and the result goes through a
// volatile store plus barrier so the call can't become a tail jump.

#include <Windows.h>

#include <cstdint>

using NgxFunction = std::intptr_t(__cdecl*)(std::uintptr_t, std::uintptr_t, std::uintptr_t,
    std::uintptr_t, std::uintptr_t);

#pragma clang optimize off
extern "C" __declspec(dllexport) std::intptr_t __cdecl XScalNgxCall(void* function,
    std::uintptr_t first, std::uintptr_t second, std::uintptr_t third, std::uintptr_t fourth,
    std::uintptr_t fifth)
{
    volatile std::intptr_t result =
        reinterpret_cast<NgxFunction>(function)(first, second, third, fourth, fifth);
    MemoryBarrier();
    return result;
}
#pragma clang optimize on

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID)
{
    return TRUE;
}
