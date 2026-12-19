#!/usr/bin/env python3
"""mkavbfooter.py (2026-12-12): give an ios-hyper boot_b image the AVB footer the phone's bootloader insists on.

Popsicle's vbmeta (vbmeta_a == vbmeta_b) CHAINS the boot partition: the bootloader looks for an AVB footer ("AVBf",
last 64 bytes of the partition) and the vbmeta it points at. Without one the image is refused before it starts
(INVALID_METADATA, not excused by the unlocked state) -- what both 12-12 tries (and the recovery_a try) ran into:
boot_b marked unbootable, retries 7 -> 6, slot a started.

This writes an UNSIGNED vbmeta (algorithm NONE: a verification error, which an unlocked bootloader lets through, orange
state as now) with one hash descriptor "boot" over the Android boot image at the start (header + kernel + ramdisk; the
ios-hyper bundle at 8 MB is checked by the loader itself), the stock boot vbmeta's rollback index and its property
descriptors copied as they are. Output = the full partition size.

  mkavbfooter.py IMAGE --stock-vbmeta boot_a-vbmeta.bin --partition-size 100663296 -o OUT
"""
import argparse, hashlib, os, struct

HDR = '>4sIIQQIQQQQQQQQQQQII48s80s'
assert struct.calcsize(HDR) == 256


def boot_image_size(img):
    assert img[:8] == b'ANDROID!', 'not an Android boot image'
    kernel, ramdisk = struct.unpack_from('<II', img, 8)
    version = struct.unpack_from('<I', img, 40)[0]
    assert version == 4, 'boot image v%d, expected 4' % version
    sig = struct.unpack_from('<I', img, 1580)[0]
    up = lambda n: (n + 4095) // 4096 * 4096
    return 4096 + up(kernel) + up(ramdisk) + up(sig)


def descriptors(vb):
    f = struct.unpack(HDR, vb[:256])
    auth, do, ds, rb = f[3], f[14], f[15], f[16]
    p = 256 + auth + do
    out = []
    while p < 256 + auth + do + ds:
        tag, n = struct.unpack_from('>QQ', vb, p)
        out.append((tag, vb[p:p + 16 + n]))
        p += 16 + n
    return rb, out


def hash_descriptor(name, data):
    salt = os.urandom(32)
    digest = hashlib.sha256(salt + data).digest()
    body = struct.pack('>Q32sIIII60s', len(data), b'sha256', len(name), len(salt), len(digest), 0, b'')
    body += name.encode() + salt + digest
    body += b'\0' * (-len(body) % 8)
    return struct.pack('>QQ', 2, len(body)) + body


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('image')
    ap.add_argument('--stock-vbmeta', required=True, help="the stock boot partition's footer vbmeta (from boot_a)")
    ap.add_argument('--partition-size', type=int, default=100663296)
    ap.add_argument('-o', required=True)
    a = ap.parse_args()

    img = open(a.image, 'rb').read()
    n = boot_image_size(img)
    stock = open(a.stock_vbmeta, 'rb').read()
    assert stock[:4] == b'AVB0', 'stock vbmeta: no AVB0'
    rb, descs = descriptors(stock)
    assert any(t == 2 for t, _ in descs), 'stock vbmeta has no hash descriptor'
    aux = hash_descriptor('boot', img[:n]) + b''.join(d for t, d in descs if t == 0)
    ds = len(aux)
    aux += b'\0' * (-len(aux) % 64)
    hdr = struct.pack(HDR, b'AVB0', 1, 0, 0, len(aux), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, ds, rb, 0, 0,
                      b'avbtool 1.3.0 (ios-hyper)', b'')
    vbmeta = hdr + aux
    off = (n + 4095) // 4096 * 4096
    # the vbmeta goes right after the boot image, in the zeros before the bundle at 8 MB
    assert off + len(vbmeta) <= 8 << 20, 'no room before the bundle'
    assert img[off:off + len(vbmeta)].count(0) == len(vbmeta), 'the place for the vbmeta is not empty'
    assert len(img) <= a.partition_size - 4096, 'image too large for the partition with a footer'
    out = bytearray(img) + bytearray(a.partition_size - len(img))
    out[off:off + len(vbmeta)] = vbmeta
    footer = struct.pack('>4sIIQQQ28s', b'AVBf', 1, 0, n, off, len(vbmeta), b'')
    assert len(footer) == 64
    out[-64:] = footer
    open(a.o, 'wb').write(out)
    print('%s: %d bytes; boot image %d bytes hashed, vbmeta %d bytes at %d, rollback %d, %d properties copied' % (
        a.o, len(out), n, len(vbmeta), off, rb, sum(1 for t, _ in descs if t == 0)))


main()
