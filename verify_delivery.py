"""Check all APK entries and compare the packaged native code to the tested one."""
from pathlib import Path
import hashlib
import zipfile
import struct
root=Path(__file__).resolve().parent
disc=root/'平板安装/ACFA-JP.acfadata'
def sha(p):
    with p.open('rb') as f:
        return hashlib.file_digest(f,'sha256').hexdigest()
def verify(x86=False):
    out=root/('模拟器测试' if x86 else '平板安装')
    build=root/('build-x86' if x86 else 'build')
    abi='x86_64' if x86 else 'arm64'
    native_dir='x86_64' if x86 else 'arm64-v8a'
    machine=62 if x86 else 183
    version='0.13'
    apk=out/f'ACFA-Perf-{version}-{abi}.apk'
    with zipfile.ZipFile(apk) as z:
        assert z.testzip() is None
        assert len(z.namelist())==len(set(z.namelist()))
        with disc.open('rb') as f:
            hdr=f.read(128)
        assert hdr==z.read('assets/pack.hdr')
        _,ref,size,_=hdr.split(b'\n')
        index=z.read('assets/index.tsv')
        assert hashlib.sha256(index).hexdigest()==ref.decode()
        assert disc.stat().st_size==int(size)
        pos=128
        for row in index.decode().splitlines():
            offset,n,digest,name=row.split('\t')
            assert pos==int(offset) and len(digest)==64
            pos+=int(n)
        assert pos==int(size)
        for row in z.read('assets/boot.tsv').decode().splitlines():
            h,name=row.split('\t')
            assert hashlib.sha256(z.read('assets/boot/'+name)).hexdigest()==h
        native=f'lib/{native_dir}/libacfa.so'
        info=z.getinfo(native)
        with apk.open('rb') as f:
            f.seek(info.header_offset+26)
            a,b=struct.unpack('<HH',f.read(4))
            assert (info.header_offset+30+a+b)%16384==0
        lib=z.read(native)
        assert lib[:6]==b'\x7fELF\x02\x01' and int.from_bytes(lib[18:20],'little')==machine
        # ELF64 little-endian program headers, independent of ZIP entry alignment.
        assert len(lib)>=64
        phoff,=struct.unpack_from('<Q',lib,32)
        phentsize,phnum=struct.unpack_from('<HH',lib,54)
        phdr=struct.Struct('<IIQQQQQQ')
        assert phoff>=64 and phentsize>=phdr.size and phoff+phnum*phentsize<=len(lib)
        loads=0
        for i in range(phnum):
            p_type,*_,p_align=phdr.unpack_from(lib,phoff+i*phentsize)
            if p_type==1:  # PT_LOAD
                assert p_align>=16384 and p_align%16384==0, (native,i,p_align)
                loads+=1
        assert loads, f'{native} has no PT_LOAD segments'
        with zipfile.ZipFile(build/'debug'/apk.name) as test:
            assert z.read('AndroidManifest.xml')!=test.read('AndroidManifest.xml'), 'release manifest matches debug APK'
            tested={n for n in test.namelist() if n.startswith(('assets/','lib/','res/')) or n in ('classes.dex','resources.arsc')}
            assert tested=={n for n in z.namelist() if n.startswith(('assets/','lib/','res/')) or n in ('classes.dex','resources.arsc')}
            assert all(z.read(n)==test.read(n) for n in tested)
            print('All',len(tested),'payload entries identical to tested package')
        print(len(index.splitlines()),'files, package CRC, boot images,',abi,'16K alignment OK')
    packages=sorted(out.glob(f'ACFA-Perf-*-{abi}.apk'))
    sums=[sha(f)+'  '+f.name for f in packages]
    if not x86:
        discHash=(root/'build/data-sha256.txt').read_text().strip().lower()
        assert len(discHash)==64
        sums.append(discHash+'  '+disc.name)
    (out/'SHA256.txt').write_text('\n'.join(sums)+'\n',encoding='ascii')
if __name__=='__main__':
    import argparse
    parser=argparse.ArgumentParser()
    parser.add_argument('--both',action='store_true',help='also check the x86_64 emulator packages')
    args=parser.parse_args()
    if not __debug__:
        parser.error('verification requires assertions, remove -O')
    verify()
    if args.both:
        verify(True)
