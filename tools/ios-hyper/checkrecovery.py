#!/usr/bin/env python3
"""checkrecovery.py IMAGE: check a boot_b image made by mkrecovery.py -- the loader payload inside the boot image, the
bundle header at 8 MiB, and the checksums of the resident image and the payload."""
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mkrecovery import fnv  # noqa: E402

if len(sys.argv) != 2:
    sys.exit('usage: checkrecovery.py IMAGE')
d = open(sys.argv[1], 'rb').read()
ks = struct.unpack_from('<I', d, 8)[0]
raw = zlib.decompressobj(31).decompress(d[4096:4096 + ks])
pl = raw[176 + 0x300000:]
print('boot payload', pl[:4], 'autoboot entry:', b'autoboot' in pl[:200000])
h = d[0x800000:0x800000 + 136]
m, ver, hs, ro, rs, rf, po, ps, pf, label, hf = struct.unpack('<8sIIQQQQQQ64sQ', h)
print(m, ver, hs, label.split(b'\0')[0].decode(), 'header fnv ok', fnv(h[:128]) == hf)
base = 0x800000
print('resident ok', fnv(d[base + ro:base + ro + rs]) == rf, 'payload ok', fnv(d[base + po:base + po + ps]) == pf,
      d[base + po:base + po + 4])
