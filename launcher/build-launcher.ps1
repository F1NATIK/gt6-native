# Builds "GT6 Launcher.exe" into build\ (next to GT6.exe, where gt6-launcher.ini lives).
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$tc = "$root\toolchain\llvm-mingw\bin"
$src = "$root\launcher"
$obj = "$root\build\obj\launcher"
New-Item -ItemType Directory -Force $obj | Out-Null
Push-Location $src  # the .rc names its files relative to here
& "$tc\windres.exe" "gt6_launcher.rc" -O coff -o "$obj\gt6_launcher_res.o"
Pop-Location
if ($LASTEXITCODE) { throw "windres failed" }
& "$tc\clang++.exe" -std=c++20 -O2 -Wall -municode -mwindows "$src\gt6_launcher.cpp" "$obj\gt6_launcher_res.o" `
    -o "$root\build\GT6 Launcher.exe" -static -lcomctl32 -lcomdlg32 -lshell32 -lole32 -luuid -lgdi32 -luser32 -lgdiplus -ldwmapi -lwinmm -lbcrypt -ldinput8 -ldxguid -lws2_32 -liphlpapi
if ($LASTEXITCODE) { throw "compile failed" }
Write-Host "built $root\build\GT6 Launcher.exe"
# The HUD layout page's preview: the game's own HUD drawing (runtime\core\hud.cpp) in a small helper the launcher starts.
# (If Windows' Smart App Control blocks a fresh build of it, building again with other flags, e.g. -O1, gives one it runs.)
& "$tc\clang++.exe" -std=c++20 -O2 -g1 -fno-strict-aliasing -fwrapv -w "-I$root\runtime" "-I$root\runtime\third_party" "$src\hud_render.cpp" "$root\runtime\core\settings.cpp" "$root\runtime\core\log.cpp" `
    -o "$root\build\GT6 HUD Preview.exe" -static
if ($LASTEXITCODE) { throw "HUD preview compile failed" }
Write-Host "built $root\build\GT6 HUD Preview.exe"

