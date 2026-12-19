"""Dump the SPF property data GSL would put in APM_CMD_GRAPH_OPEN for each subgraph of the speaker graph
(format per acdb_command.c BuildSubgraphDataRsp / BuildSpfPropertyBlob). Reads only."""
import struct, sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks
from acdbgraph import GKV, find_gkv, sg_list, u32

PIDS = {0x08001000: 'CONTAINER_CONFIG', 0x08001001: 'SUB_GRAPH_CONFIG', 0x08001002: 'MODULES_LIST',
        0x08001003: 'MODULE_PROP', 0x08001004: 'MODULE_CONN', 0x08001061: 'MODULE_CTRL_LINK_CFG',
        0x08001005: 'SUB_GRAPH_LIST'}

def sg_records(data, cs, prop_offset):
    pool, psize = cs['POOL']
    base = pool + prop_offset
    total, count = u32(data, base, 2)
    at, out = base + 8, {}
    for _ in range(count):
        sg, size = u32(data, at, 2)
        rec = at + 8
        print('record %#x size %#x at POOL+%#x' % (sg, size, at - pool))
        (dsz,) = u32(data, rec)
        driver = data[rec + 4: rec + 4 + dsz]
        (ssz,) = u32(data, rec + 4 + dsz)
        spf = data[rec + 8 + dsz: rec + 8 + dsz + ssz]
        out[sg] = (driver, spf)
        at = rec + size
    return out

def spf_params(spf):
    at = 0
    while at + 12 <= len(spf):
        iid, pid, size = struct.unpack_from('<3I', spf, at)
        yield iid, pid, spf[at + 12: at + 12 + size]
        at += 12 + size + (-size % 8)

if __name__ == '__main__':
    data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
    _, _, cs = chunks(data)
    sgl, sgprop = find_gkv(data, cs, GKV)
    recs = sg_records(data, cs, sgprop)
    print('%d subgraph records in this property block' % len(recs))
    for sg, _ in sg_list(data, cs, sgl):
        if sg not in recs:
            print('subgraph %#x: no record' % sg); continue
        driver, spf = recs[sg]
        print('subgraph %#x: driver %d bytes %s, spf %d bytes' % (sg, len(driver), driver[:32].hex(), len(spf)))
        for iid, pid, p in spf_params(spf):
            words = struct.unpack_from('<%dI' % (len(p) // 4), p)
            print('  iid %#x %s (%#x) %d bytes:' % (iid, PIDS.get(pid, '?'), pid, len(p)))
            for i in range(0, len(words), 8):
                print('    ' + ' '.join('%08x' % w for w in words[i:i + 8]))
