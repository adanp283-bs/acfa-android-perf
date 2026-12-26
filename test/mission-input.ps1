# Start during the first TUTORIAL 01 load in a fresh game process.
# The official build cannot be read with run-as. Use -TestOnly.
param([Parameter(Mandatory)][ValidatePattern('^[a-zA-Z0-9_-]+$')][string]$Name,
      [switch]$EmulatorX86)
$ErrorActionPreference='Stop'
$adb="$PSScriptRoot/win-gpu.ps1"
$log="$PSScriptRoot/../build/$Name.log"
$shot="$PSScriptRoot/$Name.png"
if((Test-Path -LiteralPath $log) -or (Test-Path -LiteralPath $shot)){throw "Use a new run name"}
if((& $adb adb emu avd name | Select-Object -First 1).Trim() -ne 'fa_gpu'){throw 'Wrong emulator'}
$pkg='dev.glint.acfajp.perf'
$gamePid=(& $adb adb shell "pidof ${pkg}:game" | Out-String).Trim()
if($gamePid -notmatch '^\d+$'){throw 'Launch the game first'}
function Confirm-FAForeground {
    $focus=(& $adb adb shell 'dumpsys window | grep mCurrentFocus' | Out-String)
    if($focus -notmatch 'dev\.glint\.acfajp\.perf/.+GameActivity'){throw 'Test app not in foreground'}
    if((& $adb adb shell "pidof ${pkg}:game" | Out-String).Trim() -ne $gamePid){throw 'Game process changed'}
}
function Wait-FAFlipWindow([int]$count){
    $cmd='run-as dev.glint.acfajp.perf sh -c ''for i in $(seq 1 240); do n=$(grep -c "mission display" files/logs/acfa.log); if [ "$n" -ge COUNT ]; then echo "$n"; exit 0; fi; sleep .5; done; exit 2'''
    $seen=(& $adb adb shell ($cmd.Replace('COUNT',"$count")) | Out-String).Trim()
    if($LASTEXITCODE -or $seen -notmatch '^\d+$'){throw 'Missing mission log or timeout'}
    return [int]$seen
}
Confirm-FAForeground
$before=if($EmulatorX86){9}else{12}
$after=if($EmulatorX86){29}else{18}
$abi=if($EmulatorX86){'x86_64'}else{'arm64-v8a'}
if((& $adb adb shell "run-as $pkg head -c 16000 files/logs/acfa.log" | Out-String) -notmatch "$abi .+1080p"){throw 'Wrong build or resolution'}
if((Wait-FAFlipWindow $before) -ne $before){throw 'Missed input start'}
Confirm-FAForeground
if(!(& $adb adb shell "run-as $pkg grep TutorialScene files/logs/acfa.log")){throw 'Not in tutorial'}
# No screencap while counting the compared frames.
Write-Output "Moving after $before windows"
$inputs=@(
 'input swipe 216 775 216 694 2101','sleep .7',
 'input swipe 216 775 216 695 2280','sleep .6',
 'input swipe 216 775 216 695 2030','sleep .7',
 'input swipe 290 867 383 867 1320','sleep .45',
 'input swipe 155 867 39 867 1260','sleep .72',
 'input swipe 283 867 384 867 1250','sleep .8',
 'input swipe 216 775 216 691 2380','sleep .65'
)
& $adb adb shell ($inputs -join ' && ')
if($LASTEXITCODE){throw 'Movement failed'}
$seen=Wait-FAFlipWindow $after
Confirm-FAForeground
Start-Sleep -Milliseconds 350
& $adb adb shell "run-as $pkg cat files/logs/acfa.log" | Set-Content -LiteralPath $log -Encoding UTF8
if($LASTEXITCODE){throw 'Log retrieval failed'}
& $adb adb shell 'screencap -p /data/local/tmp/fa-end.png'
if($LASTEXITCODE){throw 'Screenshot failed'}
& $adb adb pull /data/local/tmp/fa-end.png $shot
if($LASTEXITCODE){throw 'Screenshot retrieval failed'}
Write-Output "Finished $seen windows, $log"
