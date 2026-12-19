#!/usr/bin/env python3
"""Write TzDxeLA.patched.efi for popsicle: mark QseeCom's secure-app setup as already done.

LoadSecureApps (0x3044) reads a 'setup done' byte at 0xf5f0 (ldrb at 0x3078); while it is 0 it runs the setup at
0x3238, which loads the commonlib and Keymaster apps from storage partitions (test 6: 'Keymaster failed to load',
ASSERT QseeComDxe.c +246, Not Found - this UEFI has no storage driver). OnePlus's TzDxeLA.patched.efi sets that byte
to 1; the phone's driver has the same code at the same addresses. Code and byte are checked before writing.
"""
import sys
from pathlib import Path

import os
B = Path(os.environ["BINARIES"])
OP = B / "infiniti/QcomPkg/Drivers/TzDxe/TzDxeLA.efi"
D = Path(os.environ["DEVICE"]) / "QcomPkg/Drivers/TzDxe"
STOCK, OUT, INF = D / "TzDxeLA.efi", D / "TzDxeLA.patched.efi", D / "TzDxeLA.inf"
FLAG, READ_AT, WRITE_AT = 0xF5F0, 0x3078, 0x308C


def word(data, off):
    return data[off:off + 4]


def main():
    op, data = OP.read_bytes(), bytearray(STOCK.read_bytes())
    for at in (READ_AT, WRITE_AT):
        if word(data, at) != word(op, at):
            sys.exit(f"0x{at:x}: {word(data, at).hex()} differs from OnePlus {word(op, at).hex()}; nothing written")
    if data[FLAG] != 0:
        sys.exit(f"byte 0x{FLAG:x} is {data[FLAG]}, expected 0; nothing written")
    data[FLAG] = 1
    OUT.write_bytes(data)
    INF.write_text(INF.read_text().replace("PE32|TzDxeLA.efi|", "PE32|TzDxeLA.patched.efi|"))
    print(f"0x{READ_AT:x}/0x{WRITE_AT:x} match OnePlus ({word(data, READ_AT).hex()} / {word(data, WRITE_AT).hex()}); "
          f"byte 0x{FLAG:x}: 0 -> 1; wrote {OUT.name}")


if __name__ == "__main__":
    main()
