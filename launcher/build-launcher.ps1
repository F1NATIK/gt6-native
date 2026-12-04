# Builds "GT6 Launcher.exe" into build\ (next to GT6.exe, where gt6-launcher.ini lives).
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent  # the project folder (copies keep to their own)
$tc = "$root\toolchain\llvm-mingw\bin"
$src = "$root\launcher"
$obj = "$root\build\obj\launcher"
New-Item -ItemType Directory -Force $obj | Out-Null
Push-Location $src  # the .rc names its files relative to here
& "$tc\windres.exe" "gt6_launcher.rc" -O coff -o "$obj\gt6_launcher_res.o"
Pop-Location
if ($LASTEXITCODE) { throw "windres failed" }
# The HUD layout page's preview: the game's own HUD drawing (runtime\core\hud.cpp, via launcher\hud_render.cpp) is built
# into the launcher; the page starts a second copy of it with --hud-serve to draw the pictures (no separate exe).
$rt = @("-I$root\runtime", "-I$root\runtime\third_party")
& "$tc\clang++.exe" -std=c++20 -O2 -g1 -fno-strict-aliasing -fwrapv -w @rt -DHUD_PREVIEW_IN_LAUNCHER -c "$src\hud_render.cpp" -o "$obj\hud_render.o"
if ($LASTEXITCODE) { throw "HUD preview compile failed" }
& "$tc\clang++.exe" -std=c++20 -O2 -g1 -fno-strict-aliasing -fwrapv -w @rt -c "$root\runtime\core\settings.cpp" -o "$obj\hud_settings.o"
if ($LASTEXITCODE) { throw "HUD preview compile failed (settings)" }
& "$tc\clang++.exe" -std=c++20 -O2 -g1 -fno-strict-aliasing -fwrapv -w @rt -c "$root\runtime\core\log.cpp" -o "$obj\hud_log.o"
if ($LASTEXITCODE) { throw "HUD preview compile failed (log)" }
& "$tc\clang++.exe" -std=c++20 -O2 -Wall -municode -mwindows "$src\gt6_launcher.cpp" "$obj\gt6_launcher_res.o" "$obj\hud_render.o" "$obj\hud_settings.o" "$obj\hud_log.o" `
    -o "$root\build\GT6 Launcher.exe" -static -lcomctl32 -lcomdlg32 -lshell32 -lole32 -luuid -lgdi32 -luser32 -lgdiplus -ldwmapi -lwinmm -lbcrypt -ldinput8 -ldxguid -lws2_32 -liphlpapi -lwinhttp
if ($LASTEXITCODE) { throw "compile failed" }
Write-Host "built $root\build\GT6 Launcher.exe"