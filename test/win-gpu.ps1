param([ValidateSet('start','adb','stop','status')][string]$Action='status')
$ErrorActionPreference='Stop'
$root=[IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../build/gpu-sdk'))
$state="$root/bench"
$env:ANDROID_AVD_HOME="$state/avd"
$env:ANDROID_USER_HOME="$state/home"
$env:ANDROID_EMULATOR_HOME="$state/home"
$env:ANDROID_HOME=$env:ANDROID_SDK_ROOT=$root
$env:ANDROID_ADB_SERVER_PORT='16587'
$env:ADB_SERVER_SOCKET='tcp:16587'
$env:ADB_MDNS_AUTO_CONNECT='0'
$env:ADB_LOCAL_TRANSPORT_MAX_PORT='5554'
$env:ADB_VENDOR_KEYS=$null
$env:ANDROID_SDK_HOME=$state
$env:QEMU_AUDIO_DRV='none'
$avd="$state/avd/fa_gpu.avd"
$serial='emulator-5582'
$adb="$root/platform-tools/adb.exe"
if($Action -eq 'start'){
    $listening=Get-NetTCPConnection -State Listen | Where-Object { $_.LocalPort -in 16587,5582,5583 }
    if($listening){throw 'The ACFA test ports are already busy'}
    foreach($path in @($avd,$env:ANDROID_USER_HOME)){[void][IO.Directory]::CreateDirectory($path)}
    $abs=[IO.Path]::GetFullPath($avd)
    "avd.ini.encoding=UTF-8`npath=$abs`ntarget=android-30" | Set-Content "$state/avd/fa_gpu.ini" -Encoding ascii
    @'
AvdId=fa_gpu
avd.ini.displayname=fa_gpu
avd.ini.encoding=UTF-8
abi.type=x86_64
hw.cpu.arch=x86_64
hw.cpu.ncore=6
hw.ramSize=6144
hw.keyboard=yes
hw.dPad=no
hw.lcd.width=1920
hw.lcd.height=1080
hw.lcd.density=360
hw.gpu.enabled=yes
hw.gpu.mode=host
hw.camera.back=none
hw.camera.front=none
hw.audioInput=no
hw.audioOutput=no
hw.sdCard=no
hw.gps=no
hw.battery=yes
showDeviceFrame=no
disk.dataPartition.size=28G
vm.heapSize=512
fastboot.forceColdBoot=yes
image.sysdir.1=system-images/android-30/google_apis/x86_64/
PlayStore.enabled=false
tag.id=google_apis
tag.display=Google APIs
'@ | Set-Content "$avd/config.ini" -Encoding ascii
    & $adb --one-device fa-no-usb start-server
    if($LASTEXITCODE){throw 'adb start'}
    $p=Start-Process -WindowStyle Hidden -FilePath "$root/emulator/emulator.exe" -WorkingDirectory $state -ArgumentList '-avd fa_gpu -port 5582 -accel on -memory 6144 -cores 6 -gpu host -feature GLESDynamicVersion -no-window -audio none -no-snapshot -no-boot-anim -no-metrics -no-sim -no-passive-gps -camera-front none -camera-back none' -RedirectStandardOutput "$state/emulator.log" -RedirectStandardError "$state/err.log" -PassThru
    $p.Id | Set-Content "$state/last-pid"
    Write-Host "GPU AVD process $($p.Id)"
    exit 0
}
if($Action -eq 'adb'){
    & $adb -s $serial @args
    exit $LASTEXITCODE
}
if($Action -eq 'stop'){
    if((& $adb -s $serial emu avd name |Select-Object -First 1).Trim() -ne 'fa_gpu'){throw 'Unknown emulator'}
    & $adb -s $serial emu kill
    Start-Sleep -Seconds 3
    & $adb kill-server
    exit $LASTEXITCODE
}
& $adb -s $serial shell 'getprop sys.boot_completed; getprop ro.product.cpu.abilist64; getprop ro.dalvik.vm.native.bridge; getprop ro.opengles.version; df -h /data /sdcard; dumpsys SurfaceFlinger | grep GLES | head -1'


