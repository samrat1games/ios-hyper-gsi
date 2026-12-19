#!/var/jb/bin/sh
# (popsicle, iOS 27, 2026-11-28 ~20:45, DIAGNOSTIC -- take out of root26-darwin.sh when done) Spotify and Stremio die at launch
# with exit reason namespace 6 (dyld) code 1 ("library not loaded": missing OR refused -- wrong architecture, signature,
# platform...), and an app's stderr is /dev/null, so dyld's own sentence is never seen. 60 s after boot this starts each such
# app's executable once, as root, with stdout/stderr on the console and a scratch home, and kills it after 4 s: dyld fails
# before any of the app's code runs, so its "dyld[PID]: Library not loaded: ... Reason: tried: ..." lines reach the log.
# Lines: "app-dyld-probe: ...". X (Twitter.app) too: its death was RunningBoard's (namespace 23), this shows whether dyld
# is happy with it.
export PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin
sleep 60
H=/private/var/tmp/app-dyld-probe-home
mkdir -p "$H/Library/Preferences" "$H/tmp"
for app in Spotify Stremio Twitter; do
	found=0
	for exe in /private/var/containers/Bundle/Application/*/$app.app/$app; do
		[ -f "$exe" ] || continue
		found=1
		echo "app-dyld-probe: starting $exe" > /dev/console
		HOME="$H" CFFIXED_USER_HOME="$H" TMPDIR="$H/tmp" "$exe" > /dev/console 2>&1 &
		pid=$!
		sleep 4
		if kill -0 $pid 2>/dev/null; then
			echo "app-dyld-probe: $app still running after 4 s (dyld was happy): killed" > /dev/console
			kill -9 $pid 2>/dev/null
		else
			wait $pid
			echo "app-dyld-probe: $app ended by itself, status $?" > /dev/console
		fi
	done
	[ $found = 1 ] || echo "app-dyld-probe: $app is not installed" > /dev/console
done
exit 0
