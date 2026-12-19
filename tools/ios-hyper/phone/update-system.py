#!/usr/bin/env python3
"""Put a new iOS system image on the phone and keep iOS's data (apps, photos, settings): an update, not a reinstall.

usage: tools/ios-hyper/phone/update-system.py SYSTEM.apfs             check everything and say what would be written:
                                                                     writes nothing to the DSU (the default)
       tools/ios-hyper/phone/update-system.py SYSTEM.apfs --write     write it: iOS's system part only, read back and compared
       tools/ios-hyper/phone/update-system.py SYSTEM.apfs --compare   read only: is SYSTEM.apfs the system iOS starts from now?

(The check and --compare put two small text files in /data/local/tmp/ioshyper-update -- the plan and the phone's half,
which checks the plan there -- and take them away again; --write puts a copy of the image there too.)

The phone in HyperOS, USB debugging on, root for the shell (KernelSU/Magisk: "Shell"), and iOS already on its storage
(install-system.sh made the DSU). SYSTEM.apfs is the build's system27.apfs.

(2026-12-14) Where iOS is. The DSU that install-system.sh makes (Android's Dynamic System Update image "system_gsi",
64, 128 or 256 GB) holds two things one after the other: iOS's system image from its first byte, and from its block
DSU_DARWIN on (4096-byte blocks; loader { dsu-darwin } of arch/arm64/boot/dts/popsicle/board.dts, 2042368 = 7.8 GiB
in) iOS's own data, /private/var, which the kernel writes while iOS runs. An update rewrites the first part and never
a byte of the second, so a new system image may be at most DSU_DARWIN blocks long: a longer one is refused.

(2026-12-14) How it is written, and why that way. The DSU is a pinned file of gsid's in /data
(/data/gsi/dsu/system_gsi.img.0000), but its bytes are not written through that file. /data is encrypted under the
metadata key (dm-default-key); gsid wrote the image beneath that, in plain, through a dm-linear map of the file's blocks
on the raw userdata partition, and the loader reads it back from there the same way (arch/arm64/boot/src/dsu.c).
Written through the file system the bytes would land encrypted and iOS would lose its system; and dd without
conv=notrunc truncates the file, which is how a tester lost his whole DSU. So this writes where gsid wrote: on the
userdata partition, at the blocks that Android's own description of the image gives as its extents -- the
lp_metadata in /metadata/gsi/dsu/SLOT/, read whole with its three checksums, the same table the loader starts iOS
from. Nothing about the extents is assumed or worked out another way.
The other ways, and why not them: gsi_tool cannot write into an installed image (install makes a new one, which is the
wipe this is meant to avoid); a dm-linear map made with dmctl does the same writes through the same extents, but
cannot be tried anywhere but on a phone and stays behind if anything stops half way; the loader's "oem dsu patch"
writes through the extents too, but only from its fastboot, a download's worth at a time, and does not know where
iOS's data begins.

(2026-12-14) What keeps a mistake away from data:
  - everything is read and checked before a byte is written: the phone, root, the DSU installed and not running,
    exactly one lp_metadata with a system_gsi, its checksums, every extent linear, in whole blocks, on userdata and
    apart from every other; the DSU's files as large as its extents; its first block an iOS system image's
    superblock; the new image an APFS container of this project's (one volume "System", our /sbin/launchd and Apple's
    /sbin/launchd.darwin beside it) and no longer than the room before the data;
  - the plan (pieces: DSU block, userdata block, count) is made here and checked here and again on the phone by
    update-system-phone.sh with its own arithmetic: each piece inside one extent and where that extent puts it, the
    pieces one after another from DSU block 0 to the image's end, no two extents sharing a block; here besides, no
    piece touches a block that holds any of the DSU's blocks from DSU_DARWIN on;
  - nothing is written without --write; then the phone writes by itself (a cable pulled half way does not stop it),
    reads every piece back and compares its sha256 with the image's, and hashes the first 16 MiB of iOS's data before
    and after: they must not change.

IOS_HYPER_PHONE_ROOT (the host tests only, workbench/update_system_test.py): every phone path under that directory.
ADB: the adb to use (default adb; from WSL, Windows' own works too: ADB=adb.exe).
"""
import hashlib
import os
import re
import shlex
import struct
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, os.path.join(REPO, 'tools', 'apfs'))
import apfs  # noqa: E402

BS = 4096
BOARD_DTS = os.path.join(REPO, 'arch', 'arm64', 'boot', 'dts', 'popsicle', 'board.dts')
PHONE_SCRIPT = os.path.join(HERE, 'update-system-phone.sh')
USERDATA = '/dev/block/by-name/userdata'
META_DIR = '/metadata/gsi/dsu'
DSU_DIR = '/data/gsi/dsu'
WORK = '/data/local/tmp/ioshyper-update'
GUARD_BLOCKS = 4096             # the first 16 MiB of iOS's data, hashed before and after a write
GUARD_PIECES = 8
# Android's shell (mksh) counts in 32 bits: the phone's half works in blocks of 4096, all of them below 10^9 (4 TB)
MAX_BLOCKS = 10 ** 9
VOLUME = 'System'
LAUNCHERS = ('/sbin/launchd', '/sbin/launchd.darwin')  # (darwin/tools/mkimage26.py: our stage0, Apple's launchd)

LP_GEOMETRY_MAGIC = 0x616c4467
LP_HEADER_MAGIC = 0x414c5030
LP_GEOMETRY_SIZE = 4096
LP_TARGET_LINEAR = 0


class Refused(Exception):
    pass


def gb(n):
    return '%.1f GB' % (n / 1e9)


def say(text):
    print('update-system: ' + text, flush=True)


def system_end_blocks(path=BOARD_DTS):
    """Where iOS's data begins in the DSU, in blocks: the board's loader { dsu-darwin }, the number the loader gives
    the kernel as the first block it may write (arch/arm64/boot/src/ufs_service.c)."""
    try:
        with open(path) as f:
            found = re.findall(r'^\s*dsu-darwin\s*=\s*<(\d+)>;', f.read(), re.M)
    except OSError as e:
        raise Refused('cannot read %s: %s' % (path, e))
    if len(found) != 1 or int(found[0]) <= 0:
        raise Refused('%s does not say once where iOS\'s data begins (loader { dsu-darwin })' % path)
    return int(found[0])


# ---- Android's description of the DSU: liblp's image file (geometry, header, tables), as libfiemap writes it ----

def _name(raw):
    try:
        return raw.split(b'\0', 1)[0].decode('ascii')
    except UnicodeDecodeError:
        raise Refused('a name in the lp_metadata is not text')


def parse_lp_metadata(data):
    """system_gsi's extents and the device they are on, from an lp_metadata file; Refused if anything in it is not as
    liblp writes one: the geometry (4096 bytes), the header and the tables, each with its sha256, and nothing after."""
    if len(data) < LP_GEOMETRY_SIZE + 128:
        raise Refused('the lp_metadata is too short (%d bytes)' % len(data))
    magic, struct_size = struct.unpack_from('<II', data, 0)
    if magic != LP_GEOMETRY_MAGIC or struct_size != 52:
        raise Refused('the lp_metadata does not begin with a geometry block')
    geometry = bytearray(data[:52])
    want = bytes(geometry[8:40])
    geometry[8:40] = bytes(32)
    if hashlib.sha256(geometry).digest() != want:
        raise Refused('the lp_metadata\'s geometry fails its checksum')
    h = LP_GEOMETRY_SIZE
    magic, major, minor, header_size = struct.unpack_from('<IHHI', data, h)
    if magic != LP_HEADER_MAGIC or major != 10 or minor > 2 or header_size not in (128, 256):
        raise Refused('the lp_metadata\'s header is not one of liblp\'s (version %d.%d, %d bytes)' % (major, minor, header_size))
    if len(data) < h + header_size:
        raise Refused('the lp_metadata ends inside its header')
    header = bytearray(data[h:h + header_size])
    want = bytes(header[12:44])
    header[12:44] = bytes(32)
    if hashlib.sha256(header).digest() != want:
        raise Refused('the lp_metadata\'s header fails its checksum')
    tables_size = struct.unpack_from('<I', data, h + 44)[0]
    t = h + header_size
    if len(data) != t + tables_size:
        raise Refused('the lp_metadata is %d bytes, its header says %d' % (len(data), t + tables_size))
    tables = data[t:]
    if hashlib.sha256(tables).digest() != data[h + 48:h + 80]:
        raise Refused('the lp_metadata\'s tables fail their checksum')

    def table(at, entry):
        offset, count, size = struct.unpack_from('<III', data, h + at)
        if size != entry or offset + count * size > tables_size:
            raise Refused('a table of the lp_metadata is not where or what its header says')
        return [tables[offset + i * size:offset + (i + 1) * size] for i in range(count)]

    partitions, extents, devices = table(80, 52), table(92, 24), table(116, 64)
    table(104, 48)
    devs = [(_name(d[24:60]), struct.unpack_from('<Q', d, 16)[0]) for d in devices]
    parts = {}
    for p in partitions:
        name = _name(p[:36])
        first, count = struct.unpack_from('<II', p, 40)
        if first + count > len(extents):
            raise Refused('partition %s of the lp_metadata has extents past its table' % name)
        if name in parts:
            raise Refused('the lp_metadata names %s twice' % name)
        parts[name] = [struct.unpack_from('<QIQI', e) for e in extents[first:first + count]]   # sectors, type, start, device
    mine = parts.get('system_gsi')
    if not mine:
        raise Refused('the lp_metadata has no system_gsi with extents')
    source = mine[0][3]
    for sectors, kind, start, dev in mine:
        if kind != LP_TARGET_LINEAR:
            raise Refused('an extent of system_gsi is not linear')
        if dev != source or dev >= len(devs):
            raise Refused('the extents of system_gsi are not all on one device')
        if sectors == 0 or sectors % 8 or start % 8:
            raise Refused('an extent of system_gsi is not whole 4 KB blocks (sector %d, %d sectors)' % (start, sectors))
    device, device_bytes = devs[source]
    # every linear extent of every partition on that device: no two share a sector, none past its end
    spans = sorted((start, start + sectors, name) for name, es in parts.items()
                   for sectors, kind, start, dev in es if kind == LP_TARGET_LINEAR and dev == source)
    for a, b in zip(spans, spans[1:]):
        if b[0] < a[1]:
            raise Refused('extents of %s and %s overlap at sector %d' % (a[2], b[2], b[0]))
    if spans[-1][1] * 512 > device_bytes:
        raise Refused('an extent of %s ends past the device (%s)' % (spans[-1][2], device))
    return {'device': device, 'device_bytes': device_bytes, 'partitions': sorted(parts),
            'extents': [(start // 8, sectors // 8) for sectors, kind, start, dev in mine]}


# ---- the new image --------------------------------------------------------------------------------------------------

def check_image(path, system_end):
    """(blocks, sha256) of a system image that may go into the DSU's system part; Refused for anything else"""
    try:
        size = os.path.getsize(path)
    except OSError as e:
        raise Refused('no image %s (%s)' % (path, e.strerror))
    if size == 0 or size % BS:
        raise Refused('%s is not whole 4096-byte blocks' % path)
    if size > system_end * BS:
        raise Refused('%s is %s, more than the %s before iOS\'s data begins: written, it would overwrite iOS\'s data'
                      % (path, gb(size), gb(system_end * BS)))
    why = None
    try:
        c = apfs.Container(path)
        try:
            if c.nx['block_size'] != BS or c.nx['block_count'] * BS != size:
                why = 'its container is %d blocks of %d bytes, the file %d bytes' % (c.nx['block_count'], c.nx['block_size'], size)
            else:
                vols = c.volumes()
                if [v.volname for v in vols] != [VOLUME]:
                    why = 'its volumes are %s, not one "%s"' % ([v.volname for v in vols], VOLUME)
                else:
                    for f in LAUNCHERS:
                        found = vols[0].lookup(f)
                        if found is None or found[1] != 8:
                            why = 'it has no file %s' % f
                            break
        finally:
            c.close()
    except Exception as e:      # (whatever a file that is not an APFS image makes the reader trip on)
        why = 'it is not an APFS image (%s)' % e
    if why:
        raise Refused('%s is not an iOS system image of this project\'s build (darwin/tools/mkimage26.py): %s' % (path, why))
    digest = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(8 << 20), b''):
            digest.update(chunk)
    return size // BS, digest.hexdigest()


def check_first_block(block, system_end):
    """The DSU's block 0 as it is now: an iOS system image's container superblock. Its block count."""
    if len(block) != BS:
        raise Refused('the DSU\'s first block could not be read (%d bytes)' % len(block))
    if block[32:36] != b'NXSB' or not apfs.checksum_ok(block) or struct.unpack_from('<I', block, 24)[0] & 0xffff != 1:
        raise Refused('the DSU does not begin with an iOS system image (no APFS container superblock at its first block): '
                      'it is not the DSU install-system.sh made, or its extents are not where its description says')
    block_size, blocks = struct.unpack_from('<IQ', block, 36)
    if block_size != BS or blocks == 0 or blocks > system_end:
        raise Refused('the system image in the DSU says it is %d blocks of %d bytes: not one of this project\'s' % (blocks, block_size))
    return blocks


# ---- the plan -------------------------------------------------------------------------------------------------------

def pieces(extents, first, count):
    """DSU blocks [first, first + count) as (DSU block, userdata block, count), through the extents in their order"""
    out, at, end = [], 0, first + count
    for dev, n in extents:
        lo, hi = max(first, at), min(end, at + n)
        if lo < hi:
            out.append((lo, dev + lo - at, hi - lo))
        at += n
        if at >= end:
            break
    if count <= 0 or sum(p[2] for p in out) != count:
        raise Refused('the DSU is shorter than blocks %d to %d' % (first, end))
    return out


def ranges_apart(a, b):
    """whether no userdata block of pieces `a` is one of pieces `b`"""
    spans = sorted([(dev, dev + n, 0) for _, dev, n in a] + [(dev, dev + n, 1) for _, dev, n in b])
    end = {0: -1, 1: -1}
    for start, stop, side in spans:
        if start < end[1 - side]:
            return False
        end[side] = max(end[side], stop)
    return True


def make_plan(dsu, image_blocks, system_end):
    """the pieces that put an image of image_blocks blocks at the DSU's start, checked against the data part"""
    if image_blocks <= 0 or image_blocks > system_end:
        raise Refused('an image of %d blocks does not fit in the %d before iOS\'s data' % (image_blocks, system_end))
    plan = pieces(dsu['extents'], 0, image_blocks)
    data = pieces(dsu['extents'], system_end, dsu['blocks'] - system_end)
    for img, dev, n in plan:
        if img + n > system_end or dev + n > dsu['device_blocks']:
            raise Refused('a piece of the plan lies outside the system part or userdata')
    if not ranges_apart(plan, data):
        raise Refused('a piece of the plan would touch a block of iOS\'s data')
    return plan


# ---- the phone ------------------------------------------------------------------------------------------------------

class Phone:
    """adb to a phone in HyperOS; commands as root (su -c), each one argument to su: adb exec-out quotes it"""

    def __init__(self):
        self.adb = os.environ.get('ADB', 'adb')
        self.root = os.environ.get('IOS_HYPER_PHONE_ROOT', '')
        self.pushed = False             # (WORK made on the phone: taken away again at the end)

    def p(self, path):
        return self.root + path

    def unp(self, path):
        if not path.startswith(self.root):
            raise Refused('%s is not under the phone\'s root' % path)
        return path[len(self.root):]

    def run(self, *args, binary=False):
        try:
            r = subprocess.run([self.adb] + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=3600)
        except (OSError, subprocess.TimeoutExpired) as e:
            raise Refused('adb: %s' % e)
        if r.returncode != 0:
            raise Refused('adb %s: %s' % (args[0], r.stderr.decode('utf-8', 'replace').strip() or 'failed'))
        return r.stdout if binary else r.stdout.decode('utf-8', 'replace').replace('\r', '')

    def su(self, cmd, binary=False):
        # (exec-out has no exit status of the command: whoever needs one says it in the output)
        return self.run('exec-out', 'su', '-c', cmd, binary=binary)

    def push(self, local, remote):
        self.run('push', self.local(local), self.p(remote))

    def local(self, path):
        """a file of this machine as adb sees it: Windows' adb.exe, used from WSL, reads Windows paths (\\\\wsl.localhost\\...)"""
        if not self.adb.lower().endswith('.exe'):
            return path
        try:
            return subprocess.run(['wslpath', '-w', os.path.abspath(path)], stdout=subprocess.PIPE, check=True,
                                  text=True).stdout.strip()
        except (OSError, subprocess.CalledProcessError) as e:
            raise Refused('cannot give adb.exe the Windows path of %s: %s' % (path, e))


def phone_sha(phone, path):
    return phone.su('sha256sum < %s 2>/dev/null' % shlex.quote(phone.p(path)))[:64]


def inspect(phone, system_end):
    """everything about the phone's DSU this needs, read and checked; writes nothing"""
    if phone.run('get-state').strip() != 'device':
        raise Refused('no phone in HyperOS on adb')
    if phone.su('getprop ro.product.device').strip() != 'popsicle':
        raise Refused('this is not a Xiaomi 17 Pro Max (popsicle)')
    if phone.su('id -u').strip() != '0':
        raise Refused('no root for the shell (grant "Shell" in KernelSU/Magisk)')
    if phone.su('getprop ro.gsid.image_running').strip() == '1':
        raise Refused('the phone is running from its DSU')
    status = (phone.su('gsi_tool status 2>&1').strip().splitlines() or [''])[0]
    if status != 'installed':
        raise Refused('the phone has no DSU (gsi_tool status: %s): put iOS on it with install-system.sh first' % status)
    if phone.su('[ -e %s ] && echo mapped' % phone.p('/dev/block/mapper/system_gsi')).strip():
        raise Refused('the DSU is in use (/dev/block/mapper/system_gsi exists): restart HyperOS and try again')
    if phone.su('[ -f %s ] && kill -0 "$(cat %s)" 2>/dev/null && echo busy' % ((phone.p(WORK + '/running'),) * 2)).strip():
        raise Refused('an update is still being written on the phone (%s/running): wait for it, or restart the phone' % WORK)

    # Android's description of the DSU: exactly one, with a system_gsi
    found = []
    for path in phone.su('ls -d %s/*/lp_metadata 2>/dev/null' % phone.p(META_DIR)).split():
        path = phone.unp(path)
        data = phone.su('cat %s' % shlex.quote(phone.p(path)), binary=True)
        sha = hashlib.sha256(data).hexdigest()
        if phone_sha(phone, path) != sha:
            raise Refused('%s did not come over whole' % path)
        found.append((path, sha, parse_lp_metadata(data)))
    if len(found) != 1:
        raise Refused('%d lp_metadata files with a system_gsi in %s, not one: %s' % (len(found), META_DIR, [f[0] for f in found]))
    meta_path, meta_sha, lp = found[0]

    # the device its extents are on: userdata's own partition, as large as the description says
    node = phone.su('readlink -f %s' % phone.p(USERDATA)).strip()
    if not node:
        raise Refused('no %s' % USERDATA)
    if not re.fullmatch(r'[A-Za-z0-9_.-]+', lp['device']):
        raise Refused('the lp_metadata\'s device is called %r' % lp['device'])
    # (libfiemap names the raw partition under userdata "userdata"; another name has to lead to that same node)
    if lp['device'] != 'userdata':
        theirs = phone.su('for p in %s %s; do [ -e "$p" ] && readlink -f "$p" && break; done'
                          % (phone.p('/dev/block/by-name/' + lp['device']), phone.p('/dev/block/' + lp['device']))).strip()
        if theirs != node:
            raise Refused('the DSU\'s extents are on %s, not on userdata (%s)' % (lp['device'], phone.unp(node)))
    kind = '-f' if phone.root else '-b'
    if phone.su('[ %s %s ] && echo yes' % (kind, node)).strip() != 'yes':
        raise Refused('%s is not a block device' % node)
    size = phone.su('blockdev --getsize64 %s' % node).strip()
    if not size.isdigit() or int(size) != lp['device_bytes'] or int(size) % BS or int(size) // BS >= MAX_BLOCKS:
        raise Refused('userdata (%s) is %s bytes, the DSU\'s description says %d' % (phone.unp(node), size, lp['device_bytes']))
    dsu = {'meta': meta_path, 'meta_sha': meta_sha, 'node': phone.unp(node), 'device_bytes': int(size),
           'device_blocks': int(size) // BS, 'extents': lp['extents'], 'blocks': sum(n for _, n in lp['extents'])}
    for dev, n in dsu['extents']:
        if dev + n > dsu['device_blocks']:
            raise Refused('an extent of the DSU lies past userdata\'s end')
    if dsu['blocks'] <= system_end:
        raise Refused('the DSU is %s: no room for iOS\'s data after the system part' % gb(dsu['blocks'] * BS))

    # the DSU's own files are as large as its extents
    names = [n for n in phone.su('ls %s 2>/dev/null' % phone.p(DSU_DIR)).split() if re.fullmatch(r'system_gsi\.img\.\d{4}', n)]
    if not names:
        raise Refused('no system_gsi.img.NNNN in %s' % DSU_DIR)
    sizes = phone.su('stat -c %%s %s' % ' '.join(phone.p(DSU_DIR + '/' + n) for n in names)).split()
    if len(sizes) != len(names) or not all(s.isdigit() for s in sizes) or sum(map(int, sizes)) != dsu['blocks'] * BS:
        raise Refused('the DSU\'s files (%s) are not as large as its extents (%d bytes)' % (' + '.join(sizes), dsu['blocks'] * BS))

    # what is at its start now, and the first blocks of iOS's data
    first = phone.su('dd if=%s bs=4096 skip=%d count=1 2>/dev/null' % (node, dsu['extents'][0][0]), binary=True)
    dsu['old_blocks'] = check_first_block(first, system_end)
    dsu['first_sha'] = hashlib.sha256(first).hexdigest()
    dsu['guard'] = pieces(dsu['extents'], system_end, min(GUARD_BLOCKS, dsu['blocks'] - system_end))[:GUARD_PIECES]
    reads = '; '.join('dd if=%s bs=4096 skip=%d count=%d' % (node, dev, n) for _, dev, n in dsu['guard'])
    dsu['guard_sha'] = phone.su('{ %s; } 2>/dev/null | sha256sum' % reads)[:64]
    return dsu


def plan_text(dsu, system_end, plan, image_blocks, image_sha):
    lines = ['ioshyper-update-plan 1',
             'metadata %s %s' % (dsu['meta'], dsu['meta_sha']),
             'device %s %d %d' % (dsu['node'], dsu['device_blocks'], dsu['device_bytes']),
             'system-end %d' % system_end,
             'image %s %d %s' % (WORK + '/system.img', image_blocks, image_sha),
             'first %s' % dsu['first_sha'],
             'guard-sum %s' % dsu['guard_sha']]
    lines += ['extent %d %d' % e for e in dsu['extents']]
    lines += ['write %d %d %d' % p for p in plan]
    lines += ['guard %d %d %d' % p for p in dsu['guard']]
    return '\n'.join(lines + ['end']) + '\n'


def run_on_phone(phone, mode, text, image=None):
    """the plan and the phone's half pushed, and run; the lines it said"""
    phone.pushed = True
    # (no writer runs there: inspect() looked.) Made by root, but handed to adb's own user (shell, 2000): adb push
    # copies into it as that user, and a folder of root's refuses it ("remote couldn't create file", 12-15).
    phone.su('rm -rf %s; mkdir -p %s; chown 2000:2000 %s 2>/dev/null' % ((phone.p(WORK),) * 3))
    if mode == 'write':
        free = phone.su('df %s | tail -1' % phone.p('/data')).split()
        if len(free) < 4 or not free[3].isdigit() or int(free[3]) * 1024 < os.path.getsize(image) + (1 << 30):
            raise Refused('HyperOS has not got the room for a copy of the image (%s + 1 GB) in /data' % gb(os.path.getsize(image)))
    with tempfile.NamedTemporaryFile('w', suffix='.plan', delete=False) as f:
        f.write(text)
    try:
        phone.push(f.name, WORK + '/plan')
    finally:
        os.unlink(f.name)
    phone.push(PHONE_SCRIPT, WORK + '/update-system-phone.sh')
    if phone_sha(phone, WORK + '/plan') != hashlib.sha256(text.encode()).hexdigest():
        raise Refused('the plan did not come over whole')
    with open(PHONE_SCRIPT, 'rb') as f:
        if phone_sha(phone, WORK + '/update-system-phone.sh') != hashlib.sha256(f.read()).hexdigest():
            raise Refused("the phone's half did not come over whole")
    script, plan = phone.p(WORK + '/update-system-phone.sh'), phone.p(WORK + '/plan')
    if mode != 'write':
        out = phone.su('sh %s %s %s 2>&1' % (script, plan, mode))
        for line in out.splitlines():
            print(line, flush=True)
        return out.splitlines()
    say('copying %s to the phone (%s)' % (os.path.basename(image), gb(os.path.getsize(image))))
    phone.push(image, WORK + '/system.img')
    # on its own, out of adb's session: a cable pulled half way does not stop it. (Its first line comes after it has
    # written WORK/running, which follow() looks at: waited for here, ten seconds at most.)
    log = phone.p(WORK + '/log')
    phone.su('setsid sh %s %s write > %s 2>&1 < /dev/null & i=0; while [ ! -s %s ] && [ $i -lt 100 ]; do sleep 0.1; '
             'i=$((i + 1)); done' % (script, plan, log, log))
    return follow(phone, log)


def follow(phone, log):
    """the phone's log as it grows, until the writer is gone (its last lines say OK or STOP)"""
    poll = float(os.environ.get('IOS_HYPER_POLL', '2'))
    seen, away = 0, None
    while True:
        time.sleep(poll)
        try:
            # (alive or not looked at BEFORE the log is read: a writer gone by then has said all it says)
            text = phone.su('r=; [ -f %s ] && kill -0 "$(cat %s)" 2>/dev/null && r=@running; cat %s 2>/dev/null; echo "$r"'
                            % (phone.p(WORK + '/running'), phone.p(WORK + '/running'), log))
        except Refused:
            if away is None:
                away = time.time()
                say('the phone is not on adb now: it goes on writing by itself. Plug it back in.')
            if time.time() - away > 3600:
                return []
            continue
        away = None
        lines = text.splitlines()
        running = bool(lines) and lines[-1] == '@running'
        lines = [line for line in lines[:-1] if line]
        for line in lines[seen:]:
            print(line, flush=True)
        seen = len(lines)
        if not running:
            return lines


def main(argv):
    flags = [a for a in argv if a.startswith('--')]
    args = [a for a in argv if not a.startswith('--')]
    if len(args) != 1 or len(flags) > 1 or any(f not in ('--write', '--compare') for f in flags):
        print(__doc__.split('\n\n')[1], file=sys.stderr)
        return 2
    mode = {'--write': 'write', '--compare': 'check'}.get(flags[0] if flags else '', 'verify')
    image = args[0]
    phone = Phone()
    try:
        system_end = system_end_blocks()
        image_blocks, image_sha = check_image(image, system_end)
        say('new system image: %s, %s, sha256 %s' % (image, gb(image_blocks * BS), image_sha[:16]))
        dsu = inspect(phone, system_end)
        plan = make_plan(dsu, image_blocks, system_end)
        say('the DSU: %s in %d extents on userdata (%s), described by %s' % (gb(dsu['blocks'] * BS), len(dsu['extents']),
                                                                              dsu['node'], dsu['meta']))
        say('iOS\'s system part: its first %s; iOS\'s data: the %s after it, never written here'
            % (gb(system_end * BS), gb((dsu['blocks'] - system_end) * BS)))
        say('the system image in it now: %s; the new one leaves %s free before the data'
            % (gb(dsu['old_blocks'] * BS), gb((system_end - image_blocks) * BS)))
        say('the plan: %d pieces, userdata blocks %d.. (DSU block 0) to %d (DSU block %d)'
            % (len(plan), plan[0][1], plan[-1][1] + plan[-1][2] - 1, image_blocks - 1))
        text = plan_text(dsu, system_end, plan, image_blocks, image_sha)
        lines = run_on_phone(phone, mode, text, image)
    except Refused as e:
        say('REFUSED: %s' % e)
        say('nothing was written to the DSU')
        return 1
    finally:
        try:
            if phone.pushed and not phone.su('[ -f %s ] && kill -0 "$(cat %s)" 2>/dev/null && echo busy' % ((phone.p(WORK + '/running'),) * 2)).strip():
                phone.su('rm -rf %s' % phone.p(WORK))
        except Refused:
            pass
    if mode == 'verify':
        if 'update-system: VERIFIED' in lines:
            say('dry run: nothing was written. To write it: %s %s --write' % (sys.argv[0], image))
            return 0
        say('the phone refused the plan: nothing was written')
        return 1
    if mode == 'check':
        if 'update-system: SAME' in lines:
            say('iOS starts from exactly %s' % image)
            return 0
        if 'update-system: DIFFERENT' in lines:
            say('iOS\'s system part is NOT %s' % image)
            return 3
        say('the phone could not compare (its lines above say why)')
        return 1
    if 'update-system: OK' in lines:
        say('done: iOS\'s system is %s now, its data as it was. Start iOS from the boot menu.' % os.path.basename(image))
        return 0
    if not lines:
        say('no word from the phone about the update. When it is back on adb: %s %s --compare (reads only: says whether '
            'the update went in); if not, run --write again' % (sys.argv[0], image))
    else:
        say('the update did not finish: see the phone\'s lines above. iOS\'s data was not touched; '
            'run --write again once the reason is gone')
    return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
