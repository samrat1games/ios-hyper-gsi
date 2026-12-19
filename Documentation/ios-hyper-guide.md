# ios-hyper: the step-by-step guide

iOS 27 next to HyperOS on the Xiaomi 17 Pro Max (popsicle). Read it all once before you start.

> **Warning.** This needs an unlocked bootloader and root, it writes to your phone's storage, and it is unofficial and
> experimental. Back up what matters. Every step says how to undo it; the last section is the way back to plain HyperOS.

## 0. What you need

- **Only this phone:** the Xiaomi 17 Pro Max (*popsicle*). Not the Xiaomi 17, 17 Pro or 17 Ultra: they have other
  screens, cameras and firmware, and the scripts refuse them. A port to one of them would need its own device package.
- **The phone:** Xiaomi 17 Pro Max (*popsicle*), bootloader unlocked, any HyperOS version (the build takes what depends
  on it from your own phone in step 3), rooted with **KernelSU** (Magisk should do too), USB debugging on. Free space in
  HyperOS: as much as you want to give iOS (64, 128 or 256 GB) plus about 20 GB.
- **HyperOS running from slot a.** The boot menu goes into slot b, so HyperOS must run from slot a. Check with
  `adb shell getprop ro.boot.slot_suffix`: it should print `_a`. Right after a system update it may print `_b` (an update
  installs into the other slot and switches to it); the setup in step 6 then stops and changes nothing.
- **A computer** with Linux, or Windows with **WSL 2** (Ubuntu 26.04 was used). Disk: about **80 GB free** on the
  computer (measured: ~31 GB the unpacked iOS, ~12 GB the outside projects, ~5 GB the results, ~10 GB the iOS
  download, ~7 GB the tools). Afterwards `build/ios-hyper/ios27` and the download can be deleted (~40 GB back; on
  WSL then `wsl --shutdown` and `wsl --manage Ubuntu --set-sparse true` so Windows gets the space back). iOS
  itself goes on the phone, in the storage area you choose in step 5. Memory: 16 GB or more. Time: the first build takes 1-2 hours.
  - **Windows (WSL 2):** tested; this is how the project is built.
  - **Linux:** the same Ubuntu as in WSL, so it should work the same; not yet tried on a separate Linux computer.
  - **Mac:** not directly: the build needs Linux (apt, theos's Linux toolchain). Run Ubuntu in a virtual machine (UTM,
    for example) and build there; on Apple-silicon Macs that is Ubuntu for Arm, which is untested and may need small
    fixes. The phone steps (copying, installing, fastboot) only need `adb` and `fastboot`, which work on a Mac too.
- **Apple's iOS 27.0 for the iPhone 11** (build 24A437): the file `iPhone12,1_27.0_24A437_Restore.ipsw` (about 10 GB),
  from Apple's servers (sites such as ipsw.me list Apple's own download links). It must be exactly this one.
- **Optional, for App Store downloads:** a Mac with Apple silicon, signed in to the App Store with your Apple ID.

## The easy way on Windows

On a Windows PC a program does sections 1 to 7 for you and asks before each step:

1. Get the phone ready as in section 0: unlocked, rooted, USB debugging on, HyperOS running, cable connected.
2. Download this project (on its GitHub page: **Code > Download ZIP**) and unpack it.
3. Open `tools\ios-hyper\windows` and double-click **`ios-hyper.cmd`**. If Windows warns about a file from the internet,
   choose *More info > Run anyway*.

It checks the PC and the phone, offers to install what is missing (Ubuntu, the build tools, adb), downloads iOS from Apple,
copies your phone's own files, and builds. Then it asks whether to put iOS on the phone: the storage, the boot menu, one try
from memory, and only then the menu for good. It has the same checks and backups as the steps below, because it runs the
same scripts. It can be closed and started again at any time: it goes on where it was.

`ios-hyper.cmd -CheckOnly` only checks and changes nothing; `-BuildOnly` stops before the phone; `-Language zh` is Chinese.

It needs about 80 GB of free space on C: and 1 to 2 hours for the first build.

This is new. Checking, installing the tools and the whole build were tested on a freshly installed Ubuntu. Putting iOS on
the phone through this program was only tested on a simulated phone; the scripts it runs there are the ones of sections 5
to 7. Back up your phone first, and please report how it went. The sections below are the same by hand, and for Linux.

## 1. Install the build tools

On Ubuntu (or in WSL's Ubuntu):

```sh
sudo apt install git curl python3 python3-venv make clang lld llvm clang-21 lld-21 llvm-21 cmake ninja-build bison flex \
    zstd xz-utils 7zip unzip rsync golang binutils-aarch64-linux-gnu libssl-dev adb fastboot \
    autoconf automake m4 perl uuid-dev glslang-tools spirv-tools mono-devel libncurses-dev libcrypt-dev
```

Then four tools that apt does not have:

- **theos** with its toolchain and the iPhoneOS 16.5 SDK, in `~/theos` (theos's own install script stops on Ubuntu 26.04: it
  asks for a package that Ubuntu no longer has):

  ```sh
  git clone --depth 1 --recursive --shallow-submodules https://github.com/theos/theos.git ~/theos
  mkdir -p ~/theos/toolchain
  curl -fL https://github.com/L1ghtmann/llvm-project/releases/latest/download/iOSToolchain-$(uname -m).tar.xz |
      tar -xJ -C ~/theos/toolchain
  git clone --depth 1 --filter=blob:none --sparse https://github.com/theos/sdks.git ~/theos-sdks
  git -C ~/theos-sdks sparse-checkout set iPhoneOS16.5.sdk
  mv ~/theos-sdks/iPhoneOS16.5.sdk ~/theos/sdks/ && rm -rf ~/theos-sdks
  ```

- **Rust 1.99.1** with the iOS target: install rustup (https://rustup.rs), then
  `rustup toolchain install 1.99.1 --target aarch64-apple-ios`.
- **Go 1.26 or newer** (if apt's is older: https://go.dev/dl).
- **ipsw** 3.1.746 or newer (https://github.com/blacktop/ipsw/releases): put the `ipsw` program on your PATH.

On Windows, `adb` and `fastboot` also come with Android's platform-tools for Windows; from WSL you can use those
(`adb.exe`, `fastboot.exe`).

## 2. Get this repository

```sh
git clone https://github.com/MelvinCarroz/ios-hyper.git
cd ios-hyper
```

## 3. Copy your phone's files

Connect the phone in HyperOS with USB debugging on, allow this computer, and let KernelSU/Magisk grant root to "Shell".

```sh
tools/ios-hyper/phone/pull-phone.sh ~/ios-hyper-phone
```

It copies the firmware, calibration, the UEFI partition and a few others (about 500 MB). It writes nothing on the phone.
These files are your phone's own: keep them on your computer and never publish them.

## 4. Build

Tell the build where your files are, in a file `ios-hyper.conf` in the repository (it is never published):

```sh
cat > ios-hyper.conf <<EOF
IPSW=$HOME/Downloads/iPhone12,1_27.0_24A437_Restore.ipsw
PHONE_PULL=$HOME/ios-hyper-phone
EOF
./ios-hyper-build.sh
```

It fetches every outside project at a pinned version ([external/README.md](../external/README.md)), unpacks the IPSW,
builds the kernel, the libraries, the system image, the UEFI and the boot image. If it stops, read the message: it says
what is missing. Run it again and it goes on where it stopped (`STEP=name` starts at a step).

What comes out, in `build/ios-hyper/out/`:

| File | What |
|---|---|
| `system27.apfs` | iOS itself (about 5 GB) |
| `boot_b-avb.img` | The boot menu and iOS's start, for the phone's slot b |
| `test-boot.img` | The same, to try from memory first |

Your phone gets its own identity (serial number, addresses) from a seed made on the first build and kept in
`~/.config/hakios/identity/popsicle`: keep that file, and the phone stays the same device to iOS and your apps.

## 5. Put iOS on the phone's storage

Phone in HyperOS, connected as in step 3:

```sh
tools/ios-hyper/phone/install-system.sh build/ios-hyper/out/system27.apfs
```

It asks how much storage iOS gets: **64, 128 or 256 GB** (taken from HyperOS's free space). It copies the image to the
phone, makes Android's reserved storage area with it (a "DSU", Android's own Dynamic System Update) and switches that
area off for Android, so HyperOS starts as before. This takes a while (it writes the whole area).

Near the end the phone may restart by itself: that is normal. Leave it connected; if the boot menu shows, choose
**HyperOS**. The script waits for HyperOS (up to 15 minutes) and then finishes by itself. If the script was stopped
before it said "done", run this once the phone is back in HyperOS:

```sh
tools/ios-hyper/phone/install-system.sh --finish
```

- Undo: `adb shell su -c 'gsi_tool wipe'` (this deletes iOS and its data).
- A newer iOS system later: section 9 puts it on the phone and keeps your apps, photos and settings.
- This step is new: if anything goes wrong, please report it.

## 6. Put the boot menu and iOS on slot B

iOS's start (its kernel and first files, about 85 MB) lives in the phone's second slot, **slot b**, which HyperOS does
not use. This step writes it there, but leaves the phone starting HyperOS as before. Phone in HyperOS, connected:

```sh
adb push build/ios-hyper/out/boot_b-avb.img tools/ios-hyper/phone/ios-hyper-setup.sh \
    tools/ios-hyper/phone/ios-hyper-service.sh tools/ios-hyper/phone/ios-hyper-switch.sh /data/local/tmp/
adb shell su -c 'sh /data/local/tmp/ios-hyper-setup.sh /data/local/tmp/boot_b-avb.img'
```

The setup checks everything first, backs up what it changes into `/data/local/tmp/ios-hyper-backup/` (copy that to your
computer), copies HyperOS's own firmware from slot a to slot b, writes slot b, and installs a small service that keeps the
menu after HyperOS starts. It does not switch slots: the phone still starts HyperOS.

## 7. Try it once from memory

Turn the phone off, then hold **Power + Volume Down** until the fastboot screen shows, and connect it:

```sh
fastboot boot build/ios-hyper/out/test-boot.img
```

The boot menu shows: **Volume** keys move, **Power** chooses. Choose **iOS**: it starts from what step 6 wrote. (Without
step 6 the menu says "iOS not found": the menu itself comes from memory, iOS's start always from slot b.) Restart and you
are back in HyperOS.

When it worked, make the menu permanent: slot b becomes the one the phone starts from.

```sh
adb shell su -c 'sh /data/local/tmp/ios-hyper-switch.sh'
```

From now on, every time the phone turns on, the menu asks: **HyperOS** (first), **iOS**, **Restart**, **Shut Down**.

**Shut Down** (in the menu, or iOS's own in Settings) switches the phone off. With the USB cable in, the phone's charger
chip would switch it straight back on, so instead both screens go dark while it charges, like a locked phone: press
**Power** for the menu. Unplug the cable and it switches fully off within a few seconds. Switching on with the power
button while the cable is in shows this dark screen first; press **Power** once more for the menu.

## 8. Using iOS

- **App Store: not yet for everyone.** Everything for it is built in, but it needs two personal things made with a Mac's help: (1) an Apple ID already signed in
  (signing in on the phone itself does not work yet; how the developer's phone got its account is not yet written up),
  and (2) a key file to unlock downloaded apps. For (2), on your own Apple-silicon Mac: build unfairplay there as its README says
  (https://github.com/DrWhax/unfairplay), run `sudo ./unfairplay export-enrollment --output enrollment.snapshot`, copy the
  file to your build computer and build again with `ENROLLMENT_SNAPSHOT=/path/to/enrollment.snapshot` in
  `ios-hyper.conf` (`STEP=system ./ios-hyper-build.sh`) and put the new system on the phone as in section 9. The file is personal: never share it, nor an image built with it.
- **App Store region:** the build uses the United States store. Another country: `STORE_COUNTRY=<number>` in
  `ios-hyper.conf` (Apple's storefront number of your Apple ID's country).
- **Your own wallpaper:** `WALLPAPER_IMAGE=/path/to/picture.png` in `ios-hyper.conf`; or one of Apple's colour stripes:
  `WALLPAPER=yellow` (green, yellow, orange, red, purple, blue, black). Without either, the yellow stripes.
- **Languages:** iOS comes in English and Chinese (Simplified, Traditional and Hong Kong, with the Chinese keyboards);
  choose in Settings > General > Language & Region. For other languages put their codes in `ios-hyper.conf`, for example
  `LANGUAGES="en zh ja ko"`, or `LANGUAGES=all` for every language (about 3 GB more). Then build the system again
  (`STEP=system ./ios-hyper-build.sh`) and put it on the phone as in section 9: your apps, photos and settings stay.
- **Tweaks:** Sileo is installed; tweaks for iOS 27 (rootless, arm64e) work.
- **From HyperOS straight to iOS:** `su -c sh /data/adb/ios-hyper/restart-to-ios.sh` (in a terminal app on the phone, or
  through adb) restarts into iOS once, without the menu.

## 9. Updating iOS without erasing it

When you build a newer iOS system (a new version of this project, more languages, another wallpaper), you can put it
on the phone and keep everything you have in iOS: apps, photos, messages, settings. Only iOS's system is replaced;
iOS's data is not touched. As before any change, back up what matters.

Phone in HyperOS, connected as in step 3. First a check, which changes nothing:

```sh
tools/ios-hyper/phone/update-system.py build/ios-hyper/out/system27.apfs
```

It looks at everything first: that the phone has iOS's storage area from step 5, where exactly iOS's system and iOS's
data lie in it, and that the new system was built by this project and fits in the room before the data. Then it says
what it would write, and writes nothing. If anything is not as expected, it stops and says why; nothing has been
changed then.

If the check ends with "dry run: nothing was written", put the new system on the phone:

```sh
tools/ios-hyper/phone/update-system.py build/ios-hyper/out/system27.apfs --write
```

It copies the system to the phone, writes it, reads it back to compare, then deletes the copy. This takes a few
minutes. Keep the phone in HyperOS until it says "done", then start iOS from the boot menu.

- If the cable comes out while it writes, the phone finishes by itself. Connect it again and run the same command with
  `--compare` instead of `--write`: it only reads, and says whether the phone has the new system now.
- If the write stops half way, iOS does not start until you run `--write` again and it finishes. Your data stays as
  it was.
- A system bigger than the room before iOS's data (about 8.3 GB) cannot go in this way: the tool refuses it.
- Never copy a system image onto the phone another way (for example with `dd` onto the files in `/data/gsi`): that
  can destroy iOS's storage area and everything in it.
- This is new. The check and `--compare` have run on a real phone; `--write` has not yet. Back up what matters
  first, and please report how it went.

## 10. HyperOS updates

A HyperOS system update writes into the other slot, and that is the menu's slot b. Updating with the menu installed has
not been tried: before an update, go back to plain HyperOS (section 11, "the menu only"), update, then do steps 6 and 7 again.

After an update HyperOS usually runs from **slot b** (`adb shell getprop ro.boot.slot_suffix` prints `_b`), and the setup
in step 6 needs it in slot a: it stops and changes nothing. Making the menu go into whichever slot HyperOS is not using is
planned; until then, a phone whose HyperOS runs from slot b cannot take the menu yet. This is about the slot, not about the
HyperOS version.

## 11. Back to plain HyperOS

- **The menu only:** `adb shell su -c 'touch /data/adb/ios-hyper.off'`, then in fastboot (**Power + Volume Down**):
  `fastboot set_active a`. The phone starts HyperOS directly; slot b is left alone.
- **iOS's storage too:** `adb shell su -c 'gsi_tool wipe'`.
- **If the phone does not start:** hold **Power + Volume Down** until the fastboot screen stays, then
  `fastboot set_active a` (or flash your backups from step 6).

## Questions and problems

Open an issue on GitHub with what you did and what the build or the phone said.
