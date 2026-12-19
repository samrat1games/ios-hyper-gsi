#!/system/bin/sh
# restart-to-ios.sh (ios-hyper, 2026-12-12): restart from HyperOS straight into iOS, without the boot menu.
#
# Writes a one-time wish into the menu's partition boot_b at 95 MiB ("IOSHNEXTios" in a 4 KB block; boot_b's AVB hash
# covers only its first ~3 MB). The menu reads it, ERASES it, then starts iOS; a later restart shows the menu again.
# Then slot b is made active (as the ios-hyper service does) and the phone restarts. Root (KernelSU) needed.
# Installed as /data/adb/ios-hyper/restart-to-ios.sh by ios-hyper-setup.sh.

LOG=/data/adb/ios-hyper.log
say() { echo "$(date) restart-to-ios: $*" >> $LOG; echo "$*"; }

[ "$(id -u)" = 0 ] || { echo "needs root"; exit 1; }
DEV=/dev/block/by-name/boot_b
[ -e $DEV ] || { say "no boot_b"; exit 1; }

# the boot_b image must be ours (the IOSHBOOT bundle at 8 MiB), else there is no menu to read the wish
MAGIC=$(dd if=$DEV bs=1M skip=8 count=1 2>/dev/null | head -c 8)
[ "$MAGIC" = IOSHBOOT ] || { say "boot_b holds no ios-hyper image: not restarting"; exit 1; }

TMP=/data/local/tmp/ios-hyper-next.bin
dd if=/dev/zero of=$TMP bs=4096 count=1 2>/dev/null
printf 'IOSHNEXTios' | dd of=$TMP conv=notrunc 2>/dev/null
dd if=$TMP of=$DEV bs=4096 seek=$((95 * 256)) count=1 conv=fsync 2>/dev/null
sync
BACK=$(dd if=$DEV bs=4096 skip=$((95 * 256)) count=1 2>/dev/null | head -c 11)
rm -f $TMP
[ "$BACK" = IOSHNEXTios ] || { say "the wish did not read back: not restarting"; exit 1; }

R=$(service call android.hardware.boot.IBootControl/default 9 i32 1 2>&1)
case "$R" in
	*"00000000 00000001"*|*"00000000 00000000"*) ;;
	*) say "slot b could not be made active ($R): not restarting"; exit 1 ;;
esac
say "iOS next (wish written, slot b active): restarting"
sync
svc power reboot 2>/dev/null || reboot
