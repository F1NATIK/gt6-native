# Building GT6 Native

Everything is built on Windows from a PowerShell prompt. The game's translated code is made from **your own** copy of the game, so the first build has a few more steps than later ones.

## 1. Toolchain

Put these in `toolchain\` inside the project folder:

| Tool | Version used for v1.00 | Where it goes |
|---|---|---|
| [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (UCRT, x86_64) | clang 23.1 | `toolchain\llvm-mingw\` (so `toolchain\llvm-mingw\bin\clang++.exe` exists) |
| Python 3 | 3.14 | `toolchain\llvm-mingw\python\` (so `toolchain\llvm-mingw\python\bin\python3.exe` exists) |
| [Ninja](https://github.com/ninja-build/ninja) | 1.13 | `toolchain\ninja.exe` |

## 2. The launcher

```powershell
.\launcher\build-launcher.ps1
```

This builds `build\GT6 Launcher.exe` and `build\GT6 HUD Preview.exe`.

## 3. Your game files

Open the launcher, go to **Game files**, pick the folder holding your disc, updates, firmware and `ps3_keys.txt`, and press **Install everything**. Among other things this writes the decrypted game program and the two firmware modules into `build\game_files\` (`EMAIN-1.22.elf`, `libsre.bin`/`.json`, `libfiber.bin`/`.json`). The launcher checks each against its SHA-256 fingerprint, so only the exact files this build expects are accepted.

## 4. Translate the game program

Copy the program where the scripts expect it, then run the analysis, translation and patches:

```powershell
New-Item -ItemType Directory -Force work\self, work\firmware, analysis\phase1, analysis\phase2 | Out-Null
Copy-Item build\game_files\EMAIN-1.22.elf work\self\
Copy-Item build\game_files\lib*.bin, build\game_files\lib*.json work\firmware\
.\tools\rebuild.ps1 -Retranslate
```

`-Retranslate` writes `generated\ppu\` (about 150 MB of C++) and then builds `build\GT6.exe`. Without it, `rebuild.ps1` only rebuilds what changed.

The two firmware modules are translated with `recomp\module.py` into `generated\mod_cellSre_Library\` and `generated\mod_cellFiber_Library\` (`usage: module.py <prefix> <out dir> <import index offset>`, run on the `.bin`/`.json` pairs from step 3). **Known gap in v1.00:** the exact arguments for these two runs aren't scripted yet.

## 5. SPU code (optional, for speed)

The game runs without any compiled SPU code: the runtime interprets SPU programs it hasn't seen compiled. While you play, it records the SPU blocks it runs in `run\spu_blocks.txt`. Then:

```powershell
toolchain\llvm-mingw\python\bin\python3.exe -I tools\spu_gen.py
.\tools\rebuild.ps1
```

compiles them into `generated\spu\` and rebuilds, so they run natively from then on.

## CPU target

`rebuild.ps1` builds for any AVX2 CPU (`x86-64-v3 -maes`). To tune for your own CPU, set it first, for example:

```powershell
$env:GT6_MARCH = "znver5"
.\tools\rebuild.ps1
```

## Running

Start `build\GT6 Launcher.exe` and press **Play**. Logs and shader caches go to `run\`. On the **Graphics** page, **Build shader cache** compiles every shader the game has used so far, for all Vulkan settings at once.
