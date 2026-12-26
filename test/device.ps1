# Run from PowerShell 7. Each adb command is restricted to the private emulator.
# .\device.ps1 start | status | log | stop
# .\device.ps1 adb shell getprop sys.boot_completed
param([ValidateSet('start','status','log','adb','stop')][string]$Action='status')
$ErrorActionPreference = 'Stop'
$unit = 'acfa-jp-avd-01a28f7f.service'
$stateDir = '/var/tmp/acfa-jp-avd-01a28f7f'
$helper = '/mnt/d/AC/AndroidFA/test/headless.sh'
$wsl = "$env:WINDIR\System32\wsl.exe"
$normal = '-d','Debian','-u','adan','--exec'
$admin = '-d','Debian','-u','root','--exec'
$processId = & $wsl @normal /usr/bin/systemctl show $unit --property=MainPID --value
if ($Action -eq 'log') {
    & $wsl @normal /usr/bin/tail -n 80 "$stateDir/emulator.log"
    exit $LASTEXITCODE
}
if ($Action -eq 'start') {
    if ([int]$processId -gt 1) { Write-Host 'AVD already started.'; exit 0 }
    & $wsl @normal /bin/bash $helper prepare
    if ($LASTEXITCODE) { throw 'Could not prepare the isolated ACFA test AVD.' }
    # KVM is granted to this transient unprivileged process only. All SDK
    # paths are read-only and its only network interface is loopback.
    $launch = $admin + @('/usr/bin/systemd-run','--wait','--collect',"--unit=$unit",
        '--property=User=adan','--property=Group=adan','--property=SupplementaryGroups=kvm',
        '--property=NoNewPrivileges=yes','--property=PrivateNetwork=yes',
        '--property=ProtectSystem=strict','--property=TemporaryFileSystem=/tmp:rw,mode=1777',
        "--property=ReadWritePaths=$stateDir",'--property=RuntimeMaxSec=2h',
        '--property=TimeoutStopSec=20','--property=KillMode=mixed',
        '/bin/bash',$helper,'start')
    $p = Start-Process -FilePath $wsl -WindowStyle Hidden -ArgumentList $launch -PassThru
    Start-Sleep -Seconds 2
    if ($p.HasExited) { throw 'The test service exited. Inspect device.ps1 log.' }
    Write-Host 'The ACFA test AVD is booting. Check device.ps1 status.'
    exit 0
}
if ($Action -eq 'stop') {
    if ([int]$processId -gt 1) { & $wsl @admin /usr/bin/systemctl stop $unit }
    exit 0
}
if ([int]$processId -le 1) { throw 'The ACFA test AVD is stopped.' }
# Enter only the network namespace, then drop privileges before executing
# any project code. Files passed to adb must use Linux (/mnt/d/...) paths.
& $wsl @admin /usr/bin/nsenter --target $processId --net -- /usr/bin/setpriv --reuid=adan --regid=adan --clear-groups --no-new-privs /bin/bash $helper $Action @args
exit $LASTEXITCODE
