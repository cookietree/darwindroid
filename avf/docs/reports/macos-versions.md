<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Audit of macOS version dependencies and the "bring your own macOS" design (2026-12-10)

> This document is a copy of the project's working notes, edited for publication.

Method: the sources and reports under `avf/` were read on this Mac. The tablet, adb and WSL were not used. The upstream macOS-DroidVM checkout
is not on this Mac, so its scripts (`make-macos-disk.py`, `kc-build27.py`, `run-macos-vm.py`, `product.py`) could not be read. Judgments that depend on those
scripts are marked **(assumed)**, and the things to check are collected in section 10. This is not legal advice.

## 0. Answers first

| Question | Answer |
|---|---|
| Will what exists now keep working when macOS updates? | **Not automatically.** The current setup is fitted to two builds of macOS 27.2 (`26B8125` for the OS, `26B123` for the kernel collection). When a new build comes out, the disk and boot image must be rebuilt, and the build-bound parts must be fitted again. |
| Can "Software Update" be used inside the guest? | **No.** The install fails, or if it succeeds, the next boot fails (section 3). Automatic checks are already turned off. |
| How much must be redone for a minor update (27.2 → 27.3)? | Most of it is reused as is. Three things must be redone: ① relink the kernel collection, ② rebuild the disk, ③ find again the addresses used by the CPU compositing fix-up code (`AVFSoftMetal`) (128 of them appear in the source). ③ is the largest. Estimated at a few days (assumed). |
| And a major update (→ 28)? | A large job. A new upstream patch set that fits the kernel to the new kexts (the equivalent of k27) is needed, and the private display interfaces may change too. Estimated at weeks to months (assumed). |
| Which parts do not depend on the version? | The Android app, the firmware (edk2), the vsock protocols, audio, network, the tablet folder, and the app-side GPU library (`libnmb.so`). They use only public APIs or our own protocols. |
| How would we know that a new build does not fit? | Mostly things stop rather than silently go wrong. A build step stops, or a hook prints "not the QuartzCore/SkyLight of macOS 27.2" and turns itself off. So the app must **refuse builds that are not on the list** (`check-ipsw.py`). |
| Can the app ship without macOS? | **Yes.** The disk image, kernel collection, trust caches and boot image contain Apple material. These are built on the user's side from an IPSW the user downloaded. What contains only our code (the app, firmware, the kernel built from source, our kexts, guest tools) can be distributed (section 4). |
| Can it be built on the tablet alone, without a PC? | **It looks possible.** The recommended way is for the app to start a small Linux VM and build inside it. Three things must be checked first (section 5). |
| Can user data be kept across an update? | With the current disk layout this is hard to do safely. The recommended layout puts the user's home on a **separate disk**. Then the system disk can simply be rebuilt from scratch (section 7). |
| Does this solve the licensing problem? | The redistribution problem goes away. But the "Apple-branded hardware" condition of the macOS license agreement remains even when users build it themselves (section 8). |

Added in this round:

- `avf/disk/supported-macos.json`: list of supported builds (currently one, 27.2).
- `avf/disk/check-ipsw.py`: reads the version and build from an IPSW or an unpacked folder and compares them with the list. An unsupported build gives exit code 2.

## 1. What it is fitted to now

Facts checked in the repository.

| Item | Value | Evidence |
|---|---|---|
| OS volume and cryptex | macOS 27.2 build `26B8125`, identity `k114sap` | `avf/k27/product-avf.json:9-39`, `avf/README.md:210` |
| Kernel collection and DeviceTree | macOS 27.2 build `26B123`, identity `vma2macosap` | `avf/k27/product-avf.json:42-54`, [tablet-files.md](tablet-files.md) |
| Kernel source | Public `xnu-12377.121.6` + the k27 patch set from macOS-DroidVM `524d27b` + our patches 0001~0010 | [stack-guard-crashes.md](stack-guard-crashes.md), `avf/wsl/bootstrap.sh:18` |
| Version the kernel reports | `Darwin Kernel Version 25.5.0 … DEVELOPMENT_ARM64_BCM2837` | `avf/notes/xnu-first-boot-console.txt:26` |

Two points deserve attention.

- **There are two IPSWs.** The OS comes from one build and the kernel collection from another. The repository has no record of why this choice was made.
  In a design where users download them themselves, this means downloading two files of about 17 GB each. Whether one IPSW can fill both roles is
  the first thing to check (section 10, Q1).
- **The kernel source is already one generation older than the OS.** Darwin 25.5.0 is the xnu of the macOS 26 line, and the 27.2 kexts and user space run
  on top of it. "An IPSW newer than the published xnu source" is not a future case but the current state (section 2).

## 2. Version dependency tables

Risk levels: **low** (likely to work as is), **medium** (needs rechecking, sometimes breaks), **high** (almost certainly needs refitting).
"Minor" means 27.2 → 27.3, "major" means → 28. The risk ratings are the author's judgment.

### 2.1 Kernel: source and patches

| What | Where | Kind | Minor | Major | What it looks like when it breaks |
|---|---|---|---|---|---|
| All symbols and struct layouts that Apple kexts look up in the kernel. The 27.2 kexts are linked against a source-built kernel (26 line) | `avf/k27/product-avf.json:61-66`, `avf/k27/build.sh:116-123` | Kernel KPI, binary assumption | Medium | High | The KC build stops at an unresolved symbol (precedent: `_os_log_coprocessor_with_handle`, `avf/README.md:153`). Even if it passes, a panic during boot |
| k27 patch set (upstream). Adds what the 27 kexts require to the 12377 source | `avf/wsl/bootstrap.sh:18,85` | Kernel source | Medium | High (needs a new set) | Same as above |
| 0001 serial port (16550) | `avf/patches/xnu-12377/0001-…patch` (`pexpert/arm/pe_serial.c`) | Kernel source | Low | Low | `git am` fails (at build time) |
| 0002 timer IMASK, 0003 PSCI shutdown | `0002-…`, `0003-…` (`osfmk/arm64/machine_routines.c`) | Kernel source | Low | Low | `git am` fails. If missed, a hang after the first tick, a panic at shutdown |
| 0004 `cons_ops_index` | `0004-…` (`osfmk/console/serial_general.c`) | Kernel source | Low | Low | Panic at the first frame |
| 0005, 0008 AF_VSOCK socket check exception. Tied to uid 88 (`_windowserver`) and ports 5101~5116 | `0005-…`, `0008-…` (`security/mac_socket.c`) | Kernel source, account uid assumption | Low | Medium | The patch applies, but WindowServer's `socket(AF_VSOCK)` gets EPERM → the GPU path turns off and falls back to CPU compositing |
| 0006 turn off the B key for arm64 processes | `0006-…` (`osfmk/arm64/locore.s`) | Kernel source (assembly) | Low | Medium | arm64 (not arm64e) apps die during exception handling. Check with `avf/tools/exctest` |
| 0007 user-space layout on 16K boundaries | `0007-…` (`bsd/kern/mach_loader.c`, `osfmk/vm/vm_map.c`) | Kernel source | Low | Medium | Electron-type renderers die right at start |
| 0009 an ASID per address space, shared region non-global | `0009-…` (`osfmk/arm/pmap/pmap.c`, `osfmk/arm64/cpu.c`, `BCM2837.h`) | Kernel source (pmap internals) | Low | High (pmap changes often) | `git am` fails. If missed, random stack guard/PAC crashes. Check with `avf/tools/asidtest` |
| 0010 `CONFIG_VOLFS` | `0010-…` (`config/MASTER.arm64.bcm2837`) | Kernel configuration | Low | Low | Spotlight finds 0 results |
| `vsock_transport` struct declared directly | `avf/kext/AVFVsock/AVFVsock.cpp:61-85` | Private kernel header | Low (the kernel is our source) | Medium | `static_assert` at compile time. If the layout changed and this is missed, a panic |
| Kernel boot arguments: `serial=3`, `-noprogress`, `rootauth=0`, `vm_compression_limit`, `mac-amfi-launch-permissive`, `malloc-ranges-off`, `arm64_maxoffset`, `vmm-hidden=WindowServer`, etc. | `avf/k27/product-avf.json:77-82`, `avf/k27/make-avf-boot.py:38-39` | Boot arguments (some created by upstream patches) | Low | Medium | A removed argument is silently ignored. Symptoms vary (launchd fails to start, WindowServer aborts on the pixel format, etc.) |

### 2.2 Kernel collection and kexts

| What | Where | Kind | Minor | Major | What it looks like when it breaks |
|---|---|---|---|---|---|
| Number of vtable slots of base classes: `IOBlockStorageDevice` 326, `IOHIDDevice` 334, `IOAccelerator` 272 | `vtable` in `avf/kext/AVFVirtioBlock.json`, `AVFInput.json`, `AVFAccelerator.json` | Binary assumption (ABI of Apple kexts) | Medium | High | The vtable check of kc-build27 reports "problem slots". If missed, a panic |
| IOStorageFamily ABI as seen with `TARGET_OS_OSX=1` | `avf/kext/AVFVirtioBlock/AVFVirtioBlock.cpp:17-18`, `avf/k27/build.sh:37-45` | Headers and ABI | Low | Medium | Same as above |
| Lists of kexts dropped from and kept in the KC, `ARMPlatformStandIn` | `avf/k27/product-avf.json:3,74` (upstream `configs/kc-keep.txt`) | Bundle ID list | Medium | High | The KC build stops, or a panic during boot from a missing dependency |
| Tool that moves the code of NFS and other kexts. Verified with the 27.2 vma2 KC | `avf/k27/kc-move-text.py:1-29` | Binary assumption (instruction patterns) | Medium | Medium | Stops the build when it meets a word it cannot fix (by design) |
| The class name `AGXAccelerator`, the `MetalPluginName` and `MetalPluginClassName` properties | `avf/kext/AVFAccelerator.json`, `avf/kext/AVFAccelerator/AVFAccelerator.cpp:22-38` | Private convention (read by IOGPU) | Low | Medium | No Metal device → WindowServer gives up after 30 seconds |
| DroidVMDisplay: the IOMobileFramebuffer user client that WindowServer talks to | Upstream `overlay/kext/DroidVMDisplay`, `avf/patches/macos-droidvm/0001~0005, 0007` | Private user client ABI | Medium | High | No picture, or WindowServer crashes repeatedly |
| HID property names (`displayUUID`, `DefaultMultitouchProperties`) and the virtual touch screen descriptor | `avf/kext/AVFInput/AVFInput.cpp:448-497` | Private property names | Low | Medium | Touch is not mapped to the screen |
| ADT: a text patch on top of the upstream tool. The marker strings must appear exactly once | `avf/adt/make-avf-adt.py:26-29,70-81` | Tool internals, DeviceTree properties | Low | Medium | If a marker is not found, the build stops ("the upstream ADT tool changed") |
| Trust cache format: only module versions 1 and 2 are known | `avf/k27/make-avf-boot.py:42-48,139-161` | File format | Low | Medium | Version 3 stops the build with `KeyError`. If the format changes silently, our binaries are refused (AMFI) |
| File names of trust caches and cryptexes (`141-64992-076…`, etc.) | `avf/k27/product-avf.json:13-37,59-63` | Per-build file names | High (they differ per build) | High | The inputs step cannot find the files. Every new build needs a newly written profile |

### 2.3 Display: Metal plugins

| What | Where | Kind | Minor | Major | What it looks like when it breaks |
|---|---|---|---|---|---|
| **Fixed addresses in the shared cache** (functions, vtables and GOT slots of QuartzCore and SkyLight; 128 distinct addresses appear in the source, comments included) and struct offsets | `avf/metal/AVFSoftMetal.mm:160` (base address), `837-847`, `921-922`, `1464`, `2331-2337`, `2422-2427`, `2536-2538`, `2619-2622`, `2839-2842`, `5569-5690` | Binary/offset assumption | **High** (addresses change when the build changes) | High | Each hook checks the instructions at its location before installing (`codeIs`, 33 places) and does not install if they differ. Log: `not the QuartzCore of macOS 27.2`, `not the SkyLight of macOS 27.2`, `failed (not the QuartzCore it knows)` |
| Location of the flags word inside `CA::Render::Update` | `avf/metal/AVFSoftMetal.mm:279-404` | Struct offset | High | High | Same as above (written only after the check) |
| CoreAnimation debug flag bit 11 (`CASetDebugFlags`) | `avf/metal/AVFSoftMetal.mm:264-275,506-510` | Debug option number | Low | Medium | WindowServer dies on a backdrop assert at the login screen. The log prints the name of option 11, so a name change can be seen |
| CoreAnimation debug options looked up **by name** (`CA_DISABLE_DETACHED`, etc.) | `avf/gpu/remote/metal/AVFRemoteMetal.mm:1379-1448`, `avf/metal/AVFSoftMetal.mm:427-501` | Private SPI + option names | Low | Medium | Log: `no debug option CA_DISABLE_DETACHED`. QuickTime's paused frame shows black |
| Private functions exported by QuartzCore and SkyLight (`CARenderOGLRender`, `CARenderUpdate*`, `CARenderSoftwareSetDestination`, `CGRegion*`, `_CGSDebugOptionFlags_`) | `avf/metal/AVFSoftMetal.mm:389-391,499-506,2492,4581-4665,5467-5628` | Private SPI (dlsym) | Low | Medium | If dlsym returns 0, that feature turns off |
| The `_MTLDevice` class, the `MTLDeviceSPI` protocol, private selectors such as `_setAcceleratorService:`, and SkyLight's behavior of using CPU compositing when `acceleratorPort` is 0 | `avf/metal/AVFSoftMetal.mm:1-27,5701-5734` | Private classes/selectors, behavior assumption | Low | Medium to high | Missing selectors are logged as `missing`/`stubbed` (by design). If the protocol gains a new required method, WindowServer dies on the assert in `MTLAddDevice` |
| IOGPU reads `/Library/GPUBundles/<MetalPluginName>.bundle` and accepts only subclasses of `IOGPUMetalDevice` | `avf/metal/AVFSoftMetal.mm:9-12,65-70`, `avf/disk/stage-avf-disk.py:85` | File layout, private class | Low | Medium | No Metal device. "No suitable Metal devices present after 30 seconds" |
| The framebuffer format QuartzCore picks on a virtual machine (`kern.hv_vmm_present`, boot argument `vmm-hidden`) | `avf/README.md:355-357` | sysctl, behavior assumption | Low | Medium | SkyLight aborts with "Unimplemented pixel format" |
| The display buffer is recognized by the name WindowServer gives the IOSurface (`CA Framebuffer`) | `avf/gpu/remote/metal/AVFRemoteMetal.mm:1532-1623` | Private string | Low | Medium | On the GPU path the screen does not update. After the 5-second gate it falls back to CPU compositing |
| Defaults keys `CAEnableFramebufferCompression`, `CAEnableIOSurfaceCompression`, environment variable `CA_DISABLE_FRAMEBUFFER_COMPRESSION` | `avf/gpu/remote/metal/AVFRemoteMetal.mm:1693-1698` | Defaults keys | Low | Medium | The framebuffer gets a compressed format and the screen is garbled |
| `supportsExtendedXR10Formats` and the XR10 IOSurface formats (`w30r`, `w40a`) | `avf/gpu/remote/metal/AVFRemoteMetal.mm:76-84` | Private selector, pixel format | Low | Medium | Apps die with `CAMetalLayerInvalid` (precedent: Weather) |
| The AIR format of the Metal shaders apps send (translated by the app's metal2vulkan) | `avf/gpu/nmb/patches/licensed-m2v-0001~0007`, `avf/gpu/remote/metal/metallib.py` | File format (AIR version) | Low | Medium to high | Pipeline creation is refused (`Refused`, `Unsupported`). Shows in the app log |
| List that grants the GPU by process name (`Weather`, `Games`, `Maps`, `Telegram`) | `avf/gpu/remote/metal/apps.txt` | Executable names | Low | Low | That app gets no Metal device |

`AVFRemoteMetal.mm` and `nmb-remote.c` contain no fixed addresses at all (checked with `grep`). The GPU path that is the default now (WS2) is not tied
to addresses. All fixed addresses are in `AVFSoftMetal.mm`, that is, in the **quality fix-ups of the CPU compositing path** (glass effect, shadows, dragging, flicker).
So even if a build change turns off all hooks, the screen will most likely still come up. But when the app gives no GPU answers and the guest falls back to
CPU compositing, the symptoms from before the fixes (flicker, missing glass effect) come back.

### 2.4 Disk and settings staging (stager)

| What | Where | Kind | Minor | Major | What it looks like when it breaks |
|---|---|---|---|---|---|
| Volume layout: System + merged SystemOS cryptex, Data, Preboot, VM, Update, Hardware, xART. ISC partition type GUID | `avf/disk/make-avf-disk.py:1-16,31,89-110` (the main part is upstream `make-macos-disk.py`) | File layout, boot order assumption | Low | Medium | launchd's mount-phase-1 aborts. Boot stops at "Waiting on … IOMedia" or at the mount step |
| The System volume UUID is put into the ADT | `avf/k27/make-avf-boot.py:179`, `avf/README.md:189` | Boot assumption | Low | Low | The root disk is not found |
| Image formats of the OS and cryptexes in the IPSW (AEA encryption, APFS images) | `avf/k27/product-avf.json:28-37` (`"aea": true`) | File format | Low | Medium | Unpacking fails in the inputs step |
| Whether `linux-apfs-rw` can read and write new APFS features | `avf/disk/build-apfs-ko.sh`, `avf/disk/stage-avf-disk.py:329-336` | File system format | Low | Medium | Mount failure, or fsck errors in the guest |
| Skipping Setup Assistant: `.AppleSetupDone`, 28 `SkipSetupItems`, 18 `DidSee…`, `LastSeenBuddyBuildVersion`, `.skipbuddy` | `avf/disk/stage-avf-disk.py:64-70,92-95,204-208,237` | Defaults keys, file layout | Low to medium (new panels add keys) | High | Setup Assistant appears after login (precedent: `avf/README.md:392-396`). The version and build are read from the System volume, so those values match automatically (`stage-avf-disk.py:198-201,373-374`) |
| Account creation: dslocal record, `SALTED-SHA512-PBKDF2`, admin group | `avf/disk/stage-avf-disk.py:87,211-233` | File format | Low | Low to medium | Login fails |
| Automatic login: the XOR key of `/etc/kcpassword`, `autoLoginUser` | `avf/disk/stage-avf-disk.py:88-89,251-261` | File format, defaults key | Low | Low | Stuck at the login screen |
| launchd overrides: `disabled.plist` and the labels `com.apple.audiomxd`, `com.apple.apsd` | `avf/disk/stage-avf-disk.py:83,350-358`, `avf/README.md:829` | File layout, launchd labels | Low | Medium (label names may change) | Those daemons stay disabled (no sound, no notification windows) |
| Shape of the wallpaper store `Index.plist` and `com.apple.wallpaper.choice.image` | `avf/disk/stage-avf-disk.py:96-98,264-278` | Private file format | Medium | High | Falls back to the default wallpaper. With CPU compositing it can become a white screen |
| Time zone: link to `/var/db/timezone/zoneinfo/ZONE` | `avf/disk/stage-avf-disk.py:159-175` | File layout | Low | Low | The time zone falls back to Los Angeles |
| Keyboard type, DiskArbitration alerts off, power settings, screen saver (tied to IOPlatformUUID) | `avf/disk/stage-avf-disk.py:71-82,293-303` | Defaults keys | Low | Low to medium | Keyboard identification window, "unreadable disk" alert, screen lock after 2 minutes |
| Defaults: `WebKitDebugAcceleratedDrawingEnabled`, `WebKit2.AcceleratedDrawingEnabled`, WindowManager's widget-hiding key, `reduceTransparency` | `avf/disk/stage-avf-disk.py:33-40` (option description), `--default` at build time | Defaults keys (some for debugging) | Low | Medium | Transparent layers in Safari are not drawn (YouTube icons), widget placeholders |
| Software Update automatic checks turned off | `avf/net/guest/stage-ddnetd.py:59-70` | Defaults keys | Low | Low to medium | Update notifications appear and automatic downloads start (section 3) |

### 2.5 Audio, network, tablet folder

| What | Where | Kind | Minor | Major | What it looks like when it breaks |
|---|---|---|---|---|---|
| AudioServerPlugIn (public headers only), `/Library/Audio/Plug-Ins/HAL` | `avf/audio/guest/DarwinDroidAudio.c:22`, `avf/audio/stage-guest.py:30` | Public API, documented file layout | Low | Low | The "Tablet Audio" device does not show up (`ddaudio-ctl`) |
| If the driver host's sandbox blocks AF_VSOCK, a 127.0.0.1 TCP relay is used (`AudioServerPlugIn_Network`) | `avf/audio/guest/DarwinDroidAudio.c:274-333`, `avf/audio/driver-plist.py` | Sandbox behavior assumption (with a fallback) | Low | Low to medium | Log: `AF_VSOCK refused by the sandbox … using ddaudio-relay` or `ddaudio-relay not reachable` |
| utun control socket | `avf/net/guest/ddnetd.c:256-278` | Public API (`net/if_utun.h`) | Low | Low | `connect(utun)` error in `/var/log/ddnetd.log` |
| A network service published to configd (`State:/Network/Service/…`, `OverridePrimary`) | `avf/net/guest/ddnetd.c:404-531` | Public API (SystemConfiguration) with thinly documented keys | Low | Medium | No internet. The log says it is not "primary", and as a fallback the default route is added directly |
| The NFS client kext must be in the KC, `mount_nfs` options | `avf/net/guest/tablet-mount.sh:16-29`, `avf/patches/macos-droidvm/0006`, `avf/k27/kc-move-text.py` | KC configuration, command options | Medium (when the KC is rebuilt) | Medium | Mount errors in `/var/log/darwindroid-tablet-mount.log` |
| Finder Quick Action (Automator service workflow) | `avf/net/guest/stage-ddnetd.py:74-135` | File format | Low | Medium | The action does not show in the menu |
| Our LaunchDaemon labels (`com.avf.console-shell`, `dev.darwindroid.*`) | `avf/disk/stage-avf-disk.py:113-126`, `avf/audio/stage-guest.py:104-112`, `avf/net/guest/stage-ddnetd.py:201-224` | Public format (launchd plist) | Low | Low | The service does not start (`launchctl print system/LABEL`) |
| Signing of guest binaries and their trust cache registration (CDHash, SHA-256 CodeDirectory) | `avf/k27/make-avf-boot.py:89-136,210-217` | Public format (xnu source) | Low | Low to medium | Execution refused (`Killed: 9`), plugin load failure |

### 2.6 Version-independent parts

- Android app (`avf/app`): uses only the AVF AIDL and our vsock protocols. It knows nothing of macOS internals. It is tied to hidden Android APIs,
  but that is a matter of Android updates, not macOS.
- Firmware (`avf/firmware`), the boot loader and DarwinBoot: independent of the macOS version. However, the way DarwinBoot passes the KC and ADT is tied to the
  kernel's boot argument structure, and we build that kernel from source.
- The vsock protocols (`avf/gpu/remote/ddgpu-wire.h`, `avf/audio/ddaudio-wire.h`, `avf/net/ddnet-wire.h`) and `libnmb.so`.

## 3. xnu source and Software Update

### 3.1 When the IPSW is newer than the public xnu source

That is already the case now. The kernel is `xnu-12377.121.6` (Darwin 25.5.0), while the kexts and user space are 27.2. This works because the upstream
k27 patch set bridges the gap. With a new IPSW, these are the places that can break:

1. **kext → kernel symbols.** If an Apple kext looks for a new kernel function, the KC link stops. There is a precedent: RTBuddy
   looked for `_os_log_coprocessor_with_handle`, so AppleARMPlatform, which pulls in that kext, was replaced with `ARMPlatformStandIn`
   (`avf/README.md:152-154`). The remedy is to drop that kext, make a stand-in, or add the function to the kernel.
2. **Struct and vtable layouts.** A kext fixes the layout of kernel classes (`IOService`, etc.) at compile time. If the kernel's layout differs, the link
   passes but it panics at run time. The vtable check of kc-build27 catches some of these.
3. **User space → kernel.** If the new user space uses new system calls, Mach traps, sysctls or commpage fields, the old kernel does not have them.
   Processes then die or features silently drop out. This is the hardest kind to find.
4. **Private interfaces between security kexts and the kernel.** AMFI, Sandbox and the trust cache format belong here. Our trust cache code
   stops on an unknown module version (`avf/k27/make-avf-boot.py:147`).
5. **Our 10 patches.** They touch small, stable files. As long as the same xnu source is used, they need no reapplying. They are refitted only when moving
   to a new xnu source. Patch 0005 notes that `security/mac_socket.c` is the same file across the public 12377 tags.

A minor update may or may not hit 1~4. Only trying it will tell. For a major update, 1~4 should be assumed to happen, and
either upstream releases the equivalent of the k27 set or we build it ourselves. If Apple publishes the xnu source of 27 or 28, the work gets easier,
but Apple decides when. Whether the xnu source of macOS 27 is public now was not checked this time (a search did not find it).

### 3.2 Why Software Update inside the guest cannot be used

1. **The boot chain is different.** A macOS update fetches boot files personalized for this device from Apple's signing server and puts them where iBoot
   reads them. Our VM has neither iBoot nor a Secure Enclave; the boot loader → DarwinBoot loads our KC from `boot.img`. There is no reason the personalization step
   would pass (assumed: not tried).
2. **Even if the install succeeds, the boot fails.** An update replaces only the System volume with the new build. The KC, ADT and trust caches are in `boot.img` and
   stay at the old build. The CDHashes of the new system binaries are not in the old trust cache, so they are not accepted as platform binaries. The old kexts and
   the new user space also do not match.
3. **The System volume is not in the shape Apple expects.** It has no sealed snapshot (`rootauth=0`, `avf/README.md:194`), and the SystemOS cryptex is
   merged into the System volume (`avf/disk/make-avf-disk.py:2-3`). An update is a delta that assumes the sealed original.
4. **Build-bound code turns off.** These are the addresses from section 2.3.

What is in place now: `stage-ddnetd.py` turns off the automatic checks, automatic downloads and automatic installs of `com.apple.SoftwareUpdate`
(`avf/net/guest/stage-ddnetd.py:59-70`). It cannot stop a user from pressing "Update Now" in System Settings.

Recommendations:

- After boot, the app reads the guest's build (already printed in the console banner: `avf/disk/stage-avf-disk.py:99`) and warns if it differs from the
  build recorded for the image.
- Test whether managed settings can defer or hide the update screen. Do not turn off `softwareupdated` itself: it is also used to download system
  assets (`avf/README.md:585-586`).

## 4. Build products and Apple material

| Product | Made by | Apple material | Distribution |
|---|---|---|---|
| `macos.img` (GPT + APFS container) | `avf/disk/make-avf-disk.py` | **Yes.** All of macOS | No. Built on the user's side |
| `macos.img.gz`, `*.patch.gz` (disk deltas) | `avf/vm/run.sh`, `avf/disk/make-avf-patch.py` | **Possibly.** Changed blocks can contain Apple files | No |
| `kernelcache.release.vma2`, `kc27.bin` | Extracted from the IPSW | **Yes** | No |
| `kc-k27.bin` (kernel collection) | `avf/k27/build.sh kc` | **Yes.** Hundreds of Apple kexts + our kernel and kexts | No. Linked on the user's side |
| `kernel-k27.macho` (kernel only) | `avf/k27/build.sh kernel` | No. xnu source (APSL-2.0) + k27 set + our patches | Yes. Needs the source-location notice of APSL 2.3. The k27 set (macOS-DroidVM) has no repository license, so it is fetched at build time ([THIRD_PARTY_NOTICES.md](../../../THIRD_PARTY_NOTICES.md)) |
| Objects of our kexts (AVFVirtioBlock, AVFDisplayLink, AVFAccelerator, AVFInput, AVFVsock, upstream's DroidVMDisplay, etc.) | `avf/k27/build.sh kexts` | No. But compiled with Apple's headers | Yes (caveat below) |
| `DeviceTree.vma2macosap.im4p` | Extracted from the IPSW | **Yes** | No |
| `kernel.macho.adt` (ADT) | `avf/adt/make-avf-adt.py` | **Needs checking.** Built from the VM's FDT, but whether the upstream tool uses Apple's DeviceTree as a base could not be read (Q3) | Built on the user's side anyway, because it differs with each device's FDT |
| Apple's 3 trust caches | Extracted from the IPSW | **Yes** | No |
| `kernel.macho.trustcache` (our module + Apple modules) | `avf/k27/make-avf-boot.py` | **Yes** (the Apple modules go in as they are) | No. Merged on the user's side |
| `boot.img` | `avf/k27/make-avf-boot.py` | **Yes** (contains the KC and trust caches) | No. Assembled on the user's side |
| The boot loaders (`BOOTAA64.EFI`, `DarwinBoot.efi`) | `avf/k27/build.sh image` | No (BSD-2-Clause-Patent) | Yes |
| `edk2-avf.fd`, `edk2-display.fd` | `avf/firmware/build.sh` | No (edk2, BSD) | Yes |
| Guest binaries: `AVFSoftMetal.bundle`, `AVFRemoteMetal.bundle`, `DarwinDroidAudio.driver`, `ddaudio-relay`, `ddaudio-ctl`, `ddnetd`, test tools | Each `build*.sh` | No. Our code. Compiled with the macOS SDK and linked dynamically to system libraries | Yes (caveat below) |
| metallib | `avf/gpu/remote/metal/metallib.py` | No. Only our shader (`dd-probe.ll`). The pipeline neither creates nor contains Apple's metallibs | Yes |
| Shader cache on the tablet (the app's `cacheDir`) | `libnmb.so` at run time | **Yes (derived).** Translations of Apple shaders sent by the guest | Never leaves the device. Also excluded from backups |
| `libnmb.so`, `libddgpu.so`, `libddnet.so` | `avf/gpu/nmb/build-android.sh`, etc. | No | Yes (`PINS=licensed` only, section 4 of [THIRD_PARTY_NOTICES.md](../../../THIRD_PARTY_NOTICES.md)) |
| `darwindroid.apk` | `avf/app/build.sh` | No | Yes |
| `disk.json`, `boot.json`, `supported-macos.json` | Each tool | No (UUIDs, hashes, version strings) | Yes |
| Disassembly notes, address tables in the drag/glass working notes | Analysis notes (not published) | **Yes** (disassembly) | No |

Two points of caution (facts only):

- Our kexts and guest binaries are compiled with headers from the Apple SDK. The build environment is a GitHub mirror of the SDK and AppleClang inside Darling
  (`avf/README.md:105-106`). The products contain no Apple code, but the SDK itself is material under Apple's terms of use. Among the kext
  headers, the IOKit ones also exist in source that Apple published under the APSL (`IONetworkingFamily` is already used that way:
  `avf/k27/build.sh:48-50`). For release builds it is cleaner to compile with headers from the public sources wherever possible.
- The address and instruction-word checks of `AVFSoftMetal.mm` are in the source. They confirm that a location is right before patching it, and turn the feature off if it is not (Interoperability data in [THIRD_PARTY_NOTICES.md](../../../THIRD_PARTY_NOTICES.md)).

## 5. Where to run the user-side build

### 5.1 Now

| Step | Where it runs now | What it needs |
|---|---|---|
| Extracting from the IPSW and unpacking (AEA) | WSL, `product.py inputs` | Upstream tools. The AEA keys are understood to come from Apple's servers (assumed, Q4) |
| Kernel build | WSL, Darling + AppleClang in Docker | x86-64 host |
| kext build | WSL, same toolchain | Same |
| KC link (`kc-move-text.py`, `kc-build27.py`) | WSL, Python | Python (assumed: whether other tools are needed is Q2) |
| Disk creation | WSL, `sudo`, `losetup`, `apfs.ko` from `linux-apfs-rw`, mkapfs | An `apfs.ko` built for the running kernel (`avf/disk/build-apfs-ko.sh`) |
| Settings staging (stager) | WSL, mounted with the same `apfs.ko` | Same |
| ADT, trust caches, `boot.img` | WSL, Python (`make-avf-boot.py`) | The VM's FDT, FAT image tools |
| Moving to the tablet | adb, `sparse-write` | PC |

The key point: **the heavy steps (compiling the kernel and kexts) involve no Apple material.** We can prebuild and distribute their
output. What remains on the user's side is unpacking, creating the APFS disk, linking the KC, assembling the boot image and staging settings. No compiler is needed.

### 5.2 Options

| | A. Small Linux VM started by the app (AVF) | B. Android Terminal (Debian VM) | C. Desktop tool (PC) |
|---|---|---|---|
| Without a PC | Yes | Yes | No |
| What the user does | Picks the IPSW file and waits | Opens the Terminal app, enlarges the disk, types commands | Installs Docker or WSL on the PC, transfers 20 GB over a cable |
| `apfs.ko` | Prebuilt for our kernel and shipped with it (GPL-2.0) | Built on the user's side for the kernel Google ships. Unknown whether kernel headers exist. Breaks when Terminal updates | As now (WSL builds the whole kernel) |
| IPSW access | The file the app picked is attached as a read-only virtio-blk disk. No copy | Shared folder (Downloads) | Local file |
| Handing over the result | The output disk is the app's `macos.img` itself. No copy | Copied to the app through the shared folder. Unknown whether sparseness is kept (it could use all 48 GiB) | adb or USB |
| Network | None in the VM. Needed downloads (AEA keys) are done by the app | Yes | Yes |
| What we maintain | Builder kernel + initramfs (roughly tens of MB), progress reporting protocol | Install scripts and docs. The environment is not ours | The current scripts, packaged |
| Existing base | The app already has code to start a Linux guest (`VmRunner.startLinux`, `avf/app/src/dev/darwindroid/app/VmRunner.java:145-169`). An Alpine guest was started in the GPU experiments | The Terminal app exists on this device but takes only Google's official image (`avf/README.md:244-246`) | The current WSL pipeline |
| Risks | Storage space (IPSW 17 GB + intermediate files + 21 GB disk), time, whether the scripts run on arm64 Linux (Q2) | The Terminal app differs by device and firmware. User mistakes | None (a proven path). But it is not "without a PC" |
| Building the kernel from source directly | Not possible (Darling is x86-64). Uses the prebuilt one | Not possible (same reason) | Possible |

### 5.3 Recommendation

**A as the product path, C for developers and as a fallback. B is not recommended.**

- A and C use the same Python scripts. The builder VM is just "a small Linux that runs the scripts", so the code does not exist in two copies.
- With B we do not control the environment (kernel, disk size, shared folder), and the user must type commands.

What A needs:

1. **Builder image**: a Linux kernel (with `apfs` as a module or built in) and an initramfs (Python 3, mkapfs, FAT tools, our scripts). All of it is open source, so it
   can be distributed. The WSL-only workaround in `build-apfs-ko.sh` is no longer needed.
2. **Prebuilt bundle** (one per supported build): `kernel-k27.macho`, kext objects, the two boot loaders, guest binaries,
   stager arguments. Put in the APK or downloaded separately.
3. **Disk wiring**: attach the IPSW (read-only), the output `macos.img` and the output `boot.img` each as virtio-blk. Inside the VM, `/dev/vdX`
   is used directly. No `losetup` or `sudo` needed (root inside the VM).
4. **FDT**: the ADT needs the FDT of the VM configuration that will actually boot (`avf/k27/make-avf-boot.py:9-11`). The app must get the FDT for the same configuration and
   pass it to the builder. Whether the app API can dump the FDT needs checking (Q5). If not, use the builder VM's own `/proc/device-tree`, but then
   the builder must start with the same device setup as the macOS VM (number of disks, number of vCPUs).
5. **Saving storage**: read the IPSW members straight from the block device and write while unpacking, without extracting them to files. The goal is to use only one disk's worth
   (about 21 GB) beyond the IPSW.
6. **Progress reporting**: the builder prints one-line progress records on the serial console and the app reads them (the console plumbing already exists).

## 6. App UX

### 6.1 Flow

1. **Pick the file.** The user picks an IPSW downloaded from Apple with the system file picker. The app carries no download addresses and does not download Apple's files
   on the user's behalf.
2. **Read.** The app reads only the directory at the end of the zip and extracts `BuildManifest.plist` and `Restore.plist`. Even for a 17 GB file it reads only a few MB.
   The logic is the same as `check-ipsw.py`. In the app it is either ported to Java's zip reader and a plist parser, or `check-ipsw.py --json`
   runs inside the builder VM. The latter is recommended because it needs only one copy of the code.
3. **Compare.** The result is compared with `supported-macos.json`.

   | Result | What the app does |
   |---|---|
   | `supported`, all roles filled | Proceed |
   | `supported`, only one role filled (for example, OS only) | Explain "An image for the kernel (build 26B123) is also needed" and take a second file |
   | `testing` | Warn, and proceed if the user agrees (`--allow-testing`). Existing images are not deleted |
   | `unknown-build` (another build of the same version) | **Refuse.** Show the known build numbers |
   | `unknown-version` | **Refuse.** Show the list of supported versions. Suggest updating the list (app update) |
   | `broken`, `retired` | Refuse. Show `known_issues` |
   | Unreadable | "This is not an IPSW file" |

   Why unknown builds are refused rather than "warn and proceed": there is no prebuilt bundle for that build (kernel, kext objects, the hashes that go into
   the trust cache), so nothing can be built. Forcing it is offered only as a developer option.
4. **Build.** Start the builder VM and make the disk and boot image. The screen shows the step name, progress and free space. Free space is checked before
   starting. If interrupted, the unfinished images are deleted.
5. **First boot check.** Boot with the new image. If the build string the guest prints matches the expected value, mark the image "ready to use".

### 6.2 Several images

Today there is one folder with fixed file names (`boot.img`, `macos.img`: `avf/app/src/dev/darwindroid/app/VmRunner.java:121`,
`avf/app/README.md:102`). The proposal is one folder per image.

```
<app storage>/images/<id>/
    image.json      our record: id, display name, ProductVersion, builds (os, kernel), the supported-macos.json entry,
                    creation date, version of the bundle it was made from, result of the last boot
    macos.img       system disk (Apple material, never leaves the device)
    disk.json       volume UUIDs (written by make-avf-disk.py)
    boot.img        boot disk (tied to the System UUID of this macos.img and to this device's FDT)
    boot.json       record from make-avf-boot.py
<app storage>/user/<name>.img     user disk (section 7). Kept apart from the images, so it survives an OS change
```

- The image to boot is picked from a list. `boot.img` and `macos.img` are always handled as a pair. The System volume UUID is in the ADT, so
  mixing them means the root is not found.
- Deleting an image does not delete the user disk.
- When an app or bundle update changes the guest binaries, `boot.img` (trust cache) and the binaries on the Data volume must be restaged **together**.
  This is detected through the "version of the bundle it was made from" in `image.json`.
- Exclude `images/` and the shader cache from Android backup (so that Apple material does not go to the user's cloud).

## 7. Updates that keep user data

### 7.1 "Replacing only System" with the current layout

The current disk has one APFS container with the System, Data, Preboot, VM, Update, Hardware and xART volumes. The SystemOS cryptex is
not a separate volume but merged into the System volume (`avf/disk/make-avf-disk.py:2-3`). `make-avf-disk.py --data-uuid` sets the UUID of the Data volume,
so a new container can get the same UUID.

| Method | Possible? | What breaks |
|---|---|---|
| (a) In the same container, wipe only the contents of the System volume and copy it anew | Not recommended | It means deleting and rewriting more than 12 GB with `linux-apfs-rw`. It is unknown whether it can delete a volume and create a new one (assumed: it cannot). A failure midway loses Data too. There is no copy to go back to |
| (b) Build a new container from the new IPSW and copy the old Data volume file by file | Conditional | Going through the Linux driver can lose macOS-only metadata: BSD flags (`hidden`, `restricted`), ACLs, data vault attributes, and the sharing of clones and hard links. How much is kept needs testing. During the copy, two disks' worth of space is needed. The advantage is that the old image stays intact and can be gone back to |
| (c) Split the user's home onto a separate disk | **Recommended** | Below |

Problems that remain for both (a) and (b):

- **The Data volume contents must fit the new OS.** On a real Mac, the update process migrates Data-side material to the new version. If we
  replace only System, that step does not run. For minor updates this is probably fine in most cases (assumed), but for major updates Setup
  Assistant may come back with an "update finished" flow, or daemon databases may not match.
- **Our files on the Data volume must be restaged.** These include `/Library/GPUBundles`, the HAL plugin, the tools in `/usr/local`, the LaunchDaemons and
  `LastSeenBuddyBuildVersion` (the stager reads it from the System volume). The hashes in the trust cache of the new `boot.img` must match the binaries on the Data
  volume.
- **Preboot and xART.** Preboot contents are tied to the volume group UUID. What the upstream scripts put there could not be read (Q6).
- **Caches.** The shared cache changes, so the OS rebuilds the caches in `/var/folders` and `/Library/Caches`. The first boot is slow.

### 7.2 Recommended layout: throw away the system disk, keep the user disk

- Attach one more virtio-blk disk. `AVFVirtioBlock` creates an instance per virtio-blk function
  (described at `avf/README.md:170`). On the app side, one more entry in `raw.disks` is enough. The PCI slot count grows, so the FDT and ADT must be rebuilt.
- The user disk is **formatted by the guest's macOS itself** (`diskutil` at first boot). Apple's APFS driver creates and writes it, so
  the fidelity problems of `linux-apfs-rw` do not apply.
- The account's home directory is placed on that volume (`home` in the account record: `avf/disk/stage-avf-disk.py:223`).
- An OS update is then, exactly as now, building the system disk from scratch, staging the settings, and attaching the same user disk.

What this layout loses:

- What was on the Data volume of the system disk: apps installed in `/Applications` (App Store apps included), system-wide settings (`/Library/Preferences`),
  the system keychain, network settings. The stager recreates the account itself. The uid and `generateduid` must then stay the same, so that home ownership and
  the keychain match. The stager keeps the `generateduid` of an existing record (`avf/disk/stage-avf-disk.py:215-216`), but a new disk has
  no record, so an option to pass the value in from outside is needed.
- Apps must be reinstalled. To reduce this: suggest that users keep an `Applications` folder on the user disk and install there (`~/Applications`).

Changes needed (outside this task): the disk list of `VmRunner`, the FDT passed to `make-avf-boot.py`, the stager's home location and `generateduid` option,
a LaunchDaemon that formats and mounts the user disk at first boot.

## 8. License facts

This is not legal advice. Article numbers and exact wording must be rechecked against Apple's original text. This time the original PDF of the macOS 27 agreement could not
be read; the quotes below rely on search results and an earlier audit report.

| Fact | Source |
|---|---|
| The macOS license agreement permits installing and using it on Apple-branded computers. Virtualization is allowed for up to 2 additional copies, in virtual machines on an Apple-branded computer that you own or control and that already runs the software (paraphrased; read the agreement itself). | List of Apple software license agreements <https://www.apple.com/legal/sla/>. Apple developer forum post quoting the relevant wording of the macOS 27 agreement <https://developer.apple.com/forums/thread/845455> (secondary source) |
| The same agreement forbids installing or running it on a computer that is not Apple-branded, and enabling others to do so, and does not permit redistribution or sublicensing. | The macOS agreement in the list above (original text needs checking). Licence and responsibility in the [README](../../../README.md) |
| macOS binaries and images are Apple's works. Distributing disk images, kernel collections or trust caches that contain them is redistribution. | Same as above |
| The xnu source is APSL-2.0. Modified source and binaries can be distributed under conditions (mark the modifications, publish the source, include a notice of the source location with binaries). It grants no trademark license. | <https://opensource.apple.com/license/apsl/>, section 3 of [THIRD_PARTY_NOTICES.md](../../../THIRD_PARTY_NOTICES.md) |
| The APSL header of XNU files says the rights may not be used "to create … unlicensed copies of an Apple operating system, or to circumvent … any terms of an Apple operating system software license agreement". | Section 3 of [THIRD_PARTY_NOTICES.md](../../../THIRD_PARTY_NOTICES.md) |
| Apple publishes the addresses of restore images (IPSW) for Macs through its virtualization API. Their purpose is virtual Macs on Apple hardware. | Apple developer documentation `VZMacOSRestoreImage` <https://developer.apple.com/documentation/virtualization/vzmacosrestoreimage> |
| Article 101-4 of the Korean Copyright Act allows reverse analysis of program code to the extent needed for interoperability, and puts using the information obtained for other purposes, or giving it to others, outside that scope. | Korea Law Information Center, Copyright Act <https://www.law.go.kr/%EB%B2%95%EB%A0%B9/%EC%A0%80%EC%9E%91%EA%B6%8C%EB%B2%95> |

In short:

- **What "bring your own" solves**: we no longer distribute Apple's works.
- **What it does not solve**: a Galaxy tablet is not Apple-branded hardware. Even if users download the IPSW and build everything themselves, it is outside the
  agreement's hardware condition. How the wording "enabling others to do so" applies to distributing tools is for a lawyer to judge.
- The earlier audit's recommendations (never distribute Apple binaries or images; a disclaimer and trademark text at the top of the README) still stand.

## 9. Files made and tests

### 9.1 Files

| File | Contents |
|---|---|
| `avf/disk/supported-macos.json` (new file) | Support list. Schema 1 |
| `avf/disk/check-ipsw.py` (new file) | IPSW check tool. Uses only the Python standard library |
| `macos-versions.md` (new file) | This report |

Existing files were not changed. Guest binaries and the app were not touched, so **this task needs no WSL guest build, no staging, no folder to add to
`--gpu-bundle` and no app build.** No new protocol was created either.

### 9.2 Structure of `supported-macos.json`

- `entries[]`: one entry per macOS release (ProductVersion).
  - `product_version`, `status`(`supported`, `testing`, `broken`, `retired`).
  - `builds[]`: builds of the restore images used to make that release. Each has `build`, `roles` (`os`, `kernel`), `device_class`,
    and the `components` needed for that role (component names in the BuildManifest).
  - `kernel`: `xnu_source` (tag), `darwin_version`, `config`, `base_series`.
  - `patch_sets[]`: patch folder with its first and last number.
  - `kexts[]`, `build_keyed[]` (build-bound code, and what shows when it does not match).
  - `tests[]`: `name`, `result` (`pass`, `partial`, `fail`), `date`, `evidence`. Dates are filled in only where the repository has evidence; the rest are `null`.
  - `known_issues[]`.
- `unknown_policy`: unknown builds and unknown versions are refused.

There is one entry now: 27.2, with OS build `26B8125` and kernel build `26B123`. **The `device_class` and `components` names are
taken from `avf/k27/product-avf.json` and were not checked against a real BuildManifest** (there is no IPSW on this Mac). Check 1 in section 10
verifies this.

### 9.3 `check-ipsw.py`

```sh
python3 avf/disk/check-ipsw.py [--manifest FILE] [--role os|kernel]... [--allow-testing] [--json] IPSW_OR_DIR
```

- Input: an IPSW file (zip), a folder with an unpacked IPSW, or a single `BuildManifest.plist` or `Restore.plist` file.
- From an IPSW, only the two plists are read, through the zip directory. The whole file is not unpacked.
- Output: ProductVersion, build, product type, device class, whether a virtual Mac identity (`vma2macosap`) exists, status per role, verdict.
- Exit codes: `0` supported, `2` not supported (unknown build, unknown version, other status, a requested role not filled), `1` unreadable.
- `--json`: the same content as one line of JSON (for the app).

### 9.4 Tests on this Mac

No real IPSW, `Restore.plist` or `BuildManifest.plist` was found on this Mac (searched the home and temporary folders with `mdfind` and `find`).
Nothing was downloaded from Apple. The tests used fake images made with `plistlib` and `zipfile`. Python 3.14.4,
run with `python3 -I`.

| Input | Expected | Result |
|---|---|---|
| OS image (27.2, 26B8125, 6 components under `k114sap`, plus another 8 MB member) | Supported, role os ok | Exit 0 |
| Same + `--role os` | Pass | Exit 0 |
| Same + `--role kernel` | Refused (the kernel comes from another image) | Exit 2 |
| VM image (27.2, 26B123, device class in upper case `VMA2MACOSAP`, binary plist) | Supported, role kernel ok | Exit 0 |
| Same + `--role os` | Refused | Exit 2 |
| Another build of the same version (26B9999) | `unknown-build` | Exit 2 |
| Another version (27.3, 26C55) | `unknown-version` | Exit 2 |
| OS image missing 3 components | "missing …" | Exit 2 |
| Image without a matching device class | "no identity of device class" | Exit 2 |
| Zip with the plists in a subfolder | Found and read | Exit 0 |
| The two plists name different builds | Read error | Exit 1 |
| Zip without plists, broken plist, XML with entity declarations, random bytes, missing path | Read error | Exit 1 for all |
| Unpacked folder | Supported | Exit 0 |
| `Restore.plist` alone | Supported ("components not checked") | Exit 0 |
| `--json` (supported, unknown version, unreadable) | One line of JSON | Exit 0, 2, 1 |

`python3 -m py_compile` also passed. Not tested: a real IPSW over 4 GB (ZIP64) and the component names of a real BuildManifest.

## 10. Remaining checks

### 10.1 In WSL (verify the tool and the list with real inputs)

```sh
# 1. Find downloaded IPSWs or extracted plists.
find /opt/darwindroid/macOS-DroidVM -maxdepth 4 \( -name "*.ipsw" -o -name BuildManifest.plist -o -name Restore.plist \)
# 2. Run on each. The OS image should give exit 0 and "Role os (k114sap): ok", the VM image "Role kernel (vma2macosap): ok".
python3 avf/disk/check-ipsw.py --role os PATH_OF_THE_26B8125_IMAGE; echo "exit $?"
python3 avf/disk/check-ipsw.py --role kernel PATH_OF_THE_26B123_IMAGE; echo "exit $?"
```

If "no identity of device class …" or "missing …" appears, the `device_class` or `components` in `supported-macos.json` differ from the real
BuildManifest. Fix the list to match the `Device classes:` line of that output.

### 10.2 On the tablet (optional)

Record the build of the current image from the guest console. It should match the values in the list.

```sh
sw_vers
sysctl kern.osversion kern.version
defaults read /Library/Preferences/com.apple.SoftwareUpdate
```

- `sw_vers`: `ProductVersion: 27.2`, `BuildVersion: 26B8125`.
- `kern.version`: `Darwin Kernel Version 25.5.0`.
- Last command: should show `AutomaticCheckEnabled = 0` and `AutomaticDownload = 0`.

### 10.3 Open questions

| # | Question | Why it matters |
|---|---|---|
| Q1 | Can one IPSW (build 26B123) fill both the OS and kernel roles? Why is the OS taken from 26B8125 now? | It decides whether users download one 17 GB file or two. Switching to one means rechecking the `AVFSoftMetal` addresses against that build's shared cache |
| Q2 | Do `kc-build27.py`, `make-macos-disk.py`, and `build_boot_disk` and `make_adt` of `run-macos-vm.py` run on arm64 Linux with Python alone? (Do they call Docker, Darling or x86-only tools?) | The premise of option A in section 5 |
| Q3 | Does building the ADT include contents of Apple's `DeviceTree.vma2macosap.im4p`? | The "Needs checking" in the section 4 table |
| Q4 | Where do the keys for the `"aea": true` members come from? Is a network needed? | The builder VM has no network, so the app would have to fetch them |
| Q5 | Can the app API get the VM's FDT (the equivalent of `vm run --dump-device-tree`)? | Needed to build the ADT on the tablet |
| Q6 | What do the upstream scripts put into the Preboot, xART and Hardware volumes? | Whether the Data volume can be migrated (section 7.1) |
| Q7 | How much of BSD flags, ACLs and clones does `linux-apfs-rw` preserve? | Section 7.1 (b) |
| Q8 | Has the xnu source of macOS 27 been published? | If so, there is a path to move to that source instead of the k27 set |
| Q9 | Should the user disk split (section 7.2) go ahead? | It is work that changes the app, the stager and the boot image together |
