# Recreate the isolated benchmark environment on this workstation. No change
# to existing Android SDKs or AVDs. Run in PowerShell 7 under AndroidFA.
$ErrorActionPreference='Stop'
. "$PSScriptRoot/../env.ps1"
$dest=Join-Path $PWD 'build/gpu-sdk'
$image='system-images/android-30/google_apis/x86_64'
if(Test-Path -LiteralPath $dest){throw "ACFA benchmark SDK already exists: $dest"}
$member=Join-Path $dest $image
[void][IO.Directory]::CreateDirectory($member)
$pkg=Join-Path $dest 'emulator.zip'
curl.exe -LfsS --max-time 240 --retry 2 -o $pkg https://dl.google.com/android/repository/emulator-windows_x64-16970787.zip
if($LASTEXITCODE -or (Get-FileHash $pkg).Hash -ne 'D069EAB462EA1DA4A18E21B0887C4F95EA240FFBA26A1760DB056A6F1B0C0338'){throw 'Emulator archive validation failed'}
& $py -m zipfile -e $pkg $dest
if($LASTEXITCODE){throw 'Emulator extraction failed'}
Copy-Item -LiteralPath "$sdk/platform-tools" -Destination $dest -Recurse
$wslDistro = if ($env:ACFA_WSL_DISTRO) { $env:ACFA_WSL_DISTRO } else { 'Debian' }
$wslSdk = if ($env:ACFA_WSL_ANDROID_SDK) { $env:ACFA_WSL_ANDROID_SDK } else { '$HOME/android-sdk' }
$linuxPath=(& wsl.exe -d $wslDistro --exec /usr/bin/wslpath -a $member).Trim()
if($LASTEXITCODE -or !$linuxPath){throw 'WSL destination path unavailable'}
wsl.exe -d $wslDistro --exec /bin/bash -lc "cp -r \"$wslSdk/$image/.\" \"$linuxPath/\""
if($LASTEXITCODE){throw 'Could not copy image'}
& "$dest/emulator/emulator.exe" -accel-check
