# Builds GT6.exe from your own game files, from nothing: firmware modules, analysis, translation, patches, compile.
# Run from the launcher's Game files page (Build GT6.exe), or by hand:  .\tools\build_game.ps1 [-Files <folder>]
# <folder> holds what the launcher's setup writes: EMAIN-1.22.elf, libsre.prx and libfiber.prx (default build\game_files).
# Progress lines for the launcher: "step <n> <of> <what>" and "compile <done> <total>". Exit 0 = build\GT6.exe is ready.
param([string]$Files = "", [int]$Jobs = [Math]::Max(2, [int]([Environment]::ProcessorCount / 2)))
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
if (-not $Files) { $Files = "$root\build\game_files" }
$py = "$root\toolchain\llvm-mingw\python\bin\python3.exe"
$steps = 7
function Step($n, $what) { [Console]::Out.WriteLine("step $n $steps $what"); [Console]::Out.Flush() }
function Fail($msg) { [Console]::Out.WriteLine("error $msg"); [Console]::Out.Flush(); exit 1 }
function Sha($path) { (Get-FileHash -Algorithm SHA256 $path).Hash.ToLower() }
function Py([string[]]$a) { & $py -I @a; if ($LASTEXITCODE) { throw "python $($a[0]) failed ($LASTEXITCODE)" } }

# The exact inputs this source was made from (the launcher checks the same fingerprints).
$want = @{
    "EMAIN-1.22.elf" = "d65b7e9c68b6eda6cb838d9d36de268d8ce248bdd4bc41e4c9f58b01b5ee19fd"
    "libsre.bin"     = "1d345e170c67b73d74a1b421e0301267b816d05fa78d48af92a2a29e1394c798"
    "libfiber.bin"   = "1d0841aed9f531d65a48b5bfe3ede52c7bfb52f96d5f1c059ba9f87b7893868d"
}
try {
    Step 1 "Checking the tools and your game files"
    foreach ($t in $py, "$root\toolchain\llvm-mingw\bin\clang++.exe", "$root\toolchain\ninja.exe") {
        if (-not (Test-Path $t)) { Fail "The build tools aren't in $root\toolchain (missing $(Split-Path $t -Leaf)). BUILDING.md lists what goes there." }
    }
    $elf = "$Files\EMAIN-1.22.elf"
    if (-not (Test-Path $elf) -or (Sha $elf) -ne $want["EMAIN-1.22.elf"]) { Fail "The game program (EMAIN-1.22.elf) isn't in $Files, or isn't the exact 1.22 file. Run Set up game files first." }
    foreach ($m in "libsre", "libfiber") {
        if (-not (Test-Path "$Files\$m.prx")) { Fail "The firmware module $m.prx isn't in $Files. Run Set up game files again (this launcher saves it)." }
    }
    New-Item -ItemType Directory -Force "$root\work\self", "$root\work\firmware", "$root\analysis\phase1", "$root\analysis\phase2", "$root\generated" | Out-Null
    Copy-Item $elf "$root\work\self\EMAIN-1.22.elf" -Force

    Step 2 "Translating the firmware modules and SPU code"
    foreach ($m in @(@("libsre", "e000000", "mod_libsre", 1000), @("libfiber", "e100000", "mod_libfiber", 1600))) {
        Py "$root\recomp\prx.py", "$Files\$($m[0]).prx", $m[1], "$root\work\firmware\$($m[0])" | Out-Null
        if ((Sha "$root\work\firmware\$($m[0]).bin") -ne $want["$($m[0]).bin"]) { Fail "The firmware module $($m[0]) isn't the one this build was made from (firmware 4.93)." }
        Py "$root\recomp\module.py", "$root\work\firmware\$($m[0])", "$root\generated\$($m[2])", $m[3] | Out-Null
    }
    # The SPU code the game runs, compiled: every block is read from your own files at the place tools\spu_blocks.idx
    # gives and checked against its fingerprint (blocks recorded on this PC later are added to them by spu_gen.py).
    if (-not (Test-Path "$root\generated\spu\spu_index.cpp")) {
        New-Item -ItemType Directory -Force "$root\run" | Out-Null
        Py "$root\tools\spu_extract.py", "blocks", "$root\work\self\EMAIN-1.22.elf", "$Files\libsre.prx", "$root\tools\spu_blocks.idx", "$root\run\spu_blocks.txt" | Out-Null
        Py "$root\tools\spu_gen.py" | Out-Null
    }

    Step 3 "Finding the game's functions (a few minutes)"
    Py "$root\tools\elf_survey.py", "$root\work\self\EMAIN-1.22.elf", "$root\analysis\phase1" | Out-Null
    Py "-c", "import sys; sys.path.insert(0, r'$root\recomp'); sys.argv=['x', r'$root\work\self\EMAIN-1.22.elf', r'$root\analysis\phase1', r'$root\analysis\phase2\functions.json', r'$root\recomp\extra_starts.txt']; import ppu_analyze; ppu_analyze.main()" | Out-Null

    Step 4 "Translating the game to C++ (a few minutes)"
    Py "-c", "import sys; sys.path.insert(0, r'$root\recomp'); sys.argv=['x', r'$root\work\self\EMAIN-1.22.elf', r'$root\analysis\phase2\functions.json', r'$root\generated\ppu']; import ppu_gen; ppu_gen.main()" | Out-Null

    Step 5 "Applying the patches"
    foreach ($line in Get-Content "$root\tools\patches.txt") {
        $p = ($line -replace '#.*$', '').Trim() -split '\s+'
        if ($p.Count -lt 2) { continue }
        $f = "$root\generated\ppu\$($p[1])"
        Py "$root\tools\$($p[0])", $f, $f | Out-Null
    }

    Step 6 "Compiling GT6.exe (the longest part)"
    if (-not $env:GT6_MARCH) { $env:GT6_MARCH = "native" }  # built for this PC's own processor
    Py "$root\tools\gen_ninja.py" | Out-Null
    Push-Location "$root\build"
    try {
        & "$root\toolchain\ninja.exe" -j $Jobs | ForEach-Object {
            if ($_ -match '^\[(\d+)/(\d+)\]') { [Console]::Out.WriteLine("compile $($Matches[1]) $($Matches[2])"); [Console]::Out.Flush() }
            elseif ($_ -match 'error|FAILED') { [Console]::Out.WriteLine("log $_") }
        }
        $code = $LASTEXITCODE
    } finally { Pop-Location }
    if ($code) { Fail "Compiling failed (ninja exit $code). The lines above say where." }

    Step 7 "Done"
    if (-not (Test-Path "$root\build\GT6.exe")) { Fail "The compiler finished but build\GT6.exe isn't there." }
    [Console]::Out.WriteLine("done $root\build\GT6.exe")
    exit 0
} catch {
    Fail "$($_.Exception.Message)"
}
