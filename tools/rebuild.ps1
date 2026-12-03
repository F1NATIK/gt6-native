# Re-run analysis + translation (when -Retranslate) and build GT6.exe.
param([switch]$Retranslate, [int]$Jobs = 14)
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$py = "$root\toolchain\llvm-mingw\python\bin\python3.exe"
if ($Retranslate) {
    & $py -I -c "import sys; sys.path.insert(0, r'$root\recomp'); sys.argv=['x', r'$root\work\self\EMAIN-1.22.elf', r'$root\analysis\phase1', r'$root\analysis\phase2\functions.json', r'$root\recomp\extra_starts.txt']; import ppu_analyze; ppu_analyze.main()"
    if ($LASTEXITCODE) { throw "analysis failed" }
    & $py -I -c "import sys; sys.path.insert(0, r'$root\recomp'); sys.argv=['x', r'$root\work\self\EMAIN-1.22.elf', r'$root\analysis\phase2\functions.json', r'$root\generated\ppu']; import ppu_gen; ppu_gen.main()"
    if ($LASTEXITCODE) { throw "translation failed" }
    & $py -I "$root\tools\patch_gen.py" "$root\generated\ppu\ppu_f012.cpp" "$root\generated\ppu\ppu_f012.cpp"  # tyre marks
    if ($LASTEXITCODE) { throw "patching the translated code failed" }
    & $py -I "$root\tools\patch_smoke_gain.py" "$root\generated\ppu\ppu_f012.cpp" "$root\generated\ppu\ppu_f012.cpp"  # smoke amount (after patch_gen)
    if ($LASTEXITCODE) { throw "patching the translated code failed" }
    & $py -I "$root\tools\patch_shadow_far.py" "$root\generated\ppu\ppu_f022.cpp" "$root\generated\ppu\ppu_f022.cpp"  # shadow distance
    if ($LASTEXITCODE) { throw "patching the translated code failed" }
    & $py -I "$root\tools\patch_replay60.py" "$root\generated\ppu\ppu_f004.cpp" "$root\generated\ppu\ppu_f004.cpp"  # 60 fps replays
    if ($LASTEXITCODE) { throw "patching the translated code failed" }
    & $py -I "$root\tools\patch_ai_opponents.py" "$root\generated\ppu\ppu_f003.cpp" "$root\generated\ppu\ppu_f003.cpp"  # Opponents
    if ($LASTEXITCODE) { throw "patching the translated code failed" }
    & $py -I "$root\tools\patch_fuelmap.py" "$root\generated\ppu\ppu_f014.cpp" "$root\generated\ppu\ppu_f014.cpp"  # engine / fuel map
    if ($LASTEXITCODE) { throw "patching the translated code failed" }
}
if (-not $env:GT6_MARCH) { $env:GT6_MARCH = "x86-64-v3 -maes" }  # any AVX2 CPU; set GT6_MARCH (e.g. znver5) to tune for yours
& $py -I "$root\tools\gen_ninja.py"
Push-Location "$root\build"
& "$root\toolchain\ninja.exe" -j $Jobs
$code = $LASTEXITCODE
Pop-Location
exit $code
