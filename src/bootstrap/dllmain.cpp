#include "platform/module.hpp"

#include <Windows.h>

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason != DLL_PROCESS_ATTACH)
        return TRUE;

    fallout76::dlssFrameGen::setProxyModule(instance);
    DisableThreadLibraryCalls(instance);
    return TRUE;
}
