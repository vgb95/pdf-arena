"""Optional Linux stress test. Stream a two-tone RGB image, never allocate raw pixels."""
from pathlib import Path
import subprocess
import sys
import tempfile
import zlib

from pdf import pdf, stream

binary = Path(__file__).resolve().parents[4] / 'lectores/bin/asscii'
for arg in sys.argv[1:] or ('1024', '8192'):
    side = int(arg)
    if not 160 <= side <= 46341:
        raise ValueError('side must be in [160,46341]')
    row = b'\0\0\0'*(side//2) + b'\xff\xff\xff'*(side-side//2)
    compressor = zlib.compressobj(1)
    compressed = bytearray()
    for _ in range(side):
        compressed.extend(compressor.compress(row))
    compressed.extend(compressor.flush())
    obj = stream(compressed, b'/Subtype /Image /Width %d /Height %d '
                 b'/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode'
                 % (side,side))
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)/'large.pdf'
        pdf(path, [b'400 0 0 200 0 0 cm /Im Do'],obj)
        print(f'{side} x {side}, raw {side*len(row)} B, PDF {path.stat().st_size} B', flush=True)
        data = subprocess.check_output(['/usr/bin/time','-f','%e s, %M KiB RSS',
                                        'timeout','75',binary,path],timeout=80)
        assert data == (b'@'*40+b' '*40+b'\n')*20
