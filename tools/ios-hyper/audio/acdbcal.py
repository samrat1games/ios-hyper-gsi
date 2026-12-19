"""The calibration the ACDB holds for the speaker graph's subgraphs (format per acdb_command.c
AcdbCmdGetSubgraphCalDataNonPersist / AcdbFindModuleCKV / AcdbGetSubgraphCalibration): CSLU {num} then per subgraph
{sg, n} and n x {cal key table offset (CAKT), cal LUT offset (CDLU)}; CAKT {num_keys, keys}; CDLU {num_keys,
num_entries} then entries {values..., def, dot, dot2}; CDDE {n, {iid, pid}...}; CDDO {n, pool offsets...}; POOL
{size, data}. Reads only."""
import struct, sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks
from acdbgraph import GKV, find_gkv, sg_list, u32

def sg_cal_tables(data, cs, sg):
    off, size = cs['CSLU']
    (n,) = u32(data, off)
    at = off + 4
    for _ in range(n):
        s, k = u32(data, at, 2)
        entries = [u32(data, at + 8 + 8 * i, 2) for i in range(k)]
        if s == sg:
            return entries
        at += 8 + 8 * k
    return []

def ckv_table(data, cs, cakt, cdlu):
    ko = cs['CAKT'][0] + cakt
    (nk,) = u32(data, ko)
    keys = list(u32(data, ko + 4, nk)) if nk else []
    lo = cs['CDLU'][0] + cdlu
    nkeys, nent = u32(data, lo, 2)
    rows = [u32(data, lo + 8 + (nkeys + 3) * 4 * e, nkeys + 3) for e in range(nent)]
    return keys, rows

def cal_params(data, cs, def_off, dot_off):
    de = cs['CDDE'][0] + def_off
    do = cs['CDDO'][0] + dot_off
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
    full = len(sys.argv) > 2
    for sg, _ in sg_list(data, cs, sgl):
        tables = sg_cal_tables(data, cs, sg)
        print('subgraph %#x: %d cal key tables' % (sg, len(tables)))
        for cakt, cdlu in tables:
            keys, rows = ckv_table(data, cs, cakt, cdlu)
            print('  keys [%s], %d entries' % (' '.join(hex(k) for k in keys), len(rows)))
            for r in rows[:None if full else 3]:
                vals = r[:len(keys)]
                ps = cal_params(data, cs, r[len(keys)], r[len(keys) + 1])
                print('    values [%s]: %d params' % (' '.join(hex(v) for v in vals), len(ps)))
                for iid, pid, p in ps:
                    w = struct.unpack_from('<%dI' % min(len(p) // 4, 12), p)
                    print('      iid %#x pid %#x %d bytes: %s' % (iid, pid, len(p), ' '.join('%08x' % x for x in w)))
            if not full and len(rows) > 3:
                print('    ... values of the rest: %s' % ' | '.join(' '.join(hex(v) for v in r[:len(keys)]) for r in rows[3:40]))
