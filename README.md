# DS3 Overlay

An in-game overlay for Dark Souls III that shows the players in your current online session.

<img src="/images/screenshot.png" width="400" alt="Overlay"/>

The mod is a `dinput8.dll` proxy. It loads with the game, hooks the Direct3D 11 swap chain, and draws a small overlay with Direct2D. Steam data comes from the game's own Steamworks interfaces, so there is no second process, no .NET runtime, and no external SDK to install.

## Features

- Shows how many players are in the current online session
- Shows each player's Steam name, in-game character name, Steam ID, approximate ping, and whether the connection uses a Steam relay
- Small, unobtrusive panel in the top-right corner
- Press `F9` to move the overlay between the four corners
- Press `F10` to show or hide the overlay
- Works on Windows and under Proton, because the mod runs inside the game process
- Writes `DS3ConnectionInfo.log` next to the DLL for troubleshooting; clears it when the mod starts and records each player's Steam name, character name, ping, and Steam ID once when they first appear in the session

## Installation

1. Copy `dinput8.dll` into the game folder that contains `DarkSoulsIII.exe`:
   `...\steamapps\common\DARK SOULS III\Game\`
2. Start Dark Souls III.
3. Press `F9` to move the overlay and `F10` to toggle it.

To uninstall, delete `dinput8.dll` from the game folder.

### Proton / Linux

Use the same game folder inside the Proton prefix. If the overlay does not load, force the native DLL override for that game:

```bash
WINEDLLOVERRIDES="dinput8=n,b" %command%
```

If you use a chainloader such as LazyLoader, place the DLL in its `dllMods` folder and add it to the chainload list (for example, `dll=overlay.dll` under `[CHAINLOAD]` in `lazyLoad.ini`).

## Building

Requires CMake 3.20+ and a 64-bit Windows C++ toolchain (Visual Studio 2022 with the Desktop C++ workload, or MinGW-w64).

```bash
cmake -S . -B build -A x64
cmake --build build --config Release
```

The resulting DLL is `build/Release/dinput8.dll` for Visual Studio. For a single-config generator it is `build/dinput8.dll`.

For a MinGW-w64 cross build:

```bash
cmake -S . -B build -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++
cmake --build build
```

## How it works

- `dinput8.dll` forwards `DirectInput8Create` and the other standard exports to the system `dinput8.dll`, so game input keeps working.
- A background thread waits for `d3d11.dll`, creates a temporary swap chain, and patches the `IDXGISwapChain::Present` vtable entry.
- The overlay is drawn with Direct2D and DirectWrite before the real `Present` call.
- Steam data is read through the game's own `steam_api64.dll`. It uses the modern flat Steamworks exports (`SteamAPI_ISteamFriends_*` and `SteamAPI_ISteamNetworking_GetP2PSessionState`) when available, and falls back to the legacy `SteamFriends`/`SteamNetworking` interfaces (`SteamFriends013`/`SteamNetworking005`) used by Dark Souls III. No Steamworks SDK is needed at build time.
- In-game character names are read from Dark Souls III's player slots in process memory and matched to Steam IDs through the session manager's network handles, the same anti-spoof lookup used by the original DS3ConnectionInfo tool. The relevant globals are found by byte signature, with Dark Souls III 1.15.2 offsets as a fallback.
- Ping is measured asynchronously with Windows ICMP echo (`IcmpSendEcho`) against the remote endpoint Steam reports for each P2P session. No administrator rights are required.
- A background thread refreshes the player snapshot once per second.

## Notes and limitations

- Windows x64 only; Dark Souls III is a 64-bit game.
- Player detection uses Steam coplay friends with an active or connecting P2P session, the same approach as the original DS3ConnectionInfo tool. Team, slot, and geolocation are not shown.
- Character name reading targets Dark Souls III 1.15.2 (App Ver 1.15.2). Other game versions may not show in-game names if both the signatures and fallback offsets stop matching.
- Ping is an ICMP estimate rather than a measurement of Steam's own STUN traffic. It may show `--` if the peer or your network blocks ICMP echo. For relayed sessions, the endpoint is the Steam relay server, so the value reflects the path to the relay rather than directly to the other player. ICMP support under Proton/Wine depends on the prefix and host configuration.
- Hotkeys are fixed to `F9` (move between corners) and `F10` (toggle overlay).
- HDR swap chains are not handled; DS3 uses a standard 8-bit SDR swap chain.
- Hooking and DLL proxying can be flagged by antivirus software. The full source is in this repository.
