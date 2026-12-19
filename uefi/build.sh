#!/bin/bash
# uefi/build.sh PHONE OUT.fd: the phone's UEFI (Project Silicium's Mu-Silicium with this port's popsiclePkg), the firmware
# volume the boot image starts: SILICIUM_UEFI.fd -> OUT.fd
#
#   PHONE   what tools/ios-hyper/phone/arrange-phone-files.py made from YOUR phone: PHONE/uefi/Binaries/popsicle (the
#           phone's own UEFI drivers with this port's patches) and PHONE/uefi/popsicle.dtb (its device tree)
#   MU      where Mu-Silicium is fetched and built (default: $XNUDEPS/external/Mu-Silicium, or ./build/Mu-Silicium)
#
# Sources (fetched): https://github.com/Project-Silicium/Mu-Silicium at the commit of uefi/BASE.txt with its submodules
# at the commits that commit records (mu_basecore, mu_plus, mu_oem_sample, Silicium's Device-Binaries and ACPI, openssl),
# uefi/patches/mu-silicium.patch (the XNU loader hook: BootShim's payload copy, Sec, BootManager, XnuLoader,
# popsicle.toml) and mu-basecore.patch; uefi/popsiclePkg (this port's device package). From Silicium's Device-Binaries:
# the OnePlus 15's UFSDxe.patched.efi, the one UFS driver that sees this phone's storage (the phone's own crashes).
# Built DEBUG: Silicium's RELEASE build of this package shows no storage; the debug text is drawn off the screen
# (popsiclePkg/Library/SilentFrameBufferSerialPortLib). Needs: git, python3 with venv, clang, lld, aarch64-linux-gnu
# binutils (Ubuntu: clang lld binutils-aarch64-linux-gnu), make, nasm/acpica are not needed on ARM64.
set -euo pipefail
# uefi/build.sh --fetch: only Mu-Silicium fetched and patched (arrange-phone-files.py needs its Binaries: OnePlus' patches)
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
die() { echo "uefi/build.sh: $*" >&2; exit 1; }
FETCH_ONLY=0
if [ "${1:-}" = --fetch ]; then
	FETCH_ONLY=1
else
	PHONE=${1:?usage: uefi/build.sh PHONE OUT.fd  |  uefi/build.sh --fetch}
	OUT=${2:?usage: uefi/build.sh PHONE OUT.fd}
fi
for t in git python3 clang aarch64-linux-gnu-objcopy make; do command -v $t > /dev/null || die "no $t (sudo apt install git python3-venv clang lld binutils-aarch64-linux-gnu make)"; done
[ $FETCH_ONLY = 1 ] || { [ -d "$PHONE/uefi/Binaries/popsicle/QcomPkg" ] && [ -f "$PHONE/uefi/popsicle.dtb" ]; } ||
	die "no $PHONE/uefi/{Binaries/popsicle,popsicle.dtb}: tools/ios-hyper/phone/arrange-phone-files.py makes them"
if [ -z "${MU:-}" ]; then
	if [ -n "${XNUDEPS:-}" ]; then MU=$XNUDEPS/external/Mu-Silicium; else MU=$(cd "$HERE/.." && pwd)/build/Mu-Silicium; fi
fi
PIN=$(awk '$1 == "Mu-Silicium" {print $3}' "$HERE/BASE.txt")
[ -n "$PIN" ] || die "no Mu-Silicium commit in uefi/BASE.txt"

# --- Mu-Silicium at its commit, with the submodules it records, patched once (a stamp beside the tree)
STAMP=$MU.patched
SUM=$( { echo "$PIN"; sha256sum "$HERE"/patches/*.patch; } | sha256sum | cut -c1-16)
if [ ! -f "$STAMP" ] || [ "$(cat "$STAMP")" != "$SUM" ]; then
	if [ ! -d "$MU/.git" ]; then
		echo "  fetching Mu-Silicium and its submodules (a few GB, once)"
		git clone -q --filter=blob:none https://github.com/Project-Silicium/Mu-Silicium.git "$MU" || die "could not clone Mu-Silicium"
	fi
	git -C "$MU" -c advice.detachedHead=false checkout -q -f "$PIN"
	git -C "$MU" submodule -q foreach --recursive 'git checkout -q -f . && git clean -q -fdx' 2>/dev/null || true
	git -C "$MU" clean -q -fdx -e Build -e .venv
	# --checkout: OpenSSL's .gitmodules asks for "update = rebase" on gost-engine, and a rebase refuses a submodule left with
	# changes by an interrupted fetch ("Please commit your changes or stash them ... Unable to rebase", issue #13); a checkout
	# puts every submodule at the commit its parent records, as --force means.
	git -C "$MU" submodule -q update --init --recursive --force --checkout || die "could not fetch Mu-Silicium's submodules"
	while read -r path commit; do
		[ "$(git -C "$MU/$path" rev-parse HEAD)" = "$commit" ] || die "$path is not at $commit (uefi/BASE.txt)"
	done < <(awk '$1 == "submodule" {print $2, $3}' "$HERE/BASE.txt")
	git -C "$MU" apply "$HERE/patches/mu-silicium.patch" || die "mu-silicium.patch does not apply"
	git -C "$MU/Mu_Basecore" apply "$HERE/patches/mu-basecore.patch" || die "mu-basecore.patch does not apply"
	echo "$SUM" > "$STAMP"
fi
[ $FETCH_ONLY = 0 ] || { echo "  Mu-Silicium: $MU (at $PIN, patched)"; exit 0; }

# --- this port's package, the phone's drivers and device tree, Silicium's UFS driver
rm -rf "$MU/Platforms/Xiaomi/popsiclePkg" "$MU/Binaries/popsicle"
mkdir -p "$MU/Platforms/Xiaomi"
cp -r "$HERE/popsiclePkg" "$MU/Platforms/Xiaomi/popsiclePkg"
cp -r "$PHONE/uefi/Binaries/popsicle" "$MU/Binaries/popsicle"
UFS=$MU/Binaries/infiniti/QcomPkg/Drivers/UFSDxe/UFSDxe.patched.efi
[ "$(sha1sum < "$UFS" | cut -c1-40)" = 2ce588293a38ec1cd365234b74dd0b2566c94b71 ] || die "$UFS is not the UFS driver this phone needs"
cp "$UFS" "$MU/Platforms/Xiaomi/popsiclePkg/Binaries/UFSDxe/UFSDxe.efi"
cp "$PHONE/uefi/popsicle.dtb" "$MU/Platforms/Xiaomi/popsiclePkg/FdtBlob/popsicle.dtb"

# --- diagnosis only (never for a phone's everyday image), when the screen stays black before the boot menu:
#   UEFI_DIAG=sec  the very first UEFI code paints the screen white, waits 10 s and restarts the phone (SiliciumPkg's
#                  Sec.c POPSICLE_SEC_PROBE): white = the UEFI starts; black = it is never reached
#   UEFI_DIAG=log  the UEFI's debug log drawn ON the screen (Silicium's FrameBufferSerialPortLib), 30 ms a line: its last
#                  lines show where it stops
DSC=$MU/Platforms/Xiaomi/popsiclePkg/popsicle.dsc
case "${UEFI_DIAG:-}" in
"") ;;
sec)
	sed -i 's|^  #\*_\*_AARCH64_CC_FLAGS = -DPOPSICLE_SEC_PROBE=1|  *_*_AARCH64_CC_FLAGS = -DPOPSICLE_SEC_PROBE=1|' "$DSC"
	grep -q '^  \*_\*_AARCH64_CC_FLAGS = -DPOPSICLE_SEC_PROBE=1' "$DSC" || die "UEFI_DIAG=sec: the probe line is not in $DSC"
	echo "  UEFI_DIAG=sec: white screen for 10 s, then a restart (a diagnosis build, not for everyday use)";;
log)
	sed -i 's#^  SerialPortLib|popsiclePkg/Library/SilentFrameBufferSerialPortLib/SilentFrameBufferSerialPortLib.inf#  SerialPortLib|SiliciumPkg/Library/FrameBufferSerialPortLib/FrameBufferSerialPortLib.inf#' "$DSC"
	sed -i 's#PcdFrameBufferDelay|1000 #PcdFrameBufferDelay|30000#' "$DSC"
	grep -q 'SiliciumPkg/Library/FrameBufferSerialPortLib' "$DSC" && grep -q 'PcdFrameBufferDelay|30000' "$DSC" ||
		die "UEFI_DIAG=log: could not switch the log onto the screen in $DSC"
	echo "  UEFI_DIAG=log: the UEFI's log on the screen, 30 ms a line (a diagnosis build, not for everyday use)";;
*) die "UEFI_DIAG=$UEFI_DIAG: sec or log";;
esac
mkdir -p "$MU/Resources/DTBs"
cp "$PHONE/uefi/popsicle.dtb" "$MU/Resources/DTBs/popsicle.dtb"

# --- Silicium's build, in its own Python environment
if [ ! -x "$MU/.venv/bin/python3" ]; then
	python3 -m venv "$MU/.venv" || die "python3 -m venv failed (sudo apt install python3-venv)"
	"$MU/.venv/bin/pip" -q install -r "$MU/pip-requirements.txt" || die "pip could not install Mu-Silicium's requirements"
fi
# nasm: stuart gets it with NuGet under Mono, which on Ubuntu 26.04 refuses the server's certificate (issue #12). Fetched here
# instead, checked, and put into NuGet's own package folder, where stuart looks first.
NASM=20016.1.1
NASM_SHA=534b21331f70f13c14c03e08bc29968fbe4c5b1219bbcf4b777c4ff158b9e584
NASM_URL=https://pkgs.dev.azure.com/projectmu/622a787f-4403-4c43-b89f-e6634fa4b4a3/_packaging/d63724fd-115e-4847-b165-b57320974fce/nuget/v3/flat2
NASM_DIR=${NUGET_PACKAGES:-$HOME/.nuget/packages}/mu_nasm/$NASM
command -v mono > /dev/null || die "no mono (sudo apt install mono-devel)"
if [ ! -d "$NASM_DIR/mu_nasm" ]; then
	rm -rf "$NASM_DIR.new"; mkdir -p "$NASM_DIR.new"
	curl -fsSL --retry 5 -o "$NASM_DIR.new/mu_nasm.nupkg" "$NASM_URL/mu_nasm/$NASM/mu_nasm.$NASM.nupkg" || die "could not download mu_nasm"
	echo "$NASM_SHA  $NASM_DIR.new/mu_nasm.nupkg" | sha256sum -c --quiet || die "mu_nasm is not the expected file (checksum)"
	unzip -q "$NASM_DIR.new/mu_nasm.nupkg" 'mu_nasm/*' -d "$NASM_DIR.new" || die "could not unpack mu_nasm"
	chmod +x "$NASM_DIR".new/mu_nasm/Linux-*/*      # (the package carries no execute permission)
	rm -rf "$NASM_DIR"; mv "$NASM_DIR.new" "$NASM_DIR"
fi
# (the tools stuart fetches -- BaseTools, nasm, the crypto binaries -- are brought up to date first: they remember the
# folder they were fetched into, and a moved tree refuses them otherwise)
(cd "$MU" && CLANGPDB_AARCH64_PREFIX=aarch64-linux-gnu- "$MU/.venv/bin/python3" Platforms/Xiaomi/popsiclePkg/DeviceBuild.py \
	--update -t DEBUG > "$MU/update-popsicle.log" 2>&1) || { tail -25 "$MU/update-popsicle.log"; die "stuart update failed ($MU/update-popsicle.log)"; }
(cd "$MU" && CLANGPDB_AARCH64_PREFIX=aarch64-linux-gnu- "$MU/.venv/bin/python3" build_uefi.py -d popsicle -r DEBUG \
	> "$MU/build-popsicle.log" 2>&1) || { tail -25 "$MU/build-popsicle.log"; die "the UEFI build failed ($MU/build-popsicle.log)"; }
FD=$MU/Build/popsiclePkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd
[ "$(stat -c %s "$FD")" = $((0x300000)) ] || die "$FD is not 3 MB"
mkdir -p "$(dirname "$OUT")"
cp "$FD" "$OUT"
echo "  UEFI: $OUT ($(stat -c %s "$OUT") bytes)"
