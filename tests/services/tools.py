import json
import os
import subprocess
import sys
import tempfile
import struct
import zlib
from pathlib import Path
with tempfile.TemporaryDirectory(prefix='pangu services ') as cwd:
    root = Path(cwd)
    (root / 'many.txt').write_bytes(b'line\n' * 2001)
    (root / 'long.txt').write_text('你' * 18000, encoding='utf-8')
    (root / 'crlf.txt').write_bytes(b'\xef\xbb\xbfalpha\r\nbeta\r\n')
    (root / 'parallel.txt').write_bytes(b'alpha\nbeta\n')
    (root / 'overlap.txt').write_text('aaaa')
    (root / 'duplicate.txt').write_text('alpha alpha')
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 1, 1, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(b'\x00\xff\x00\x00')) + chunk(b'IEND', b'')
    (root / 'image.png').write_bytes(png)
    wide = png[:8] + chunk(b'IHDR', struct.pack('>2I5B', 4000, 2, 8, 2, 0, 0, 0))
    wide += chunk(b'IDAT', zlib.compress(bytes(12001 * 2))) + chunk(b'IEND', b'')
    (root / 'wide.png').write_bytes(wide)
    bmp = b'BM' + struct.pack('<III', 58, 0, 54)
    bmp += struct.pack('<IIIHH6I', 40, 1, 1, 1, 24, 0, 4, 0, 0, 0, 0)
    (root / 'pixel.bmp').write_bytes(bmp + bytes(4))
    (root / 'broken.png').write_bytes(b'\x89PNG\r\n\x1a\ninvalid')
    (root / 'shot 9.30\u202fPM.png').write_text('screenshot')
    (root / 'Capture d’e\u0301cran').write_text('combined')
    (root / 'cafe\u0301').write_text('decomposed')
    (root / "it’s here").write_text('quote')
    uri = (root / 'space name').as_uri()
    subprocess.run([sys.argv[1], cwd, json.dumps({'path': uri}),
                    json.dumps({'path': uri.replace('space%20name', 'space%2Fname')})],check=True,timeout=10,env=dict(os.environ, HOME=cwd, USERPROFILE=cwd))
