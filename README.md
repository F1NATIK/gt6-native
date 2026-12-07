<p align="center">
  <img src="docs/img/banner.svg" alt="GT6 Native: Gran Turismo 6, statically recompiled for Windows PC" width="100%">
</p>

<p align="center">
  <img alt="Version 1.03" src="https://img.shields.io/badge/version-1.03-e3342f">
  <img alt="Windows 10/11" src="https://img.shields.io/badge/platform-Windows%2010%2F11-0078d6">
  <img alt="Vulkan or OpenGL" src="https://img.shields.io/badge/graphics-Vulkan%20%7C%20OpenGL-ac162c">
  <img alt="Licence GPL-3.0" src="https://img.shields.io/badge/licence-GPL--3.0-3b82f6">
</p>

**GT6 Native** runs Gran Turismo 6 (PAL BCES01893, v1.22) as a real Windows program. It is **not an emulator**: the PS3 game's code is translated to C++ once, on your PC, and compiled into `GT6.exe`.

> [!IMPORTANT]
> **No game code, game data or keys are included.** You need your own copy of the game. The launcher builds everything from your own files.

## ✨ Highlights

| | |
|---|---|
| 🏁 **Locked 60 fps**, up to 4K, TAA and FidelityFX upscaling | 🖥️ **Triple screens** (Vulkan), joined up in races, replays and TV cameras |
| ⏪ **Race rewind**: pause, then wind back up to 10 seconds and carry on | 🎬 **60 fps replays** and TV camera shots |
| 🧭 **Extra HUD**: map, radar, tower, tyres, fuel. Drag it anywhere (F6) | 📱 **Phone dashboard** with its own layout editor |
| 🚗 **Garage**: My garage, Compare, Car Dealers, GT Mode prizes, weight balance | 🎡 **Daily Spin** and a **login bonus** up to 250%, both offline |
| 🏎️ **Opponents** ranked best to worst, names and rivals editable | 🛣️ **Track Editor** (early): draw a track on PC or phone, then race it |
| 🎮 **Wheels and pads**, SimHub rig dashboard | 🧰 **Launcher**: one-click install, save backups, shader cache, cheats |

See [CHANGELOG.md](CHANGELOG.md) for what's new in each version.

## ⚙️ How it works

<p align="center"><img src="docs/img/how-it-works.svg" alt="Each part of the PS3 gets its own PC replacement" width="100%"></p>

An emulator translates the PS3's code while you play. GT6 Native does it **once, ahead of time**: the game becomes about 150 MB of C++ that clang turns into a normal Windows program. That means native speed, no warm-up stutter, and game options can be added by editing the game's own code (60 fps replays, Opponents, shadow distance).

<details>
<summary><b>More detail: how each part was done</b></summary>

**PPU (main CPU).** `recomp/ppu_analyze.py` finds every function, starting from the program's function table, its library stubs and its entry point, and follows every branch until nothing new turns up. `recomp/ppu_gen.py` writes each one as a C++ function: jumps inside it become `goto`s, calls become calls, and jumps out become guaranteed tail calls. Guest memory is one flat 4 GB window laid out like a PS3 process, and vector registers are stored so AltiVec maps straight onto SSE/AVX. The firmware modules `libsre` (SPURS) and `libfiber` are translated the same way.

**SPUs.** The SPU threads, local store, mailboxes and DMA engine are implemented in `runtime/spu/`. An interpreter alone gives about 11 fps, so the SPU code is compiled ahead of time too. `tools/spu_blocks.idx` lists each block by fingerprint only. The blocks are read from *your* files, checked, and turned into C++. The hottest image passes also have hand-written AVX2 versions that produce the same bytes as the original, checked by `GT6_NATIVE_VERIFY`.

**RSX (graphics).** `runtime/rsx/` runs the game's GPU command stream. Its shader microcode is translated to GLSL, and for Vulkan to SPIR-V with glslang. Pipelines are cached and rebuilt in the background at boot, so races don't stutter. Drawing on a modern GPU is what allows 4K, anti-aliasing, upscaling and triple screens.

**System software.** The LV2 kernel (threads, sync, memory, file system) and the system libraries the game imports (files, saves, pads, audio, video, ATRAC3plus) are written from scratch in C++ (`runtime/lv2/`, `runtime/hle/`).

**Game patches.** A few options are small edits to the translated code, listed in `tools/patches.txt`. With an option off, the game runs as the original.

</details>

## 🚀 Getting started

<p align="center"><img src="docs/img/build-flow.svg" alt="GT6.exe is built on your PC, from your own copy" width="100%"></p>

1. Build the launcher: `.\launcher\build-launcher.ps1` (toolchain in [BUILDING.md](BUILDING.md))
2. Open **Game files**, pick your folder, press **Install everything**
3. Press **Build GT6.exe**, then **Play**

<details>
<summary><b>What you need</b></summary>

| What | Notes |
|---|---|
| Windows 10/11 PC, AVX2 CPU | AES-NI too (every AVX2 CPU in common use has it) |
| Vulkan 1.3 graphics card | OpenGL works too, more slowly |
| Your GT6 disc (ISO or folder) | PAL BCES01893 |
| Updates 1.02 to 1.22 (`.pkg`) | From your console, or the launcher's **Get the updates** |
| `PS3UPDAT.PUP` (firmware 4.93) | Or the launcher's **Get the firmware** |
| `ps3_keys.txt` | Your own. The launcher can make it from RPCS3: [KEYS-GUIDE](docs/KEYS-GUIDE.md) |
| DLC and `.rap` licences (optional) | [DLC-GUIDE](docs/DLC-GUIDE.md) |

</details>

<details>
<summary><b>What's in this repository</b></summary>

| Folder | What's in it |
|---|---|
| `recomp/` | The PPU recompiler (Python) |
| `runtime/` | The PS3 system layer: LV2, libraries, SPU, RSX on Vulkan/OpenGL, input, HUD |
| `launcher/` | GT6 Launcher (Win32), pkg installer, first-boot install |
| `tools/` | Build scripts, SPU block compiler, game patches |
| `editor/`, `android/` | Track Editor page and Android app ([TRACK-EDITOR](docs/TRACK-EDITOR.md)) |
| `third_party/` | glslang |
| `docs/` | Guides |

</details>

## 📄 Licence

GPL-3.0, see [LICENSE](LICENSE). Bundled third-party code keeps its own licence: [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

<sub>Gran Turismo, Gran Turismo 6, PlayStation and PS3 are trademarks of Sony Interactive Entertainment Inc. This project is not made by, affiliated with or endorsed by Sony Interactive Entertainment or Polyphony Digital. Car makers' names and trademarks belong to their owners. Use it only with a copy of the game you own.</sub>
