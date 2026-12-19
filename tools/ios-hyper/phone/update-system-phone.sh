#!/system/bin/sh
# tools/ios-hyper/phone/update-system-phone.sh PLAN verify|write|check: the phone's half of update-system.py, which
# makes PLAN, pushes both and runs this as root in HyperOS. Not to be run by hand.
#
#   verify  the plan checked against the phone as it is now; writes nothing (update-system.py's dry run)
#   write   the same checks, then the image's blocks where the plan puts them, read back and compared; the first
#           blocks of iOS's data hashed before and after (they must not change)
#   check   read only: whether the DSU's system part holds the plan's image now (update-system.py --compare)
#
# (2026-12-14) The plan says where Android's description of the DSU is (and its sha256: unchanged since update-system.py
# read it), the userdata partition, where iOS's data begins, the image, the DSU's extents in their order (userdata
# block, count), and the pieces to write ("write DSU-BLOCK USERDATA-BLOCK COUNT"). This does its own arithmetic on
# them before anything is written: the pieces one after another from DSU block 0 to the image's end, which is not
# past the data's beginning; each piece inside one extent and at the block that extent puts that part of the DSU on;
# every extent inside userdata, and no two sharing a block. So no piece can reach a block of iOS's data, nor any
# block of userdata that is not the DSU's. Anything else: it stops before writing.
#
# Every number here is a count of 4096-byte blocks, never of bytes: Android's shell (mksh) counts in 32 bits, and a
# byte offset into a DSU of 256 GB is far past that. A number in the plan of more than nine digits is refused.
#
# The writes go to the userdata partition itself, beneath /data's encryption, where gsid wrote the image and where the
# loader reads it: dd with conv=notrunc (a dd onto a file without it cuts the file short there).
set -u
PLAN=${1:-}
MODE=${2:-}
R=${IOS_HYPER_PHONE_ROOT:-}     # (the host tests only: the phone's paths under a directory of theirs; empty on a phone)
DIR=$(dirname "$PLAN")
STARTED=0

say() { echo "update-system: $*"; }
stop() {
	echo "update-system: STOP: $*"
	if [ "$STARTED" = 1 ]; then
		echo "update-system: STOP: the system part is half written: iOS does not start until an update goes in."
		echo "update-system: STOP: iOS's data was not touched: run update-system.py --write again."
	else
		echo "update-system: STOP: nothing was written."
	fi
	exit 1
}
# a count of blocks: digits, no leading zero (a shell may read one as octal), at most nine of them
num() {
	case $1 in '' | *[!0-9]* | 0?*) return 1 ;; esac
	[ ${#1} -le 9 ]
}
# word N of the plan's line KEY (there is one of each: looked at first)
field() {
	sed -n "s/^$1 //p" "$PLAN" | cut -d' ' -f"$2"
}

case $MODE in verify | write | check) ;; *) stop "usage: update-system-phone.sh PLAN verify|write|check" ;; esac
[ -f "$PLAN" ] || stop "no plan $PLAN"
[ "$(sed -n 1p "$PLAN")" = "ioshyper-update-plan 1" ] && [ "$(sed -n '$p' "$PLAN")" = end ] || stop "the plan is not whole"
[ $((999999999 + 999999999)) = 1999999998 ] || stop "this shell cannot count to 2 x 10^9"
if [ "$MODE" = write ]; then
	echo $$ > "$DIR/running" || stop "cannot write in $DIR"
	trap 'rm -f "$DIR/running"' EXIT
	# (a cable pulled, or update-system.py stopped: this goes on; it is the half-written system part that would hurt)
	trap '' HUP INT PIPE
	say "writer $$ started"
fi

for key in metadata device system-end image first guard-sum; do
	[ "$(grep -c "^$key " "$PLAN")" = 1 ] || stop "the plan has not one line $key"
done
META=$(field metadata 1) META_SUM=$(field metadata 2)
DEV=$(field device 1) DEV_BLOCKS=$(field device 2) DEV_BYTES=$(field device 3)
SYSTEM_END=$(field system-end 1)
IMG=$(field image 1) IMG_BLOCKS=$(field image 2) IMG_SUM=$(field image 3)
FIRST_SUM=$(field first 1)
GUARD_SUM=$(field guard-sum 1)
for n in "$DEV_BLOCKS" "$SYSTEM_END" "$IMG_BLOCKS"; do
	num "$n" || stop "the plan's number '$n' is not a count of blocks"
done
[ "$IMG_BLOCKS" -gt 0 ] && [ "$IMG_BLOCKS" -le "$SYSTEM_END" ] || stop "an image of $IMG_BLOCKS blocks reaches iOS's data at block $SYSTEM_END"

# Android's description of the DSU, and the partition
[ "$(sha256sum < "$R$META" 2> /dev/null | cut -c1-64)" = "$META_SUM" ] || stop "$META is not what update-system.py read: run it again"
[ "$(readlink -f "$R/dev/block/by-name/userdata")" = "$R$DEV" ] || stop "$DEV is not the userdata partition"
if [ -z "$R" ]; then
	[ -b "$DEV" ] || stop "$DEV is not a block device"
else
	[ -f "$R$DEV" ] || stop "no $R$DEV"
fi
[ "$(blockdev --getsize64 "$R$DEV")" = "$DEV_BYTES" ] || stop "$DEV is not $DEV_BYTES bytes"
# (not for check) that userdata can be opened for writing at all: a dd of nothing opens it and writes not a byte. Refused
# by the kernel or SELinux, it is said here, before the first piece, not half way through the image.
if [ "$MODE" != check ]; then
	dd if=/dev/null of="$R$DEV" bs=4096 count=0 conv=notrunc 2> /dev/null ||
		stop "$DEV cannot be opened for writing (the kernel or SELinux refuses it)"
fi

# the extents: inside userdata, more of them than the system part, no two sharing a block
grep '^extent ' "$PLAN" > "$DIR/extents" || stop "the plan has no extents"
total=0
while read -r kw dev n; do
	[ "$kw" = extent ] && num "$dev" && num "$n" && [ "$n" -gt 0 ] || stop "extent '$dev $n' is not two counts of blocks"
	[ $((dev + n)) -le "$DEV_BLOCKS" ] || stop "extent at $dev ($n blocks) ends past userdata's end"
	total=$((total + n))
	[ "$total" -lt 1000000000 ] || stop "the extents add up to more than userdata"
done < "$DIR/extents"
[ "$total" -gt "$SYSTEM_END" ] || stop "the DSU ($total blocks) has no data part after block $SYSTEM_END"
end=0
sort -n -k2 "$DIR/extents" > "$DIR/extents.sorted"
while read -r kw dev n; do
	[ "$kw" = extent ] && [ "$dev" -ge "$end" ] || stop "two extents share userdata block $dev"
	end=$((dev + n))
done < "$DIR/extents.sorted"

# check_pieces KIND FIRST: the plan's KIND lines (DSU block, userdata block, count) cover the DSU's blocks from FIRST on,
# one after another, each inside one extent and at the userdata block the extents put that DSU block on; END = where
# they stop
check_pieces() {
	grep "^$1 " "$PLAN" > "$DIR/$1" || stop "the plan has no $1 lines"
	at=0 ext_dev=0 ext_n=0 want=$2
	exec 3< "$DIR/extents"
	while read -r kw img dev n; do
		[ "$kw" = "$1" ] && num "$img" && num "$dev" && num "$n" && [ "$n" -gt 0 ] ||
			stop "piece '$img $dev $n' is not three counts of blocks"
		[ "$img" = "$want" ] || stop "the $1 pieces do not follow one another at DSU block $want"
		while [ "$img" -ge $((at + ext_n)) ]; do
			at=$((at + ext_n))
			read -r kw ext_dev ext_n <&3 || stop "the $1 piece at DSU block $img lies past the DSU's end"
		done
		[ $((img + n)) -le $((at + ext_n)) ] || stop "the $1 piece at DSU block $img crosses the end of its extent"
		[ "$dev" = $((ext_dev + img - at)) ] || stop "the $1 piece at DSU block $img is not where the extents put it"
		want=$((img + n))
	done < "$DIR/$1"
	exec 3<&-
	END=$want
}
check_pieces write 0
[ "$END" = "$IMG_BLOCKS" ] || stop "the pieces end at DSU block $END, the image at $IMG_BLOCKS"
check_pieces guard "$SYSTEM_END"
[ "$END" -le "$total" ] || stop "the guard lies past the DSU's end"

# sha256 of the userdata blocks the plan's KIND lines name, in their order (a block that cannot be read: another sum)
sum_pieces() {
	while read -r kw img dev n; do
		[ "$kw" = "$1" ] && dd if="$R$DEV" bs=4096 skip="$dev" count="$n" 2> /dev/null || echo "unreadable at $img"
	done < "$DIR/$1" | sha256sum | cut -c1-64
}
read -r kw first n < "$DIR/extents"
[ "$kw" = extent ] && [ "$n" -gt 0 ] || stop "the plan's first extent is not one"
if [ "$MODE" != check ]; then
	[ "$(dd if="$R$DEV" bs=4096 skip="$first" count=1 2> /dev/null | sha256sum | cut -c1-64)" = "$FIRST_SUM" ] ||
		stop "the DSU's first block is not what update-system.py read: run it again"
fi
[ "$(sum_pieces guard)" = "$GUARD_SUM" ] || stop "iOS's first data blocks are not what update-system.py read: run it again"
say "the plan holds: $(grep -c '^write ' "$PLAN") pieces of the image in $(grep -c '^extent ' "$PLAN") extents, none past DSU block $IMG_BLOCKS"

if [ "$MODE" = verify ]; then
	say VERIFIED
	exit 0
fi
if [ "$MODE" = check ]; then
	if [ "$(sum_pieces write)" = "$IMG_SUM" ]; then
		say SAME
	else
		say DIFFERENT
	fi
	exit 0
fi

# write
[ "$(blockdev --getro "$R$DEV")" = 0 ] || stop "$DEV is read only"
say "checking the copy of the image on the phone"
[ "$(sha256sum < "$R$IMG" 2> /dev/null | cut -c1-64)" = "$IMG_SUM" ] || stop "the copy of the image on the phone is not the image"
say "writing $IMG_BLOCKS blocks"
STARTED=1
written=0 step=$((IMG_BLOCKS / 10 + 1)) next=$((IMG_BLOCKS / 10 + 1))
while read -r kw img dev n; do
	dd if="$R$IMG" of="$R$DEV" bs=4096 skip="$img" seek="$dev" count="$n" conv=notrunc,fsync 2> /dev/null ||
		stop "writing DSU blocks $img to $((img + n - 1)) (userdata block $dev) failed"
	written=$((written + n))
	if [ "$written" -ge "$next" ]; then
		say "written $((written / (IMG_BLOCKS / 100 + 1)))%"
		next=$((next + step))
	fi
done < "$DIR/write"
# (read back from the storage, not from what the kernel still holds of the writes)
sync
blockdev --flushbufs "$R$DEV" 2> /dev/null
{ echo 3 > "$R/proc/sys/vm/drop_caches"; } 2> /dev/null
say "reading it back"
[ "$(sum_pieces write)" = "$IMG_SUM" ] || stop "the system part does not read back as the image"
if [ "$(sum_pieces guard)" != "$GUARD_SUM" ]; then
	say "STOP: iOS's first data blocks CHANGED while writing: do not start iOS, report this"
	exit 1
fi
say OK
exit 0
