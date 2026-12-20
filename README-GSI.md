# ios-hyper-gsi

Experimental multi-device / QEMU-VM-GSI fork of [melvincarroz/ios-hyper](https://github.com/melvincarroz/ios-hyper) (built on HakiOS / Apple open-source XNU `xnu-12377.121.6`).

## Architectural Reality: VM-GSI vs Bare-Metal XNU

Classic Android **GSI (Project Treble)** images run on top of a device's stock Linux kernel. **`ios-hyper` runs Apple's XNU kernel**, which cannot execute directly on Linux without virtualization or bare-metal UEFI/SoC drivers.

This repository supports two real paths:

1. **Universal ARM64 VM-GSI (`gsi/init-ios-vm.sh` + `tools/ios-hyper-gsi/build-vm-gsi.sh`):**
   - Packages `loader.efi`, XNU (`mach.development.bcm2837`), aarch64 UEFI (`QEMU_EFI.fd`), `root26-darwin.apfs`, and `init-ios-vm.sh` into a self-contained portable ARM64 VM bundle (`build/gsi/ios-hyper-vm-gsi/`).
   - Auto-selects the fastest hardware accelerator on any host: **Apple Silicon HVF** (`-accel hvf -cpu host`, ~30s boot to iOS 27.2 Lock Screen), **Android/Linux KVM** (`/dev/kvm`), or **TCG** fallback.
   - Boots a crisp portrait **`416×896`** iPhone 11 screen (`ramfb`) with visible cursor (`show-cursor=on`), touch/keyboard (`virtio-input`), and host Wi-Fi/LTE internet bridged via `virtio-net` (`en0`).
   - **Honest limitations:** No bare-metal Adreno/Metal GPU acceleration, no physical AirDrop (AWDL), no physical camera/Bluetooth/cellular hardware inside QEMU.

2. **Bare-Metal Device Porting (Qualcomm Snapdragon only, e.g. Xiaomi 17 Pro Max or Samsung Galaxy Tab S8+ `gts8p`):**
   - Requires an unlocked bootloader, a [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) UEFI port, device package (`arch/arm64/boot/dts/<device>/`), and firmware pulled from the physical device. See [Documentation/porting.md](Documentation/porting.md).

## Key Features Added in `ios-hyper-gsi`

- **Dynamic Game Mode Optimizer (`components/gamemode/gamemoded.c` + `GSI_GAMEMODE=1`):**
  - Automatically detects active user apps/games (any binary under `/var/containers/Bundle/Application/` or known game executables, or `/tmp/gamemode.on`), suspends heavy background daemons (`photoanalysisd`, `mediaanalysisd`, `assetsd`, `spaceattributiond`, `locationd`, `geod`, `sharingd`, `searchd`, `assistantd`, etc.) with `SIGSTOP`, boosts the game's scheduling priority (`setpriority -10`), and cleanly resumes them with `SIGCONT` on exit.
  - `GSI_GAMEMODE=1` in `darwin/userland/root26-darwin.sh` also disables heavy indexing/telemetry LaunchDaemons at build time.
- **Apple Silicon HVF Acceleration (`arch/arm64/boot/src/run.c`):** skips the Qualcomm-only UEFI dcache clean loop on `qemu-virt`, enabling native-speed HVF virtualization (~20–30x faster than TCG).
- **Portrait `416×896` Phone Screen & Visible Cursor (`arch/arm64/boot/loader.c`, `arch/arm64/boot/src/ramfb.c`, `tools/qemu-kernel.sh`).**
- **Low-RAM `virtio-blk` Root Mount (`init/stage0dsu.c`):** mounts `system27.apfs` from `/dev/rvblk0` on demand, cutting QEMU RAM requirement from 10 GB down to **4–5 GB** (runs comfortably on 8 GB Macs and 8 GB Android devices).
- **Phone-Free XNU Builds (`kernel/build.sh`):** auto-stubs SM8850 ADSP audio graph headers when building without a physical Xiaomi dump.
- **EDK2 `low_dma` Fix (`arch/arm64/boot/src/window.c`):** avoids allocating across `PAYLOAD_BASE` so modern EDK2 `FreePages()` scrubbing never corrupts `payload.bin`.

## Quickstart

### 1. Run iOS 27.2 on macOS / Linux in QEMU
```sh
# Open-source XNU kernel + test shell:
./tools/ios-hyper-gsi/run-vm.sh

# Full iOS 27.2 portrait 416x896 UI (requires locally built ../ios27/system27.apfs & root26-darwin.apfs):
./tools/ios-hyper-gsi/run-vm.sh --ios27
```
Controls inside the QEMU window: **`L`** = Power (wake/lock), **`H`** = Home, **Swipe up from bottom bar** = Unlock, **`↑`/`↓`** = Volume.

### 2. Build the Portable ARM64 VM-GSI Bundle
```sh
# Package open-source boot stack + root26-darwin.apfs (add --include-system to link local system27.apfs):
./tools/ios-hyper-gsi/build-vm-gsi.sh --include-system

# Run the bundle on macOS, Linux, or ARM64 Android (Termux / Linux chroot / VM-GSI):
./build/gsi/ios-hyper-vm-gsi/bin/init-ios-vm.sh
```

## Legal / Copyright

Just like upstream `melvincarroz/ios-hyper`, **no Apple, Xiaomi, or Qualcomm proprietary binaries, IPSWs, or firmware files are included in this repository.**
