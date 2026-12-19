"""Which graph key vectors of Xiaomi's ACDB give a graph that contains the given subgraph(s)?  Reads only.
usage: acdbfindsg.py TAR SUBGRAPH_HEX [SUBGRAPH_HEX...] [KEY=VALUE...]   (KEY=VALUE pairs narrow the key vectors looked at)"""
import sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks
from acdbgraph import u32
import acdbopen

data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
_, _, cs = chunks(data)
want_sg = [int(a, 16) for a in sys.argv[2:] if '=' not in a]
want = {int(k, 16): int(v, 16) for k, v in (a.split('=') for a in sys.argv[2:] if '=' in a)}
off, size = cs['GKVT']
at = off
(tables,) = u32(data, at); at += 4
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
            if not all(kv.get(k) == v for k, v in want.items()):
                continue
            try:
                sgl, sgprop = acdbopen.find_gkv(data, cs, kv)
                graph = acdbopen.sg_list(data, cs, sgl)
            except Exception as ex:
                continue
            sgs = [s for s, _ in graph]
            if all(s in sgs for s in want_sg):
                print(' '.join('%x=%x' % (k, kv[k]) for k in sorted(kv)), '->', ' '.join('%x' % s for s in sgs))
    at += nentries * esize
