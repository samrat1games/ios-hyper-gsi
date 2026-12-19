#!/var/jb/bin/sh
# (popsicle, iOS 27, 2026-11-26) The IPAs a system image was built with (mkimage26.py SEED_IPAS=DIR: /hakios-seed/*.ipa)
# copied into Files' On My iPhone > Downloads (the File Provider Storage of the LocalStorage app group), where the Home
# Screen's Install IPA picker lists them. Each one only when Downloads has no file of that name: /private/var persists on the
# flash (var_flash=ufs), so this copies once and does nothing on later boots (or without /hakios-seed).
# Run from rc.jobs as root:  /var/jb/bin/sh /hakios/bin/seed-ipas.sh &      Lines on the console: "seed-ipas: ...".
# (2026-11-28, owner: "keep deleted IPAs deleted") each IPA is copied ONCE EVER: a marker per name in $DONE (persists with
# /private/var); one the owner deleted from Files stays deleted. The first run of this version marks every seed IPA as done
# without copying (all of them were copied on 11-26), so only IPAs added to a later image are copied, once each.
export PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin
SRC=/hakios-seed
DONE=/private/var/db/hakios-seed-copied
# (12-07) the root image's own test IPAs, when it has any (all182+; own markers: all181 marked them without copying)
if ls /hakios/share/seed/*.ipa > /dev/null 2>&1; then SRC=/hakios/share/seed; DONE=/private/var/db/hakios-seed-copied-root; mkdir -p $DONE; fi
ls "$SRC"/*.ipa > /dev/null 2>&1 || exit 0
if [ ! -d "$DONE" ]; then
	mkdir -p "$DONE"
	n=0
	for f in "$SRC"/*.ipa; do
		: > "$DONE/$(basename "$f")"
		n=$((n + 1))
	done
	echo "seed-ipas: first run of the copy-once version: $n seed IPA(s) marked as already copied (nothing copied)" > /dev/console
	exit 0
fi
AG=/private/var/mobile/Containers/Shared/AppGroup
DIR=
# (where On My iPhone was on 11-26, from installerd's log: used when grep is not there to find it)
KNOWN="$AG/EAE98FEA-A6DD-467C-B443-7C0FB2D03B42/File Provider Storage"
if ! command -v grep > /dev/null 2>&1; then
	[ -d "$KNOWN" ] && DIR="$KNOWN/Downloads"
fi
# the app group group.com.apple.FileProvider.LocalStorage (its container metadata names it); a minute at most for it to be made
n=0
while [ -z "$DIR" ] && [ $n -lt 60 ]; do
	for meta in "$AG"/*/.com.apple.mobile_container_manager.metadata.plist; do
		[ -f "$meta" ] || continue
		if grep -q "group.com.apple.FileProvider.LocalStorage" "$meta" 2>/dev/null; then
			DIR="$(dirname "$meta")/File Provider Storage/Downloads"
			break
		fi
	done
	[ -n "$DIR" ] || { sleep 1; n=$((n + 1)); }
done
if [ -z "$DIR" ]; then
	echo "seed-ipas: no On My iPhone storage (group.com.apple.FileProvider.LocalStorage) found: nothing copied" > /dev/console
	exit 0
fi
mkdir -p "$DIR" && chown 501:501 "$DIR"
copied=0
kept=0
for f in "$SRC"/*.ipa; do
	b=$(basename "$f")
	if [ -e "$DONE/$b" ] || [ -e "$DIR/$b" ]; then
		: > "$DONE/$b"
		kept=$((kept + 1))
		continue
	fi
	if cp "$f" "$DIR/.$b.part" && mv "$DIR/.$b.part" "$DIR/$b"; then
		chown 501:501 "$DIR/$b"
		chmod 644 "$DIR/$b"
		: > "$DONE/$b"
		copied=$((copied + 1))
	else
		rm -f "$DIR/.$b.part"
		echo "seed-ipas: could NOT copy $b" > /dev/console
	fi
done
echo "seed-ipas: $copied IPA(s) copied into On My iPhone > Downloads, $kept copied before (deleted ones stay deleted)" > /dev/console
