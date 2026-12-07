// ---------------------------------------------------------
// MAIN ENTRY POINT
// ---------------------------------------------------------
#include <windows.h>
#include "d3d9_hook.h"

// DLL Entry Point
// Thread entry with the signature CreateThread really expects.
static DWORD WINAPI InitThread(LPVOID module) {
    D3D9Hook::Initialize(static_cast<HMODULE>(module));
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);

        // Bring the hook up off the loader lock.
        if (HANDLE hThread = CreateThread(nullptr, 0, InitThread, hModule, 0, nullptr))
            CloseHandle(hThread);
        break;

    case DLL_PROCESS_DETACH:
        // lpReserved != nullptr means the process is terminating: nothing to undo.
        if (lpReserved == nullptr) D3D9Hook::Shutdown();
        break;
    }
    return TRUE;
}
