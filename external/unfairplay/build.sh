#!/bin/bash
# external/unfairplay/build.sh: unfairplay for the phone (decrypts what ipatool downloaded, so the app runs without
# FairPlay; run by components/installer/installerd.m), built on Linux for ios/arm64
#   -> $OBJ/system-extra/usr/local/bin/unfairplay (darwin/tools/mkimage26.py SYSTEM_EXTRA)
#
# Sources (fetched): https://github.com/DrWhax/unfairplay at ff1743a (MIT), with unfairplay-ff1743a.patch: its "macOS and
# Linux only" check also accepts ios (it guards private-state file permissions; iOS is Darwin, the same model).
# It needs, on the phone, a key file made once on the owner's Apple-silicon Mac (unfairplay export-enrollment):
# see the guide.
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/unfairplay
ext_need sdk ldid git go
[ -x "$DARWIN_LD" ] || ext_die "no ld64 at $DARWIN_LD (theos' toolchain, or DARWIN_LD=FILE)"
W=$EXT/unfairplay
mkdir -p "$W" "$OBJ/system-extra/usr/local/bin"
ext_git https://github.com/DrWhax/unfairplay.git ff1743a2983a81f4b4f6dcd0742786b92f4bc524 "$W/src" "$HERE/unfairplay-ff1743a.patch"
cat > "$W/cc-ios" <<EOF
#!/bin/sh
exec xnu-clang -target arm64-apple-ios16.0 -isysroot "$SDK" -Qunused-arguments --ld-path="$DARWIN_LD" "\$@"
EOF
chmod +x "$W/cc-ios"
OUT=$OBJ/system-extra/usr/local/bin/unfairplay
(cd "$W/src" && CGO_ENABLED=1 GOOS=ios GOARCH=arm64 CC="$W/cc-ios" go build -trimpath -ldflags='-s -w' -o "$OUT" ./cmd/unfairplay) ||
	ext_die "go build failed"
"$LDID" -Cadhoc -S "$OUT"
chmod 755 "$OUT"
echo "  unfairplay: $OUT ($(stat -c %s "$OUT") bytes)"
