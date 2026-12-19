#!/bin/bash
# ios-hyper-build.sh: everything for YOUR Xiaomi 17 Pro Max (popsicle) from three things you have:
#
#   IPSW=FILE         Apple's iOS 27.0 (24A437) for the iPhone 11, iPhone12,1_27.0_24A437_Restore.ipsw
#   PHONE_PULL=DIR    what tools/ios-hyper/phone/pull-phone.sh copied off your phone (in HyperOS)
#   (and an internet connection: the outside projects are fetched at pinned versions, external/README.md)
#
# Put them in ios-hyper.conf beside this script (KEY=VALUE lines; never published) or in the environment. Optional:
#   WORK=DIR          where everything goes (default: build/ios-hyper here)
#   THEOS=DIR         theos, with sdks/iPhoneOS16.5.sdk (default ~/theos)
#   IPSW16=FILE       an iOS 16.5 (20F66) iPhone X IPSW already on disk (else Face ID's 4 models come from Apple's server)
#   BOOT_ARGS_EXTRA   more boot arguments (the line is limited to ~500 characters)
#   LANGUAGES         iOS's languages (default "en zh": English and Chinese, with the Chinese keyboards); codes such as
#                     "en zh ja ko", or "all" for every language (about 3 GB more)
#   STEP=NAME         run from that step on (steps below); ONLY=NAME: that step alone
#
# What comes out, in $WORK/out:
#   system27.apfs     the iOS system image  -> tools/ios-hyper/phone/install-system.sh (first install, into a DSU)
#   boot_b-avb.img    the boot menu + iOS   -> tools/ios-hyper/phone/ios-hyper-setup.sh (slot b), Documentation guide
#   test-boot.img     the same, to try from RAM first: fastboot boot test-boot.img (Xiaomi's fastboot)
# Nothing here writes to the phone. Everything made from your phone and from Apple's files stays in $WORK.
set -euo pipefail
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
[ -f "$REPO/ios-hyper.conf" ] && { set -a; . "$REPO/ios-hyper.conf"; set +a; }
WORK=${WORK:-$REPO/build/ios-hyper}
export IOS=${IOS:-$WORK/ios27}
export OBJ=${OBJ:-$IOS/obj}
export THEOS=${THEOS:-$HOME/theos}
PHONE=$WORK/phone
B=$WORK/boot
OUT=$WORK/out
STEPS="check fetch-uefi phone identity unpack wifi kernel dyld ffmpeg libraries external small jb system uefi loader boot"
die() { echo "ios-hyper-build: $*" >&2; exit 1; }
say() { echo; echo "=== ios-hyper-build: $*"; }
mkdir -p "$WORK" "$B" "$OUT"
LOG=$WORK/build.log

# the outside projects' build folders and the kernel's tree: kernel/env.sh's places (beside the repository)
XNUDEPS=$(bash -c "source '$REPO/kernel/env.sh' > /dev/null 2>&1; echo \"\$XNUDEPS\"")
XNU_SRC=$(bash -c "source '$REPO/kernel/env.sh' > /dev/null 2>&1; echo \"\$XNU_SRC\"")
export EXT=${EXT:-$XNUDEPS/external}
export MU=${MU:-$EXT/Mu-Silicium}

run_step() {
	local step=$1
	if [ -n "${ONLY:-}" ]; then [ "$ONLY" = "$step" ] || return 0
	elif [ -n "${STEP:-}" ]; then
		case " $STEPS " in *" $STEP "*) ;; *) die "STEP=$STEP: no such step ($STEPS)";; esac
		[ "${started:-}" = 1 ] || [ "$STEP" = "$step" ] || return 0
		started=1
	fi
	say "$step"
	"step_$step"
}

step_check() {
	local missing=
	export PATH=$HOME/.cargo/bin:$PATH
	for t in git curl python3 make clang lld ld.lld zstd xz 7z unzip cmake ninja bison flex go cargo rustup \
		aarch64-linux-gnu-objcopy ipsw rsync; do
		command -v "$t" > /dev/null || missing="$missing $t"
	done
	[ -z "$missing" ] || die "missing tools:$missing (Documentation/ios-hyper-guide.md lists how to install them)"
	[ -d "$THEOS/sdks/iPhoneOS16.5.sdk" ] || die "no $THEOS/sdks/iPhoneOS16.5.sdk (theos + https://github.com/theos/sdks)"
	[ -x "$THEOS/toolchain/linux/iphone/bin/ld" ] || die "no theos toolchain in $THEOS/toolchain/linux/iphone (theos' installer)"
	[ -n "${IPSW:-}" ] && [ -f "$IPSW" ] || [ -f "$IOS/BuildManifest.plist" ] || die "IPSW=FILE: Apple's iOS 27.0 (24A437) iPhone12,1 IPSW"
	[ -n "${PHONE_PULL:-}" ] && [ -d "$PHONE_PULL/partitions" ] || [ -f "$PHONE/.done" ] ||
		die "PHONE_PULL=DIR: tools/ios-hyper/phone/pull-phone.sh DIR, with your phone in HyperOS"
	echo "tools, theos, inputs: fine"
}

step_fetch-uefi() { bash "$REPO/uefi/build.sh" --fetch; }

step_phone() {
	[ -f "$PHONE/.done" ] && { echo "already arranged ($PHONE)"; return; }
	rm -rf "$PHONE"
	BINARIES=$MU/Binaries python3 -I "$REPO/tools/ios-hyper/phone/arrange-phone-files.py" "$PHONE_PULL" "$PHONE"
	touch "$PHONE/.done"
}

step_identity() {
	SEED=$(python3 "$REPO/tools/identity.py" popsicle | sed -n 's/^identity=//p' | head -1)
	[ -n "$SEED" ] || die "tools/identity.py gave no seed"
	echo "this phone's identity seed is kept in ~/.config/hakios/identity/popsicle (your phone's own: never share it)"
}

step_unpack() {
	if [ ! -f "$IOS/BuildManifest.plist" ]; then
		bash "$REPO/darwin/tools/unpack.sh" "$IPSW" "$IOS"
	fi
	python3 -c "import plistlib, sys
m = plistlib.load(open(sys.argv[1], 'rb'))
assert m.get('ProductBuildVersion') == '24A437' and 'iPhone12,1' in m.get('SupportedProductTypes', []), \
    'not iOS 27.0 (24A437) for the iPhone 11: ' + str(m.get('ProductBuildVersion'))" "$IOS/BuildManifest.plist" ||
		die "$IOS holds another IPSW: this port is made for iOS 27.0 (24A437), iPhone12,1"
	echo "iOS 27.0 (24A437) unpacked in $IOS"
}

# the Wi-Fi radio's runtime (Linux's ath12k on UniXNU's Ath12kWifi): an object the kernel links (kernel/build.sh PEACH_OBJECT)
step_wifi() { THEOS=$THEOS bash "$REPO/external/ath12k/build.sh"; }

# FFmpeg's video decoders, for the video library inj26.sh makes
step_ffmpeg() { bash "$REPO/external/ffmpeg/build.sh"; }

step_kernel() {
	# this phone's audio graphs (out of its calibration database) and firmware: into the tree, never published
	cp "$PHONE"/audio/sm8850_adsp_*.h "$REPO/drivers/board/"
	rm -rf "$REPO/firmware/popsicle/fw"; mkdir -p "$REPO/firmware/popsicle"
	cp -r "$PHONE/fw" "$REPO/firmware/popsicle/fw"
	[ -f "$EXT/ath12k/out/ath12k.o" ] || die "no Wi-Fi runtime ($EXT/ath12k/out/ath12k.o): STEP=wifi"
	DARWIN_SDK=$THEOS/sdks/iPhoneOS16.5.sdk PEACH_OBJECT=$EXT/ath12k/out/ath12k.o PATH=$HOME/.cargo/bin:$PATH \
		bash "$REPO/kernel/build.sh"
	cp -L "$XNU_SRC/BUILD/obj/mach.development.bcm2837" "$B/kernel"
	echo "kernel: $B/kernel"
}

step_dyld() {
	[ -d "$IOS/dyld-strip" ] && { echo "already made ($IOS/dyld-strip)"; return; }
	# (pacstrip: darwin/userland/env.sh makes it when it is missing)
	bash -c "source '$REPO/darwin/userland/env.sh' > /dev/null" || die "darwin/userland/env.sh failed (pacstrip needs libcrypto: sudo apt install libssl-dev)"
	rm -rf "$IOS/dyld-strip.new"; mkdir -p "$IOS/dyld-strip.new"
	"$REPO/arch/arm64/tools/pacstrip" cache "$IOS/dyld-strip.new" "$IOS"/dyld/dyld_shared_cache_arm64e "$IOS"/dyld/dyld_shared_cache_arm64e.[0-9]* > /dev/null
	# (iOS 27.0 24A437's corecrypto FIPS value pair, "In variable" / "MAC generated": with it, the stripped cache is byte
	# for byte the one the developer's phone runs)
	python3 -I "$REPO/darwin/tools/fips26.py" "$IOS/dyld-strip.new" \
		95D6FCE4016D67584F802F33BDA7BA15A15FBDF92A0BAB2E94C36DF5EA664136 \
		9D12D07C22A54CA68163D38D95393F8F7F3D98A23360B5FF77433E49FF276BC2
	mv "$IOS/dyld-strip.new" "$IOS/dyld-strip"
}

step_libraries() { bash "$REPO/darwin/userland/inj26.sh"; }

step_external() {
	for r in external/turnip/build.sh external/metal2vulkan/build.sh darwin/userland/metal27.sh external/osmesa/build.sh \
		darwin/userland/opengl27.sh external/procursus/build.sh external/ipatool/build.sh external/unfairplay/build.sh \
		external/sapd/build.sh external/faceid/build.sh; do
		echo "--- $r"
		bash "$REPO/$r"
	done
}

step_small() {
	BOARD=popsicle SHARE=1 SENSORS_PACK=$PHONE/sensors.pack VOICE_CAL=$PHONE/audio/voice-cal.bin \
		bash "$REPO/darwin/userland/root26-darwin.sh"
	cp "$IOS/root26-darwin.apfs" "$B/root.apfs"
	cp "$IOS/flashboot.apfs" "$B/flashboot.apfs"
}

step_jb() {
	[ -d "$REPO/components/tweaks/jb/root/var/jb" ] && { echo "already made (components/tweaks/jb)"; return; }
	bash "$REPO/components/tweaks/tools/mk-jb.sh"
}

step_system() {
	LAUNCHDAEMONS=$IOS/jobs26 METAL=1 MODEM_FW=$PHONE/fw-system BOARD=popsicle FACEID_V165=$EXT/faceid/Vision.framework \
		SYSTEM_EXTRA=$OBJ/system-extra python3 "$REPO/darwin/tools/mkimage26.py" --prune --metal "$OUT/system27.apfs"
}

step_uefi() { bash "$REPO/uefi/build.sh" "$PHONE" "$B/SILICIUM_UEFI.fd"; }

step_loader() {
	(cd "$REPO/arch/arm64/boot" && LOADER_CFLAGS=-DPAYLOAD_BASE=0xE0600000ULL LOADER_BASE=0xE8000000 bash ./build.sh)
	python3 "$REPO/arch/arm64/boot/mkpayload.py" -o "$B/payload.bin" loader.efi="$REPO/arch/arm64/boot/loader.efi" \
		--menu 0f100000:101:0 --autoboot boot_b --usb
}

step_boot() {
	[ -n "${SEED:-}" ] || step_identity > /dev/null
	# CORES=8: the kernel has core 0 too and the storage to itself (c8=12; the loader reads ufs_native=1). Nothing resets
	# a hang then (hold Power for 15 s), and there is no live log over USB: 7 cores, the loader on core 0, unless asked
	local cores="bootcpu=1 cpus=7" storage=""
	case "${CORES:-7}" in
	7) ;;
	8) cores="cpus=8" storage=" ufs_native=1 c8=12 ufs_ah8=5000" ;;
	*) die "CORES=${CORES}: 7 or 8" ;;
	esac
	local line="loader_return_after=0 sb_delay=8 $cores torch=3 cam=5 island=2868 buttons=1 identity=$SEED"
	line="$line ufs=2 ufs_write=1$storage untethered=1 spk_gain=20 ${BOOT_ARGS_EXTRA:-}"
	[ ${#line} -le 500 ] || die "the boot line is ${#line} characters: the loader refuses more than ~525"
	python3 "$REPO/tools/ios-hyper/mkbase.py" --mu "$MU" --fd "$B/SILICIUM_UEFI.fd" --dtb "$PHONE/uefi/popsicle.dtb" \
		--payload "$B/payload.bin" -o "$B/base.img"
	python3 "$REPO/tools/ios-hyper/mkrecovery.py" --base "$B/base.img" --fd "$B/SILICIUM_UEFI.fd" --max 100663296 \
		--loader-payload "$B/payload.bin" --kernel "$B/kernel" --root "$B/root.apfs" --resident "$B/flashboot.apfs" \
		--cmdline "$line" --label "ios-hyper $(date +%Y-%m-%d)" -o "$B/boot_b.img"
	python3 "$REPO/tools/ios-hyper/checkrecovery.py" "$B/boot_b.img" | tail -2
	python3 "$REPO/tools/ios-hyper/mkavbfooter.py" "$B/boot_b.img" --stock-vbmeta "$PHONE/boot_a-vbmeta.bin" -o "$OUT/boot_b-avb.img"
	python3 - "$OUT/boot_b-avb.img" "$OUT/test-boot.img" <<'PY'
import struct, sys
d = open(sys.argv[1], 'rb').read()
ks, rs = struct.unpack_from('<II', d, 8)
up = lambda n: (n + 4095) // 4096 * 4096
open(sys.argv[2], 'wb').write(d[:4096 + up(ks) + up(rs)])
PY
	(cd "$OUT" && sha256sum system27.apfs boot_b-avb.img test-boot.img 2>/dev/null | tee SHA256SUMS)
}

{
	echo "ios-hyper-build $(date '+%F %T'): WORK=$WORK"
	for s in $STEPS; do run_step "$s"; done
	say "done"
	echo "Next (Documentation/ios-hyper-guide.md): try $OUT/test-boot.img from RAM, then install-system.sh + ios-hyper-setup.sh."
} 2>&1 | tee -a "$LOG"
exit "${PIPESTATUS[0]}"
