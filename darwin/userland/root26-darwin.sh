#!/bin/bash
# The small image (/hakios) for an iOS 26/27 boot towards SpringBoard, and the launchd jobs.
#
# The image is made here from the first generation's sources (darwin/userland/env.sh: US): its init and stage0,
# our arm64e libraries (inj26.sh, in $OBJ), the template of /private/var (darwin/tools/unpack.sh's var.skel)
# and the phone's own firmware (firmware/BOARD/fw/, never published). The jobs are made from iOS's own
# plists (US/mkjobs.py: the named jobs as they are, every other job with Mach services on demand only) into
# $IOS/jobs26, for the system image (LAUNCHDAEMONS=$IOS/jobs26 mkimage26.py): iOS 26's launchd takes a job
# for a system service only when its plist is on the system volume.
# Writes $IOS/root26-darwin.apfs, $IOS/jobs26, $OBJ/stage0 (the system image's /sbin/launchd) and $IOS/flashboot.apfs
# (the RAM part of a boot whose system image is on the flash).
# JOBS="label ..." replaces the named jobs; OSLOG as for mkjobs.py; RC_JOBS=FILE: what com.hakios.demo runs.
# SHARE=1: an image that is going to somebody else, without the Wi-Fi network and this machine's ssh keys.
# (pipefail: mkapfs.py's output goes through tail, which would otherwise hide a failed image)
set -eo pipefail
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
sed_inplace() {
	if [ "$(uname -s)" = Darwin ]; then sed -i '' "$@"; else sed -i "$@"; fi
}
T=$IOS/root26-darwin-tree
JOBS=${JOBS-"
	com.apple.notifyd com.apple.cfprefsd.xpc.daemon com.apple.cfprefsd.xpc.daemon.system com.apple.logd
	com.apple.syslogd com.apple.distnoted.xpc.daemon com.apple.diagnosticd com.apple.fseventsd
	com.apple.containermanagerd com.apple.containermanagerd.system com.apple.runningboardd
	com.apple.backboardd com.apple.mobile.usermanagerd com.apple.mobilegestalt.xpc com.apple.lsd
	com.apple.powerd com.apple.analyticsd com.apple.logd_helper
	com.apple.iconservices.iconservicesagent com.apple.pluginkit.pkd
	com.apple.SpringBoard
	com.apple.wifid
	com.apple.mobile.lockdown
"}
# (lockdownd, 11-26: Settings > General > About > Name saves through it -- Preferences' SetDeviceName, lockdown_set_value
# "DeviceName" -> SCPreferencesSetComputerName, SetHostName, SetLocalHostName. mkjobs.py's --rest never takes it: it has
# Sockets, no MachServices. Started at load and kept alive, with libhakios-name.dylib: below.)
# (wifid: iOS's Wi-Fi daemon, which Settings shows Wi-Fi through; the kernel answers its Apple80211 requests,
# bsd/dev/board/apple80211.c. Where there is no radio it starts, finds none and waits.)
[ -f "$OBJ/libhakios.dylib" ] || { echo "root26-darwin.sh: no libraries in $OBJ: darwin/userland/inj26.sh first" >&2; exit 1; }
[ -s "$IOS/var.skel" ] || { echo "root26-darwin.sh: no $IOS/var.skel: darwin/tools/unpack.sh makes it" >&2; exit 1; }

# --- our programs ------------------------------------------------------------------------------------
# process 1 and the job runner (init), and the system image's /sbin/launchd (stage0, which mounts this
# image on /hakios and starts init): static, without libc or dyld (libmini)
CC="xnu-clang -arch arm64 -Os -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -Wall -Wextra"
LD="-Wl,-e,_start -Wl,-pagezero_size,0x100000000"
$CC -I"$RN/../lib/libmini" -c "$RN/../lib/libmini/mini.c" -o "$OBJ/mini.o"
$CC -c "$RN/../lib/libmini/start.S" -o "$OBJ/start.o"
for prog in init stage0 child var_store; do
	$CC -I"$RN/../lib/libmini" $LD -o "$OBJ/$prog" "$RN/../init/$prog.c" "$OBJ/mini.o" "$OBJ/start.o"
done
# what the default job list asks the network (net_test waitaddr), as the libraries are: arm64e, pacstrip
$DYN -fobjc-arc -framework Foundation -framework SystemConfiguration -framework Network -o "$OBJ/net_test" "$US/src/net_test.m"
pac_strip "$OBJ/net_test"
# touches, buttons and notifications for job lists (RC_JOBS=...; usage in its source): a swipe up unlocks, as a finger does
$DYN -o "$OBJ/rwtouch" "$US/src/rwtouch.c"
pac_strip "$OBJ/rwtouch"
# the flashlight as an application reaches it, through AVFlashlight (rc.jobs.torch; darwin/userland/torch_test.c)
$DYN -framework CoreFoundation -lobjc -o "$OBJ/torch_test" "$RN/userland/torch_test.c"
pac_strip "$OBJ/torch_test"
# the microphone as an application records from it, through AVAudioRecorder (components/audio/record_test.c: SECONDS; no
# sound is played), with the entitlement TCC asks of a recorder
$DYN -framework CoreFoundation -framework Foundation -framework AVFAudio -lobjc -o "$OBJ/record_test" "$RN/../components/audio/record_test.c"
pac_strip "$OBJ/record_test"
"$LDID" -S"$RN/../components/audio/record_test.entitlements" "$OBJ/record_test"
# (popsicle) the Dynamic Island as on 16.5: subtype 2796 in MobileGestalt's cache (darwin/userland/mg_extra.c island-boot)
$DYN -framework CoreFoundation -lMobileGestalt -o "$OBJ/mg_extra" "$RN/userland/mg_extra.c"
pac_strip "$OBJ/mg_extra"
# (2026-12-17) the package manager's prefix as a jailbreak keeps it: the programs its tweaks name, for init's tweak line, and
# its packages' launch daemons (components/tweaks/jbsetup.c; the job list's "jbsetup boot" below)
$DYN -framework CoreFoundation -o "$OBJ/jbsetup" "$RN/../components/tweaks/jbsetup.c"
pac_strip "$OBJ/jbsetup"
"$LDID" -S"$RN/../components/tweaks/jbsetup.entitlements" "$OBJ/jbsetup"
# the IPA installer's root daemon (components/installer/installerd.m, built in 11-24 -- was Enable Installer's helper on
# 16.5): job com.ioshyper.installerd below; the Home Screen's "+" asks it through its socket (libhakios-installer)
$DYN -fobjc-arc -framework Foundation -lz -o "$OBJ/installerd" "$RN/../components/installer/installerd.m"
pac_strip "$OBJ/installerd"
"$LDID" -S"$RN/../components/installer/installerd.entitlements" "$OBJ/installerd"
# (popsicle) the rear screen's painter (components/rear/reard.m; kernel drivers/board/rear.c): job com.ioshyper.reard
$DYN -fobjc-arc -framework Foundation -framework UIKit -framework CoreGraphics -o "$OBJ/reard" "$RN/../components/rear/reard.m"
pac_strip "$OBJ/reard"
"$LDID" -S"$RN/../components/rear/reard.entitlements" "$OBJ/reard"
# (popsicle) iOS's position from the phone's GPS (components/location/locsim.m, was 16.5's src/locsim.m): the kernel's
# fixes (drivers/board/mpss.c "GNSS", kern.hakios.gnss_fix) fed to locationd's own simulation; job com.ioshyper.locsim
$DYN -fobjc-arc -framework Foundation -framework CoreLocation -o "$OBJ/locsim" "$RN/../components/location/locsim.m"
pac_strip "$OBJ/locsim"
"$LDID" -S"$RN/../components/location/locsim.entitlements" "$OBJ/locsim"
# Face ID's engine (components/faceid/faceunlockd.m, built in 11-26 -- was 16.5's Enable Face ID daemon): the front camera's
# face prints for SpringBoard and Settings (libhakios-faceid); job com.ioshyper.faceunlockd
$DYN -fobjc-arc -I"$US/src" -framework Foundation -framework CoreGraphics -framework CoreVideo -framework Vision -o "$OBJ/faceunlockd" "$RN/../components/faceid/faceunlockd.m"
pac_strip "$OBJ/faceunlockd"
"$LDID" -S"$RN/../components/faceid/faceunlockd.entitlements" "$OBJ/faceunlockd"
# (r9, 11-26) once: the iCloud Drive label caches on the kept /private/var (components/files/icloud_label.m; marker
# /private/var/hakios/icloud-label.done; the owner approved this one reset)
$DYN -fobjc-arc -framework Foundation -o "$OBJ/icloud_label" "$RN/../components/files/icloud_label.m"
pac_strip "$OBJ/icloud_label"
"$LDID" -S"$RN/../components/files/icloud_label.entitlements" "$OBJ/icloud_label"
# (popsicle) Bluetooth: BlueTool for a controller the kernel has brought up, and bluetoothd started once it is
# (components/bluetooth/bluetool.c; jobs com.apple.BlueTool and com.ioshyper.btkick below)
$DYN -framework CoreFoundation -framework IOKit -o "$OBJ/bluetool" "$RN/../components/bluetooth/bluetool.c"
pac_strip "$OBJ/bluetool"
"$LDID" -S"$RN/../components/bluetooth/bluetool.entitlements" "$OBJ/bluetool"
# ... and Control Center's Rear Display button (components/rear/rear_module.m), a module bundle
$DYN -fobjc-arc -bundle -framework UIKit -framework CoreGraphics -F"$SDK/System/Library/PrivateFrameworks" \
	-framework ControlCenterUIKit -o "$OBJ/RearDisplayModule" "$RN/../components/rear/rear_module.m"
pac_strip "$OBJ/RearDisplayModule"

# --- the tree ----------------------------------------------------------------------------------------
rm -rf "$T"
mkdir -p "$T/sbin" "$T/bin" "$T/etc" "$T/lib" "$T/share" "$T/LaunchDaemons"
cp "$OBJ/init" "$T/sbin/init"
cp "$OBJ/child" "$T/bin/child"           # (init execs it and collects its exit status: one of its checks)
# /private/var between boots (init/var_store.c): init unpacks the last one with boot-arg var_store=1, and the
# job list's first line saves it when the run ends (ufs_write=1 lets it write darwin past the system's volumes)
cp "$OBJ/var_store" "$T/bin/var_store"
cp "$OBJ/net_test" "$T/bin/net_test"
# EXTRA_BIN="FILE ...": more programs of ours for a job list (a probe), into /hakios/bin, through pacstrip as the others
for f in ${EXTRA_BIN:-}; do
	pac_strip "$f" "$T/bin/$(basename "$f")"
	chmod 755 "$T/bin/$(basename "$f")"
done
cp "$OBJ/rwtouch" "$T/bin/rwtouch"
cp "$OBJ/torch_test" "$T/bin/torch_test"
cp "$OBJ/record_test" "$T/bin/record_test"
cp "$OBJ/mg_extra" "$T/bin/mg_extra"
cp "$OBJ/jbsetup" "$T/bin/jbsetup"
cp "$OBJ/installerd" "$T/bin/installerd"
cp "$OBJ/reard" "$T/bin/reard"
cp "$OBJ/locsim" "$T/bin/locsim"
cp "$OBJ/faceunlockd" "$T/bin/faceunlockd"
cp "$OBJ/bluetool" "$T/bin/bluetool"
cp "$OBJ/icloud_label" "$T/bin/icloud_label"
mkdir -p "$T/lib/RearDisplayModule.bundle"
cp "$OBJ/RearDisplayModule" "$T/lib/RearDisplayModule.bundle/RearDisplayModule"
python3 -c "import plistlib,sys; plistlib.dump({'CFBundleIdentifier':'com.ioshyper.controlcenter.rear','CFBundleName':'RearDisplayModule','CFBundleDisplayName':'Rear Display','CFBundleExecutable':'RearDisplayModule','CFBundlePackageType':'BNDL','CFBundleInfoDictionaryVersion':'6.0','CFBundleShortVersionString':'1.0','CFBundleVersion':'1','CFBundleSupportedPlatforms':['iPhoneOS'],'MinimumOSVersion':'16.0','NSPrincipalClass':'HKRearModule','UIDeviceFamily':[1]}, open(sys.argv[1],'wb'), fmt=plistlib.FMT_BINARY)" "$T/lib/RearDisplayModule.bundle/Info.plist"
# the SSH server and its shell, when darwin/userland/ssh.sh has built them (rc.jobs.ssh starts the server); the keys of
# this machine's ../ssh/ with them, unless SHARE=1 (an image for somebody else: no host key of ours in it). dropbear
# refuses keys whose file or directory anyone but their owner may write: 600 and 700
for p in dropbear scp sh; do
	[ -f "$OBJ/$p" ] && cp "$OBJ/$p" "$T/bin/$p"
done
if [ -z "$SHARE" ] && [ -d "$OBJ/ssh-keys" ] && [ -f "$T/bin/dropbear" ]; then
	mkdir -p "$T/etc/ssh"
	cp "$OBJ/ssh-keys/authorized_keys" "$OBJ/ssh-keys/dropbear_ed25519_host_key" "$T/etc/ssh/"
	chmod 700 "$T/etc/ssh"
	chmod 600 "$T/etc/ssh/"*
	echo "  ssh: the server, its shell and this machine's keys"
fi
# Metal's compiled stages from an earlier boot (darwin/tools/metal-cache-pull.sh takes them off a running phone into
# $OBJ/metal-cache-seed): /private/var starts empty at every boot here, and without them every pipeline and every
# specialisation of CoreAnimation's uber shader is compiled again the first time a frame needs it, mid-gesture. The
# plug-in looks in /hakios/share/hakios-metal-cache after its own cache (HakiosMetalCA.m: HM_CACHE_SEED); a stage of
# another build of the compiler is never taken (its name has the build in it), only room.
SEED=${METAL_CACHE_SEED:-$OBJ/metal-cache-seed}
if [ -d "$SEED" ] && [ -n "$(ls "$SEED"/*.stage 2> /dev/null)" ]; then
	mkdir -p "$T/share/hakios-metal-cache"
	cp "$SEED"/*.stage "$T/share/hakios-metal-cache/"
	echo "  Metal: $(ls "$SEED"/*.stage | wc -l) compiled stages from an earlier boot ($(du -sh "$SEED" | cut -f1))"
fi
cp "$OBJ"/*.dylib "$T/lib/"
# (2026-11-28) the arm64 libraries for the owner's arm64 apps (darwin/userland/opengl27.sh: OpenGL ES + Mesa), kept out of $OBJ (inj26.sh
# pacstrips every $OBJ/*.dylib, arm64e only)
[ -d "$OBJ/arm64-apps" ] && cp "$OBJ"/arm64-apps/*.dylib "$T/lib/"
# (11-28) ldid for the installer (external/procursus/build.sh; installerd signs an IPA's Mach-Os: dyld refuses unsigned frameworks)
[ -f "$OBJ/arm64-bin/ldid" ] && mkdir -p "$T/bin" && cp "$OBJ/arm64-bin/ldid" "$T/bin/ldid" && chmod 755 "$T/bin/ldid"
# (the test tweak's filter beside it: a scenario copies both into /var/jb/usr/lib/TweakInject, components/tweaks/tweak_test.c)
cp "$RN/../components/tweaks/tweak_test.plist" "$T/lib/hakios-tweaktest.plist"
cp "$US/rc.launchd" "$T/etc/rc"
# (init reads it back and looks for "Darwin" at its start: one of its checks)
python3 -c "import plistlib, sys; m = plistlib.load(open(sys.argv[1], 'rb')); print('Darwin with iOS', m['ProductVersion'], m['ProductBuildVersion'], 'user space, HakiOS')" \
	"$IOS/BuildManifest.plist" > "$T/etc/motd"
# 300000 bytes, byte i = (i*31 + (i>>8)) & 0xff; init verifies it through read() and mmap()
python3 -c "import sys; sys.stdout.buffer.write(bytes((i*31 + (i>>8)) & 0xff for i in range(300000)))" > "$T/share/pattern.bin"
# the template of /private/var, which init makes at every boot; the time zone's links point at the data the
# system ships (the template's go in a circle until the time zone daemon has run), in this machine's zone
cp "$IOS/var.skel" "$T/etc/var.skel"
zone=$(timedatectl show -p Timezone --value 2> /dev/null || readlink /etc/localtime 2> /dev/null | sed 's#.*/zoneinfo/##' || true)
zone=${zone:-UTC}
sed_inplace -e 's|^l\t/usr/share/zoneinfo\t/private/var/db/timezone/zoneinfo$|l\t/usr/share/zoneinfo.default\t/private/var/db/timezone/zoneinfo|' \
	-e "s|^l\t/var/db/timezone/zoneinfo/[^\t]*\t/private/var/db/timezone/localtime\$|l\t/var/db/timezone/zoneinfo/$zone\t/private/var/db/timezone/localtime|" "$T/etc/var.skel"
# ... and our files there (US/var): those under mobile/ are the user mobile's. The setup assistant is marked
# done the way iOS 26's SetupAssistant and SpringBoard read it (with iOS 16.5's file unlocking started
# Setup.app, whose screen the software renderer cannot draw)
cp -r "$US/var" "$T/var"
python3 - "$T/var/mobile/Library/Preferences/com.apple.purplebuddy.plist" <<'PY'
import datetime, plistlib, sys
p = sys.argv[1]
d = plistlib.load(open(p, 'rb'))
d.update(SetupDone=True, SetupFinishedAllSteps=True, SetupVersion=99, ForceNoBuddy=True,
         SetupState='SetupUsingAssistant', SetupLastExit=datetime.datetime(2026, 10, 1))
plistlib.dump(d, open(p, 'wb'), fmt=plistlib.FMT_BINARY)
PY
printf 'd\t755\t0\t0\t/private/var/root/Library/Preferences/ByHost\nd\t755\t501\t501\t/private/var/mobile/Library/Preferences/ByHost\n' >> "$T/etc/var.skel"
(cd "$T/var" && find . -type f | sed 's|^\./||' | sort) | while read -r f; do
	case $f in mobile/*) owner=501 ;; *) owner=0 ;; esac
	printf 'f\t644\t%s\t%s\t/private/var/%s\t/var/%s\n' $owner $owner "$f" "$f"
done >> "$T/etc/var.skel"
printf 'd\t700\t501\t501\t/private/var/mobile/tmp\n' >> "$T/etc/var.skel"
# (2026-11-25) metal2vulkan's shader and pipeline cache (HakiosMetalCA.m: native_bridge_metal_open): the window server is the
# user mobile and cannot make a directory in /private/var/db, so the cache went to /private/var/tmp, which launchd's
# dirs_cleaner empties at every boot: 380 pipelines, 9 s of compiling on the window server's path, at every boot
printf 'd\t700\t501\t501\t/private/var/db/m2v\n' >> "$T/etc/var.skel"
# the libraries the kernel inserts (kern.exec_inject, set by init): LIBRARY NAME..., one line each; @apps is
# every application (below)
cat > "$T/etc/inject.conf" <<'CONF'
/hakios/lib/libhakios.dylib backboardd containermanagerd containermanagerd_system
/hakios/lib/libhakios-sb.dylib SpringBoard
/hakios/lib/libhakios-island.dylib SpringBoard
/hakios/lib/libhakios-cellular.dylib SpringBoard Preferences
/hakios/lib/libhakios-volume.dylib SpringBoard
/hakios/lib/libhakios-installer.dylib SpringBoard
/hakios/lib/libhakios-homescreen.dylib SpringBoard
/hakios/lib/libhakios-tweakprefs.dylib Preferences
/hakios/lib/libhakios-passcode.dylib SpringBoard Preferences
/hakios/lib/libhakios-faceid.dylib SpringBoard Preferences
/hakios/lib/libhakios-iconagent.dylib iconservicesagent Preferences
/hakios/lib/libhakios-statusbar.dylib @apps
/hakios/lib/libhakios-tweaks.dylib Sileo @apps /containers/Bundle/Application/ /var/jb/Applications/ /jb-rw/procursus/Applications/
/hakios/lib/libhakios-app.dylib Sileo
/hakios/lib/libhakios-sms.dylib imagent MessagesBlastDoorService UnknownSendersBlastDoorService MobileSMS
/hakios/lib/libhakios-bt.dylib bluetoothd audiomxd
/hakios/lib/libhakios-opengl.dylib GeometryJump minecraftpe jetpack SystemCheck
/hakios/lib/libhakios-followup.dylib SpringBoard Preferences appleaccountd accountsd akd
CONF
# (12-01) libhakios-followup: no "Update Apple Account Settings" follow-up (Settings' main list, its icon's badge), refused
# in the daemons that may post it, filtered in Settings, cleared by SpringBoard (components/apple-id/src/followup.m)
# (2026-11-28) libhakios-opengl (darwin/userland/opengl27.sh, arm64): OpenGL ES for the owner's games, named here as 16.5's Enable
# OpenGL named them in its Filter (@apps is the system's applications only)
# (11-23: Sileo named by itself: it lives in /jb, not among the system's applications that @apps is made from)
# (popsicle, 11-23) libhakios-tweaks in every application, not only Settings: tweaks for apps (Enable Status Bar's offsets in
# each app's own status bar), each still opened only where its Filter says, as on a jailbroken phone
# (2026-12-17) ... and in the applications that are not the system's, whatever their names: the words that begin with "/"
# are pieces of a path, for the kernel (kern.exec_inject, kernel/patches/0006): the App Store's and the IPAs' (their
# containers) and the prefix's (/var/jb/Applications, found by the kernel as /private/preboot/jb-rw/procursus/...), their
# extensions included. A word "!NAME" leaves that program out. An older kernel takes neither (no program has such a name).
# The daemons a tweak names are added at boot by init (init/init.c add_tweak_programs, from components/tweaks/jbsetup.c).
# (libhakios-tweaks: the package manager's tweaks, in Settings, where a tweak's own pane belongs; SpringBoard's
# library opens it by itself. libhakios-app: what killed Sileo, the prefix's application. As on 16.5.)
# INJECT_MORE="LIBRARY NAME ...": one more line of etc/inject.conf, as it is (a library of $OBJ under /hakios/lib, for a probe)
[ -z "${INJECT_MORE:-}" ] || echo "$INJECT_MORE" >> $T/etc/inject.conf
# LAYERS="NAME ...": these applications write down their layer tree on the notification com.hakios.layers
[ -z "${LAYERS:-}" ] || echo "/hakios/lib/libhakios-layers.dylib $LAYERS" >> $T/etc/inject.conf
# WAITSTACK_SB=1: libhakios.dylib in SpringBoard as well, for its thread sampler (boot-arg waitstack=sb, inject.c)
[ -z "${WAITSTACK_SB:-}" ] || echo "/hakios/lib/libhakios.dylib SpringBoard" >> "$T/etc/inject.conf"
# the phone's own firmware, where it was taken from that phone (firmware/BOARD/fw/: the GPU's, the Wi-Fi
# DSP's, the network to join), uncompressed in the image: the drivers read it where it lies in memory
PLAIN=()
if [ -n "$BOARD" ] && [ -d "$IOS_REPO/firmware/$BOARD/fw" ]; then
	cp -r "$IOS_REPO/firmware/$BOARD/fw" "$T/fw"
	# the network the radio is to join (its name, then its passphrase) is a secret, as userland/userland/build.sh
	# treats it: left out with SHARE=1, and otherwise readable by its owner alone
	rm -f "$T/fw/network"
	if [ -f "$IOS_REPO/firmware/$BOARD/fw/network" ]; then
		if [ -z "${SHARE:-}" ]; then
			install -m 0600 "$IOS_REPO/firmware/$BOARD/fw/network" "$T/fw/network"
		else
			echo "  SHARE=1: fw/network left out"
		fi
	fi
	PLAIN=(--plain fw)
	echo "  firmware of $BOARD: $(find "$T/fw" -type f | wc -l) files"
else
	echo "root26-darwin.sh: no phone's firmware in the image (board: ${BOARD:-none}; firmware/BOARD/fw/): no GPU, no Wi-Fi" >&2
fi
# the audio server's output device (inj26.sh): arm64e, in place of 16.5's arm64 one, which the audio server cannot load;
# the system image links /System/Library/Audio/Plug-Ins/HAL/HakiosAudio.driver to it (mkimage26.py)
mkdir -p "$T/lib/HakiosAudio.driver"
cp "$OBJ/HakiosAudio" "$T/lib/HakiosAudio.driver/HakiosAudio"
cp "$RN/../components/audio/audio_plugin.plist" "$T/lib/HakiosAudio.driver/Info.plist"
# the Metal plug-in (darwin/userland/metal.sh), when it has been built: Metal opens it with boot-arg metal=1 through the
# system image's /System/Library/Extensions/HakiosMetal.bundle (mkimage26.py)
if [ -f "$OBJ/HakiosMetal" ]; then
	mkdir -p "$T/lib/HakiosMetal.bundle"
	cp "$OBJ/HakiosMetal" "$T/lib/HakiosMetal.bundle/HakiosMetal"
	cp "$IOS_REPO/components/metal/plugin/plugin/HakiosMetal.plist" "$T/lib/HakiosMetal.bundle/Info.plist"
	echo "  the Metal plug-in: lib/HakiosMetal.bundle"
fi
# (2026-11-28) the owner's apps are arm64 (Geometry Dash), our plug-in and Turnip thin arm64e (arm64 code, arm64e header): both
# get an arm64 slice too (components/opengl/fat-arm64.py), so those apps can load them; arm64e processes keep theirs.
# FOR NOW TURNIP ONLY (the games' OpenGL: Mesa zink -> Turnip): with the plug-in fat too, kernel + image = 66.9 MB, over the
# loader's max-download-size 0x3f00000 (66060288); the plug-in's arm64 slice (Metal for arm64 apps) needs a smaller image first
# (ios-hyper) Turnip, the GPU's Vulkan driver (components/metal/tools: the Mesa build), when it has been built
[ -f "$OBJ/libvulkan_freedreno.dylib" ] && cp "$OBJ/libvulkan_freedreno.dylib" "$T/lib/libvulkan_freedreno.dylib" &&
	python3 "$RN/../components/opengl/fat-arm64.py" "$T/lib/libvulkan_freedreno.dylib"

# mkjobs.py looks for the cryptexes beside the root filesystem, as ios165/ has them
S=$IOS/jobsrc
rm -rf "$S"; mkdir -p "$S"
ln -s "$IOS/rootfs" "$S/rootfs"
ln -s "$IOS/cryptex/os" "$S/cryptex"
ln -s "$IOS/cryptex/app" "$S/cryptex-app"

J=$IOS/jobs26
rm -rf "$J"
mkdir -p "$J"
cp "$US/launchd/demo.plist" "$J/"
# iOS 26's launchd, on a normal boot, refuses to start a job whose program is not a platform binary
# ("unexpected exec of non-platform binary: /hakios/sbin/init"); the kernel's AMFI stand-in takes a
# signature marked ad hoc (CodeDirectory flag CS_ADHOC) for one. Our programs are either unsigned or
# signed by ldid -S, which leaves the flags 0: every Mach-O here is signed again with -Cadhoc, keeping the
# entitlements it has.
ENT=$(mktemp)
python3 - "$T" <<'PY' | while read -r f; do
import os, struct, sys
for d, _, names in os.walk(sys.argv[1]):
    for n in names:
        p = os.path.join(d, n)
        if os.path.islink(p) or not os.path.isfile(p):
            continue
        with open(p, 'rb') as f:
            h = f.read(4)
        if len(h) == 4 and struct.unpack('<I', h)[0] == 0xfeedfacf:
            print(p)
PY
	"$LDID" -e "$f" > "$ENT" 2>/dev/null || : > "$ENT"
	if [ -s "$ENT" ]; then "$LDID" -Cadhoc -S"$ENT" "$f"; else "$LDID" -Cadhoc -S "$f"; fi
	echo "  signed ad hoc: ${f#$T/}"
done
rm -f "$ENT"
# The audio server (audiomxd, Darwin 26's) with its output device above: volume, the slider in Control Center and the
# sound of a timer depend on it. bluetoothd stays enabled: without it audiomxd asks for com.apple.bluetooth.xpc
# thousands of times a second.
# (popsicle, GPS) locationd too: mkjobs.py's 16.5 list denies it, and without its job mkimage26.py leaves its 40 MB
# program out as well. On demand: locsim's first message (job com.ioshyper.locsim) starts it.
# shellcheck disable=SC2086  # (JOBS is a list of labels)
(cd "$US" && ALLOW="audio bluetooth locationd ${ALLOW:-}" ./mkjobs.py --rest "$S/rootfs" "$J" $JOBS)
# the IPA installer's root daemon (components/installer/installerd.m): serves the Home Screen's "Install IPA"
cat > "$J/com.ioshyper.installerd.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>com.ioshyper.installerd</string>
	<key>ProgramArguments</key>
	<array>
		<string>/hakios/bin/installerd</string>
		<string>serve</string>
	</array>
	<key>RunAtLoad</key>
	<true/>
	<key>KeepAlive</key>
	<true/>
	<key>UserName</key>
	<string>root</string>
	<key>ProcessType</key>
	<string>Interactive</string>
</dict>
</plist>
PLIST
echo "  job com.ioshyper.installerd"
# (popsicle) the rear screen's painter (components/rear/reard.m): music, timer, charging, clock on /dev/hakios-rear
cp "$RN/../components/rear/com.ioshyper.reard.plist" "$J/com.ioshyper.reard.plist"
echo "  job com.ioshyper.reard"
# (popsicle) the GPS's fixes to locationd (components/location/locsim.m): "locsim gps", nothing before the first fix
cp "$RN/../components/location/com.ioshyper.locsim.plist" "$J/com.ioshyper.locsim.plist"
echo "  job com.ioshyper.locsim"
# Face ID's engine (components/faceid/faceunlockd.m): SCAN / ENROLL for SpringBoard and Settings only, root, the front camera
cp "$RN/../components/faceid/com.ioshyper.faceunlockd.plist" "$J/com.ioshyper.faceunlockd.plist"
echo "  job com.ioshyper.faceunlockd"
# (popsicle) Bluetooth. com.apple.BlueTool runs ours: for a controller on a UART bluetoothd asks BlueTool to run the scripts
# "boot", "init" and "deepsleep" (read in 24A437's: 0x1004d32a4, 0x1004d4150, 0x1004d4218), and Apple's knows Apple's chips only.
# bluetoothd is kept alive as Apple's job says (mkjobs.py takes it out): it ends with status 0 where there is no Bluetooth,
# so that nothing is started over and over without the controller. com.ioshyper.btkick starts it once the controller is up.
[ -f "$J/com.apple.BlueTool.plist" ] || cp "$IOS/rootfs/System/Library/LaunchDaemons/com.apple.BlueTool.plist" "$J/"
cp "$RN/../components/bluetooth/com.ioshyper.btkick.plist" "$J/com.ioshyper.btkick.plist"
# (the native Metal probe, off without the boot arg metal8=: EXTRA_BIN=.../hakios-metal-gen8 puts its program in)
[ -n "${EXTRA_BIN:-}" ] && cp "$RN/../components/metal/plugin/com.ioshyper.metal8.plist" "$J/com.ioshyper.metal8.plist"
python3 - "$J" <<'PY'
import plistlib, sys
def edit(name, change):
    path = sys.argv[1] + '/' + name + '.plist'
    with open(path, 'rb') as f:
        job = plistlib.load(f)
    change(job)
    with open(path, 'wb') as f:
        plistlib.dump(job, f)
edit('com.apple.BlueTool', lambda job: job.update(ProgramArguments=['/hakios/bin/bluetool']))
edit('com.apple.bluetoothd', lambda job: job.update(KeepAlive={'SuccessfulExit': False}, ThrottleInterval=10))
# (11-26) configd kept alive as Apple's job says (mkjobs.py takes KeepAlive out): it has EnablePressuredExit, and jetsam's
# idle exit ended it at 03:55:52 with nobody to start it again -- the network's configuration (en1's DHCP, routes, DNS) went
# with it and mobile data stopped. With KeepAlive launchd starts it again at once (net_test cell then sets en1 up again).
edit('com.apple.configd', lambda job: job.update(KeepAlive=True))
print('  jobs com.apple.BlueTool (ours), com.apple.bluetoothd (kept alive), com.apple.configd (kept alive), com.ioshyper.btkick')
PY
# (11-26) lockdownd (/var/run/lockdown.sock: Settings saving the name; TCP 62078, which it closes to anybody not paired).
# r8 left it on demand (its sockets only): in round 8 launchd never started it -- Settings' connect() went through, to the
# socket launchd holds, and no lockdownd ever came behind it (no "exec: lockdownd" line in any logged window), so Settings
# waited for its answer for good. Now as Apple's job: RunAtLoad, and kept alive (KeepAlive; no EnablePressuredExit, so no
# jetsam idle exit with nobody to start it again; no _PanicOnCrash). No LaunchEvents (USB port states this phone has none
# of, application installs). At every start it sets the name again from configd's, or "iPhone" when configd gives none
# (24A437 0x100011d38): libhakios-name.dylib (components/name/inject_name.c) gives it the name kept in configd's preferences
# file then. Without that library there is no job: a start at the wrong moment would put "iPhone" over the owner's name.
if [ -f "$J/com.apple.mobile.lockdown.plist" ]; then
	if [ -f "$OBJ/libhakios-name.dylib" ]; then
		python3 - "$J/com.apple.mobile.lockdown.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], 'rb') as f:
    job = plistlib.load(f)
for key in ('LaunchEvents', 'EnablePressuredExit', '_PanicOnCrash'):
    job.pop(key, None)
job.update(RunAtLoad=True, KeepAlive=True)
with open(sys.argv[1], 'wb') as f:
    plistlib.dump(job, f, fmt=plistlib.FMT_BINARY)
print('  job com.apple.mobile.lockdown: at load and kept alive, with libhakios-name.dylib')
PY
		echo "/hakios/lib/libhakios-name.dylib lockdownd" >> "$T/etc/inject.conf"
	else
		rm -f "$J/com.apple.mobile.lockdown.plist"
		echo "root26-darwin.sh: no $OBJ/libhakios-name.dylib (darwin/userland/inj26.sh): no job com.apple.mobile.lockdown" >&2
	fi
fi
# Settings (executable Preferences, which loads AboutSettings.bundle) saves the name through lockdownd and waits for its
# answer on its main thread without a timeout: libhakios-name-settings.dylib (components/name/inject_name_settings.c, built
# by inj26.sh) waits 5 s at most. Only when it is there (an inserted library that is missing would stop Settings).
if [ -f "$OBJ/libhakios-name-settings.dylib" ]; then
	echo "/hakios/lib/libhakios-name-settings.dylib Preferences" >> "$T/etc/inject.conf"
else
	echo "root26-darwin.sh: no $OBJ/libhakios-name-settings.dylib (darwin/userland/inj26.sh): Settings may hang saving the name" >&2
fi
for job in "$J"/*audiomxd* "$J"/*bluetoothd*; do
	if [ -e "$job" ]; then echo "  job $(basename "$job")"; fi
done
# No EDR here: backboardd's job names com.apple.libEDR.Notification, whose server (EDRServerStartService)
# CoreBrightness starts, and CoreBrightness has no display to run here. launchd kept the port and queued
# every request: CoreAnimation in backboardd asks EDR at each display state change while holding the lock
# its display thread needs, and waited out libEDR's timeout, about 40 s: one frame in 40 s on Darwin 27.
# Without the name a lookup fails at once and libEDR answers that there is no EDR.
python3 - "$J/com.apple.backboardd.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], 'rb') as f:
    job = plistlib.load(f)
if job.get('MachServices', {}).pop('com.apple.libEDR.Notification', None) is not None:
    with open(sys.argv[1], 'wb') as f:
        plistlib.dump(job, f)
    print('  backboardd: no com.apple.libEDR.Notification')
PY
# Jobs that cost the phone more than they give it: ScreenTimeAgent (Screen Time) keeps a core busy all the
# time on Darwin 27 here (ustacks=top: ~90 % of a core, touched or not) while the window server draws in
# software. Without the job its Mach services are unknown and their clients fail at once.
# airplayd: the audio server starts it to look for AirPlay routes, and it dies at once (SIGSEGV), every 5 s.
# PerfPowerServices is refused by the kernel (its busy loop does not work here). Do not leave its
# Mach services advertised: PLClientLogger's synchronous permission request otherwise waits forever.
# (popsicle, 2026-11-25) Four that end by themselves at every start and are asked for again and again (16 starts each in
# 12 minutes, boot-b8-1602.log): fileindexerd ("Failed to init after preparing dependencies", ENODEV), SafariBookmarksSyncAgent
# (a nil path), safetyalertsd (a nil object), cryptexd (a trap; a job of other boot modes). What they serve never worked here.
for job in com.apple.ScreenTimeAgent com.apple.airplayd com.apple.PerfPowerServices \
    com.apple.fileindexerd com.apple.SafariBookmarksSyncAgent com.apple.safetyalertsd com.apple.security.cryptexd; do
	rm -f "$J/$job.plist" && echo "  no job $job"
done
# (ios-hyper-gsi) GSI_GAMEMODE=1: trim heavy background indexing/telemetry daemons and enable dynamic gamemoded
if [ -n "${GSI_GAMEMODE:-}" ]; then
	for job in com.apple.spaceattributiond com.apple.photoanalysisd com.apple.mediaanalysisd \
	    com.apple.assistantd com.apple.siriinferenced com.apple.suggestd \
	    com.apple.searchd com.apple.spotlightknowledged com.apple.duetexpertd \
	    com.apple.analyticsd com.apple.diagnosticd com.apple.symptomsd \
	    com.apple.CallHistorySyncHelper; do
		[ -f "$J/$job.plist" ] && rm -f "$J/$job.plist" && echo "  gamemode: disabled $job"
	done
	$DYN -o "$OBJ/gamemoded.raw" "$RN/../components/gamemode/gamemoded.c"
	pac_strip "$OBJ/gamemoded.raw" "$T/bin/gamemoded"
	rm -f "$OBJ/gamemoded.raw"
	$LDID -Cadhoc -S "$T/bin/gamemoded"
	cp "$RN/../components/gamemode/com.ioshyper.gamemoded.plist" "$J/com.ioshyper.gamemoded.plist"
	echo "  job com.ioshyper.gamemoded (dynamic Game Mode optimizer)"
fi
# The last migration: the first generation's var/ says 20F66 (16.5), so iOS 26 took itself for just updated
# and ran DataMigrator, a progress bar on the screen in place of the lock screen. It is this build's own.
#
# MIGRATION_FROM=BUILD writes that build instead, which makes the system think it has just been updated
# FROM it and run the migration once. That is not a cosmetic difference: the account types this phone has
# none of -- ZACCOUNTTYPE is empty on every boot, so no client is ever authorized for the iTunes type, so
# AMS has no account, so the App Store never leaves its first launch phase -- are made by accountsd's own
# ACDDatabaseInitializer, and nothing ever asks it for them here (measured: its
# updateDefaultContentIfNecessary: is never entered). A migration is what asks.
python3 - "$T/var/mobile/Library/Preferences/com.apple.migration.plist" "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" "${MIGRATION_FROM:-}" <<'PY'
import plistlib, sys
build = plistlib.load(open(sys.argv[2], 'rb'))['ProductBuildVersion']
last = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] else build
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'LastSystemVersion': last, 'DMLastMigrationResults': {'success': True, 'buildVersion': last}}, f,
                  fmt=plistlib.FMT_BINARY)
PY
# Messages' banners: IMDPersistence posts no notification for a message while it believes a migration is under way,
# which it decides by kIMDPersistenceLastBuild in com.apple.imdsmsrecordstore against this build. Messages' own
# migration plug-in writes it after an install or an update, and none runs here, so this image's build is written
# for it. The domain is read for the current host: mobile's Preferences, and ByHost under the empty host id Darwin 26
# gives (as com.apple.migration is in userland/userland/build.sh), both written. After the idea of the OnePlus Nord 2
# port's 0277y (frxncyyy/ios-denniz), which found the check on its phone; not yet seen on ours.
python3 - "$T/var/mobile/Library/Preferences" "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" <<'PY'
import os, plistlib, sys
build = plistlib.load(open(sys.argv[2], 'rb'))['ProductBuildVersion']
os.makedirs(os.path.join(sys.argv[1], 'ByHost'), exist_ok=True)
for name in ('com.apple.imdsmsrecordstore.plist', 'ByHost/com.apple.imdsmsrecordstore..plist'):
    with open(os.path.join(sys.argv[1], name), 'wb') as f:
        plistlib.dump({'kIMDPersistenceLastBuild': build}, f, fmt=plistlib.FMT_BINARY)
print('root26-darwin.sh: Messages told its last build is ' + build)
PY
# (the walk that fills var.skel was earlier in this script: listed by hand)
for name in com.apple.imdsmsrecordstore.plist ByHost/com.apple.imdsmsrecordstore..plist; do
	rel=mobile/Library/Preferences/$name
	printf 'f\t600\t501\t501\t/private/var/%s\t/var/%s\n' "$rel" "$rel"
done >> "$T/etc/var.skel"
# APPSTORED_NO_MIGRATION=1: appstored says "[Migrate] [Daemon] Migrations needed" at every launch and
# then "Attempting to load bag"; two of its own Swift jobs then deadlock on one of its own unfair locks
# (measured: two threads in __os_unfair_lock_lock_slow whose frames land inside appstored itself), and
# the App Store's requests to it are cancelled one after another. Its own binary holds the other
# branch -- "[Daemon] No migration required for build: %{public}@" -- and what it compares against is
# LastOSBuildVersion in its preferences. Writing this build there is what takes that branch.
if [ -n "${APPSTORED_NO_MIGRATION:-}" ]; then
	python3 - "$T/var/mobile/Library/Preferences/com.apple.appstored.plist" \
	    "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" <<'APPSTORED_PY'
import plistlib, sys
build = plistlib.load(open(sys.argv[2], 'rb'))['ProductBuildVersion']
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'LastOSBuildVersion': build}, f, fmt=plistlib.FMT_BINARY)
print('root26-darwin.sh: appstored is told it has already migrated for build ' + build)
APPSTORED_PY
	# the walk that fills var.skel happens earlier in this script, so this one is listed by hand
	printf 'f\t644\t501\t501\t/private/var/mobile/Library/Preferences/com.apple.appstored.plist\t/var/mobile/Library/Preferences/com.apple.appstored.plist\n' >> $T/etc/var.skel
fi

# The persona manifest. usermanagerd reads /private/var/keybags/persona.kb as it starts and aborts without
# it ("Daemon failed to load persona manifest."), and every daemon that asks it for the user's personas
# waits (runningboardd, so backboardd and SpringBoard). On an iPhone the file is left by the restore; this
# /private/var is new every boot. An empty manifest of the version Darwin 26 writes (1: a dictionary with
# UsePersonaManifestVersion, UsePersonaGenerationID and UserPersonaDictionary) has usermanagerd take its
# own way for a user without personas: "creating new set of default personas", in the kernel as well.
mkdir -p $T/var/keybags
python3 - "$T/var/keybags/persona.kb" <<'PY'
import plistlib, sys
manifest = {'UsePersonaManifestVersion': 1, 'UsePersonaGenerationID': 1, 'UserPersonaDictionary': {}}
with open(sys.argv[1], 'wb') as f:
    plistlib.dump(manifest, f, fmt=plistlib.FMT_BINARY)
PY
printf 'd\t700\t0\t0\t/private/var/keybags\nf\t600\t0\t0\t/private/var/keybags/persona.kb\t/var/keybags/persona.kb\n' >> $T/etc/var.skel
# (popsicle 2026-11-30) APPLEID_STATE=<tar>: bake a captured signed-in Apple-ID into /var so every RAM boot comes up signed in
# (handoff.md from the 16.5 capture). Keychains -> /var/Keychains (root), Accounts -> /var/mobile/Library/Accounts (mobile 501),
# Preferences/* -> /var/mobile/Library/Preferences. Seeded via var.skel so it is in place before securityd/accountsd read it.
# Whether the 16.5 keychain decrypts on 27 is unproven (same phone -> same device keybag IF the port uses the SEP); a boot test
# tells. Harmless if the tar is absent. The App Store needs a Media account (this build's own comment, ~line 443) -- this supplies one.
if [ -n "${APPLEID_STATE:-}" ] && [ -f "${APPLEID_STATE}" ]; then
	echo "root26-darwin.sh: baking Apple-ID state from ${APPLEID_STATE}"
	AIDTMP=$(mktemp -d)
	tar -xf "${APPLEID_STATE}" -C "$AIDTMP"
	# drop non-essential (keeps the payload under the 66 MB loader limit): keychain Analytics, the account VerifiedBackup,
	# and the iCloud-Keychain TrustedPeersHelper db -- none are needed for Apple-ID sign-in or the App Store Media account.
	rm -rf "$AIDTMP/Keychains/Analytics" "$AIDTMP/Accounts/VerifiedBackup"
	rm -f "$AIDTMP/Keychains/"com.apple.security.keychain-defaultContext.TrustedPeersHelper.db*
	# (12-01) NO KEYCHAIN from the tar. As first baked (11-30 08:13, all34) it was "d 755 0 0 /private/var/Keychains" after
	# Apple's "d 755 64 0" (init chowns a directory at every boot) and its files 600 root -- but securityd runs as _securityd
	# (64): it opened no keychain at all, every client got errSecNotAvailable (-25291), and bluetoothd, which cannot store its
	# identity root, said "Bluetooth error - restarting" five times in three minutes until inject_bt.m parked it (Settings'
	# Bluetooth stuck Off, all of 11-30). And an "f" line is copied with O_TRUNC at EVERY boot (init.c copy_file), so even
	# owned right it would throw away each boot's keychain (pairings, Wi-Fi passwords). Whether 16.5's keychain opens on 27
	# at all was never tried: a seed of it needs init to copy only when the file is missing (a var.skel type that does) and
	# owner 64:64. Until then securityd makes its own, which /private/var (var_flash=ufs) keeps.
	rm -rf "$AIDTMP/Keychains"
	if [ -d "$AIDTMP/Accounts" ]; then
		mkdir -p "$T/var/mobile/Library/Accounts"; cp -a "$AIDTMP/Accounts/." "$T/var/mobile/Library/Accounts/"
		# (12-01) every SQLite database's WAL folded into it and its -wal/-shm left out: with "F" a -wal the phone does not
		# have (SQLite removes it on a clean close) would come back from the image, old, and be replayed onto the newer db
		find "$T/var/mobile/Library/Accounts" -type f -name '*.sqlite' -print0 | while IFS= read -r -d '' db; do
			python3 - "$db" <<'PY'
import os, sqlite3, sys
db = sys.argv[1]
c = sqlite3.connect(db)
ok = c.execute("pragma integrity_check").fetchone()[0]
c.execute("pragma wal_checkpoint(TRUNCATE)")
c.close()
for ext in ("-wal", "-shm"):
    if os.path.exists(db + ext):
        os.remove(db + ext)
print(f"root26-darwin.sh: {os.path.basename(db)}: WAL folded in (integrity {ok})")
sys.exit(0 if ok == "ok" else 1)
PY
		done
		printf 'd\t755\t501\t501\t/private/var/mobile/Library/Accounts\n' >> $T/etc/var.skel
		( cd "$T/var/mobile/Library/Accounts" && find . -mindepth 1 -type d | sed 's|^\./||' ) | while read -r d; do
			printf 'd\t755\t501\t501\t/private/var/mobile/Library/Accounts/%s\n' "$d" >> $T/etc/var.skel; done
		( cd "$T/var/mobile/Library/Accounts" && find . -type f ! -name '*-wal' ! -name '*-shm' | sed 's|^\./||' ) | while read -r f; do
			# (12-01) "F": only where the phone has none yet (init.c) -- an "f" line put the baked database back at every boot
			printf 'F\t600\t501\t501\t/private/var/mobile/Library/Accounts/%s\t/var/mobile/Library/Accounts/%s\n' "$f" "$f" >> $T/etc/var.skel; done
	fi
	if [ -d "$AIDTMP/Preferences" ]; then
		mkdir -p "$T/var/mobile/Library/Preferences"; cp -a "$AIDTMP/Preferences/." "$T/var/mobile/Library/Preferences/"
		( cd "$AIDTMP/Preferences" && find . -type f | sed 's|^\./||' ) | while read -r f; do
			printf 'F\t644\t501\t501\t/private/var/mobile/Library/Preferences/%s\t/var/mobile/Library/Preferences/%s\n' "$f" "$f" >> $T/etc/var.skel; done
	fi
	rm -rf "$AIDTMP"
	echo "root26-darwin.sh: Apple-ID state baked ($(grep -cE '/var/(Keychains|mobile/Library/Accounts)' $T/etc/var.skel) var.skel lines)"
fi
# Feature flags (/Library/Preferences/FeatureFlags is /private/var/preferences/FeatureFlags; Domain/NAME.plist,
# {feature: {Enabled: bool}}). MobileTimerFlags/core_data, on Darwin 26: off. With it, mobiletimerd keeps alarms
# and timers in a Core Data store that never finishes loading here, and answers every request "System isn't
# ready..." -- the Clock's start button and Control Center's timer do nothing. Off, it keeps them in its
# defaults, as before. On Darwin 27: on. There the timers have no other store: with core_data off
# -[MTTimerStorage coreDataReady] is always false, every request fails with MTTimerStorage error 4 and
# nothing is kept; on, the store loads (seen with 24B119: a 10-second timer ran and fired).
mkdir -p $T/var/preferences/FeatureFlags/Domain
python3 - "$T/var/preferences/FeatureFlags/Domain" "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" <<'PY'
import plistlib, sys
# (a version that cannot be read stops the build: taken for 26, Darwin 27's timers would have no store)
try:
    with open(sys.argv[2], 'rb') as f:
        major = int(plistlib.load(f)['ProductVersion'].split('.')[0])
except (OSError, KeyError, ValueError, plistlib.InvalidFileException) as e:
    raise SystemExit(f'root26-darwin.sh: the system version is not in {sys.argv[2]}: {e}')
flags = {'MobileTimerFlags': {'core_data': {'Enabled': major >= 27}}}
for domain, features in flags.items():
    with open(f'{sys.argv[1]}/{domain}.plist', 'wb') as f:
        plistlib.dump(features, f)
PY
printf 'd\t755\t0\t0\t/private/var/preferences/FeatureFlags\nd\t755\t0\t0\t/private/var/preferences/FeatureFlags/Domain\n' >> $T/etc/var.skel
for f in $T/var/preferences/FeatureFlags/Domain/*.plist; do
	printf 'f\t644\t0\t0\t/private/var/preferences/FeatureFlags/Domain/%s\t/var/preferences/FeatureFlags/Domain/%s\n' \
		"${f##*/}" "${f##*/}" >> $T/etc/var.skel
done
# PosterBoard: a first wallpaper that draws without Metal, the collections poster (src: components/wallpaper/inject_poster.c)
echo "/hakios/lib/libhakios-poster.dylib PosterBoard" >> $T/etc/inject.conf
# (2026-11-27) the wallpaper editor (Settings > Wallpaper > Customize: black), said from each side: Settings, SpringBoard
# (its overlay hosts PosterBoard's editor scene) and PosterBoard (src: components/wallpaper/inject_posterhost.c; log only;
# POSTERHOST=0 leaves it out)
# (2026-11-28) the gallery's tile requests counted in PosterBoard; captures do not wait for widgets
# (src: components/wallpaper/inject_gallerytrace.c)
# (ios-hyper: the gallery trace was a diagnostic: not in the list)
# (2026-11-28) poster snapshots as PNG, not ATX, in every process that writes or reads them (src:
# components/wallpaper/inject_snapformat.c; boot-arg poster_atx=1: Apple's ATX)
echo "/hakios/lib/libhakios-snapformat.dylib PosterBoard Preferences SpringBoard CollectionsPoster EmojiPosterExtension GradientPosterExtension MercuryPosterExtension PhotosPosterProvider AegirPoster ClockPosterExtension InfographPoster AmbientPhotoFramePosterProvider AvatarPosterExtension" >> $T/etc/inject.conf
# (2026-12-17) a wallpaper made from a photo is saved: its HEIC images written as PNG, there being no HEVC encoder (src:
# components/wallpaper/inject_heicpng.c)
echo "/hakios/lib/libhakios-heicpng.dylib PosterBoard PhotosPosterProvider" >> $T/etc/inject.conf
[ "${POSTERHOST:-1}" = 0 ] || echo "/hakios/lib/libhakios-posterhost.dylib Preferences SpringBoard PosterBoard" >> $T/etc/inject.conf
# CollectionsPoster, the WallpaperKit extension that draws the collections poster (src: components/wallpaper/inject_wallpaper.m)
echo "/hakios/lib/libhakios-wallpaper.dylib CollectionsPoster" >> $T/etc/inject.conf
# SpringBoard: display mode changes that complete, there being no display driver to say so (src:
# components/brightness/inject_backlight.c)
echo "/hakios/lib/libhakios-backlight.dylib SpringBoard" >> $T/etc/inject.conf
# The brightness slider (Control Center in SpringBoard, Settings) and Auto-Brightness, to the kernel's
# hw.backlight; backboardd for CoreBrightness's own side (src: components/brightness/inject_brightness.c). It does
# nothing where the kernel has no backlight (boot-arg backlight=0).
echo "/hakios/lib/libhakios-brightness.dylib SpringBoard backboardd Preferences" >> $T/etc/inject.conf
# cameracaptured, iOS 27's camera daemon: the flashlight's server given the kernel's flashlight (src:
# components/camera/src/inject_capture.c). It does nothing where the kernel has none (boot-arg torch=3).
echo "/hakios/lib/libhakios-capture.dylib cameracaptured" >> $T/etc/inject.conf
# (2026-12-01) software H.264/HEVC for VideoToolbox (FFmpeg, components/video/src/videodec.c) where video is decoded
echo "/hakios/lib/libhakios-videodec.dylib mediaplaybackd videocodecd mediaparserd com.apple.WebKit.GPU com.apple.WebKit.WebContent Photos assetsd photoanalysisd mediaanalysisd" >> $T/etc/inject.conf
# Camera.app: its preview's picture given a size where AVFoundation leaves it none (components/camera/src/inject_camera_app.c)
echo "/hakios/lib/libhakios-camapp.dylib Camera" >> $T/etc/inject.conf
# (2026-12-01) our pages under the App Store's own tab bar (components/store/storepages.m)
# Enables instant Today/Games/Apps/Sources/Search + GET via installerd without infinite JetPack loading in QEMU.
echo "/hakios/lib/libhakios-storepages.dylib AppStore" >> $T/etc/inject.conf
# Files and the document picker's service: no crash on a missing boot volume node, and why (components/files/inject_files.mm, 11-26)
echo "/hakios/lib/libhakios-files.dylib Files com.apple.DocumentManager.Service" >> $T/etc/inject.conf
# locationd: its Mescal signer refused before it asks fairplayd, which never answers here and would hold one of
# locationd's silos, and every client behind it, for good (src: components/location/inject_locationd.c)
echo "/hakios/lib/liblocationd-silo.dylib locationd" >> $T/etc/inject.conf
# wifid: Wallet's Wi-Fi passes answered as none without passd, which never answers here and held auto-join (components/wifi/inject_wifid.c, 12-08)
echo "/hakios/lib/libhakios-wifid.dylib wifid" >> $T/etc/inject.conf
# STOREFRONT=1: the App Store's SAP (Mescal) signature from the host's sapd, and a storefront answered, so the
# storefront-token request is signed and amp-api returns the catalog (components/apple-id/src/inject_store.c, inject_mescal.m).
# STORE_FROM_VAR=1 puts the store library in /var instead, with a copy of it in var.skel so it is always
# there at the first exec. /var is writable and kept across runs, so the library can be replaced over SSH
# between two launches of the App Store -- a change to it then costs a rebuild of one dylib and a kill, not
# a new image and a new boot (the difference is about eight minutes a question).
STOREFRONT=${STOREFRONT-1}   # (ios-hyper: on by default)
# STORE_COUNTRY: the App Store storefront number of your Apple ID's country (143441 United States; Apple lists them)
STORE_COUNTRY=${STORE_COUNTRY:-143441}
# (ios-hyper) the storefront as the App Store sends it: the country's number, then its language and the device kind
# ("-1,29": English, iPhone), as the developer's phone has it; a full value (with a "-") is taken as it is
case $STORE_COUNTRY in *-*) ;; *) STORE_COUNTRY=$STORE_COUNTRY-1,29;; esac
STORE_CONF=${STORE_CONF-"HAKIOS_MAKE_TYPES=1;HAKIOS_FAKE_MEDIA_TOKEN=1;HAKIOS_NO_APPSSO=1;HAKIOS_FIX_ICONS=1;HAKIOS_UNLOCKED=1;HAKIOS_STOREFRONT=$STORE_COUNTRY;HAKIOS_TODAY_URL=1;HAKIOS_BAG_LOG=1;HAKIOS_DUMP_CATALOG=1;HAKIOS_FORCE_REACHABLE=1;HAKIOS_RESIDENT_INVALID=1;HAKIOS_JS_PROBE=1;HAKIOS_KILL_JETPACKD=1;HAKIOS_FAKE_FLAG_SYNC=1;HAKIOS_NO_LOADURL_METRICS=1;HAKIOS_NO_FAIRPLAYD=1;HAKIOS_HEIC_TO_JPEG=1;HAKIOS_REAL_GET=1;HAKIOS_NET_TIMES=0"}
if [ -n "${STOREFRONT:-}" ]; then
	if [ -n "${STORE_FROM_VAR:-}" ]; then
		mkdir -p $T/var/hakios
		cp "$OBJ/libhakios-store.dylib" $T/var/hakios/libhakios-store.dylib
		printf 'd\t755\t0\t0\t/private/var/hakios\n' >> $T/etc/var.skel
		printf 'f\t644\t0\t0\t/private/var/hakios/libhakios-store.dylib\t/var/hakios/libhakios-store.dylib\n' >> $T/etc/var.skel
		echo "/var/hakios/libhakios-store.dylib ${STORE_PROCS:-appstored amsaccountsd AppStore accountsd jetpackassetd itunesstored storekitd}" >> $T/etc/inject.conf
	else
		echo "/hakios/lib/libhakios-store.dylib ${STORE_PROCS:-appstored amsaccountsd AppStore accountsd jetpackassetd itunesstored storekitd}" >> $T/etc/inject.conf
	fi
	# (popsicle 2026-11-27) STORE_MESCAL=0: not the signer that posts to upstream's host 192.168.1.18:8099 and waits for it
	[ "${STORE_MESCAL:-1}" = 0 ] || echo "/hakios/lib/libhakios-mescal.dylib AppStore appstored itunesstored storekitd amsaccountsd weatherd com.apple.weatherkit.authservice Weather WeatherWidget" >> $T/etc/inject.conf
	# STORE_CONF="KEY=VALUE;KEY=VALUE": the store library's switches, in the file it reads on the phone
	# (/var/hakios-store.conf). They have to be there before the daemons start, and /var is new every
	# boot, so the file comes from the image. HAKIOS_MAKE_TYPES=1 is the one that matters: with it
	# accountsd builds its default content -- 55 account types, the iTunes Store among them -- which this
	# phone has never had, and without which no client is authorized for a type and AMS has no account.
	if [ -n "${STORE_CONF:-}" ]; then
		mkdir -p $T/var
		printf '%s\n' "$STORE_CONF" | tr ';' '\n' > $T/var/hakios-store.conf
		printf 'f\t644\t0\t0\t/private/var/hakios-store.conf\t/var/hakios-store.conf\n' >> $T/etc/var.skel
	fi
fi
# SIGNIN=1: and the keychain class that Apple ID sign-in cannot store here (components/apple-id/src/inject_kc.c).
SIGNIN=${SIGNIN-1}
if [ -n "${SIGNIN:-}" ] && [ "$SIGNIN" != "0" ]; then
	echo "/hakios/lib/libhakios-kc.dylib akd accountsd" >> $T/etc/inject.conf
fi
# (ios-hyper) the lines the phone's image got after the first generation
cat >> "$T/etc/inject.conf" <<'CONF'
/hakios/lib/libhakios-appleaccount.dylib appleaccountd
/hakios/lib/libhakios-accountpane.dylib Preferences
/hakios/lib/libhakios-oslog.dylib jetpackassetd wifid
/hakios/lib/libhakios-storeget.dylib AppStore
/hakios/lib/libstdc++.6.dylib ShadowTrackerExtra
/hakios/lib/libhakios-motion.dylib Compass Maps Measure GenshinImpact ShadowTrackerExtra
/hakios/lib/libhakios-assistantd.dylib assistantd
/hakios/lib/libhakios-calls.dylib callservicesd InCallService
/hakios/lib/libhakios-spotlight.dylib spotlightknowledged spotlightknowledged.updater spotlightknowledged.graph
/hakios/lib/libhakios-audiotune.dylib audiomxd
CONF
# (libhakios-oslog in wifid: without its own log wifid dropped the network after 60 s, 12-08; libstdc++.6: the old GNU
# C++ names PUBG Mobile binds, components/compat/stdcxx)
# The kernel matches executable names, not the build template's @apps token.
python3 - "$T/etc/inject.conf" "$IOS/rootfs" <<'PY'
import pathlib, plistlib, sys
conf, root = map(pathlib.Path, sys.argv[1:])
names = set()
for base in ('Applications', 'private/var/staged_system_apps'):
    for info in (root / base).glob('*.app/Info.plist'):
        with info.open('rb') as f:
            info = plistlib.load(f)
            name = info.get('CFBundleExecutable') if 'hidden' not in info.get('SBAppTags', []) else None
        if name and ' ' not in name:        # (names are separated by blanks in kern.exec_inject)
            names.add(name)
# (none found is a root file system that is not there: an image without the status bar in any application)
if not names:
    raise SystemExit(f'root26-darwin.sh: no applications in {root}/Applications: @apps would name none')
lines = []
for line in conf.read_text().splitlines():
    words = line.split()
    if '@apps' in words:
        words = [word for word in words if word != '@apps'] + sorted(names)
    lines.append(' '.join(words))
text = '\n'.join(lines) + '\n'
if len(text.encode()) >= 16384:
    raise SystemExit('inject.conf exceeds kern.exec_inject capacity')
conf.write_text(text)
PY
# SETTINGS_NUDE=1: Preferences gets none of our injected libraries, to tell a white Settings screen that is
# our doing from one that is the system's. Done after @apps is expanded, so it strips the explicit name too.
if [ -n "${SETTINGS_NUDE:-}" ]; then
	sed_inplace 's/ Preferences\b//g' "$T/etc/inject.conf"
	sed_inplace '/\.dylib[[:space:]]*$/d' "$T/etc/inject.conf"
	echo "root26-darwin.sh: Preferences gets none of our libraries (SETTINGS_NUDE)"
fi
# chronod's CoreDuet store cannot create its missing parent directories in the fresh RAM /var.
printf 'd\t755\t501\t501\t/private/var/mobile/Library/CoreDuet\nd\t755\t501\t501\t/private/var/mobile/Library/CoreDuet/Knowledge\n' >> $T/etc/var.skel
# CONSOLE_LOG="NAME ...": these programs get libhakios-console.dylib (standard error on the console; with
# boot-arg exec_env=NAME,...:OS_ACTIVITY_DT_MODE=1 their os_log as well)
if [ -n "${CONSOLE_LOG:-}" ]; then
	echo "/hakios/lib/libhakios-console.dylib $CONSOLE_LOG" >> $T/etc/inject.conf
fi
# PRIVATE_LOG=1: os_log's private arguments shown (com.apple.system.logging's Enable-Private-Data): what "<private>" hides,
# for a diagnostic image only
if [ -n "${PRIVATE_LOG:-}" ]; then
	mkdir -p $T/var/preferences/Logging
	python3 - "$T/var/preferences/Logging/com.apple.system.logging.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'Enable-Private-Data': True}, f)
PY
	printf 'f\t644\t0\t0\t/private/var/preferences/Logging/com.apple.system.logging.plist\t/var/preferences/Logging/com.apple.system.logging.plist\n' >> $T/etc/var.skel
fi
# LOGGING_DEBUG="SUBSYSTEM ...": os_log of those subsystems at every level, Debug included (on the console
# with boot-arg exec_env=NAME:OS_ACTIVITY_DT_MODE=1); /Library/Preferences is /private/var/preferences
for subsystem in ${LOGGING_DEBUG:-}; do
	mkdir -p $T/var/preferences/Logging/Subsystems
	python3 - "$T/var/preferences/Logging/Subsystems/$subsystem.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'DEFAULT-OPTIONS': {'Level': {'Enable': 'Debug', 'Persist': 'Debug'}}}, f)
PY
	printf 'f\t644\t0\t0\t/private/var/preferences/Logging/Subsystems/%s.plist\t/var/preferences/Logging/Subsystems/%s.plist\n' \
		"$subsystem" "$subsystem" >> $T/etc/var.skel
done
# what is running, at the start and twice later (net_test waits out its 60 s with no Wi-Fi);
# RC_JOBS=FILE: that file instead (e.g. gestures by rwtouch)
if [ -n "${RC_JOBS:-}" ]; then
	cp "$RC_JOBS" $T/etc/rc.jobs
else
cat > $T/etc/rc.jobs <<'EOF'
# iOS 26/27: towards SpringBoard
/bin/ps -A -o pid,ppid,time,comm
# (with wifi=1: en0 configured by configd's own Wi-Fi service, or else DHCP asked for it; without, nothing)
/hakios/bin/net_test wifi
/hakios/bin/net_test waitaddr en0 60
/bin/ps -A -o pid,ppid,time,comm
/hakios/bin/net_test waitaddr en0 60
/bin/ps -A -o pid,ppid,time,comm
EOF
# ((popsicle) /hakios/bin/torch_test 3 ran here, the flashlight through AVFlashlight 2 minutes in: dropped 11-23, Control
# Center's button works; torch_test stays in /hakios/bin for a test by hand)
fi
# (first: /private/var saved as the run ends, with boot-arg var_store=1; without it var_store ends at once)
{ echo "/hakios/bin/var_store watch &"; echo "/hakios/bin/mg_extra -w 300 island-boot &"; echo "/hakios/bin/net_test cell &"; echo "/hakios/bin/net_test name &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
{ echo "/hakios/bin/icloud_label &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# (r9) Settings' renames while lockdownd answers nobody (net_test.m namewatch, components/name/inject_name_settings.c)
{ echo "/hakios/bin/net_test namewatch &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# (popsicle, 11-26) the icon of Settings' "Tweaks" row (components/settings/tweak_prefs.m), Shuffle's tweak.png built in so the row
# keeps it without Shuffle (the owner's wish)
mkdir -p "$T/share/tweaks-icon"
cp "$RN/userland/tweaks-icon/"tweak*.png "$T/share/tweaks-icon/"
# (2026-12-17) the package manager's prefix: the programs its tweaks name listed for init's next boot, its packages' launch
# daemons started, both again whenever a package changes them (components/tweaks/jbsetup.c; nothing without a prefix or
# with notweaks=1)
{ echo "/hakios/bin/jbsetup boot &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# (AirDrop, 2026-12-18) wifip2pd, the daemon of AirDrop's Wi-Fi link (drivers/board/awdl0.c): Apple's own job, kept apart from
# the system image's because without the radio it would end and be started again every 10 s. "jbsetup job" hands it to
# launchd only with the boot-arg awdl=1
cp "$S/rootfs/System/Library/LaunchDaemons/com.apple.wifip2pd.plist" "$T/LaunchDaemons/"
{ echo "/hakios/bin/jbsetup job /hakios/LaunchDaemons/com.apple.wifip2pd.plist &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# (popsicle, 11-23) our own tweaks for iOS 27 (TWEAKS27=DIR of .debs, default ~/port/tweaks27/debs): installed by dpkg at
# boot when their version is new (darwin/userland/tweaks-install.sh)
TWEAKS27=${TWEAKS27:-}
if [ -d "$TWEAKS27" ] && [ -n "$(ls "$TWEAKS27"/*.deb 2> /dev/null)" ]; then
	mkdir -p "$T/share/tweaks"
	cp "$TWEAKS27"/*.deb "$T/share/tweaks/"
	cp "$RN/userland/sileo.sources" "$T/share/tweaks/sileo.sources"    # (the user's Sileo sources from 16.5)
	# (11-24) the packages of ours built into the system now (removed by tweaks-install.sh where still installed)
	cp "$RN/userland/tweaks-built-in" "$T/share/tweaks/built-in"
	# (12-11) the owner's tweaks taken out (Speedster, PanoramicView): purged by tweaks-install.sh at every boot
	cp "$RN/userland/tweaks-removed" "$T/share/tweaks/removed"
	cp "$RN/userland/tweaks-install.sh" "$T/bin/tweaks-install.sh"
	chmod 755 "$T/bin/tweaks-install.sh"
	{ echo "/var/jb/bin/sh /hakios/bin/tweaks-install.sh &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
	echo "  tweaks: $(cd "$TWEAKS27" && ls *.deb | tr '\n' ' ')"
fi
# (11-24) the user's picture as wallpaper (darwin/tools/wallpaper27.py puts it in the system image): PosterBoard keeps its
# posters in /private/var, kept from boot to boot, and takes a new default only for a new store -- so once per picture
# its store is moved aside (components/wallpaper/wallpaper-reset.sh; never deleted)
cp "$RN/../components/wallpaper/wallpaper-reset.sh" "$T/bin/wallpaper-reset.sh"
chmod 755 "$T/bin/wallpaper-reset.sh"
{ echo "/var/jb/bin/sh /hakios/bin/wallpaper-reset.sh &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# (11-28) the gallery's stale tile caches (made before the poster extensions had the Metal device) moved aside once per
# version (components/wallpaper/gallery-tiles-reset.sh; never deleted; the owner's own posters untouched)
cp "$RN/../components/wallpaper/gallery-tiles-reset.sh" "$T/bin/gallery-tiles-reset.sh"
chmod 755 "$T/bin/gallery-tiles-reset.sh"
{ echo "/var/jb/bin/sh /hakios/bin/gallery-tiles-reset.sh &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# (11-28 ~20:45, DIAGNOSTIC, to come out again) dyld's own message for the apps that die in dyld (components/apps/app-dyld-probe.sh)
# (~23:00: OUT again -- it found the cause, unsigned frameworks; fixed by the installer's ldid. Kept for a later probe:)
#cp "$RN/../components/apps/app-dyld-probe.sh" "$T/bin/app-dyld-probe.sh"
#chmod 755 "$T/bin/app-dyld-probe.sh"
#{ echo "/var/jb/bin/sh /hakios/bin/app-dyld-probe.sh &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# (11-26) the IPAs a system image carries (mkimage26.py SEED_IPAS=DIR: /hakios-seed) into Files' Downloads, once each
# (components/installer/seed-ipas.sh; does nothing without /hakios-seed)
cp "$RN/../components/installer/seed-ipas.sh" "$T/bin/seed-ipas.sh"
chmod 755 "$T/bin/seed-ipas.sh"
{ echo "/var/jb/bin/sh /hakios/bin/seed-ipas.sh &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# (ios-hyper) SENSORS_PACK=FILE: the sensor hub's files from YOUR phone (components/sensors/mkpack.py; tools/ios-hyper/phone/
# pull-sensors.sh takes them off HyperOS). Rotation, auto-brightness, raise to wake and proximity need it (boot-arg ssc=3).
# It holds that phone's own calibration: make it on the phone it is for.
if [ -n "${SENSORS_PACK:-}" ]; then
	head -c 20 "$SENSORS_PACK" | grep -q '^HAKIOS-SENSORS-PACK' || { echo "root26-darwin.sh: $SENSORS_PACK is not a sensors pack" >&2; exit 1; }
	mkdir -p "$T/share"; install -m 0644 "$SENSORS_PACK" "$T/share/sensors.pack"
fi
# (ios-hyper) MUSIC_CAR=FILE: Music.app's asset catalog of iOS 27.2 (24B119: private/var/staged_system_apps/Music.app/Assets.car
# of its IPSW): Music's icon (components/settings/iconagent.m, MUSIC_CAR_NEW). Without it Music keeps 27.0's.
if [ -n "${MUSIC_CAR:-}" ]; then
	[ "$(head -c 8 "$MUSIC_CAR")" = BOMStore ] || { echo "root26-darwin.sh: $MUSIC_CAR is not an asset catalog" >&2; exit 1; }
	mkdir -p "$T/share/music-27.2"; install -m 0644 "$MUSIC_CAR" "$T/share/music-27.2/Assets.car"
fi
# (ios-hyper) sapd, the App Store's signer on the system image (/usr/local/sapd), started first
{ echo "/usr/local/sapd >> /var/sapd.log &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# (ios-hyper) ENROLLMENT_SNAPSHOT=FILE: YOUR App Store decryption snapshot, made on your own Apple-silicon Mac (Documentation:
# the App Store guide). It is personal: the image is then readable by you alone, and never to be passed on.
if [ -n "${ENROLLMENT_SNAPSHOT:-}" ]; then
	[ -f "$ENROLLMENT_SNAPSHOT" ] || { echo "root26-darwin.sh: no $ENROLLMENT_SNAPSHOT" >&2; exit 1; }
	mkdir -p "$T/var/hakios"
	install -m 0600 "$ENROLLMENT_SNAPSHOT" "$T/var/hakios/enrollment.snapshot"
	printf 'd\t755\t0\t0\t/private/var/hakios\n' >> $T/etc/var.skel
	printf 'f\t600\t0\t0\t/private/var/hakios/enrollment.snapshot\t/var/hakios/enrollment.snapshot\n' >> $T/etc/var.skel
fi
# (ios-hyper) settings iOS itself changes later are put in place only where the phone has none yet ("F": /private/var is
# kept on the flash between boots; "f" would put the image's copy back at every boot, init/init.c)
python3 - "$T/etc/var.skel" <<'PY'
import sys
keep = {'com.apple.imdsmsrecordstore.plist', 'ByHost/com.apple.imdsmsrecordstore..plist', 'com.apple.VideoProcessing.plist',
        'com.apple.assistant.support.plist', 'com.apple.coremedia.plist', 'com.apple.frontboard.plist',
        'com.apple.keyboard.preferences.plist', 'com.apple.locationd.plist', 'com.apple.migration.plist',
        'com.apple.purplebuddy.plist', 'com.apple.springboard.plist'}
pre = '/private/var/mobile/Library/Preferences/'
lines = open(sys.argv[1]).read().splitlines()
out = []
for line in lines:
    f = line.split('\t')
    if len(f) == 6 and f[0] == 'f' and f[4].startswith(pre) and f[4][len(pre):] in keep:
        f[0] = 'F'
        line = '\t'.join(f)
    out.append(line)
open(sys.argv[1], 'w').write('\n'.join(out) + '\n')
PY
# The image is what somebody would be handed to run this on a second phone, and two of the things put in it
# are secrets: the Wi-Fi network's name and passphrase, and this machine's ssh keys. One small file each in
# an image of megabytes: said here, and the image is then readable by its owner alone.
secrets=
[ -f "$T/fw/network" ] && secrets="$secrets fw/network (the name and passphrase of your Wi-Fi)"
[ -f "$T/etc/ssh/dropbear_ed25519_host_key" ] && secrets="$secrets /etc/ssh/dropbear_ed25519_host_key (a private key)"
(
	if [ -n "$secrets" ]; then umask 077; fi
	python3 "$IOS_REPO/tools/apfs/mkapfs.py" -z "${PLAIN[@]}" -o "$IOS/root26-darwin.apfs" hakios="$T" | tail -1
)
if [ -n "$secrets" ]; then
	chmod 600 "$IOS/root26-darwin.apfs"
	echo "root26-darwin.sh: this image carries:$secrets"
	echo "root26-darwin.sh: do not pass it on as it is; SHARE=1 builds the same image without them."
fi
ls -la "$IOS/root26-darwin.apfs"

# The RAM part of a boot whose system image is on the phone's flash (boot-arg root_apfs=DEV): the kernel's first
# root, the resident RAM disk md0 -- stage0 as /sbin/launchd, which mounts this small image on /hakios, and the
# mount points it and init use. init gives it up for the system image on the flash (init/init.c,
# flash_root), and it stays under that one's /private/preboot.
F=$IOS/flashboot-tree
rm -rf "$F"
mkdir -p "$F/sbin" "$F/hakios" "$F/dev" "$F/flash"
cp "$OBJ/stage0" "$F/sbin/launchd"
# (ios-hyper) VOICE_CAL=FILE: the call's persistent voice calibration (tools/ios-hyper/audio/vcpmpack.py, from YOUR phone's
# /odm/etc/acdbdata; arrange-phone-files.py makes it): /voice/voice-cal.bin, which the kernel reads at a call as
# /private/preboot/voice/voice-cal.bin. Too big (17 MB) for the kernel + root payload, so here.
if [ -n "${VOICE_CAL:-}" ]; then
	[ -s "$VOICE_CAL" ] || { echo "root26-darwin.sh: no $VOICE_CAL" >&2; exit 1; }
	mkdir -p "$F/voice"
	cp "$VOICE_CAL" "$F/voice/voice-cal.bin"
fi
python3 "$IOS_REPO/tools/apfs/mkapfs.py" -o "$IOS/flashboot.apfs" Boot="$F" | tail -1
# (said again last: the warning above scrolls by in the middle of the build, and an image without the GPU's firmware
# boots to the software renderer, a run's worth of measurements of nothing)
if [ ${#PLAIN[@]} = 0 ]; then
	echo "root26-darwin.sh: NO FIRMWARE in this image (board: ${BOARD:-none}; export HAKIOS_DEVICES?): no GPU, no Wi-Fi" >&2
fi
