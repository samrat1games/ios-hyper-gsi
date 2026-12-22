#!/bin/bash
# gsi/init-ios-vm.sh: Universal ARM64 iOS 27 VM-GSI runtime launcher.
# Runs on any ARM64 Android (Termux / Linux chroot / VM-GSI system.img), Linux, or Apple Silicon macOS.
# Automatically selects KVM (Android/Linux), HVF (Apple Silicon macOS), or TCG fallback.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BASE=${IOS_HYPER_GSI_DIR:-$(cd "$HERE/.." && pwd)}

KERNEL=${KERNEL:-$BASE/boot/mach.development.bcm2837}
LOADER=${LOADER:-$BASE/boot/loader.efi}
UEFI_FD=${UEFI_FD:-$BASE/boot/QEMU_EFI.fd}
ROOT_APFS=${ROOT_APFS:-$BASE/images/root26-darwin.apfs}
SYSTEM_APFS=${SYSTEM_APFS:-$BASE/images/system27.apfs}
MKPAYLOAD=${MKPAYLOAD:-$BASE/bin/mkpayload.py}
TMP_DIR=${TMPDIR:-/tmp}
[ -d "$TMP_DIR" ] || TMP_DIR=/data/local/tmp
LOG=${LOG:-$TMP_DIR/ios-hyper-vm.log}
MON=${MON:-$TMP_DIR/ios-hyper-vm.mon}

export PATH="/data/data/com.termux/files/usr/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
if [ -d /data/data/com.termux/files/usr/lib ]; then
	export LD_LIBRARY_PATH="/data/data/com.termux/files/usr/lib:${LD_LIBRARY_PATH:-}"
fi
QEMU=${QEMU:-$(command -v qemu-system-aarch64 || true)}
[ -n "$QEMU" ] || { echo "init-ios-vm: qemu-system-aarch64 not found (Android Termux: pkg install qemu-system-aarch64-headless)" >&2; exit 1; }
for f in "$KERNEL" "$LOADER" "$UEFI_FD" "$ROOT_APFS" "$SYSTEM_APFS"; do
	[ -f "$f" ] || { echo "init-ios-vm: missing required file: $f" >&2; exit 1; }
done

# Auto-detect fastest hardware accelerator on host SoC (Snapdragon/MediaTek/Unisoc/Apple Silicon)
OS=$(uname -s)
if [ -z "${QEMU_ACCEL:-}" ]; then
	if [ "$OS" = Darwin ] && [ "$(uname -m)" = arm64 ]; then
		QEMU_ACCEL="hvf"
		QEMU_CPU=${QEMU_CPU:-host}
	elif [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
		QEMU_ACCEL="kvm"
		QEMU_CPU=${QEMU_CPU:-host}
	else
		QEMU_ACCEL="tcg,thread=multi,tb-size=512"
		QEMU_CPU=${QEMU_CPU:-max}
	fi
fi

# Default to 3G host RAM: with PAYLOAD_BASE=0x50000000 + LOADER_BASE=0x41000000,
# XNU gets ~2.55 GB of contiguous RAM inside only 3 GB total host RAM (vs 2.12 GB out of 5 GB before!).
QEMU_MEMORY=${QEMU_MEMORY:-3G}
PAYLOAD_ADDR=${PAYLOAD_ADDR:-0x50000000}

if [ -z "${CPUS:-}" ]; then
	if [ "$OS" = Darwin ]; then
		HOST_CPUS=$(sysctl -n hw.ncpu 2>/dev/null || echo 4)
	else
		HOST_CPUS=$(nproc 2>/dev/null || echo 4)
	fi
	# Leave >=2 host cores for macOS/Linux host + QEMU iothread so HVF/KVM vCPUs
	# are never preempted while holding an XNU ticket spinlock.
	if [ "$HOST_CPUS" -ge 8 ]; then
		CPUS=6
	else
		CPUS=4
	fi
fi
if [ -z "${DISPLAY_OPT:-}" ]; then
	if [ "$OS" = Darwin ]; then
		DISPLAY_OPT="cocoa,show-cursor=on"
	elif [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; then
		DISPLAY_OPT="gtk,show-cursor=on"
	else
		# Headless Android/Linux: expose VNC on 127.0.0.1:5900 so any VNC viewer / Termux-X11 can show fullscreen iOS
		DISPLAY_OPT="vnc=127.0.0.1:0"
		echo "init-ios-vm: headless display -> connect VNC viewer to 127.0.0.1:5900"
	fi
fi

# Start Android API Bridge host daemon on 127.0.0.1:8098 (reachable from iOS VM at 10.0.2.2:8098)
BRIDGE_SCRIPT=${BRIDGE_SCRIPT:-$BASE/bin/android-bridge-host.py}
BRIDGE_PID=""
if [ -f "$BRIDGE_SCRIPT" ] && ! (echo >/dev/tcp/127.0.0.1/8098) 2>/dev/null; then
	python3 "$BRIDGE_SCRIPT" >/tmp/android-bridge-host.log 2>&1 &
	BRIDGE_PID=$!
fi

W=$(mktemp -d "$TMP_DIR/ios-hyper.XXXXXX")
trap 'rm -rf "$W"; [ -n "$BRIDGE_PID" ] && kill "$BRIDGE_PID" 2>/dev/null || true' EXIT
mkdir -p "$W/esp/EFI/BOOT"
cp "$LOADER" "$W/esp/EFI/BOOT/BOOTAA64.EFI"
python3 -c 'import sys; open(sys.argv[1], "wb").truncate(64 * 1024 * 1024)' "$W/vars.fd"

# Keep a persistent device serial/ECID seed locally across reboots (required for Apple ID / App Store sessions)
ID_FILE=${IDENTITY_FILE:-$BASE/identity.seed}
if [ ! -s "$ID_FILE" ]; then
	python3 -c 'import secrets; print(f"{secrets.randbits(64):016x}")' > "$ID_FILE"
fi
IDENTITY_SEED=$(tr -d ' \r\n' < "$ID_FILE")

OS_TARGET=${OS_TARGET:-ios}
UEFI_MODE=${UEFI_MODE:-hakios}
DEVICE_CLASS=${DEVICE_CLASS:-iphone}
METAL_BRIDGE=${METAL_BRIDGE:-0}

# Select UEFI loader (HakiOS UEFI vs UniXNU UEFI if staged under $BASE/boot/unixnu-loader.efi)
if [ "$UEFI_MODE" = "unixnu" ] && [ -f "$BASE/boot/unixnu-loader.efi" ]; then
	LOADER="$BASE/boot/unixnu-loader.efi"
fi

MG_EXTRA_ARGS=""
if [ "$DEVICE_CLASS" = "ipad" ]; then
	MG_EXTRA_ARGS="mg_device_class=iPad"
fi

CMDLINE="cpus=$CPUS identity=$IDENTITY_SEED slto_us=30000000 tlto_us=30000000 virtio_net=1 virtio_input=1 virtio_blk=1 rd=md0 launchd_unsecure_cache=1 gpu=$METAL_BRIDGE island=0 $MG_EXTRA_ARGS ${BOOT_ARGS_EXTRA:-}"
python3 "$MKPAYLOAD" -o "$W/payload.bin" \
	"kernel=$KERNEL" \
	"ramdisk=$ROOT_APFS" \
	"--cmdline=$CMDLINE" >/dev/null

echo "=== ios-hyper-gsi VM-GSI Runtime ==="
echo "  accel   : $QEMU_ACCEL (cpu=$QEMU_CPU, smp=$CPUS, mem=$QEMU_MEMORY)"
echo "  display : $DISPLAY_OPT"
echo "  network : virtio-net (en0 -> host Wi-Fi/LTE via user NAT)"
echo "  log     : $LOG"

exec "$QEMU" \
	-M virt,gic-version=3 -cpu "$QEMU_CPU" -smp "$CPUS" -m "$QEMU_MEMORY" -accel "$QEMU_ACCEL" \
	-drive "if=pflash,format=raw,readonly=on,file=$UEFI_FD" \
	-drive "if=pflash,format=raw,file=$W/vars.fd" \
	-drive "file=fat:rw:$W/esp,format=raw,if=virtio" \
	-device virtio-rng-pci -device ramfb \
	-device "loader,file=$W/payload.bin,addr=$PAYLOAD_ADDR,force-raw=on" \
	-display "$DISPLAY_OPT" \
	-chardev "stdio,id=console,signal=on,logfile=$LOG" -serial chardev:console \
	-monitor "unix:$MON,server,nowait" \
	-global virtio-mmio.force-legacy=false \
	-netdev user,id=net0 -device virtio-net-device,netdev=net0 \
	-device virtio-keyboard-device -device virtio-tablet-device \
	-object iothread,id=io0 \
	-drive "file=$SYSTEM_APFS,format=raw,if=none,id=disk0,readonly=on,cache=unsafe,aio=threads" \
	-device virtio-blk-device,drive=disk0,iothread=io0 \
	-no-reboot
