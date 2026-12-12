# Third-party notices

This repository's own code is licensed under BSD-2-Clause-Patent (see `LICENSE`). Some files are adapted from, patch, or
build against third-party projects; this file lists each one, the files concerned, and the licence that applies. Licence
texts are in `LICENSES/` (REUSE layout). Per-file details are in each file's SPDX
header and in `REUSE.toml`.

Nothing in this repository is Apple software, and no Apple software is distributed with it. Building and running it
requires a macOS restore image that you obtain yourself from Apple, under Apple's licence terms. "Apple", "macOS", "Metal"
and "XNU" are trademarks of Apple Inc.; "Galaxy" is a trademark of Samsung Electronics; "Android" is a trademark of Google
LLC. This project is not affiliated with or endorsed by any of them.

## 1. Code adapted into this repository

### macOS-DroidVM (Droid-VM/macOS-DroidVM, commit 524d27b)

Only files that carry an SPDX licence identifier upstream were adapted. They are BSD-2-Clause-Patent; the licence files next
to them name "ArmVirtPlatform contributors" (`overlay/droidvm/drivers/*/LICENSE`); the other files name no holder, and are
credited here as "macOS-DroidVM contributors".

| Our file | Upstream file (524d27b) | Licence |
|---|---|---|
| `avf/kext/AVFInput/AVFInput.cpp` | `overlay/kext/DroidVMInput/DroidVMInput.cpp` | BSD-2-Clause-Patent |
| `avf/kext/AVFVirtioBlock/AVFVirtioBlock.cpp` | `overlay/droidvm/drivers/NativeVirtioBlock/NativeVirtioBlock.cpp` | BSD-2-Clause-Patent (ArmVirtPlatform contributors) |
| `avf/kext/AVFVirtioBlock/AVFVirtioPci.h` | `overlay/droidvm/drivers/NativeVirtioBlock/NativeVirtioPci.h` | BSD-2-Clause-Patent (ArmVirtPlatform contributors) |
| `avf/kext/AVFDisplayLink/AVFDisplayLink.cpp`, `avf/kext/AVFVsock/AVFVsock.cpp` | virtqueue set-up from `NativeVirtioBlock.cpp` and `overlay/droidvm/drivers/NativeVirtioInputPci/NativeVirtioInputPci.cpp` | BSD-2-Clause-Patent (ArmVirtPlatform contributors) |
| `avf/kext/AVFAccelerator/AVFAccelerator.cpp` | `overlay/kext/DroidVMGpuKext.cpp` (the `AGXAccelerator` class shape) | BSD-2-Clause-Patent |
| `avf/metal/AVFSoftMetal.mm` | a few accessors from `overlay/metal/NativeAdrenoMetalPlugin.mm` | BSD-2-Clause-Patent |
| `avf/patches/macos-droidvm/*.patch` | changes to `overlay/kext/DroidVMDisplay/DroidVMDisplay.cpp` | BSD-2-Clause-Patent |

macOS-DroidVM has no repository-level licence. Its unlicensed files are not copied here; the build scripts fetch the
macOS-DroidVM tree at build time (`avf/k27/build.sh`, `avf/metal/build.sh`, the guest components' `build-guest.sh`,
`avf/disk/*`, `avf/adt/make-avf-adt.py`) and nothing from it is redistributed. Two of our files touch unlicensed upstream
files and hold only our changes plus the minimum context: `avf/k27/product-avf.json` (configuration values adapted from
`configs/product-k27.json`) and `avf/patches/macos-droidvm/0006-*.patch` (changes to `configs/kc-keep.txt` and
`k27/kc-build27.py`).

### AdrenoMetal Metal frontend (UniXNU/AdrenoMetal, commit bfb49d4)

The guest's `AVFRemoteMetal.bundle` (`avf/gpu/remote/metal/`) is AdrenoMetal's Metal frontend (`NativeBridgeMetalFrontend.mm`
and its headers; MIT, Copyright (c) 2026 NativeMetal contributors), fetched at the pinned commit and built unchanged at build
time, linked with our remote bridge `avf/gpu/remote/guest/nmb-remote.c`. The frontend's source is not copied into this
repository. `avf/gpu/remote/app/ddgpu.c` and `avf/gpu/remote/guest/nmb-remote.c` implement the C interface declared in
AdrenoMetal's `bridge/NativeMetalObjects.h` (MIT).

### UniXNU-droidvm (Droid-VM/UniXNU-droidvm, commit 283f251)

BSD-2-Clause-Patent, "Copyright (c) 2026, UniXNU contributors" (repository `LICENSE`).

- `avf/patches/xnu-12377/0001-serial-…patch`: from `ipados27/patches/xnu-12377/droidvm-serial-uarts.patch`, rebased. Being a
  modification of XNU, the patch is distributed under APSL-2.0 (section 3 below).
- `avf/disk/stage-avf-disk.py`: Setup Assistant and directory-service constants and the shadow-hash record layout, as in
  `ipados27/scripts/make-macos-data-seed.py`.

### QEMU

`avf/kext/AVFInput/AVFInput.cpp` (via DroidVMInput) uses the keyboard, tablet and mouse HID report descriptors of QEMU's
`hw/input/hid.c` / `hw/usb/dev-hid.c`:

    Copyright (c) 2005 Fabrice Bellard
    Copyright (c) 2007 OpenMoko, Inc.

    Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
    documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
    rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
    persons to whom the Software is furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
    Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
    WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
    COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
    OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

### Interoperability data

- `avf/kext/AVFInput/AVFInput.cpp`: the HID usage to Linux key code table (as in Linux `drivers/hid/usbhid/usbkbd.c`), and
  the 191-byte report descriptor of Apple Virtualization's virtual USB touch screen, which macOS's multitouch driver
  requires. Both are fixed by the interfaces they describe and are kept only for interoperability.
- `avf/metal/AVFSoftMetal.mm`: instruction-word checks of macOS 27.2 SkyLight and QuartzCore, used only to confirm a patch
  site before patching it at run time; when a check fails the feature stays off. Most checks compare one to four words; one
  compares the 56 words of the loop its patch depends on.

### AOSP Virtualization framework

`avf/app/stubs/android/system/virtualizationservice/*.java`: compile-time declarations of hidden AVF classes, following
the AIDL of AOSP `packages/modules/Virtualization` (Apache-2.0, Copyright The Android Open Source Project). They are not
packaged into the APK; the app links against the device's framework at run time.

## 2. Patches to third-party projects (applied at build time)

| Directory | Upstream | Licence of upstream and of our patches |
|---|---|---|
| `avf/firmware/patches/edk2/` | tianocore/edk2 (`ArmPkg`) | BSD-2-Clause-Patent, Copyright (c) 2019, TianoCore and contributors |
| `avf/firmware/patches/edk2-gunyah/` | Droid-VM/edk2-gunyah 90c4d52 (`GunyahPkg`) | BSD-2-Clause-Patent (edk2 licence) |
| `avf/patches/macos-droidvm/` | Droid-VM/macOS-DroidVM 524d27b, `DroidVMDisplay.cpp` | BSD-2-Clause-Patent |
| `avf/gpu/nmb/patches/licensed-bridge-*` | UniXNU/AdrenoMetal bfb49d4 (`bridge/`) | MIT, Copyright (c) 2026 NativeMetal contributors |
| `avf/gpu/nmb/patches/licensed-m2v-*` | UniXNU/metal2vulkan 87a869f (fork of steelbrain/metal2vulkan) | GPL-2.0-or-later OR LGPL-3.0-or-later |
| `avf/patches/xnu-12377/` | Apple XNU (xnu-12377, through UniXNU) | APSL-2.0 (section 3) |

## 3. XNU patches (APSL-2.0)

The files the patches in `avf/patches/xnu-12377/` modify are Apple's, "Copyright (c) Apple Inc.", under the Apple Public
Source License 2.0 (`LICENSES/APSL-2.0.txt`), and keep their notices. As APSL-2.0 section 2.2(c) requires for published
modifications, these patches are made available under the APSL-2.0. XNU's file headers add that the rights granted "may not be
used to create, or enable the creation or redistribution of, unlawful or unlicensed copies of an Apple operating system, or
to circumvent, violate, or enable the circumvention or violation of, any terms of an Apple operating system software license
agreement."

## 4. Components in binaries we distribute

### The app's own native libraries

`libddgpu.so` (the GPU server, `avf/gpu/remote/app/`) and `libddnet.so` (the guest's network and the tablet folder share,
`avf/net/app/`) are this project's code (BSD-2-Clause-Patent). `libddgpu.so` loads `libnmb.so` by name.

### `libnmb.so` (in the app's APK)

`libnmb.so` is one shared library built by `avf/gpu/nmb/build-android.sh`, only from sources with a licence grant. It contains:

| Component | Version | Licence |
|---|---|---|
| metal2vulkan (translator and runtime) | UniXNU/metal2vulkan 87a869f (fork of steelbrain/metal2vulkan), with AdrenoMetal's runtime patches | GPL-2.0-or-later OR LGPL-3.0-or-later; **distributed under LGPL-3.0-or-later** |
| NativeMetal bridge (UniXNU/AdrenoMetal `bridge/`) | bfb49d4 | MIT, Copyright (c) 2026 NativeMetal contributors; two cache files GPL-2.0-or-later OR LGPL-3.0-or-later (distributed under LGPL-3.0-or-later) |
| Rust crates (`avf/gpu/nmb/licensed.Cargo.lock`): ash, block-buffer, cfg-if, cpufeatures, crypto-common, digest, hybrid-array, itoa, libc, serde, serde_core, serde_json, sha2, typenum | see lock file | MIT OR Apache-2.0 |
| generic-array, zmij | see lock file | MIT |
| libloading | see lock file | ISC |
| memchr | see lock file | Unlicense OR MIT |
| Rust standard library | the pinned nightly | MIT OR Apache-2.0 (with portions under other permissive licences) |

Build-time-only crates (proc-macro2, quote, syn, serde_derive, unicode-ident, version_check) and Windows-only crates
(windows-link, windows-sys) are not linked into `libnmb.so`. Before each release, regenerate this table with
`cargo about generate` (or `cargo deny check licenses`) from the lock file actually used.

**Source for `libnmb.so`.** Each APK lists in `assets/licenses/SOURCE-AND-RELINKING.txt` the exact upstream commits, the
patches (with their hashes, all in `avf/gpu/nmb/patches/` or in the pinned AdrenoMetal tree), the lock file, the toolchain and
the NDK the library was built from. A release that ships `libnmb.so` also attaches the complete corresponding source
(`libnmb-source-<version>.tar.xz`: the pinned trees with all patches applied, the lock file, the vendored crates and the build
script) next to the APK, and keeps it available as long as the APK is. You may modify metal2vulkan, rebuild `libnmb.so` with
`avf/gpu/nmb/build-android.sh`, put it in the APK in place of ours and sign the APK with your own key
(`DARWINDROID_KEYSTORE=… avf/app/build.sh`; an APK signed with another key installs after the old one is uninstalled). The app
loads `libnmb.so` by name and does not check its contents.

### UEFI firmware (`edk2-avf.fd`), if ever distributed

Built from edk2 / edk2-gunyah (BSD-2-Clause-Patent) with our patches. Before distributing a firmware binary, collect the
notices of every package the build includes from the edk2 tree (some packages carry other licences).

## 5. Not distributed

Not part of this repository or of any release, and must not be added: macOS restore images, kernels, kernel collections, disk
images and any file extracted from them; disassembly of Apple binaries; the Alpine Linux test kernel and initramfs and the
cross-built Mesa driver used for GPU experiments (GPL-2.0 and others); the WSL2 kernel and linux-apfs-rw module built on the
build host (GPL-2.0).

## 6. Ideas only

The following projects informed the design but no code was taken from them: HyperWin (nanofuxion/hyperwin, no licence),
macos-pixel8a (Rubanoxd/macos-pixel8a, GPL-3.0), the AOSP Terminal app.
