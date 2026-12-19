#!/bin/bash
# tools/ios-hyper/windows/phone-test.sh: phone.sh against a pretend phone (no phone needed, nothing is written anywhere but a
# temporary folder): the order of the steps, and that it stops where it must.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/out" "$T/home"; bad=0
{ printf 'ANDROID!'; head -c 100000 /dev/urandom; } > "$T/out/boot_b-avb.img"
cp "$T/out/boot_b-avb.img" "$T/out/test-boot.img"; head -c 8192 /dev/zero > "$T/out/system27.apfs"
cat > "$T/adb" <<'EOF'
#!/bin/bash
# the pretend phone: $T/phone holds name=value settings; $T/log every call that changes something
. "$T/phone"
case $1 in
	get-state) echo "$state" ;;
	reboot) echo "reboot ${2:-}" >> "$T/log" ;;
	push) echo "push $(for a in "${@:2}"; do basename "$a"; done | tr '\n' ' ')" >> "$T/log" ;;
	pull) echo "pull" >> "$T/log"; mkdir -p "$3"; echo backup > "$3/boot_b.img" ;;
	shell) case "$*" in *ro.product.device*) printf '%s\r\n' "$device" ;; *slot_suffix*) printf '%s\r\n' "$slot" ;; esac ;;
	exec-out)
		c=${*:2}
		case $c in
			*"id -u"*) echo "$uid" ;;
			*"IBootControl/default 1"*) echo "Result: Parcel(00000000 0000000$active   '........')" ;;
			*"gsi_tool status"*) echo "$dsu" ;;
			*ios-hyper-setup.sh*) echo "${c#su -c }" | cut -c1-70 >> "$T/log"; echo "ios-hyper-setup: said"; echo "rc=$setup" ;;
			*ios-hyper-switch.sh*) echo "switch" >> "$T/log"; echo "rc=$switch" ;;
			*"head -c 8 "*) printf 'ANDROID!' ;;
			*sha256sum*) sha256sum < "$T/$menu" ;;
			*service.d*) echo /data/adb/service.d/ios-hyper.sh ;;
			*capacity*) echo 80 ;;
			*"df -k"*) echo "/dev/x 900000000 1 200000000 1% /data" ;;
		esac ;;
esac
EOF
cat > "$T/fastboot" <<'EOF'
#!/bin/bash
. "$T/phone"
case $1 in
	devices) printf '123\tfastboot\n' ;;
	getvar) echo "product: $product" >&2 ;;
	boot) echo "fastboot boot $(basename "$2")" >> "$T/log" ;;
esac
EOF
chmod +x "$T/adb" "$T/fastboot"
export T ADB=$T/adb FASTBOOT=$T/fastboot OUT=$T/out BACKUP=$T/home/backup IOS_HYPER_POLL=0
phone() { printf '%s\n' state=device device=popsicle slot=_a uid=0 active=0 dsu=installed setup=0 switch=0 menu=other product=popsicle "$@" > "$T/phone"; : > "$T/log"; }
echo x > "$T/other"
# expect NAME RC LOG STEP...: STEP's exit status, and the calls that changed something
expect() {
	local name=$1 rc=$2 log=$3 got; shift 3
	bash "$HERE/phone.sh" "$@" > "$T/said" 2>&1; got=$?
	if [ "$got" = "$rc" ] && grep -qxE -- "$log" <(tr '\n' ';' < "$T/log"; echo); then echo "ok   $name"
	else echo "FAIL $name: exit $got (wanted $rc); calls: $(tr '\n' ';' < "$T/log")"; sed 's/^/     /' "$T/said"; bad=1; fi
}
files='push boot_b-avb.img ios-hyper-setup.sh ios-hyper-service.sh ios-hyper-switch.sh tmp ;'
phone; expect "state" 0 '' state
grep -qx menu=other "$T/said" && grep -qx active=a "$T/said" && grep -qx free_gb=204 "$T/said" || { echo "FAIL state's lines"; cat "$T/said"; bad=1; }
phone menu=out/boot_b-avb.img active=1; expect "state, all there" 0 '' state
grep -qx menu=same "$T/said" && grep -qx active=b "$T/said" || { echo "FAIL state's lines"; cat "$T/said"; bad=1; }
phone; expect "check" 0 "$files.*--check.*;" check
phone setup=1; expect "check: the phone is refused" 1 "$files.*--check.*;" check
phone; expect "menu" 0 "$files.sh /data/local/tmp/ios-hyper-setup.sh /data/local/tmp/boot.*;pull;" menu
[ -s "$BACKUP/boot_b.img" ] || { echo "FAIL no backup"; bad=1; }
phone; expect "menu again: the first backup is kept" 0 "$files.sh [^;]*;" menu
rm -rf "$BACKUP"
phone setup=1; expect "menu: the setup stops, no backup pulled" 1 "$files.sh [^;]*;" menu
phone dsu=normal; expect "menu without iOS's storage" 1 '' menu
phone slot=_b; expect "menu from slot b" 1 '' menu
phone slot=_b; expect "system from slot b" 1 '' system 64
phone; expect "system: a size that is not offered" 1 '' system 100
phone; expect "system: iOS's storage is there already" 1 '' system 64
phone device=pandora; expect "another phone" 1 '' menu
phone uid=2000; expect "no root" 1 '' menu
phone state=recovery; expect "not in HyperOS" 1 '' switch
phone; expect "try" 0 'reboot bootloader;fastboot boot test-boot.img;' try
phone product=pudding; expect "try: fastboot is another phone" 1 'reboot bootloader;' try
phone; expect "switch" 0 'push ios-hyper-switch.sh tmp ;switch;reboot ;' switch
phone switch=1; expect "switch refused: no restart" 1 'push ios-hyper-switch.sh tmp ;switch;' switch
rm "$T/out/boot_b-avb.img"; phone; expect "menu without a build" 1 '' menu
[ $bad = 0 ] && echo "phone-test.sh: all good"
exit $bad
