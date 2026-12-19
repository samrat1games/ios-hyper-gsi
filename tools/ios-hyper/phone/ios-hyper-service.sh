#!/system/bin/sh
# ios-hyper-service.sh (2026-12-12) -- installed by ios-hyper-setup.sh as /data/adb/service.d/ios-hyper.sh (KernelSU runs
# it at every HyperOS start). Once HyperOS has fully started (and marked its slot successful), it makes slot b -- the
# ios-hyper boot menu -- active again, so the next power-on shows the menu. Picking HyperOS in the menu made boot_b
# unbootable for that one start. Nothing is done if boot_b holds no boot image or the file
# /data/adb/ios-hyper.off exists (plain HyperOS starts until it is removed).
S=android.hardware.boot.IBootControl/default
LOG=/data/adb/ios-hyper.log
(
	until [ "$(getprop sys.boot_completed)" = 1 ]; do sleep 5; done
	sleep 30
	[ -e /data/adb/ios-hyper.off ] && exit 0
	head -c 8 /dev/block/by-name/boot_b 2>/dev/null | grep -q ANDROID! || exit 0
	service call $S 9 i32 1 > /dev/null
	echo "$(date) active slot set to b: $(service call $S 1)" > $LOG
) &
