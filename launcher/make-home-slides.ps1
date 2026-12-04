# Writes home_slides.rc and home_slides.inc from the pictures in home_slides\ (run it after adding or removing one).
# File names are <car folder>__<picture>.jpg; the part before "__" picks the caption shown on the Home page.
$ErrorActionPreference = "Stop"
$captions = @{
    "castrol_mugen_nsx_16"         = "Castrol Mugen NSX #16"
    "castrol_toms_supra_36"        = "Castrol TOM'S Supra #36"
    "pennzoil_nismo_skyline_r34_1" = "Pennzoil Nismo Skyline GT-R #1"
    "re_amemiya_rx7_gt300_7"       = "RE Amemiya RX-7 #7"
}
$files = Get-ChildItem "$PSScriptRoot\home_slides" -Filter *.jpg | Sort-Object Name
$rc = @("// Made by make-home-slides.ps1: the Home page's pictures (100 on) and the title's font (4).", '4 RCDATA "fonts/Michroma-Regular.ttf"')
$inc = @("// Made by make-home-slides.ps1: the Home page's pictures, resource 100 on, in this order.", "const wchar_t* const kSlideCaptions[] = {")
$id = 100
foreach ($f in $files) {
    $car = ($f.BaseName -split "__")[0]
    $cap = $captions[$car]
    if (-not $cap) { $cap = "" }
    $rc += "$id RCDATA `"home_slides/$($f.Name)`""
    $inc += "    L`"$cap`","
    $id++
}
$inc += "};"
Set-Content "$PSScriptRoot\home_slides.rc" $rc -Encoding ascii
Set-Content "$PSScriptRoot\home_slides.inc" $inc -Encoding ascii
"$($files.Count) pictures"
