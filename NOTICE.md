# Licences and third-party notices

## Our work

- `kernel/overlay/`, `kernel/patches/` and the parts of the kernel's tree kept at the top (`arch/arm64/kernel/`, `arch/arm64/include/`, `arch/arm64/configs/xnu/`, `crypto/`, `fs/`, `security/`; `kernel/lib.sh` lists them) modify and extend Apple's xnu, published under the Apple Public Source
  License 2.0, and are distributed under the same licence (`LICENSES/other/APSL-2.0`).
- `userland/` is HakiOS (hakios-xnu-kernel; the user space has since moved into it) with our changes; it keeps HakiOS's
  licence (`LICENSES/other/APSL-2.0`). So do `arch/arm64/boot/` and `kernel/deps/`, which were HakiOS's `xnuloader/` and
  `xnu-deps/`.
- `components/`: each file keeps the licence of where it came from. What came from `userland/` and `darwin/`
  (the Metal device and its compiler's tests, the camera's capture device, the audio plug-in, the libraries put
  into Darwin's programs) keeps HakiOS's, as above; `components/metal/plugin/` (hakios-metal) and the files with an
  `SPDX-License-Identifier` say their own.
- `tools/`, `workbench/`, `arch/arm64/boot/dts/`, `bench`, `build.config.*` of this repository and the documentation written
  for it: MIT (`LICENSES/preferred/MIT`).

## Files inside the kernel overlay that keep their own licence

- `fs/apfs/libdeflate/` (the tree's `bsd/miscfs/apfs/libdeflate/`), `apfs_deflate.c`: libdeflate, MIT (Eric Biggers; Google LLC)
- `fs/apfs/libzbitmap/`, `apfs_zbitmap.c`: libzbitmap, GPL-2.0+ OR MIT, taken under MIT (Corellium LLC)

## Linux

Our drivers (`bsd/dev/board/*.c`, `BoardGPU.cpp`, ...) name the Linux drivers whose register layouts and bring-up
order they follow (msm/adreno, qcom clocks and PHYs, cs35l41, spi-geni, ...). They are written for xnu, not copied.
The optional Wi-Fi build script (`kernel/lx/build.sh`) fetches Linux's ath11k
(BSD-3-Clause-Clear, with an ISC header) and FreeBSD's LinuxKPI headers (BSD-2-Clause).
Those fetched sources are not in this repository. The current Renoir configuration does not link
an external Wi-Fi object.

The Bluetooth controller's firmware is sent as Linux's Qualcomm Bluetooth driver (btqca.c) sends it (the files' TLV and ELF
forms, the segments of the vendor command 0xfc00, which answers a download mode leaves out): `board/bt_qca.h` is written
from what that driver does, not from its code.

## Other ports of Darwin to phones

What other ports found about Darwin's own side -- what its daemons ask a driver and what they do with the answer --
is credited where it is used, in the comment beside the code and in the commit: the OnePlus Nord 2 (MediaTek) port of
iOS, `frxncyyy/ios-denniz`, branch `nord2-port-20261116` (its kernel pieces under APSL-2.0, its own credits in its
LICENSES-AND-CREDITS.md), and through it HakiOS's MediaTek port: what bluetoothd opens and asks of a controller
(`board/bt_hci.h`, `board/bt_host.c`, `iokit/Kernel/BoardBluetooth.cpp`), Wi-Fi's RSSI bounds, the sandbox's
extensions, the application log's name alone. From its own findings, not its code: what holds locationd here (its FairPlay
signer waiting on fairplayd, `components/location/inject_locationd.c`) and the motor's tap as one short tick at a low
fixed gain (`board/haptic.c`, `haptic_tap_gain=`). Nothing of its GPU stack, which it says derives from sources whose licence it has not checked,
is taken; nor its device data.
Thirteen more are taken as ideas only, written anew here with nothing of its code or text, because what it wrote for them
is not, or not wholly, under the APSL by its own notes (a file of ios-sweet's, a file a patch adds, its own tools): a
floor under the clock (its piece 0530; `drivers/iokit/build_date.h`, `init/init.c`), `/private/var` named "apfs" to
fileproviderd (0734; `fs/ramfs/ramfs.c`), a container path for application extensions (0730;
`kernel/overlay/bsd/kern/kern_minimac.c`), the time of day kept by the PMIC's clock and a saved difference (0540;
`drivers/board/rtc.c`, `init/init.c`), dasd's 1970 modulation time taken out of a kept data volume (its dasdmod1;
`init/init.c`), fairplayd's restarts spaced out, where it takes the job out (its respawn1; `userland/userland/mkjobs.py`),
Messages' last build written for it (its 0277y; `darwin/userland/root26-darwin.sh`, `userland/userland/build.sh`),
Messages' BlastDoor told it is sandboxed (its 0277v; `kernel/overlay/bsd/kern/sandbox_blastdoor.h`, `kern_minimac.c`),
the IOSurfaces marked volatile counted, which its 0417 and 0418 purge (`drivers/iokit/MiniIOSurface.cpp`: only
counted here, nothing purged), the phone's orientation given to Darwin as orientation events of a sensor service, as
an iPhone's always-on processor gives it (its 0761; `userland/userland/src/hid_orientation.h`, `drivers/board/imu.c`),
the accelerometer's samples given to Darwin's motion stack as accelerometer events of Apple's own sensor service, in g
and at the rate the service is asked for, as far as the kernel reads them, and the gyroscope's rates beside them as
gyroscope events of Apple's own gyroscope service, in radians per second on the same axes (its 0760;
`userland/userland/src/hid_motion.h`, `userland/userland/src/hid_gyro.h`, `drivers/board/imu.c`), a charger plugged in or pulled out between two of the battery's rounds calling for a round at once (its 0703;
`drivers/board/plug_watch_core.h`, `drivers/board/adsp.c`), and how long the charge lasts, or until the battery is
full, said by Darwin's power source in minutes from the charge and an averaged current (its 0701;
`drivers/board/battery_core.h`, `drivers/board/battery.c`, `drivers/iokit/BoardBattery.cpp`).

## Excluded from this repository

Firmware and binaries of others are not repository content; `tools/check-publishable.sh` looks for them:
Apple's Darwin files and shaders, Qualcomm/Xiaomi firmware (ADSP, GPU, Wi-Fi, Bluetooth, touch), device trees,
prebuilt UEFI drivers, and the touch firmware header `focaltech_fw.h`
(make it from your own phone with `tools/mk-focaltech-fw.py`).

## ios-hyper: the projects this port uses

ios-hyper (the Xiaomi 17 Pro Max port) is built on everything above and on the projects below. The ones marked
*fetched* are downloaded at a pinned version by a recipe (`external/`, `uefi/build.sh`, `components/tweaks/tools/mk-jb.sh`)
and patched there; none of their code is kept here, except our patch files, which carry the licence of what they change.

| Project | Licence | How it is used |
|---|---|---|
| [HakiOS](https://github.com/oosexgang/hakios-xnu-kernel) (oosexgang) | APSL-2.0, MIT | The base of this repository: kernel, loader, user space, tools |
| Apple's [XNU](https://github.com/apple-oss-distributions/xnu) (xnu-12377.121.6) | APSL-2.0 | The kernel, *fetched* by `kernel/assemble.sh` |
| [Project Silicium](https://github.com/Project-Silicium/Mu-Silicium) Mu-Silicium and Device-Binaries | BSD-2-Clause-Patent (Mu); binaries as published | The phone's UEFI, *fetched*; the OnePlus 15's patched UFS driver and patches ported from its drivers |
| Microsoft [mu_basecore, mu_plus](https://github.com/microsoft/mu_basecore) | BSD-2-Clause-Patent | Mu-Silicium's base, *fetched* |
| dada's iOS port ([hakios-arm64e-dada](https://github.com/superboyyy/hakios-arm64e-dada)) | APSL-2.0, MIT, per patch | The Adreno 840 GPU driver's origin, Turnip's Darwin backend, the Wi-Fi bring-up |
| [UniXNU](https://github.com/UniXNU): AdrenoMetal, Adreno740, Ath12kWifi | MIT | Metal frontend, GPU interface header, Wi-Fi runtime, *fetched* |
| UniXNU's kernel patches ([UniXNU](https://github.com/UniXNU/UniXNU), `patches/xnu-12377`: arm64-hotpath-cache-idle, arm64-pmap-remove-batch, arm64-ui-critical-tg-ageout) | BSD-2-Clause-Patent, Copyright (c) 2026 UniXNU contributors | Inside `kernel/patches/0002-platform-arm64.patch` and `kernel/patches/0004-mach.patch`; the licence: [LICENSES/other/BSD-2-Clause-Patent](LICENSES/other/BSD-2-Clause-Patent) |
| UniXNU's Peach Wi-Fi core ([unixnu-wcn7860-wifidriver](https://github.com/u0er/unixnu-wcn7860-wifidriver)) | GPL-2.0-only | `drivers/board/Peach*`, kept here with their own SPDX headers (the radio of the Xiaomi 17 Ultra and of this phone) |
| [OneiOS](https://github.com/akshaynexus/OneiOS) at `8e4f942e`: its drivers/net/awdl, OneiOSAwdl.cpp and OneiOSAwdlNeighbor.c, themselves from [ios-on-switch-lmao](https://github.com/brunostjohn/ios-on-switch-lmao) (its drivers/SwitchWLAN) | BSD-2-Clause-Patent (those files' own headers), Copyright (c) 2026 akshaynexus and OneiOS contributors, Copyright (C) 2026 Bruno St John | AirDrop's Wi-Fi link: `drivers/board/awdl*.c` and `.h` (the AWDL engine as it is; `awdl0.c` ported to this kernel and radio) and `drivers/iokit/BoardAWDL.cpp`; the licence: [LICENSES/other/BSD-2-Clause-Patent](LICENSES/other/BSD-2-Clause-Patent) |
| [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (steelbrain) | GPL-2.0-or-later / LGPL-3.0-or-later | Metal on Vulkan, *fetched* |
| [iDroid](https://github.com/tiann/iDroid) (its authors), `gpu/patches/metal2vulkan` | GPL-2.0-or-later / LGPL-3.0-or-later, as metal2vulkan | Its metal2vulkan changes, inside `external/metal2vulkan/metal2vulkan-13d88d6e.patch` |
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (Turnip, OSMesa, zink, ir3) | MIT | GPU driver and OpenGL, *fetched* |
| [MoltenVK](https://github.com/KhronosGroup/MoltenVK) 1.2.11 | Apache-2.0 | Its API headers only, *fetched* |
| [Linux](https://kernel.org) 7.0.14 ath12k, MHI, QMI | BSD-3-Clause-Clear, GPL-2.0 (MHI/QMI) | The Wi-Fi driver, *fetched*, compiled into one object |
| [FFmpeg](https://github.com/FFmpeg/FFmpeg) n7.1 (H.264, HEVC decoders) | LGPL-2.1-or-later | Software video decoding, *fetched* |
| [ipatool](https://github.com/majd/ipatool) (majd) | MIT | App Store sign-in and downloads, *fetched*; also the engine of upstream HakiOS's `sapd` |
| [unfairplay](https://github.com/DrWhax/unfairplay) (DrWhax) | MIT | Decrypting downloaded apps, *fetched* |
| [Unicorn](https://github.com/unicorn-engine/unicorn) 2.1.4 | GPL-2.0 | Emulator inside ipatool and sapd, *fetched* |
| [Procursus](https://github.com/ProcursusTeam/Procursus) bootstrap and packages, [Sileo](https://github.com/Sileo/Sileo), [ElleKit](https://github.com/evelyneee/ellekit) | per package (BSD, MIT, GPL ...) | `/jb`, *fetched*; ldid, libplist, libiosexec, OpenSSL's libcrypto for the installer |
| [ldid](https://github.com/ProcursusTeam/ldid) | AGPL-3.0 | Signing, *fetched* (Procursus package) |
| [theos](https://github.com/theos/theos) and its iPhoneOS 16.5 SDK | per component | Toolchain on the build machine (not distributed) |
| [ipsw](https://github.com/blacktop/ipsw) (blacktop) | MIT | Unpacking Apple's IPSW on the build machine |
| [arm64-opencore](https://github.com/shimoku74/arm64-opencore) (shimoku74) | APSL-2.0 | `drivers/iokit/MiniIOHIDResource.cpp` and `drivers/board/hid.c` (Bluetooth keyboards), and what iOS 27 asks of IOSurface (`drivers/iokit/MiniIOSurface.cpp`) |
| [ios-redfin](https://github.com/DenialOfGravity/ios-redfin) (DenialOfGravity) and other Darwin phone ports | MIT / APSL-2.0 | Ideas for calls, location and modem bridging, credited beside the code |

Data that comes from **your** phone or from Apple is never part of this repository; the build makes it from your own
copies: the firmware of the modem, audio DSP, Wi-Fi/Bluetooth and GPU, the UEFI drivers, the device tree, the sensor and
audio calibration (`drivers/board/sm8850_adsp_{graph,graph_rec,voice}.h` are generated from your phone's calibration
database), iOS itself (from the IPSW you download) and Face ID's face models (from Apple's iOS 16.5 download).
