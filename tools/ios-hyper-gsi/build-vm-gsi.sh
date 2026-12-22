#!/bin/bash
# tools/ios-hyper-gsi/build-vm-gsi.sh: Assemble a portable ARM64 VM-GSI bundle (and optional ext4 system.img).
#
# Usage:
#   tools/ios-hyper-gsi/build-vm-gsi.sh [--include-system] [--out DIR]
#
# By default, packages only open-source / locally compiled components (loader.efi, XNU kernel, QEMU_EFI.fd,
# init-ios-vm.sh, mkpayload.py, root26-darwin.apfs). Pass --include-system to also copy your local system27.apfs
# (never committed to Git).
set -euo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
if [ "$(uname -s)" = Darwin ]; then
	for p in /opt/homebrew/opt/llvm/bin /opt/homebrew/opt/lld/bin /opt/homebrew/opt/python@3.12/libexec/bin /opt/homebrew/bin; do
		[ -d "$p" ] && PATH="$p:$PATH"
	done
	export PATH
fi

IOS=${IOS:-$REPO/../ios27}
KERNEL=${KERNEL:-$REPO/../xnu-12377-hakios/BUILD/obj/mach.development.bcm2837}
OUT=${OUT:-$REPO/build/gsi/ios-hyper-vm-gsi}
INCLUDE_SYSTEM=0

while [ $# -gt 0 ]; do
	case "$1" in
	--include-system) INCLUDE_SYSTEM=1; shift ;;
	--out) OUT=$2; shift 2 ;;
	-h|--help) sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
	*) echo "build-vm-gsi: unknown option $1" >&2; exit 1 ;;
	esac
done

UEFI_FD=""
for f in /opt/homebrew/share/qemu/edk2-aarch64-code.fd /usr/local/share/qemu/edk2-aarch64-code.fd \
         /usr/share/AAVMF/AAVMF_CODE.fd /usr/share/qemu-efi-aarch64/QEMU_EFI.fd /usr/share/edk2/aarch64/QEMU_EFI.fd; do
	[ -f "$f" ] && UEFI_FD="$f" && break
done
[ -n "$UEFI_FD" ] || { echo "build-vm-gsi: aarch64 UEFI firmware not found" >&2; exit 1; }
[ -f "$REPO/arch/arm64/boot/loader.efi" ] || { echo "build-vm-gsi: build loader.efi first" >&2; exit 1; }
[ -f "$KERNEL" ] || { echo "build-vm-gsi: build XNU kernel first ($KERNEL)" >&2; exit 1; }

rm -rf "$OUT"
mkdir -p "$OUT/boot" "$OUT/bin" "$OUT/images"

cp "$REPO/arch/arm64/boot/loader.efi" "$OUT/boot/loader.efi"
cp "$KERNEL" "$OUT/boot/mach.development.bcm2837"
cp "$UEFI_FD" "$OUT/boot/QEMU_EFI.fd"
cp "$REPO/gsi/init-ios-vm.sh" "$OUT/bin/init-ios-vm.sh"
cp "$REPO/gsi/oneios-switch.sh" "$OUT/bin/oneios-switch.sh"
cp "$REPO/gsi/android-bridge-host.py" "$OUT/bin/android-bridge-host.py"
cp "$REPO/arch/arm64/boot/mkpayload.py" "$OUT/bin/mkpayload.py"
chmod +x "$OUT/bin/init-ios-vm.sh" "$OUT/bin/oneios-switch.sh" "$OUT/bin/android-bridge-host.py" "$OUT/bin/mkpayload.py"

if [ -f "$IOS/root26-darwin.apfs" ]; then
	cp "$IOS/root26-darwin.apfs" "$OUT/images/root26-darwin.apfs"
fi
if [ "$INCLUDE_SYSTEM" = 1 ] && [ -f "$IOS/system27.apfs" ]; then
	ln -f "$IOS/system27.apfs" "$OUT/images/system27.apfs" 2>/dev/null || cp "$IOS/system27.apfs" "$OUT/images/system27.apfs"
fi

cat > "$OUT/MANIFEST.txt" <<EOF
ios-hyper-gsi Universal ARM64 VM-GSI Bundle
Built: $(date -u '+%Y-%m-%d %H:%M:%S UTC')
Architecture: aarch64 (KVM on Android/Linux, HVF on Apple Silicon, TCG fallback)
Display: 416x896 portrait ramfb (iPhone 11 aspect)
Game Mode: enabled (/hakios/bin/gamemoded)
EOF

echo "=== Built Universal ARM64 VM-GSI bundle in $OUT ==="
ls -lh "$OUT/boot" "$OUT/bin" "$OUT/images"
du -sh "$OUT"
