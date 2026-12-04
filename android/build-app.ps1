# Builds the Android app (android\out\GT6TrackEditor.apk) with only a JDK and Google's Android build tools, debug signed.
# Needs android\tools\jdk (a JDK) and android\tools\sdk (build-tools 34.0.0, platforms\android-34): not in this repository.
$r = $PSScriptRoot
$sdk = "$r\tools\sdk"; $bt = "$sdk\build-tools\34.0.0"; $jar = "$sdk\platforms\android-34\android.jar"
$env:JAVA_HOME = "$r\tools\jdk"; $env:Path = "$env:JAVA_HOME\bin;$env:Path"
$out = "$r\out"
$name = 'GT6TrackEditor.apk'
$gen = "$out\gen"; $cls = "$out\classes"
Remove-Item $out -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $gen, $cls, "$out\dex", "$out\assets" | Out-Null
# The page. The clean app gets its map data from the PC at run time.
Copy-Item "$r\..\editor\index.html", "$r\..\editor\tedgen.js" "$out\assets"
$res = "$r\app\res"

& "$bt\aapt2.exe" compile --dir $res -o "$out\res.zip"
if ($LASTEXITCODE) { throw 'aapt2 compile failed' }
& "$bt\aapt2.exe" link -o "$out\base.apk" -I $jar --manifest "$r\app\AndroidManifest.xml" -A "$out\assets" --java $gen --min-sdk-version 26 --target-sdk-version 34 "$out\res.zip"
if ($LASTEXITCODE) { throw 'aapt2 link failed' }

$src = @(Get-ChildItem "$r\app\src" -Recurse -Filter *.java | ForEach-Object FullName) + @(Get-ChildItem $gen -Recurse -Filter *.java | ForEach-Object FullName)
& javac -Xlint:-options --release 8 -classpath $jar -d $cls @src
if ($LASTEXITCODE) { throw 'javac failed' }
$classes = Get-ChildItem $cls -Recurse -Filter *.class | ForEach-Object FullName
& "$bt\d8.bat" --release --min-api 26 --lib $jar --output "$out\dex" @classes
if ($LASTEXITCODE) { throw 'd8 failed' }

Add-Type -AssemblyName System.IO.Compression.FileSystem
Copy-Item "$out\base.apk" "$out\unaligned.apk"
$z = [IO.Compression.ZipFile]::Open("$out\unaligned.apk", 'Update')
[void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z, "$out\dex\classes.dex", 'classes.dex')
$z.Dispose()
& "$bt\zipalign.exe" -f 4 "$out\unaligned.apk" "$out\aligned.apk"
if ($LASTEXITCODE) { throw 'zipalign failed' }

$key = "$r\debug.keystore"
if (-not (Test-Path $key)) { cmd /c "keytool -genkeypair -keystore `"$key`" -storepass android -keypass android -alias debug -keyalg RSA -keysize 2048 -validity 10000 -dname `"CN=GT6 Track Editor debug`" 2>nul" }
& "$bt\apksigner.bat" sign --ks $key --ks-pass pass:android --key-pass pass:android --out "$out\$name" "$out\aligned.apk"
if ($LASTEXITCODE) { throw 'apksigner failed' }
"Built $out\$name, $((Get-Item "$out\$name").Length) bytes"
