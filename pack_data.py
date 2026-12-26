"""Build the private random-access game data file, indexed by the matching APK."""
import hashlib
import os
from pathlib import Path
import shutil
import sys
import re
ROOT = Path(__file__).resolve().parent
NATIVE = ROOT.parent / 'NativeJP'
GAME = NATIVE / 'work/ACFA'
DISC = Path((GAME / 'config/disc_root.txt').read_text(encoding='utf-8').strip())
OUT = ROOT / '平板安装'
ASSETS = ROOT / 'assets'
OUT.mkdir(exist_ok=True)
ASSETS.mkdir(exist_ok=True)
magic = b'ACFA-ANDROID-BLJM55005-V1\n'
pack = OUT / 'ACFA-JP.acfadata'
index = ASSETS / 'index.tsv'
def rawfiles():
    files = [DISC/'PS3_DISC.SFB'] + sorted(p for p in (DISC/'PS3_GAME').rglob('*') if p.is_file())
    paths = set()
    for p in files:
        name = p.relative_to(DISC).as_posix()
        if any(c in name for c in '\r\n\t') or name.lower() in paths:
            raise RuntimeError('Ambiguous file: '+name)
        paths.add(name.lower())
        yield name,p
def generate():
    rows = []
    total = sum(p.stat().st_size for name,p in rawfiles())
    temp = pack.with_suffix('.building')
    if shutil.disk_usage(OUT).free < total+1024**3: raise RuntimeError('Insufficient free space')
    with temp.open('wb') as f:
        f.write(b'\x00'*128)
        for i,(name,p) in enumerate(rawfiles()):
            offset = f.tell()
            h = hashlib.sha256()
            with p.open('rb') as g:
                while buf:=g.read(4<<20):
                    f.write(buf)
                    h.update(buf)
            rows.append(f'{offset}\t{f.tell()-offset}\t{h.hexdigest()}\t{name}\n')
            if i%1000==0: print(i,'files', f.tell(),flush=True)
        size=f.tell()
        data=''.join(rows).encode()
        hdr=(magic+hashlib.sha256(data).hexdigest().encode()+b'\n'+str(size).encode()+b'\n').ljust(128,b'\x00')
        f.seek(0)
        f.write(hdr)
        f.flush()
        os.fsync(f.fileno())
    with temp.open('rb') as f:
        assert f.read(128)==hdr
        for line in rows:
            off,count,digest,path=line.rstrip('\n').split('\t')
            assert f.tell()==int(off)
            remain=int(count)
            h=hashlib.sha256()
            while remain:
                buf=f.read(min(remain,4<<20))
                if not buf: raise EOFError(path)
                h.update(buf)
                remain-=len(buf)
            if h.hexdigest()!=digest: raise RuntimeError('Check failed: '+path)
        assert f.read(1)==b''
    temp.replace(pack)
    index.write_bytes(data)
    (ASSETS/'pack.hdr').write_bytes(hdr)
    print(f'{len(rows)} files verified, {size:,} bytes, {pack}')
def prepare_boot():
    expected=dict(re.findall(r'\{"([^"]+)", "([0-9a-f]+)"\}',(NATIVE/'build/ReleaseACFA/version/jp_images.inc').read_text()))
    assert len(expected)==11
    files={n:(GAME/'game/BLJM55005'/n).read_bytes() for n in expected}
    for n in files:
        assert hashlib.sha256(files[n]).hexdigest()==expected[n]
    files['flash/sys/external/flashATRAC.pic']=(GAME/'game/dev_flash/sys/external/flashATRAC.pic').read_bytes()
    files['disc/PS3_GAME/PARAM.SFO']=(DISC/'PS3_GAME/PARAM.SFO').read_bytes()
    with (DISC/'PS3_GAME/USRDIR/EBOOT.BIN').open('rb') as f:
        files['identity.bin']=f.read(4096)
    seed=ASSETS/'boot/pairs04.bin'
    if seed.exists():files['pairs04.bin']=seed.read_bytes()
    with (ASSETS/'boot.tsv').open('w',encoding='utf-8',newline='\n') as f:
        for name,data in files.items():
            p=ASSETS/'boot'/name
            p.parent.mkdir(parents=True,exist_ok=True)
            p.write_bytes(data)
            print(hashlib.sha256(data).hexdigest(),name,sep='\t',file=f)
if __name__=='__main__':
    prepare_boot()
    if '--boot-only' not in sys.argv: generate()
