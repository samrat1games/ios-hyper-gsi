#!/usr/bin/env python3
"""mkbase.py --mu MU --fd UEFI.fd --dtb DTB --payload PAYLOAD.bin -o BASE.img: the phone's base boot image, an Android boot
image (header v4, Mu-Silicium's mkbootimg.py and ramdisk) whose kernel is

    gzip(BootShim + UEFI.fd + "XNUP" payload) + DTB

-- what `fastboot boot` starts and what mkrecovery.py takes as --base (it keeps the header, the BootShim, the device tree
and the ramdisk, and puts its own UEFI image and loader payload in). The BootShim (Mu-Silicium's, with uefi/patches'
payload copy) copies the UEFI image to FD_BASE and the payload to PAYLOAD_BASE (popsiclePkg's MemoryMapLib "XNU
Payload" region). Made from uefi/build.sh's Mu-Silicium tree: its BootShim is built here.
"""
import argparse
import gzip
import os
import subprocess
import sys

FD_BASE, FD_SIZE = 0xC6900000, 0x300000
PAYLOAD_BASE, PAYLOAD_MAX = 0xE0600000, 0x04000000

ap = argparse.ArgumentParser()
ap.add_argument('--mu', required=True, help="uefi/build.sh's Mu-Silicium tree")
ap.add_argument('--fd', required=True)
ap.add_argument('--dtb', required=True)
ap.add_argument('--payload', required=True, help='an "XNUP" container (arch/arm64/boot/mkpayload.py)')
ap.add_argument('-o', '--output', required=True)
args = ap.parse_args()

shim_dir = os.path.join(args.mu, 'BootShim')
for f in ('BootShim.elf', 'BootShim.bin'):
    try:
        os.unlink(os.path.join(shim_dir, f))
    except FileNotFoundError:
        pass
subprocess.check_call(['make', 'REQUIRES_KERNEL_HEADER=1', f'FD_BASE={FD_BASE:#x}', f'FD_SIZE={FD_SIZE:#x}',
                       f'CFLAGS=--target=aarch64-linux-gnu -DPAYLOAD_BASE={PAYLOAD_BASE:#x}'],
                      cwd=shim_dir, stdout=subprocess.DEVNULL)
shim = open(os.path.join(shim_dir, 'BootShim.bin'), 'rb').read()
fd = open(args.fd, 'rb').read()
if len(fd) != FD_SIZE:
    sys.exit(f'mkbase.py: {args.fd} is {len(fd)} bytes, not {FD_SIZE}')
payload = open(args.payload, 'rb').read()
if payload[:4] != b'XNUP' or len(payload) > PAYLOAD_MAX - 0x1000:
    sys.exit(f'mkbase.py: {args.payload} is not an XNUP payload (or too big)')
blob = shim + fd + payload
blob += b'\0' * (-len(blob) % 16)
kernel = args.output + '.kernel~'
open(kernel, 'wb').write(gzip.compress(blob, 6) + open(args.dtb, 'rb').read())
try:
    subprocess.check_call([sys.executable, os.path.join(args.mu, 'Resources/Scripts/mkbootimg.py'), '--kernel', kernel,
                           '--ramdisk', os.path.join(args.mu, 'Resources/ramdisk'), '--header_version', '4',
                           '-o', args.output])
finally:
    os.unlink(kernel)
print(f'mkbase.py: {args.output}: {os.path.getsize(args.output)} bytes (shim {len(shim)}, payload {len(payload)})')
