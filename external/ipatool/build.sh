#!/bin/bash
# external/ipatool/build.sh: ipatool for the phone (the App Store's GET: sign-in and download, run by
# components/installer/installerd.m), built on Linux for ios/arm64
#   -> $OBJ/system-extra/usr/local/bin/ipatool (darwin/tools/mkimage26.py SYSTEM_EXTRA: the system image's /usr/local/bin)
#
# Sources (fetched):
#   ipatool  https://github.com/majd/ipatool at 3b02b4c (MIT), with ipatool-3b02b4c.patch: the password from standard
#            input (--password-stdin; never on a command line, which ps shows), a fixed storefront map, one connection
#            per host and longer timeouts for the cellular link
#   Unicorn  2.1.4 (GPL-2.0), with ipatool's tools/patches/unicorn-ios.patch, built for an ARM64 guest: the official
#            iOS release builds an x86-only Unicorn, but ipatool 2.8's sign-in (anisette) runs ARM64 code
#   Go modules  at the versions of ipatool's go.sum
# Signed ad hoc as a platform binary with ipatool's entitlements + dynamic-codesigning (Unicorn's JIT).
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/ipatool
ext_need llvm sdk ldid git curl go cmake ninja patch python3
[ -x "$DARWIN_LD" ] || ext_die "no ld64 at $DARWIN_LD (theos' toolchain, or DARWIN_LD=FILE)"
case $(go env GOVERSION) in go1.26.8) ;; *) echo "  (Go $(go env GOVERSION); the phone's build used go1.26.8: same code, maybe not byte for byte)";; esac
W=${IPATOOL_BUILD:-$EXT/ipatool}      # (IPATOOL_BUILD: another build folder; its path ends up in the binary)
mkdir -p "$W" "$OBJ/system-extra/usr/local/bin"
EXT_GIT_HISTORY=1 ext_git https://github.com/majd/ipatool.git 3b02b4c55576562f2a55284cda9db9a4411d3067 "$W/src" "$HERE/ipatool-3b02b4c.patch"
ext_file https://github.com/unicorn-engine/unicorn/archive/refs/tags/2.1.4.tar.gz \
	ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4 "$EXT/unicorn-2.1.4.tar.gz"
rm -rf "$W/unicorn-2.1.4" "$W/uc-build"
tar -xzf "$EXT/unicorn-2.1.4.tar.gz" -C "$W"
patch -s -d "$W/unicorn-2.1.4" -p1 < "$W/src/tools/patches/unicorn-ios.patch"
for cc in clang clang++; do
	cat > "$W/$cc" <<EOF
#!/bin/sh
exec "$LLVM/$cc" -target arm64-apple-ios15.0 -isysroot "$SDK" -Qunused-arguments --ld-path="$DARWIN_LD" "\$@"
EOF
	chmod +x "$W/$cc"
done
cmake -S "$W/unicorn-2.1.4" -B "$W/uc-build" -G Ninja -DCMAKE_SYSTEM_NAME=Darwin -DCMAKE_SYSTEM_PROCESSOR=arm64 \
	-DCMAKE_OSX_SYSROOT="$SDK" -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 \
	-DCMAKE_C_COMPILER="$W/clang" -DCMAKE_CXX_COMPILER="$W/clang++" \
	-DCMAKE_AR="$LLVM/llvm-ar" -DCMAKE_RANLIB="$LLVM/llvm-ranlib" -DCMAKE_INSTALL_NAME_TOOL="$LLVM/llvm-install-name-tool" \
	-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DUNICORN_ARCH=aarch64 -DUNICORN_BUILD_TESTS=OFF -DUNICORN_INSTALL=OFF \
	> "$W/cmake.log" 2>&1 || { tail -30 "$W/cmake.log"; ext_die "Unicorn's cmake failed ($W/cmake.log)"; }
cmake --build "$W/uc-build" --parallel "$(nproc)" > "$W/ninja.log" 2>&1 || { grep -E 'error' "$W/ninja.log" | head -20; ext_die "Unicorn did not build"; }
OUT=$OBJ/system-extra/usr/local/bin/ipatool
(cd "$W/src" && CGO_ENABLED=1 GOOS=ios GOARCH=arm64 CC="$W/clang" \
	CGO_LDFLAGS="-Wl,-force_load,$W/uc-build/libunicorn.a -Wl,-export_dynamic" \
	go build -trimpath -ldflags="-X github.com/majd/ipatool/v2/cmd.version=2.8.1-hakios" -o "$OUT" .) || ext_die "go build failed"
python3 - "$W/src/resources/ios-entitlements.plist" "$W/ents.plist" <<'PY'
import plistlib, sys
d = plistlib.load(open(sys.argv[1], 'rb')); d['dynamic-codesigning'] = True
plistlib.dump(d, open(sys.argv[2], 'wb'))
PY
"$LDID" -Cadhoc -S"$W/ents.plist" "$OUT"
chmod 755 "$OUT"
echo "  ipatool: $OUT ($(stat -c %s "$OUT") bytes)"
