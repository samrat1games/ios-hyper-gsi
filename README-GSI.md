# ios-hyper-gsi

Experimental multi-device / QEMU-VM-first fork of [melvincarroz/ios-hyper](https://github.com/melvincarroz/ios-hyper) (built on HakiOS / Apple open-source XNU `xnu-12377.121.6`).

## Architectural Reality: GSI vs Bare-Metal XNU

Classic Android **GSI (Project Treble)** images are Android userspaces (`system.img`) running on top of a device's stock Linux kernel and vendor HALs. **`ios-hyper` is not Android** — it boots Apple's XNU kernel via a device-specific Mu-Silicium UEFI and bare-metal Qualcomm SM8850 drivers (Adreno 840 Turnip/Metal, WCN7880 Wi-Fi/AWDL AirDrop, Bluetooth UART, ADSP, etc.).

Therefore, there are **two distinct paths** for running this across devices:

1. **Universal ARM64 VM / GSI Container (`qemu-virt`, SoC-agnostic):**
   - Runs the HakiOS XNU kernel + `loader.efi` inside **QEMU (`virt` machine)** — works on macOS, Linux, and (in future) any ARM64 Android device with KVM/QEMU regardless of SoC (Snapdragon, MediaTek, Unisoc, Exynos).
   - **Works in VM:** XNU 12377 SMP kernel, UEFI boot, APFS rootfs, `/sbin/launchd`, `virtio-net`, `virtio-blk`, `virtio-input`, `virtio-sound`, `ramfb` software display.
   - **Limitations in VM:** No bare-metal Adreno/Metal GPU acceleration, no physical WCN7880 Wi-Fi/AirDrop radio, no physical Bluetooth controller. Full iOS userspace requires supplying your own Apple iOS 27.0 IPSW (`iPhone12,1_27.0_24A437_Restore.ipsw`) locally (never committed to Git).

2. **Bare-Metal Device Porting (Qualcomm Snapdragon only):**
   - Requires an unlocked bootloader, a [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) UEFI port, a device package (`arch/arm64/boot/dts/<device>/`), and hardware-specific XNU drivers + firmware pulled from the target phone. See [Documentation/porting.md](Documentation/porting.md).

## What `ios-hyper-gsi` Adds Over Upstream

- **Phone-free generic XNU kernel builds** (`kernel/build.sh`): automatically emits empty stubs for Xiaomi SM8850 ADSP audio graphs (`sm8850_adsp_{graph,graph_rec,voice}.h`) when no physical phone dump is present.
- **EDK2 / QEMU 11 loader fix** (`arch/arm64/boot/src/window.c`): allocates `low_dma` strictly below `PAYLOAD_BASE` (`0xF0000000`) so modern EDK2 `FreePages()` memory scrubbing never corrupts `payload.bin`.
- **Native macOS (Apple Silicon) QEMU workflow** (`build.config.qemu`, `tools/qemu-kernel.sh`, `tools/qemu-root.sh`): full compatibility with Homebrew QEMU (`edk2-aarch64-code.fd`), Cocoa window display, standalone `lld`, and macOS BSD utilities.
- **One-command VM launcher**: `tools/ios-hyper-gsi/run-vm.sh`.

## Quickstart: Boot XNU in QEMU VM (macOS / Linux)

```sh
# 1. On macOS, install build tools once:
brew install gawk llvm lld python@3.12 autoconf automake qemu

# 2. Build loader.efi, XNU kernel, APFS test rootfs, and boot in QEMU VM:
./tools/ios-hyper-gsi/run-vm.sh

# Optional: open a graphical QEMU window (Cocoa on macOS / GTK on Linux):
./tools/ios-hyper-gsi/run-vm.sh --window --cpus 2
```

Inside the VM console (`# ` prompt):
```sh
sysctl hw.ncpu hw.board.name kern.ostype
ifconfig en0 10.0.2.15
ping 10.0.2.2 2
```

## Legal / Copyright

Just like upstream `melvincarroz/ios-hyper`, **no Apple, Xiaomi, or Qualcomm proprietary binaries, IPSWs, or firmware files are included in this repository.**
