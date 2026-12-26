#!/bin/bash
# Disposable Android 11 AVD for this workspace.
set -euo pipefail
umask 077
state=/var/tmp/acfa-jp-avd-01a28f7f
sdk="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/android-sdk}}"
image=system-images/android-30/google_apis/x86_64
name=acfa_jp_01a28f7f
export HOME="$state/home" ANDROID_USER_HOME="$state/home/.android"
export ANDROID_EMULATOR_HOME="$ANDROID_USER_HOME" ANDROID_AVD_HOME="$ANDROID_USER_HOME/avd"
export ANDROID_HOME="$sdk" ANDROID_SDK_ROOT="$sdk"
export XDG_RUNTIME_DIR="$state/run" XDG_CACHE_HOME="$state/cache" XDG_CONFIG_HOME="$state/conf" TMPDIR="$state/tmp"
export ANDROID_ADB_SERVER_PORT=16587 ADB_SERVER_SOCKET=tcp:16587
export ADB_MDNS_AUTO_CONNECT=0 ADB_LOCAL_TRANSPORT_MAX_PORT=5554
export QT_QPA_PLATFORM=offscreen QEMU_AUDIO_DRV=none
unset DISPLAY WAYLAND_DISPLAY PULSE_SERVER ADB_VENDOR_KEYS
avd="$ANDROID_AVD_HOME/$name.avd"
adb="$sdk/platform-tools/adb"
serial=emulator-5582
if [[ "$1" == prepare ]]; then
  [[ -x "$adb" && -x "$sdk/emulator/emulator" && -f "$sdk/$image/system.img" ]]
  if ! mkdir -m700 "$state" 2>/dev/null; then
    [[ -O "$state" && ! -L "$state" && -f "$state/.acfa-jp-test" ]] || exit 2
  else
    touch "$state/.acfa-jp-test"
  fi
  mkdir -p "$HOME" "$avd" "$XDG_RUNTIME_DIR" "$XDG_CACHE_HOME" "$XDG_CONFIG_HOME" "$TMPDIR"
  cat > "$ANDROID_AVD_HOME/$name.ini" <<EOF
avd.ini.encoding=UTF-8
path=$avd
target=android-30
EOF
  cat > "$avd/config.ini" <<EOF
AvdId=$name
avd.ini.displayname=$name
avd.ini.encoding=UTF-8
abi.type=x86_64
hw.cpu.arch=x86_64
hw.cpu.ncore=4
hw.ramSize=4096
hw.keyboard=yes
hw.dPad=no
hw.lcd.width=1280
hw.lcd.height=720
hw.lcd.density=240
hw.gpu.enabled=yes
hw.gpu.mode=swangle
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
image.sysdir.1=$image/
PlayStore.enabled=false
tag.id=google_apis
tag.display=Google APIs
EOF
  exit 0
fi
[[ -O "$state" && ! -L "$state" && -f "$state/.acfa-jp-test" ]]
# All further commands must run inside this instance's private network.
[[ $(/usr/sbin/ip -o link show | cut -d: -f2) == ' lo' ]]
case "$1" in
  start)
    cd "$state"
    exec > "$state/emulator.log" 2>&1
    [[ -r /dev/kvm && -w /dev/kvm && ! -d /dev/bus/usb ]]
    mkdir -p /tmp/android-adan
    "$adb" --one-device acfa-jp-no-usb start-server
    # Emulator 37.4.4 exposes GLES 3.1 via ANGLE on lavapipe. Its legacy
    # direct swiftshader GLES backend is limited to GLES 3.0.
    exec "$sdk/emulator/emulator" -avd "$name" -port 5582 -accel on \
      -memory 4096 -cores 4 -gpu swangle -no-window -no-qt -audio none \
      -no-snapshot -no-boot-anim -no-metrics -no-sim -no-passive-gps \
      -camera-front none -camera-back none -no-nested-warnings
    ;;
  adb)
    shift
    exec "$adb" -s "$serial" "$@"
    ;;
  status)
    "$adb" -s "$serial" get-state
    "$adb" -s "$serial" shell 'getprop sys.boot_completed; getprop ro.product.cpu.abilist64; getprop ro.dalvik.vm.native.bridge; getprop ro.opengles.version; df -h /data /sdcard'
    ;;
  *) exit 2 ;;
esac
