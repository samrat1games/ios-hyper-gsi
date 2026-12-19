#!/bin/bash
# tools/ios-hyper/phone/pull-phone.sh OUT: copy off YOUR phone (in HyperOS, USB debugging on, root through KernelSU /
# Magisk granted to "Shell") what the build needs and cannot ship: the firmware of the modem, audio DSP, Wi-Fi/Bluetooth
# chip and GPU, the sensor hub's files, the audio DSP's calibration database, the phone's own calibration and Wi-Fi address, the modem's file-system
# partitions, the UEFI partition (its drivers), HyperOS' boot partition (its verification block) and the device tree.
#
# READ ONLY: nothing is written on the phone (every command is a cat or a tar of what is there). OUT keeps the phone's
# paths; then: python3 tools/ios-hyper/phone/arrange-phone-files.py OUT ARRANGED.
# What is in OUT is Xiaomi's, Qualcomm's and your phone's own: keep it on your computer, never publish it.
set -euo pipefail
OUT=${1:?usage: pull-phone.sh OUT}
[ ! -e "$OUT" ] || { echo "pull-phone.sh: $OUT exists: give a new folder" >&2; exit 1; }
command -v adb > /dev/null || { echo "pull-phone.sh: no adb (Android platform-tools)" >&2; exit 1; }
# (tr -d '\r': Windows' adb.exe, used from WSL, ends its lines with CR LF)
state=$(adb get-state 2>/dev/null | tr -d '\r' || true)
[ "$state" = device ] || { echo "pull-phone.sh: no phone in HyperOS on adb (USB debugging on, this computer allowed?)" >&2; exit 1; }
[ "$(adb shell getprop ro.product.device | tr -d '\r')" = popsicle ] ||
	{ echo "pull-phone.sh: this is not a Xiaomi 17 Pro Max (popsicle): $(adb shell getprop ro.product.device)" >&2; exit 1; }
su_() { adb exec-out su -c "$1"; }
[ "$(su_ 'id -u' | tr -d '\r')" = 0 ] || { echo "pull-phone.sh: no root for the shell (grant \"Shell\" in KernelSU/Magisk)" >&2; exit 1; }
mkdir -p "$OUT/partitions" "$OUT/sys/firmware"

# folders, with the phone's paths (links kept as links: arrange-phone-files.py leaves them out)
for d in /vendor/firmware_mnt/image /vendor/firmware /odm/firmware /vendor/bt_firmware/image /vendor/modem_firmware/image \
	/odm/etc/sensors/config /vendor/etc/sensors /mnt/vendor/persist/sensors /mnt/vendor/persist/wlan /odm/etc/acdbdata; do
	echo "  $d"
	su_ "tar -cf - -C / ${d#/}" | tar -xf - -C "$OUT" || { echo "pull-phone.sh: could not copy $d" >&2; exit 1; }
done
mkdir -p "$OUT/data/vendor/bluetooth"
su_ 'cat /data/vendor/bluetooth/calibration.bin' > "$OUT/data/vendor/bluetooth/calibration.bin"

# partitions (slot a: HyperOS'), each read whole
for part in uefi_a boot_a modemst1 modemst2 fsg fsc; do
	echo "  partition $part"
	su_ "cat /dev/block/by-name/$part" > "$OUT/partitions/$part.img"
	want=$(su_ "blockdev --getsize64 /dev/block/by-name/$part" | tr -d '\r')
	[ "$(stat -c %s "$OUT/partitions/$part.img")" = "$want" ] ||
		{ echo "pull-phone.sh: $part: $(stat -c %s "$OUT/partitions/$part.img") bytes copied, the partition has $want" >&2; exit 1; }
done
su_ 'cat /sys/firmware/fdt' > "$OUT/sys/firmware/fdt"
echo "  HyperOS $(adb shell getprop ro.build.version.incremental | tr -d '\r')" > "$OUT/SOURCE.txt"
chmod -R u+w "$OUT"
echo "pull-phone.sh: $OUT ($(du -sh "$OUT" | cut -f1)). Next: python3 tools/ios-hyper/phone/arrange-phone-files.py $OUT ARRANGED"
