#!/bin/bash
# external/procursus/build.sh: an ldid for iOS 27's built-in installer (components/installer/installerd.m signs every
# Mach-O of an IPA ad hoc: dyld refuses an embedded framework with NO signature, although the kernel takes any). iOS 27
# has no /var/jb, so Procursus' ldid (arm64) and the three libraries it needs are taken from their packages, ldid's
# rpath moved from /var/jb/usr/lib to /hakios/lib and ldid signed again with its own entitlements.
#   -> $OBJ/arm64-apps/{libcrypto.3,libiosexec.1,libplist-2.0.3}.dylib (root26-darwin.sh: /hakios/lib)
#   -> $OBJ/arm64-bin/ldid                                            (root26-darwin.sh: /hakios/bin)
#
# Sources (fetched): Procursus' rootless packages for iOS 15+ (https://apt.procurs.us, iphoneos-arm64-rootless/1800):
#   ldid 2.1.5-procursus7 (AGPL-3.0), libplist3 2.2.0+git20230130.4b50a5a (LGPL-2.1), libiosexec1 1.3.1 (BSD-2-Clause),
#   libssl3 3.2.1 (OpenSSL 3: Apache-2.0; libcrypto.3.dylib)
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
ext_need llvm ldid curl ar zstd xz
REPO=https://apt.procurs.us
POOL=pool/main/iphoneos-arm64-rootless/1800
D=$EXT/procursus
mkdir -p "$D" "$OBJ/arm64-apps" "$OBJ/arm64-bin"
# package file, SHA-256 (Procursus' Packages index), what is taken out of it
while read -r deb sum files; do
	ext_file "$REPO/$POOL/$deb" "$sum" "$D/$(basename "$deb")"
	x=$D/x-$(basename "$deb" .deb); rm -rf "$x"; mkdir -p "$x"
	(cd "$x" && ar x "$D/$(basename "$deb")")
	data=$(ls "$x"/data.tar.* | head -1)
	case $data in
		*.zst) zstd -dcq "$data" | tar -x -C "$x";;
		*.xz|*.lzma) xz -dc "$data" | tar -x -C "$x";;
		*.gz) tar -xzf "$data" -C "$x";;
		*) ext_die "$deb: no data archive";;
	esac
	for f in ${files//,/ }; do
		[ -e "$x/var/jb/$f" ] || ext_die "$deb has no /var/jb/$f"
		case $f in usr/bin/*) cp -L "$x/var/jb/$f" "$OBJ/arm64-bin/";; *) cp -L "$x/var/jb/$f" "$OBJ/arm64-apps/";; esac
	done
	rm -rf "$x"
done <<'EOF'
ldid/ldid_2.1.5-procursus7_iphoneos-arm64.deb a0cced42e3b04c72cd1fb340a3d8197cafa6929f449a5c63e7a18920688833d6 usr/bin/ldid
libplist/libplist3_2.2.0+git20230130.4b50a5a_iphoneos-arm64.deb 0cefd3bbb8b8fdd4df92f1ce09a137fa39d6496a22a3e252a5a9784ad3ff4f4f usr/lib/libplist-2.0.3.dylib
libiosexec/libiosexec1_1.3.1_iphoneos-arm64.deb 91f1b16dc69121ebca9bef020c91fcca8be6b9c7f9f2652b378530ecb0ea2fa6 usr/lib/libiosexec.1.dylib
openssl/libssl3_3.2.1_iphoneos-arm64.deb cea1b21c8f11c7bb7ca963dd115e837e8041298056695a32ca5ddb4190e17d75 usr/lib/libcrypto.3.dylib
EOF
L=$OBJ/arm64-bin/ldid
"$LDID" -e "$L" > "$L.ent" 2>/dev/null || true
"$LLVM/llvm-install-name-tool" -rpath /var/jb/usr/lib /hakios/lib "$L"
if [ -s "$L.ent" ]; then "$LDID" -S"$L.ent" "$L"; else "$LDID" -S "$L"; fi
rm -f "$L.ent"
echo "  ldid: rpath $("$LLVM/llvm-otool" -l "$L" | grep -A2 LC_RPATH | awk '/path/ {print $2}'), with libplist, libiosexec, libcrypto"
