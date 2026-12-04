# GT6 Native

A native Windows PC port of **Gran Turismo 6** (PAL, BCES01893, game version 1.22), made by static recompilation: the PS3 game's own program is translated to C++ ahead of time and runs on a re-implemented PS3 system layer, with graphics on Vulkan or OpenGL. It is not an emulator.

**Version 1.02**

> This project contains **no game code, no game data and no keys**. To use it you need your own copy of the game, its updates, the PS3 firmware file and your own key file. Nothing from Sony is included in this repository or in the launcher. On your press, the launcher can download the firmware and the game updates from Sony's own servers, and take the keys from RPCS3 (see [docs/KEYS-GUIDE.md](docs/KEYS-GUIDE.md)).

## What it does

- Runs GT6 natively on Windows, with Vulkan (recommended) or OpenGL
- Locked 60 fps on a capable PC, internal resolution up to 4K, TAA and other anti-aliasing options, an AMD FidelityFX upscaler option
- Triple screens (Vulkan), extra HUD widgets (map, radar, tower, tyres, fuel and more) drawn on their own thread
- Move and resize every HUD piece with the mouse, in the launcher or in a race (F6)
- Opponents ranked best to worst, with their names, countries and rivals yours to edit
- **Track Editor** (early): draw your own tracks in the launcher, a phone's browser or the Android app, and race them. Needs a few files of your own: see [docs/TRACK-EDITOR.md](docs/TRACK-EDITOR.md)
- Steering wheels and pads, a SimHub-compatible rig dashboard over a COM port
- Your own DLC, with your own licences
- **GT6 Launcher**: settings for every option, a garage editor, save backups, a shader cache builder, and a one-click **Install everything** that installs your updates and DLC, prepares the game program and firmware modules from your own files, and does the game's first-boot install for it

## What you need

| What | Notes |
|---|---|
| A Windows 10/11 PC with an AVX2 CPU | AES-NI is also needed (every AVX2 CPU in common use has it) |
| A Vulkan 1.3 graphics card | OpenGL works too, more slowly |
| Your GT6 disc, as an ISO or an extracted folder | PAL BCES01893 |
| Updates 1.02 to 1.22 as `.pkg` files | From your own console, or the launcher's **Get the updates** (Sony's servers) |
| `PS3UPDAT.PUP`, firmware 4.93 | For the two firmware modules the game loads; the launcher's **Get the firmware** downloads it from Sony |
| `ps3_keys.txt` | Your own key file. Not included; the launcher can make it from RPCS3 (**Get the keys**): see [docs/KEYS-GUIDE.md](docs/KEYS-GUIDE.md) |
| DLC `.pkg`/`.edat` files and `.rap` licences (optional) | See [docs/DLC-GUIDE.md](docs/DLC-GUIDE.md) |

Put them in one folder (for example `GAME\`, `UPDATES\`, `FIRMWARE\`, `DLC PKG\`, `DLC RAP\` and `ps3_keys.txt`) and the launcher finds them.

## Building

This repository is source only. `GT6.exe` is built from your own copy of the game: see **[BUILDING.md](BUILDING.md)**.

## Layout

| Folder | What's in it |
|---|---|
| `recomp/` | The PPU recompiler (Python): analysis, translation to C++, firmware module translation |
| `runtime/` | The PS3 system layer: LV2 kernel, HLE libraries, SPU interpreter and block compiler support, RSX on Vulkan/OpenGL, input, HUD |
| `launcher/` | GT6 Launcher (Win32 + GDI+), including the pkg installer and the first-boot unpack |
| `tools/` | Build scripts (`gen_ninja.py`, `rebuild.ps1`), the SPU block compiler, patches applied to the translated code, and research helpers |
| `editor/` | The Track Editor page (the launcher serves it; the Android app carries it) |
| `android/` | The Android app's source and build script |
| `third_party/` | glslang (for the Vulkan shader compiler) |
| `docs/` | Guides |

Some research helpers in `recomp/` and `tools/` assume the project lives at `C:\GT6 RECOMP`.

## Licence

GT6 Native is free software under the **GNU General Public License v3.0**: see [LICENSE](LICENSE). Bundled third-party code keeps its own licence: see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## Disclaimer

Gran Turismo, Gran Turismo 6, PlayStation and PS3 are trademarks of Sony Interactive Entertainment Inc. This project is not made by, affiliated with or endorsed by Sony Interactive Entertainment or Polyphony Digital. Car makers' names and trademarks belong to their owners. Use it only with a copy of the game you own.
