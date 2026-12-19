#!/usr/bin/env python3
"""tools/ios-hyper/phone/update-system.py (and its phone half, update-system-phone.sh) and install-system.sh, against a
phone made of files: a sparse file for the userdata partition with a DSU in extents scattered over it, Android's
lp_metadata describing them, HyperOS's own blocks around them, an iOS system image at the DSU's start and iOS's data
after block 2042368; adb, su, gsi_tool, getprop and blockdev are scripts here, and the phone's half runs in the host's
sh. What is looked at after every run: which blocks of the partition changed, byte by byte.

(2026-12-14) The rule under test: a new system image goes into the DSU's system part and nowhere else -- not one block
of iOS's data, nor of HyperOS's, changes -- and anything unexpected (an image too big, not ours, a description that
does not check out, a plan tampered with) changes no block at all."""
import hashlib
import importlib.util
import json
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PHONE = ROOT / 'tools' / 'ios-hyper' / 'phone'
TOOL = PHONE / 'update-system.py'
PHONE_SCRIPT = PHONE / 'update-system-phone.sh'
INSTALL = PHONE / 'install-system.sh'
MKAPFS = ROOT / 'tools' / 'apfs' / 'mkapfs.py'
spec = importlib.util.spec_from_file_location('update_system', TOOL)
us = importlib.util.module_from_spec(spec)
spec.loader.exec_module(us)

BS = 4096
SYSTEM_END = 2042368
USERDATA_BLOCKS = 3000000               # (11.4 GiB, sparse)
WORK = '/data/local/tmp/ioshyper-update'

# The DSU's extents (userdata block, count), in their order. The image's first 1082 blocks cross the first three; the
# system part ends exactly where an extent ends (LAYOUT) or inside one (CROSSING); userdata_gsi lies between two of
# system_gsi's.
LAYOUT = [(1000, 300), (2900000, 700), (20000, 900000), (1000000, 1141368), (2200000, 100000)]
CROSSING = [(1000, 300), (2900000, 700), (20000, 900000), (1000000, 1141418), (2200000, 99950)]
USERDATA_GSI = [(2150000, 25000)]


# ---- Android's lp_metadata, as liblp writes an image file -------------------------------------------------------------

def lp_metadata(parts, devices=(('userdata', USERDATA_BLOCKS * BS),), header_size=128):
    """parts: [(name, [(sector, sectors, type, device)])]"""
    part_entries, extent_entries, index = b'', b'', 0
    for name, extents in parts:
        part_entries += name.encode().ljust(36, b'\0') + struct.pack('<IIII', 0, index, len(extents), 0)
        for sector, sectors, kind, device in extents:
            extent_entries += struct.pack('<QIQI', sectors, kind, sector, device)
        index += len(extents)
    groups = b'default'.ljust(36, b'\0') + struct.pack('<IQ', 0, 0)
    devs = b''.join(struct.pack('<QIIQ', 2048, 0, 0, size) + name.encode().ljust(36, b'\0') + struct.pack('<I', 0)
                    for name, size in devices)
    tables = part_entries + extent_entries + groups + devs
    header = bytearray(header_size)
    struct.pack_into('<IHHI', header, 0, us.LP_HEADER_MAGIC, 10, 2 if header_size == 256 else 0, header_size)
    struct.pack_into('<I', header, 44, len(tables))
    header[48:80] = hashlib.sha256(tables).digest()
    at = 0
    for offset, (blob, size) in zip((80, 92, 104, 116), ((part_entries, 52), (extent_entries, 24), (groups, 48), (devs, 64))):
        struct.pack_into('<III', header, offset, at, len(blob) // size, size)
        at += len(blob)
    header[12:44] = hashlib.sha256(header).digest()
    geometry = bytearray(4096)
    struct.pack_into('<II', geometry, 0, us.LP_GEOMETRY_MAGIC, 52)
    struct.pack_into('<III', geometry, 40, 65536, 1, 4096)
    geometry[8:40] = hashlib.sha256(geometry[:52]).digest()
    return bytes(geometry) + bytes(header) + tables


def as_sectors(extents, kind=0, device=0):
    return [(dev * 8, n * 8, kind, device) for dev, n in extents]


def dsu_parts(layout=LAYOUT):
    return [('system_gsi', as_sectors(layout)), ('userdata_gsi', as_sectors(USERDATA_GSI))]


def resum(data, header_size=128):
    """the header's and the tables' checksums made right again after a change to the tables"""
    data = bytearray(data)
    h = 4096
    tables = bytes(data[h + header_size:])
    struct.pack_into('<I', data, h + 44, len(tables))
    data[h + 48:h + 80] = hashlib.sha256(tables).digest()
    data[h + 12:h + 44] = bytes(32)
    data[h + 12:h + 44] = hashlib.sha256(bytes(data[h:h + header_size])).digest()
    return bytes(data)


def dev_block(layout, dsu_block):
    """the test's own mapping, a block at a time"""
    at = 0
    for dev, n in layout:
        if dsu_block < at + n:
            return dev + dsu_block - at
        at += n
    raise AssertionError('DSU block %d is past the DSU' % dsu_block)


def data_segments(path):
    out, fd = [], os.open(path, os.O_RDONLY)
    try:
        size, off = os.fstat(fd).st_size, 0
        while off < size:
            try:
                start = os.lseek(fd, off, os.SEEK_DATA)
            except OSError:
                break
            end = os.lseek(fd, start, os.SEEK_HOLE)
            out.append((start, end))
            off = end
    finally:
        os.close(fd)
    return out


def changed_blocks(before, after):
    """the userdata blocks whose bytes differ between two copies of the partition (same length, or AssertionError)"""
    assert os.path.getsize(before) == os.path.getsize(after), 'the partition changed its length: %d -> %d' % (
        os.path.getsize(before), os.path.getsize(after))
    spans = sorted(data_segments(before) + data_segments(after))
    changed = set()
    with open(before, 'rb') as a, open(after, 'rb') as b:
        for start, end in spans:
            start -= start % BS
            for off in range(start, end, 1 << 20):
                n = min(1 << 20, end - off)
                a.seek(off)
                b.seek(off)
                x, y = a.read(n), b.read(n)
                if x != y:
                    for i in range(0, max(len(x), len(y)), BS):
                        if x[i:i + BS] != y[i:i + BS]:
                            changed.add((off + i) // BS)
    return changed


# ---- the phone's programs, as scripts ---------------------------------------------------------------------------------

FAKE_ADB = r'''#!/usr/bin/env python3
import json, os, shlex, shutil, subprocess, sys
state = os.path.join(os.environ['FAKE_PHONE'], 'state.json')
s = json.load(open(state))
args = sys.argv[1:]
if s.get('offline', 0) > 0:
    s['offline'] -= 1
    json.dump(s, open(state, 'w'))
    sys.stderr.write('error: no devices/emulators found\n')
    sys.exit(1)
if args[0] == 'get-state':
    print('device')
    sys.exit(0)
if args[0] == 'push':
    root = os.environ['IOS_HYPER_PHONE_ROOT']
    if not args[2].startswith(root + '/'):
        sys.stderr.write('adb: push to %s: not the phone\n' % args[2])
        sys.exit(1)
    shutil.copyfile(args[1], args[2])
    sys.exit(0)
if args[0] == 'shell':                  # (adb shell joins its words as they are)
    sys.exit(subprocess.run(['sh', '-c', ' '.join(args[1:])]).returncode)
if args[0] == 'exec-out':               # (adb exec-out quotes all but the first; the command's own status is not adb's)
    subprocess.run(['sh', '-c', args[1] + ''.join(' ' + shlex.quote(a) for a in args[2:])])
    s = json.load(open(state))
    if s.get('drop'):
        s['drop'] = False
        json.dump(s, open(state, 'w'))
        sys.stderr.write('error: closed\n')
        sys.exit(1)
    sys.exit(0)
sys.exit(1)
'''
FAKE_SU = '''#!/bin/sh
[ "$1" = -c ] || exit 1
shift
exec sh -c "$*"
'''
FAKE_GETPROP = '''#!/bin/sh
cat "$FAKE_PHONE/props/$1" 2> /dev/null
'''
FAKE_ID = '''#!/bin/sh
echo 0
'''
FAKE_DF = '''#!/bin/sh
echo "Filesystem 1K-blocks Used Available Use% Mounted on"
echo "/dev/block/dm-50 999999999 1 900000000 1% /data"
'''
FAKE_BLOCKDEV = '''#!/bin/sh
case $1 in
--getsize64) stat -c %s "$2" ;;
--getro) echo 0 ;;
--flushbufs) sync ;;
*) exit 1 ;;
esac
'''
FAKE_GSI_TOOL = r'''#!/usr/bin/env python3
import json, os, signal, sys
state = os.path.join(os.environ['FAKE_PHONE'], 'state.json')
s = json.load(open(state))
s.setdefault('calls', []).append(sys.argv[1])
what = sys.argv[1]
rc = 0
if what == 'status':
    print(s['gsi'])
elif what == 'install':
    print('write system 100 %')
    sys.stdout.flush()
    if s.get('install') == 'fails':
        rc = 1
    else:
        s['gsi'] = 'installed'
    if s.get('install') == 'reboots':          # gsid's one-shot start: the phone goes away mid-command
        s['offline'], s['drop'] = s.get('away', 3), True
        json.dump(s, open(state, 'w'))
        os.kill(os.getppid(), signal.SIGKILL)
        sys.exit(0)
elif what == 'disable':
    if s.get('busy', 0) > 0:
        s['busy'] -= 1
        rc = 70
    else:
        s['disabled'] = s.get('disabled', 0) + 1
json.dump(s, open(state, 'w'))
sys.exit(rc)
'''


class FakePhone:
    """a directory that is the phone: ROOT/dev/block/..., ROOT/metadata/..., ROOT/data/...; its programs in bin/"""

    def __init__(self, top):
        self.top = Path(top)
        self.root = self.top / 'phone'
        self.state = self.top / 'state'
        self.bin = self.top / 'bin'
        for d in (self.root / 'data/local/tmp', self.state / 'props', self.bin):
            d.mkdir(parents=True, exist_ok=True)
        for name, text in (('adb', FAKE_ADB), ('su', FAKE_SU), ('getprop', FAKE_GETPROP), ('id', FAKE_ID), ('df', FAKE_DF),
                           ('blockdev', FAKE_BLOCKDEV), ('gsi_tool', FAKE_GSI_TOOL)):
            (self.bin / name).write_text(text)
            (self.bin / name).chmod(0o755)
        self.set_state(gsi='installed')
        self.prop('ro.product.device', 'popsicle')
        self.prop('sys.boot_completed', '1')

    def set_state(self, **values):
        path = self.state / 'state.json'
        s = json.loads(path.read_text()) if path.exists() else {}
        s.update(values)
        path.write_text(json.dumps(s))

    def get_state(self):
        return json.loads((self.state / 'state.json').read_text())

    def prop(self, name, value):
        (self.state / 'props' / name).write_text(value + '\n')

    def env(self, **more):
        env = dict(os.environ, PATH='%s:%s' % (self.bin, os.environ['PATH']), ADB=str(self.bin / 'adb'),
                   IOS_HYPER_PHONE_ROOT=str(self.root), FAKE_PHONE=str(self.state), IOS_HYPER_POLL='0')
        env.update(more)
        return env


class DsuPhone(FakePhone):
    """a phone with a DSU: userdata, its lp_metadata, gsid's files, an old system image at the DSU's start, iOS's data
    after it, HyperOS's blocks around every extent"""

    def __init__(self, top, old_image, layout=LAYOUT, metadata=None):
        super().__init__(top)
        self.layout = layout
        self.dsu_blocks = sum(n for _, n in layout)
        block = self.root / 'dev/block'
        (block / 'by-name').mkdir(parents=True)
        self.userdata = block / 'sda34'
        with open(self.userdata, 'wb') as f:
            f.truncate(USERDATA_BLOCKS * BS)
        (block / 'by-name/userdata').symlink_to(self.userdata)
        meta = self.root / 'metadata/gsi/dsu/dsu'
        meta.mkdir(parents=True)
        (meta / 'lp_metadata').write_bytes(metadata if metadata is not None else lp_metadata(dsu_parts(layout)))
        gsi = self.root / 'data/gsi/dsu'
        gsi.mkdir(parents=True)
        for name, blocks in (('system_gsi.img.0000', self.dsu_blocks), ('userdata_gsi.img.0000', USERDATA_GSI[0][1])):
            with open(gsi / name, 'wb') as f:
                f.truncate(blocks * BS)
        (gsi / 'system_gsi.img').write_text('system_gsi.img.0000\n')
        rnd = random.Random(1214)
        self.hyperos = {}
        for dev, n in layout + USERDATA_GSI:            # HyperOS's blocks right before and after every extent
            for b in (dev - 1, dev + n):
                self.hyperos[b] = rnd.randbytes(BS)
        self.hyperos[USERDATA_BLOCKS - 1] = rnd.randbytes(BS)
        for b, data in self.hyperos.items():
            self.write_dev(b, data)
        self.ios_data = {}                              # iOS's data: its first blocks, the guard's end, the DSU's last
        for d in (SYSTEM_END, SYSTEM_END + 1, SYSTEM_END + 4095, SYSTEM_END + 4096, self.dsu_blocks - 1):
            self.ios_data[d] = rnd.randbytes(BS)
            self.write_dsu(d, self.ios_data[d])
        self.write_dsu(SYSTEM_END - 1, rnd.randbytes(BS))   # (the system part's last block: free room, not data)
        if old_image is not None:
            self.write_dsu(0, Path(old_image).read_bytes())

    def write_dev(self, block, data):
        with open(self.userdata, 'r+b') as f:
            f.seek(block * BS)
            f.write(data)

    def write_dsu(self, dsu_block, data):
        for i in range(0, len(data), BS):
            self.write_dev(dev_block(self.layout, dsu_block + i // BS), data[i:i + BS])

    def read_dsu(self, dsu_block, count):
        out = b''
        with open(self.userdata, 'rb') as f:
            for i in range(count):
                f.seek(dev_block(self.layout, dsu_block + i) * BS)
                out += f.read(BS)
        return out

    def snapshot(self):
        copy = self.top / 'userdata.before'
        subprocess.run(['cp', '--sparse=always', str(self.userdata), str(copy)], check=True)
        return copy


def mkimage(path, seed, size, volume='System', launchers=('launchd', 'launchd.darwin')):
    tree = Path(str(path) + '.tree')
    (tree / 'sbin').mkdir(parents=True)
    for name in launchers:
        (tree / 'sbin' / name).write_bytes(b'#' + name.encode())
    (tree / 'payload').write_bytes(random.Random(seed).randbytes(size))
    subprocess.run([sys.executable, str(MKAPFS), '-o', str(path), '%s=%s' % (volume, tree)], check=True, stdout=subprocess.DEVNULL)
    shutil.rmtree(tree)
    return Path(path)


IMAGES = None


def images():
    global IMAGES
    if IMAGES is None:
        top = Path(tempfile.mkdtemp(prefix='update-system-images-'))
        IMAGES = {'dir': top, 'new': mkimage(top / 'new.apfs', 1, 3000000), 'old': mkimage(top / 'old.apfs', 2, 5000000),
                  'notours': mkimage(top / 'data.apfs', 3, 10000, volume='Data'),
                  'nolaunchd': mkimage(top / 'nolaunchd.apfs', 4, 10000, launchers=('launchd',))}
        IMAGES['junk'] = top / 'junk.img'
        IMAGES['junk'].write_bytes(random.Random(5).randbytes(16 * BS))
        IMAGES['toobig'] = top / 'toobig.img'      # one block more than the system part: sparse
        with open(IMAGES['toobig'], 'wb') as f:
            f.truncate((SYSTEM_END + 1) * BS)
    return IMAGES


def tearDownModule():
    if IMAGES is not None:
        shutil.rmtree(IMAGES['dir'], ignore_errors=True)


class Base(unittest.TestCase):
    layout = LAYOUT

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='update-system-')).resolve()
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.img = images()
        self.assertEqual(self.img['new'].stat().st_size, 1082 * BS, 'the plans below are for an image of 1082 blocks')

    def phone(self, **kw):
        kw.setdefault('layout', self.layout)
        p = DsuPhone(self.tmp, self.img['old'], **kw)
        self.before = p.snapshot()
        return p

    def tool(self, phone, image, *flags, **env):
        r = subprocess.run([sys.executable, str(TOOL), str(image)] + list(flags), env=phone.env(**env),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=600)
        return r.returncode, r.stdout

    def nothing_changed(self, phone, out):
        self.assertEqual(changed_blocks(self.before, phone.userdata), set(), out)
        self.assertFalse((phone.root / WORK.lstrip('/')).exists(), 'the tool left %s behind' % WORK)

    def refused(self, phone, image, why, *flags):
        rc, out = self.tool(phone, image, *flags)
        self.assertEqual(rc, 1, out)
        self.assertIn('REFUSED', out)
        self.assertIn(why, out)
        self.assertIn('nothing was written', out)
        self.nothing_changed(phone, out)
        return out


# ---- the parts, alone -------------------------------------------------------------------------------------------------

class Parts(unittest.TestCase):
    def test_where_the_data_begins(self):
        self.assertEqual(us.system_end_blocks(), SYSTEM_END)
        self.assertIn('STORE=$((%d * 4096))' % SYSTEM_END, INSTALL.read_text(),
                      'install-system.sh and the board must agree on where iOS\'s data begins')

    def test_metadata_is_read(self):
        lp = us.parse_lp_metadata(lp_metadata(dsu_parts()))
        self.assertEqual(lp['extents'], LAYOUT)
        self.assertEqual((lp['device'], lp['device_bytes']), ('userdata', USERDATA_BLOCKS * BS))
        lp = us.parse_lp_metadata(lp_metadata(dsu_parts(), header_size=256))
        self.assertEqual(lp['extents'], LAYOUT)

    def bad(self, data, why):
        with self.assertRaises(us.Refused) as e:
            us.parse_lp_metadata(data)
        self.assertIn(why, str(e.exception))

    def test_metadata_refused(self):
        good = lp_metadata(dsu_parts())
        flip = lambda at: good[:at] + bytes([good[at] ^ 1]) + good[at + 1:]  # noqa: E731
        self.bad(flip(44), 'geometry fails its checksum')
        self.bad(flip(4096 + 100), 'header fails its checksum')
        self.bad(flip(len(good) - 70), 'tables fail their checksum')
        self.bad(good[:4096] + b'\0' * 200, 'header is not')
        self.bad(good + b'\0', 'header says')
        self.bad(good[:-1], 'header says')
        self.bad(lp_metadata([('userdata_gsi', as_sectors(USERDATA_GSI))]), 'no system_gsi')
        self.bad(lp_metadata([('system_gsi', [])]), 'no system_gsi')
        self.bad(lp_metadata(dsu_parts() + [('system_gsi', as_sectors([(2950000, 10)]))]), 'names system_gsi twice')
        self.bad(lp_metadata([('system_gsi', as_sectors(LAYOUT[:2]) + as_sectors(LAYOUT[2:], kind=1))]), 'not linear')
        self.bad(lp_metadata([('system_gsi', as_sectors(LAYOUT[:2]) + as_sectors(LAYOUT[2:], device=1))],
                             devices=(('userdata', USERDATA_BLOCKS * BS), ('sdb', USERDATA_BLOCKS * BS))), 'not all on one device')
        self.bad(lp_metadata([('system_gsi', as_sectors(LAYOUT, device=1))]), 'not all on one device')
        self.bad(lp_metadata([('system_gsi', [(8000, 2403, 0, 0)])]), 'not whole 4 KB blocks')
        self.bad(lp_metadata([('system_gsi', [(8004, 2400, 0, 0)])]), 'not whole 4 KB blocks')
        self.bad(lp_metadata([('system_gsi', as_sectors(LAYOUT)), ('userdata_gsi', as_sectors([(2200000 + 99999, 10)]))]),
                 'overlap')
        self.bad(lp_metadata([('system_gsi', as_sectors(LAYOUT + [(1200, 300)]))]), 'overlap')
        self.bad(lp_metadata([('system_gsi', as_sectors(LAYOUT + [(USERDATA_BLOCKS - 5, 10)]))]), 'past the device')
        # a table that is not where its header says, with every checksum right
        data = bytearray(lp_metadata(dsu_parts()))
        struct.pack_into('<I', data, 4096 + 92 + 8, 32)
        data[4096 + 12:4096 + 44] = bytes(32)
        data[4096 + 12:4096 + 44] = hashlib.sha256(bytes(data[4096:4096 + 128])).digest()
        self.bad(bytes(data), 'not where or what')
        self.assertEqual(us.parse_lp_metadata(resum(lp_metadata(dsu_parts())))['extents'], LAYOUT)

    @unittest.skipIf(shutil.which('wslpath') is None, 'not WSL')
    def test_windows_adb_gets_windows_paths(self):
        phone = us.Phone()
        phone.adb = 'adb.exe'
        self.assertTrue(phone.local(str(TOOL)).startswith('\\\\'), phone.local(str(TOOL)))
        phone.adb = 'adb'
        self.assertEqual(phone.local(str(TOOL)), str(TOOL))

    def test_plan(self):
        dsu = {'extents': LAYOUT, 'blocks': sum(n for _, n in LAYOUT), 'device_blocks': USERDATA_BLOCKS}
        self.assertEqual(us.make_plan(dsu, 1082, SYSTEM_END), [(0, 1000, 300), (300, 2900000, 700), (1000, 20000, 82)])
        whole = us.make_plan(dsu, SYSTEM_END, SYSTEM_END)        # an image that fills the system part exactly
        self.assertEqual(sum(n for _, _, n in whole), SYSTEM_END)
        self.assertEqual(whole[-1], (901000, 1000000, 1141368))
        for blocks in (SYSTEM_END + 1, 0):
            with self.assertRaises(us.Refused):
                us.make_plan(dsu, blocks, SYSTEM_END)
        crossing = dict(dsu, extents=CROSSING)
        self.assertEqual(us.make_plan(crossing, SYSTEM_END, SYSTEM_END)[-1], (901000, 1000000, 1141368))
        self.assertEqual(us.pieces(CROSSING, SYSTEM_END, 100), [(SYSTEM_END, 1000000 + 1141368, 50), (SYSTEM_END + 50, 2200000, 50)])
        # extents that put one userdata block in both parts: refused, whatever the rest says
        with self.assertRaises(us.Refused):
            us.make_plan(dict(dsu, extents=[(1000, 300), (5000, SYSTEM_END), (1100, 100)], blocks=SYSTEM_END + 400), 300, SYSTEM_END)
        with self.assertRaises(us.Refused):      # a DSU that ends before the image does
            us.pieces([(1000, 300)], 0, 301)

    def test_images(self):
        blocks, sha = us.check_image(self.img()['new'], SYSTEM_END)
        self.assertEqual(blocks * BS, self.img()['new'].stat().st_size)
        self.assertEqual(sha, hashlib.sha256(self.img()['new'].read_bytes()).hexdigest())
        for name, why in (('toobig', 'before iOS\'s data begins'), ('junk', 'not an APFS image'),
                          ('notours', 'not one "System"'), ('nolaunchd', 'no file /sbin/launchd.darwin')):
            with self.assertRaises(us.Refused) as e:
                us.check_image(self.img()[name], SYSTEM_END)
            self.assertIn(why, str(e.exception), name)
        with self.assertRaises(us.Refused):     # the same image, a block longer than the room
            us.check_image(self.img()['new'], self.img()['new'].stat().st_size // BS - 1)

    @staticmethod
    def img():
        return images()


# ---- the whole tool, on the phone of files ------------------------------------------------------------------------------

class Update(Base):
    def test_dry_run_writes_nothing(self):
        p = self.phone()
        rc, out = self.tool(p, self.img['new'])
        self.assertEqual(rc, 0, out)
        self.assertIn('update-system: VERIFIED', out)
        self.assertIn('dry run: nothing was written', out)
        self.assertIn('the plan: 3 pieces', out)
        self.nothing_changed(p, out)

    def check_update(self, p):
        new, old = self.img['new'], self.img['old']
        rc, out = self.tool(p, new, '--write')
        self.assertEqual(rc, 0, out)
        self.assertIn('update-system: OK', out)
        self.assertIn('done:', out)
        blocks = new.stat().st_size // BS
        self.assertEqual(p.read_dsu(0, blocks), new.read_bytes(), 'the system part is not the new image')
        written = {dev_block(p.layout, b) for b in range(blocks)}
        changed = changed_blocks(self.before, p.userdata)
        self.assertTrue(changed <= written, 'blocks outside the image changed: %s' % sorted(changed - written)[:10])
        for d, data in p.ios_data.items():
            self.assertEqual(p.read_dsu(d, 1), data, 'iOS\'s data at DSU block %d changed' % d)
        old_blocks = old.stat().st_size // BS        # (the old image's tail stays: nothing reads past the new container)
        self.assertEqual(p.read_dsu(blocks, old_blocks - blocks), old.read_bytes()[blocks * BS:])
        self.assertFalse((p.root / WORK.lstrip('/')).exists(), out)
        # and then: --compare says so, read only
        snap = p.snapshot()
        rc, out = self.tool(p, new, '--compare')
        self.assertEqual(rc, 0, out)
        self.assertIn('iOS starts from exactly', out)
        rc, out = self.tool(p, old, '--compare')
        self.assertEqual(rc, 3, out)
        self.assertIn('is NOT', out)
        self.assertEqual(changed_blocks(snap, p.userdata), set())
        # an update with the same image again: allowed, nothing changes
        rc, out = self.tool(p, new, '--write')
        self.assertEqual(rc, 0, out)
        self.assertEqual(changed_blocks(snap, p.userdata), set())

    def test_update_keeps_the_data(self):
        self.check_update(self.phone())

    def test_update_with_an_extent_across_the_data_begin(self):
        self.check_update(self.phone(layout=CROSSING))

    def test_images_refused(self):
        p = self.phone()
        self.refused(p, self.img['toobig'], 'it would overwrite iOS\'s data', '--write')
        self.refused(p, self.img['junk'], 'not an APFS image', '--write')
        self.refused(p, self.img['notours'], 'not one "System"', '--write')
        self.refused(p, self.img['nolaunchd'], 'no file /sbin/launchd.darwin', '--write')
        self.refused(p, self.tmp / 'nothing.apfs', 'no image', '--write')

    def test_metadata_refused(self):
        for meta, why in ((lp_metadata(dsu_parts())[:-1], 'header says'),
                          (lp_metadata(dsu_parts(LAYOUT + [(1100, 10)])), 'overlap'),
                          (lp_metadata(dsu_parts(), devices=(('sdq', USERDATA_BLOCKS * BS),)), 'not on userdata'),
                          (lp_metadata(dsu_parts(), devices=(('userdata', (USERDATA_BLOCKS + 1) * BS),)), 'the DSU\'s description says'),
                          (lp_metadata([('system_gsi', as_sectors([(1000, 300), (2900000, 700), (20000, 900000)]))]),
                           'no room for iOS\'s data')):
            with self.subTest(why=why):
                shutil.rmtree(self.tmp)
                self.tmp.mkdir()
                p = self.phone(metadata=meta)
                self.refused(p, self.img['new'], why, '--write')

    def test_phone_refused(self):
        p = self.phone()
        meta = p.root / 'metadata/gsi/dsu'
        steps = [
            (lambda: p.prop('ro.product.device', 'zeus'), lambda: p.prop('ro.product.device', 'popsicle'), 'not a Xiaomi 17 Pro Max'),
            (lambda: p.prop('ro.gsid.image_running', '1'), lambda: p.prop('ro.gsid.image_running', '0'), 'running from its DSU'),
            (lambda: p.set_state(gsi='normal'), lambda: p.set_state(gsi='installed'), 'has no DSU'),
            (lambda: (p.root / 'dev/block/mapper').mkdir() or (p.root / 'dev/block/mapper/system_gsi').write_text(''),
             lambda: shutil.rmtree(p.root / 'dev/block/mapper'), 'in use'),
            (lambda: shutil.copytree(meta / 'dsu', meta / 'dsu2'), lambda: shutil.rmtree(meta / 'dsu2'), '2 lp_metadata files'),
            (lambda: os.rename(meta / 'dsu/lp_metadata', meta / 'dsu/lp_metadata.x'),
             lambda: os.rename(meta / 'dsu/lp_metadata.x', meta / 'dsu/lp_metadata'), '0 lp_metadata files'),
            (lambda: os.truncate(p.root / 'data/gsi/dsu/system_gsi.img.0000', (p.dsu_blocks - 1) * BS),
             lambda: os.truncate(p.root / 'data/gsi/dsu/system_gsi.img.0000', p.dsu_blocks * BS), 'not as large as its extents'),
            (lambda: os.rename(p.root / 'data/gsi/dsu/system_gsi.img.0000', p.root / 'data/gsi/dsu/x'),
             lambda: os.rename(p.root / 'data/gsi/dsu/x', p.root / 'data/gsi/dsu/system_gsi.img.0000'), 'no system_gsi.img.NNNN'),
        ]
        for spoil, mend, why in steps:
            with self.subTest(why=why):
                spoil()
                self.refused(p, self.img['new'], why, '--write')
                mend()
        rc, out = self.tool(p, self.img['new'])
        self.assertEqual(rc, 0, 'mended, the phone is taken again: ' + out)

    def test_compare_that_cannot_finish_is_no_answer(self):
        """the phone's half stopping before it compared: neither "exactly" nor "NOT", and nothing written"""
        p = self.phone()
        odd = self.tmp / 'odd'                  # a blockdev that gives another size from its second question on
        odd.mkdir()
        (odd / 'blockdev').write_text('#!/bin/sh\nn=$(cat "%s/n" 2> /dev/null || echo 0); echo $((n + 1)) > "%s/n"\n'
                                      '[ "$1" = --getsize64 ] && [ "$n" -ge 1 ] && { echo 4096; exit 0; }\nexec "%s/blockdev" "$@"\n'
                                      % (odd, odd, p.bin))
        (odd / 'blockdev').chmod(0o755)
        rc, out = self.tool(p, self.img['old'], '--compare', PATH='%s:%s:%s' % (odd, p.bin, os.environ['PATH']))
        self.assertEqual(rc, 1, out)
        self.assertIn('could not compare', out)
        self.assertNotIn('is NOT', out)
        self.assertNotIn('exactly', out)
        self.nothing_changed(p, out)

    def test_userdata_by_another_name(self):
        """a description that names the partition by its node (sda34): taken, it is userdata's"""
        p = self.phone(metadata=lp_metadata(dsu_parts(), devices=(('sda34', USERDATA_BLOCKS * BS),)))
        rc, out = self.tool(p, self.img['new'])
        self.assertEqual(rc, 0, out)
        self.nothing_changed(p, out)

    def test_no_system_image_at_the_start(self):
        p = DsuPhone(self.tmp, None)        # (a DSU whose start is not ours: zeros, or another image's extents)
        self.before = p.snapshot()
        self.refused(p, self.img['new'], 'does not begin with an iOS system image', '--write')

    def test_an_update_still_running_is_left_alone(self):
        p = self.phone()
        work = p.root / WORK.lstrip('/')
        work.mkdir(parents=True)
        (work / 'running').write_text('%d\n' % os.getpid())
        rc, out = self.tool(p, self.img['new'], '--write')
        self.assertEqual(rc, 1, out)
        self.assertIn('still being written', out)
        self.assertTrue((work / 'running').exists(), 'the running update\'s files were taken away')
        self.assertEqual(changed_blocks(self.before, p.userdata), set())

    @unittest.skipIf(os.geteuid() == 0, 'root writes to a read-only file')
    def test_userdata_that_cannot_be_written(self):
        p = self.phone()
        p.userdata.chmod(0o444)
        for flags in ((), ('--write',)):
            rc, out = self.tool(p, self.img['new'], *flags)
            self.assertEqual(rc, 1, out)
            self.assertIn('cannot be opened for writing', out)
            self.assertIn('nothing was written', out)
            self.nothing_changed(p, out)
        p.userdata.chmod(0o644)

    def test_a_write_that_stops_half_way(self):
        p = self.phone()
        broken = self.tmp / 'broken'            # a dd that fails on the second piece (userdata block 2900000)
        broken.mkdir()
        (broken / 'dd').write_text('#!/bin/sh\nfor a; do [ "$a" = seek=2900000 ] && exit 1; done\nexec %s "$@"\n' % shutil.which('dd'))
        (broken / 'dd').chmod(0o755)
        rc, out = self.tool(p, self.img['new'], '--write', PATH='%s:%s:%s' % (broken, p.bin, os.environ['PATH']))
        self.assertEqual(rc, 1, out)
        self.assertIn('half written', out)
        self.assertIn('iOS\'s data was not touched', out)
        changed = changed_blocks(self.before, p.userdata)
        self.assertTrue(changed and changed <= set(range(1000, 1300)), 'not the first piece alone: %s' % sorted(changed)[:5])
        self.assertFalse((p.root / WORK.lstrip('/')).exists(), out)
        # ... and the next update puts it right (the DSU's first block is the new image's by then)
        rc, out = self.tool(p, self.img['new'], '--write')
        self.assertEqual(rc, 0, out)
        self.assertEqual(p.read_dsu(0, 1082), self.img['new'].read_bytes())
        self.assertTrue(changed_blocks(self.before, p.userdata) <= {dev_block(p.layout, b) for b in range(1082)})


# ---- the phone's half, given plans that are not right ------------------------------------------------------------------

class PhoneHalf(Base):
    def setUp(self):
        super().setUp()
        self.p = self.phone()
        os.environ['IOS_HYPER_PHONE_ROOT'] = str(self.p.root)
        self.addCleanup(os.environ.pop, 'IOS_HYPER_PHONE_ROOT')
        os.environ['ADB'] = str(self.p.bin / 'adb')
        self.addCleanup(os.environ.pop, 'ADB')
        env_path = os.environ['PATH']
        os.environ['PATH'] = '%s:%s' % (self.p.bin, env_path)
        self.addCleanup(os.environ.__setitem__, 'PATH', env_path)
        os.environ['FAKE_PHONE'] = str(self.p.state)
        self.addCleanup(os.environ.pop, 'FAKE_PHONE')
        blocks, sha = us.check_image(self.img['new'], SYSTEM_END)
        dsu = us.inspect(us.Phone(), SYSTEM_END)
        self.plan = us.plan_text(dsu, SYSTEM_END, us.make_plan(dsu, blocks, SYSTEM_END), blocks, sha)
        self.work = self.p.root / WORK.lstrip('/')
        self.work.mkdir(parents=True)
        shutil.copyfile(self.img['new'], self.work / 'system.img')

    def run_plan(self, text, mode='write'):
        (self.work / 'plan').write_text(text)
        r = subprocess.run(['sh', str(PHONE_SCRIPT), str(self.work / 'plan'), mode], env=self.p.env(),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=300)
        return r.returncode, r.stdout

    def test_the_plan_as_made_goes_in(self):
        rc, out = self.run_plan(self.plan, 'verify')
        self.assertEqual((rc, out.splitlines()[-1]), (0, 'update-system: VERIFIED'), out)
        rc, out = self.run_plan(self.plan)
        self.assertEqual((rc, out.splitlines()[-1]), (0, 'update-system: OK'), out)
        self.assertEqual(self.p.read_dsu(0, 1082), self.img['new'].read_bytes())
        rc, out = self.run_plan(self.plan, 'check')
        self.assertEqual(out.splitlines()[-1], 'update-system: SAME', out)

    def tampered(self, old, new, why):
        self.assertIn(old, self.plan)
        rc, out = self.run_plan(self.plan.replace(old, new, 1))
        self.assertEqual(rc, 1, out)
        self.assertIn(why, out)
        self.assertIn('nothing was written', out)
        self.assertEqual(changed_blocks(self.before, self.p.userdata), set(), out)

    def test_tampered_plans_write_nothing(self):
        cases = [
            ('write 0 1000 300\n', 'write 0 1001 300\n', 'not where the extents put it'),
            ('write 0 1000 300\nwrite 300 2900000 700\n', 'write 0 1000 1000\n', 'crosses the end of its extent'),
            ('write 300 2900000 700\n', 'write 301 2900000 700\n', 'do not follow one another'),
            ('write 1000 20000 82\n', 'write 1000 20000 81\n', 'the pieces end at DSU block 1081'),
            ('write 1000 20000 82\n', 'write 1000 20000 82\nwrite 1082 20082 1\n', 'the pieces end at DSU block 1083'),
            ('system-end %d\n' % SYSTEM_END, 'system-end 1000\n', 'reaches iOS\'s data'),
            ('system-end %d\n' % SYSTEM_END, 'system-end 02042368\n', 'not a count of blocks'),
            ('extent 1000 300\n', 'extent 1000 300\nextent 1200 300\n', 'share userdata block'),
            ('extent 2200000 100000\n', 'extent 2200000 1000000\n', 'past userdata\'s end'),
            ('extent 2200000 100000\n', 'extent 2200000 9999999999\n', 'not two counts of blocks'),
            ('extent 2200000 100000\n', '', 'no data part'),
            ('extent 2200000 100000\n', 'extent 2200000 1\n', 'crosses the end of its extent'),
            ('guard %d 2200000' % SYSTEM_END, 'guard %d 2200001' % SYSTEM_END, 'not where the extents put it'),
            ('\nend\n', '\n', 'not whole'),
            ('metadata /metadata/gsi/dsu/dsu/lp_metadata ', 'metadata /metadata/gsi/dsu/dsu/lp_metadata 0', 'is not what update-system.py read'),
            ('device /dev/block/sda34 ', 'device /dev/block/sda33 ', 'not the userdata partition'),
            ('first ', 'first 0', 'first block is not what'),
            ('guard-sum ', 'guard-sum 0', 'first data blocks are not what'),
            ('image %s/system.img 1082 ' % WORK, 'image %s/system.img 1082 0' % WORK, 'not the image'),
        ]
        for old, new, why in cases:
            with self.subTest(why=why, new=new):
                self.tampered(old, new, why)

    def test_a_cut_cable_does_not_stop_it(self):
        """(the phone's half ignores the hang-up a pulled cable sends it)"""
        (self.work / 'plan').write_text(self.plan)
        proc = subprocess.Popen(['sh', str(PHONE_SCRIPT), str(self.work / 'plan'), 'write'], env=self.p.env(),
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        first = proc.stdout.readline()
        self.assertIn('writer', first)
        proc.send_signal(1)                 # SIGHUP
        proc.stdout.close()                 # and its output gone (SIGPIPE on the next line)
        self.assertEqual(proc.wait(timeout=300), 0)
        self.assertEqual(self.p.read_dsu(0, 1082), self.img['new'].read_bytes())
        self.assertFalse((self.work / 'running').exists())


# ---- install-system.sh: gsid's one-shot start in the middle of it ------------------------------------------------------

class Install(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='install-system-')).resolve()
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.p = FakePhone(self.tmp)
        self.p.set_state(gsi='normal')
        self.img = self.tmp / 'system27.apfs'
        self.img.write_bytes(random.Random(7).randbytes(4 * BS))
        self.copy = self.p.root / 'data/local/tmp/ios-hyper-system.img'

    def install(self, *args, **env):
        env.setdefault('IOS_HYPER_TRIES', '20')
        r = subprocess.run(['bash', str(INSTALL)] + list(args), env=self.p.env(**env), stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=300)
        return r.returncode, r.stdout

    def done(self, rc, out, disabled=1):
        self.assertEqual(rc, 0, out)
        s = self.p.get_state()
        self.assertEqual((s['gsi'], s.get('disabled')), ('installed', disabled), out)
        self.assertEqual(s['calls'][-1], 'status', out)
        self.assertIn('install-system.sh: done', out)
        self.assertFalse(self.copy.exists(), 'the copy of the image was left on the phone')

    def test_as_before_when_the_phone_stays(self):
        rc, out = self.install(str(self.img), '64')
        self.done(rc, out)
        self.assertNotIn('dropped', out)

    def test_the_phone_restarts_at_the_end(self):
        self.p.set_state(install='reboots', away=12)     # (longer than the six tries of one command)
        rc, out = self.install(str(self.img), '64')
        self.assertIn('write system 100 %', out)
        self.assertIn('the connection to the phone dropped', out)
        self.assertIn('waiting for the phone in HyperOS', out)
        self.done(rc, out)
        self.assertEqual(self.p.get_state()['offline'], 0, 'it went on before the phone was back')

    def test_gsid_busy_after_the_install(self):
        self.p.set_state(busy=2)
        rc, out = self.install(str(self.img), '64')
        self.done(rc, out)
        self.assertEqual(self.p.get_state()['calls'].count('disable'), 3, out)

    def test_a_failed_install(self):
        self.p.set_state(install='fails')
        rc, out = self.install(str(self.img), '64')
        self.assertEqual(rc, 1, out)
        self.assertIn('did not get installed', out)
        self.assertIn('gsi_tool wipe', out)
        self.assertNotIn('disable', self.p.get_state()['calls'])
        self.assertFalse(self.copy.exists())

    def test_the_phone_does_not_come_back(self):
        self.p.set_state(install='reboots', away=1000)
        rc, out = self.install(str(self.img), '64', IOS_HYPER_TRIES='3')
        self.assertEqual(rc, 1, out)
        self.assertIn('install-system.sh --finish', out)
        # ... later, the phone back: --finish does the rest
        self.p.set_state(offline=0)
        self.done(*self.install('--finish'))

    def test_a_phone_with_a_dsu_is_sent_to_the_update(self):
        self.p.set_state(gsi='installed')
        rc, out = self.install(str(self.img), '64')
        self.assertEqual(rc, 1, out)
        self.assertIn('update-system.py', out)
        self.assertNotIn('install', self.p.get_state().get('calls', [])[1:])


if __name__ == '__main__':
    unittest.main()
