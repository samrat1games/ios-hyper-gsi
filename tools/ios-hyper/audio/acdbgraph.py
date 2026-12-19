"""The speaker's playback graph out of Xiaomi's ACDB, as GSL's ACDB_CMD_GET_GRAPH finds it (formats per
audioreach-graphservices/acdb: acdb_data_proc.c DataProcSearchGkvKeyTable / DataProcSearchGkvLut, acdb_command.c
BuildGetGraphResponse, acdb_types.h). Reads only."""
import os, struct, sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks

GKV = {0xA1000000: 0xA100000E, 0xAB000000: 0x1, 0xA2000000: 0xA2000001, 0xAC000000: 0xAC000002}
# HAKIOS_GKV="A3000000=A3000001,AB000000=1,B1000000=B1000001": another graph (that one: the handset mic's record)
if os.environ.get('HAKIOS_GKV'):
    GKV = {int(k, 16): int(v, 16) for k, v in (kv.split('=') for kv in os.environ['HAKIOS_GKV'].split(','))}

def u32(d, at, n=1):
    return struct.unpack_from('<%dI' % n, d, at)

def find_gkv(data, cs, gkv):
    keys = sorted(gkv)
    off, size = cs['GKVT']
    at = off
    (tables,) = u32(data, at); at += 4
    lut_offset = None
    for _ in range(tables):
        nkeys, nentries = u32(data, at, 2); at += 8
        esize = nkeys * 4 + 4
        if nkeys == len(keys):
            for e in range(nentries):
                row = u32(data, at + e * esize, nkeys + 1)
                if list(row[:nkeys]) == keys:
                    lut_offset = row[nkeys]
        at += nentries * esize
    if lut_offset is None:
        return None
    off, size = cs['GKVL']
    at = off + lut_offset
    nkeys, nentries = u32(data, at, 2); at += 8
    esize = nkeys * 4 + 8
    values = [gkv[k] for k in keys]
    for e in range(nentries):
        row = u32(data, at + e * esize, nkeys + 2)
        if list(row[:nkeys]) == values:
            return row[nkeys], row[nkeys + 1]
    return None

def sg_list(data, cs, offset):
    pool, _ = cs['POOL']
    at = pool + offset
    size, count = u32(data, at, 2); at += 8
    out = []
    for _ in range(count):
        sg, nd = u32(data, at, 2); at += 8
        dst = list(u32(data, at, nd)) if nd else []
        at += 4 * nd
        out.append((sg, dst))
    return out

if __name__ == '__main__':
    data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
    _, _, cs = chunks(data)
    found = find_gkv(data, cs, GKV)
    if found is None:
        print('the speaker playback GKV is not in this ACDB:', {hex(k): hex(v) for k, v in GKV.items()})
        sys.exit(1)
    sgl, sgprop = found
    print('GKV found: subgraph list at POOL+%#x, subgraph property data at %#x' % (sgl, sgprop))
    for sg, dst in sg_list(data, cs, sgl):
        print('  subgraph %#x -> %s' % (sg, ' '.join(hex(d) for d in dst) or '(end)'))
