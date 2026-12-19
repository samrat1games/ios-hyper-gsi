"""The module tag data the ACDB holds for the speaker graph's subgraphs (format per acdb_command.c
TagDataSearchKeyTable / TagDataSearchLut / TagDataGetSubgraphData): MTKT {n} then {subgraph, tag, MTLU offset};
MTLU {num_keys, num_entries} then {values..., def, dot}; MTDE {n, {iid, pid}...}; MTDO {n, pool offsets}; POOL
{size, data}. Reads only."""
import struct, sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks
from acdbgraph import GKV, find_gkv, sg_list, u32

def tags_of(data, cs, sg):
    off, _ = cs['MTKT']
    (n,) = u32(data, off)
    return [(t, o) for s, t, o in (u32(data, off + 4 + 12 * i, 3) for i in range(n)) if s == sg]

def tag_rows(data, cs, lut_off):
    lo = cs['MTLU'][0] + lut_off
    nk, ne = u32(data, lo, 2)
    return nk, [u32(data, lo + 8 + (nk + 2) * 4 * e, nk + 2) for e in range(ne)]

def tag_params(data, cs, d, o):
    de, do = cs['MTDE'][0] + d, cs['MTDO'][0] + o
    (n,) = u32(data, de)
    pool = cs['POOL'][0]
    out = []
    for i in range(n):
        iid, pid = u32(data, de + 4 + 8 * i, 2)
        (po,) = u32(data, do + 4 + 4 * i)
        (size,) = u32(data, pool + po)
        out.append((iid, pid, data[pool + po + 4: pool + po + 4 + size]))
    return out

if __name__ == '__main__':
    data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
    _, _, cs = chunks(data)
    sgl, _ = find_gkv(data, cs, GKV)
    for sg, _ in sg_list(data, cs, sgl):
        print('subgraph %#x' % sg)
        for tag, lut in tags_of(data, cs, sg):
            nk, rows = tag_rows(data, cs, lut)
            print('  tag %#x: %d keys, %d entries' % (tag, nk, len(rows)))
            for r in rows[:6]:
                for iid, pid, p in tag_params(data, cs, r[nk], r[nk + 1]):
                    w = struct.unpack_from('<%dI' % min(len(p) // 4, 10), p)
                    print('    values [%s] iid %#x pid %#x %d bytes: %s' % (' '.join(hex(v) for v in r[:nk]), iid, pid,
                          len(p), ' '.join('%08x' % x for x in w)))
            if len(rows) > 6:
                print('    ... %d more' % (len(rows) - 6))
