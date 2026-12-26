param([switch]$SkipNative,[switch]$TestOnly,[switch]$EmulatorX86)
$ErrorActionPreference="Stop"
. "$PSScriptRoot/env.ps1"
function Confirm-ACFAStep([string]$step){if($LASTEXITCODE -ne 0){throw "$step failed ($LASTEXITCODE)"}}
$abi=if($EmulatorX86){'x86_64'}else{'arm64-v8a'}
$nativeBuild=if($EmulatorX86){'build-x86'}else{'build'}
$name=if($EmulatorX86){'ACFA-Perf-0.13-x86_64.apk'}else{'ACFA-Perf-0.13-arm64.apk'}
if (!$SkipNative) {
  & $py -X utf8 make_ids.py
  Confirm-ACFAStep "Module list"
  if($EmulatorX86){
    $env:ACFA_NDK=$ndk
    cmake -G Ninja -S . -B build-x86 "-DCMAKE_TOOLCHAIN_FILE=$PWD/cross.cmake" "-DCMAKE_MAKE_PROGRAM=$((Get-Command ninja.exe).Source)" -DACFA_ANDROID_ABI=x86_64 -DCMAKE_BUILD_TYPE=Release
    Confirm-ACFAStep "Emulator configure"
  } else {Initialize-ACFABuild}
  ninja -C $nativeBuild -j 6 acfa
  Confirm-ACFAStep "Native library"
}
$stage=if($TestOnly){"$nativeBuild/debug"}else{"$nativeBuild/apk"}
$debugOption=@()
if ($TestOnly) { $debugOption+='--debug-mode' }
@("$stage/classes","$stage/dex","assets/licenses","平板安装") | ForEach-Object { [void][IO.Directory]::CreateDirectory([IO.Path]::Combine($PSScriptRoot,$_)) }
Copy-Item -LiteralPath LICENSE-AC4 -Destination assets/licenses/AC4-Port.txt
Copy-Item -LiteralPath LICENSE -Destination assets/licenses/ACFA-Port.txt
Copy-Item -LiteralPath third_party/sse2neon/LICENSE -Destination assets/licenses/sse2neon.txt
llvm-strip --strip-unneeded -o "$stage/libacfa.so" "$nativeBuild/libacfa.so"
Confirm-ACFAStep "Strip"
& "$bt/aapt2.exe" compile --dir res -o "$stage/res.zip"
Confirm-ACFAStep "Resources"
& "$bt/aapt2.exe" link @debugOption -I $jar --manifest AndroidManifest.xml -A assets -o "$stage/app.zip" --min-sdk-version 30 --target-sdk-version 35 "$stage/res.zip"
Confirm-ACFAStep "Android resources"
$src=@(Get-ChildItem -Recurse -File -Path java -Filter '*.java'|ForEach-Object FullName)
& "$env:JAVA_HOME/bin/javac.exe" --release 11 -encoding UTF-8 -classpath $jar -d "$stage/classes" @src
Confirm-ACFAStep "Java compile"
& "$env:JAVA_HOME/bin/jar.exe" cf "$stage/game.jar" -C "$stage/classes" .
Confirm-ACFAStep "Java archive"
& "$bt/d8.bat" --lib $jar --min-api 30 --output "$stage/dex" "$stage/game.jar"
Confirm-ACFAStep "DEX"
& $py -X utf8 package.py "$stage" "$abi"
Confirm-ACFAStep "Package"
& "$bt/zipalign.exe" -f -P 16 4 "$stage/unaligned.apk" "$stage/aligned.apk"
Confirm-ACFAStep "Alignment"
$key="build/ACFA-local.p12"
$pw="build/ACFA-local.pw"
if(!(Test-Path $key)){
    [IO.File]::WriteAllText((Join-Path $PSScriptRoot $pw),[guid]::NewGuid().ToString("N"))
    & "$env:JAVA_HOME/bin/keytool.exe" -genkeypair -keystore $key -storetype PKCS12 -storepass:file $pw -alias acfa -keyalg RSA -keysize 3072 -validity 10000 -dname "CN=ACFA Android Local" -noprompt
    Confirm-ACFAStep "Local key"
}
& "$bt/apksigner.bat" sign --ks $key --ks-pass "file:$pw" --v4-signing-enabled false --out "$stage/$name" "$stage/aligned.apk"
Confirm-ACFAStep "APK signature"
& "$bt/apksigner.bat" verify --verbose "$stage/$name"
Confirm-ACFAStep "Verify"
& "$bt/zipalign.exe" -c -P 16 4 "$stage/$name"
Confirm-ACFAStep "Verify alignment"
if($TestOnly) { Write-Host "Built emulator test package in $stage"; return }
$out=if($EmulatorX86){"模拟器测试"}else{"平板安装"}
[void][IO.Directory]::CreateDirectory([IO.Path]::Combine($PSScriptRoot,$out))
Copy-Item -LiteralPath "$stage/$name" -Destination "$out/$name"
if($EmulatorX86){
  $digest=(Get-FileHash -LiteralPath "$out/$name").Hash.ToLowerInvariant()
  "$digest  $name" |Set-Content -Encoding ASCII -LiteralPath "$out/SHA256.txt"
}
Get-Item -LiteralPath "$out/$name" | Select-Object FullName, Length
