#!/bin/bash
# external/ffmpeg/build.sh: FFmpeg's H.264 and HEVC decoders as static libraries, for libhakios-videodec (components/video:
# software video decoding registered with VideoToolbox, darwin/userland/inj26.sh links them)
#   -> $EXT/ffmpeg/prefix/{lib/libavcodec.a,lib/libavutil.a,include/}
#
# Sources (fetched): https://github.com/FFmpeg/FFmpeg n7.1 (b08d796, LGPL-2.1-or-later; built without any GPL part), with
# ffmpeg-n7.1.patch: with AV_CODEC_FLAG_LOW_DELAY every picture is given out in decode order as soon as it is decoded,
# as Apple's hardware decoders do (VideoToolbox's clients -- WebKit, videocodecd -- wait for the first picture).
# Compiled with the userland's compiler (darwin/userland/env.sh: arm64e code, iOS 16.5 SDK).
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/ffmpeg
ext_need llvm sdk git make
D=$EXT/ffmpeg
ext_git https://github.com/FFmpeg/FFmpeg.git b08d7969c550a804a59511c7b83f2dd8cc0499b8 "$D/src" "$HERE/ffmpeg-n7.1.patch"
CCSTR="${DYN%% --ld-path*}"          # (the compiler and its flags, without the linker choice)
CCSTR="${CCSTR/-O1/}"
LDP="${DYN#*--ld-path=}"; LDP="${LDP%% *}"
rm -rf "$D/build" "$D/prefix"; mkdir -p "$D/build"
cd "$D/build"
"$D/src/configure" --prefix="$D/prefix" --enable-cross-compile --target-os=darwin --arch=aarch64 \
	--cc="$CCSTR" --ld="$CCSTR --ld-path=$LDP" --ar="$LLVM/llvm-ar" --ranlib="$LLVM/llvm-ranlib" --nm="$LLVM/llvm-nm" --strip=true \
	--extra-cflags="-O2 -fvisibility=hidden" \
	--disable-everything --disable-programs --disable-doc --disable-network --disable-autodetect \
	--disable-avdevice --disable-avformat --disable-swscale --disable-swresample --disable-avfilter --disable-postproc \
	--enable-static --disable-shared --enable-pic \
	--enable-decoder=h264,hevc --enable-parser=h264,hevc \
	--disable-videotoolbox --disable-audiotoolbox --disable-securetransport --disable-iconv --disable-zlib \
	> configure.log 2>&1 || { tail -15 configure.log; ext_die "FFmpeg's configure failed ($D/build/configure.log)"; }
make -j"$(nproc)" > make.log 2>&1 || { grep -E 'error' make.log | head -20; ext_die "FFmpeg did not build ($D/build/make.log)"; }
make install > /dev/null 2>&1
echo "  FFmpeg: $D/prefix ($(stat -c %s "$D/prefix/lib/libavcodec.a") + $(stat -c %s "$D/prefix/lib/libavutil.a") bytes)"
