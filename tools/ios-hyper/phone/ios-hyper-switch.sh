#!/system/bin/sh
# ios-hyper-switch.sh (2026-12-12) -- run as root on HyperOS: make slot b (the iOS boot menu) active, then restart.
#   sh ios-hyper-switch.sh          switch and restart now
#   sh ios-hyper-switch.sh --no-reboot   switch only (the next restart shows the menu)
# Through Android's boot control service (setActiveBootSlot, as a system update switches slots). In the menu, Volume Up
# makes the bootloader return to slot a (HyperOS) by itself.
set -e
S=android.hardware.boot.IBootControl/default
die() { echo "ios-hyper-switch: STOP: $*"; exit 1; }
[ "$(id -u)" = 0 ] || die "not root"
head -c 8 /dev/block/by-name/boot_b | grep -q ANDROID! || die "boot_b holds no boot image (run ios-hyper-setup.sh first)"
service call $S 9 i32 1 > /dev/null
ACTIVE=$(service call $S 1 | sed -n 's/.*00000000 \(0000000[01]\).*/\1/p')
[ "$ACTIVE" = "00000001" ] || die "slot b did not become active (getActiveBootSlot: $ACTIVE)"
echo "ios-hyper-switch: slot b active"
[ "$1" = "--no-reboot" ] && exit 0
sync
reboot
