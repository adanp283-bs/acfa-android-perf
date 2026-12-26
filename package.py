from zipfile import ZipFile, ZIP_STORED, ZIP_DEFLATED
from pathlib import Path
import sys
d=Path(sys.argv[1])
abi=sys.argv[2] if len(sys.argv)>2 else 'arm64-v8a'
assert abi in ('arm64-v8a','x86_64')
with ZipFile(d/'app.zip') as assets, ZipFile(d/'unaligned.apk','w') as z:
    for item in assets.infolist():
        z.writestr(item.filename,assets.read(item),compress_type=item.compress_type)
    z.write(d/'dex/classes.dex','classes.dex',compress_type=ZIP_DEFLATED)
    z.write(d/'libacfa.so',f'lib/{abi}/libacfa.so',compress_type=ZIP_STORED)
