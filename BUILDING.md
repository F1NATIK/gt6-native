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

This builds `build\GT6 Launcher.exe` (the HUD layout preview is built into it).

## 3. Your game files

Open the launcher, go to **Game files**, pick the folder holding your disc, updates, firmware and `ps3_keys.txt`, and press **Install everything**. Among other things this writes the decrypted game program and the two firmware modules into `build\game_files\` (`EMAIN-1.22.elf`, `libsre.bin`, `libfiber.bin`, and the decrypted modules `libsre.prx`, `libfiber.prx`). The launcher checks each against its SHA-256 fingerprint, so only the exact files this build expects are accepted.

## 4. Build GT6.exe

### In the launcher

When the launcher sits in `build\` of a copy of the source (as it does after step 2), the **Game files** page has a **GT6.exe** section with a **Build GT6.exe** button. It makes the game from your own files in one go: firmware modules, SPU code, analysis, translation, patches and compile, with a progress bar and a Cancel button. On a fast desktop CPU it takes a couple of minutes, most of it compiling. If your game files came from an older launcher that didn't save the `.prx` modules, it runs the game-file setup once more first. Pressing **Play** before GT6.exe exists takes you to this button.

### By hand

The button runs `tools\build_game.ps1`, which you can also run yourself:

```powershell
.\tools\build_game.ps1
```

It reads `build\game_files\` (use `-Files <folder>` for another folder, `-Jobs <n>` to set how many files compile at once), checks the game program and modules against their fingerprints and ends with `build\GT6.exe`. It builds for the CPU it runs on (`native`); set `GT6_MARCH` first to build for another (see **CPU target**).

### Step by step

What `build_game.ps1` does, as separate commands (useful when working on the translator):

```powershell
$py = "toolchain\llvm-mingw\python\bin\python3.exe"
New-Item -ItemType Directory -Force work\self, work\firmware, analysis\phase1, analysis\phase2, generated, run | Out-Null
Copy-Item build\game_files\EMAIN-1.22.elf work\self\

# the two firmware modules
& $py -I recomp\prx.py build\game_files\libsre.prx   e000000 work\firmware\libsre
& $py -I recomp\prx.py build\game_files\libfiber.prx e100000 work\firmware\libfiber
& $py -I recomp\module.py work\firmware\libsre   generated\mod_libsre   1000
& $py -I recomp\module.py work\firmware\libfiber generated\mod_libfiber 1600

# the SPU code (step 5)
& $py -I tools\spu_extract.py blocks work\self\EMAIN-1.22.elf build\game_files\libsre.prx tools\spu_blocks.idx run\spu_blocks.txt
& $py -I tools\spu_gen.py

# the game program: survey, analysis, translation, patches, compile
& $py -I tools\elf_survey.py work\self\EMAIN-1.22.elf analysis\phase1
.\tools\rebuild.ps1 -Retranslate
```

`recomp\prx.py` writes each module's `.bin` image (the same file the launcher checks) and the `.json` description `recomp\module.py` needs. The import offsets (1000 and 1600) must be exactly these: they are the slots the runtime gives each module's imports. With the files the launcher accepts, the output matches the v1.01 build byte for byte.

`tools\elf_survey.py` writes `analysis\phase1\`, which the analysis reads; it only needs running once. `-Retranslate` then runs the analysis, writes `generated\ppu\` (about 150 MB of C++), applies the patches listed in `tools\patches.txt` and builds `build\GT6.exe`. Without `-Retranslate`, `rebuild.ps1` only rebuilds what changed.

## 5. SPU code

The game needs its SPU programs compiled to run at full speed: with the interpreter alone, a race runs at about 11 fps instead of 60. This source ships no SPU code. Instead, `tools\spu_blocks.idx` lists each SPU block the game runs by its fingerprint, address and length, and where it sits in `EMAIN-1.22.elf` or `libsre.prx`. `tools\spu_extract.py` reads every block from **your own** files, checks it against its fingerprint, and `tools\spu_gen.py` compiles them into `generated\spu\`. Build GT6.exe and `build_game.ps1` do this the first time (when `generated\spu\` is empty).

The few blocks the files don't hold (code the firmware writes while it runs) are interpreted. While you play, the runtime records any block it runs that isn't compiled in `run\spu_blocks.txt`; to compile those too:

```powershell
toolchain\llvm-mingw\python\bin\python3.exe -I tools\spu_gen.py
.\tools\rebuild.ps1
```

## CPU target

`rebuild.ps1` builds for any AVX2 CPU (`x86-64-v3 -maes`); Build GT6.exe and `build_game.ps1` build for the CPU they run on (`native`). To choose, set `GT6_MARCH` first, for example:

```powershell
$env:GT6_MARCH = "znver5"
.\tools\rebuild.ps1
```

## Running

Start `build\GT6 Launcher.exe` and press **Play**. Logs and shader caches go to `run\`. On the **Graphics** page, **Build shader cache** compiles every shader the game has used so far, for all Vulkan settings at once.
