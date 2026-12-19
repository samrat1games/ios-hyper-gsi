#!/bin/bash
# tools/ios-hyper-gsi/run-vm.sh: one-command build & boot of HakiOS/XNU in QEMU VM (macOS & Linux).
#
# Usage:
#   tools/ios-hyper-gsi/run-vm.sh                      # build (if needed) and boot interactive XNU shell in QEMU
#   tools/ios-hyper-gsi/run-vm.sh --window             # open QEMU GUI window (Cocoa on macOS, GTK on Linux)
#   tools/ios-hyper-gsi/run-vm.sh --disk system27.apfs # attach an iOS 27 APFS disk image (virtio-blk)
#   tools/ios-hyper-gsi/run-vm.sh --cpus 4             # number of virtual CPUs (default: 2)
set -euo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
if [ "$(uname -s)" = Darwin ]; then
	for p in /opt/homebrew/opt/llvm/bin /opt/homebrew/opt/lld/bin /opt/homebrew/opt/python@3.12/libexec/bin /opt/homebrew/bin /usr/local/opt/llvm/bin /usr/local/opt/lld/bin; do
		[ -d "$p" ] && PATH="$p:$PATH"
	done
	export PATH
fi

KERNEL=${KERNEL:-$REPO/../xnu-12377-hakios/BUILD/obj/mach.development.bcm2837}
ROOT_IMG=${ROOT_IMG:-$REPO/build/qemu-root.img}
CPUS=2
WINDOW=0
DISK=""
EXTRA_ARGS=()

while [ $# -gt 0 ]; do
	case "$1" in
	--window) WINDOW=1; shift ;;
	--cpus) CPUS=$2; shift 2 ;;
	--disk) DISK=$2; shift 2 ;;
	--kernel) KERNEL=$2; shift 2 ;;
	--ramdisk) ROOT_IMG=$2; shift 2 ;;
	--) shift; EXTRA_ARGS+=("$@"); break ;;
	-h|--help)
		sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	*) EXTRA_ARGS+=("$1"); shift ;;
	esac
done

mkdir -p "$REPO/build"

if [ ! -f "$REPO/arch/arm64/boot/loader.efi" ]; then
	echo "=== Building UEFI loader (loader.efi) ==="
	bash "$REPO/arch/arm64/boot/build.sh"
fi

if [ ! -f "$KERNEL" ]; then
	echo "=== Building HakiOS XNU kernel ==="
	bash "$REPO/kernel/build.sh"
fi

if [ ! -f "$ROOT_IMG" ]; then
	echo "=== Building open-source APFS test rootfs ($ROOT_IMG) ==="
	bash "$REPO/tools/qemu-root.sh" "$ROOT_IMG"
fi

CMD=(bash "$REPO/tools/qemu-kernel.sh" --cpus "$CPUS" --ramdisk "$ROOT_IMG")
[ -n "$DISK" ] && CMD+=(--disk "$DISK")
if [ "$WINDOW" = 1 ]; then
	CMD+=(--window --interactive)
else
	CMD+=(--interactive)
fi
CMD+=(${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"} "$KERNEL")

echo "=== Booting XNU in QEMU VM (Ctrl-C to exit) ==="
exec "${CMD[@]}"
