# Split/Second Speedometer — Mod

An in-process (ASI plugin) mod for **Split/Second** that shows a digital speedometer on the game's own HUD.
It does not draw anything on screen; it feeds car speeds directly into the game's own HUD element (Scaleform/GFx).

> This project is **only the mod (DLL → `speedo.asi`)**. A separate installer tool (`speedo_setup.exe`) patches the `.params` files and `DialsInfo.gfx`; that lives in its own repository, [splitsecond-speedometer-setup](https://github.com/theUssa1n/splitsecond-speedometer-setup), and **is required for the mod to work**.

## Table of Contents

- [Folder structure](#folder-structure)
- [How it works](#how-it-works)
- [Usage](#usage)
- [Configuration (`speedo.ini`)](#configuration-speedoini)
- [Building](#building)
- [Troubleshooting](#troubleshooting)
- [License](#license)

## Folder structure

```
splitsecond-speedometer-mod-main/
├── src/                     implementation code
│   ├── main.cpp             DllMain; starts the hook on a separate thread (outside the loader lock)
│   ├── d3d9_hook.cpp        EndScene hook, in-race detection, unit hotkey
│   └── hud_speed.cpp        game version detection, detours, reading .params and speedo.ini, sending speed to the HUD
├── include/                 project headers
│   ├── d3d9_hook.h
│   └── hud_speed.h
├── third_party/
│   └── minhook/             MinHook library (unmodified)
├── LICENSE
├── speedo.vcxproj           Visual Studio project (output: speedo.asi)
├── speedo.vcxproj.filters   Solution Explorer folder grouping
├── speedo.vcxproj.user      local Visual Studio settings (ignored by git)
```

## How it works

On load (`DLL_PROCESS_ATTACH`) the mod spawns a thread so heavy work stays out of the loader lock. Then:

1. **Game version detection (`GameBuild::Detect`)** — all addresses are hardcoded, so it first checks that the exe is loaded at `0x400000` and that the string `SetTargetPlayerName` exists at the known address of one of the two builds (Retail/Steam). If the build is unknown, the mod stays completely inactive (no hooks, scans, or writes) and logs the reason to `speedo.log`.
2. **D3D9 device vtable extraction** — a temporary D3D9 device is created with the mod's own hidden window and its vtable is copied.
3. **MinHook setup**, then loading `speedo.ini` and starting the scanner thread.
4. **Three detours/hooks**:

   | Target                                                 | Purpose                                                                                                                                      |
   | ------------------------------------------------------ | -------------------------------------------------------------------------------------------------------------------------------------------- |
   | `IDirect3DDevice9::EndScene` (index 42 in vtable)      | Once per frame: check race state, the `M` key, update speed (at most every ~4ms)                                                             |
   | `sub_7CDD20` (per-mode HUD parameter reader)           | Get the 6-camera-section pointer and the mode name; then read `Enable Speed Element` and `Speed Element X/Y` from that mode's `.params` file |
   | `sub_4DE530` (GFx command queue for element positions) | Detect the active camera by matching each section's coordinate "signature"                                                                   |
   | `kernel32!CreateFileA`                                 | Identify the `.params` file the game has just opened                                                                                         |

5. **Sending speed** — on each update, the local car's speed is read from the game's car array and passed as text via `InvokeActionScript` to `SetSpeedPositionOverride`, `SetSpeed`, and `SpeedStyle` in the patched GFx movie (`DialsInfo.gfx`). When there is no valid position for the active camera (e.g. Bonnet), the element is hidden via `SpeedHide`.

### The speed element (self-contained)

The setup tool injects a dedicated, self-contained HUD element into `DialsInfo.gfx`: `DefineSprite` 110/111 (a clone of the original dial sprite with a black throat), a small `DoAction` script, and an `ExportAssets` entry exposing it as `mc_speed`. This element is fully independent — it does not reference or depend on the game's Target-Player element.

At runtime the mod drives only this element:

- It reads each camera section's configuration (`Enable Speed Element`, `Speed Element X/Y`) from the active mode's `.params` file.
- It feeds just the numeric speed text into the element via `SetSpeed` / `SetSpeedPositionOverride` / `SpeedStyle`.
- When the active camera has no valid element position (e.g. Bonnet), it hides the element with `SpeedHide`.

Because the element is self-contained, enabling, moving, or styling it never affects the game's own HUD elements.

Safety notes: memory reads are SEH-protected, hooks are only installed at addresses that are actually executable code, and the `M` key is polled with `GetAsyncKeyState` in the same frame (not a WndProc hook) so the game's input stays untouched.

> **Supported builds:** currently only the **cracked Retail/DC** build is supported. Other builds (including Steam) are not yet covered in the address table; if the game is unrecognized, the mod stays fully inactive and the reason is written to `speedo.log`.

## Usage

1. First run the **setup tool** (`speedo_setup.exe`) on the game per [its own README](https://github.com/theUssa1n/splitsecond-speedometer-setup) to patch `.params` and `DialsInfo.gfx`.
2. Install an **ASI Loader** — recommended: [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) (32-bit). This game supports exactly two proxy-DLL import names, so the loader must be installed as one of these, placed next to `SplitSecond.exe`:
   - `xinput1_3.dll`
   - `dinput8.dll`

3. Copy `speedo.asi` **either** next to the loader itself (in the game folder) **or** — depending on the loader's settings — into a `scripts` or `plugins` folder.
4. Launch the game. In a race, the speed shows on the HUD.
5. The **`M`** key (while the game window has focus and you're in a race) toggles between **miles (MPH)** and **kilometres (KM/H)**, and the choice is saved to `speedo.ini`.

`speedo.ini` and `speedo.log` are created next to `speedo.asi` itself.

## Configuration (`speedo.ini`)

Created automatically on first run.

```ini
; 0 = miles (MPH), 1 = kilometres (KM/H)
speedunit=0
```

## Building

### Prerequisites

- Visual Studio 2022 with the "Desktop development with C++" workload (`v143` toolset)
- Windows 10 SDK
- **DirectX SDK (June 2010)** installed at the default path  
  `C:\Program Files (x86)\Microsoft DirectX SDK (June 2010)`  
  (This path is hardcoded in `speedo.vcxproj` in `IncludePath` and `LibraryPath`; if installed elsewhere, fix it there.)

### Configuration

- Platform: **Win32 (x86)** — the game is 32-bit and no x64 platform is defined.
- Configurations: `Debug` (with `SPEEDO_DEBUG` for detailed logging) and `Release`.
- Output type: DLL with `.asi` extension named `speedo`.

### Steps

From Visual Studio: open `speedo.vcxproj`, select `Release | Win32`, and Build. Or from a command line (Developer Command Prompt):

```bat
msbuild speedo.vcxproj /p:Configuration=Release /p:Platform=Win32
```

Output: `Release\speedo.asi` (`Release\` / `Debug\` and `obj` folders are build artifacts and ignored by git).

## Troubleshooting

| Symptom                     | Likely cause                                                                                                        |
| --------------------------- | ------------------------------------------------------------------------------------------------------------------- |
| Nothing is displayed        | Check `speedo.log`; `idle: ...` messages state why it's inactive (unknown build, forced ASLR, MinHook failure, ...) |
| No speed but the game loads | setup hasn't been run or the patched `DialsInfo.gfx` isn't installed                                                |
| Doesn't work on Steam       | The Steam address table is incomplete (see above)                                                                   |

Detailed logging is only enabled in the `Debug` build (defines `SPEEDO_DEBUG`).

## License

See the [`LICENSE`](LICENSE) file. The MinHook library is under its own license in `third_party/minhook/`.
