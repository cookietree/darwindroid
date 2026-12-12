# DarwinDroid

DarwinDroid is an Android app and a set of build tools that boot macOS 27.2 in a virtual machine of the Android
Virtualization Framework (AVF) on a Samsung Galaxy Tab S11. No root; the bootloader stays locked. The app shows the guest's
screen, passes touch, mouse and keyboard input, and serves the guest's GPU, sound, network, clipboard, battery state and tablet
storage.

**This repository and its releases contain no Apple software.** You obtain the macOS restore images yourself, build the
system on your own PC and import it into the app. Read [Licence and responsibility](#licence-and-responsibility) first.

## Demo

Recorded on the test tablet. Boot, from the app start to the desktop (6x speed, about 2 minutes in real time):

![Boot to the desktop, 6x speed](media/darwindroid-boot.gif)

Mouse and Liquid Glass (real time, 40 seconds): Control Center, the Apps view, Calculator, Finder and System Settings →
Appearance. The mouse is a virtual USB mouse created over adb with Android's `hid` tool and moved by a script; it reaches the
guest the same way a real mouse does.

![Control Center, Apps, Calculator, Finder and System Settings with a mouse](media/darwindroid-glass-mouse.gif)

The MP4 files are next to the GIFs in [`media/`](media/).

## Requirements

- **The tablet.** Samsung Galaxy Tab S11, model SM-X736N. It is the only device tested.
- **AVF that runs custom, non-protected VMs.** DarwinDroid starts its VM through AVF's `VirtualMachineManager` with a raw VM
  configuration (its own firmware and disks). This needs a hypervisor and AVF build that allow it; on the Tab S11 that is
  MediaTek's GenieZone with `ro.boot.hypervisor.vm.supported=1`. A device without AVF, or whose AVF runs only protected VMs or
  Microdroid, cannot run DarwinDroid. Other devices with AVF are untested and need their own device tree and boot disk.
- **adb.** Two AVF permissions are `development` permissions that only `adb shell pm grant` can give, and the app uses AVF
  classes hidden from apps (`hidden_api_policy`). See [Install](#3-install-the-app).
- **Your own macOS.** Two restore images (IPSW) of the supported builds (below). The project publishes no download addresses
  and downloads nothing for you.
- **A PC to build on.** Linux x86-64 for the system (WSL2 Ubuntu 24.04 works; Docker; tens of GB free; hours the first time) and a
  Mac with Homebrew for the firmware. The app builds on a Mac; its native libraries build on Linux or a Mac with the Android
  NDK r28c.
- **Space on the tablet.** About 30 GB per installed system, plus the imported folder (about 19 GB) while importing.

## Tested configuration

| | |
|---|---|
| Device | Galaxy Tab S11 SM-X736N, MediaTek Dimensity 9400+ (MT6991), Mali-G925-Immortalis MC12; bootloader locked |
| Android | One UI 9.0, Android 17 (API 37), build CP2A.260605.016.X736NKOSACZK3; hypervisor GenieZone |
| macOS | 27.2: system build 26B8125 (role `os`), kernel collection and device tree from build 26B123 (role `kernel`, virtual Mac) |
| Kernel | XNU xnu-12377.121.6 with the patches in `avf/patches/xnu-12377`, adapted to the kexts of macOS 27 (`avf/k27`) |
| VM | 4 vCPUs (2 performance, 2 efficiency), 6 GiB; a 4 GiB profile also exists. Display 1280x800, or 2560x1600 HiDPI ("Sharp") |

Only the builds in [`avf/disk/supported-macos.json`](avf/disk/supported-macos.json) are accepted; the host tools and the app
refuse others. Do not use Software Update in the guest: a new build needs a new system.

## Status

Works:

- Boot to the desktop with automatic login.
- Drawing with the tablet's GPU. The guest's Metal calls go over vsock to the app, which runs them on the Mali GPU through Vulkan
  ([metal2vulkan](https://github.com/steelbrain/metal2vulkan)). The desktop, Liquid Glass, Safari, video playback, Maps and many
  other apps draw.
- Touch, keyboard and a pointer mode; HiDPI mode.
- Devices connected to the tablet. A Bluetooth or USB mouse, touchpad or keyboard works in macOS through Android's input, and
  sound follows the tablet's output (speaker, wired or Bluetooth headphones). macOS itself has no Wi-Fi or Bluetooth hardware:
  its own Wi-Fi, Bluetooth and AirDrop controls do nothing.
- Network through the tablet's connection (Wi-Fi or mobile data; NAT in the app). macOS sees it as a wired network.
- Sound output, clipboard in both directions, battery level and charging state in the menu bar, the tablet's shared storage at
  `/Volumes/Tablet`, Spotlight.
- Sending files to an iPhone, a Mac or a Galaxy device: in Finder, right-click a file and choose **Quick Actions > Send with
  tablet (Quick Share)**. The file goes to the tablet's Quick Share, where you pick the receiver; Quick Share on One UI 9 can
  send to Apple devices (AirDrop). Opening Quick Share from macOS was confirmed on the test tablet; delivery to an Apple device
  was not tested. Files the tablet receives with Quick Share are visible under `/Volumes/Tablet` (Quick Share saves them under
  `Download`).
- Importing a system from a folder on the tablet (for example `Download/`) with Android's folder picker.

Does not work, or not yet:

- **Signing in with an Apple Account** (iCloud, App Store purchases, Messages, FaceTime). Apple's servers check that the device
  is genuine Apple hardware. A VM on a tablet has no such identity, and this project does not imitate one.
- FairPlay-protected media (Apple Music, Apple TV app playback).
- 8 vCPUs (the hypervisor stops the VM).
- Some Metal workloads. For example, Geekbench's GPU test crashes in the GPU server.
- The tablet camera as a macOS camera: the camera extension registers, but streaming is untested.
- The microphone: the driver is in place; see [`audio-mic.md`](avf/docs/reports/audio-mic.md) for what was and was not
  confirmed.

## Performance

Geekbench 7.1.0 and 7-Zip 26.06 on the test tablet, plugged in, 2026-12-11. "Tablet" is the benchmark run directly on Android
(8 cores); "macOS guest" is the same benchmark in DarwinDroid (4 vCPUs, 6 GiB).

| Benchmark | Tablet | macOS guest | Guest / tablet |
|---|---|---|---|
| Geekbench 7 CPU, single-core | 2324 | 1780 | 77% |
| Geekbench 7 CPU, multi-core | 8086 (8 cores) | 3405 (4 vCPUs) | 42% |
| 7-Zip, 1 thread (MIPS) | 8007 | 7238 | 90% |
| 7-Zip, 4 threads (MIPS) | 32141 | 23169 | 72% |
| Geekbench 7 GPU | 17785 (Vulkan) | did not finish | — |

Most of the multi-core gap is 4 vCPUs against 8 cores. Conditions and findings: [`benchmark.md`](avf/docs/reports/benchmark.md).

## How it fits together

```
Galaxy Tab S11 (Android, AVF + GenieZone)
 └─ DarwinDroid app (avf/app)                 starts the VM through AVF, shows its display, owns the devices
     ├─ libddgpu.so + libnmb.so                GPU server: Metal calls from the guest → metal2vulkan → Vulkan on Mali
     ├─ libddnet.so                            guest network (NAT) and the tablet folder share (NFS)
     └─ VM: edk2 firmware (avf/firmware) → boot loader → XNU (avf/patches/xnu-12377, avf/k27) → macOS 27.2
             guest drivers and helpers: avf/kext, avf/metal, avf/gpu/remote, avf/audio, avf/net, avf/clip, avf/power, avf/camera
```

| Path | What |
|---|---|
| `avf/app` | The Android app (Java, built without Gradle by `build.sh`) |
| `avf/disk` | Host tools that turn your restore images into a system folder: `make-system.sh`, `check-ipsw.py`, disk staging |
| `avf/k27`, `avf/patches`, `avf/adt` | Kernel collection, XNU and upstream patches, device tree |
| `avf/firmware` | edk2 patches and build |
| `avf/kext`, `avf/metal`, `avf/gpu`, `avf/audio`, `avf/net`, `avf/clip`, `avf/power`, `avf/camera` | Guest drivers and the app's matching parts |
| `avf/wsl` | Build environment (WSL Ubuntu 24.04, x86-64) |
| `avf/docs` | Bring-your-own-macOS guide and the reports behind each part |
| `avf/tools` | Release checks |

The engineering log is [`avf/README.md`](avf/README.md); the reports are in [`avf/docs/reports/`](avf/docs/reports/).

## Building and installing

This is a development project, not a one-click installer.

### 1. Build the system (on a PC)

Follow [`avf/docs/bring-your-own-macos.md`](avf/docs/bring-your-own-macos.md): set up the build environment with
`avf/wsl/bootstrap.sh`, check the two restore images with `avf/disk/check-ipsw.py`, build the firmware with
`avf/firmware/build.sh` (Mac), and run `avf/disk/make-system.sh`. The result is a folder such as `macos-27.2-26B8125/` with
`manifest.json`, `edk2-display.fd`, `boot.img` and `macos.img.gz`.

### 2. Build the app

Or take `darwindroid.apk` from the [releases](../../releases). Each release has the source of the APK's `libnmb.so` beside it
(`libnmb-source-*.tar.gz`, made by `avf/gpu/nmb/source-archive.sh`).

`avf/app/build.sh` (Android SDK build-tools 37, platform 36, JDK 21). The native libraries come from
`avf/gpu/nmb/build-android.sh` (libnmb.so, Linux), `avf/gpu/remote/build-app-lib.sh` (libddgpu.so) and
`avf/net/app/build-app-lib.sh` (libddnet.so). Without them the app builds, but the guest has no GPU and no network.

### 3. Install the app

Turn on Developer options → Wireless debugging, connect adb, then:

```sh
adb install darwindroid.apk
adb shell pm grant dev.darwindroid.app android.permission.MANAGE_VIRTUAL_MACHINE
adb shell pm grant dev.darwindroid.app android.permission.USE_CUSTOM_VIRTUAL_MACHINE
adb shell settings put global hidden_api_policy 1        # undo: adb shell settings delete global hidden_api_policy
# optional, for /Volumes/Tablet in the guest:
adb shell appops set dev.darwindroid.app MANAGE_EXTERNAL_STORAGE allow
```

### 4. Import the system

Copy the system folder to the tablet, for example into `Download/`. In the app: **Import from a folder**, choose the folder
(the one that holds `manifest.json`), **Use this folder**, **Allow**. The app checks the manifest against its list of
supported builds, unpacks the disk and verifies each file's SHA-256. Keep the screen on and the app in front while it
imports. Afterwards the folder in `Download/` can be deleted.

With one system installed, the app boots it when it starts. The settings open from the app icon's long-press menu, the bar at
the top of the app, or the notification while the VM runs. The guest account is the one given to `make-system.sh --user`.

## Licence and responsibility

- This project's code is licensed under BSD-2-Clause-Patent ([`LICENSE`](LICENSE)). Some files carry other licences: the XNU
  patches APSL-2.0, the patches to metal2vulkan GPL-2.0-or-later OR LGPL-3.0-or-later, parts taken from AdrenoMetal MIT,
  Android stubs Apache-2.0. See
  [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md), the SPDX header of each file and [`REUSE.toml`](REUSE.toml).
- The APK contains `libnmb.so`, which includes metal2vulkan under LGPL-3.0-or-later. Its notices, and how to get its source and
  replace it, are inside the APK (`assets/licenses/`).
- Apple's macOS software licence permits installing and virtualizing macOS only on Apple-branded hardware. A Galaxy tablet is not
  Apple hardware, so running macOS on it is outside that licence. Whether you do it is your decision and your responsibility.
  The files you build contain Apple's software: do not share them. This is not legal advice.
- The demo recordings in `media/` show macOS's user interface as it ran on the test tablet.
- "Apple", "macOS", "Metal" and "XNU" are trademarks of Apple Inc.; "Galaxy" of Samsung Electronics; "Android" of Google LLC.
  This project is not affiliated with or endorsed by any of them.

## Credits

[macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) (licensed files only) and its boot loader and kernel patch set,
AdrenoMetal, [metal2vulkan](https://github.com/steelbrain/metal2vulkan),
[edk2](https://github.com/tianocore/edk2) and [edk2-gunyah](https://github.com/Droid-VM/edk2-gunyah). Sources, commits and licences are in
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).
