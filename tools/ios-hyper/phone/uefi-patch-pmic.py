#!/usr/bin/env python3
"""Write PmicDxeLa.patched.efi for popsicle from the phone's stock PmicDxeLa.efi.

The stock driver is patched at three sites:
1. the call site: nop the three calls (OnePlus nops them at their 0x41c4);
2. the SDAM "BOOT Error Code" routine: return EFI_SUCCESS (it writes locked SPMI/PMIC registers);
3. the ADC bring-up routine: return success (its SPMI channel is locked too; the ADC only feeds
   battery/temperature readings to the charger and this UEFI does not need it).

Two offset sets are known:
- HyperOS 3 (the firmware the port was built and tested on): 0x4208, 0x1F834, 0x43A0.
- HyperOS 4.0.8.0.XPBCNXM: the same code, moved: 0x42CC, 0x1F980, 0x4464.
Every site's original bytes are checked before anything is written ("prologue": must start a function).
"""
import sys
from pathlib import Path

import os
D = Path(os.environ["DEVICE"]) / "QcomPkg/Drivers/PmicDxe"
STOCK, OUT, INF = D / "PmicDxeLa.efi", D / "PmicDxeLa.patched.efi", D / "PmicDxeLa.inf"

NOP, MOV_W0_WZR, RET = "1f2003d5", "e0031f2a", "c0035fd6"
PATCH_SETS = [
    [
        # (offset, expected original words, replacement)
        (0x4208, None, NOP + "f303002a" + NOP + "1400132a" + NOP),
        (0x1F834, "fd7bbea9" + "f30b00f9", MOV_W0_WZR + RET),
        (0x43A0, "prologue", MOV_W0_WZR + RET),
    ],
    [
        (0x42CC, None, NOP + "f303002a" + NOP + "1400132a" + NOP),
        (0x1F980, "fd7bbea9" + "f30b00f9", MOV_W0_WZR + RET),
        (0x4464, "prologue", MOV_W0_WZR + RET),
    ],
]


def is_prologue(data, off):
    """off begins a function: the previous instruction is ret/b, this one is 'stp x29, x30, [sp, #-N]!' or 'sub sp, sp, #N'."""
    w = int.from_bytes(data[off:off + 4], "little")
    prev = int.from_bytes(data[off - 4:off], "little")
    stp_fp_lr_pre = (w & 0xFFC07FFF) == 0xA9807BFD
    sub_sp = (w & 0xFF8003FF) == 0xD10003FF
    prev_ret_or_b = prev == 0xD65F03C0 or (prev & 0xFC000000) == 0x14000000
    return (stp_fp_lr_pre or sub_sp) and prev_ret_or_b


def site_error(data, off, expect, new):
    new_b = bytes.fromhex(new)
    cur = bytes(data[off:off + len(new_b)])
    if expect == "prologue":
        if not is_prologue(data, off):
            return f"0x{off:x}: not a function start ({cur.hex()}); nothing written"
    elif expect is not None and cur != bytes.fromhex(expect):
        return f"0x{off:x}: unexpected original bytes {cur.hex()} (want {expect}); nothing written"
    if expect is None:
        # The call site: words 0, 2 and 4 must be bl, words 1 and 3 the movs/orrs kept as-is.
        w = [int.from_bytes(cur[i:i + 4], "little") for i in range(0, len(new_b), 4)]
        if not all((w[i] & 0xFC000000) == 0x94000000 for i in (0, 2, 4)) or cur[4:8] != new_b[4:8] or cur[12:16] != new_b[12:16]:
            return f"0x{off:x}: not the expected bl/mov/bl/orr/bl sequence ({cur.hex()}); nothing written"
    return None


def main():
    stock = STOCK.read_bytes()
    failures = []
    for patches in PATCH_SETS:
        data = bytearray(stock)
        errs = []
        for off, expect, new in patches:
            err = site_error(data, off, expect, new)
            if err:
                errs.append(err)
                continue
            new_b = bytes.fromhex(new)
            data[off:off + len(new_b)] = new_b
        if not errs:
            for off, expect, new in patches:
                new_b = bytes.fromhex(new)
                print(f"0x{off:x}: {stock[off:off + len(new_b)].hex()} -> {new}")
            OUT.write_bytes(data)
            INF.write_text(INF.read_text().replace("PE32|PmicDxeLa.efi|", "PE32|PmicDxeLa.patched.efi|"))
            print(f"wrote {OUT.name}; {INF.name} -> {OUT.name}")
            return
        failures.append(errs)
    for errs in failures:
        print("\n".join(errs), file=sys.stderr)
    sys.exit("uefi-patch-pmic.py: no known offset set fits this PmicDxeLa.efi; nothing written")


if __name__ == "__main__":
    main()
