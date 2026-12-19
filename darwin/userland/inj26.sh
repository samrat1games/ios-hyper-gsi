#!/bin/bash
# Our libraries for iOS 26/27, arm64e, into $OBJ (darwin/userland/env.sh): the ones the kernel inserts into
# a few processes (etc/inject.conf of the small image), and the audio server's output device.
# BUILD: the iOS build they are for (23G90 = 26.6.2, 24B119 = 27.2); default: the unpacked IPSW's.
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
sed_inplace() {
	if [ "$(uname -s)" = Darwin ]; then sed -i '' "$@"; else sed -i "$@"; fi
}
BUILD=${BUILD:-$(python3 -c "import plistlib, sys; print(plistlib.load(open(sys.argv[1], 'rb'))['ProductBuildVersion'])" "$IOS/BuildManifest.plist")}
O=$OBJ
mkdir -p "$O" "$O/src"
cp "$US"/src/*.c "$O/src/"
cp "$US"/src/*.h "$O/src/"
cp -R "$US/src/board" "$O/src/"    # (the headers the libraries share with the kernel's drivers: board/input.h, ...)
# SpringBoard's methods that are replaced, at the build's addresses: only those whose code was read and
# found to do the same as on 16.5 (inject_sb.c checks each against the address it expects and leaves a
# method alone otherwise).
#   -[SBLockdownManager _setupActivationState]: the activation state an int at +8, 2 = activated
#   -[SBSetupManager _setSetupRequiredReason:]: the reason kept at +8, 0 = no setup assistant
#   +[XBApplicationSnapshotManifestImpl _outputFormatForSnapshot:]: 0 PNG, 1 ATX (ASTC, compressed on the processor),
#     3 JPEG, chosen by two flags of the device and the snapshot's opacity, as on 16.5
#   -[SBLockHardwareButton longPress:]: the side button's long press (Siri), given the gesture recognizer, as on 16.5
#   -[SBPolicyAggregator _allowsCapabilityPosterSwitcherWithExplanation:] (16.5's SBMainDisplayPolicyAggregator): a BOOL
#     and the explanation through its pointer, as on 16.5; on 27.2 the switcher is offered (HAKIOS_POSTER_SWITCHER=1):
#     with PosterBoard a launch angel again (mkimage26.py) it opens, where 16.5's is black
SB_DEFS=()
case $BUILD in
23G90)	SB_ACTIVATION=0x22450fdc0 SB_SETUP=0x224675b68 SB_SNAPSHOT_FORMAT='' SB_LONG_PRESS='' SB_POSTER='' ;;
24B119)	SB_ACTIVATION=0x2274356b8 SB_SETUP=0x22757d3fc SB_SNAPSHOT_FORMAT=0x2b42c8d38 SB_LONG_PRESS=0x227922350 SB_POSTER=0x2272817c4 SB_DEFS=(-DHAKIOS_IOS27) ;;   # 27.2: the reason at +0x38 now; the hook passes 0 on
# 27.0 (24A437, 2026-11-22, the popsicle port): ipsw dyld symaddr; read: the activation state an int at +8 (2 =
# activated, str w8,[x23,#0x8]! / ldr w0,[x19,#0x8]), the setup reason at +0x38, as 27.2
24A437)	SB_ACTIVATION=0x22543a5f0 SB_SETUP=0x2255812ac SB_SNAPSHOT_FORMAT=0x2ac80ae34 SB_LONG_PRESS=0x22593f478 SB_POSTER=0x225286b98 SB_DEFS=(-DHAKIOS_IOS27) ;;
*)	echo "inj26.sh: no SpringBoard addresses for $BUILD: those hooks will be left alone" >&2
	SB_ACTIVATION='' SB_SETUP='' SB_SNAPSHOT_FORMAT='' SB_LONG_PRESS='' SB_POSTER='' ;;
esac
[ -z "$SB_ACTIVATION" ] || sed_inplace -e "s/0x1c4bc8dfcUL/${SB_ACTIVATION}UL/" -e "s/0x1c4cdd3a4UL/${SB_SETUP}UL/" "$O/src/inject_sb.c"
[ -z "$SB_SNAPSHOT_FORMAT" ] || sed_inplace -e "s/0x1f1c91480UL/${SB_SNAPSHOT_FORMAT}UL/" "$O/src/inject_sb.c"
[ -z "$SB_LONG_PRESS" ] || sed_inplace -e "s/0x1c4f6ab44UL/${SB_LONG_PRESS}UL/" "$O/src/inject_sb.c"
[ -z "$SB_POSTER" ] || sed_inplace -e "s/0x1c507e0fcUL/${SB_POSTER}UL/" -e 's/"SBMainDisplayPolicyAggregator"/"SBPolicyAggregator"/' "$O/src/inject_sb.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios.dylib -framework CoreFoundation -framework IOKit -lobjc -o "$O/libhakios.dylib" "$O/src/inject.c"
# the status bar's clock past the hole punch: components/statusbar/inject_statusbar.c (16.5's statusbar.c checks 16.5's addresses)
# (what it knows of each board, user_boards.h, is made from the device packages that are there now)
"$RN/../tools/boards.py" gen --out "$O/boards" > /dev/null
$DYN "${SB_DEFS[@]}" -DHAKIOS_POSTER_SWITCHER=1 -dynamiclib -install_name /hakios/lib/libhakios-sb.dylib -framework CoreFoundation -framework IOKit -lobjc -o "$O/libhakios-sb.dylib" "$O/src/inject_sb.c" -I"$O/boards" "$RN/../components/statusbar/inject_statusbar.c" "$RN/../components/flashlight/sb_flashlight.c" "$RN/../components/statusbar/sb_cellular.c" "$RN/../components/rear/sb_rear.c" "$RN/../components/power/sb_lowpower.c"
# (components/flashlight/sb_flashlight.c: Control Center's and the lock screen's flashlight, built in 11-24 -- was the tweak
# Enable Flashlight 1.3; components/statusbar/sb_cellular.c: the status bar's signal and carrier from the kernel's modem,
# built in 11-24 -- was the tweak Enable Status Bar 2.2, its offsets dropped)
# components/power/sb_lowpower.c: iOS's Low Power Mode told to the kernel (kern.hakios.low_power), 12-18
# text messages from and to the modem in imagent and MessagesBlastDoorService (components/sms/inject_sms.m, built in 11-24 --
# was 16.5's tweak Enable SMS 2.0)
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-sms.dylib -framework Foundation -lobjc -o "$O/libhakios-sms.dylib" "$RN/../components/sms/inject_sms.m"
# sound over Bluetooth that fits the controller's 115200 baud, in bluetoothd and audiomxd (components/bluetooth/inject_bt.m,
# built in 11-24 -- was 16.5's tweak Enable Bluetooth 1.3)
$DYN -fobjc-arc -DOS_OBJECT_USE_OBJC=0 -dynamiclib -install_name /hakios/lib/libhakios-bt.dylib -framework Foundation -o "$O/libhakios-bt.dylib" "$RN/../components/bluetooth/inject_bt.m"
# (11-26) lockdownd (Settings > About > Name saves through it) gets the name kept in configd's preferences when configd
# gives none, instead of resetting it to "iPhone" (components/name/inject_name.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-name.dylib -framework CoreFoundation -framework SystemConfiguration -o "$O/libhakios-name.dylib" "$RN/../components/name/inject_name.c"
# (r9, 11-26) Settings never hangs saving the name: SetDeviceName waited for 5 s at most (components/name/inject_name_settings.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-name-settings.dylib -framework CoreFoundation -F"$SDK/System/Library/PrivateFrameworks" -framework Preferences -o "$O/libhakios-name-settings.dylib" "$RN/../components/name/inject_name_settings.c"
# cellular in Settings and Control Center (components/cellular/cellular.m, built in 11-24 -- was the tweak Enable Cellular
# 2.7; no ARC, as the tweak)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-cellular.dylib -framework Foundation -framework UIKit -lobjc \
	-Wl,-U,__CTServerConnectionGetCellularDataSettings -Wl,-U,__CTServerConnectionGetRadioModuleIsDead \
	-Wl,-U,__CTServerConnectionIsUserIdentityModuleRequired -Wl,-U,__NETRBClientGetGlobalServiceState -Wl,-U,_MGCopyAnswer -Wl,-U,_MGCopyAnswerWithError -Wl,-U,__CTServerConnectionCopyFirmwareVersion -Wl,-U,_MGGetBoolAnswer -o "$O/libhakios-cellular.dylib" "$RN/../components/cellular/cellular.m"
# the volume slider on the right edge in SpringBoard (components/volumeslider/sb_volumeslider.m, built in 11-24 -- the
# positioning part of the tweak Enable Volume Slider 2.7)
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-volume.dylib -framework Foundation -framework UIKit -lobjc -o "$O/libhakios-volume.dylib" "$RN/../components/volumeslider/sb_volumeslider.m"
# Settings' row icons, looked at: what IconServices answers for each row (components/settings/prefs_icons.m, 11-24;
# changes nothing)
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-prefsicons.dylib -framework Foundation -framework UIKit -framework CoreGraphics -lobjc -o "$O/libhakios-prefsicons.dylib" "$RN/../components/settings/prefs_icons.m"
# the stages of icon drawing in iconservicesagent and Settings, logged (components/settings/iconagent.m, 11-24; changes nothing)
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-iconagent.dylib -framework Foundation -framework CoreGraphics -lobjc -o "$O/libhakios-iconagent.dylib" "$RN/../components/settings/iconagent.m"
# Sileo's installs, looked at: what Sileo and giveMeRoot start and how it ends (components/tweaks/sileo_trace.c, 11-24)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-sileotrace.dylib -o "$O/libhakios-sileotrace.dylib" "$RN/../components/tweaks/sileo_trace.c"
# installing IPAs from the Home Screen's "+" (components/installer/sb_installer.m, built in 11-24 -- was the tweak Enable
# Installer 1.0; its daemon /hakios/bin/installerd is built by root26-darwin.sh)
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-installer.dylib -framework Foundation -framework UIKit -framework QuartzCore -lz -lobjc -o "$O/libhakios-installer.dylib" "$RN/../components/installer/sb_installer.m"
# tweaks' settings panes in Settings: a "Tweaks" row under iOS 27's SwiftUI root list (components/settings/tweak_prefs.m, 11-24)
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-tweakprefs.dylib -framework Foundation -framework UIKit -framework CoreGraphics -lobjc -o "$O/libhakios-tweakprefs.dylib" "$RN/../components/settings/tweak_prefs.m"
# the device passcode, built in (components/passcode/passcode.m, 11-24 -- was the tweak Enable Passcode 1.5): iOS 27's
# LocalAuthentication passcode path answered from /var/mobile/Library/Preferences/com.hakios.passcode.plist
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-passcode.dylib -framework Foundation -lobjc -o "$O/libhakios-passcode.dylib" "$RN/../components/passcode/passcode.m"
# Face ID, built in (components/faceid/faceid.m, 11-26 -- was 16.5's tweak Enable Face ID 1.0): the lock screen's face unlock
# in SpringBoard (through libhakios-passcode's EnablePasscodeUnlockByFace) and Apple's Face ID pane in Settings; its engine,
# /hakios/bin/faceunlockd, is built by root26-darwin.sh
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-faceid.dylib -framework Foundation -framework UIKit -framework QuartzCore -framework CoreGraphics -lobjc -o "$O/libhakios-faceid.dylib" "$RN/../components/faceid/faceid.m"
# the Home Screen's layout: Camera put back after Photos once (components/homescreen/sb_homescreen.m, 11-24)
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-homescreen.dylib -framework Foundation -lobjc -o "$O/libhakios-homescreen.dylib" "$RN/../components/homescreen/sb_homescreen.m"
# the Dynamic Island's look in SpringBoard (components/island/sb_island.m, built in 11-24 -- was the tweak Enable Dynamic
# Island 3.1)
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-island.dylib -framework Foundation -framework UIKit -framework QuartzCore -framework CoreGraphics -lobjc -o "$O/libhakios-island.dylib" "$RN/../components/island/sb_island.m"
# Camera.app's preview given a size where AVFoundation leaves it none (components/camera/src/inject_camera_app.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-camapp.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-camapp.dylib" "$RN/../components/camera/src/inject_camera_app.c"
# (libhakios-statusbar.dylib, in every application, also names an uncaught exception on the console: darwin/userland/uncaught.c)
# the App Store's SAP (Mescal) signature, made by the host's sapd, and the storefront it answers with
# (components/apple-id/src/inject_mescal.m and inject_store.c; root26-darwin.sh STOREFRONT=1 injects them into the store daemons)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-mescal.dylib -framework Foundation -lobjc -fobjc-arc -o "$O/libhakios-mescal.dylib" "$RN/../components/apple-id/src/inject_mescal.m"
# ... and the one keychain class Apple ID sign-in cannot store on a phone with no passcode
# (components/apple-id/src/inject_kc.c, 16.5's: it needs the prefix's MSHookFunction; root26-darwin.sh SIGNIN=1)
$DYN -O2 -fblocks -dynamiclib -install_name /hakios/lib/libhakios-kc.dylib -framework CoreFoundation \
	-framework Security -lobjc -o "$O/libhakios-kc.dylib" "$RN/../components/apple-id/src/inject_kc.c"
$DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-store.dylib -framework CoreFoundation -lobjc -lc++abi -framework Foundation -o "$O/libhakios-store.dylib" "$RN/../components/apple-id/src/inject_store.c"
# (popsicle 2026-11-30) appleaccountd: silence the Apple Account "verification"/"sign in to iCloud" CFU prompts the
# baked (unverifiable) iCloud account keeps posting -- the modal (CFUserNotification) and the lock-screen notification.
# components/apple-id/src/inject_appleaccount.c; etc/inject.conf names it for appleaccountd.
$DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-appleaccount.dylib -framework CoreFoundation -framework Foundation -lobjc -o "$O/libhakios-appleaccount.dylib" "$RN/../components/apple-id/src/inject_appleaccount.c"
# (popsicle 2026-11-30) Preferences: drop the "Update Apple Account Settings" repair cell (a CFU from the
# baked unverifiable iCloud account) from the Apple Account / iCloud settings pane.
# components/apple-id/src/inject_accountpane.c; etc/inject.conf names it for Preferences.
$DYN -dynamiclib -install_name /hakios/lib/libhakios-accountpane.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-accountpane.dylib" "$RN/../components/apple-id/src/inject_accountpane.c"
# (12-01) the same cell is a FOLLOW-UP of followupd, in Settings' main list and its icon's badge: refused where it is posted,
# filtered where it is read, cleared from followupd by SpringBoard (components/apple-id/src/followup.m)
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-followup.dylib -framework Foundation -lobjc -o "$O/libhakios-followup.dylib" "$RN/../components/apple-id/src/followup.m"
# hactivation: inside mobileactivationd, make MobileGestalt read as a development-fused part so the daemon
# short-circuits activation state to "Activated" (ported from 16.5; unblocked the App Store there). The
# never-set-up device is otherwise Unactivated, which a real browsing iPhone never is. (root26 INJECT_MORE)
$DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-mad.dylib -framework CoreFoundation -lobjc -Wl,-undefined,dynamic_lookup -o "$O/libhakios-mad.dylib" "$RN/../components/apple-id/src/inject_mad.c"
# the layer tree of any application on the notification com.hakios.layers (rwtouch notify): inject_sb.c alone, which in a
# program that is not SpringBoard does only that (root26-darwin.sh LAYERS="NAME ...")
$DYN -dynamiclib -install_name /hakios/lib/libhakios-layers.dylib -framework CoreFoundation -framework IOKit -lobjc -o "$O/libhakios-layers.dylib" "$O/src/inject_sb.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-statusbar.dylib -framework CoreFoundation -framework IOKit -lobjc -o "$O/libhakios-statusbar.dylib" -I"$O/boards" "$RN/../components/statusbar/inject_statusbar.c" "$RN/userland/uncaught.c"
# the audio server's output device (AudioServerPlugIn, arm64e: the audio server is): the speaker route and its
# volume, Control Center's slider included; the samples go to /dev/hakios-audio when the kernel has it
$DYN -DHAKIOS_IOS27 -bundle -framework CoreFoundation -o "$O/HakiosAudio" "$RN/../components/audio/audio_plugin.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-app.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-app.dylib" "$O/src/inject_app.c"
# the tweak loader of the package manager's prefix (components/tweaks/inject_tweaks.c, as on 16.5): SpringBoard's library
# opens it when there is a /var/jb (inject_sb.c, load_tweaks), and etc/inject.conf names it for Settings
$DYN -dynamiclib -install_name /hakios/lib/libhakios-tweaks.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-tweaks.dylib" "$RN/../components/tweaks/inject_tweaks.c"
# ... and a tweak to check that path with (components/tweaks/tweak_test.c: Settings, hooked through ElleKit)
$DYN -dynamiclib -install_name /var/jb/usr/lib/TweakInject/hakios-tweaktest.dylib -lobjc -o "$O/hakios-tweaktest.dylib" "$RN/../components/tweaks/tweak_test.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-console.dylib -o "$O/libhakios-console.dylib" "$RN/userland/console_log.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-poster.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-poster.dylib" "$RN/../components/wallpaper/inject_poster.c"
# (2026-11-27) the wallpaper editor's host side, said: Settings' PRUISModalController, SpringBoard's poster editing overlay,
# the hosted scene's layers and context ids (components/wallpaper/inject_posterhost.c; log only)
# (2026-11-28) the gallery's tile requests in PosterBoard, counted; captures do not wait for widgets (inject_gallerytrace.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-gallerytrace.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-gallerytrace.dylib" "$RN/../components/wallpaper/inject_gallerytrace.c"
# (2026-11-28) poster snapshots as PNG, not ATX (components/wallpaper/inject_snapformat.c): the gallery's tiles
$DYN -dynamiclib -install_name /hakios/lib/libhakios-snapformat.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-snapformat.dylib" "$RN/../components/wallpaper/inject_snapformat.c"
# (2026-12-17) a wallpaper made from a photo is saved: HEIC (no HEVC encoder here) written as PNG in PosterBoard and the
# Photos wallpaper maker (components/wallpaper/inject_heicpng.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-heicpng.dylib -framework CoreFoundation -framework ImageIO -o "$O/libhakios-heicpng.dylib" "$RN/../components/wallpaper/inject_heicpng.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-posterhost.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-posterhost.dylib" "$RN/../components/wallpaper/inject_posterhost.c"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-wallpaper.dylib -framework Foundation -framework QuartzCore -framework CoreGraphics -lobjc -o "$O/libhakios-wallpaper.dylib" "$RN/../components/wallpaper/inject_wallpaper.m"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-backlight.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-backlight.dylib" "$RN/../components/brightness/inject_backlight.c"
# the flashlight and the camera in cameracaptured, iOS 27's camera daemon: the kernel's /dev/hakios-torch and
# /dev/hakios-camera (components/camera/src/inject_capture.c; the capture device and its picture processor are 16.5's,
# components/camera/src/camera_device.c and camera_isp.c, with the iPhone 11's formats: HAKIOS_IOS27)
# (2026-12-01) + gpu_isp.c: the preview made on the GPU (its kernel's metallib in gisp_metallib.h, work/gpuisp/mk-kernel.sh)
$DYN -O2 -DHAKIOS_IOS27 -I"$RN/../components/camera/src" -I"$RN/.." -dynamiclib -install_name /hakios/lib/libhakios-capture.dylib -framework CoreFoundation \
	-framework CoreMedia -framework CoreVideo -framework IOSurface -framework Metal -lobjc -o "$O/libhakios-capture.dylib" \
	"$RN/../components/camera/src/inject_capture.c" "$RN/../components/camera/src/camera_device.c" "$RN/../components/camera/src/camera_isp.c" \
	"$RN/../components/camera/src/gpu_isp.c"
# (2026-12-01) our pages inside the App Store app (components/store/storepages.m): Apple's tab bar, our catalog + installer
$DYN -O2 -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-storepages.dylib -framework Foundation -framework UIKit -framework CoreGraphics -framework QuartzCore \
	-lobjc -o "$O/libhakios-storepages.dylib" "$RN/../components/store/storepages.m"
# (2026-12-01) software H.264 + HEVC for VideoToolbox: FFmpeg's decoders registered with VTRegisterVideoDecoder
# (components/video/src/videodec.c; the static FFmpeg of external/ffmpeg/build.sh)
FFP=${FFMPEG_PREFIX:-${EXT:-$XNUDEPS/external}/ffmpeg/prefix}   # (external/ffmpeg/build.sh)
if [ -f "$FFP/lib/libavcodec.a" ]; then
	$DYN -O2 -DHAKIOS_IOS27 -dynamiclib -install_name /hakios/lib/libhakios-videodec.dylib -I"$FFP/include" \
		-framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework AudioToolbox -lobjc \
		-Wl,-U,_VTRegisterVideoDecoder -Wl,-U,_VTVideoDecoderGetClassID -Wl,-U,_VTDecoderSessionGetPixelBufferPool \
		-Wl,-U,_VTDecoderSessionSetPixelBufferAttributes -Wl,-U,_VTDecoderSessionEmitDecodedFrame \
		-Wl,-U,_CMDerivedObjectCreate -Wl,-U,_CMBaseObjectGetDerivedStorage -framework IOSurface \
		-o "$O/libhakios-videodec.dylib" "$RN/../components/video/src/videodec.c" "$RN/../components/video/src/vtparavirt.c" \
		"$FFP/lib/libavcodec.a" "$FFP/lib/libavutil.a" -lm
fi
# locationd's Mescal signer given up before it waits on fairplayd for good (components/location/inject_locationd.c)
$DYN -dynamiclib -install_name /hakios/lib/liblocationd-silo.dylib -lobjc -o "$O/liblocationd-silo.dylib" "$RN/../components/location/inject_locationd.c"
# (12-08) wifid: Wallet's Wi-Fi passes answered as none without passd, which never answers here and held auto-join (components/wifi/inject_wifid.c)
$DYN -dynamiclib -install_name /hakios/lib/libhakios-wifid.dylib -lobjc -o "$O/libhakios-wifid.dylib" "$RN/../components/wifi/inject_wifid.c"
# the brightness slider and Auto-Brightness to the kernel's hw.backlight (any device: components/brightness/inject_brightness.c)
$DYN -fblocks -dynamiclib -install_name /hakios/lib/libhakios-brightness.dylib -framework CoreFoundation -lobjc -o "$O/libhakios-brightness.dylib" "$RN/../components/brightness/inject_brightness.c"
# (11-26, r7-files) Files: no crash on a missing boot volume node, and why it is missing (components/files/inject_files.mm)
# (ios-hyper) the document icons: drawn by gen-doc-pages.py, or DOC_PAGES_H=FILE (a picture of your own, never published)
mkdir -p "$OBJ/files-gen"
if [ -n "${DOC_PAGES_H:-}" ]; then cp "$DOC_PAGES_H" "$OBJ/files-gen/doc_pages.h"
else python3 "$RN/../components/files/gen-doc-pages.py" "$OBJ/files-gen/doc_pages.h"; fi
$DYN -I"$OBJ/files-gen" -fno-exceptions -fno-rtti -fobjc-weak -dynamiclib -install_name /hakios/lib/libhakios-files.dylib -framework Foundation \
	-framework CoreFoundation -framework UIKit -framework QuickLookThumbnailing -framework CoreGraphics -lobjc -o "$O/libhakios-files.dylib" \
	"$RN/../components/files/inject_files.mm" "$RN/../components/files/trash_view.m" "$RN/../components/files/trash_screen.m"
# (2026-11-28, DIAGNOSTIC) Files' Recently Deleted: every trash / remove call and its end, in Files and fileproviderd
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-trashprobe.dylib -framework Foundation -lobjc -o "$O/libhakios-trashprobe.dylib" "$RN/../components/files/inject_trashprobe.m"
# (ios-hyper) the libraries added after the first generation, with the options they are built with on the phone
$DYN -dynamiclib -install_name /hakios/lib/libhakios-assistantd.dylib -o "$O/libhakios-assistantd.dylib" "$RN/../components/siri/inject_assistantd.c"
# (ios-hyper) the speaker chains: Apple's N104 files from YOUR unpacked IPSW, edited by mktune.py (never in the repository)
mkdir -p "$OBJ/audiotune-gen"
python3 -I "$RN/../components/audiotune/mktune.py" "$IOS/rootfs/Library/Audio/Tunings/N104/VAD" "$OBJ/audiotune-gen/audiotune_files.h"
$DYN -O2 -I"$OBJ/audiotune-gen" -dynamiclib -install_name /hakios/lib/libhakios-audiotune.dylib -o "$O/libhakios-audiotune.dylib" "$RN/../components/audiotune/inject_audiotune.c"
$DYN -O2 -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-calls.dylib -framework Foundation -lobjc -o "$O/libhakios-calls.dylib" "$RN/../components/calls/inject_calls.m"
$DYN -O2 -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-spotlight.dylib -framework Foundation -lobjc -o "$O/libhakios-spotlight.dylib" "$RN/../components/spotlight/inject_spotlight.m"
$DYN -dynamiclib -fobjc-arc -framework Foundation -framework CoreMotion -framework CoreLocation -lobjc -install_name /hakios/lib/libhakios-motion.dylib -o "$O/libhakios-motion.dylib" "$RN/../components/sensors/motion.m"
$DYN -dynamiclib -fobjc-arc -framework Foundation -lobjc -install_name /hakios/lib/libhakios-crashlog.dylib -o "$O/libhakios-crashlog.dylib" "$RN/../components/debug/crashlog.m"
$DYN -dynamiclib -install_name /hakios/lib/libhakios-oslog.dylib -o "$O/libhakios-oslog.dylib" "$RN/../components/debug/oslog_relaunch.c"
# (12-07) libstdc++.6 for PUBG Mobile: libc++ and libc++abi re-exported + the 28 old GNU C++ functions it binds
$DYN -x c++ -std=c++17 -dynamiclib -install_name /usr/lib/libstdc++.6.dylib -compatibility_version 7.0.0 \
	-current_version 104.1.0 -Wl,-reexport-lc++ -Wl,-reexport-lc++abi -o "$O/libstdc++.6.dylib" "$RN/../components/compat/stdcxx/gnu_compat.cpp"
# (plain arm64, not arm64e: it goes into ipatool and unfairplay, which are Go programs built for arm64)
FULLFSYNC_TMP=$(mktemp -d)
xnu-clang -target arm64-apple-ios16.0 -isysroot "$SDK" --ld-path="$DARWIN_LD" -O2 -dynamiclib -install_name /hakios/lib/libhakios-fullfsync.dylib \
	-o "$FULLFSYNC_TMP/libhakios-fullfsync.dylib" "$RN/../components/store/fullfsync.c"
$DYN -fobjc-arc -dynamiclib -install_name /hakios/lib/libhakios-storeget.dylib -framework Foundation -framework UIKit -framework QuartzCore \
	-framework CoreGraphics -lobjc -o "$O/libhakios-storeget.dylib" "$RN/../components/store/hakios_get.m" "$RN/../components/store/hakios_account.m"
for f in "$O"/*.dylib "$O/HakiosAudio"; do
	# (ios-hyper) not ours to strip here: the plain arm64 fullfsync of an earlier run (made again below) and Turnip, which
	# external/turnip/build.sh puts in $OBJ finished -- a second run of this script found them here
	case $(basename "$f") in libhakios-fullfsync.dylib|libvulkan_freedreno.dylib) continue;; esac
	# (the video decoder runs on the phone as linked, not stripped: kept that way, the build the phone was tested with)
	[ "$(basename "$f")" = libhakios-videodec.dylib ] || pac_strip "$f"
	"$LDID" -S "$f"
	echo "  $(basename "$f"): $(file -b "$f" | cut -c1-60)"
done
"$LDID" -S "$FULLFSYNC_TMP/libhakios-fullfsync.dylib"
mv "$FULLFSYNC_TMP/libhakios-fullfsync.dylib" "$O/"; rmdir "$FULLFSYNC_TMP"
