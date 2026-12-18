# Build Instructions

This directory contains the source code for the compiled files in the release
package:

- `steam_shim/` builds `mhws_steam_shim.dll`
- `launcher/` builds `inject_launcher.exe` and `Play_Offline.exe`
- `portable/` contains the user-facing launcher script and readme

## Requirements

- Windows 10/11 x64
- Visual Studio 2022 Build Tools with the **Desktop development with C++**
  workload and a Windows SDK

The `msvc_env.cmd` script searches for an installed Visual Studio 2022
environment automatically. A Developer Command Prompt with `cl.exe` and `ml64.exe`
already on `PATH` also works.

## Build

From the `source` directory:

```bat
build_all.cmd
```

Expected outputs:

```text
source\steam_shim\mhws_steam_shim.dll
source\launcher\inject_launcher.exe
source\launcher\Play_Offline.exe
```

`steam_shim\offline_routes.inc` is pre-generated offline response data and is
compiled directly into `mhws_steam_shim.dll`. It does not need to be regenerated
to build the project.

## Assemble the Release Package

Create the following layout in the demo root directory:

```text
Play_Offline.exe
Play_Offline.cmd
mhws_offline\
  inject_launcher.exe
  mhws_steam_shim.dll
  assets\
```

Copy:

- `source\launcher\Play_Offline.exe` to the demo root
- `source\portable\Play_Offline.cmd` to the demo root
- `source\portable\README.txt` to the demo root
- `source\launcher\inject_launcher.exe` to `mhws_offline\`
- `source\steam_shim\mhws_steam_shim.dll` to `mhws_offline\`
- `source\steam_shim\assets\` to `mhws_offline\assets\`

## What the Compiled Code Does

- `Play_Offline.exe` starts `mhws_offline\inject_launcher.exe` and waits for it.
- `inject_launcher.exe` starts `MonsterHunterWilds.exe` with
  `/HID/UseISteamInput:False`, loads `mhws_steam_shim.dll` into that same
  process, and redirects the game's in-memory `steam_api64.dll` import calls to
  the compatibility DLL. The original `steam_api64.dll` on disk is not modified.
- `mhws_steam_shim.dll` implements local offline Steam API responses, local save
  mapping, in-process HTTP/WebSocket responses, and the game's native controller
  input mode.
- The mod does not install a background service, start a local network server,
  modify `hosts`, install certificates, or upload user files.
