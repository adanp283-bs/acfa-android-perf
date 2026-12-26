"""Prepare the optional, local ACFA GLSL pair list for the next offline build."""
from pathlib import Path
import sys,struct
root=Path(__file__).resolve().parents[1]
def parse(data):
    assert 0<len(data)<=32*1024*1024
    pos=0
    while pos<len(data):
        start=pos
        magic,v,f=struct.unpack_from('<III',data,pos)
        assert magic==0x34504641 and 0<v<=192*1024 and 0<f<=192*1024
        pos+=12
        assert pos+v+f<=len(data)
        for size in (v,f):
            src=data[pos:pos+size]
            assert src.startswith(b'#version 310 es') and b'void main(' in src and b'\0' not in src
            pos+=size
        yield data[start:pos]
if __name__=='__main__':
    pairs={}
    for fn in sys.argv[1:]:
        for pair in parse(Path(fn).read_bytes()):
            pairs[pair]=None
    assert 0<len(pairs)<=2048
    result=b''.join(pairs)
    assert len(result)<=32*1024*1024
    assert list(parse(result))==list(pairs)
    out=root/'assets/boot/pairs04.bin'
    tmp=out.with_suffix('.building')
    tmp.write_bytes(result)
    tmp.replace(out)
    print(f'Validated {len(pairs)} unique GLSL pairs, {len(result)} bytes')
