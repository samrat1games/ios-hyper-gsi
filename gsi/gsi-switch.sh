#!/system/bin/sh
# gsi/gsi-switch.sh: Fast zero-flash Android -> ios-hyper-gsi switcher.
#
# 100% native to ios-hyper-gsi (no files copied from third-party launchers).
# Runs iOS 27.2 alongside Android from a single folder without flashing /system or /boot,
# with Android SoC performance optimizations:
#   1. Detects big/prime CPU cores via cpufreq and pins KVM/QEMU to them (taskset).
#   2. Temporarily boosts CPU governor to `performance` while iOS runs (restores on exit).
#   3. Trims idle Android background apps & drops page cache so 3 GB VM stays in real RAM.
#   4. Starts android-bridge-host.py (real Android battery/Wi-Fi/sensors/clipboard/haptics).
#   5. Hold Volume Up + Volume Down (2s) at any time to cleanly return to Android.
set -eu

export PATH="/data/data/com.termux/files/usr/bin:$PATH"
if [ -d /data/data/com.termux/files/usr/lib ]; then
	export LD_LIBRARY_PATH="/data/data/com.termux/files/usr/lib:${LD_LIBRARY_PATH:-}"
fi

HERE=$(cd "$(dirname "$0")" && pwd)
BASE=${IOS_HYPER_GSI_DIR:-$(cd "$HERE/.." && pwd)}
PAUSE_ANDROID_UI=${PAUSE_ANDROID_UI:-0}   # set to 1 on rooted Android for maximum RAM/CPU
BOOST_CPU=${BOOST_CPU:-1}                 # set to 0 to skip cpufreq/taskset tuning
RETURN_HOLD_SEC=${RETURN_HOLD_SEC:-2}

if [ "$(uname -s)" != "Linux" ]; then
	echo "gsi-switch: detected $(uname -s) host — running desktop HVF mode."
	exec bash "$BASE/bin/init-ios-vm.sh"
fi

VM_PID=""
WATCH_PID=""
BRIDGE_PID=""
SF_PAUSED=0
SAVED_GOVS=""

restore_android() {
	echo ""
	echo "[gsi-switch] Restoring Android state..."
	[ -n "$WATCH_PID" ] && kill "$WATCH_PID" 2>/dev/null || true
	[ -n "$VM_PID" ] && kill "$VM_PID" 2>/dev/null || true
	[ -n "$BRIDGE_PID" ] && kill "$BRIDGE_PID" 2>/dev/null || true
	# Restore original CPU governors
	if [ -n "$SAVED_GOVS" ]; then
		for entry in $SAVED_GOVS; do
			pol=${entry%%=*}
			gov=${entry#*=}
			[ -w "$pol" ] && echo "$gov" > "$pol" 2>/dev/null || true
		done
	fi
	if [ "$SF_PAUSED" = "1" ] && command -v start >/dev/null 2>&1; then
		start surfaceflinger 2>/dev/null || true
		SF_PAUSED=0
	fi
	echo "[gsi-switch] Returned cleanly to Android."
}
trap restore_android EXIT INT TERM

# Detect big/prime CPU cores (top 4 cores by max_freq) for taskset pinning on big.LITTLE SoCs
detect_big_mask() {
	python3 - <<'PY' 2>/dev/null || echo ""
import glob, os
cores = []
for p in glob.glob("/sys/devices/system/cpu/cpu[0-9]*/cpufreq/cpuinfo_max_freq"):
    try:
        cpu = int(p.split("/cpu")[2].split("/")[0])
        freq = int(open(p).read().strip())
        cores.append((freq, cpu))
    except Exception:
        pass
if not cores:
    raise SystemExit(0)
cores.sort(reverse=True)
mask = 0
for _, cpu in cores[:4]:
    mask |= (1 << cpu)
print(f"{mask:x}")
PY
}

boost_android_host() {
	[ "$(id -u)" -eq 0 ] || return 0
	# Free background Android memory so 3 GB iOS VM never hits ZRAM/swap
	if command -v am >/dev/null 2>&1; then
		am kill-all 2>/dev/null || true
	fi
	sync 2>/dev/null || true
	[ -w /proc/sys/vm/drop_caches ] && echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true

	# Switch CPU policies to performance while iOS is active
	if [ "$BOOST_CPU" = "1" ]; then
		for pol in /sys/devices/system/cpu/cpufreq/policy*/scaling_governor; do
			[ -w "$pol" ] || continue
			cur=$(cat "$pol" 2>/dev/null || true)
			[ -n "$cur" ] && SAVED_GOVS="$SAVED_GOVS $pol=$cur"
			echo performance > "$pol" 2>/dev/null || true
		done
	fi
}

start_key_watchdog() {
	command -v getevent >/dev/null 2>&1 || return 0
	(
		vol_up=0
		vol_dn=0
		hold_start=0
		getevent -q 2>/dev/null | while read -r _ type code val; do
			[ "$type" = "0001" ] || continue
			case "$code" in
				0073) [ "$val" = "00000001" ] && vol_up=1 || vol_up=0 ;;
				0072) [ "$val" = "00000001" ] && vol_dn=1 || vol_dn=0 ;;
				*) continue ;;
			esac
			if [ "$vol_up" = "1" ] && [ "$vol_dn" = "1" ]; then
				now=$(date +%s)
				[ "$hold_start" = "0" ] && hold_start=$now
				if [ $((now - hold_start)) -ge "$RETURN_HOLD_SEC" ]; then
					echo "[gsi-switch] Vol+ + Vol- held -> returning to Android!" >&2
					kill -TERM $$ 2>/dev/null || true
					break
				fi
			else
				hold_start=0
			fi
		done
	) &
	WATCH_PID=$!
}

BIG_MASK=$(detect_big_mask)
echo "=== ios-hyper-gsi: Fast Android Overlay Runner ==="
echo "  base     : $BASE"
echo "  big-mask : ${BIG_MASK:-auto}"
echo "  return   : Hold Volume Up + Volume Down (${RETURN_HOLD_SEC}s) or Ctrl+C"

boost_android_host

if [ -f "$BASE/bin/android-bridge-host.py" ] && command -v python3 >/dev/null 2>&1; then
	python3 "$BASE/bin/android-bridge-host.py" >/tmp/android-bridge-host.log 2>&1 &
	BRIDGE_PID=$!
fi

if [ "$PAUSE_ANDROID_UI" = "1" ] && [ "$(id -u)" -eq 0 ] && command -v stop >/dev/null 2>&1; then
	echo "[gsi-switch] Pausing Android SurfaceFlinger..."
	stop surfaceflinger 2>/dev/null || true
	SF_PAUSED=1
fi

start_key_watchdog

if [ -n "$BIG_MASK" ] && command -v taskset >/dev/null 2>&1; then
	IOS_HYPER_GSI_DIR="$BASE" taskset "$BIG_MASK" bash "$BASE/bin/init-ios-vm.sh" &
else
	IOS_HYPER_GSI_DIR="$BASE" bash "$BASE/bin/init-ios-vm.sh" &
fi
VM_PID=$!
wait "$VM_PID" || true
