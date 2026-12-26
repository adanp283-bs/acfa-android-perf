$ErrorActionPreference='Stop'
Set-Location $PSScriptRoot
if (Test-Path "$PSScriptRoot/env.local.ps1") { . "$PSScriptRoot/env.local.ps1" }
if (Test-Path "$PSScriptRoot/../NativeJP/AC4-Port/tools/env.ps1") { . "$PSScriptRoot/../NativeJP/AC4-Port/tools/env.ps1" }
$ndk = if ($env:ANDROID_NDK_HOME) { $env:ANDROID_NDK_HOME } elseif ($env:ANDROID_NDK_ROOT) { $env:ANDROID_NDK_ROOT } else { throw 'Set ANDROID_NDK_HOME (or create env.local.ps1)' }
$sdk = if ($env:ANDROID_SDK_ROOT) { $env:ANDROID_SDK_ROOT } elseif ($env:ANDROID_HOME) { $env:ANDROID_HOME } else { throw 'Set ANDROID_SDK_ROOT (or create env.local.ps1)' }
if (!$env:JAVA_HOME) {
  $javac = Get-Command javac -ErrorAction SilentlyContinue
  if ($javac) { $env:JAVA_HOME = Split-Path (Split-Path $javac.Source -Parent) -Parent }
}
$ndkBin = "$ndk/toolchains/llvm/prebuilt/windows-x86_64/bin"
$javaBin = if ($env:JAVA_HOME) { "$env:JAVA_HOME/bin;" } else { '' }
$env:PATH = "$javaBin$ndkBin;$env:PATH"
$bt = "$sdk/build-tools/35.0.0"
$jar = "$sdk/platforms/android-35/android.jar"
$py = if (Test-Path "$HOME/.cache/codex-runtimes/codex-primary-runtime/dependencies/python/python.exe") {
  "$HOME/.cache/codex-runtimes/codex-primary-runtime/dependencies/python/python.exe"
} else {
  'python'
}
function Initialize-ACFABuild {
  $env:ACFA_NDK = $ndk
  cmake -G Ninja -S . -B build "-DCMAKE_TOOLCHAIN_FILE=$PSScriptRoot/cross.cmake" "-DCMAKE_MAKE_PROGRAM=$((Get-Command ninja.exe).Source)" -DCMAKE_BUILD_TYPE=Release
  if ($LASTEXITCODE) { throw 'NDK configure failed' }
}
