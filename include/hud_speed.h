// ---------------------------------------------------------
// GAME BUILD + NATIVE HUD SPEED
// ---------------------------------------------------------
#pragma once

#include <cstdint>

// Everything this mod touches is a hardcoded address, so the running build has
// to be identified before the first of them is used. Two builds are known: the
// retail / cracked exe and the steam one. They share the module base (0x400000)
// and have almost the same .rdata (steam is shifted by 0x58), but their code and
// globals are laid out differently, so each build carries its own table.
namespace GameBuild {
    enum class Id { Unknown, Retail, Steam };

    // Reads the exe once and remembers the answer. Id::Unknown means the mod
    // must stay completely away from memory.
    Id Detect();

    // Global holding the in-game UI object; zero outside a race.
    uintptr_t InGameUiPtr();

    // Hud::cTargetPlayerElement class vtable, used to locate the element.
    uint32_t ElementVtable();

    // Global holding the array of cars; index 0 is player 1.
    uintptr_t VehicleArrayPtr();

    // The per-mode HUD params reader: sub_7CDD20.
    //   __thiscall (ecx = section ptr, arg1 = 0, arg2 = mode name string)
    // It is called once per HUD section (6x) when a mode is loaded. We detour
    // it to capture the section pointers and the mode name, so we can then read
    // our own "Speed Element X/Y/Enable" keys from the matching .params file.
    uintptr_t SectionParamsFn();

    // The GFx command queue used to apply element positions: sub_4DE530.
    // Hooking it lets us read the coordinates the game applies to the Target
    // Player element, which is how we identify the active camera section (T6).
    uintptr_t PositionQueueFn();
}

namespace HudSpeed {
    // Appends one line to speedo.log next to the mod (startup / idle reasons
    // only, never per frame). The file is truncated on the first call of each
    // run, so it stays tiny.
    void Log(const char* fmt, ...);

    // Asks the scanner thread to stop. Call before unloading the DLL.
    void Shutdown();

    // Loads speedo.ini (creating it on first run) and starts the scanner thread
    // that locates the game's HUD element.
    void Init();

    // Installs the detour on sub_7CDD20. Must be called after MinHook is up
    // (D3D9Hook::Initialize) and after GameBuild::Detect() succeeded.
    void InstallDetours();

    // Hands the current speed of every local player to the game's own HUD
    // element. Called once per rendered frame.
    void Update(bool inRace);

    // Switches the readout between miles and kilometres, and stores the choice
    // in speedo.ini so it survives a restart.
    void ToggleUnit();
}
