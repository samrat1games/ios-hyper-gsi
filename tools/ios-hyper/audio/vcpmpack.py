#!/usr/bin/env python3
"""vcpmpack.py ACDB_DIR OUT_FILE (2026-12-10, calls): the call's PERSISTENT voice calibration (VCPM blobs, vcpmblob.py)
packed for the kernel (sm8850_dsp.c vcal_*, kernel.ims12+), as HyperOS registers it during a handset VoLTE call
(APM_CMD_REGISTER_CFG, logs/android-ims/gprcap3-1209):
  RX graph (port 0x2012): b0000044 (0x4af0), b0000041 (0x3c8), b0000040 (0x418)
  TX graph (port 0x2013): b000003f (0xef0), b00000b1 (0x108ae18, the AI noise-suppression models inside)
Each size above = what HyperOS sent; the build stops if one differs.

File: page 0 = header {u32 magic 'VCAL' (0x4c414356), version 1, count, region bytes} + count x {graph (0 RX, 1 TX),
subgraph id, offset in the region, length of the whole GSL buffer}; the region from file offset 4096, every buffer at a
4 KB boundary (the models inside are 256-byte aligned relative to the buffer start). The DSP gets
REGISTER_CFG {offset + 8, 0, handle, length - 8} (the 8-byte AcdbSgIdPersistData header skipped, as GSL does)."""
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vcpmblob

PLAN = [(0, 0xb0000044, 0x4af0), (0, 0xb0000041, 0x3c8), (0, 0xb0000040, 0x418),
        (1, 0xb000003f, 0xef0), (1, 0xb00000b1, 0x108ae18)]

def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    a = vcpmblob.Acdb(os.path.expanduser(sys.argv[1]))
    region = bytearray()
    entries = []
    for graph, sg, want in PLAN:
        b = vcpmblob.build(a, sg)
        if b is None or len(b) - 8 != want:
            sys.exit('sg %#x: %s, HyperOS registered %#x: STOP' % (sg, 'no blob' if b is None else '%#x' % (len(b) - 8), want))
        region += bytes((-len(region)) % 4096)
        entries.append((graph, sg, len(region), len(b)))
        region += b
    region += bytes((-len(region)) % 4096)
    if not any(n > 0 for _, n, _, _ in a.files):
        sys.exit('no offloaded model files were found: STOP')
    head = struct.pack('<4I', 0x4c414356, 1, len(entries), len(region))
    for e in entries:
        head += struct.pack('<4I', *e)
    head += bytes(4096 - len(head))
    with open(sys.argv[2], 'wb') as f:
        f.write(head + region)
    for g, sg, off, n in entries:
        print('%s sg %#x at %#x, %d bytes (REGISTER_CFG %#x)' % ('RX' if g == 0 else 'TX', sg, off, n, n - 8))
    print('voice-cal: %d bytes (region %d), %d model files' % (4096 + len(region), len(region), len(a.files)))

if __name__ == '__main__':
    main()
