# external/: the pieces built from other projects

Each recipe downloads one outside project at one exact version (a git commit, or a file with its SHA-256), applies our
changes from one patch file beside it, and builds. Nothing comes from anywhere else, and nothing of these projects is
kept in this repository. Downloads and build folders go to `$EXT` (default `$XNUDEPS/external`); the finished pieces go
to `$OBJ`, where `darwin/userland/root26-darwin.sh` picks them up for the small image.

Run them in this order (after the kernel's build, which makes the cross compiler, and `darwin/userland/inj26.sh`):

| Step | Makes | From |
|---|---|---|
| `external/turnip/build.sh` | `$OBJ/libvulkan_freedreno.dylib`: Turnip, the Vulkan driver for the Adreno 840 | Mesa 85fda3b (MIT) + `mesa-85fda3b-popsicle.patch`; UniXNU Adreno740 6fa7bae (MIT, its ABI header) |
| `external/metal2vulkan/build.sh` | `$EXT/m2v/out/`: Metal on Vulkan (frontend + Rust library) | UniXNU AdrenoMetal bfb49d4 (MIT) + patch; steelbrain metal2vulkan 13d88d6e (GPL-2.0+/LGPL-3.0+) + patch; crates of `Cargo.lock`; Rust 1.99.1 |
| `darwin/userland/metal27.sh` | `$OBJ/HakiosMetal`: the CoreAnimation Metal plug-in | ours (components/metal/plugin) + Mesa 25.0.7's compiler (its tools/mk-mesa.sh) + the two above |
| `external/osmesa/build.sh` | `$EXT/osmesa/out/`: OSMesa with zink, OpenGL on Vulkan | Mesa 25.0.7 (MIT) + `mesa/*.patch`; MoltenVK 1.2.11's API headers (Apache-2.0) |
| `darwin/userland/opengl27.sh` | `$OBJ/arm64-apps/`: `libOSMesa.8`, `libhakios-opengl`, `libhakios-openglcore` | ours (components/opengl) + the OSMesa above |
| `external/ipatool/build.sh` | `$OBJ/system-extra/usr/local/bin/ipatool`: the App Store's sign-in and download | majd/ipatool 3b02b4c (MIT) + `ipatool-3b02b4c.patch`; Unicorn 2.1.4 (GPL-2.0, ARM64 guest); Go modules of its go.sum |
| `external/unfairplay/build.sh` | `$OBJ/system-extra/usr/local/bin/unfairplay`: decrypts what ipatool downloads | DrWhax/unfairplay ff1743a (MIT) + `unfairplay-ff1743a.patch` |
| `external/sapd/build.sh` | `$OBJ/system-extra/usr/local/sapd` + Apple's four SAP files: the App Store's signer | upstream HakiOS's tools/sapd (a5f7bae, files here unchanged); ipatool v2.7.0, Unicorn 2.1.4 (x86 guest); the SAP files are extracted from Apple's software update on the build machine, never kept here |
| `external/faceid/build.sh` | `$EXT/faceid/Vision.framework`: the 4 CPU face models Face ID needs (18 MB) | Apple's iOS 16.5 (20F66, iPhone X) root file system, read from Apple's server (`fetch-from-ipsw.py`, upstream HakiOS's) or `IPSW16=FILE`; checked by SHA-256. `mkimage26.py` stops without them |
| `external/procursus/build.sh` | `$OBJ/arm64-bin/ldid` + `$OBJ/arm64-apps/`: `libcrypto.3`, `libiosexec.1`, `libplist-2.0.3` | Procursus' rootless packages (ldid AGPL-3.0, libplist LGPL-2.1, libiosexec BSD-2-Clause, OpenSSL Apache-2.0) |

What they need on the build machine: LLVM 21 (`clang-21`, `lld-21`, `llvm-21`), theos with `iPhoneOS16.5.sdk` and its
cctools (`ld`, `ldid`), Rust 1.99.1 with the `aarch64-apple-ios` target, `python3` with `venv`, `git`, `curl`, `bison`,
`flex`, `zstd`, `xz`, `ar`. A missing one stops the recipe with where to get it.

## Checked against the phone

Built in an empty folder, each piece was compared with the one in the phone's image (all330):

- Turnip, HakiosMetal, `libOSMesa.8`, `libhakios-opengl`, `libhakios-openglcore`, `ldid`, `libcrypto`, `libiosexec`,
  `libplist`: byte for byte the same.
- Mesa's generated `encode.h` (Turnip's, and that of the Mesa compiler in HakiosMetal) orders a few declarations in
  Python's set order, which is random from one run to the next; `lib.sh` fixes it (`PYTHONHASHSEED=0`) so every build is
  the same. The phone's builds were made before that fix: with their `encode.h` the results are byte for byte the
  phone's; without it, the same code laid out a little differently.
- HakiosMetal holds the folder metal2vulkan was built in (Rust's panic locations), and Rust's crate hashes depend on it:
  byte for byte the phone's when built at the same path, the same code otherwise.
- OSMesa: upstream measured that Mesa does not always build byte for byte the same; here it did.
- `unfairplay` byte for byte the same; `ipatool` the same code and data when built in the same folder (Unicorn's source
  paths are in it; `IPATOOL_BUILD=DIR` picks the folder); `sapd` the same but for the name of the temporary folder
  upstream's script builds Unicorn in; Apple's SAP files the same.

`$OBJ/system-extra` is copied over the system image by `darwin/tools/mkimage26.py` (`SYSTEM_EXTRA`).
