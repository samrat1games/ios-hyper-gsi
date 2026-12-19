"""Build the APM_CMD_GRAPH_OPEN payload GSL sends for the speaker LL playback graph: every subgraph's SPF properties
(acdb_command.c BuildSpfPropertyBlob: an error word after <iid, pid, size>, payload padded to 8) and then the
subgraph connections (AcdbCmdGetSubgraphConnections). Writes it as a C header. Reads only the ACDB."""
import os, struct, sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks
from acdbgraph import GKV, find_gkv, sg_list, u32
from acdbsg import sg_records, spf_params, PIDS

def pad8(b):
    return b + b'\0' * (-len(b) % 8)

def drop_modules(pid, p, drop):
    """A subgraph's MODULES_LIST / MODULE_PROP / MODULE_CONN without the modules in drop (instance IDs); a dropped
    module with one link in and one out is bridged: its source port linked straight to its destination."""
    w = list(struct.unpack('<%dI' % (len(p) // 4), p))
    if pid == 0x08001002:            # {num_lists} {sg, container, num_modules, {module_id, iid}...}...
        out, at = [w[0]], 1
        for _ in range(w[0]):
            sg, cont, n = w[at:at + 3]
            mods = [(w[at + 3 + 2 * i], w[at + 4 + 2 * i]) for i in range(n) if w[at + 4 + 2 * i] not in drop]
            out += [sg, cont, len(mods)] + [x for m in mods for x in m]
            at += 3 + 2 * n
    elif pid == 0x08001003:          # {num_modules} {iid, num_props, {prop_id, size, payload}...}...
        out, at, kept = [], 1, []
        for _ in range(w[0]):
            iid, nprops = w[at:at + 2]
            end = at + 2
            for _ in range(nprops):
                end += 2 + (w[end + 1] + 3) // 4
            if iid not in drop:
                kept += w[at:end]
            out.append(iid not in drop)
            at = end
        out = [sum(out)] + kept
    elif pid == 0x08001004:          # {num_conns} {src_iid, src_port, dst_iid, dst_port}...
        conns = [tuple(w[1 + 4 * i: 5 + 4 * i]) for i in range(w[0])]
        for d in drop:
            ins = [c for c in conns if c[2] == d]
            outs = [c for c in conns if c[0] == d]
            conns = [c for c in conns if d not in (c[0], c[2])]
            if len(ins) == 1 and len(outs) == 1:
                conns.append((ins[0][0], ins[0][1], outs[0][2], outs[0][3]))
        out = [len(conns)] + [x for c in conns for x in c]
    else:
        return p
    return struct.pack('<%dI' % len(out), *out)

def sg_blob(spf, drop=()):
    out = b''
    for iid, pid, p in spf_params(spf):
        if drop:
            p = drop_modules(pid, p, drop)
        out += struct.pack('<4I', iid, pid, len(p), 0) + pad8(p)
    return out

def conn_blob(data, cs, src, dst):
    lut, lsize = cs['SCLU']
    (n,) = u32(data, lut)
    for e in range(n):
        s, d, defo, doto = u32(data, lut + 4 + 16 * e, 4)
        if (s, d) == (src, dst):
            break
    else:
        raise SystemExit('no connection %#x -> %#x' % (src, dst))
    de, do = cs['SCDE'][0] + defo, cs['SCDO'][0] + doto
    (nd,), (no,) = u32(data, de), u32(data, do)
    assert nd == no
    pool = cs['POOL'][0]
    out = b''
    for k in range(nd):
        iid, pid = u32(data, de + 4 + 8 * k, 2)
        (po,) = u32(data, do + 4 + 4 * k)
        (size,) = u32(data, pool + po)
        p = data[pool + po + 4: pool + po + 4 + size]
        out += struct.pack('<4I', iid, pid, size, 0) + pad8(p)
    return out

CKV = {0xa4000000: 0, 0xd2000000: 0}          # stream volume step 0 (0 dB: the amplifiers set the level); MBDRC gain table 0
TAGS = [(0xc0000004, [3]),                      # DEVICE_HW_ENDPOINT_RX: TDM interface for 3 channels (backend_conf)
        (0xc0000040, [7]),                      # TAG_DEVICE_MUX
        (0xc0000011, [48000, 16, 2]),           # TAG_DEVICE_PP_MFC
        (0xc0000019, [48000, 16, 2]),           # PER_STREAM_PER_DEVICE_MFC
        (0xc0000007, [0]),                      # TAG_MUTE: off
        (0xc0000041, [0])]                      # TAG_DEVPP_MUTE: off

# HAKIOS_GRAPH=rec (with HAKIOS_GKV=A3000000=A3000001,AB000000=1,B1000000=B1000001): the handset mic's record
# graph instead, its arrays named adsp_rec_*; its CKV and tags are its own (REC_CKV, REC_TAGS)
NAME = os.environ.get('HAKIOS_GRAPH', 'spk')
WHAT = {'spk': 'speaker low-latency playback', 'rec': 'handset mic record'}.get(NAME, NAME)
REC_CKV = {0xa4000000: 0}                      # stream volume step 0, as the speaker's
REC_TAGS = [(0xc0000005, [1]),                  # DEVICE_HW_ENDPOINT_TX: 1 channel (the handset mic, mono; rows 1-4)
            (0xc0000007, [0])]                  # TAG_MUTE: off
if NAME == 'rec':
    CKV, TAGS = REC_CKV, REC_TAGS

# the MODULE_ID_DATA_LOGGING instances (0x0700101a): their PCM goes to Qualcomm's diag logging, which nothing here
# reads; with them on, the DSP went down in the stream's second container (0x40c2's) once samples came (2026-10-31)
DISABLE = {0x4007, 0x40be, 0x40c2, 0x40c9, 0x40cd}

def cfg_blob(data, cs, graph, drop):
    """What GSL and AGM set after the open: each subgraph's default calibration and the entries of its CKV
    tables for CKV, then the tag data of TAGS: {iid, pid, size, 0} + data padded to 8, the dropped modules left out."""
    from acdbcal import sg_cal_tables, ckv_table, cal_params
    from acdbtag import tags_of, tag_rows, tag_params
    params = []
    for sg, _ in graph:
        for cakt, cdlu in sg_cal_tables(data, cs, sg):
            keys, rows = ckv_table(data, cs, cakt, cdlu)
            if any(k not in CKV for k in keys):
                print('  cal of %#x for keys %s: left out' % (sg, ' '.join(hex(k) for k in keys)))
                continue
            for r in rows:
                if list(r[:len(keys)]) == [CKV[k] for k in keys]:
                    params += cal_params(data, cs, r[len(keys)], r[len(keys) + 1])
        for tag, lut in tags_of(data, cs, sg):
            want = dict(TAGS).get(tag)
            if want is None:
                print('  tag %#x of %#x: left out' % (tag, sg))
                continue
            nk, rows = tag_rows(data, cs, lut)
            for r in rows:
                if list(r[:nk]) == want:
                    params += tag_params(data, cs, r[nk], r[nk + 1])
    out = b''
    for iid, pid, p in params:
        if iid in drop:
            continue
        if pid == 0x08001026 and iid in DISABLE:
            p = struct.pack('<I', 0)       # PARAM_ID_MODULE_ENABLE: off
        out += struct.pack('<4I', iid, pid, len(p), 0) + pad8(p)
    return out, len([1 for iid, _, _ in params if iid not in drop])

def describe(blob, label):
    at = 0
    while at < len(blob):
        iid, pid, size, _ = struct.unpack_from('<4I', blob, at)
        print('  %s: iid %#x %s %d bytes' % (label, iid, PIDS.get(pid, hex(pid)), size))
        at += 16 + size + (-size % 8)

if __name__ == '__main__':
    data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
    _, _, cs = chunks(data)
    sgl, sgprop = find_gkv(data, cs, GKV)
    graph = sg_list(data, cs, sgl)
    recs = sg_records(data, cs, sgprop)
    drop = [int(a, 0) for a in sys.argv[3:]]
    if drop:
        print('modules dropped (instance IDs):', ' '.join(hex(d) for d in drop))
    blob, parts = b'', []
    for sg, _ in graph:
        b = sg_blob(recs[sg][1], drop); describe(b, 'sg %#x' % sg)
        parts.append((sg, 0, len(blob) // 4, len(b) // 4)); blob += b
    for sg, dsts in graph:
        for d in dsts:
            b = conn_blob(data, cs, sg, d); describe(b, 'conn %#x->%#x' % (sg, d))
            parts.append((sg, d, len(blob) // 4, len(b) // 4)); blob += b
    print('GRAPH_OPEN payload %d bytes' % len(blob))
    words = struct.unpack('<%dI' % (len(blob) // 4), blob)
    with open(sys.argv[2], 'w') as f:
        f.write('/* APM_CMD_GRAPH_OPEN payload for popsicle %s, generated by acdbopen.py from\n'
                ' * Mi_acdb_cal.acdb for GKV %s.\n * Subgraphs: %s */\n'
                % (WHAT, ' '.join('%#x=%#x' % kv for kv in sorted(GKV.items())), ' '.join('%#x' % s for s, _ in graph)))
        f.write('static const uint32_t adsp_%s_graph_open[%d] = {\n' % (NAME, len(words)))
        for i in range(0, len(words), 8):
            f.write('\t' + ', '.join('0x%08x' % w for w in words[i:i + 8]) + ',\n')
        f.write('};\n')
        cfg, n = cfg_blob(data, cs, graph, drop)
        print('SET_CFG payload: %d params, %d bytes' % (n, len(cfg)))
        cw = struct.unpack('<%dI' % (len(cfg) // 4), cfg)
        f.write('/* APM_CMD_SET_CFG payload after the open: default calibration, CKV %s, tags %s */\n'
                % (' '.join('%#x=%d' % kv for kv in sorted(CKV.items())), ' '.join('%#x' % t for t, _ in TAGS)))
        f.write('static const uint32_t adsp_%s_graph_cfg[%d] = {\n' % (NAME, len(cw)))
        for i in range(0, len(cw), 8):
            f.write('\t' + ', '.join('0x%08x' % w for w in cw[i:i + 8]) + ',\n')
        f.write('};\n')
        f.write('/* its parts: a subgraph (to 0), or the link between two; where in it (words), and how long */\n'
                'static const struct { uint32_t subgraph, to, at, words; } adsp_%s_graph_parts[%d] = {\n' % (NAME, len(parts)))
        for p in parts:
            f.write('\t{ 0x%08x, 0x%08x, %d, %d },\n' % p)
        f.write('};\n')
