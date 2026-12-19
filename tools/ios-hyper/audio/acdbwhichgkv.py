"""acdbwhichgkv.py ACDB_TREE SG[,SG...] (12-09, call audio): every GKV whose subgraph list is exactly that set of
subgraphs (reverse of acdbgraph.find_gkv: walks GKVT tables, their GKVL LUTs, and the POOL subgraph lists).
Reads only."""
import sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks
from acdbgraph import u32, sg_list

data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
_, _, cs = chunks(data)
want = {int(s, 16) for s in sys.argv[2].split(',')}
off, _ = cs['GKVT']
at = off
(tables,) = u32(data, at); at += 4
for _ in range(tables):
    nkeys, nentries = u32(data, at, 2); at += 8
    esize = nkeys * 4 + 4
    for e in range(nentries):
        row = u32(data, at + e * esize, nkeys + 1)
        keys, lut = row[:nkeys], row[nkeys]
        lo = cs['GKVL'][0] + lut
        nk2, nent = u32(data, lo, 2)
        es = nk2 * 4 + 8
        for i in range(nent):
            r = u32(data, lo + 8 + i * es, nk2 + 2)
            sgs = sg_list(data, cs, r[nk2])
            got = {s for s, _ in sgs}
            if got == want or (len(sys.argv) > 3 and want <= got):
                print(' '.join('%#x=%#x' % (k, v) for k, v in zip(keys, r[:nk2])), '->',
                      ' '.join('%#x' % s for s, _ in sgs))
    at += nentries * esize
