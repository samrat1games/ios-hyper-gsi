#!/usr/bin/env python3
"""vcpmblob.py ACDB_DIR OUT_DIR SG... (2026-12-10, calls): the PERSISTENT calibration GSL registers for a voice subgraph
(APM_CMD_REGISTER_CFG), built exactly as audioreach-graphservices acdb_command.c does it:
  AcdbCmdGetSubgraphCalDataPersist -> AcdbGetSupbgraphCalPersist -> BuildVcpmBlob
  (GetVcpmSubgraphChunkInfo / GetVcpmSubgraphChunkData / GetVcpmMasterKeyTable / GetVcpmCalibrationDataTable /
   GetVcpmCalDataObject / GetVcpmModuleParamPair / GetVcpmParamPayload / GetVcpmOffloadedData,
   acdb_data_proc.c GetOffloadedParameterData / IsPidPersistent / GetOffloadedParamList).
A line-by-line port with the same two passes (size, then data) and the same offset bookkeeping, so quirks match.
No heap (no runtime-set calibration), no processor-domain filter, no HW-accel check (GSL passes both off here).

Writes OUT_DIR/<sg>.bin = AcdbSgIdPersistData {sg_id, size} + the VCPM blob {iid, pid, size, error} + data: the whole
GSL buffer. The DSP gets REGISTER_CFG {addr = buffer + 8, size = len - 8}. Offloaded parameters (model files named in
the ACDB, e.g. *.eai) are read from ACDB_DIR (relative paths = relative to the .acdb's folder, as AcdbFileManGet-
AcdbDirectoryPath). Reads only."""
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from acdb import load, chunks

ACDB_MEMBER = 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb'

def align8(n):
    return (n + 7) & ~7

def pad8(n):
    return align8(n) - n

class Chunk:
    def __init__(self):
        self.base_offset = self.offset = self.size = 0

class Ctx:
    """AcdbVcpmBlobInfo"""
    def __init__(self, sg):
        self.op = 'size'
        self.subgraph_id = sg
        self.offset_vcpm_blob = 0
        self.referenced = []              # [[iid, ref_count]], C's referenced_iid_list (pointer quirks kept)
        self.ignore_iid_list_update = False
        self.is_default_module_ckv = False
        self.ignore_get_default_data = False
        self.ckv_data_table_offset_list = []
        self.cal_key_id_table_offset_list = []
        self.opi = []                     # offloaded param infos: dict(cal_def, dpo, blob_off)
        self.curr_opi = 0
        self.sg, self.mk, self.ckid, self.lut, self.dp = Chunk(), Chunk(), Chunk(), Chunk(), Chunk()

class Acdb:
    def __init__(self, acdb_dir):
        self.dir = acdb_dir
        self.data = load(acdb_dir, ACDB_MEMBER)
        _, _, self.cs = chunks(self.data)
        self.acdb_folder = os.path.join(acdb_dir, os.path.dirname(ACDB_MEMBER))
        po, pn = self.cs['PPTC']
        n = self.u32(po)
        self.persist_pids = set(struct.unpack_from('<%dI' % n, self.data, po + 4))
        # GPRO: {count, {property_id, offset_property_data}...}; the property in POOL = {size, data}; data = {count, pids}
        go, _ = self.cs['GPRO']
        self.offloaded_pids = set()
        for i in range(self.u32(go)):
            pid, off = struct.unpack_from('<2I', self.data, go + 4 + 8 * i)
            if pid == 0x000133B7:
                at = self.cs['POOL'][0] + off + 4
                cnt = self.u32(at)
                self.offloaded_pids = set(struct.unpack_from('<%dI' % cnt, self.data, at + 4))
        self.files = []                   # (path, size) of offloaded files loaded

    def u32(self, off):
        return struct.unpack_from('<I', self.data, off)[0]

    def c(self, name):
        return self.cs[name][0]

# ---------------------------------------------------------------- the port
def w32(buf, off, *vals):
    struct.pack_into('<%dI' % len(vals), buf, off, *vals)

def master_key_table(a, v, buf, file_offset):
    off = a.c('VCMK') + file_offset
    num_keys = a.u32(off)
    off += 4
    keys = [struct.unpack_from('<2I', a.data, off + 8 * i) for i in range(num_keys)]
    found = []
    for i, (kid, _dyn) in enumerate(keys):
        for t in v.cal_key_id_table_offset_list:
            cnt = a.u32(t)
            lst = struct.unpack_from('<%dI' % cnt, a.data, t + 4) if cnt else ()
            if kid in lst:
                found.append(i)
                break
    if v.op == 'size':
        v.mk.size += 4 + 8 * len(found)
        return
    w32(buf, v.mk.offset, len(found))
    v.mk.offset += 4
    for k, i in enumerate(found):
        w32(buf, v.mk.offset + 8 * k, *keys[i])
    v.mk.offset += 8 * len(found)

def is_default_ckid_table(a, v, table_offset):
    v.is_default_module_ckv = a.u32(a.c('VCKT') + table_offset) == 0

def cal_key_id_table(a, v, buf, table_offset):
    off = a.c('VCKT') + table_offset
    if v.op == 'size':
        v.cal_key_id_table_offset_list.append(off)
    num = a.u32(off)
    off += 4
    if v.op == 'size':
        v.ckid.size += 4 + 4 * num
        return
    w32(buf, v.ckid.offset, num)
    v.ckid.offset += 4
    buf[v.ckid.offset:v.ckid.offset + 4 * num] = a.data[off:off + 4 * num]
    v.ckid.offset += 4 * num

def ckv_value_table(a, v, buf, table_offset):
    off = a.c('VCLU') + table_offset
    num = a.u32(off)
    off += 4
    if v.op == 'size':
        v.lut.size += 4 + 4 * num
        return
    w32(buf, v.lut.offset, num)
    v.lut.offset += 4
    if num:
        off += 4                          # num entries, always 1
        buf[v.lut.offset:v.lut.offset + 4 * num] = a.data[off:off + 4 * num]
        v.lut.offset += 4 * num

def module_param_pair(a, v, buf, table_offset, defer_offloaded, pinfo):
    """returns (iid, pid, is_offloaded, should_skip); pinfo = [offset_vcpm_data_pool, is_persistent] (mutated)"""
    off = a.c('VCDE') + table_offset + 4
    iid, pid = struct.unpack_from('<2I', a.data, off)
    if not v.is_default_module_ckv and not v.ignore_iid_list_update:
        # C: iid_ref = list; if (iid_ref->iid != iid && count > 0) iid_ref += count - 1; ...
        r = 0
        if v.referenced and v.referenced[0][0] != iid:
            r = len(v.referenced) - 1
        if not v.referenced:
            v.referenced.append([iid, 1])          # count == 0 (C compares against garbage-zero first slot)
        elif v.referenced[r][0] != iid:
            v.referenced.append([iid, 1])
        else:
            v.referenced[r][1] += 1
    elif v.is_default_module_ckv:
        for ref in v.referenced:
            if ref[0] == iid:
                if ref[1] > 0:
                    ref[1] -= 1
                return iid, pid, False, True
    if defer_offloaded:
        if pid in a.offloaded_pids:
            return iid, pid, True, False
    pinfo[1] = 1 if pid in a.persist_pids else 0
    if v.op == 'size':
        v.dp.size += 8
    else:
        w32(buf, v.dp.offset, iid, pid)
        pinfo[0] = v.dp.offset - v.dp.base_offset
        v.dp.offset += 8
    return iid, pid, False, False

def offloaded_parameter_data(a, payload, buf, blob_offset):
    """GetOffloadedParameterData: returns (param_size, new blob_offset)"""
    alignment, data_offset, _ = struct.unpack_from('<3I', payload, 0)
    path_len = struct.unpack_from('<I', payload, 12)[0]
    path = payload[16:16 + path_len].split(b'\0', 1)[0].decode('latin-1') if path_len else ''
    data = b''
    padding = 0
    if path:
        if not (path.startswith('/') or path[1:3] == ':\\'):
            full = os.path.join(a.acdb_folder, path)
        else:
            full = os.path.join(a.dir, path.lstrip('/'))
        try:
            with open(full, 'rb') as f:
                data = f.read()
        except OSError:
            print('  WARNING: offloaded file %r missing: data zeroed' % path, file=sys.stderr)
        if data and alignment and (blob_offset + 12) % alignment:
            padding = alignment - (blob_offset + 12) % alignment
            data_offset = padding
        if buf is not None and data:
            a.files.append((path, len(data), alignment, blob_offset))
    param_size = 12 + padding + len(data)
    tail = pad8(param_size)
    if buf is None:
        return param_size, blob_offset
    w32(buf, blob_offset, alignment, data_offset, len(data))
    blob_offset += 12
    if data:
        buf[blob_offset + data_offset:blob_offset + data_offset + len(data)] = data
    blob_offset += data_offset + len(data)
    blob_offset += tail                   # zeroed already
    return param_size, blob_offset

def param_payload(a, v, buf, iid, pid, pinfo, is_offloaded, table_offset):
    off = a.c('POOL') + table_offset
    param_size = a.u32(off)
    off += 4
    if is_offloaded:
        opso = v.dp.base_offset + v.dp.size if v.op == 'size' else v.dp.offset
        tmp = opso + 8
        param_size, tmp = offloaded_parameter_data(a, a.data[off:off + param_size], buf if v.op == 'data' else None, tmp)
        if v.op == 'data':
            v.dp.offset = tmp
        padded = align8(param_size)
        padding = 0
    else:
        padding = pad8(param_size)
        padded = align8(param_size)
    if v.op == 'size':
        v.dp.size += 8 + padded
        return
    if is_offloaded:
        w32(buf, opso, param_size, 0)
        return
    w32(buf, v.dp.offset, param_size, 0)
    v.dp.offset += 8
    if param_size == 0:
        return
    buf[v.dp.offset:v.dp.offset + param_size] = a.data[off:off + param_size]
    v.dp.offset += param_size + padding

def cal_data_object(a, v, buf, file_offset):
    """returns (cal_obj_size, new file_offset)"""
    lut_off, cal_def, num = struct.unpack_from('<3I', a.data, file_offset)
    file_offset += 12
    obj_lut = v.lut.offset
    size = 8
    pinfo = [0, 0]
    tmp = 0
    if v.op == 'data':
        obj_lut -= v.lut.base_offset
        tmp = v.sg.offset
        v.sg.offset += 8
    found = 0
    for _ in range(num):
        iid, pid, is_off, skip = module_param_pair(a, v, buf, cal_def, True, pinfo)
        if not v.ignore_get_default_data and skip:
            cal_def += 8
            file_offset += 4
            continue
        size += 8
        dpo = a.u32(file_offset)
        file_offset += 4
        if not is_off:
            param_payload(a, v, buf, iid, pid, pinfo, False, dpo)
        elif v.op == 'size':
            v.opi.append({'cal_def': cal_def, 'dpo': dpo, 'blob_off': v.sg.offset})
        else:
            o = v.opi[v.curr_opi]
            o.update(cal_def=cal_def, dpo=dpo, blob_off=v.sg.offset)
            v.curr_opi += 1
        cal_def += 8
        found += 1
        if v.op == 'data':
            w32(buf, v.sg.offset, *pinfo)
            v.sg.offset += 8
    if found == 0:
        if v.sg.offset > 0 and v.op == 'data':
            v.sg.offset -= 8
        return 0, file_offset
    if v.op == 'data':
        w32(buf, tmp, obj_lut, found)
    ckv_value_table(a, v, buf, lut_off)
    return size, file_offset

def cal_data_table(a, v, buf, table_offset, has_data):
    """returns (new table_offset, has_data, added data_table_size)"""
    off = table_offset
    tsize, vkt, _dot, nobj = struct.unpack_from('<4I', a.data, off)
    off += 16
    tbl_vkt = v.ckid.offset
    is_default_ckid_table(a, v, vkt)
    if v.ignore_get_default_data and v.is_default_module_ckv:
        return off + tsize + 4 - 16, has_data, 0
    tbl_blob = 0
    if v.op == 'data':
        tbl_blob = v.sg.offset
        v.sg.offset += 16
    cal_dot, nfound = 0, 0
    for _ in range(nobj):
        sz, off = cal_data_object(a, v, buf, off)
        if sz > 0:
            nfound += 1
            cal_dot += sz
        if not v.ignore_iid_list_update:
            v.ignore_iid_list_update = True
    v.ignore_iid_list_update = False
    if cal_dot == 0:
        if v.is_default_module_ckv:
            v.ignore_get_default_data = True
        return off, False, 0
    cal_key_id_table(a, v, buf, vkt)
    t = 12 + cal_dot
    if v.op == 'data':
        w32(buf, tbl_blob, t, tbl_vkt - v.ckid.base_offset, cal_dot, nfound)
    return off, True, 4 + t

def chunk_info(a, v, file_offset, sgt):
    v.op = 'size'
    sgt['table_size'] = 0
    default_off = file_offset
    v.ignore_get_default_data = True
    has_data = False
    n = sgt['num_ckv_data_table']
    for i in range(n + 1):
        if i == n:
            v.ignore_get_default_data = False
            file_offset = default_off
        elif i > 0:
            v.ignore_get_default_data = False
        start = file_offset
        file_offset, has_data, add = cal_data_table(a, v, None, file_offset, has_data)
        sgt['table_size'] += add
        if has_data:
            v.ckv_data_table_offset_list.append(start)
    v.is_default_module_ckv = False
    master_key_table(a, v, None, sgt['offset_mk'])
    sgt['table_size'] += 16
    v.sg.size = 4 + 4 + 4 + sgt['table_size']
    at = v.offset_vcpm_blob + 16
    v.sg.base_offset = v.sg.offset = at
    at += v.sg.size
    for ch in (v.mk, v.ckid, v.lut):
        ch.base_offset = ch.offset = at
        at += 4 + ch.size
    v.dp.base_offset = v.dp.offset = at
    for ch in (v.mk, v.ckid, v.lut, v.dp):
        ch.base_offset += 4
        ch.offset += 4

def chunk_data(a, v, buf, sgt):
    v.op = 'data'
    mk_size_at = v.mk.base_offset - 4
    ckid_size_at = v.ckid.base_offset - 4
    lut_size_at = v.lut.base_offset - 4
    dp_size_at = v.dp.base_offset - 4
    orig_mk = sgt['offset_mk']
    w32(buf, v.sg.offset, 1)
    v.sg.offset += 4
    w32(buf, v.sg.offset, sgt['subgraph_id'], sgt['table_size'], sgt['major'], sgt['minor'], 0,
        len(v.ckv_data_table_offset_list))
    v.sg.offset += 24
    master_key_table(a, v, buf, orig_mk)
    v.curr_opi = 0
    for off in v.ckv_data_table_offset_list:
        cal_data_table(a, v, buf, off, False)
    v.is_default_module_ckv = False
    w32(buf, mk_size_at, v.mk.size)
    w32(buf, ckid_size_at, v.ckid.size)
    w32(buf, lut_size_at, v.lut.size)
    w32(buf, dp_size_at, v.dp.size)

def offloaded_data(a, v, buf):
    if not v.opi:
        return
    seen = []
    pinfo = [0, 0]
    v.ignore_iid_list_update = True
    for o in v.opi:
        ex = next((s for s in seen if s['dpo'] == o['dpo']), None)
        if ex is None:
            new = {'cal_def': o['cal_def'], 'dpo': o['dpo'], 'vcpm_off': 0}
            seen.append(new)
            iid, pid, _, skip = module_param_pair(a, v, buf, o['cal_def'], False, pinfo)
            new['vcpm_off'] = pinfo[0]
            if skip:
                print('  skipped offloaded iid %#x pid %#x' % (iid, pid), file=sys.stderr)
                continue
            param_payload(a, v, buf, iid, pid, pinfo, True, o['dpo'])
        else:
            pinfo[0] = ex['vcpm_off']
        if buf is not None and v.op == 'data':
            w32(buf, o['blob_off'], *pinfo)

def find_sg_table(a, sg):
    off = a.c('VCCD')
    module_iid, pid, nsg = struct.unpack_from('<3I', a.data, off)
    off += 12
    for _ in range(nsg):
        t = struct.unpack_from('<6I', a.data, off)
        off += 24
        if t[0] == sg:
            return (module_iid, pid), dict(subgraph_id=t[0], table_size=t[1], major=t[2], minor=t[3], offset_mk=t[4],
                                           num_ckv_data_table=t[5]), off
        off += t[1] - 16
    return None, None, None

def vcpm_subgraphs(a):
    off = a.c('VCCD')
    _, _, nsg = struct.unpack_from('<3I', a.data, off)
    off += 12
    out = []
    for _ in range(nsg):
        t = struct.unpack_from('<6I', a.data, off)
        out.append(t[0])
        off += 24 + t[1] - 16
    return out

def build(a, sg):
    """the whole GSL persist buffer for one subgraph (bytes), or None when it has no VCPM table"""
    hdr, sgt, file_offset = find_sg_table(a, sg)
    if hdr is None:
        return None
    v = Ctx(sg)
    v.offset_vcpm_blob = 8                # after AcdbSgIdPersistData
    chunk_info(a, v, file_offset, sgt)
    prev_dp = v.dp.size
    param_size = v.sg.size + 4 + v.mk.size + 4 + v.ckid.size + 4 + v.lut.size + 4 + v.dp.size
    offloaded_data(a, v, None)            # op is still 'size'
    param_size += v.dp.size - prev_dp
    padded = align8(param_size)
    buf = bytearray(8 + 16 + padded)
    chunk_data(a, v, buf, sgt)
    offloaded_data(a, v, buf)
    w32(buf, 8, hdr[0], hdr[1], param_size, 0)
    w32(buf, 0, sg, 16 + padded)
    end_dp = v.dp.offset
    if end_dp != v.dp.base_offset + v.dp.size:
        print('  CHECK FAILED sg %#x: data pool end %#x != base %#x + size %#x' % (sg, end_dp, v.dp.base_offset,
              v.dp.size), file=sys.stderr)
    for name, ch in (('subgraph info', v.sg), ('master keys', v.mk), ('cal key ids', v.ckid), ('cal key lut', v.lut)):
        if ch.offset != ch.base_offset + ch.size and name != 'subgraph info':
            print('  CHECK FAILED sg %#x: %s end %#x != %#x' % (sg, name, ch.offset, ch.base_offset + ch.size),
                  file=sys.stderr)
    if v.sg.offset != v.sg.base_offset + v.sg.size:
        print('  CHECK FAILED sg %#x: subgraph info end %#x != %#x' % (sg, v.sg.offset, v.sg.base_offset + v.sg.size),
              file=sys.stderr)
    print('sg %#x: VCPM blob iid %#x pid %#x, %d ckv tables, chunks: info %d, master keys %d, key ids %d, lut %d, '
          'data pool %d (%d offloaded params) -> REGISTER_CFG size %#x' % (
              sg, hdr[0], hdr[1], len(v.ckv_data_table_offset_list), v.sg.size, v.mk.size, v.ckid.size, v.lut.size,
              v.dp.size, len(v.opi), len(buf) - 8))
    return bytes(buf)

if __name__ == '__main__':
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    a = Acdb(os.path.expanduser(sys.argv[1]))
    out = sys.argv[2]
    os.makedirs(out, exist_ok=True)
    sgs = [int(s, 16) for s in sys.argv[3:]] or vcpm_subgraphs(a)
    print('VCPM subgraphs in the ACDB:', ' '.join('%#x' % s for s in vcpm_subgraphs(a)))
    print('offloaded PIDs: %d, persistent PIDs: %d' % (len(a.offloaded_pids), len(a.persist_pids)))
    for sg in sgs:
        b = build(a, sg)
        if b is None:
            print('sg %#x: no VCPM table (no persistent blob)' % sg)
            continue
        with open(os.path.join(out, '%08x.bin' % sg), 'wb') as f:
            f.write(b)
    for p, n, al, at in a.files:
        print('  offloaded file %s: %d bytes, alignment %d, header at %#x' % (p, n, al, at))
