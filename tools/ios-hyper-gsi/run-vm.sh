#!/bin/bash
# tools/ios-hyper-gsi/run-vm.sh: one-command build & boot of HakiOS/XNU or full iOS 27.2 in QEMU VM (macOS & Linux).
#
# Usage:
#   tools/ios-hyper-gsi/run-vm.sh                      # boot open-source XNU test shell in QEMU
#   tools/ios-hyper-gsi/run-vm.sh --ios27              # boot full portrait 416x896 iOS 27.2 UI (with HVF on Apple Silicon)
#   tools/ios-hyper-gsi/run-vm.sh --window             # open QEMU GUI window (Cocoa with visible cursor on macOS)
#   tools/ios-hyper-gsi/run-vm.sh --cpus 4             # number of virtual CPUs (default: 4 for --ios27, 2 otherwise)
set -euo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
if [ "$(uname -s)" = Darwin ]; then
	for p in /opt/homebrew/opt/llvm/bin /opt/homebrew/opt/lld/bin /opt/homebrew/opt/python@3.12/libexec/bin /opt/homebrew/bin /usr/local/opt/llvm/bin /usr/local/opt/lld/bin; do
		[ -d "$p" ] && PATH="$p:$PATH"
	done
	export PATH
	if [ "$(uname -m)" = arm64 ] && [ -z "${QEMU_ACCEL:-}" ]; then
		export QEMU_ACCEL=hvf
		export QEMU_CPU=host
	fi
fi

IOS=${IOS:-$REPO/../ios27}
KERNEL=${KERNEL:-$REPO/../xnu-12377-hakios/BUILD/obj/mach.development.bcm2837}
ROOT_IMG=${ROOT_IMG:-$REPO/build/qemu-root.img}
CPUS=""
WINDOW=0
IOS27=0
DISK=""
EXTRA_ARGS=()

while [ $# -gt 0 ]; do
	case "$1" in
	--ios27) IOS27=1; WINDOW=1; shift ;;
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

if [ "$IOS27" = 1 ]; then
	CPUS=${CPUS:-4}
	export QEMU_MEMORY=${QEMU_MEMORY:-5G}
	ROOT_IMG="$IOS/root26-darwin.apfs"
	DISK="$IOS/system27.apfs"
	[ -f "$ROOT_IMG" ] && [ -f "$DISK" ] || { echo "run-vm: missing $ROOT_IMG or $DISK" >&2; exit 1; }
	BOOT_ARGS="rd=md0 launchd_unsecure_cache=1 gpu=0 island=0 ${BOOT_ARGS_EXTRA:-}"
else
	CPUS=${CPUS:-2}
	if [ ! -f "$ROOT_IMG" ]; then
		echo "=== Building open-source APFS test rootfs ($ROOT_IMG) ==="
		bash "$REPO/tools/qemu-root.sh" "$ROOT_IMG"
	fi
	BOOT_ARGS="${BOOT_ARGS_EXTRA:-}"
fi

CMD=(bash "$REPO/tools/qemu-kernel.sh" --cpus "$CPUS" --ramdisk "$ROOT_IMG")
[ -n "$DISK" ] && CMD+=(--disk "$DISK")
[ -n "$BOOT_ARGS" ] && CMD+=(--boot-args "$BOOT_ARGS")
if [ "$WINDOW" = 1 ]; then
	CMD+=(--window --interactive)
else
	CMD+=(--interactive)
fi
CMD+=(${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"} "$KERNEL")

echo "=== Booting XNU in QEMU VM (accel=${QEMU_ACCEL:-default}, Ctrl-C to exit) ==="
exec "${CMD[@]}"
