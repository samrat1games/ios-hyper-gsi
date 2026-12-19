#!/var/jb/bin/sh
# (popsicle, 2026-11-23) Our own tweaks (com.ioshyper.*, built for iOS 27 by ~/port/tweaks27: arm64e, pac-stripped, rootless)
# ride in the small image as /hakios/share/tweaks/*.deb. At every boot (rc.jobs line, root26-darwin.sh) each one whose
# version is not the one dpkg has installed is installed with dpkg into /var/jb -- which persists on the flash now
# (var_flash=ufs), so this does something only on the first boot of a new image. SpringBoard is restarted once afterwards
# if anything changed, so its tweaks are opened. Sileo sees them as installed packages (removable there).
# Lines on the console: "tweaks-install: ...".
export PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin
# the prefix is grafted by init; wait for dpkg to be there (30 s at most)
n=0
while [ ! -x /var/jb/usr/bin/dpkg ] && [ $n -lt 30 ]; do sleep 1; n=$((n + 1)); done
# (11-23) the bootstrap's virtual packages (firmware, cy+cpu..., cy+model...) that many packages Pre-Depend on ("firmware
# (>= 8.0)": Shuffle, libcspreferences) are made by this program; prep.sh runs it, the default boot does not
[ -x /var/jb/usr/libexec/firmware ] && /var/jb/usr/libexec/firmware > /dev/null 2>&1
changed=0
# (11-24) our tweaks that are built into the system now (the user: "whenever something is complete, we build it into the
# system"): /hakios/share/tweaks/built-in names their packages, one a line; one still installed is removed with dpkg
if [ -f /hakios/share/tweaks/built-in ]; then
	while read -r pkg; do
		[ -n "$pkg" ] || continue
		case "$(dpkg-query -W -f='${Status}' "$pkg" 2>/dev/null)" in
		"install ok installed")
			if dpkg -r "$pkg" > /dev/null 2>&1; then
				echo "tweaks-install: $pkg removed: it is built into the system now" > /dev/console
				changed=1
			else
				echo "tweaks-install: $pkg could NOT be removed: $(dpkg -r "$pkg" 2>&1 | tail -2 | tr '\n' ' ')" > /dev/console
			fi
			;;
		esac
	done < /hakios/share/tweaks/built-in
fi
# (12-11, owner: "remove speedster and panoramic view, make sure they're not on the phone anymore": PanoramicView made
# SpringBoard recurse forever when apps are closed in the app switcher -- the respring -- and Speedster made the Dynamic
# Island bounce at every lock screen) /hakios/share/tweaks/removed names tweak dylibs, one a line (as in TweakInject): the
# package that owns each is purged with dpkg, then any file of that name left in TweakInject is deleted. Every boot: a
# re-install is taken out again. (libhakios-tweaks never opens these names either.)
if [ -f /hakios/share/tweaks/removed ]; then
	while read -r dylib; do
		[ -n "$dylib" ] || continue
		for dir in /var/jb/usr/lib/TweakInject /var/jb/Library/MobileSubstrate/DynamicLibraries; do
			f="$dir/$dylib.dylib"
			pkgs=$(dpkg -S "$f" 2>/dev/null | sed -n 's/^\([^:]*\): .*/\1/p' | tr ',' '\n' | sed 's/^ *//' | sort -u)
			for pkg in $pkgs; do
				if dpkg -P --force-depends "$pkg" > /dev/null 2>&1; then
					echo "tweaks-install: $pkg removed (owns $dylib.dylib: removed by the owner's wish)" > /dev/console
					changed=1
				else
					echo "tweaks-install: $pkg (owns $dylib.dylib) could NOT be removed: $(dpkg -P --force-depends "$pkg" 2>&1 | tail -2 | tr '\n' ' ')" > /dev/console
				fi
			done
			for left in "$f" "$dir/$dylib.plist"; do
				if [ -e "$left" ]; then
					rm -f "$left" && echo "tweaks-install: $left deleted (left by its package)" > /dev/console
					changed=1
				fi
			done
		done
	done < /hakios/share/tweaks/removed
fi
for deb in /hakios/share/tweaks/*.deb; do
	[ -f "$deb" ] || continue
	pkg=$(dpkg-deb -f "$deb" Package)
	ver=$(dpkg-deb -f "$deb" Version)
	have=$(dpkg-query -W -f='${Status} ${Version}' "$pkg" 2>/dev/null)
	case "$have" in
	"install ok installed $ver") continue ;;
	esac
	if dpkg -i "$deb" > /dev/null 2>&1; then
		echo "tweaks-install: $pkg $ver installed (was: ${have:-none})" > /dev/console
		changed=1
	else
		echo "tweaks-install: $pkg $ver FAILED: $(dpkg -i "$deb" 2>&1 | grep -v '^ */hakios/share' | tail -3 | tr '\n' ' ')" > /dev/console
	fi
done
# (11-23) the user's Sileo sources from iOS 16.5 (/hakios/share/tweaks/sileo.sources, deb822 blocks): each one whose URI is
# not in Sileo's list yet is appended; nothing there is changed or taken out
SRC=/var/jb/etc/apt/sources.list.d/sileo.sources
if [ -f /hakios/share/tweaks/sileo.sources ] && [ -d /var/jb/etc/apt/sources.list.d ]; then
	added=0
	block=""
	while IFS= read -r line || [ -n "$line" ]; do
		if [ -z "$line" ]; then
			if [ -n "$block" ]; then
				uri=$(printf '%s\n' "$block" | sed -n 's/^URIs: *//p')
				if [ -n "$uri" ] && ! grep -qF "$uri" "$SRC" 2>/dev/null; then
					[ -s "$SRC" ] && [ -n "$(tail -c 1 "$SRC")" ] && echo >> "$SRC"
					[ -s "$SRC" ] && echo >> "$SRC"
					printf '%s\n' "$block" >> "$SRC"
					added=$((added + 1))
				fi
			fi
			block=""
		else
			block="${block:+$block
}$line"
		fi
	done < /hakios/share/tweaks/sileo.sources
	[ $added -gt 0 ] && echo "tweaks-install: $added Sileo source(s) from iOS 16.5 added" > /dev/console
fi
# Shuffle (com.creaturecoding.shuffle, the "Tweaks" group of Settings): the user's settings from iOS 16.5 -- the group at the
# BOTTOM of Settings (kTopAlignGroup false, kShuffleGroupIndex 99) -- written once, only when there are none yet
SHUFFLE=/var/mobile/Library/Preferences/com.creaturecoding.shuffle.plist
if [ -d /var/jb/Library/PreferenceBundles/shuffle.bundle ] && [ ! -f "$SHUFFLE" ]; then
	cat > "$SHUFFLE" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>kTopAlignGroup</key>
	<false/>
	<key>kShuffleGroupIndex</key>
	<integer>99</integer>
</dict>
</plist>
PLIST
	chown 501:501 "$SHUFFLE"
	echo "tweaks-install: Shuffle settings written (Tweaks group at the bottom of Settings)" > /dev/console
fi
if [ $changed = 1 ]; then
	# SpringBoard opens its tweaks as it starts: once more, now that they are there (give it time to be up first)
	sleep 20
	# (a restart on purpose: the tweak loader's safe-mode mark goes first, or the next start opens no tweaks)
	rm -f /var/mobile/tmp/tweaks-starting
	killall -9 SpringBoard 2>/dev/null && echo "tweaks-install: SpringBoard restarted for the new tweaks" > /dev/console
fi
exit 0
