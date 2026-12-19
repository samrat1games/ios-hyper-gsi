#!/bin/bash
# external/osmesa/build.sh: Mesa's OSMesa with zink (OpenGL on Vulkan, over Turnip) and softpipe, for apps' OpenGL ES
# (darwin/userland/opengl27.sh turns it into /hakios/lib/libOSMesa.8.dylib and builds the two libraries that use it)
#   -> $EXT/osmesa/out/libOSMesa.8.dylib (install name /redwood/lib/libOSMesa.8.dylib; opengl27.sh moves it to /hakios/lib)
#      $EXT/osmesa/out/exported-gl.txt, gl.xml (for userland/userland/mkeagl.py)
#
# Sources (all fetched):
#   Mesa 25.0.7  https://archive.mesa3d.org/mesa-25.0.7.tar.xz (MIT; the last release with OSMesa), with mesa/*.patch:
#                upstream HakiOS's (its iOS 16 tree's tools/mesa: AIR front end, ir3, freedreno on Darwin, OSMesa's
#                ES profile) and ours (zink-hakios.patch: zink on Turnip without MoltenVK); mesa/air and
#                mesa/hakios-drm are copied in (upstream HakiOS's, of the same tree)
#   MoltenVK     https://github.com/KhronosGroup/MoltenVK v1.2.11 (Apache-2.0): only its API headers, which zink on Apple
#                includes (its MoltenVK calls are looked up at run time and skipped without it)
# Compiled as upstream HakiOS's iOS 16 tree compiled Mesa: clang for arm64-apple-ios16.5 with the kernel's compat header,
# linked by ld64 (theos' cctools).
#
# This build is NOT reproducible byte for byte (upstream measured it: same sources, another build, same size, the layout
# moved), so a hash says whether this is the same FILE, never whether it holds the same code: the patched sources are
# what to compare.
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/osmesa
ext_need llvm sdk curl bison flex python3
[ -x "$DARWIN_LD" ] || ext_die "no ld64 at $DARWIN_LD (theos' toolchain, or DARWIN_LD=FILE)"
CCTOOLS=$(dirname "$DARWIN_LD")
VERSION=25.0.7
SHA256=592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6
B=$EXT/osmesa
mkdir -p "$B/out" "$B/bin"
cd "$B"
ext_file https://archive.mesa3d.org/mesa-$VERSION.tar.xz $SHA256 "$EXT/mesa-$VERSION.tar.xz"
ext_file https://github.com/KhronosGroup/MoltenVK/archive/refs/tags/v1.2.11.tar.gz \
	bfa115e283831e52d70ee5e13adf4d152de8f0045996cf2a33f0ac541be238b1 "$EXT/MoltenVK-1.2.11.tar.gz"
if [ ! -f moltenvk/include/MoltenVK/mvk_vulkan.h ]; then
	rm -rf moltenvk; mkdir -p moltenvk/include/MoltenVK
	tar xzf "$EXT/MoltenVK-1.2.11.tar.gz" -C moltenvk --strip-components=4 --wildcards 'MoltenVK-1.2.11/MoltenVK/MoltenVK/API/*.h'
	mv moltenvk/*.h moltenvk/include/MoltenVK/
fi
# The sources: the archive's with mesa/*.patch on top, unpacked and patched again whenever a patch changes
PATCHES=$(cat "$HERE"/mesa/*.patch | sha256sum | cut -d' ' -f1)
if [ ! -d mesa-$VERSION ] || [ "$(cat mesa-$VERSION/.hakios-patches 2>/dev/null)" != "$PATCHES" ]; then
	rm -rf mesa-$VERSION build-*
	tar xJf "$EXT/mesa-$VERSION.tar.xz"
	for p in "$HERE"/mesa/*.patch; do patch -s --no-backup-if-mismatch -d mesa-$VERSION -p1 < "$p"; done
	echo "$PATCHES" > mesa-$VERSION/.hakios-patches
fi
rm -rf mesa-$VERSION/src/hakios-drm mesa-$VERSION/src/compiler/air
cp -r "$HERE/mesa/hakios-drm" mesa-$VERSION/src/hakios-drm
cp -r "$HERE/mesa/air" mesa-$VERSION/src/compiler/air
ext_venv "$EXT/mesa-venv"
# the compiler as upstream's iOS 16 tree had it (its xnu-deps/host/bin/xnu-clang): an Apple Mach-O target, the kernel's
# compat header, ld64
for drv in clang clang++; do
	extra=; [ $drv = clang++ ] && extra=-fno-use-cxa-atexit
	cat > bin/$drv <<EOF
#!/bin/bash
exec "$LLVM/$drv" -include "$IOS_REPO/kernel/deps/hostinc/xnu_clang_compat.h" -target arm64-apple-ios16.5 --ld-path="$DARWIN_LD" -w $extra "\$@"
EOF
	chmod 755 bin/$drv
done
cat > cross.ini <<INI
[binaries]
c = ['$B/bin/clang', '-arch', 'arm64', '-isysroot', '$SDK']
cpp = ['$B/bin/clang++', '-arch', 'arm64', '-isysroot', '$SDK', '-fuse-cxa-atexit']
objc = ['$B/bin/clang', '-arch', 'arm64', '-isysroot', '$SDK']
ar = '$LLVM/llvm-ar'
ranlib = '$LLVM/llvm-ranlib'
strip = '$LLVM/llvm-strip'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI
# zink includes MoltenVK's headers; the Vulkan platform defines go on the command line (mvk_vulkan.h sets them only after
# vulkan.h was already included, so the generated dispatch table named types that were never declared)
PLAT="'-DVK_USE_PLATFORM_METAL_EXT','-DVK_USE_PLATFORM_IOS_MVK','-DVK_ENABLE_BETA_EXTENSIONS'"
BUILD=build-softpipe-zink
[ -f $BUILD/build.ninja ] || meson setup $BUILD mesa-$VERSION --cross-file cross.ini --wrap-mode=nofallback \
	--prefix=/redwood --libdir=lib --buildtype=release -Db_ndebug=true \
	-Dplatforms= -Dgallium-drivers=softpipe,zink -Dfreedreno-kmds=msm -Dvulkan-drivers= -Dglx=disabled -Degl=disabled -Dgbm=disabled \
	-Dosmesa=true -Dllvm=disabled -Dshared-glapi=enabled -Dgles1=disabled -Dgles2=enabled -Dopengl=true \
	-Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled -Dvalgrind=disabled \
	-Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools= -Dgallium-vdpau=disabled -Dgallium-va=disabled \
	-Dgallium-xa=disabled -Dlmsensors=disabled -Dbuild-tests=false \
	-Dmoltenvk-dir="$B/moltenvk" -Dc_args="[$PLAT]" -Dcpp_args="[$PLAT]" -Dobjc_args="[$PLAT]" > meson-setup.log 2>&1 ||
	{ tail -25 meson-setup.log; rm -rf $BUILD; ext_die "meson setup failed ($B/meson-setup.log)"; }
ninja -C $BUILD > ninja.log 2>&1 || { grep -A12 FAILED ninja.log | head -40; ext_die "the build failed ($B/ninja.log)"; }
"$LLVM/llvm-strip" -x -o out/libOSMesa.8.dylib $BUILD/src/gallium/targets/osmesa/libOSMesa.8.dylib
"$CCTOOLS/install_name_tool" -id /redwood/lib/libOSMesa.8.dylib out/libOSMesa.8.dylib
"$CCTOOLS/nm" -gU out/libOSMesa.8.dylib | awk '$3 ~ /^_gl/ { print substr($3, 2) }' > out/exported-gl.txt
cp mesa-$VERSION/src/mapi/glapi/registry/gl.xml out/gl.xml
echo "  OSMesa: $B/out/libOSMesa.8.dylib, $(stat -c %s out/libOSMesa.8.dylib) bytes, $(wc -l < out/exported-gl.txt) gl* functions"
