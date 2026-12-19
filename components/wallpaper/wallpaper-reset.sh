#!/var/jb/bin/sh
# (popsicle, iOS 27) PosterBoard keeps the posters it made in its data store, in /private/var, which persists on the flash
# (var_flash=ufs): a new default wallpaper (DefaultWallpapers~iphone.plist, written by tools/wallpaper27.py) is only used
# when PosterBoard makes a NEW store. So once per picture (picture.sha1 in the collection vs. the stamp below) the store
# is moved aside (never deleted: <store>.before-<sha1>), PosterBoard is stopped and SpringBoard restarted; PosterBoard
# then builds a new store whose lock+home poster is the default: CollectionsPoster with our "Personal" wallpaper.
# Run from rc.jobs as root, like tweaks-install.sh:  /var/jb/bin/sh /hakios/bin/wallpaper-reset.sh &
# Lines on the console: "wallpaper-reset: ...".
export PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin
MARK=/Library/Wallpaper/Collections/Personal.wallpaperCollection/picture.sha1
STAMP=/private/var/db/hakios-wallpaper.sha1
[ -f "$MARK" ] || exit 0
want=$(cut -d' ' -f1 "$MARK")
[ "$(cut -d' ' -f1 "$STAMP" 2>/dev/null)" = "$want" ] && exit 0
# the store: <PosterBoard's data container>/Library/Application Support/PRBPosterExtensionDataStore (base from
# PRSBehaviorAggregator; pbf_dataStoreVersionContainingURLForBaseURL: appends PRBPosterExtensionDataStore, then
# <version>/Extensions/<extension>/...); a home-relative one too, in case containers are not in use here
moved=0
for d in /private/var/mobile/Containers/Data/Application/*/Library/Application\ Support/PRBPosterExtensionDataStore \
         /private/var/mobile/Library/Application\ Support/PRBPosterExtensionDataStore; do
	[ -d "$d" ] || continue
	killall -9 PosterBoard 2>/dev/null
	if mv "$d" "$d.before-$want"; then
		echo "wallpaper-reset: poster store moved aside: $d.before-$want" > /dev/console
		moved=1
	else
		echo "wallpaper-reset: could NOT move $d" > /dev/console
		exit 1
	fi
done
echo "$want $(date +%Y-%m-%dT%H:%M:%S)" > "$STAMP"
if [ $moved = 1 ]; then
	killall -9 PosterBoard 2>/dev/null
	# SpringBoard asks PosterBoard for the (new) active poster as it starts
	killall -9 SpringBoard 2>/dev/null && echo "wallpaper-reset: SpringBoard restarted for the new wallpaper" > /dev/console
else
	echo "wallpaper-reset: no poster store yet: PosterBoard makes one with the new default" > /dev/console
fi
