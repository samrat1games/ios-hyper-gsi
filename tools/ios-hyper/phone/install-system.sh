#!/bin/bash
# tools/ios-hyper/phone/install-system.sh SYSTEM.apfs [64|128|256]: the FIRST install of the iOS system image on YOUR phone
# (in HyperOS, USB debugging, root for the shell): Android's own Dynamic System Update makes a reserved file in /data (a
# "DSU" of 64, 128 or 256 GB: iOS's storage, what Settings shows as its capacity -- asked when not given) with the system
# image at its start and zeros after; then it is DISABLED, so HyperOS keeps starting as before. The boot loader finds that
# file on the storage and iOS runs from it: the system image (read only, ~5 GB) at its start, iOS's own data (apps,
# photos, settings: /private/var) in the rest. That space is taken from HyperOS' free space and is gone from HyperOS.
#
# tools/ios-hyper/phone/install-system.sh --finish: only the last steps (the DSU disabled, the copy of the image taken
# away), for when the phone restarted during the install and this script was stopped before it could do them.
#
# WRITES TO THE PHONE: /data (free space is checked first: SIZE + 16 GB). Undo, from HyperOS: adb shell su -c 'gsi_tool wipe'
# (that deletes iOS's data too). A later system image goes in with update-system.py, which keeps iOS's data.
# A phone that already has a DSU is refused: wipe it first if that is what you want.
#
# (2026-12-14) Right after it has written the DSU, gsid enables it for one start and the phone may restart by itself (or
# gsid's service goes away): adb drops while "gsi_tool install" still runs, and the steps after it were never done --
# testers had to disable the DSU by hand. Now the install's end is not taken from adb (adb exec-out has no exit status
# of the command; the command says its own, "install-rc=N"), and whether it got through or adb dropped, the script waits
# for the phone to be back in HyperOS (up to 15 minutes; if the boot menu shows, choose HyperOS), asks gsid whether the
# DSU is installed, and disables it itself.
set -euo pipefail
die() { echo "install-system.sh: $*" >&2; exit 1; }
R=${IOS_HYPER_PHONE_ROOT:-}       # (the host tests only: the phone's paths under a directory of theirs; empty for a phone)
POLL=${IOS_HYPER_POLL:-5}         # (seconds between two looks at the phone while it is away; the tests make it 0) ...
TRIES=${IOS_HYPER_TRIES:-180}     # ... and how many looks: 15 minutes
TMP=$R/data/local/tmp/ios-hyper-system.img
# (tr -d '\r': Windows' adb.exe, used from WSL, ends its lines with CR LF)
ad() { adb "$@" | tr -d '\r'; }
su_() { adb exec-out su -c "$1" | tr -d '\r'; }

# the phone on adb, started, with root for the shell
in_hyperos() {
	[ "$(adb get-state 2> /dev/null | tr -d '\r')" = device ] &&
		[ "$(su_ 'getprop sys.boot_completed' 2> /dev/null)" = 1 ] &&
		[ "$(su_ 'id -u' 2> /dev/null)" = 0 ]
}

wait_hyperos() {
	local try=0
	until in_hyperos; do
		try=$((try + 1))
		[ "$try" -le "$TRIES" ] || die "the phone did not come back in HyperOS. When it runs HyperOS again (connected, USB debugging on), run: tools/ios-hyper/phone/install-system.sh --finish"
		sleep "$POLL"
	done
}

# ask CMD: CMD run as root once the phone is in HyperOS -- again, if a restart cut it short -- its output and "rc=N" last
ask() {
	local out try
	for try in 1 2 3 4 5 6; do
		wait_hyperos
		out=$(su_ "$1; echo \"rc=\$?\"") || out=
		case $out in *rc=*) printf '%s\n' "$out"; return 0 ;; esac
		sleep "$POLL"
	done
	die "the phone keeps going away. When it stays in HyperOS, run: tools/ios-hyper/phone/install-system.sh --finish"
}

# the steps after the install: wait for HyperOS, see that the DSU is there, disable it, take the copy of the image away
finish() {
	local status out try
	echo "install-system.sh: waiting for the phone in HyperOS (it may restart once by itself now: that is normal; if the boot menu shows, choose HyperOS)"
	out=$(ask 'getprop ro.gsid.image_running')
	[ "$(printf '%s\n' "$out" | sed -n 1p)" != 1 ] || die "the phone started from the DSU: restart it, then run: tools/ios-hyper/phone/install-system.sh --finish"
	out=$(ask 'gsi_tool status')
	status=$(printf '%s\n' "$out" | grep -v '^rc=' | sed -n 1p) || status=
	if [ "$status" != installed ]; then
		ask "rm -f $TMP" > /dev/null
		die "the DSU did not get installed (gsi_tool status: ${status:-nothing}). Clean up with: adb shell su -c 'gsi_tool wipe', then run install-system.sh again"
	fi
	for try in 1 2 3 4 5 6; do        # (gsid may still be busy right after the install: exit 70)
		out=$(ask 'gsi_tool disable')
		[ "$(printf '%s\n' "$out" | tail -n 1)" = rc=0 ] && break
		[ "$try" = 6 ] && die "the DSU is installed but NOT disabled: run adb shell su -c 'gsi_tool disable' before restarting"
		sleep "$POLL"
	done
	ask 'gsi_tool status' | grep -v '^rc=' || true
	ask "rm -f $TMP" > /dev/null
	echo "install-system.sh: done. The DSU is installed and disabled: HyperOS starts as before, the boot menu starts iOS from it."
	echo "install-system.sh: to check the image on the storage (reads only): tools/ios-hyper/phone/update-system.py SYSTEM.apfs --compare"
}

if [ "${1:-}" = --finish ]; then
	[ $# = 1 ] || die "usage: install-system.sh --finish"
	finish
	exit 0
fi
IMG=${1:?usage: install-system.sh SYSTEM.apfs [64|128|256]   (the storage for iOS in GB; asked when not given)}
GB=${2:-}
if [ -z "$GB" ]; then
	[ -t 0 ] || die "give iOS's storage size: 64, 128 or 256 (GB)"
	echo "How much of the phone's storage should iOS get? It is taken from HyperOS' free space."
	echo "  64  GB   (about 55 GB for your apps and files in iOS)"
	echo "  128 GB   (about 119 GB)"
	echo "  256 GB   (about 247 GB)"
	read -r -p "64, 128 or 256 [256]: " GB
	GB=${GB:-256}
fi
case $GB in
	64|128|256) ;;
	*) die "iOS's storage size must be 64, 128 or 256 (GB), not '$GB'";;
esac
SIZE=$((GB * 1000000000))         # (decimal GB, as phones count them: Settings shows exactly 64/128/256 GB)
STORE=$((2042368 * 4096))         # where iOS's data begins (bsd/dev/board/ufs.c UFS_WRITE_FIRST): the image must end before
[ -s "$IMG" ] || die "no $IMG"
isz=$(stat -c %s "$IMG")
[ $((isz % 4096)) = 0 ] || die "$IMG is not whole 4 KB blocks"
[ "$isz" -lt "$STORE" ] || die "$IMG ($isz bytes) reaches iOS's data area at $STORE"
[ "$(adb get-state 2>/dev/null | tr -d '\r')" = device ] || die "no phone in HyperOS on adb"
[ "$(ad shell getprop ro.product.device)" = popsicle ] || die "this is not a Xiaomi 17 Pro Max (popsicle)"
[ "$(su_ 'id -u')" = 0 ] || die "no root for the shell (grant \"Shell\" in KernelSU/Magisk)"
status=$(su_ 'gsi_tool status' | sed -n 1p)
[ "$status" != installed ] || die "this phone already has a DSU (gsi_tool status: installed). To put a new system image on it and keep iOS's data: tools/ios-hyper/phone/update-system.py. To replace it (iOS's data goes with it): adb shell su -c 'gsi_tool wipe', then run this again"
free=$(su_ "df $R/data | tail -1" | awk '{print $4 * 1024}')   # (toybox df: 1K blocks; -B1 is not supported)
need=$((SIZE + isz))
free_gb=$((free / 1000000000)); need_gb=$((need / 1000000000))
[ "$free" -gt $((need + 16 * 1024 * 1024 * 1024)) ] ||
	die "HyperOS has $free_gb GB free; $GB GB for iOS needs $need_gb GB + 16 GB to spare: choose a smaller size, or free some space"
echo "install-system.sh: copying the system image to the phone ($((isz / 1000000)) MB)"
adb push "$IMG" "$TMP" > /dev/null
want=$(sha256sum < "$IMG" | cut -c1-64)
[ "$(su_ "sha256sum $TMP" | cut -c1-64)" = "$want" ] || { su_ "rm -f $TMP"; die "the copy on the phone is not the image: nothing installed"; }
echo "install-system.sh: making the $((SIZE / 1000000000)) GB DSU (image + zeros: this takes a while)"
said=$(mktemp)
trap 'rm -f "$said"' EXIT
# (its own exit status in its output: adb exec-out has none; nothing at all if adb dropped -- the phone restarting)
su_ "{ cat $TMP; head -c $((SIZE - isz)) /dev/zero; } | gsi_tool install --gsi-size $SIZE --userdata-size 1073741824; echo \"install-rc=\$?\"" |
	tee "$said" || true
rc=$(sed -n 's/^install-rc=//p' "$said")
case $rc in
	0) ;;
	'') echo "install-system.sh: the connection to the phone dropped at the install's end" ;;
	*) echo "install-system.sh: gsi_tool install said $rc: looking at what it left" ;;
esac
finish
