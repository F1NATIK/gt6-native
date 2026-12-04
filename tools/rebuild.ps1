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
    foreach ($line in Get-Content "$root\tools\patches.txt") {  # (the list is shared with build_game.ps1)
        $p = ($line -replace '#.*$', '').Trim() -split '\s+'
        if ($p.Count -lt 2) { continue }
        & $py -I "$root\tools\$($p[0])" "$root\generated\ppu\$($p[1])" "$root\generated\ppu\$($p[1])"
        if ($LASTEXITCODE) { throw "patching the translated code failed ($($p[0]))" }
    }
}
if (-not $env:GT6_MARCH) { $env:GT6_MARCH = "x86-64-v3 -maes" }  # any AVX2 CPU; set GT6_MARCH (e.g. znver5) to tune for yours
& $py -I "$root\tools\gen_ninja.py"
Push-Location "$root\build"
& "$root\toolchain\ninja.exe" -j $Jobs
$code = $LASTEXITCODE
Pop-Location
exit $code
