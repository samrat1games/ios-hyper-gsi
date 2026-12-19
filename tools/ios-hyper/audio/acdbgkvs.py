"""Every graph key vector in Xiaomi's ACDB that has the given key=value pairs (hex), with its other keys: to find the
recording graph's keys (the speaker's are in acdbgraph.py). Reads only.
usage: acdbgkvs.py TAR KEY=VALUE [KEY=VALUE...]"""
import sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks
from acdbgraph import u32

data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
_, _, cs = chunks(data)
want = {int(k, 16): int(v, 16) for k, v in (a.split('=') for a in sys.argv[2:])}
off, size = cs['GKVT']
at = off
(tables,) = u32(data, at); at += 4
shown = 0
for _ in range(tables):
    nkeys, nentries = u32(data, at, 2); at += 8
    esize = nkeys * 4 + 4
    for e in range(nentries):
        row = u32(data, at + e * esize, nkeys + 1)
        keys, lut = list(row[:nkeys]), row[nkeys]
        if not all(k in keys for k in want):
            continue
        loff, _ = cs['GKVL']
        lat = loff + lut
        lk, ln = u32(data, lat, 2); lat += 8
        lsize = lk * 4 + 8
        for i in range(ln):
            vals = u32(data, lat + i * lsize, lk)
            kv = dict(zip(keys, vals))
            if all(kv.get(k) == v for k, v in want.items()) and shown < 60:
                print(' '.join('%#x=%#x' % (k, kv[k]) for k in sorted(kv)))
                shown += 1
    at += nentries * esize
