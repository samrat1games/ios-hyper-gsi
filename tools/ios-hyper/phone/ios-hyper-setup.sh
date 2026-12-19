#!/system/bin/sh
# ios-hyper-setup.sh (2026-12-12) -- run as root on HyperOS (slot a): makes slot b the iOS boot menu.
#
#   sh ios-hyper-setup.sh BOOT_B_IMAGE [SHA256]
#   sh ios-hyper-setup.sh --check BOOT_B_IMAGE [SHA256]     only step 1, the checks: changes nothing
#
# 1. checks: running from slot a, root, the image's checksum, slot b's core firmware identical to slot a's
#    (xbl, tz, hyp, abl, uefi, aop, devcfg, ...: no anti-rollback question can come up)
# 2. backs up every slot b partition it writes, into /data/local/tmp/ios-hyper-backup/ (pull them to a computer)
# 3. copies from slot a to slot b what differs or is empty there and the bootloader needs:
#    imagefv modem modemfirmware dsp bluetooth pdp_cdb vendor_boot init_boot dtbo recovery vbmeta   (slot a is only read)
# 4. writes BOOT_B_IMAGE into boot_b and reads it back
# 5. installs ios-hyper-service.sh (next to this script) as /data/adb/service.d/ios-hyper.sh: after every HyperOS start
#    it makes slot b active again, so every power-on shows the menu (Volume Up / Down move, Power confirms)
# It does NOT switch slots now: ios-hyper-switch.sh does (Android's boot control service, as a system update does).
# Plain HyperOS again: touch /data/adb/ios-hyper.off (or delete /data/adb/service.d/ios-hyper.sh), then fastboot set_active a.
# Undo: fastboot set_active a (or nothing: slot a stays the active one until the switch).
set -e
CHECK=
if [ "$1" = --check ]; then CHECK=1; shift; fi
IMG=$1
WANT=$2
BN=/dev/block/by-name
BK=/data/local/tmp/ios-hyper-backup
say() { echo "ios-hyper-setup: $*"; }
die() { echo "ios-hyper-setup: STOP: $*"; exit 1; }

[ "$(id -u)" = 0 ] || die "not root"
# (12-13) only the phone this is made for: another one (a Xiaomi 17 Pro, say) has other screens, cameras and firmware
[ "$(getprop ro.product.device)" = popsicle ] ||
	die "this is not a Xiaomi 17 Pro Max (popsicle) but '$(getprop ro.product.device)': nothing was changed"
[ "$(getprop ro.boot.slot_suffix)" = "_a" ] || die "HyperOS is not running from slot a"
[ -f "$IMG" ] || die "no image $IMG"
if [ -n "$WANT" ]; then
	GOT=$(sha256sum "$IMG" | cut -d' ' -f1)
	[ "$GOT" = "$WANT" ] || die "image checksum $GOT, expected $WANT"
fi
SZ=$(stat -c %s "$IMG")
BSZ=$(blockdev --getsize64 $BN/boot_b)
[ "$SZ" -le "$BSZ" ] || die "image $SZ bytes > boot_b $BSZ"
head -c 8 "$IMG" | grep -q ANDROID! || die "not a boot image"

for p in xbl xbl_config abl tz hyp uefi uefisecapp aop aop_config devcfg keymaster qupfw cpucp shrm tz_qti_config \
	tz_ac_config hyp_ac_config xbl_ac_config secretkeeper soccp tme_fw tme_config tme_seq_patch featenabler; do
	[ -e $BN/${p}_a ] && [ -e $BN/${p}_b ] || continue
	A=$(sha256sum $BN/${p}_a | cut -c1-32); B=$(sha256sum $BN/${p}_b | cut -c1-32)
	[ "$A" = "$B" ] || die "slot b's $p differs from slot a's: not going on (firmware versions)"
done
say "slot b's core firmware is identical to slot a's"
[ -z "$CHECK" ] || { say "only checked: nothing was changed"; exit 0; }

mkdir -p $BK
# (recovery: vbmeta chains it; an empty one = slot refused. vbmeta: the two slots' copies can differ in a few bytes on a
# phone whose firmware is the same in both, issue #11; slot a's is the one that starts HyperOS, with these partitions)
COPY="imagefv modem modemfirmware dsp bluetooth pdp_cdb vendor_boot init_boot dtbo recovery vbmeta"
for p in $COPY boot; do
	[ -e $BK/${p}_b.img ] || dd if=$BN/${p}_b of=$BK/${p}_b.img bs=4M 2>/dev/null
done
chmod 644 $BK/*.img
say "slot b backed up in $BK"

for p in $COPY; do
	A=$(sha256sum $BN/${p}_a | cut -d' ' -f1); B=$(sha256sum $BN/${p}_b | cut -d' ' -f1)
	if [ "$A" = "$B" ]; then say "$p: same in both slots"; continue; fi
	dd if=$BN/${p}_a of=$BN/${p}_b bs=4M conv=fsync 2>/dev/null
	B=$(sha256sum $BN/${p}_b | cut -d' ' -f1)
	[ "$A" = "$B" ] || die "${p}_b read back differs"
	say "$p: slot a -> slot b"
done

dd if="$IMG" of=$BN/boot_b bs=4M conv=fsync 2>/dev/null
GOT=$(head -c "$SZ" $BN/boot_b | sha256sum | cut -d' ' -f1)
[ "$GOT" = "$(sha256sum "$IMG" | cut -d' ' -f1)" ] || die "boot_b read back differs"
say "boot_b written ($SZ bytes) and read back"
SVC=$(dirname "$0")/ios-hyper-service.sh
[ -f "$SVC" ] || die "no $SVC next to this script"
cp "$SVC" /data/adb/service.d/ios-hyper.sh
chmod 755 /data/adb/service.d/ios-hyper.sh
say "menu return script installed: /data/adb/service.d/ios-hyper.sh"
say "done. Start iOS: sh ios-hyper-switch.sh   (back to plain HyperOS at any time: fastboot set_active a)"
