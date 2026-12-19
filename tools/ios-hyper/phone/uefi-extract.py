#!/usr/bin/env python3
"""uefi-extract.py UEFI.img [OUT]: the phone's own UEFI drivers out of its uefi_a partition (an ELF holding a firmware
volume, whose drivers are in an LZMA-compressed inner volume), laid out as Mu-Silicium's Binaries/<device>/ trees are:
for each driver PKG/.../NAME/NAME.efi + NAME.depex + NAME.inf, by the build path Qualcomm's compiler left in the driver
(its CodeView/PDB path); files without code (panel tables, menus) under RawFiles/ by their name.

Without OUT: lists what is in the image. Reads the image only; writes nothing but OUT. The drivers are Qualcomm's and
Xiaomi's: they stay on the computer that pulled them and are never part of the repository.
"""
import lzma
import os
import re
import struct
import sys

LZMA_GUID = bytes.fromhex('98584eee14395942' '9d6edc7bd79403cf')
FILE_TYPES = {0x01: 'RAW', 0x02: 'FREEFORM', 0x03: 'SECURITY_CORE', 0x04: 'PEI_CORE', 0x05: 'DXE_CORE', 0x06: 'PEIM',
              0x07: 'DRIVER', 0x08: 'COMBINED', 0x09: 'APPLICATION', 0x0a: 'MM', 0x0b: 'FV_IMAGE'}
MODULE_TYPES = {0x05: 'DXE_CORE', 0x07: 'DXE_DRIVER', 0x09: 'UEFI_APPLICATION', 0x06: 'PEIM'}


def guid_str(b):
    a, b2, c = struct.unpack_from('<IHH', b)
    return f'{a:08X}-{b2:04X}-{c:04X}-{b[8:10].hex().upper()}-{b[10:16].hex().upper()}'


def sections(data):
    """(type, body) of each section, compressed and GUID-defined ones opened"""
    p = 0
    while p + 4 <= len(data):
        size = int.from_bytes(data[p:p + 3], 'little')
        kind = data[p + 3]
        head = 4
        if size == 0xffffff:
            size = struct.unpack_from('<I', data, p + 4)[0]
            head = 8
        if size < head:
            break
        body = data[p + head:p + size]
        if kind == 0x02:                      # GUID-defined: LZMA
            guid, offset = body[:16], struct.unpack_from('<H', body, 16)[0] - head
            if guid == LZMA_GUID:
                yield from sections(lzma.decompress(body[offset:], format=lzma.FORMAT_ALONE))
            else:
                yield kind, body
        elif kind == 0x01:                    # compression (EFI_STANDARD / none)
            yield from sections(body[5:]) if body[4] == 0 else [(kind, body)]
        else:
            yield kind, body
        p += (size + 3) & ~3


def volume(data, base=0):
    """the files of the firmware volume at data[base:]: (guid, type, sections)"""
    assert data[base + 40:base + 44] == b'_FVH', 'no firmware volume at %#x' % base
    length = struct.unpack_from('<Q', data, base + 32)[0]
    hlen = struct.unpack_from('<H', data, base + 48)[0]
    ext = struct.unpack_from('<H', data, base + 52)[0]
    p = base + (ext + struct.unpack_from('<I', data, base + ext + 16)[0] if ext else hlen)
    end = base + length
    while p + 24 <= end:
        p = (p + 7) & ~7
        name, kind, attrs = data[p:p + 16], data[p + 18], data[p + 19]
        size = int.from_bytes(data[p + 20:p + 23], 'little')
        head = 24
        if attrs & 0x01:
            size = struct.unpack_from('<Q', data, p + 24)[0]
            head = 32
        if size in (0, 0xffffff) or size < head or (name == b'\xff' * 16 and kind == 0xff):
            break                             # (erased space; a pad file may have an all-ones name too)
        if kind != 0xf0:                      # (pad files)
            yield name, kind, list(sections(data[p + head:p + size]))
        p += size


def all_files(data, base):
    for name, kind, secs in volume(data, base):
        inner = [body for t, body in secs if t == 0x17]
        if inner:
            for body in inner:
                yield from all_files(body, 0)
        else:
            yield name, kind, secs


def pdb_path(pe):
    """the build path in a PE/COFF image's CodeView entry (RSDS/NB10), or ''"""
    m = re.search(rb'(?:RSDS.{20}|NB10.{12})([ -~]+?\.(?:dll|pdb|debug))\x00', pe, re.S)
    return m.group(1).decode() if m else ''


def module_dir(pdb, name):
    """PKG/.../NAME from a build path such as .../Build/.../AARCH64/QcomPkg/Drivers/ClockDxe/ClockDxe/DEBUG/ClockDxe.dll"""
    parts = pdb.replace('\\', '/').split('/')
    if 'AARCH64' in parts:
        parts = parts[len(parts) - 1 - parts[::-1].index('AARCH64') + 1:]
    if len(parts) >= 3 and parts[-2] in ('DEBUG', 'OUTPUT'):
        parts = parts[:-3]                    # (the module's own build folder, its DEBUG, the file)
    return '/'.join(parts) or name


INF = """[Defines]
  INF_VERSION                    = 0x0001001B
  BASE_NAME                      = {name}
  FILE_GUID                      = {guid}
  MODULE_TYPE                    = {mtype}
  VERSION_STRING                 = 1.0
  ENTRY_POINT                    = EfiEntry

[Binaries.AARCH64]
{bins}
[Depex]
  TRUE
"""


def reference_layout(binaries):
    """FILE_GUID -> (folder, file stem, BASE_NAME) of the drivers in Silicium's Binaries/<device>/ sets: a driver of the
    phone with the same GUID goes where Silicium keeps that driver (infiniti, the OnePlus 15 popsiclePkg was made from,
    first), so the package's DSC/FDF names fit (the phone's ProjectInfoDxe has OnePlus's OcdtDxe/OplusProject GUID)"""
    found = {}
    if not binaries or not os.path.isdir(binaries):
        return found
    devices = sorted(os.listdir(binaries), key=lambda n: (n != 'infiniti', n))
    for dev in devices:
        root = os.path.join(binaries, dev)
        if dev == 'popsicle' or not os.path.isdir(root):
            continue
        for d, _, names in os.walk(root):
            for n in names:
                if not n.endswith('.inf'):
                    continue
                text = open(os.path.join(d, n), errors='replace').read()
                g = re.search(r'FILE_GUID\s*=\s*([0-9A-Fa-f-]{36})', text)
                b = re.search(r'BASE_NAME\s*=\s*(\S+)', text)
                if g and b and g.group(1).upper() not in found:
                    found[g.group(1).upper()] = (os.path.relpath(d, root), n[:-4], b.group(1))
    return found


# the phone's drivers that uefi/popsiclePkg names otherwise (FILE_GUID -> folder, file stem, BASE_NAME): Xiaomi's project
# info driver in the place of OnePlus's (the package's driver list came from the OnePlus 15's), MiToken as MiTokenDxe
POPSICLE_NAMES = {
    '0A8D6360-7EF3-11EA-B20F-B3A524584400': ('QcomPkg/Drivers/OcdtDxe', 'OplusProject', 'OplusProject'),
    '068AAE46-BDC6-4073-85D5-31C5EEF19A15': ('MiPkg/Protocol/MiToken', 'MiTokenDxe', 'MiTokenDxe'),
}


def main():
    data = open(sys.argv[1], 'rb').read()
    out = sys.argv[2] if len(sys.argv) > 2 else None
    # BINARIES=DIR: Mu-Silicium's Binaries (the layout of the drivers Silicium already knows)
    layout = reference_layout(os.environ.get('BINARIES'))
    base = data.find(b'_FVH') - 40
    count = 0
    for guid, kind, secs in all_files(data, base):
        ui = next((b.decode('utf-16-le').rstrip('\0') for t, b in secs if t == 0x15), '')
        pe = next((b for t, b in secs if t in (0x10, 0x12)), None)
        depex = next((b for t, b in secs if t == 0x13), None)
        raw = [b for t, b in secs if t == 0x19]
        if pe is not None:
            pdb = pdb_path(pe)
            name = ui or os.path.splitext(os.path.basename(pdb.replace('\\', '/')))[0]
            where = module_dir(pdb, name)
            # the module's build folder (.../ChipInfoDxe/ChipInfoDxe/DEBUG/ChipInfo.dll -> ChipInfoDxe: its .inf's name),
            # as Silicium's Binaries name drivers; the driver's own name when the path has none
            parts = pdb.replace('\\', '/').split('/')
            stem = parts[-3] if len(parts) >= 3 and parts[-2] in ('DEBUG', 'OUTPUT') else name
            if guid_str(guid) in POPSICLE_NAMES:
                where, stem, name = POPSICLE_NAMES[guid_str(guid)]
            elif guid_str(guid) in layout:
                where, stem, name = layout[guid_str(guid)]
            if not out:
                print(f'{FILE_TYPES.get(kind, kind):12} {guid_str(guid)} {where}/{stem}.efi' + (' +depex' if depex else ''))
            else:
                d = os.path.join(out, where)
                os.makedirs(d, exist_ok=True)
                open(os.path.join(d, stem + '.efi'), 'wb').write(pe)
                bins = ''
                if depex is not None:
                    open(os.path.join(d, stem + '.depex'), 'wb').write(depex)
                    bins += f'  DXE_DEPEX|{stem}.depex|*\n'
                bins += f'  PE32|{stem}.efi|*\n'
                # (a driver without a dependency expression is a UEFI driver, started by the boot manager's connect)
                mtype = MODULE_TYPES.get(kind, 'DXE_DRIVER')
                if mtype == 'DXE_DRIVER' and depex is None:
                    mtype = 'UEFI_DRIVER'
                # (BASE_NAME: the driver's own name -- ArmCpuDxe in CpuDxe/CpuDxe.inf -- or the reference set's)
                open(os.path.join(d, stem + '.inf'), 'w').write(INF.format(name=name, guid=guid_str(guid), mtype=mtype, bins=bins))
            count += 1
        elif raw and ui:
            if not out:
                print(f'{FILE_TYPES.get(kind, kind):12} {guid_str(guid)} RawFiles/{ui}')
            else:
                os.makedirs(os.path.join(out, 'RawFiles'), exist_ok=True)
                open(os.path.join(out, 'RawFiles', ui), 'wb').write(raw[0])
            count += 1
        elif not out:
            print(f'{FILE_TYPES.get(kind, kind):12} {guid_str(guid)} ({ui or "no name"}: sections {[hex(t) for t, _ in secs]})')
    print(f'uefi-extract: {count} files' + (f' into {out}' if out else ''), file=sys.stderr)


if __name__ == '__main__':
    main()
