#!/bin/bash
# external/sapd/build.sh: sapd, the App Store's on-phone SAP (Mescal) signer -- upstream HakiOS's tools/sapd (commit a5f7bae:
# main.go, cache.go.in, sapd-ent.plist, build-ios.sh and README.md here are upstream's files, unchanged)
#   -> $OBJ/system-extra/usr/local/sapd and usr/local/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/ (the four SAP
#      files) for darwin/tools/mkimage26.py SYSTEM_EXTRA; root26-darwin.sh STOREFRONT=1 starts it at boot
#      (libhakios-mescal in the App Store's processes asks it at 127.0.0.1:8099)
#
# Sources (fetched): ipatool v2.7.0 (MIT, Go module: its internal/sap engine), Unicorn 2.1.4 (x86 guest). Apple's four SAP
# files (CommerceKit, CommerceCore, CoreFP, CoreFP.icxs) are extracted from Apple's own software update ON THIS MACHINE
# by ipatool (build-ios.sh: go run ./cmd/sap-assets); they are Apple's and are never part of this repository.
# Then signed again as the phone's build was: ad hoc, with sapd-ent.plist.
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/sapd
ext_need sdk ldid go cmake ninja curl patch
[ -x "$DARWIN_LD" ] || ext_die "no ld64 at $DARWIN_LD (theos' toolchain, or DARWIN_LD=FILE)"
# build-ios.sh calls ldid by name. Only ldid goes on PATH: theos' folder also has an ld (Apple's ld64), which gcc and go
# would then take for this computer's own linker
if ! command -v ldid > /dev/null; then
	mkdir -p "$EXT/ldid-bin"
	ln -sf "$LDID" "$EXT/ldid-bin/ldid"
	PATH=$EXT/ldid-bin:$PATH; export PATH
fi
ext_file https://github.com/unicorn-engine/unicorn/archive/refs/tags/2.1.4.tar.gz \
	ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4 "$EXT/unicorn-2.1.4.tar.gz"
D=$EXT/sapd
rm -rf "$D"
SDK=$SDK LD64=$DARWIN_LD UNICORN_TARBALL=$EXT/unicorn-2.1.4.tar.gz sh "$HERE/build-ios.sh" "$D" > "$EXT/sapd.log" 2>&1 ||
	{ tail -20 "$EXT/sapd.log"; ext_die "upstream's build-ios.sh failed ($EXT/sapd.log)"; }
X=$OBJ/system-extra/usr/local
mkdir -p "$X/sapd-home/Library/Caches/ipatool/sap"
cp "$D/sapd-ios" "$X/sapd"
"$LDID" -Cadhoc -S"$HERE/sapd-ent.plist" "$X/sapd"
chmod 755 "$X/sapd"
rm -rf "$X/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2"
cp -R "$D/sap-cache/apple-assets-v2" "$X/sapd-home/Library/Caches/ipatool/sap/"
# readable by every user (sapd's job may run as another user than the one who owns them in the image)
chmod 755 "$X/sapd-home" "$X/sapd-home/Library" "$X/sapd-home/Library/Caches" "$X/sapd-home/Library/Caches/ipatool" \
	"$X/sapd-home/Library/Caches/ipatool/sap" "$X/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2"
chmod 644 "$X/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2"/*
echo "  sapd: $X/sapd ($(stat -c %s "$X/sapd") bytes) + Apple's SAP files ($(du -sh "$X/sapd-home" | cut -f1))"
