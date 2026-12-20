# PW Seamless

**[Русская версия — README.ru.md](README.ru.md)**

An unofficial, non-commercial mod for **METAL GEAR SOLID PEACE WALKER** (PC, Steam). It makes zone transitions almost seamless and makes the hit markers less intrusive. It works without breaking the game.

![The same zone transition without the mod (10.3 s) and with PW Seamless (2.5 s)](media/pw_seamless_transition_en.gif)

| | Without the mod | With the mod |
|---|---|---|
| Zone transition (walk-out → load → walk-in) | ~9.5 s | **~2.3 s** |
| Hit circles and damage numbers | big and opaque | smaller and/or more transparent, your choice |

- **Fast transitions.** When Snake leaves for the next zone, the mod fast-forwards the walk-out, the load and the walk-in. During that time the last picture stays on screen. Then it crossfades into the new zone, and you have control right away.
- **Hit markers.** The red and blue hit circles and the damage numbers can be made smaller and more transparent. The colours keep their meaning: red is normal damage, blue is non-lethal.
- **Settings window** with a preview of the markers and three ready-made choices.
- **On/off in the game:** press **F9**. A short message in the corner shows the new state.
- English and Russian. By default the language follows Windows; you can pick it in the top-right corner of the settings window.

![Hit markers and damage numbers with the mod: a small, see-through circle and smaller numbers](media/pw_seamless_hitmarkers_en.gif)

## Install

1. Download **`PW_Seamless_Setup.exe`** from [Releases](../../releases/latest).
2. Close the game and run the file. Windows may warn about an unknown publisher, because the file is not code-signed. Click **More info → Run anyway**.
3. The program finds the game through Steam by itself. If it doesn't, click **Browse…** and pick the `MGS_PW` folder.
4. Pick a choice ("Recommended" is a good start) and click **Install the mod**.
5. Start the game from Steam as usual.

The settings program is copied to `…\MGS_PW\mgspw\pw_seamless\PW Seamless.exe`. Optionally a desktop shortcut is made too, so you can open it again later. Settings save at once, and a running game picks them up within a second. Transitions change immediately, hit markers at the next zone load.

**Manual install:** take `winmm.dll` from the release and put it into `…\steamapps\common\MGS_PW\mgspw\` (next to `METAL GEAR SOLID PEACE WALKER.exe`).

## Remove

- In the settings program, click **Remove the mod**. If another `winmm.dll` was there before, it is put back. A checkbox also moves the mod's settings and logs to the Recycle Bin.
- Or by hand: delete `mgspw\winmm.dll`. The game is back to normal.

## In the game

| Key | What it does |
|---|---|
| **F9** | Fast transitions on/off. You can change the key in the settings. |
| **F6** | "I am playing online". The mod turns fully off, in case it did not notice co-op by itself. |
| **F7** | Online play is over, the mod works again. |

## What the mod leaves alone

The rule behind the mod: **if the game does anything unfamiliar, show the live game at once.**

- **Never sped up:**
  - cutscenes and story scenes;
  - menus;
  - Game Over and Continue;
  - boss moments.
- **Online co-op:** the mod is fully passive while you are in a Steam lobby and for 60 s after the last network packet.
- **Game files** are not changed on disk. The mod is a `winmm.dll` next to the game: Windows loads it, and it passes every real `winmm` call to the system DLL. A few bytes of game code are patched in memory only after they are checked against the expected bytes.
- **Game version:** the mod knows one game version (exe build `0x6aa628a0`, the current Steam version in December 2026). On any other version fast transitions turn themselves off, and the hit-marker change still works.

## Status

This is a beta (0.9.1).

- **Tested:** about 3 hours of play on one PC with the Steam version. Over 52 automatic transitions, the average went from 9.3 s to 2.3 s.
- **Not tested yet:**
  - real online co-op. The detection is built and was tested on a simulated game, but not in a real co-op session;
  - other PCs.

If something looks wrong, press F9 to turn fast transitions off. Then please open an [issue](../../issues) and attach the log: settings → Advanced → Open the logs folder. For a detailed log, tick "Detailed debug log" first.

## Settings file

`mgspw\pw_seamless\pw_seamless.ini`, section `[lab]`. The settings program edits it for you. Keys:

| Key | Default | Meaning |
|---|---|---|
| `AutoTransition` | 1 | fast transitions on/off |
| `SkipWalkOut` | 1 | also skip Snake walking out of the zone |
| `CrossfadeMs` | 300 | crossfade into the new zone, ms (0 = cut) |
| `ToggleKey` | 120 | in-game on/off key (virtual-key code, 120 = F9) |
| `ShowMessages` | 1 | on-screen message when switching |
| `Language` | auto | language of the settings window and in-game messages: `auto` (as Windows), `ru` or `en` |
| `HudTweaks` | 1 | change hit markers and damage numbers |
| `HitCircleOpacity` | 80 | hit marker opacity, 0–100 % |
| `HitMarkerScale` | 50 | hit marker size, 20–100 % |
| `DamageNumberScale` | 80 | damage number size, 50–100 % |
| `CoopQuietSeconds` | 60 | co-op: stay off this long after the last network packet |
| `KeepLogs` | 15 | how many session logs to keep |
| `WatchGlobals`, `StatusTrap` | 0 | detailed debug log |

## Building from source

You need Windows and Visual Studio 2022 with the C++ workload. Run `build.bat`. It produces:
- `build\winmm.dll`, the mod;
- `build\PW_Seamless_Setup.exe`, the settings program with that DLL inside.

| File | What it is |
|---|---|
| `src/pw_scout.cpp` | the mod: proxy `winmm.dll`, frame-time control, transition detection, frozen picture and crossfade (D3D11), hit-marker texture changes, co-op guard |
| `src/winmm_forwards.h` | forwards all 181 `winmm` functions to the system DLL |
| `src/setup/pw_setup.cpp` | installer, uninstaller and settings window (Win32) |

### How fast transitions work

Loading in this PC port is not limited by the disk. A zone load reads only a few milliseconds of data. The game logic, which comes from the PSP, advances its loader by one step per 60 Hz logic frame, and Snake's walk-out and walk-in are scripted animations. The mod spots the start of a transition from the game's own state. It runs the game logic several times faster (up to 8×) until control returns, holding the last picture on screen meanwhile, and then crossfades into the new zone.

## License and disclaimer

[MIT](LICENSE). This is a fan project. It is not affiliated with or endorsed by KONAMI. METAL GEAR SOLID and PEACE WALKER are trademarks of KONAMI. The repository contains no game files. You need your own copy of the game.
