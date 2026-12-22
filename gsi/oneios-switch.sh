#!/system/bin/sh
# gsi/oneios-switch.sh: OneiOS-style zero-flash Android <-> iOS 27.2 switcher for ios-hyper-gsi.
#
# Runs alongside One UI / Android on any rooted ARM64 Android device (Samsung Tab S8+,
# Snapdragon, MediaTek, Unisoc) from a single folder without flashing /system or /boot:
#   1. Starts android-bridge-host.py (real Android battery/Wi-Fi/sensors/clipboard/haptics bridge).
#   2. Optionally suspends Android SurfaceFlinger so iOS gets maximum RAM & CPU.
#   3. Launches ios-hyper-gsi (XNU 12377 + iOS 27.2, 3 GB RAM map = 2.62 GB usable XNU RAM)
#      directly on /dev/kvm (near-native ARM64 CPU speed).
#   4. Watches hardware keys via `getevent`: hold Volume Up + Volume Down (~2s) at any time
#      to cleanly stop iOS and return in-place to Android / One UI.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
BASE=${IOS_HYPER_GSI_DIR:-$(cd "$HERE/.." && pwd)}
PAUSE_ANDROID_UI=${PAUSE_ANDROID_UI:-0}   # set to 1 on rooted Android for full DRM/RAM handoff
RETURN_HOLD_SEC=${RETURN_HOLD_SEC:-2}

if [ "$(uname -s)" != "Linux" ]; then
	echo "oneios-switch: detected $(uname -s) host — running standard desktop VM mode."
	exec bash "$BASE/bin/init-ios-vm.sh"
fi

if [ "$(id -u)" -ne 0 ] && [ "$PAUSE_ANDROID_UI" = "1" ]; then
	echo "oneios-switch: PAUSE_ANDROID_UI=1 requires root (su -c ...)" >&2
	exit 1
fi

VM_PID=""
WATCH_PID=""
BRIDGE_PID=""
SF_PAUSED=0

restore_android() {
	echo ""
	echo "[oneios-switch] Restoring Android / One UI..."
	[ -n "$WATCH_PID" ] && kill "$WATCH_PID" 2>/dev/null || true
	[ -n "$VM_PID" ] && kill "$VM_PID" 2>/dev/null || true
	[ -n "$BRIDGE_PID" ] && kill "$BRIDGE_PID" 2>/dev/null || true
	if [ "$SF_PAUSED" = "1" ] && command -v start >/dev/null 2>&1; then
		start surfaceflinger 2>/dev/null || true
		SF_PAUSED=0
	fi
	echo "[oneios-switch] Returned cleanly to Android."
}
trap restore_android EXIT INT TERM

# Watch Volume Up (KEY_VOLUMEUP = 0073) + Volume Down (KEY_VOLUMEDOWN = 0072)
# without grabbing /dev/input exclusively (safe return even if iOS hangs).
start_key_watchdog() {
	command -v getevent >/dev/null 2>&1 || return 0
	(
		vol_up=0
		vol_dn=0
		hold_start=0
		getevent -q 2>/dev/null | while read -r _ type code val; do
			# EV_KEY = 0001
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
					echo "[oneios-switch] Vol+ + Vol- held -> returning to Android!" >&2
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

echo "=== ios-hyper-gsi: OneiOS-style Zero-Flash Switcher ==="
echo "  base   : $BASE"
echo "  return : Hold Volume Up + Volume Down (${RETURN_HOLD_SEC}s) or Ctrl+C"

# 1. Start Android API Bridge on 127.0.0.1:8098 (iOS reads via 10.0.2.2:8098)
if [ -f "$BASE/bin/android-bridge-host.py" ] && command -v python3 >/dev/null 2>&1; then
	python3 "$BASE/bin/android-bridge-host.py" >/tmp/android-bridge-host.log 2>&1 &
	BRIDGE_PID=$!
fi

# 2. Optionally pause Android SurfaceFlinger for max RAM/CPU on rooted devices
if [ "$PAUSE_ANDROID_UI" = "1" ] && command -v stop >/dev/null 2>&1; then
	echo "[oneios-switch] Pausing Android SurfaceFlinger (zero-flash handoff)..."
	stop surfaceflinger 2>/dev/null || true
	SF_PAUSED=1
fi

# 3. Start safe Vol+ + Vol- return watchdog
start_key_watchdog

# 4. Launch iOS 27.2 (3 GB RAM map, KVM hardware acceleration when /dev/kvm is present)
IOS_HYPER_GSI_DIR="$BASE" bash "$BASE/bin/init-ios-vm.sh" &
VM_PID=$!
wait "$VM_PID" || true
