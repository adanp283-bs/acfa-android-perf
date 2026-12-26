"""Remove this project's disposable emulator only after its service has exited."""
import os
from pathlib import Path
import shutil
import subprocess

sandbox=Path('/var/tmp/acfa-jp-avd-01a28f7f')
marker=sandbox/'.acfa-jp-test'
unit='acfa-jp-avd-01a28f7f.service'
if __name__=='__main__':
    if not sandbox.exists():
        raise SystemExit('No temporary ACFA emulator data')
    if sandbox.resolve(strict=True)!=sandbox or sandbox.is_symlink() or sandbox.stat().st_uid!=os.getuid():
        raise SystemExit('Unexpected directory')
    if marker.is_symlink() or not marker.is_file() or marker.stat().st_uid!=os.getuid():
        raise SystemExit('Missing ACFA project marker')
    status=subprocess.check_output(['systemctl','show',unit,'--property=ActiveState','--property=MainPID'],text=True)
    if set(status.splitlines())!={'MainPID=0','ActiveState=inactive'} or not shutil.rmtree.avoids_symlink_attacks:
        raise SystemExit('Not safe to remove the temporary ACFA emulator')
    shutil.rmtree(sandbox)
    print('Temporary emulator data removed',not sandbox.exists())
