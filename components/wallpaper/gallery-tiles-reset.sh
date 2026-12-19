#!/var/jb/bin/sh
# (popsicle, iOS 27, 2026-11-28 ~18:55) The gallery's tiles ("Add New Wallpaper") are snapshot bundles PosterBoard keeps per
# gallery poster in /private/var (persists, var_flash=ufs):
#   PRBPosterExtensionDataStore/<v>/Extensions/<ext>/descriptors|staticdescriptors/<id>/versions/<n>/scratch/SnapshotCache.cachedb
# Ours were made in run 2 (11-28 16:17, the extensions had no Metal device: no composite picture -> empty tiles) and run 3
# (16:42, AegirPoster: nearly black -> only the planets' rim). They stay "valid", so PosterBoard never asks the extensions
# again (boot-r9 run 7: kick 55 -> recv 55, enq 0; run 8 bundle check: poll-wp27-j.txt). So once per VERSION below every such
# cache is MOVED ASIDE (never deleted: <cache>.before-<VERSION>) and PosterBoard is stopped; it captures new tiles on demand.
# The owner's own posters (configurations/) are not touched. Bump VERSION to do it again.
# Run from rc.jobs as root, like wallpaper-reset.sh. Lines on the console: "gallery-tiles-reset: ...".
export PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin
VERSION=1128c
STAMP=/private/var/db/hakios-gallery-tiles.stamp
[ "$(cut -d' ' -f1 "$STAMP" 2>/dev/null)" = "$VERSION" ] && exit 0
moved=0 failed=0
for base in /private/var/mobile/Library/Application\ Support/PRBPosterExtensionDataStore \
            /private/var/mobile/Containers/Data/Application/*/Library/Application\ Support/PRBPosterExtensionDataStore; do
	[ -d "$base" ] || continue
	for d in "$base"/*/Extensions/*/descriptors/*/versions/*/scratch/SnapshotCache.cachedb \
	         "$base"/*/Extensions/*/staticdescriptors/*/versions/*/scratch/SnapshotCache.cachedb; do
		[ -d "$d" ] || continue
		if mv "$d" "$d.before-$VERSION"; then
			moved=$((moved + 1))
		else
			failed=$((failed + 1))
			echo "gallery-tiles-reset: could NOT move $d" > /dev/console
		fi
	done
done
echo "gallery-tiles-reset: $moved gallery tile caches moved aside (.before-$VERSION), $failed failed" > /dev/console
echo "$VERSION $(date +%Y-%m-%dT%H:%M:%S) moved=$moved failed=$failed" > "$STAMP"
if [ $moved -gt 0 ]; then
	killall -9 PosterBoard 2>/dev/null && echo "gallery-tiles-reset: PosterBoard stopped (makes new tiles on demand)" > /dev/console
fi
exit 0
