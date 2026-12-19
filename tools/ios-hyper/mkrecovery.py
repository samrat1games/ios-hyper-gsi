#!/usr/bin/env python3
"""mkrecovery.py -- one file for the phone's recovery partition that starts iOS with no computer (2026-12-12).

usage: mkrecovery.py --base BOOT.img --loader-payload LOADER.bin --kernel KERNEL --root ROOT.apfs --resident FLASHBOOT.apfs
                     --cmdline "..." [--label TEXT] [--max BYTES] -o OUT.img

  OUT.img, from byte 0:  BOOT.img with its XNUP payload replaced by LOADER.bin (mkpayload.py loader.efi=... --autoboot
                         recovery_a,recovery_b --usb): the same header, boot shim, UEFI image and device tree
         at 8 MB:        the bundle the loader's autoboot reads (arch/arm64/boot/src/autoboot.c, struct autoboot_header):
                         a 4 KB header, the resident image, then an XNUP payload of KERNEL + ROOT + the boot arguments,
                         each 4 KB aligned and checked by FNV-1a 64

Flashed with `fastboot flash recovery_a OUT.img` (Xiaomi's bootloader), it starts on Power + Volume Up or `adb reboot
recovery`; a normal start is HyperOS as before. The loader falls back to USB (as `fastboot boot` of BOOT.img) when the
bundle is missing or damaged, or when Volume Down is held.
"""
import argparse, gzip, struct, sys, zlib

AUTOBOOT_OFFSET = 0x800000
PAYLOAD_MAX = 0x04000000
FD = 0x300000
SHIM = 176
ALIGN = 4096


def fnv(data, h=0xcbf29ce484222325):
    """FNV-1a 64, as autoboot.c (a byte at a time: some seconds for 80 MB)"""
    p = 0x100000001b3
    m = 0xffffffffffffffff
    for b in data:
        h = ((h ^ b) * p) & m
    return h


def pad(b, n=ALIGN):
    return b + b'\0' * (-len(b) % n)


def xnup(items, cmdline):
    body = b''
    for name, data in items:
        body += struct.pack('<16sII', name.encode(), len(data), 0) + data + b'\0' * (-len(data) % 16)
    if cmdline:
        c = cmdline.encode() + b'\0'
        body += struct.pack('<16sII', b'cmdline', len(c), 0) + c + b'\0' * (-len(c) % 16)
    body += b'\0' * 24
    return struct.pack('<II', 0x50554E58, len(body)) + body


def boot_with_payload(base, payload, fd=None):
    d = open(base, 'rb').read()
    assert d[:8] == b'ANDROID!' and struct.unpack_from('<I', d, 40)[0] == 4, 'not a v4 boot image'
    ks, rs = struct.unpack_from('<II', d, 8)
    padn = lambda n: n + (-n % 4096)
    rd = d[4096 + padn(ks):4096 + padn(ks) + rs]
    rest = d[4096 + padn(ks) + padn(rs):]
    o = zlib.decompressobj(31)
    raw = o.decompress(d[4096:4096 + ks])
    dtb = o.unused_data
    assert raw[SHIM + FD:SHIM + FD + 4] == b'XNUP', 'no XNUP payload after the UEFI image'
    assert payload[:4] == b'XNUP' and len(payload) <= PAYLOAD_MAX - 0x1000
    head = raw[:SHIM + FD]
    if fd is not None:
        # (12-12) another UEFI image in place of the base's: the RELEASE build (no debug log painted on the screen)
        assert len(fd) == FD, 'UEFI image %d bytes, expected %d' % (len(fd), FD)
        head = raw[:SHIM] + fd
    kernel = gzip.compress(head + payload, compresslevel=9, mtime=0) + dtb
    hdr = bytearray(d[:4096])
    struct.pack_into('<I', hdr, 8, len(kernel))
    return bytes(hdr) + kernel + b'\0' * (-len(kernel) % 4096) + rd + b'\0' * (-rs % 4096) + rest


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--base', required=True)
    ap.add_argument('--loader-payload', required=True)
    ap.add_argument('--kernel', required=True)
    ap.add_argument('--root', required=True)
    ap.add_argument('--resident', required=True)
    ap.add_argument('--cmdline', required=True)
    ap.add_argument('--label', default='')
    ap.add_argument('--max', type=int, default=100 * 1024 * 1024, help='the partition size (recovery_a: 100 MB)')
    ap.add_argument('--fd', help='a UEFI image (SILICIUM_UEFI.fd, 3 MB) in place of the one in --base')
    ap.add_argument('-o', '--output', required=True)
    a = ap.parse_args()

    loader = open(a.loader_payload, 'rb').read()
    assert b'autoboot' in loader, 'the loader payload has no autoboot entry (mkpayload.py --autoboot)'
    boot = boot_with_payload(a.base, loader, open(a.fd, 'rb').read() if a.fd else None)
    assert len(boot) <= AUTOBOOT_OFFSET, f'boot image {len(boot)} bytes > {AUTOBOOT_OFFSET}'

    resident = open(a.resident, 'rb').read()
    run = xnup([('kernel', open(a.kernel, 'rb').read()), ('ramdisk', open(a.root, 'rb').read())], a.cmdline)
    assert len(run) <= PAYLOAD_MAX, f'payload {len(run)} bytes > {PAYLOAD_MAX}'
    res_off = ALIGN
    pay_off = res_off + len(pad(resident))
    label = (a.label or 'ios-hyper').encode()[:63]
    print('fnv of the resident image and the payload ...', file=sys.stderr)
    rf, pf = fnv(resident), fnv(run)
    head = struct.pack('<8sIIQQQQQQ64s', b'IOSHBOOT', 1, 136, res_off, len(resident), rf, pay_off, len(run), pf, label)
    assert len(head) == 128
    head += struct.pack('<Q', fnv(head))
    out = pad(boot, AUTOBOOT_OFFSET) + pad(head) + pad(resident) + pad(run)
    assert len(out) <= a.max, f'{len(out)} bytes > the partition ({a.max})'
    open(a.output, 'wb').write(out)
    print(f'{a.output}: {len(out)} bytes of {a.max} (boot {len(boot)}, resident {len(resident)}, payload {len(run)}); '
          f'label {label.decode()}')


if __name__ == '__main__':
    main()
