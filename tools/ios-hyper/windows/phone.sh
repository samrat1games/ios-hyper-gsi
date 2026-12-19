#!/bin/bash
# tools/ios-hyper/windows/phone.sh STEP: the guide's sections 5 to 7, one step at a time, for ios-hyper.ps1 (which asks before
# each step that writes). The work is done by tools/ios-hyper/phone/'s own scripts; this one finds the files, calls them and
# says what is already done.
#
#   state         reads: one "name=value" line each (device slot active dsu menu battery free_gb)
#   check         ios-hyper-setup.sh --check: would slot b take the menu? Copies files to /data/local/tmp, changes no partition
#   system GB     WRITES: iOS's storage (64, 128 or 256 GB) with the system in it (install-system.sh)
#   finish        the end of "system", when the phone went away before it was done
#   menu          WRITES slot b: the boot menu and iOS's start; the backups are copied to the computer
#   try           restarts the phone into fastboot and starts the menu from memory, once; writes nothing
#   switch        slot b becomes the one that starts; the phone restarts
#
# In the environment: ADB and FASTBOOT, the programs (Windows' adb.exe and fastboot.exe too: the paths are translated for
# them); OUT, the build's results; BACKUP, the folder for the backups.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/../phone" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
ADB=${ADB:-adb} FASTBOOT=${FASTBOOT:-fastboot}
OUT=${OUT:-$ROOT/build/ios-hyper/out}
BACKUP=${BACKUP:-$HOME/ios-hyper-files/backup-slot-b}
POLL=${IOS_HYPER_POLL:-2}
TMP=/data/local/tmp
export ADB FASTBOOT
die() { echo "phone.sh: $*" >&2; exit 1; }

# an "adb" for the phone scripts: it calls $ADB, and gives a Windows program Windows' names of the files to copy
BIN=$(mktemp -d); trap 'rm -rf "$BIN"' EXIT
cat > "$BIN/adb" <<'EOF'
#!/bin/bash
# only "push FILE... PLACE" and "pull PLACE FOLDER" name files of this computer
case $ADB in *.exe) ;; *) exec "$ADB" "$@" ;; esac
a=("$@")
case ${1:-} in
	push) for ((i = 1; i < $# - 1; i++)); do [ ! -e "${a[i]}" ] || a[i]=$(wslpath -w "${a[i]}"); done ;;
	pull) a[$# - 1]=$(wslpath -w "${a[$# - 1]}") ;;
esac
exec "$ADB" "${a[@]}"
EOF
chmod +x "$BIN/adb"
PATH=$BIN:$PATH
file() { case $FASTBOOT in *.exe) wslpath -w "$1" ;; *) printf '%s\n' "$1" ;; esac; }

# root_ CMD: CMD as root on the phone, whole (quoted once for the phone's shell); no single quotes in it
root_() { case $1 in *\'*) die "quote in a command" ;; esac; adb exec-out "su -c '$1'" < /dev/null | tr -d '\r'; }
# root_rc CMD: the same on the screen, and its own exit status
root_rc() {
	local log rc
	log=$(mktemp)
	root_ "$1; echo rc=\$?" | tee "$log" | grep -v '^rc=' || true
	rc=$(sed -n 's/^rc=//p' "$log" | tail -1); rm -f "$log"
	[ -n "$rc" ] || die "the connection to the phone dropped"
	return "$rc"
}
in_hyperos() {
	[ "$(adb get-state 2> /dev/null < /dev/null | tr -d '\r')" = device ] || die "no phone in HyperOS (USB debugging on, this computer allowed?)"
	[ "$(adb shell getprop ro.product.device < /dev/null | tr -d '\r')" = popsicle ] || die "this is not a Xiaomi 17 Pro Max (popsicle)"
	[ "$(root_ 'id -u')" = 0 ] || die "no root for the shell (allow \"Shell\" in KernelSU/Magisk)"
}
slot_a() { [ "$(adb shell getprop ro.boot.slot_suffix < /dev/null | tr -d '\r')" = _a ] || die "HyperOS is not running from slot a (guide, section 0): nothing was changed"; }
built() { local f; for f in "$@"; do [ -s "$OUT/$f" ] || die "no $OUT/$f: build first"; done; }
copy_menu() {
	built boot_b-avb.img
	adb push "$OUT/boot_b-avb.img" "$HERE/ios-hyper-setup.sh" "$HERE/ios-hyper-service.sh" "$HERE/ios-hyper-switch.sh" $TMP/ \
		< /dev/null > /dev/null || die "could not copy the files to the phone"
	SHA=$(sha256sum "$OUT/boot_b-avb.img" | cut -c1-64)
}

case ${1:-} in
state)
	in_hyperos
	echo "device=popsicle"
	echo "slot=$(adb shell getprop ro.boot.slot_suffix < /dev/null | tr -d '\r_')"
	case $(root_ 'service call android.hardware.boot.IBootControl/default 1') in
		*"00000000 00000001"*) echo active=b ;;
		*"00000000 00000000"*) echo active=a ;;
		*) echo active=unknown ;;
	esac
	[ "$(root_ 'gsi_tool status' | sed -n 1p)" = installed ] && echo dsu=installed || echo dsu=none
	menu=none
	if [ "$(root_ 'head -c 8 /dev/block/by-name/boot_b')" = 'ANDROID!' ]; then
		menu=other
		if [ -s "$OUT/boot_b-avb.img" ]; then
			n=$(stat -c %s "$OUT/boot_b-avb.img")
			[ "$(root_ "head -c $n /dev/block/by-name/boot_b | sha256sum" | cut -c1-64)" = "$(sha256sum "$OUT/boot_b-avb.img" | cut -c1-64)" ] && menu=same
		fi
	fi
	echo "menu=$menu"
	[ -n "$(root_ 'ls /data/adb/service.d/ios-hyper.sh 2> /dev/null')" ] && echo service=yes || echo service=no
	echo "battery=$(root_ 'cat /sys/class/power_supply/battery/capacity')"
	echo "free_gb=$(root_ 'df -k /data' | tail -1 | awk '{printf "%d", $4 * 1024 / 1e9}')"
	;;
check)
	in_hyperos; slot_a; copy_menu
	root_rc "sh $TMP/ios-hyper-setup.sh --check $TMP/boot_b-avb.img $SHA"
	;;
system)
	case ${2:-} in 64|128|256) ;; *) die "usage: phone.sh system 64|128|256" ;; esac
	in_hyperos; slot_a; built system27.apfs
	bash "$HERE/install-system.sh" "$OUT/system27.apfs" "$2"
	;;
finish)
	bash "$HERE/install-system.sh" --finish
	;;
menu)
	in_hyperos; slot_a
	[ "$(root_ 'gsi_tool status' | sed -n 1p)" = installed ] || die "iOS's storage is not on the phone yet: nothing was changed"
	copy_menu
	root_rc "sh $TMP/ios-hyper-setup.sh $TMP/boot_b-avb.img $SHA" || die "the setup stopped (its own last line says why)"
	# the backups also on the computer; an earlier copy is kept (the first one is the phone as it was)
	if [ ! -e "$BACKUP" ]; then
		mkdir -p "$BACKUP.part"
		adb pull $TMP/ios-hyper-backup/. "$BACKUP.part" < /dev/null > /dev/null || die "slot b is written, but its backups could not be copied to the computer (they are on the phone in $TMP/ios-hyper-backup)"
		mv "$BACKUP.part" "$BACKUP"
	fi
	echo "phone.sh: slot b's backups: $BACKUP"
	;;
try)
	in_hyperos; built test-boot.img
	adb reboot bootloader < /dev/null
	echo "phone.sh: waiting for the phone's fastboot screen"
	for ((i = 0; ; i++)); do
		[ -z "$("$FASTBOOT" devices 2> /dev/null < /dev/null | grep fastboot)" ] || break
		[ $i -lt 45 ] || die "the computer does not see the phone in fastboot (on Windows: its driver is missing; Windows Update > optional updates has it). Hold Power until the phone restarts: it goes back to HyperOS"
		sleep "$POLL"
	done
	"$FASTBOOT" getvar product 2>&1 < /dev/null | tr -d '\r' | grep -qx 'product: *popsicle' || die "fastboot does not say popsicle: not going on"
	"$FASTBOOT" boot "$(file "$OUT/test-boot.img")" < /dev/null || die "fastboot could not start it"
	;;
switch)
	in_hyperos; slot_a
	adb push "$HERE/ios-hyper-switch.sh" $TMP/ < /dev/null > /dev/null
	root_rc "sh $TMP/ios-hyper-switch.sh --no-reboot" || die "slot b did not become the active one"
	adb reboot < /dev/null
	;;
*)
	die "usage: phone.sh state | check | system 64|128|256 | finish | menu | try | switch"
	;;
esac
