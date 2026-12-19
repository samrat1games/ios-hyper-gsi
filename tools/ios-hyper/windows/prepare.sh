#!/bin/bash
# tools/ios-hyper/windows/prepare.sh --check | --install: the build's tools in Ubuntu (WSL), as Documentation/ios-hyper-guide.md
# section 1 lists them. --check changes nothing: one line per tool, "ok NAME" or "missing NAME (why)", exit 1 when one is
# missing. --install installs only what is missing: apt packages (sudo asks for the password), and into the home folder
# theos, the iPhoneOS 16.5 SDK, Rust, Go and ipsw, from their projects' own servers. Run it again after a stop: it goes on.
set -uo pipefail
MODE=${1:-}
[ "$MODE" = --check ] || [ "$MODE" = --install ] || { echo "usage: prepare.sh --check | --install" >&2; exit 2; }
export THEOS=${THEOS:-$HOME/theos}
BIN=$HOME/.local/bin
export PATH=$BIN:$HOME/.cargo/bin:$HOME/go/bin:$HOME/.local/go/bin:$PATH
RUST=1.99.1
GO_VERSION=1.26.12
GO_SHA=625e6b3f7170876645a980a9c5813c1bba8b3182ba2d06f002b8dcbb599b9f1f
IPSW_VERSION=3.1.762
IPSW_SHA=b8015fbe29fac61b74a483c029ad3cd739017436f5dea30413d8d2575e8d0f84
PACKAGES="git curl python3 python3-venv make clang lld llvm clang-21 lld-21 llvm-21 cmake ninja-build bison flex zstd xz-utils
	7zip unzip rsync golang-go binutils-aarch64-linux-gnu libssl-dev perl fakeroot
	autoconf automake m4 uuid-dev glslang-tools spirv-tools mono-devel libncurses-dev libcrypt-dev"
die() { echo "prepare: $*" >&2; exit 1; }
at_least() { [ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | head -1)" = "$1" ]; }    # at_least WANTED HAVE

missing_packages() {
	local p
	for p in $PACKAGES; do
		dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q 'ok installed' || printf ' %s' "$p"
	done
}
has_ubuntu() { . /etc/os-release; [ "${ID:-}" = ubuntu ] && at_least 26.04 "${VERSION_ID:-0}"; }
has_theos() { [ -f "$THEOS/makefiles/common.mk" ]; }
has_toolchain() { [ -x "$THEOS/toolchain/linux/iphone/bin/ld" ]; }
has_sdk() { [ -f "$THEOS/sdks/iPhoneOS16.5.sdk/SDKSettings.plist" ] || [ -d "$THEOS/sdks/iPhoneOS16.5.sdk/usr/lib" ]; }
# (as external/metal2vulkan/build.sh: any installed toolchain that IS that release, "stable" too; external/lib.sh asks the
# default one for the iOS target)
has_rust() {
	local tc
	command -v rustup > /dev/null || return 1
	rustup target list --installed 2>/dev/null | grep -qx aarch64-apple-ios || return 1
	for tc in $(rustup toolchain list 2>/dev/null | awk '{print $1}'); do
		[ "$(rustup run "$tc" rustc --version 2>/dev/null | awk '{print $2}')" = "$RUST" ] || continue
		rustup target list --toolchain "$tc" --installed 2>/dev/null | grep -qx aarch64-apple-ios && return 0
	done
	return 1
}
has_go() { command -v go > /dev/null && at_least 1.26 "$(go version | sed -n 's/.* go\([0-9.]*\).*/\1/p')"; }
has_ipsw() { command -v ipsw > /dev/null && at_least 3.1.746 "$(ipsw version 2>/dev/null | grep -o -E '[0-9]+\.[0-9]+\.[0-9]+' | head -1)"; }

check() {
	local bad=0 p
	tell() { if "$1"; then echo "ok $2"; else echo "missing $2 ($3)"; bad=1; fi; }
	tell has_ubuntu ubuntu "Ubuntu 26.04 or newer is needed: it has clang 21"
	p=$(missing_packages)
	if [ -z "$p" ]; then echo "ok packages"; else echo "missing packages (apt:$p)"; bad=1; fi
	tell has_theos theos "$THEOS"
	tell has_toolchain theos-toolchain "$THEOS/toolchain/linux/iphone"
	tell has_sdk ios-sdk "$THEOS/sdks/iPhoneOS16.5.sdk"
	tell has_rust rust "$RUST with aarch64-apple-ios"
	tell has_go go "1.26 or newer"
	tell has_ipsw ipsw "3.1.746 or newer"
	return $bad
}

# fetch URL SHA256 FILE
fetch() {
	curl -fL --retry 5 --progress-bar -o "$3.part" "$1" || die "could not download $1"
	echo "$2  $3.part" | sha256sum -c --quiet || { rm -f "$3.part"; die "$1 is not the expected file (checksum)"; }
	mv "$3.part" "$3"
}

install_all() {
	[ "$(id -u)" != 0 ] || die "run it as your normal Ubuntu user, not as root (theos refuses root)"
	has_ubuntu || die "this needs Ubuntu 26.04 or newer (it has clang 21)"
	[ "$(uname -m)" = x86_64 ] || die "only made for an Intel/AMD PC so far (this one is $(uname -m))"
	local p t
	p=$(missing_packages)
	if [ -n "$p" ]; then
		echo "prepare: Ubuntu packages (your Ubuntu password may be asked):$p"
		sudo apt-get update && sudo apt-get install -y $p || die "apt could not install the packages"
	fi
	mkdir -p "$BIN"
	t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
	if ! has_theos; then
		echo "prepare: theos"
		[ ! -e "$THEOS" ] || die "$THEOS exists but is not a whole theos: move it away and start again"
		git clone -q --depth 1 --recursive --shallow-submodules https://github.com/theos/theos.git "$THEOS" || die "could not fetch theos"
	fi
	if ! has_toolchain; then
		echo "prepare: theos' toolchain"
		curl -fL --retry 5 --progress-bar -o "$t/toolchain.tar.xz" \
			https://github.com/L1ghtmann/llvm-project/releases/latest/download/iOSToolchain-x86_64.tar.xz || die "could not download theos' toolchain"
		mkdir -p "$THEOS/toolchain"
		tar -xJf "$t/toolchain.tar.xz" -C "$THEOS/toolchain" || die "could not unpack theos' toolchain"
		has_toolchain || die "theos' toolchain has no linux/iphone/bin/ld"
	fi
	if ! has_sdk; then
		echo "prepare: the iPhoneOS 16.5 SDK"
		git clone -q --depth 1 --filter=blob:none --sparse https://github.com/theos/sdks.git "$t/sdks" &&
			git -C "$t/sdks" sparse-checkout set iPhoneOS16.5.sdk || die "could not fetch the SDK"
		mkdir -p "$THEOS/sdks"
		rm -rf "$THEOS/sdks/iPhoneOS16.5.sdk"
		mv "$t/sdks/iPhoneOS16.5.sdk" "$THEOS/sdks/" || die "the SDK is not in theos/sdks"
	fi
	if ! has_rust; then
		echo "prepare: Rust $RUST"
		if ! command -v rustup > /dev/null; then
			curl -fsSL --retry 5 -o "$t/rustup.sh" https://sh.rustup.rs || die "could not download rustup"
			sh "$t/rustup.sh" -y -q --profile minimal --default-toolchain "$RUST" || die "rustup did not install"
		fi
		rustup toolchain install "$RUST" --profile minimal --target aarch64-apple-ios &&
			rustup target add aarch64-apple-ios || die "could not install Rust $RUST"
	fi
	if ! has_go; then
		echo "prepare: Go $GO_VERSION"
		fetch "https://go.dev/dl/go$GO_VERSION.linux-amd64.tar.gz" "$GO_SHA" "$t/go.tar.gz"
		rm -rf "$HOME/.local/go"
		tar -xzf "$t/go.tar.gz" -C "$HOME/.local" || die "could not unpack Go"
		ln -sf "$HOME/.local/go/bin/go" "$BIN/go"
	fi
	if ! has_ipsw; then
		echo "prepare: ipsw $IPSW_VERSION"
		fetch "https://github.com/blacktop/ipsw/releases/download/v$IPSW_VERSION/ipsw_${IPSW_VERSION}_linux_x86_64.tar.gz" "$IPSW_SHA" "$t/ipsw.tar.gz"
		tar -xzf "$t/ipsw.tar.gz" -C "$t" ipsw && install -m 755 "$t/ipsw" "$BIN/ipsw" || die "could not unpack ipsw"
	fi
	echo
	check || die "something is still missing (above)"
}

if [ "$MODE" = --check ]; then check; else install_all; fi
