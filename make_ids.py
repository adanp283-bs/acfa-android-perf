from pathlib import Path
import re,hashlib
root=Path(__file__).resolve().parent
names=set()
for path in (root/'src/runtime/hle').glob('*.cpp'):
    src=path.read_text(encoding='utf-8')
    names.update(x.split('::')[-1] for x in re.findall(r'HLE_(?:FN|TODO|RAW)\(([\w:]+)\)',src))
    names.update(re.findall(r'"([a-zA-Z_]\w*)"',src,re.ASCII))
assert len(names)>150
suffix=bytes.fromhex('6759659904250490566427499489741a')
out=root/'android/fnids.inc'
out.parent.mkdir(exist_ok=True)
s=''.join('{"%s", 0x%08xu},\n'%(name,int.from_bytes(hashlib.sha1(name.encode()+suffix).digest()[:4],'little')) for name in sorted(names))
if not out.exists() or out.read_text()!=s: out.write_text(s)
print(len(names),'HLE entry names')
