#!/usr/bin/env python3
"""Port Binaries/infiniti's *.patched.efi binary patches onto the phone's own drivers in Binaries/popsicle.

For each patched OnePlus driver: diff stock vs patched to get the changed byte runs, take the stock code
around each run as a signature, find it in the Xiaomi driver, and write the same replacement bytes there.
Matching tries exact bytes, then the same instructions with link-layout fields (adrp/branch/lo12 immediates)
masked, then function-start-only windows (the code from the patch site forward, for patches at a prologue).
A driver is patched only if every one of its runs has exactly one match; otherwise it is reported and left alone.
With --apply it writes <name>.patched.efi and points the .inf at it; without, it only reports.
Pass driver stems (e.g. PmicDxeLa) to limit the run to those drivers.
"""
import re
import sys
from pathlib import Path

import os
M = Path(os.environ["BINARIES"])
SRC, DST = M / "infiniti", Path(os.environ.get("DEVICE") or M / "popsicle")
CTX = 32  # bytes of stock code kept on each side of a changed run for the signature


def runs(a, b):
    """Changed byte runs between equal-length a and b, merging gaps under 8 bytes."""
    out, i = [], 0
    while i < len(a):
        if a[i] != b[i]:
            j = i
            while j < len(a) and (a[j] != b[j] or any(a[k] != b[k] for k in range(j, min(j + 8, len(a))))):
                j += 1
            out.append((i, j))
            i = j
        else:
            i += 1
    return out


def find_unique(hay, needle):
    first = hay.find(needle)
    if first < 0:
        return None, 0
    count = 1 + sum(1 for _ in re.finditer(re.escape(needle), hay[first + 1:]))
    return first, count


def mask(word):
    """Blank the fields of an AArch64 instruction that depend on link-time layout; keep opcode and registers."""
    if (word & 0x9F000000) == 0x90000000:  # adrp
        return word & 0x9F00001F
    if (word & 0x7C000000) == 0x14000000:  # b / bl
        return word & 0xFC000000
    if (word & 0x7E000000) == 0x34000000 or (word & 0xFF000010) == 0x54000000:  # cbz/cbnz, b.cond
        return word & 0xFF00001F
    if (word & 0x3B000000) == 0x39000000:  # ldr/str (unsigned offset): imm12 holds :lo12: of a symbol
        return word & 0xFFC003FF
    if (word & 0x7F800000) == 0x11000000:  # add (immediate): :lo12: of a symbol
        return word & 0xFFC003FF
    return word


def words(data, start, end):
    return [mask(int.from_bytes(data[i:i + 4], "little")) for i in range(start, end, 4)]


def find_masked(ours, stock, lo, hi):
    """Offsets in ours (4-byte aligned) where stock[lo:hi] matches instruction-for-instruction, layout fields masked."""
    want = words(stock, lo, hi)
    n = len(want)
    have = words(ours, 0, len(ours) - len(ours) % 4)
    return [i * 4 for i in range(len(have) - n + 1) if have[i:i + n] == want]


def locate(ours, stock, s, e):
    """Return (offset in ours, how, window lo, window hi) for the run [s, e) of stock, or None."""
    for before, after in ((CTX, CTX), (CTX * 2, CTX), (CTX, CTX * 2), (CTX * 3, CTX * 3)):
        lo, hi = max(0, s - before), min(len(stock), e + after)
        pos, count = find_unique(ours, stock[lo:hi])
        if count == 1:
            return pos + (s - lo), "exact", lo, hi
    if s % 4:
        return None
    windows = [(CTX * 2, CTX * 2), (CTX * 4, CTX * 4), (CTX * 8, CTX * 8)]
    # A patch on a function prologue: the preceding bytes belong to another function, so match forward only.
    windows += [(0, n) for n in (64, 128, 256, 512)]
    for before, after in windows:
        lo, hi = max(0, s - before) & ~3, min(len(stock), e + after) & ~3
        hits = find_masked(ours, stock, lo, hi)
        if len(hits) == 1:
            return hits[0] + (s - lo), f"masked ({(hi - lo) // 4} instructions{', from site forward' if before == 0 else ''})", lo, hi
    return None


def port(stock_path, patched_path, ours_path):
    stock, patched = stock_path.read_bytes(), patched_path.read_bytes()
    if len(stock) != len(patched):
        return None, [f"stock and patched differ in size ({len(stock)} vs {len(patched)}): needs a manual port"]
    ours = bytearray(ours_path.read_bytes())
    notes = []
    for s, e in runs(stock, patched):
        found = locate(bytes(ours), stock, s, e)
        if found is None:
            notes.append(f"run 0x{s:x}-0x{e:x}: no unique match in ours -> NOT patched")
            return None, notes
        at, how, lo, hi = found
        # A patched PC-relative branch keeps its meaning only if the code up to its target matched too.
        for i in range(s & ~3, e, 4):
            w = int.from_bytes(patched[i:i + 4], "little")
            if (w & 0x7C000000) == 0x14000000:
                off = ((w & 0x03FFFFFF) ^ 0x02000000) - 0x02000000
                tgt = i + off * 4
                if not (lo <= tgt < hi):
                    notes.append(f"run 0x{s:x}: branch target 0x{tgt:x} outside the matched window -> NOT patched")
                    return None, notes
        ours[at:at + (e - s)] = patched[s:e]
        notes.append(f"run 0x{s:x}-0x{e:x} ({e - s} bytes) -> ours at 0x{at:x} [{how}]: {stock[s:e].hex()} -> {patched[s:e].hex()}")
    return bytes(ours), notes


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    apply = "--apply" in sys.argv
    failed = 0
    for patched_path in sorted(SRC.rglob("*.patched.efi")):
        rel = patched_path.parent.relative_to(SRC)
        stem = patched_path.name[: -len(".patched.efi")]
        if args and stem not in args:
            continue
        stock_path = patched_path.with_name(stem + ".efi")
        ours_path = DST / rel / (stem + ".efi")
        print(f"== {rel}/{stem}")
        if not ours_path.exists():
            print("   no such driver in Binaries/popsicle (skipped)")
            continue
        result, notes = port(stock_path, patched_path, ours_path)
        for n in notes:
            print("   " + n)
        if result is None:
            failed += 1
            continue
        if apply:
            (DST / rel / (stem + ".patched.efi")).write_bytes(result)
            inf = DST / rel / (stem + ".inf")
            inf.write_text(inf.read_text().replace(f"PE32|{stem}.efi|", f"PE32|{stem}.patched.efi|"))
            print(f"   wrote {stem}.patched.efi and pointed {stem}.inf at it")
    print(f"\n{'applied' if apply else 'dry run'}; drivers that could not be patched: {failed}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
