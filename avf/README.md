# macOS on Galaxy Tab S11: the Android Virtualization (AVF) path

This is an experiment to boot macOS on a Galaxy Tab S11, whose bootloader cannot be unlocked, by running
an XNU boot chain inside a VM of the Android Virtualization Framework (AVF). It uses only
`adb shell`, without root.

## Progress

| Phase | Content | Status |
|---|---|---|
| 0 | Plain AVF VM, PAC exposure check | Done (2026-12-05) |
| 1 | UEFI → boot loader menu → payload boot in the VM | **Done** (boot loader smoke test 5/5 PASS) |
| 2 | Boot loader → DarwinBoot → XNU kernel entry | **Done** (the macOS 27.2 kernel logs to the 16550 console and gets as far as waiting for the root disk) |
| 3 | macOS 27.2 root mount, user space | **Done** (7 volumes mounted, launchd, commands run in a root shell on the serial console) |
| 4 | Display output | **Up to the desktop** (app + framebuffer stream, CPU compositing without a GPU: wallpaper, Dock, Finder, app windows. Touch and keyboard work in the app. Flicker and shadow problems fixed; only what changes is drawn (a few to a dozen-odd frames per second). See the "GUI" section below) |

## Target device

| Item | Value |
|---|---|
| Model | SM-X736N (Galaxy Tab S11, gts11) |
| Firmware | One UI 9, Android 17 (SDK 37), `CP2A.260605.016.X736NKOSACZK3` |
| SoC | MediaTek MT6991 (Dimensity 9400+) |
| Hypervisor | GenieZone, supports both regular (non-protected) and protected VMs |
| Bootloader | Locked (`ro.boot.flash.locked=1`, verified boot green) |

## Facts confirmed in the VM

- **Custom VMs without root**: `adb shell /apex/com.android.virt/bin/vm run <config.json>` works with shell
  permissions. You set `kernel`, `initrd`, `params` and `disks` directly, and get the serial log with `--console` and
  the VM device tree with `--dump-device-tree`.
- **PAC**: All 8 vCPUs expose address authentication and generic authentication (QARMA3). This meets the arm64e (macOS 27)
  requirement.
- **VM hardware** (dump the full device tree with `avf/vm/run.sh xnu-fdt`)

  | Device | Location |
  |---|---|
  | RAM | From `0x80000000` |
  | GICv3 | GICD `0x3FFF0000`, GICR `0x3FEF0000` (128 KiB per vCPU) |
  | Serial | ns16550a `0x3f8` (`stdout-path`), `0x2f8`, `0x3e8`, `0x2e8` |
  | PCI | `pci-host-cam-generic` CAM `0x2E000000`, bus 0, MMIO32 `0x2C000000`, MMIO64 `0x140000000` |
  | virtio-pci | Console ×3 (1AF4:1043), block (1042), rng (1044), balloon (1045), vsock (1053), pvpanic (1B36:0011) |
  | Other | PL030 RTC `0x2000`, vcpu-stall-detector `0x3000`, virtual cpufreq `0x1040000` |
  | Timer | Virtual timer PPI 27, **13 MHz** |

- **No virtio-mmio**: All virtio devices attach over PCI. The existing XNU VM ports (DroidVM, QEMU) use
  virtio-mmio, so XNU needs a new virtio-pci driver.
- **GenieZone timer behavior**: When the virtual timer fires, the hypervisor sets `CNTV_CTL.IMASK` and injects the
  interrupt. Unmasking is the guest's job (Linux unmasks when it schedules the next event). As with edk2,
  **the XNU timer driver must also clear IMASK when it reschedules.**
- **The GIC redistributor SGI/PPI frame** reads as 0 and ignores writes. GenieZone handles PPIs internally,
  and Linux works normally under the same conditions.
- **No display**: A VM started from the shell gets no display and no GPU (the AVF display is for system apps only).
- **No network**: `vm run -n` (--network-supported) is ignored without an error. The attached PCI devices are the same with or without `-n` (3 virtio-console, rng, balloon, vsock), and there is no virtio-net (2026-12-05, confirmed with an Alpine kernel).
- **Console input**: `--console-in` must be a pipe. A regular file fails in crosvm's epoll, and SELinux blocks
  `mkfifo`. Use the form `printf ... | vm run --console-in /dev/stdin ...`. The standard input that `adb shell` gives a remote command
  is a socket and cannot be reopened as `/dev/stdin` (ENXIO), so make the pipe on the device side with `cat | vm run ...`.
  **By default, input goes to virtio-console (hvc0), not to the 16550.** To receive it on the 16550 (ttyS0), the VM config
  needs `"console_input_device": "ttyS0"` ([vm/xnu-macos.json](vm/xnu-macos.json)).

## Firmware patches

Only two things are changed in [Droid-VM/edk2-gunyah](https://github.com/Droid-VM/edk2-gunyah) (`90c4d52`, CAM mode).

1. [edk2-gunyah/0001](firmware/patches/edk2-gunyah/0001-BasePciCamLib-configurable-CAM-base-for-AVF.patch):
   The PCI CAM address is fixed at `0x10000`, the DroidVM crosvm value; the patch changes it to AVF's `0x2E000000`.
   Before the fix, every PCI slot read as VID 0.
2. [edk2/0001](firmware/patches/edk2/0001-ArmGenericTimerVirtCounterLib-unmask-on-reenable.patch):
   Makes `ArmGenericTimerReenableTimer()` and `EnableTimer()` clear `IMASK`. Before the fix, the timer stopped
   after the first tick and the boot manager waited forever in `BdsWait`.

## Reproducing

These steps assume macOS (Apple silicon). Xcode is not needed for this phase.

```sh
brew install llvm lld acpica dtc mtools android-platform-tools
export AVF_WORK=$PWD/avf/out          # build work folder (same as the default, about 2 GB)

avf/firmware/build.sh                 # -> $AVF_WORK/edk2-avf.fd

adb pair <ip:pair-port> <code>        # tablet: Developer options > Wireless debugging
adb connect <ip:port>                 # or automatic mDNS connection
export ANDROID_SERIAL=<device name from adb devices>
```

The last line of normal output from the phase 1 boot loader smoke test (its build script has since been removed) was
`RESULT PASS 5 passed 0 failed`.

## Phase 2: XNU kernel entry

### Base: macOS-DroidVM

[Droid-VM/macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) brought up the macOS 27 desktop (login window, Finder, Dock)
in a crosvm (Gunyah) VM on a Snapdragon phone. AVF uses the same crosvm, so this project is the base for the port.

- The boot disk layout is the same as the phase 1 ESP: the boot loader (`BOOTAA64.EFI`) → `DarwinBoot.efi` → kernel collection (`kernel.macho`), ADT,
  trust cache, Data seed. The firmware is the same edk2-gunyah too.
- The kernel links xnu-12377, built from source, and the board kexts into the kernelcache of the virtual Mac (VirtualMac2,1) (`kernelcache.release.vma2`).
- The ADT is built on the host from the FDT that crosvm dumps (`make_adt` in `scripts/run-macos-vm.py`). AVF
  gives the same FDT through `vm run --dump-device-tree`.
- The build runs on Ubuntu 24.04 from public material only (`configs/env.lock.json`: SDK mirror on GitHub, cctools-port, LLVM 21,
  AppleClang in a Darling container). No Xcode or Apple ID is needed.

### What differs on AVF (what to port)

| Item | DroidVM (modified crosvm) | AVF (stock crosvm) | Approach |
|---|---|---|---|
| Kernel serial | PL011 | ns16550a `0x3f8` only | NS16550 driver patch from Droid-VM's XNU patch set + ADT `/defaults droidvm,serial-device` |
| PCI host | `pci-host-ecam-generic` | `pci-host-cam-generic` `0x2E000000` | CAM address computation |
| PCI interrupts | MSI (`--mbi-spis` + DroidVMGicMsi) | INTx only, devices 1-7 → SPI 4-10 (level) | Board virtio-pci block driver on INTx |
| virtio-mmio | Disk, input, network, GPU | None | System disk on virtio-blk PCI |
| Display/input/network | Provided by the app | None in the shell VM | Solved separately in phase 4 |
| RAM | 3-4 GiB | Boot confirmed up to 6144 MiB (8192 fails) | |

### Order

1. First goal: XNU prints its first log on the 16550. This needs only the kernelcache and DeviceTree members; the 10 GB OS image
   is not needed yet.
2. Attach the system APFS disk over virtio-blk (PCI, INTx) and mount the root.
3. Bring up launchd and user space, and decide how to get the display out.

The build environment is WSL (Ubuntu 24.04) on an x86-64 Windows PC. About 32 GB of memory and at least 60 GB of free disk space were enough.

### Phase 2 components

| File | Role |
|---|---|
| [wsl/bootstrap.sh](wsl/bootstrap.sh) | Prepares the WSL host. Started as root, it creates the UID 1000 user `builder` and `/opt/darwindroid`, and runs the steps from the toolchain onward as builder. The AppleClang container creates a user with the caller's UID, so running as root (UID 0) fails, and a work folder under `/root` cannot be reached inside the container. |
| [k27/product-avf.json](k27/product-avf.json) | A cut-down AVF version of macOS-DroidVM's `product-k27.json`. The Apple inputs are three: the vma2 kernelcache, DeviceTree and trust cache (about 25 MB, no OS image). Only the ArmCpu, RTC and NativeAES kexts are included; MSI, display, GPU and audio are left out. The kernel arguments include `serial=3`. |
| [patches/xnu-12377](patches/xnu-12377) | Three kernel patches on top of the k27 tree. ① The NS16550 console driver from Droid-VM's XNU patch set (only the BCM2837.h part refitted for k27) ② GenieZone timer: when `ml_set_decrementer` writes a new deadline, it also clears `CNTV_CTL.IMASK`. This is the same problem as in edk2. ③ Shutdown: at the end of `halt_all_cpus`, call PSCI SYSTEM_OFF/SYSTEM_RESET through HVC (see the shell access section below). |
| [k27/build.sh](k27/build.sh) | Runs in WSL as builder. Order: patches → boot loaders → inputs → kernel → kexts → kernel collection. `setup-env.py sources --part image` also tries to build apfs.ko, for which WSL has no kernel headers, so the boot loaders are built separately. |
| [adt/make-avf-adt.py](adt/make-avf-adt.py) | Uses macOS-DroidVM's `make_adt` as is and changes only what differs on AVF. The 4 COM ports become `/arm-io/com1..4` (ns16550a), and the console is set with `/defaults droidvm,serial-device`. It also sets a 13 MHz timebase and RAM to the whole FDT `/memory` (no `--dram-base`), and adds `/arm-io/pcie` (CAM window, per-slot INTx `gic-spi`). |
| [k27/make-avf-boot.py](k27/make-avf-boot.py) | Builds the ADT and kernel arguments and makes a `boot.img` (FAT, boot loader → DarwinBoot → KC) laid out like macOS-DroidVM's. If there is no Data seed yet, it writes an empty placeholder file. |
| [vm/run.sh](vm/run.sh) `xnu-fdt` / `xnu` | Dumps the FDT or boots with the [vm/xnu-macos.json](vm/xnu-macos.json) config (4096 MiB, 1 vCPU, boot.img). Uploads only changed files. |

Order: `run.sh xnu-fdt` (tablet) → FDT to WSL → `build.sh all`, `make-avf-boot.py` (WSL) → boot.img to the Mac → `run.sh xnu` (tablet).

### Phase 2 results (2026-12-05)

`Darwin Kernel Version 25.5.0` (k27 kernel + macOS 27.2 vma2 kexts) logged to the 16550 console of the AVF VM.
The sequence was VM bootstrap → IOKit → AMFI/Sandbox/AppleImage4 → 3 trust caches → ArmCpu, and at the end it stops at
`Waiting on <dict ... IOMedia ... UUID 00000000-...>`. There is no root disk yet, so this is the expected end.

With the timer patch in, every step that needs timer interrupts (kernel threads, dlil initialization and so on) went through.
Fixed along the way:

1. **KC build**: Without `ARMPlatformStandIn`, AppleARMPlatform stays in as a dependency. That pulls in RTBuddy,
   which looks for `_os_log_coprocessor_with_handle`, absent from the new kernel, and stops kc-build27. Upstream includes this kext
   only when `MACOS_DISPLAY=1`.
2. **DarwinBoot `Compromised Data`**: The ADT requires a `PackedRAMDisk`, and the Data seed placeholder file was rejected because it was not
   in DBRDISK1 format. It is now a 32-byte header with 0 ranges.
3. **`pe_init.c:362 *delta >= 0` panic**: A kernel for the macOS target turns the boot progress indicator on by default; with no display, the size is 0 and
   the position goes negative. Added `-noprogress`.

## Phase 3: Root disk

AVF's virtio-blk is PCI only (CAM `0x2E000000`, INTx) with no MSI, so Apple's AppleVirtIO cannot be used. The layout follows upstream's
`MACOS_DATA_PCI=1` configuration as is (GPT disk, one Apple_APFS_ISC partition from 1 MiB holding the APFS container),
with a custom driver in place of AppleVirtIO. Upstream's default NativeRamBlock + Data store needs virtio-mmio, so it is not used.

### Phase 3 components

| File | Role |
|---|---|
| [kext/AVFVirtioBlock](kext/AVFVirtioBlock) | virtio-blk PCI driver. Based on upstream NativeVirtioBlock (polling, ECAM, read-only, verified root), it adds the CAM bus (2 KiB slot stride), read-write and FLUSH, and drops the verification layer. It attaches to the `/arm-io/pcie` node, creates one instance per virtio-blk function, and publishes them all at once after IOBSD is ready (publishing earlier deadlocks APFS). It still only polls; INTx is not wired up yet. |
| [kext/AVFVirtioBlock.json](kext/AVFVirtioBlock.json) | kext spec for kc-build27 (IOStorageFamily library, IOBlockStorageDevice vtable with 326 slots). |
| [k27/build.sh](k27/build.sh) | Copies `avf/kext` to `overlay/kext` and prepares the IOStorageFamily headers (the SDK's `IOKit/storage` + an empty `TargetConditionals.h`). Storage drivers must be built with `TARGET_OS_OSX=1`; otherwise 35 vtable slots are off and the kernel panics. |
| [disk/build-apfs-ko.sh](disk/build-apfs-ko.sh) | WSL has no headers for the running kernel, so this builds the same tag of microsoft/WSL2-Linux-Kernel with `/proc/config.gz` and then builds apfs.ko from linux-apfs-rw against it. |
| [disk/make-avf-disk.py](disk/make-avf-disk.py) | Uses the functions of upstream `make-macos-disk.py` (System + SystemOS cryptex, Data, Preboot, VM, Update, Hardware, xART) to build the APFS container directly at the ISC partition's position on a GPT disk. The output is a sparse `macos.img` and a `disk.json` with the volume UUIDs. |
| [disk/sparse-write.c](disk/sparse-write.c) | Static aarch64 tool that writes standard input to a new file and leaves all-zero 64 KiB blocks as holes. Android toybox `dd` rejects `conv=sparse`, despite its help text. |
| [vm/run.sh](vm/run.sh) `disk` | Uploads `macos.img.gz` (skipped if a file of the same size is already there) and unpacks it with `sparse-write`, so only the roughly 21 GB of the 48 GiB that holds data is allocated in /data. It replaces the image only when the size and SHA-256 match `macos.img.sum`. The received original stays as `macos.img.base`; the `macos.img` used for booting is a copy of it. |
| [disk/stage-avf-disk.py](disk/stage-avf-disk.py) | In WSL, mounts the disk's Data volume read-write with apfs.ko and writes settings into it. `--console-shell` (console root shell LaunchDaemon), `--setup-done` (skip Setup Assistant), `--disable-job LABEL` and `--enable-job LABEL` (launchd overrides), `--timezone ZONE` (`/etc/localtime`), `--user`, `--wallpaper`, `--default`. |
| [disk/make-avf-patch.py](disk/make-avf-patch.py) | Compares only the data areas of the original disk and a modified copy and turns the changed 4 KiB blocks into a gzip patch. The shell setup patch is 17 KiB. On the device, `sparse-write -p` applies it. |
| [vm/run.sh](vm/run.sh) `patch [NAME]` | Applies `NAME.patch.gz` to a fresh copy of `macos.img.base` and makes it the new `macos.img` only when it matches `NAME.sum` (SHA-256, size). Whatever earlier boots wrote is discarded. |
| [vm/run.sh](vm/run.sh) `shell [seconds]` | Boots like `xnu`, but sends the script's input to the guest console and passes the console output straight through. From a terminal, it runs the device's `macos.sh` under a pty; Ctrl-C goes to the guest and Ctrl-] stops the VM. From a script, connect it as `tail -f IN \| run.sh shell > OUT` (seconds is then the time limit). |
| [vm/macos.sh](vm/macos.sh) | Device-side launch script (`/data/local/tmp/darwindroid/macos.sh`). It uses its terminal as the VM's serial console. Run it with `adb shell -t`; it also works from Termux on the tablet, connecting to the tablet itself over adb. |

[vm/xnu-macos.json](vm/xnu-macos.json) now attaches a second disk (`macos.img`). This adds one PCI slot, so the FDT must be dumped again.

### Phase 3 results (2026-12-05)

1. **Driver**: A first boot with boot.img alone showed `AVFVirtioBlock: PCI slot 4: 786432 sectors (384 MiB), flush`.
   The kc-build27 vtable check reported `0 problem slots`. IOGUIDPartitionScheme inside IOStorageFamily handles the GPT partitions.
2. **Disk**: `make-avf-disk.py` made a 48 GiB GPT disk (20.8 GB allocated). The System volume UUID is `354D4F10-9A79-4243-BA00-60FAB89D7561`
   (same as upstream); `make-avf-boot.py --root-uuid` put it into the ADT. The 14.6 GB compressed image went WSL → Mac (37 MB/s) → tablet
   (adb wireless, 22 MB/s).
3. **Boot**:
   - `AVFVirtioBlock: PCI slot 5: 100667392 sectors (49154 MiB)` → `IOGUIDPartitionScheme/AVF macOS@1/AppleAPFSContainerScheme/...`
   - `BSD root: disk2s1`, the System volume (`Macintosh HD`) mounted as a read-only root. The message about a missing sealed snapshot is ignored because of `rootauth=0`
   - `/sbin/launchd` starts → mount-phase-1 (VM, Preboot, Update, xART, Hardware) → mount-phase-2 (Data, read-write) →
     `Early boot complete. Continuing system boot.` → hundreds of daemons run (`kernelmanagerd is active` and others). Runs up to the 300-second limit without a kernel panic
   - There is no display device, so there is no WindowServer or login screen. xprotectd and digest-service restart every few seconds; the cause has not been examined yet.

### Shell access (2026-12-05)

The AVF shell VM has no network, so SSH cannot be used; a shell runs on the serial console instead.

1. `stage-avf-disk.py --console-shell --setup-done --disable-job ...` puts the LaunchDaemon `com.avf.console-shell` on the Data
   volume. It runs `script -q /dev/null /bin/zsh -il` as root with `/dev/console` as input and output. Thanks to the pty from script(1), the shell
   has a session, so Ctrl-C reaches the running command. The changes against the original disk were shipped as a 17 KiB patch (`run.sh patch stage`).
2. Boot with `run.sh shell`. On the first try no input got through, because AVF connects `--console-in` to virtio-console (hvc0).
   Since `"console_input_device": "ttyS0"` was added, XNU's serial polling (`serial=3`, 16 ms) receives the input.

Results:
- About 90 seconds after boot, the `[avf] console shell: macOS 27.2 (26B8125)` banner and the `root@Apple-Virtual-Machine-1 / #` prompt appear.
- `sw_vers`, `uname -a`, `df -h`, `ps` and `launchctl` all respond. The root is `/dev/disk2s1` (19 GiB of 48 GiB used), and 7 volumes,
  Data among them, are mounted. 408 services, 146 processes, `hw.ncpu` 1, `hw.memsize` 4 GiB.
- Ctrl-C can interrupt a hung `id`.
- The first character of a line and every 80th column print twice because zsh redraws on the console; the input itself is fine.

### Shell access refinements (2026-12-05)

- **CPU**: At first, audiomxd (about 53%) and configd (about 42%) took the vCPU. Upstream notes say this is a macOS 27 problem in which,
  with no user logged in, audiomxd retries the Bluetooth audio connection without pause (also reported on real Macs); configd suffers as a side effect.
  With no display and no audio, it was turned off with `--disable-job com.apple.audiomxd`. 7 minutes after boot, the busiest process is under 3%.
  It was turned back on later: web video playback needs it, and on the current disk, which logs in automatically, it uses almost no CPU (gp45d below).
- **Shutdown**: No driver registered `PE_halt_restart`, so `PEHaltRestart` just returned and the 30-second shutdown timer panicked
  (after the panic, `MACH Reboot` also hung in place). Kernel patch 0003 calls PSCI at the end of `halt_all_cpus`. `shutdown -h now` unmounts all APFS
  volumes (`numMountedAPFSVolumes 0`), crosvm ends with `vcpu requested shutdown` after `CPU halted`, and vm run returns 0
  (13 seconds after the command). The restart (SYSTEM_RESET) path has not been tested yet.
- **Directly on the tablet**: `macos.sh` uses the terminal it runs in as the VM console. At first the terminal was passed directly as `--console-in`;
  crosvm stopped on SIGTTIN (it read the terminal from outside the foreground process group), and `/proc/self/fd/3` pointed to a different pipe
  inside the vm tool. Now a foreground `cat` passes keys through a pipe and the console writes to the `tty` path. Wrapping vm run in `timeout` moves it
  into a separate process group, so that Ctrl-] stops only cat; there is therefore no time limit. How to use it on the tablet:
  1. In Termux (F-Droid): `pkg install android-tools`
  2. Developer options → Wireless debugging → Pair device with pairing code; in Termux, `adb pair localhost:<pairing port> <code>`,
     `adb connect localhost:<wireless debugging port>`
  3. `adb shell -t /data/local/tmp/darwindroid/macos.sh` (upload the VM files beforehand by running `run.sh shell` once from a computer)
  `adb shell -t ... macos.sh` was tested from a Mac with a pty (boot, commands, `shutdown -h now`, Ctrl-]); the Termux path has not been tested yet.
- **`id` hangs**: `id` waits in the group list lookup (`getgrouplist` → opendirectoryd RPC). In opendirectoryd,
  `process_getgrouplist → mbr_entry_get_grouplist → _mbr_entry_refresh_memberOf_if_necessary` is stuck in a timed semaphore wait.
  `IOPlatformUUID` is published, so this differs from the same symptom upstream (waiting for that resource). The cause was a CPU layout with no E cores
  (see "utility and background QoS work does not run" below).

### Display

Not viewable for now.
- A VM started with `vm run` (adb shell) gets no display and no GPU. The VM config JSON has no display entry either.
- Only AVF's Linux terminal app (`com.android.virtualization.terminal`, installed on this device) can attach a display. But on a user
  build (`ro.debuggable=0`) it does not take images from the sdcard and installs only the official image from Google's servers, and the installed image and
  `vm_config.json` live in the app's private folder (`files/linux`), so adb cannot change them.
- Even with a display path, macOS 27's WindowServer needs a Metal device. Upstream recorded that with only the display driver (DroidVMDisplay) on and no GPU,
  "WindowServer dies about every 30 seconds and there is no login screen", and solved it by passing the phone's Adreno GPU to the VM. This tablet's GPU is
  a Mali (Immortalis-G925), and no GPU is passed to the AVF shell VM.
- What remains is emulating Metal on the CPU (Metal → Vulkan → lavapipe) and building, by hand, a transport that sends the display out of the VM (virtio-console or similar);
  with one vCPU this is very slow, and it is a lot of work.

The app route (reference: github.com/nanofuxion/hyperwin, a sideloaded app that runs Windows 11 ARM on AVF):
- Calling the hidden AVF Java API (`VirtualMachineCustomImageConfig`) through reflection gives access to things `vm run` lacks: display
  (`DisplayConfig`), GPU passing (`GpuConfig`, virtio-gpu), a shared memory window visible to the guest (`customMemoryBackingFiles`),
  and vsock (input, and a network proxy without a tap device).
- The two permissions needed (MANAGE_VIRTUAL_MACHINE, USE_CUSTOM_VIRTUAL_MACHINE) have `development` in their protection level on this device, so
  `adb shell pm grant` can grant them (confirmed 2026-12-05). No root or unlock is needed.
- For macOS, this approach solves the display transport. But the Metal device that WindowServer requires has to be built separately (guest
  Metal → Vulkan, which the app passes on to the tablet Mali's Vulkan). That is months of work.
- The HyperWin repository has no license. Only its approach is used as a reference; no code is taken from it.

Results of actually building the display transport (2026-12-05, `avf/app`, details in `avf/app/README.md`):
- The app (`dev.darwindroid.app`) starts the macOS VM through the AVF binder (`IVirtualizationService.createVm`). This is a hidden API, so
  `adb shell settings put global hidden_api_policy 1` is needed (to undo: `settings delete global hidden_api_policy`).
- The shared memory window cannot be used on this device. GenieZone accepts only one guest memory region per VM, so wherever `customMemoryBackingFiles`
  is placed, crosvm ends with `failed to create vm: Bad address`. Setting RAM to 7168 MiB or more gives the same error (6144 works).
- Instead, edk2 (patch 0002) reads `darwindroid.fb=WxH` from the kernel command line and creates a GOP framebuffer. The kext `AVFDisplayLink` sends changed 64x64 tiles
  to AVF's log console (hvc2), and the app draws them. In the stream captured with `vm run --log`, XNU's verbose boot log was restored intact at 1280x800,
  and the same boot reached a root shell.
- The framebuffer must sit below DarwinBoot's kernel window (at the very bottom of free RAM). When it was placed just below 4 GiB, XNU used those pages
  as free memory and panicked in `pmap_assert_free`.
- The screen stops at the boot log up to `PE_init_iokit` (with `serial=3`, later console output goes to serial only). The shell is used through the app's console window. For the GUI,
  the Metal device problem described above remains.

What about moving to another device (Galaxy Fold, Snapdragon/Adreno)? A review on 2026-12-05 found that it is blocked even more.
- Upstream's GPU path (NativeAdreno/DroidVMGpu, NativeMetal, metal2vulkan, turnip) needs the DroidVM app's modified crosvm (`--droidvm-gpu`).
  That crosvm runs guest commands on the phone's KGSL, so it needs root. Upstream's scripts all use `su -c`, and
  the test device is a rooted Xiaomi.
- Since One UI 8, the OEM unlocking option is gone (Fold7 included, reported July 2025).
- There are reports that AVF on the Snapdragon Folds (Fold7, Fold8) supports only protected VMs. In that case the edk2+XNU image, which needs a non-protected VM,
  cannot run. This tablet's GenieZone runs non-protected VMs.
- How to check on a device: `getprop ro.boot.hypervisor.vm.supported` (non-protected VM), `getprop ro.boot.hypervisor.protected_vm.supported` (protected VM).
- Some parts are usable without Adreno. Upstream's Metal plugin and metal2vulkan run on top of Vulkan, so with the Vulkan that the app passes through
  underneath instead of turnip, they may be usable on this tablet too.

GPU acceleration review (2026-12-06; read-only on the device, analyzing the apex, sepolicy and `cmd gpu vkjson`; report `avf/docs/reports/gpu-feasibility.md`):
- This device's crosvm has a virtio-gpu backend (rutabaga, no virglrenderer), and virtmgr passes `GpuConfig` as `--gpu`. The SELinux domain of a crosvm
  started by an app (`untrusted_app_all_virtmgr_crosvm`) can open `/dev/mali0` (Mali-G925, Vulkan 1.3.278).
- Where it is blocked: under SELinux, only the terminal app (`vmlauncher_app`, priv-app) can receive crosvm's display service (`virtualizationservice`), so
  a sideloaded app cannot see the virtio-gpu scanout. And a test Linux guest on the same day showed that, at the step that maps host-visible memory
  into the guest, crosvm's memslot registration fails with `failed to add memory region …: Bad address (os error 14)`.
  GenieZone does not accept memory regions added after the VM starts, so virtio-gpu's Vulkan exposes no devices at all.
- Conclusion: the straightforward virtio-gpu approach is dropped. For the GPU, the only path left is the app as the renderer (guest Metal calls go over vsock and the app's metal2vulkan
  runs them on the Mali; this uses only memory registered at creation and vsock). Details are in the report's "Final verdict" section.

### Multiple vCPUs (2026-12-06)

- With `vm run --cpu-topology match_host` there are 8 vCPUs. The ADT is built from that VM's FDT with `make-avf-boot.py --cpu-regs all`.
- The ADT tool marks only the CPU with the largest `capacity-dmips-mhz` as a P core (on this device, the single X925). So the capacity was removed
  from the FDT (`vm-smp.dtb`), but then all eight became P, and utility and background QoS work did not run (below). Now
  `make-avf-boot.py --cpu-types` sets them (default: first half E, the rest P = `EEEEPPPP`, matching this device's order of four A720, then three X4 and one X925).
- `hw.activecpu=8`, and it takes about 130-150 seconds to reach the prompt.
- With several CPUs, `PEHaltRestart` does not return. So kernel patch 0003 calls PSCI SYSTEM_OFF/RESET before it.
  Both restart after a panic and power-off with `shutdown -h now` (about 16 seconds) were confirmed with 8 vCPUs.
- Boots often "hung" around the time launchd started. In fact crosvm died, not the guest. A secondary vCPU exits GenieZone with
  `InternalError`, and on the next run the crosvm thread panics with `unknown gzvm exit reason` (`vm-*.log`, crosvm SIGABRT).
  - It happened 15.6-29 seconds after VM start (not at a fixed time) and did not depend on the boot stage (it happened during the APFS mount and right after launchd).
  - It did not depend on CPU placement either. It happened with host core pinning (match_host), with 8 unpinned (`cpu_count=8`), and with 4 vCPUs on 4 A720 cores
    (`taskset 0f`). Hugepages (`vm run --hugepages`) had no effect either. Guest memory is memfd (shmem), and
    this device has `shmem_enabled=never`. It happened even with 4.7 GB of host MemFree, so it is not a free memory problem either.
  - It never happened with one vCPU. What the cases share is the moment when the guest first touches a lot of new RAM. GenieZone
    maps guest RAM into stage 2 on first touch, and when several vCPUs take those faults at once there seems to be a race (hypothesis).
  - Fix: firmware patch 0003 (`firmware/patches/edk2-gunyah/0003`), in PrePi while only the boot vCPU is running, reads every page of the whole 4 GiB of RAM
    once and writes the same value back (3.7 seconds). After that there are no stage 2 faults. The same 8 vCPU setup had died four times in a row just before;
    with this firmware it reached the root prompt (173 seconds) and a clean shutdown without a crash. The device's `edk2-display.fd` is this firmware
    (the previous one is `edk2-display-noprefault.fd`). The 4 GiB of VM memory is resident on the host from the start.
  - Freeing more host memory before boot was also unrelated to this cause.

### GUI: CPU compositing without a GPU (2026-12-06)

Upstream's DroidVMDisplay (IOMobileFramebuffer) goes in, and Metal is filled with "a fake device whose accelerator port is 0" so that SkyLight falls back
to its software compositor (idea taken from github.com/Rubanoxd/macos-pixel8a; that code is GPL-3.0, so it is not used).

Setup:
- The KC includes DroidVMDisplay, DroidVMEthernet and `avf/kext/AVFAccelerator`. AVFAccelerator is an `AGXAccelerator` (IOAccelerator)
  that attaches to IOResources. It only advertises `MetalPluginName=AVFSoftMetal` and refuses user clients.
- `avf/metal/AVFSoftMetal.mm` (`avf/metal/build.sh`) is a Metal plugin that IOGPU loads from `/Library/GPUBundles`. At run time it
  creates a subclass of `_MTLDevice` and answers 0 for `acceleratorPort`. The other methods are logging stubs that return 0 or NO.
- Deployment: `make-avf-boot.py --display --gpu-bundle BUNDLE` (puts the bundle's CDHash into the boot trust cache as an owner trust module),
  `stage-avf-disk.py --gpu-bundle BUNDLE` (copies it to `Library/GPUBundles` on the Data volume).

Findings:
- `MTLAddDevice` asserts that the device conforms to the `MTLDevice` and `MTLDeviceSPI` protocols. `_MTLDevice` itself conforms to neither,
  so the subclass declares the protocols and fills in the missing methods with stubs.
- On a virtual machine (`kern.hv_vmm_present`), QuartzCore picks RGhA as the framebuffer format. SkyLight's software compositor cannot take RGhA
  and aborts with "Unimplemented pixel format". When the upstream kernel's `vmm-hidden=WindowServer` boot argument hides
  hv_vmm_present from WindowServer only, it picks BGRA and works as is.
- `cons_ops_index` is SECURITY_READ_ONLY_LATE. With `serial=3`, when DroidVMDisplay turned off the screen console on the first frame, it wrote the same value
  again and panicked. Kernel patch 0004 writes only when the value changes.
- DroidVMDisplay's cursor goes to the virtio-gpu cursor plane. AVF has no virtio-gpu, so that transport's lock is NULL, and the first cursor swap
  panicked (`avf/patches/macos-droidvm/0001`: with no GPU, the cursor is composited during the CPU copy).
- Only WindowServer gets the fake Metal device. Other processes (RenderBox in SecurityAgent and others) saw the device, tried to actually draw,
  got nil from `newBufferWithBytes:` and died. Without a device they draw on the CPU.
- QuartzCore's CPU renderer (CA::OGL) asserts on backdrop (blur) layers:
  `r.update ()->_backdrop_invalidations_finalized` (prepare_layers_roi, ogl-layer.cpp). Every time the login screen (UserSelector) appeared,
  WindowServer died. At first, since this check runs only when CoreAnimation debug option 11 is off, the plugin
  called `CASetDebugFlags(0x800, 0x800)` in WindowServer. But option 11 is also the switch that turns off the ROI (redraw only the changed area)
  of `prepare_layers_roi`, so every frame in which anything changed redrew the whole layer tree.
  Cause: finalizing an update's backdrop invalidations is the job of `CARenderUpdateClipBackdropInvalidations` when the update "will clip backdrops"
  (`CARenderUpdateSetWillClipBackdrops`), but SkyLight calls it only on the Metal compositing path (`___MetalCompositeLayer_block_invoke`);
  the CPU path (`_CGLayerKitFetch`) goes straight to `CARenderOGLRender`.
  Now (2026-12-06): SkyLight calls `CARenderOGLRender` through a GOT slot in the shared cache (an `adrp x17; add x17; ldr x16,[x17]; braa x16,x17` stub),
  so the plugin replaces that slot in WindowServer (a per-process copy, `vm_protect(VM_PROT_COPY)`) with a wrapper function. For an update that
  is not finalized yet, the wrapper briefly turns will-clip on, calls `CARenderUpdateClipBackdropInvalidations(update, NULL)` (which clips nothing),
  and then calls the original function. The slot is found by decoding the stub that SkyLight's B/BL goes to, and the update's flag positions (at +0x590,
  bit 26 will-clip, bit 28 finalized) are written only after checking that they match the 27.2 machine code. Logs: `CARenderOGLRender hook in GOT slot …`,
  `finalized an update's backdrops …`.
  Option 11 is the default again (later the same day): this hook lost what is drawn on top of backdrops. Dock icons and Calculator buttons (glass effect) were not
  drawn, and a PAC crash that happened once while opening and closing an app was on this path too. After the two fixes in "Flicker and shadows" below, option 11 draws everything
  at the same speed (74 vs 75 swaps in 20 seconds of a screen whose clock changes every second). The hook is used only when `/var/db/AVFSoftMetal.roi` (any content) exists.
  This was found by reading the guest's 27.2 shared cache with `ipsw dyld disass/xref` from the upstream toolchain. `CADisableBackdrops` in `.GlobalPreferences` and
  "Reduce transparency" had no effect on the assert.
- The Setup Assistant that appears after auto-login is the new-account MiniBuddy (`Setup Assistant -MiniBuddyYes`, "How Do You Connect?"). Upstream
  saw that when every pane is set to be skipped, MiniBuddy never finishes and the Dock and Finder do not appear, so it skips it with `.skipbuddy` in the home folder.
  `stage-avf-disk.py --user` writes that file, and `--setup-done` writes the managed setting SkipSetupItems and the AVFInput keyboard type (ANSI).
- The disk has no accounts. `stage-avf-disk.py --user NAME:PASSWORD --auto-login` creates an admin account and auto-login.
  The current image has `galaxy`/`galaxy`. Auto-login itself worked (galaxy's agents started), but when WindowServer died
  the session ended and it went back to the login screen.

Results (2026-12-06):
- gui6: WindowServer sent out BGRA swaps, and a mouse cursor appeared on a black screen.
- gui12: The macOS 27.2 GUI appeared: a gray background, the menu bar (input source, Wi-Fi, date and time), and the Setup Assistant
  "How Do You Connect?" window that came up after auto-login. All of it was composited on the CPU without a GPU and received as a framebuffer stream. WindowServer did not
  die once, and it took 186 seconds to reach the prompt.
- The Setup Assistant appears to come back because the account's `com.apple.SetupAssistant` has no record of having seen this OS build (27.2 26B8125),
  so `--user` fills in that record (LastSeenBuddyBuildVersion and others, read from SystemVersion.plist on the System volume).

- pf2 (8 vCPU, prefault firmware, `.skipbuddy`): Dock, Finder and SystemUIServer start without Setup Assistant (within 3 minutes). In pf3, after waiting,
  the Golden Gate wallpaper, Dock, desktop widgets and the Finder menu bar were all drawn. The first screen shows a "The disk you attached was not readable"
  warning (the boot disk is FAT without partitions). The Dock and wallpaper appear a few tens of seconds late after login.
- That warning is turned off with diskarbitrationd's `DADisableUnreadableNotification` (`/Library/Preferences/SystemConfiguration/
  com.apple.DiskArbitration.diskarbitrationd.plist`). `stage-avf-disk.py --setup-done` sets it, and it did not appear again in the rx
  runs.
- The lock screen at boot came from loginwindow leaving `autoLoginUserScreenLocked` set during a long session (auto-login works, but behind the lock
  screen). `--auto-login` deletes this key.

Input (2026-12-06):
- `avf/kext/AVFInput`: upstream DroidVMInput (BSD-2-Clause-Patent) moved to AVF's CAM bus. Upstream uses an IOPCIDevice with an ECAM window or MSI-X;
  AVF has neither, so it finds the virtio-input functions on bus 0 of `pci-host-cam-generic` and polls them every 4 ms
  (the transport is `AVFVirtioPci.h` from AVFVirtioBlock). Each device becomes a HID device. By default the touchscreen becomes a digitizer,
  like on a touchscreen Mac; with the current boot argument `droidvm-touch-digitizer=0` it is an absolute pointer (the finger is the pointer and the left button).
- `vm run` has no way to attach input devices. The app passes multi-touch and
  keyboard as socket pairs in `VirtualMachineRawConfig.inputDevices` (crosvm `--input`) and writes virtio-input events (8 bytes: type, code, value) directly to the other end
  (`app/src/dev/darwindroid/app/GuestInput.java`, same format and order as the framework's `VirtualMachine.writeEventsToSock`).
  The hardware keyboard uses scanCode (= Linux key code); the soft keyboard uses an Android key code table and a US layout character table.
- This device's virtmgr is built with paravirtualized_devices, so it does not ignore input devices (the string "Input device configuration not
  supported" is absent).

- Confirmed in the app (app1): `AVFInput: function 7: touch screen`, `function 8: keyboard`, `2 device(s)`. Tapping the warning's Ignore with `adb shell input tap`
  moved the pointer exactly to that spot and closed the dialog (report x 16371, y 14399 = 640,352 / 1280x800). In the search field opened by tapping Apps in the Dock,
  `input text safari` was typed as is.

Speed (2026-12-06, under investigation):
- On the desktop, WindowServer stays at 600% or more (6 of the 8 vCPUs) and the screen updates at 1 frame per second or less (DroidVMDisplay "at most 1 frames in a
  second"). Other processes are nearly idle.
- `sample WindowServer`: the main thread draws the CA layer tree with the CPU renderer (CA::OGL::SW) in
  `CompositorSW::CompositeLayersToDestination → layer_blit_entry → CARenderOGLRender`. ImagingNode/LayerNode/FlattenNode/FilterNode nest dozens of levels deep (offscreen
  passes), and the top of the profile is `image_sampler<ARGB8>`, `tex_color_matrix_4x4_bias`, `scanline`, `vBoxConvolve`. The render-server thread
  waits in `CA::Render::Fence::resolve_batches`.
- Changing the wallpaper to a solid color (Solid Colors/Black.png, `com.apple.wallpaper.choice.image` in Index.plist), or turning on "Reduce transparency", "Reduce
  motion" and widget hiding and restarting the Dock and others, left it in the 600% range. These settings, changed directly on the device's disk, were lost when the disk
  was rebuilt from base + patch before rx1.
- That 600% was measured on top of the lock screen (autoLoginUserScreenLocked). After the lock was removed (desk1), WindowServer on an idle desktop
  is close to 0%, and only frames in which the screen changes are expensive. The suspected cause was option 11 turning off ROI, and it was replaced with the GOT hook above.
- Results with ROI on (rx1-rx4, rs1): WindowServer did not die once through the login screen, desktop and notification banners (`finalized an update's
  backdrops` was actually logged). On an idle desktop, WindowServer is not in the top 6 in top. A comparison on a changing screen is still to do:
  there was no way to launch apps from the shell (opendirectoryd below).
- The wallpaper sometimes staying black is unrelated to ROI. With both option 11 (rx5) and ROI (rx4), full-screen frames alternate between wallpaper and black,
  at the same time that WallpaperAgent exceeds its 30 MB memory limit (EXC_RESOURCE). In rs1, with ROI on, the wallpaper stayed visible.
- On the first boot (right after the disk is rebuilt from base + patch), iconservicesagent uses 400-600% for a few minutes while it rebuilds the icon cache.

opendirectoryd (2026-12-06, rs1; cause and fix below in "utility and background QoS work does not run"): every user lookup takes exactly 60 seconds. `id -G 501` and `id -un 501` take 1:00.1, and the second time
too (not cached). Root lookups also queue behind other lookups. `sample opendirectoryd`: the getpwnam/getpwuid/getgrgid threads are in
SystemCache's `_refresh_if_necessary_async_wait` (dispatch group wait), and no thread is doing that refresh. So the signal that the refresh is done
never comes, and each lookup waits until the time limit and then answers with the value it has. Restarting opendirectoryd or turning on AppSSODaemon makes no difference.
Because of this, `sudo -u`, `launchctl asuser 501 open`, root's `defaults write` (on user files) and `odutil` hang or take minutes,
and launching apps in the GUI is likely slow for the same reason.

### utility and background QoS work does not run (2026-12-06, rs3, rs4)

- Cause: the kernel scheduler is `sched_amp` (`kern.sched: amp`), but all CPUs in the ADT had `cluster-type` P (`hw.nperflevels: 1`).
  `sched_amp_qos_max_parallelism` returns the number of E cores for the utility, background and maintenance QoS, and the workqueue takes this value at startup
  as the per-QoS limit (`wq_max_parallelism`). With 0 E cores the limit is 0, so constrained work at those QoS levels (blocks submitted to global queues or
  `dispatch_get_global_queue(QOS_CLASS_UTILITY/BACKGROUND)`) never gets a thread. Overcommit queues and
  QoS default and above do run, so boot and the GUI worked.
- This was the cause of opendirectoryd's 60 seconds. SystemCache puts the refresh block on a global queue at the caller's QoS with `dispatch_block_create(ASSIGN_CURRENT|ENFORCE_QOS_CLASS)`
  and waits 60 seconds with `dispatch_group_wait`. For a lookup sent from the shell (PRI 20 = utility), the refresh block
  never ran, so it waited until the time limit; the group stayed on the entry, and later lookups waited on the same group. The same lookup
  for a user not seen before took 0.08 seconds from a `ProcessType=Interactive` launchd job, and 1:00.1 from the shell for another user not seen before.
- Fix: CPUs 0-3 in the ADT are E and 4-7 are P (`default_cpu_types` in `make-avf-adt.py`, upstream `MACOS_CPU_TYPES`). Upstream kernel patch 0021
  already supports two clusters. rs4: `hw.nperflevels: 2` (Performance 4, Efficiency 4), `id -un 501` 0.66 s, `id -G 501` 0.10 s,
  `sudo -u galaxy whoami` 4.8 s, `launchctl asuser 501 open -a Calculator` 0.8 s (Calculator opens), and `log show` produces output too (3 minutes).
  The `launchctl bootout` that used to hang appears to have the same cause.
- Also revived: powerd now works, and in a shell-only boot it turned the display off after about 2 minutes (DroidVMDisplay "display off") and locked the screen.
  Because of the lock screen's Aerial video background, WindowServer was at 322% and VTDecoderXPCService at 130%. When the screen locks, loginwindow
  writes `autoLoginUserScreenLocked` again, so the next auto-login also lands behind the lock screen. `stage-avf-disk.py --setup-done` now
  sets powerd's AC sleep timers (display, system, disk) to 0 and the uid 501 account's screen saver `idleTime` (ByHost) to 0.
- Redeploy check (rs5, first boot of a disk rebuilt from base + patch): straight to the desktop with no lock screen, `pmset` sleep 0, `id -un 501`
  0.09 s, no `autoLoginUserScreenLocked`. iconservicesagent uses 400-570% for about 10 minutes and then goes quiet; after that, the idle desktop shows
  kernel_task at about 20% and WindowServer outside the top 6. WindowServer's abort at shutdown ("mutex lock failed", the static mutex in `note()`) also
  stopped appearing (`note()` now uses a heap object that is never freed).
- The default wallpaper is Aerial. The video comes from sylvan.apple.com, but the VM has no network (-1009), so for the first few minutes the background was white,
  and then the Golden Gate still image was drawn. On the desktop no video is decoded (VTDecoderXPCService is not near the top).
  Changing Index.plist to a solid-color PNG (`com.apple.wallpaper.choice.image`) and restarting WallpaperAgent left Golden Gate in place.

ROI comparison (rs4, switched within one boot by restarting WindowServer with `killall loginwindow`; 20 seconds of a screen where Terminal prints `date`):
- 5 lines per second: ROI has WindowServer at 78%, 4.9 fps (152 kpx per frame); option 11 has 81%, 5.3 fps (167 kpx). No difference on this screen.
  These are updates to a window with no blur (backdrop) layers, so ROI has nothing to save. A difference should show on screens covered with blur, such as the lock screen.
- 20 lines per second (ROI): 9.2 fps, WindowServer 151%, kernel_task 95%, Terminal 53%. Drawing about 220 kpx per frame on the CPU is the limit.
- `sample` takes only about 20 samples per second in this VM, so it is not suited to analyzing WindowServer.

Flicker and shadows (2026-12-06, cf1, sh1-sh4, 1 and 2 in `avf/metal/AVFSoftMetal.mm`):
- Symptom: every action looked as if the screen were redrawn from scratch, and windows and widgets flickered, appearing and disappearing.
- Cause: SkyLight's CompositorSW draws only the changed parts into the framebuffer it gets (assuming that buffer holds the previous frame). But QuartzCore's
  IOMFB display alternates between 2 framebuffers (sometimes 3), so each frame's changes went into only one of them, and the screen flipped between the new picture and
  the old one. On the measured screen, 98 of about 102 changed tiles per frame reverted to the earlier picture. It was unrelated to DroidVMDisplay releasing the swap wait
  early.
- First attempt: the kernel copies the frame it displayed into the previous framebuffer (`avf/patches/macos-droidvm/0004`). It guesses which buffer comes next,
  so it went wrong when QuartzCore used 3, and fps dropped too. It is now off by default (`debug.droidvm_display_mirror=0`).
- Fix: the plugin wraps the `CompositeLayersToDestination` slot (+0x90) of the CompositorSW vtable in WindowServer. The vtable's location
  (`__ZTV12CompositorSW`, in SkyLight's `__AUTH_CONST`) is the 27.2 shared cache address + slide, and the slot is written only after checking that it points to that method
  and checking the method's machine code (IA signature blending the slot address with discriminator 0x397c, and a `VM_PROT_COPY` copy as with the GOT hook). Before drawing,
  if the target IOSurface differs from the one drawn last, the wrapper copies the whole last frame into it. About 4 ms per frame at 1280x800.
  cf1: 367 swaps in 20 seconds, 0 reverted tiles. Turned off when `/var/db/AVFSoftMetal.nocarry` exists.
- Shadows: every window got a black blob of the same size and shape beside and above it, and the window content was drawn offset by the shadow, so touch positions
  did not match the screen. The CPU path was drawing old-style window shadows without blur in the wrong place, and CompositorSW's shadow methods
  (`CreateShadowFromMask`, `CreateShadowFromLayers`) were never even called. WindowServer debug option 0x4000 turns window shadows off
  (`CGXWindowIsShadowed` reads only bit 6 of the second byte of `_CGSDebugOptionFlags_`; in 27.2 SkyLight that is the only place that reads this bit).
  Clients cannot change this option (`CGSSetDebugOptions` 1002), so the plugin turns it on inside WindowServer at startup and before every composite.
  Windows are drawn in place and input positions match. Shadows are kept when `/var/db/AVFSoftMetal.shadows` exists.
- Result (sh4, carry + shadows off + option 11): in both the clock screen test and the app open/close test, 0 frames have 4 or more reverted tiles, and on the clock screen
  WindowServer is at about 11%. The number of swaps follows the amount of changing content.
- White wallpaper: the default provider "default" (Aerial) shows the Golden Gate still image, then turns white after WallpaperAgent changes it.
  Picking a still image (`/System/Library/Desktop Pictures/Mac Blue.heic`) with NSWorkspace `setDesktopImageURL:forScreen:options:error:` (JXA)
  makes it stay. The choice in `~/Library/Application Support/com.apple.wallpaper/Store/Index.plist` is then provider
  `com.apple.wallpaper.choice.image`, with Configuration as the bplist `{"type": "systemDesktopPicture", "url": {"relative": "file:///System/
  Library/Desktop%20Pictures/Mac%20Blue.heic"}}` (an earlier attempt that changed only the Files entry had no effect).
- White widget: the gray-white box on the desktop is the People widget (PeopleWidget_mac). The sandbox blocks `/var/db/CoreDuet/People/interactionC.db`,
  so only a placeholder remains. Writing `StandardHideWidgets` and `StageManagerHideWidgets` as true to the account's `com.apple.WindowManager` and
  restarting WindowManager made it go away (hide desktop widgets).
- Putting it on the disk: `stage-avf-disk.py --user NAME:PASSWORD --wallpaper '/System/Library/Desktop Pictures/Mac Blue.heic'` writes
  Index.plist (AllSpacesAndDisplays and SystemDefault linked to a single still image). The widgets need no new option:
  `--default '~com.apple.WindowManager:StandardHideWidgets=true' --default '~com.apple.WindowManager:StageManagerHideWidgets=true'`.
  A new account has no earlier WallpaperAgent records and may migrate the store at first login, so the values the guest wrote are also passed as is:
  `--default '~com.apple.wallpaper:StoreIndexMigrationVersion=10' --default '~com.apple.wallpaper:SonomaFirstRunMigrationPerformed=true'`.
  Because of paths with spaces, these arguments are passed in a file, one per line (`STAGE_ARGS_FILE` in the redeploy script).
- First boot of a freshly built disk (sh5): Mac Blue wallpaper, Dock icons, no widgets, no shadows. After login, the provider in Index.plist was still
  `com.apple.wallpaper.choice.image`. During 30 seconds of opening and closing Calculator and TextEdit, the 4 frames with many reverted tiles were
  the wallpaper showing again as windows closed (normal) and the Calculator buttons below.
- Remaining: glass buttons in inactive windows are not drawn. With Calculator in front the buttons show, but with another app in front the button area is black,
  and at the moment the active state changes the buttons flicker for a frame or two. Turning on "Reduce transparency" made no difference.

Image quality and screen refresh (2026-12-06):
- At integer scale factors (1280x800 → 2560x1600, 2x) the app scales without filtering (nearest). Text edges are not blurred, and pixels show as 2x2.
- HiDPI test: giving the app `--es fb 2560x1600` (a new intent extra, default 1280x800) brings up the firmware, DarwinBoot, DroidVMDisplay and AVFDisplayLink
  all at 2560x1600 (the whole path accepts up to 4096). But WindowServer draws in a 1280x800 1x mode, and DroidVMDisplay copied that as is
  into the top left of the 2560x1600 buffer. Changing CurrentInfo Scale in `com.apple.windowserver.displays.plist` to 2 made no difference.
  This appears to be because DroidVMDisplay offers no 2x (HiDPI) mode; making it work needs a fix to that mode list, and CPU compositing, copying and transfer volume
  would grow 4x. For now it stays at 1280x800.
- App screen refresh rate: while dragging a window, the SurfaceView got 16-17 frames per second (frame interval at least 50 ms), because AVFDisplayLink rested
  50 ms after each copy. Now it copies every 33 ms counted from the start of the last copy (30 Hz, the same as DroidVMDisplay's swaps).
  This can be changed with `avf-display-ms=N`. While dragging TextEdit it reached 25-27 frames per second (8-10 for a large Safari window, because WindowServer is slow).

Ghosting while dragging windows (2026-12-06, 3 in `avf/metal/AVFSoftMetal.mm`):
- Symptom: while dragging a window, the window's area became a window-shaped gray (#AAAAAA) and black blob, and the window content was drawn at twice the window origin (2p),
  clipped to the window rectangle. Without the carry, those frames stayed behind as traces (nc test). It was unrelated to option 11, the GOT hook path, the carry and shadows,
  and CompositorSW's FillSurface/CopySurface were never called during the drag.
- Cause: the gray is `layer_blit_entry` filling the tile buffer with 0xaa. `_CGLayerKitFetch` draws the window's CA content into that buffer,
  and sets the update rectangle by subtracting the window origin p (window transform +0x4a8). During a drag, the content inside the update is itself already at +p (what adds it
  was not found in the code), so the origin was applied twice.
- Fix: wrap the SkyLight GOT slots of `CARenderOGLSetUpdateRect` and `CARenderSoftwareSetDestination`, which only `_CGLayerKitFetch` calls;
  when the return address is in that function and `PKGWindowIsDragging` is true, shift the update rectangle and the destination origin by p (times the scale). The window pointer and
  scale come from that function's x28 and s8 (naked thunk). Both TextEdit and Safari were drawn in place on every frame during a drag.
  `/var/db/AVFSoftMetal.nodragfix` turns it off; `draglog` logs the rectangle and both origins, 20 lines per second.
- Remaining: large windows are slow because CA renders each rounded-corner row (a rectangle 1 pixel high) separately. After dragging Safari, the previous position showed again
  once or twice and then went back.

Glass effect (Liquid Glass, 2026-12-07, `avf/metal/AVFSoftMetal.mm`, summary in [glass-parity-summary.md](docs/reports/glass-parity-summary.md)):
- Symptom: with CPU compositing, the Dock and Control Center were fully transparent (what was behind showed through as is), and the menu bar was opaque gray.
- Menu bar: "Reduce transparency" (reverted with `~com.apple.universalaccess:reduceTransparency=false`) had turned on SkyLight's gray fallback background.
- Why there was no glass: the base image's `/Library/Preferences/.GlobalPreferences` had `CADisableBackdrops=YES`, so CA did not create backdrop layers
  at all. Now the stage argument `--default .GlobalPreferences:CADisableBackdrops=false` puts the fix into the image.
- After that, CA's CPU renderer painted backdrops gray. `cabackdrops` replaces `SWContext::sw_renderer_p` (vtable +0x500)
  so that render_background uses the backdrop visitor instead of gray. The CPU renderer has no Liquid Glass material (refraction, rim), so
  `ownblur` draws blur, tint and rim itself under the entries (bounds, radius, flags) from `CARenderUpdateGetAllBackdropLayerInfo`.
  Entries inside windows, entries under other glass and hidden entries are skipped.
- Defaults (in the code since glass-parity9): backdropfill, cabackdrops, backdropsurface and ownblur are on, and backdrops that WindowServer knows about
  are left alone. `/var/db/AVFSoftMetal.no<flag>` turns one off, and `nodefaults` returns to the old rules.
  `glasslog`, `glasslist`, `animwatch` and `rendersample=N` are for diagnostics.
- `sdftiles` (glass-parity10, off by default): draws each SDFElementLayer element of a glass entry as its own tile. In gp22o, the 11 Control Center
  modules came out as separate glass tiles in nearly the same places as on the GPU (0.02 ms), and a notification banner was drawn as one tile too
  (out/glass-parity/gp22). Remaining differences: the window-wide blur entry behind the tiles (flag 0x5) shows as a frosted back panel on the CPU, while on the GPU
  the background is sharp. The "Wi-Fi", "Bluetooth", "AirDrop" and "Focus" titles are missing on the CPU (guessed to be the vibrancy filter). The tiles are whiter than on the GPU.
- Result: the Dock and Control Center look like translucent blurred glass, and the menu bar is transparent as on a MacBook.
- Reference: in a test composited on the tablet GPU (avf-gpu-ws=1, out/gpu-exp/ws1f), CA drew real Liquid Glass. Each Control Center
  module is its own glass tile, and there is no large back panel. The CPU path draws one large back panel by default, and module tiles with `sdftiles` on.
- Remaining: toolbars and sidebars are white (on the GPU, the Finder sidebar and toolbar capsules are glass). Notification banners are drawn on the CPU too:
  in gp22o the "Software Update" banner shown at startup, and in gp22q (no glasslog) a test osascript banner, appeared as glass.
  That they were not visible before was due to glasslog or timing. When an app opens, the CA render of the Dock area takes 0.2-0.6 seconds per composite, and with Safari open, compositing
  stretches to seconds.

### Feature check: network, audio, app compatibility (2026-12-07, gp25-gp32)

Tested on the tablet with its screen off, using only the console and the app's control broadcasts. Evidence is in `out/app-compat`, `out/net`, `out/audio-test/gp29`,
`out/glass-parity/gp31`.

Network (`avf/net`, report docs/reports/network-bridge.md):
- AVF has no virtio-net, so the guest's `ddnetd` (root LaunchDaemon) creates a utun device and sends packets to the app over vsock 5300.
  The app's `libddnet.so` does user-space NAT (TCP, UDP, ICMP) and sends DNS queries to the Android resolver (`android_res_nsend`).
  It is registered with configd as the primary service, so the guest sees it as wired, and it uses whatever network the tablet uses (Wi-Fi or cellular).
- gp31 results: about 2 minutes after boot, utun0 becomes the default route. 0 DNS failures; a 20 MB download at 11.4 MB/s (Cloudflare) and 9.2 MB/s (Google).
  Upload 7.2 MB/s. www.apple.com over HTTPS 20 times, all 200, 0.09-0.19 seconds each. Works for both root and a normal account. Safari opens Wikipedia.
- Remaining:
  - The first boot from a new disk downloads about 1 GB in 5 minutes (ddnetd statistics, gp32). These are UAF/MobileAsset assets such as Siri speech recognition and TTS,
    language models, dictionaries and fonts (`/System/Library/AssetsV2/com_apple_MobileAsset_UAF_*`). softwareupdated, mobileassetd and nsurlsessiond
    fetch them from Apple's CDN. A real Mac also downloads these once after initial setup. Automatic updates (`com.apple.SoftwareUpdate`,
    `com.apple.commerce`) are turned off, and there are no recommended updates.
  - The NAT's TCP collapsed under load (gp30). The retransmission timeout was fixed at 50 ms, there was no congestion window, and queueing time counted toward the RTO.
    So the App Store window and apple.com looked empty during downloads. Fixed with RFC 6298 RTT/RTO, a Reno congestion window and a 256 KiB queue,
    and a guest test `ddnet-test` was added (report section 11, confirmed in gp34).
  - `ddnetd` had the same vsock write bug as the GPU stream (the gp43 "dren" item under the apps' Metal below). Writes are now cut to fit the socket's free space
    (gp44, gp45). gp45 speed (out/net/gp45/speed.txt): 20 MB download 10.4-11.7 MB/s, 20 MiB upload
    12.6-16.8 MB/s (faster than gp31's 7.2 MB/s). Meanwhile, 31 writes were cut to fit the free space, and vsock refused 0.
  - The guest has no Wi-Fi menu and no Bluetooth devices. A test that turns the tablet's Wi-Fi off and on has to be done by hand on the tablet, because adb is connected over Wi-Fi.
  - The App Store works (gp43b, gp43d, out/app-compat/gp43d). The "Cannot Connect" seen earlier (gp42, gp43) happened only on the first launch on a new
    disk.
    - On the first launch, the App Store could not get its UI asset (`macos-appstore.jetpack`) from `jetpackassetd` (`JetEngine.DaemonError
      code=5`, `DaemonResponseCodableError code=1`). The daemon was still downloading that asset **(assumed)**.
    - From the next launch on, the daemon serves the asset from its cache ("Using cached asset", assetVersion 27.2.0-11), and the welcome screen → automatic update
      prompt → notification prompt → article cards on the Discover page all appear. They were stepped through with taps from the app's control broadcast (`ctl.sh tap X,Y`, guest coordinates).
      Signing in was not tried.
    - The network is not the problem. In gp43c the guest connected to 14 App Store, mzstatic, iTunes, Weather and CloudKit hosts in 0.04-0.17 seconds
      (out/net/gp43c/curl-hosts.txt), and during the 100 seconds of opening the app no socket was stuck in SYN_SENT. The "Operation timed out" in the App Store log
      is an unused HTTP/3 (QUIC) connection closing after 30 seconds.
    - Games still shows "Cannot Connect". Pressing Retry starts loading again (gp43d games2). The result will be checked on the next run.
    - libMobileGestalt failing to find device information keys (`copySyscfgDictionary` fails) did not stop the App Store from opening.
      Imitating a real Mac's serial number is not used.

Tablet folder (gp39, report docs/reports/tablet-files.md, evidence out/gpu/ws2-gp39/files-dd.txt and ddnet-test-files.txt):
- The app's `libddnet.so` has an NFSv3 server (`avf/net/app/ddfs.c`), which the NAT connects to the guest's 10.0.2.2:2049. It exports the tablet's whole shared storage
  `/storage/emulated/0`. The app needs "All files access" (MANAGE_EXTERNAL_STORAGE) (the app's Files button, or
  `adb shell appops set dev.darwindroid.app MANAGE_EXTERNAL_STORAGE allow`).
- The guest's root LaunchDaemon `dev.darwindroid.tablet-mount` mounts it at `/Volumes/Tablet` about 1 minute after boot.
- AVF virtio-fs is not used, because Apple's virtio-fs driver attaches only on top of an IOPCIDevice.
- The NFS client kext was not in the KC, so at first `mount_nfs` failed with `0xdc008001` (gp38). But the k27 kernel's `__TEXT_EXEC` overlaps
  the code locations of nfs, smbfs, webdav and triggers. So `avf/k27/kc-move-text.py` moves that code to free space below the kernel and
  fixes the references, and then patch `avf/patches/macos-droidvm/0006` adds them to the keep list (in gp39k, nfs loads at boot).
- Speed (gp39, root):
  - `dd` 8 MiB: write 13.6 MB/s, read 42.9 MB/s. 64 MiB: write 19.5 MB/s, read 35.8 MB/s.
  - `ddnet-test files` 64 MiB: write 50.5 MB/s, read 72.2 MB/s, contents identical.
  - The normal user (501) also creates and reads files.
- The Finder Quick Action "Send with tablet (Quick Share)" puts the file in `Download/From Mac` and opens Quick Share on the tablet. There you
  pick an iPhone or a Mac. 2026-12-12: `tablet-share` from the console opened Quick Share on the tablet for a test file (the
  guest got `Quick Share opened on the tablet for …`); right after it, adb over Wi-Fi dropped and did not come back within 2 minutes.
  Delivery to an Apple device, AirDrop receiving and the Finder sidebar remain to be checked.

Audio (`avf/audio`): the guest's HAL plugin DarwinDroidAudio sends to the app over vsock 5200, and the app plays it with AudioTrack. It follows the tablet's
output route, so if Bluetooth earphones are connected to the tablet, the sound comes out there. gp29: about 82 ms latency, and it reconnects even when coreaudiod
is restarted.

Pointer authentication (arm64 apps): Apple CPUs turn off all four PAC keys for arm64 (not arm64e) processes. Upstream k27 patch 42 turns off only the A keys,
so on this tablet, which has FEAT_FPAC, every C++/ObjC exception in an arm64 app died with SIGBUS (iTerm2 `EXC_ARM_PAC_FAIL`).
Kernel patch `avf/patches/xnu-12377/0006` turns off the B keys too. Confirmed with the one-off test programs exc-test and pac-probe (gp30).

Random crashes (stack guard, PAC, malloc, dispatch, objc; report docs/reports/stack-guard-crashes.md, evidence out/asid/gp42):
- Symptom: various processes died at random times. The gp40 sweep produced 14 crash reports in 32 minutes. The same app was fine on its next
  launch.
- Cause: 16-bit ASIDs are off on the k27 board, so some 500 processes shared 255 hardware ASIDs. On top of that, the shared
  region (dyld shared cache) mappings were global. xnu flushes a colliding ASID only on that CPU. But GenieZone moves vCPUs
  between physical cores without cleaning up the TLB, so another process's page at the same address remained visible.
- Fix: kernel patch `avf/patches/xnu-12377/0009`. It gives each address space a 16-bit hardware ASID (2048 of them) and makes the shared region mappings
  non-global. The boot console shows the line `pmap: a hardware ASID per address space (16-bit, 2048), shared region mappings non-global`.
  With the boot argument `avf-nested-ng=0`, only the shared region stays global as before (for A/B testing).
- gp42 check (same disk, 820-850 processes, `asid-test` alias 300 × 120 seconds with 5 apps open)

  | | Current kernel (0001-0008) | 0009 |
  |---|---|---|
  | alias (whether another process's memory is visible) | FAIL foreign=40 secret=4 deaths=3 | PASS foreign=0 secret=0 deaths=0 |
  | regs (registers before and after system calls) | Test process dies with abort | PASS changed=0 |
  | guard (copyout overflow) | PASS | PASS |
  | New crash reports in those 3 minutes | 14 (WindowServer, Dock 2, logd, Music, WebKit, the test itself and others) | 0 |
  | alias iterations | 2.80M | 4.31M |

  With 0009 the boot time (85 seconds to WindowServer) was unchanged.
- 68-app sweep with 0009 (gp42, out/asid/gp42/sweep-0009.txt): in about 30 minutes the only new crash report was one from Weather, and that
  was the gp41 `CAMetalLayerInvalid` exception below. WindowServer never restarted.
  - The gp40 sweep on the current kernel had 13-14 in 32 minutes.
  - Of the apps that died back then, Siri AI, Image Capture and Podcasts all came up this time; Freeform was the exception. Freeform and Notes were reported as "not running"
    but had no crash reports. Opening them one at a time in gp43b, both were alive after 21 seconds and showed their first-run welcome screens
    (out/app-compat/gp43b). It was a measurement problem in the sweep.
  - The 13 reports collected with the same disk on the current kernel (out/asid/gp42/crash-reports.txt) match this bug exactly:
    `__stack_chk_fail` in Dock, WindowServer, logd, the test itself and others, SIGSEGV in malloc and dyld, and libpas lock assertion failures.

App compatibility (gp25, gp25b, gp30):
- Of the 65 built-in apps, 59 still have a live process after 20 seconds: Safari, Notes, Mail, Maps, Photos, Music, Podcasts, TV,
  System Settings, Terminal, Disk Utility, Activity Monitor, Console and others. The rest:
  - Mission Control, Time Machine and Screenshot do not stay around as processes anyway.
  - Apps did not leave a process either (needs checking).
  - Games and Weather crash as described below.
- Crashes: Games and Weather (null address access), the Dock once, WallpaperLegacyExtension. Apps have no Metal device
  (AVFSoftMetal gives a device only to WindowServer). Most apps work with CPU rendering.
  - Cause for Games and Weather (gp33 crash logs, out/app-compat/gp33/ips): both die in `swift_getObjectType(nil)` inside the private
    framework VFX. Weather dies while connecting its first scene (`AppSceneDelegate.scene(_:willConnectTo:)` →
    WeatherUI → VFX), and Games while unpacking VFX assets on the `com.apple.games.vfx.loader` queue. VFX assumes that a Metal device
    exists and does not check for nil. A real Mac always has a device, so giving apps a device solves this.
  - The apps' Metal device (gp40, out/gpu/app-metal-gp40, checked with the screen off, docs/reports/gpu-app-renderer.md "The apps' Metal device: a port pool"): with the boot argument
    `avf-gpu-apps=1` (added by `make-avf-boot.py --gpu-bundle`), apps on AVFRemoteMetal's list (`apps.txt`: Weather, Games)
    get the tablet GPU as their Metal device. Each app process uses a free one of the vsock ports 5101–5104, and the app (APK) opens a session per
    port. Kernel patch 0008, which lets this pass the apps' sandbox, is needed. To turn it off, boot with `avf-gpu-apps=0` or start the app
    with `--es gpuapps 0`. This is the slow path (an app's drawing comes back to the guest and then goes up again through WindowServer's session).
  - gp40 check
    - **Weather**: the first launch got its own device on port 5101 and stayed alive with its window drawn for 836 seconds (guest-weather.png).
      Both the list lookup and 0008 worked.
    - **Games**: the second launch got port 5102. Three Mali devices (WindowServer, Weather, Games) were open at the same time,
      and it stayed alive for 79 seconds.
    - **Closing and reopening**: after `killall`, each device was released in about 30 ms, and WindowServer's display was unaffected. The reopened Weather
      reused 5101.
    - **Remaining crashes**
      - The reopened Weather died after 7.5 seconds. libnmb refused a texture view that changes the texture type (`Unsupported(TextureView
        { kind: TextureType })`), and 30 ms later a PAC failure hit in `swift_release` on the main thread. A fix is under way on the GPU side.
      - Games' first launch died in Game Center (objc_msgSend in `GKDaemonProxy init`) before reaching Metal. The second launch worked.
    - **Not yet confirmed**: neither app has any record of drawing with the remote device (0 command buffers). Whether Metal drawing done by an app itself
      reaches the screen is still unknown.
  - gp41 check (out/gpu/app-metal-gp41; libnmb patch licensed-m2v-0004: texture view conversions 1D↔1D array, 2D multisample↔multisample array)
    - **avf-metal-probe -t vlw**: PASS. A refused view still comes back to the app as an ordinary +1 object and is freed once when released. The drawable of a
      CAMetalLayer the app has not touched is a plain BGRA surface. 300 frames drawn in one window were all presented correctly in 37.6 seconds (8 fps).
    - **Metal drawing by an app reaches the screen**: in the gp42 boot, the `-t w` window was captured at 12 seconds (display-probe-window-gp42.png).
      A yellow triangle on a blue background shows on the display through WindowServer. The chain app Metal device → tablet GPU → guest surface →
      WindowServer compositing → screen works end to end.
    - **The real reason Weather dies**: with `NSApplicationCrashOnExceptions` on, it was opened twice and died both times after about 13 seconds, with
      0 refusals. The exception is `CAMetalLayerInvalid`.
      - Location: `-[CAMetalLayer setPixelFormat:]` ← `CLKUIMetalQuadView` in WeatherUI ← `NUNIAstronomyVistaView` (astronomy background).
      - If the device supports `MTLGPUFamilyApple3`, WeatherUI picks a 10-bit extended range (XR) format (BGR10_XR_sRGB, BGRA10_XR_sRGB).
      - For that format, QuartzCore separately asks the device `supportsExtendedXR10Formats`. Our device answers "yes" to Apple3
        but returns the Metal base class's "no" to this question. This mismatch raises the exception.
      - With the setting off, AppKit only logs the exception and moves on. But the unwinding passes through SwiftUI frames that are not exception-safe,
        so the PAC failure of the reopened Weather in gp40 is likely an aftereffect of this exception (assumed).
      - The GPU work covered making the device's answers consistent and making XR drawables work end to end.
  - gp43 check (out/gpu/app-metal-gp43, kernel 0009): the app device answers "yes" to `supportsExtendedXR10Formats`, and the app (APK) holds XR drawables
    as RGBA16Float stand-ins and converts them to Metal's XR encoding on write-back (`avf/gpu/remote/ddgpu-xr.h`).
    - **probe -t eE**: PASS. The XR surfaces the guest provides are uncompressed `'w30r'` and `'w40a'`. For both formats the surface bytes
      match Metal's encoding (difference 0, including values outside 0–1). A window showing the two layers side by side appears on screen with the right colors
      (display-probe-xr.png). 228 frames in 30 seconds (7.6 fps).
    - **Weather**: even with `NSApplicationCrashOnExceptions` on, there are 0 `CAMetalLayerInvalid` exceptions, and the window and sky background are drawn
      (display-weather1.png).
    - **Remaining crash**: both times it dies about 130 seconds after opening. The app (APK) receives a record with a wrong size from the guest and drops the session
      (`bad record from the guest (op 18229, 1852139876 bytes)`; 1852139876 is ASCII "dren", so the stream appears to have slipped into the middle of a
      payload). After that every Metal call fails, and VFX stops with `TexturePool.swift:62: Fatal error: Unable to allocate
      render target`. Just before, Weather refreshes the precipitation map snapshot. This became GPU work (task 5).
      - Cause: XNU's vsock sets the amount it can send (the so_snd high-water mark) to the peer's credit. So even a write of 64 KiB or less
        is sent in two pieces when credit runs short, and if the second is refused (ENOBUFS), the whole write is reported as failed. The first piece had already gone,
        but nmb-remote resent the whole write, and the stream slipped. Now each write is cut so that it does not exceed the socket's free space (`SO_SNDBUF`) or the low-water mark,
        and every record is stamped, so that on a slip both sides log the record number. The guest network's `ddnetd` did the same kind of write
        and was fixed too.
      - **gp44 check** (out/gpu/app-metal-gp44): every session line shows `records stamped`, and probe `-t e` passes. Weather was left open twice (exception option
        on, then off) for 5 minutes each, and both times it stayed alive (closed with `killall` after 325.5 and 324.3 seconds; the second run had 1211 records).
        There was no `stream broke` and no new crash report.
    - The weather values are empty ("--"). The data does arrive (gp43e, out/gpu/app-metal-gp43e). With no location permission it uses three default cities,
      Apple's weather service answers within 1.5 seconds, and the current weather and hourly and daily forecasts go into the cache ("Weather data fetched from WDS and
      stored in cache"). But at the same time the VFX background does not appear.
      - nmb-remote refuses 6 of VFX's render pipelines ("tessellation and linked functions are not forwarded yet", 0 linked functions).
      - Graph script functions are not found ("couldn't find function for script __vfx_script_…").
      - So the scene is not loaded (`isVfxSceneLoaded=false`) and the window stays in its loading state **(assumed)**.
        This became GPU work (task 6).
      - task 6 result: the refusals were caused not by tessellation but by VFX shaders linking VFX API functions as private functions in `MTLLinkedFunctions`.
        A path that sends that list on to the app (op 52, 53) was added. The graph script errors appear the same way with the real Weather on the development Mac,
        so they are Apple's.
      - **gp45 check** (out/gpu/app-metal-gp45): probe `-t f` PASS. 7 of Weather's 10 linked pipelines were built on the tablet GPU, and
        `Publishing VFX background responses` appeared for the first time. The list model updates too ("views will update").
      - The other 3 are refused by libnmb (metal2vulkan) on the app side. The particle shader `particle_quad_frag` uses half-precision cube texture sampling
        (`air.sample_texture_cube.v4f16`), which cannot be translated yet. A libnmb patch is needed.
        - **Cause found in gp49w** (out/gpu/weather-gp49w). The VFX library on the development Mac (26.3.1) differs from the guest's (27.2), so
          it did not reproduce in Task 12. Fetching the guest's library over the LAN and translating it with the linked functions attached gave the same
          refusal as on the tablet.
        - The condition is `enable_texture_cube` turned on together with `enable_texture_2d` (or `3d`, `2d_array`).
        - The shader first samples the material texture as 2D and, if cube is on, samples the same texture again as a cube and uses only that value.
          Once the constants are applied, the 2D sample is dead code, and the Metal compiler removes it. The translator does not remove it and refuses because one texture
          has two shapes.
        - metal2vulkan patch licensed-m2v-0006 was written (Task 14). It removes texture reads whose results nobody uses before lowering.
          On the Mac, the guest library's three combinations and all 32 combinations give `verified: PASS`.
        - Not confirmed in gp50 (screen off, out/gpu/app-metal-gp50/weather-session.txt). Weather was left open for about 40 seconds, but
          it built only 1 compute pipeline and 0 command buffers. It did not request the particle pipelines, so 0006 was not exercised.
          The weather values were "--" too.
        - **Confirmed in gp50b** (out/gpu/app-metal-gp50/weather-gp50b.txt). With Weather open for 5 minutes, it received the VFX graph
          library within 1 minute and built all 11 pipelines, including 8 render pipelines with linked functions attached. 0 refusals
          (gp45 had 3 of 10 linked pipelines refused). No crash reports either. The weather values are still "--".
      - In gp45, Weather ended after 15.3 seconds without leaving a crash report (only a `.diag` from coresymbolicationd at the same time).
        When reopened in gp45b it stayed alive for over 1 minute even though the same 3 were refused. It is not a crash that always happens.
    - In the same run WindowManager also died once (no report was collected). A window asking again for screen capture permission
      ("bypass the system private window picker") appeared, caused by the script's `screencapture`.
- Whether windows are actually drawn (gp43f, kernel 0009, 3 contact sheets in out/app-compat/gp43f): 14 apps were opened one at a time and the screen captured at 25 seconds.
  No new crash reports in 20 minutes.
  - Window and first screen appear correctly: Photos, Podcasts, Calendar (month view), Reminders, Messages and FaceTime (Apple Account sign-in), Mail (add account),
    Books, Stocks, Home ("must sign in to iCloud"), Calculator. The same holds for Freeform, Notes and the App Store from earlier.
  - Maps: the window, sidebar and notification prompt appear. In gp47u, after closing the prompt, the map area was plain background color
    (out/app-compat/gp47u/maps.png). Maps draws with Metal, but it was not on the app list (`apps.txt`: Weather, Games), so it got no device.
    - Added to the list in gp48, it got a device, but the map area turned black (out/gpu/app-metal-gp48/maps-refusals.txt).
      66 of 218 render pipelines were refused. The Maps shaders (`DaVinci::elevatedFill_vertex`, `elevatedStrokeWithDistance_vertex`)
      use clip distance, the Mali-G925 lacks Vulkan's `shaderClipDistance`, and metal2vulkan refuses such functions.
      Command buffers were also refused 39 times with `foreign fence`.
    - So Maps was left off the list (a plain background is better than a black screen). A libnmb patch that turns clip distance into a fragment discard
      was taken on in the GPU work (Task 12, together with Weather's cube f16 sample).
    - **Maps draws in gp50** (licensed-m2v-0005 and fence forwarding op 58, out/gpu/app-metal-gp50/maps-session.txt). Clip distance and
      `foreign fence` refusals are 0. So Maps was added to `apps.txt`.
      - Remaining refusals: 2 render encoders are refused with `AttachmentUsage { BGRA8Unorm_sRGB }`, and their 41 commands become "no such encoder".
        They try to draw into sRGB textures created without the RenderTarget usage. Lookups of 3 Core Image functions (`_betterDown2` and others) also fail 6
        times. Both went to the GPU work (Task 15).
      - **Fixed in gp51** (licensed-m2v-0007, out/gpu/app-metal-gp51/maps.txt). Maps draws into two 900x900 sRGB textures created with only the ShaderRead
        usage. Apple's driver accepts this, so the runtime now accepts it too. Refusals dropped from 62 to 6, and
        the remaining 6 are Core Image looking up prebuilt kernels, which are nil on a real Mac as well.
  - Also in gp47u: Hangul and Hanja on a Korean web page (Wikipedia) render correctly with the system fonts. Preview opens PDFs.
    `screencapture` produces a 1280x800 PNG, but when it is called from a script, macOS shows a screen recording consent window.
  - Spotlight: `mdutil -s /` says "Indexing enabled", but even after the fourth boot from this disk `mdfind` finds nothing
    (0 app bundles).
    - gp48 (new disk, 14 minutes after boot, out/app-compat/gp48/spotlight.txt): mds, mds_stores and mdworker run and `.Spotlight-V100/Store-V2`
      exists, but results are 0 for both root and the normal user. The step that opens the index store fails. mds_stores gets ENOENT while opening an index file
      (`fd_create_sibling_protected`), cannot read the header (`header pread error`), and closes the index. After that mds logs "DiskStore bringup
      failed". mds also gets ENOENT 2630 times from `getattrlist` when looking up parents by file id, and `sysctl_queryfs` gives ENOENT too.
    - It may be related to the AKS that emulates data protection classes (`sheng-aks`) or to the shared data volume (`-apfs_shared_datavolume`).
      Static analysis was done separately (Task 11).
    - gp49: even after reindexing with `mdutil -E`, it was still 0 after 30 minutes.
    - gp49s (out/app-compat/gp49s, one-off test tool fsid-probe): both ways in which mds looks up files by id are blocked, only in the guest.
      - The `/.vol/<fsid>/<inode>` path gives ENOENT on every volume. Each volume's root (`/.vol/<fsid>/2`) fails too. On the development Mac the same
        tests all pass. `fsgetpath()` works in the guest too.
      - mds's `sysctl_queryfs` (VFS_CTL_QUERY of sysctl `vfs.generic.ctlbyfsid`) gives ENOENT only on the root volume; other volumes work.
      - Cause (Task 11, docs/reports/spotlight.md): the k27 kernel is built with the iOS-family config `MASTER.arm64.bcm2837`, which
        lacks `config_volfs` (the macOS config has it). So namei does not translate `/.vol/…` into a real path. Kernel patch
        0010 (avf/patches/xnu-12377) adds that one line. The root-only ctlbyfsid ENOENT is stock xnu behavior and not a problem.
        Build and check (gp50) wait until the Windows build PC is back.
      - **Fixed in gp50** (out/app-compat/gp50). With 0010 in the kernel, `/.vol/<fsid>/<inode>` opens, and all 22 fsid-probe
        tests pass. Right after `mdutil -E /`, `mdfind` found 310 apps; 12 minutes later 320, with 3 hits for Calculator.
        The same after a reboot.
      - Separately, the guest's APFS container has no data protection, so creating a file with a protection class is refused with ENOTSUP. pkg installs
        still worked, and this is not the first Spotlight failure. If gp50 shows the same refusal in mds_stores, a kernel patch (0011) that drops the class
        will be written.
        - gp50: the kernel log shows `rejecting class open (class 6)`, but indexing works. fsid-probe `dp` (create with protection classes 0, 3, 4
          and reopen) passes too. So 0011 is not written.
  - Music, TV: the process is alive, but there was no window at 25 seconds. The cause was apsd being disabled (gp45c below).
  - Games: "Cannot Connect" at first, and after Retry it keeps loading for over 90 seconds. The Games process logs no errors.
    In gp45d, with apsd on, it was still loading for 60 seconds (out/app-compat/gp45d/games.png).
- apsd and audiomxd (gp45c, gp45d, evidence out/app-compat/gp45c, gp45d): the base disk (the seed made by upstream) disables
  9 daemons with launchd overrides: audiomxd, CSCSupportd, fskitd, mdmclient, ftpd, fairplayd, AppSSODaemon, xprotectd, apsd
  (disabled-jobs.txt).
  - apsd (Apple Push Service): upstream turned it off because "it throws an exception at startup and restarts every 10 seconds, and for each crash report ReportCrashService
    exceeds its 120 MB limit". Now, after kernel 0006 (B keys) and 0009, it does not die when turned on. It started only once in 12 minutes
    (runs = 1) and used 2.5 seconds of CPU. It cannot get a push certificate ("Couldn't find activation record", AVPIdentity errors,
    apsd-errors.txt). That is because there is no device activation record; push notifications will not arrive unless a real Mac's identity is imitated.
  - With apsd on, Music and TV open their windows (music-with-apsd.png, tv-with-apsd.png). But both show "An unknown error occurred
    (-42408)".
    - Music's log has a FairPlay signing failure (`ICFairPlayError -42405`, prewarmSAP) and an AuthKit anisette error (-8004)
      (music-fairplay.txt).
    - The FairPlay kexts (FairPlayIOKit, AvpFairPlayDriver) are on the disk but not in the KC. AvpFairPlayDriver, the one for virtual machines,
      uses a device provided by the host (Apple's Virtualization), and AVF has no such device. So DRM playback in Apple Music and the TV app
      cannot work with this design. Playback of ordinary files added to the library has not been checked yet.
  - audiomxd: at first this project turned it off because of CPU use (the CPU item above). But macOS 27's media routing lives in it.
    - With it off, video playback in Safari fails with `FigXPC -16155` (failure to connect to com.apple.coremedia.routingcontext.xpc).
      YouTube showed "An error occurred" (youtube-audiomxd-off.png, media-audiomxd-off.txt).
    - With it on, sound came out of the tablet. `ddaudio-ctl` showed running 1, and a speaker icon appeared in the address bar.
    - audiomxd used 0.31 seconds of CPU in 3 minutes (cpu-audiomxd.txt). The old CPU problem happens when no user is logged in,
      and the current disk logs in automatically.
  - From gp46 on, both are turned on with `stage-avf-disk.py --enable-job com.apple.apsd --enable-job com.apple.audiomxd` (build line `enabled jobs:
    com.apple.apsd, com.apple.audiomxd`).
  - The guest's time zone was the image's America/Los_Angeles (the clock itself was right). The VM has no location, so automatic time zone does not work;
    `--timezone ZONE` writes `/etc/localtime`. The build for this tablet uses Asia/Seoul.
    - In gp47 the link pointed directly to `/usr/share/zoneinfo.default/Asia/Seoul`, but about 80 seconds into the first boot, right after UpdateSettingsTool's
      UpdateTimeZone, it changed to `America/Los_Angeles` (out/app-compat/gp47t).
    - `systemsetup -settimezone Asia/Seoul` in the guest links to `/var/db/timezone/zoneinfo/Asia/Seoul` (macOS creates that directory
      on every boot), and it stayed KST after a reboot (gp47t). `--timezone` now writes the same form. The new disk in gp48 was
      KST from the first boot.
    - On a disk already in use, change it with `sudo systemsetup -settimezone Asia/Seoul` in Terminal or under Date & Time in System
      Settings.
  - YouTube's video area is blank white (youtube-audiomxd-on.png). The call with which WindowServer creates a texture on top of the decoder's IOSurface
    (`nmb_texture_new_on_surface`) is still a stub that does not reach the app, so it was refused 2656 times
    (console-surface-refusals.txt).
    - **Fixed in gp47** (out/gpu/video-gp47). The guest sends the changed parts of the decoder surface to the app, and the app's libnmb
      converts YCbCr (`'420v'`, `'420f'`, 10-bit `'x420'`) to RGBA (wire op 56, 57). Results:
      - YouTube video (480p `'420v'`) shows, and frames change during playback (youtube-1~3.png, 20 seconds apart). Colors are right too.
      - QuickTime Player shows the first frame of HEVC and H.264 files. The desktop's Aerial video (4K `'x420'`) takes the same path.
      - WindowServer's `texture over surface refused` count is 0 (2656 in gp45d).
      - During YouTube playback WindowServer composited 18-24 times per second (about 11 for a still screen). About 15 MiB per second goes up to
        the app.
      - `probe -t y` FAILs, but that is a limit of the test. The app keeps the converted texture private and so refuses CPU `getBytes`,
        while the steps that read the same texture through a blit were correct. From gp49 the test reads through a blit and passes (out/gpu/video-gp49).
      - Paused video in QuickTime turning black (gp47) was attributed to QuartzCore detaching the video layer into a separate display layer,
        and from gp49 it is no longer detached (write `on` to `/var/db/AVFRemoteMetal.detach` for the old behavior). During gp49 no video layer was ever
        detached, and QuickTime video was visible. But it did not turn black with the switch on either, so reproducing the original scene (after playing an H.264 file)
        needs another look with the screen on.
  - YouTube sound dropped out about 2 times per second (underruns of the app's jitter buffer, logcat-audio.txt). The guest sends audio records late when it is busy,
    and the buffer target was fixed at 40 ms.
    - Now, when the buffer runs empty, the target grows by 20 ms (up to 200 ms), and after 60 seconds without running empty it shrinks by 10 ms. The added latency is reported
      to the guest as device latency, so video and sound stay in sync.
    - A "late guest" test was added to AudioPeerTest. With a guest that stalls for 30-90 ms at a time, the fixed target ran empty 37 times in the second 1-minute period;
      now it is 0.
    - **gp45e check** (out/audio-test/gp45e): during 3 minutes of playing the same YouTube video there were 4 underruns (gp45d had about 200 in the same
      time). The target rose to 100 ms within the first 1 minute and stayed at 90-100 ms; the latency reported to the guest is 132-142 ms.
      During the following 90 seconds of repeated afplay there were no underruns, and the target came down to 70 ms.
- Third party (arm64): iTerm2 (after 0006), Firefox, Stats, Rectangle and VLC run. On first launch iTerm2 calls `/usr/bin/pip3`, which brings up
  the "install command line developer tools" window; a real Mac without the developer tools does the same.
- Installing from a DMG, the usual way (gp46b, out/app-compat/gp46b): inside the guest, the vendor's DMG was downloaded with curl, attached with `hdiutil attach`,
  and copied to `/Applications`. curl does not add the quarantine attribute, so no Gatekeeper window appears.
  - Downloads: Chrome 289 MB in 25 seconds, Discord 234 MB in 22 seconds, Slack 215 MB in 21 seconds (about 90 Mbit/s, the tablet's network).
  - Chrome: the "Welcome to Google Chrome" window and the notification permission banner appear, and 5 processes are alive after 45 seconds.
  - Slack (Electron): the sign-in screen is drawn correctly.
  - Discord (Electron): at 45 seconds the window was empty. In gp47u, after waiting 150 seconds, it got as far as the sign-in screen
    (out/app-compat/gp47u). It was slow because it downloads updates on first launch. Right after copying, opening it by name, as in `open -a Discord`, gives
    "Unable to find application". That is because LaunchServices does not know the app yet; opening it by path works.
  - Notion (Electron, gp47u): the sign-in screen appears and 8 processes are alive. It registers itself as a login item.
  - Telegram Desktop (Qt, gp47u): exited within 60 seconds without a window, and left no crash report.
    - **Fixed in gp49w/gp49x** (out/app-compat/gp49x). It was not a permission window. With no Metal device, Qt's RHI probing
      failed, it fell back to Apple's software OpenGL, and then Telegram ended itself with SIGABRT. The Telegram log says this renderer
      is known to be broken on macOS 27. Telegram's own Crashpad caught the crash, so no macOS report was left.
    - With Telegram added to the app list (`apps.txt`), it uses the Metal renderer (`RHI: Probe backend=Metal device=Mali-G925-Immortalis MC12`),
      and the welcome window ("Start Messaging") was drawn. It stayed alive for over 90 seconds. It is on the list from gp50 on. Signing in was not
      tried (it needs a phone number).
  - gp49t (out/app-compat/gp49t): installer packages (.pkg) and the latest DMGs from GitHub work too. There were no crash reports.
    - Zoom Workplace (.pkg 38 MB): `installer -pkg` finishes in 134 seconds and "The installation is complete" appears. The local network
      permission window and the background item notification appear too, as on a real Mac.
    - Microsoft Edge (.pkg 450 MB, downloaded in 22 seconds): installs in 262 seconds, and the welcome window and the YouTube home page are drawn.
    - Obsidian 1.15.1 (Electron): the vault picker appears. IINA 1.5.2 (mpv-based video player): the welcome window and the what's-new notes appear.
    - During installation the kernel logs "disk2s2 rejecting class open (class 6) because we're not content protected". Unlike on a real Mac, the guest's
      Data volume does not have data protection (`protect`) turned on. Installation worked, but this may be related to Spotlight, so it was
      passed to Task 11.
  - The only crash report during this run is from mds_stores. 220 seconds after boot, while indexing the new disk for the first time, Spotlight code did a
    `dispatch_sync` onto its own queue and libdispatch killed it. launchd restarted it, and `mdutil -s /` says "Indexing enabled".
- Electron apps (VS Code 1.149.0): the window opens, but the renderer dies during V8 startup (analysis: docs/reports/electron-va.md).
  - The cause is not the address space. V8's `FlagList::FreezeFlags` makes `v8_flags` read-only assuming 16K alignment,
    but the guest kernel (4K pages) loads Electron Framework on a 4K boundary, so that CHECK fails. The
    `cppgc::InitializeProcess` in the crash log is just the nearest exported name.
  - The main process survives because Electron passes it `--no-freeze-flags-after-init`. The renderer's large reservations all fit in the current 512 GiB user
    address space.
  - Workaround: `"js-flags": "--no-freeze-flags-after-init"` in `~/.vscode/argv.json`. Confirmed in gp32: the renderer stays alive, and
    the workbench and sign-in sheet are drawn (out/app-compat/gp32-vscode).
  - Real fix: kernel patch `avf/patches/xnu-12377/0007` aligns user-space anywhere placement and the executable and dyld slides to 16K,
    the same layout as Apple's 16K kernels. Confirmed in gp33: boot and the PAC tests still pass, vm-probe's images and anywhere
    placements are all on 16K boundaries, and VS Code draws as far as "Welcome to VS Code" without argv.json.
- Screen capture: Digital Color Meter killing WindowServer (half-float capture surface) was fixed by AVFSoftMetal switching the capture surface of CPU compositing
  to BGRA (gp31: 101 captures, 0 aborts; with the fix off, the aborts return).
  - `screencapture` and `CGWindowListCreateImage` getting no image was a TCC (screen recording) denial. As on a real Mac, a permission window appears
    on first use. For tests, writing the console shell's permission directly into the guest's TCC.db gives 1280x800 screenshots and window captures (gp32).
  - Mission Control's window thumbnails are drawn gray and black. Thumbnails are drawn from a flattened copy of the window, and on the CPU path that copy
    is not created (analysis: docs/reports/ws-capture2.md).

One fact about speed: while the screen is off, the VM process (`crosvm_darwindroid_macos`, the app's uid) is in the Samsung cpuset `/moderate` and
runs only on the small cores 0-3 (up to 2.4 GHz) (Cpus_allowed_list in `/proc/<pid>/status`). All speed figures so far were measured in this
state. The app process is also in `/moderate`, and the VM process appears to inherit the cpuset from the app. Confirmed in gp35. When the VM is
started with the screen on and the app in front, the VM process and the app both go into `/top-app` and use all of cores 0-7 (4 small, 3 medium, 1 big
core).

Screen compositing speed (gp46, screen off, evidence out/gpu/app-metal-gp46, report gpu-app-renderer.md "gp46 results"):
- An app's Metal window (probe `-t w`) runs at 10.5-11.2 fps. 300 frames took 27.2 seconds (gp41: 37.6 seconds, 8 fps).
- The new "surface hand-off" works correctly. WindowServer no longer re-uploads a drawable the app drew but takes it over inside the app, so WindowServer's
  uploads dropped from 55.6 MiB to 1.5 MiB in 24 seconds. Still, fps is unchanged.
- The limit is WindowServer's compositing cycle. With display sync off, the probe draws 23.3 fps, but what reaches the screen is still about 11 per second.
  DroidVMDisplay is not late (VBL 30 Hz, 0 late ticks, copy about 5.8 ms). Bringing compositing forward became GPU work (task 9).
- With the screen on and the app in front, the VM also uses the big core, so real use may be faster than these numbers (the fact above).
- gp48 (screen off, out/gpu/app-metal-gp48, report "Task 9"): "frames in flight" was added. WindowServer no longer waits for the command buffer to finish
  before presentation.
  - While dragging a Finder window, the presentation wait dropped to 0 ms (16-17 ms with it off, ws-activity.txt).
  - fps with the screen off is unchanged. The probe window gets 9.0 fps (on) and 10.3 fps (off), and 17.2 and 23.1 fps with display sync off.
    The difference is within run-to-run variation, and most of the frame time is still `nextDrawable` (73-88 ms).
  - During YouTube playback WindowServer composited about 30 times per second (gp47: 18-24).
  - AVFDisplayLink's lease was never used (`0 in a lease`). That is because the app has no surface while the screen is off; it needs checking with the screen
    on.
  - vsock spin (`avf-vsock-spin-us=200`) made no difference (probe 11.1 fps), so it is not on by default.
- gp50 (screen off, out/gpu/app-metal-gp50, Task 13): the slow side is the guest's WindowServer, not the app.
  - probe `-t R` (a CARenderer inside the probe composites like WindowServer) runs at 30.0 fps with `nextDrawable` at 0.5 ms. The app's GPU command
    buffer takes about 5 ms, and an in-flight presentation waits 4.4 ms for the command buffer.
  - The window (`-t w`) runs at 10.2 fps (`nextDrawable` 75.7 ms). WindowServer composites an app frame 190-240 ms after its command buffer
    finishes. With display sync off it draws 20.7 fps, but WindowServer presents 14-17 times per second, and every 5 seconds 24-39 frames
    are never composited.
  - DroidVMDisplay does not block. The waits of on-screen swaps were all released as soon as the copy finished (113 of 113). But
    even in WS2 it copies the framebuffer into the boot framebuffer on the CPU at every swap (5.4 ms each) and waits for that copy before the next swap.
    In WS2 these bytes are not used for the screen.
  - The biggest clue: one WindowServer frame took 30.8 ms to send 1062 records. nmb-remote calls `writev` on the vsock once per record.
    Batching the records, and skipping DroidVMDisplay's copy in WS2, were taken on as
    Task 16.
- gp51 (screen off, out/gpu/app-metal-gp51, Task 16): record batching went in, but fps rose only a little.
  - On the second boot of the same disk the probe window gets 12.2 fps, and 11.6 fps with batching off (gp50: 10.2). With display sync off, 18.3 fps.
    On the first boot of a new disk it was 8.4 vs 6.6 fps.
  - So record writes were a small part of a frame's time. Measuring directly where WindowServer spends its time (`sample` and
    the activity lines) is done in gp51c. Without the WindowServer flag the activity lines default to `quiet` and do not appear.
  - Skipping DroidVMDisplay's copy (0007) does not take effect with the screen off, because the lease is 0. It needs checking with the screen on.
- gp52 (screen off, out/gpu/app-metal-gp52, report "gp51, gp52 results"): **probe window 11.7 → 29.7 fps** (same boot).
  - gp51c WindowServer samples: on every commit the encode thread spent 55-60 ms per frame comparing the display framebuffer (1280x800) with `memcmp`
    (about 80 MiB/s). Meanwhile the main thread waited in `waitUntilScheduled`.
  - This comparison never finds anything, because the app never writes the display back. So it is now skipped. Writing `off` to `/var/db/AVFRemoteMetal.fbskip`
    restores the old comparison.
  - The next cost is the time the app spends comparing its own CAMetalLayer drawable at commit (13-17 ms for 252 KiB). The pages are in memory.
- Broken icons in Safari's YouTube playback bar (gp54, report "gp52d-gp54 results"): with accelerated drawing turned off in the guest's WebKit, they draw correctly.
  - Accelerated drawing means drawing into an IOSurface with CoreGraphics; on a Mac that draws with Metal. The guest's WebKit GPU process has no Metal device:
    the sandbox blocks vsock.
  - Cause (gp55, one-off test program avf-cg-probe, out/gpu/app-metal-gp55): in a process without a Metal device, a CoreGraphics IOSurface
    context loses transparency layers. Alpha layers and shadow-style layers come out empty, and shadow layers are clipped and offset. Given an
    AVFRemoteMetal device, the same program draws the same as on a Mac.
  - Turning it off is also faster. Safari's fps on a page that redraws every frame was 20.5/10.0/21.0 for off/on/off (gp55).
  - Stage arguments: `--default .GlobalPreferences:WebKitDebugAcceleratedDrawingEnabled=false --default
    .GlobalPreferences:WebKit2.AcceleratedDrawingEnabled=false`. The first is read by WKWebView in ordinary apps, the second by Safari.

GPU path WS2 (gp35w, out/gpu/ws2-gp35, design: docs/reports/gpu-app-renderer.md "WS2 part 1"): the tablet GPU (Mali-G925) does WindowServer's compositing,
and the app shows that framebuffer directly in its own overlay. Tested with the screen on; it met every pass criterion.
- Write-back of 'CA Framebuffer' is 0 (gp27 with ws=1: 279 MiB). The app showed 480 of 493 presentations, with 0 refusals.
- The presentation wait averages 8.3 ms (ws=1: 36.1 ms). While dragging a window it runs at 27.8 per second (display 30 Hz), and the command buffer takes 4 ms.
- Guest screenshots capture the screen exactly as it is at that moment.
- Default path (gp39, out/gpu/ws2-gp39, checked with the screen off, docs/reports/gpu-app-renderer.md "WS2 part 5"): the boot argument `avf-gpu-ws=2` alone
  gives WS2 without a flag (port 5100, gate 5 s, no trial). `make-avf-boot.py --gpu-bundle` adds this argument, and the app serves port 5100
  without an extra. To turn it off, write `off` to the flag `/var/db/AVFRemoteMetal.WindowServer`, boot with `avf-gpu-ws=0`,
  or start the app with `--es gpuserver 0`. If the flag exists, its value ("port gate trial") is used as before.
- While the screen is off, WindowServer keeps drawing, and the app answers presentations without a surface and remembers the last frame. When the screen comes on,
  it shows that frame right away. `--es displaysnap NAME` (broadcast) writes that frame to `files/display-NAME.bmp` even with the screen
  off.
- After gp38, on a WindowServer restart (`killall -9`), the app died inside the Mali driver (the first submit of session 2, where the libnmb runtime finishes its own
  upload command buffer). This was judged to be runtime state left over from session 1, and the device is now opened and closed per gpuserver session.
  `device=shared` in `files/ddgpu-trace.txt` returns to the old way (one device per process).
- gp39 check (screen off): a new disk, booted without a flag or app extra, came up in WS2. WindowServer was restarted three times at 5-minute intervals,
  and each time the session's device was closed (46-65 ms) and opened again (23-80 ms). The app process stayed the same; in 30 minutes there were no watchdog lines
  and no crashes, and only 1% of the battery was used. `displaysnap` gives the same picture as a guest screenshot. A check with the screen turned on and off remains.
  - For a few minutes after the first login on a new disk, the wallpaper is dark gray. What gp40 showed:
    - 3 minutes after login it was gray; after 15 minutes the default wallpaper was there.
    - With the wallpaper extension added to the list and restarted, it did not request a device, and the wallpaper stayed the same.
    - So this is taken to be late drawing on the first boot, not a Metal device problem.
  - After `killall WindowServer`, unless `/var/run/com.apple.loginwindow.didRunThisBoot` is deleted, a password screen appears instead of auto-login.
- While dragging windows, and on a still screen with a page moving behind a window, every other frame was broken (gp35w, gp36, gp37, out/gpu/ws2-gp37).
  Window content went missing, leaving white rectangles or empty areas. The cause is that CoreAnimation commits and waits mid-frame at every 64th render target
  of a frame. The guest sent a presentation at each of those waits, and the app showed a half-drawn frame. Now the app
  holds such a presentation (48 or more render passes after the previous presentation); if the same framebuffer continues, it drops it, and if a different framebuffer
  starts, it shows it (docs/reports/gpu-app-renderer.md "WS2 part 4"). Confirmed in gp38 (out/gpu/ws2-gp38). In the still screen recording,
  A-B-A frames (one frame differs while the frames before and after are the same) went from 199 of 201 in gp37 to 0, and the drag recording has 0 too. Held
  presentations were 649 of 1729.

Mouse (after gp36, confirmed on the tablet): a Bluetooth mouse came in as touch. The app's mouse mode (GuestPointer) was on only with `--es pointer 1`,
so movement (hover) did not reach the guest. As a result the Mac cursor stayed at the top left, both it and the Android arrow were visible,
and window buttons only went into the hover state on the first click and were pressed on the second. The app source now makes mouse mode the default (off with `pointer=0`, from the next APK).

CPU compositing speed (gp32, out/glass-parity/gp32, report docs/reports/gp28-speed.md):
- The tablet does not starve the VM. The time the vCPU threads waited on the run queue is about 6% of their demand. During the scenario the 4 vCPUs ran
  3.5-3.8 seconds per second each. In other words, the guest keeps the 4 small cores fully busy.
- The composites lasting seconds were work, not waiting. Opening Control Center, one composite took 4-5 seconds of CA rendering and 160,000-920,000 page faults
  occurred.
- Snapshots (the app's PNG encoding) were not the cause. A run without snapshots was the same.
- Causes (docs/reports/gp32-faults.md):
  - Opening Control Center makes five windows with glass (Control Center, menu bar, Dock, Safari, Finder). backdropfill handled only up to 4,
    so CA redrew the fifth window on every fetch. Each time, the background capture, blur and glass filter ran again.
  - The page faults are CA's own. `CA::Render::aligned_malloc` mmaps every software surface and `aligned_free` munmaps it,
    so every surface faults in freshly zeroed memory again. Guest pages are 16 KB.
  - `sdftiles` was not the cause. The run with it off (C) was faster because in that run Safari died during the drag, leaving 4 glass windows.
- Fixes (`gp32-faults.diff`, applied, tested in gp35):
  - Up to 8 glass windows are handled. `/var/db/AVFSoftMetal.glasswindows` can lower this.
  - capool: replaces QuartzCore's mmap/munmap GOT slots so that only CA surface buffers are reused from per-size pools. Reused buffers are zero-filled,
    and idle buffers are kept only up to 96 MB and 5 seconds. `nocapool` turns it off.
  - After a slow composite, the speed log gets one line naming the window CA spent the longest on and why.

Next steps:
- Check in the app: desktop without the lock screen, app launch speed (opendirectoryd no longer blocks), CPU when changing the screen by touch.
- Find the cause of the WindowServer frame cost (about 160 ms for 220 kpx) and of kernel_task at 95%.
- Compare lowering the resolution and lowering the display Hz.
- INTx interrupts (polling for now), the cause of xprotectd's repeated restarts (turned off for now).

The conversion that shows user space a 24 MHz timebase (k27 patch 0040) computes the ratio from the greatest common divisor with the hardware frequency, so it also
works unchanged at 13 MHz, as 24/13.

### Battery, power with the screen off, 60 Hz, clipboard, microphone, camera, OS import (2026-12-10, gp56-gp57)

Tested on the tablet with its screen off, using the console and the app's control broadcasts.

Battery (`avf/power`, report docs/reports/battery.md):
- The app (`GuestPower.java`) sends Android's battery state over vsock 5400. The guest's `ddpowerd` (root LaunchDaemon) registers an "internal battery" with powerd
  as an IOKit power source. So `pmset -g batt` and the menu bar show the tablet battery (charging icon confirmed in the gp56
  snapshot). It fills in charge level, charging state, time remaining, time to full charge, voltage and health.
- Turning on Android's power saving mode also turns on macOS Low Power Mode (`pmset -a lowpowermode`).
- While the screen is off, `ddpowerd` puts a "slow down" lease on three of our drivers.
  - `AVFDisplayLink`: cuts the framebuffer copies that nobody looks at from 30 to 2 per second.
  - `AVFInput`: polls every 100 ms instead of every 4 ms.
  - `AVFVsock`: when idle, wakes every 16 ms instead of every 2 ms.
- Result: idle with the screen off, the VM's CPU use dropped from about 97% of one core to about 46-51%. The lease does not slow drawing
  (at 30 Hz, lease on/off 29.4/29.5 fps). It is released as soon as the screen comes on. On the next boot the daemon starts again and the battery shows.

60 Hz (gp56f-gp57): DroidVMDisplay's refresh rate (`droidvm-display-hz`) was raised from 30 to 60.
- At 30 Hz, the one-window drawing test (`avf-metal-probe -t w`) ran at 29.5 fps, and nextDrawable waited 21.7 ms every frame,
  because CoreAnimation aligns frames to refresh slots.
- At 60 Hz it reached 58.2 fps (without pacing). CPU with the screen off is about the same, 49% vs 51%.
- With `--display`, `k27/make-avf-boot.py` sets 60 by default. Change it with `--kernel-arg droidvm-display-hz=N`.

Skipping the app drawable comparison (`AVFRemoteMetal`; turn it off by writing off to the switch `/var/db/AVFRemoteMetal.drawskip`): if the IOSurface
seed of a CAMetalLayer drawable is unchanged, the comparison at commit is skipped. encode+commit per frame dropped from 5.4 ms to 0.7 ms.

Clipboard (`avf/clip`, report docs/reports/clipboard.md): the guest's `ddclipd` (per-user LaunchAgent) and the app exchange text and images over vsock 5410.
Text copied on the Mac was confirmed to reach the tablet's clipboard. The tablet-to-Mac direction can only be tested with the screen
on: Android lets only the app that is visible on screen and has input focus read the clipboard.

Microphone (`avf/audio`, report docs/reports/audio-mic.md "Tablet results"): the guest gets a "Tablet Microphone" input device, and the tablet microphone opens only while
a Mac app is recording.
- With the screen off, Android silenced the recording (`silenced` in `dumpsys audio`). Since the `microphone` type was added to the app's foreground
  service, it is `not silenced`. This type is added only when RECORD_AUDIO is granted.
- The console test receiving only 0s is due to macOS's microphone permission. coreaudiod log: `Client is not granted access to the input device.`
  A root process on the console has no permission. An end-to-end test has to be done with the screen on, after granting the permission in a GUI app.

Camera (`avf/camera`, report docs/reports/camera.md):
- The CoreMediaIO Camera Extension is registered as a launchd job without sysextd, in the same form as macOS's built-in camera extensions.
- In gp57, with SIP on, "Tablet Camera" appeared in CoreMediaIO and AVFoundation (1280x720, 640x480, 30 fps). The app connected over
  vsock 5420.
- The app sends frames from Camera2 as NV12, unconverted. Whether images actually arrive has to be checked with the screen on, in Photo Booth, after granting the camera
  permission in both macOS and Android.

OS import (report docs/reports/os-library.md, guide docs/bring-your-own-macos.md):
- The app keeps one folder per system (`files/systems/ID`), and boots, imports and deletes systems picked from a list.
- Import works through a folder picker (SAF) or adb push. Unsupported builds are refused according to `disk/supported-macos.json`.
- The PC-side command is `disk/make-system.sh`. You supply macOS yourself. This project does not distribute macOS.
- Upstream's input step (`scripts/macos-inputs.py`) downloads the needed parts of the IPSW directly from Apple's CDN. Your own PC downloads them from Apple,
  so the distribution situation is the same, but there is no way yet to pass in an IPSW file you already have.
- The development path (`/data/local/tmp/darwindroid` and extras) stays as it is.

App defaults (gp57): started without extras (from the icon), it comes up with the tested configuration: 6 GiB, 4 vCPUs, `edk2-display-tlbis.fd`, `boot-gui.img`.
The tablet's `boot-gui.img` is now gp57. The previous one was kept as `boot-gui-gp51.img`.

macOS versions (report docs/reports/macos-versions.md, `disk/supported-macos.json`, `disk/check-ipsw.py`):
- What exists now is tied to one build: the OS is 26B8125, the kernel collection 26B123.
- The kernel patches are tied to the xnu source version, and the hooks in AVFSoftMetal and AVFRemoteMetal are tied to that build's shared cache addresses.
- So when macOS is updated, they have to be refitted. `check-ipsw.py` refuses builds that have not been verified.

Remaining work:
- Tests to do with the screen on: microphone (Voice Memos), camera (Photo Booth), tablet→Mac clipboard, smoothness and CPU of real apps at 60 Hz.
- To include in the next disk redeploy: `power/stage-guest.py`, `clip/stage-guest.py`, `audio/stage-guest.py`, `camera/stage-guest.py`,
  the gp56 AVFRemoteMetal bundle. For now they were installed at run time and remain on the tablet's disk. (gp59: `disk/make-system.sh
  --guest-extras` puts these in. See the section below.)
- The remaining roughly 50% with the screen off: vCPU0/1 at 15-18% each, vCPU2/3 at 7-9%. Candidates are console polling and the guest daemons.

### Settings screen, boot progress bar, HiDPI, 8 cores, clipboard daemon (2026-12-10, gp58-gp61)

Tested on the tablet with its screen off, using adb and the console. The look of the settings screen itself can only be seen with the screen on.

App settings (report docs/reports/app-settings.md, all menus in English):
- Pick and save the system, vCPU count, memory and display (Standard/Sharp). Started from the icon, it boots with the saved values. It also opens from the notification's
  "Settings" button and from the "Settings" shortcut shown by long-pressing the app icon (there is one launcher icon). When extras (`cpus`, `memory`, `boot`, `firmware`, `dir`) are given,
  the extras win, as before.
- The vCPU count and memory are in the boot disk's ADT. So there is one boot disk per profile (`boot-cN-mM.img`,
  `boot_disks` in the system manifest). `disk/make-system.sh --boot-profile CPUS:MIB:FDT` builds them. Because of GenieZone's limit,
  memory goes up to 6144 MiB.
- Tablet: confirmed that with no saved settings it boots with 4 cores and 6 GiB, that saving 4 cores and 4096 MiB boots with `hw.memsize` 4221550592, and that clearing the settings
  goes back to the defaults.
- With 8 cores the VM died 17-22 seconds after start (GenieZone `InternalError`, then crosvm `unknown gzvm exit reason`). The analysis is in
  docs/reports/gzvm-smp.md. The most likely guess is that it happens when there are more vCPUs than usable cores (4 A720 with the screen off). The 8-core boot
  disk was deleted from the tablet (rebuild it with `--boot-profile 8:MIB:FDT` if needed), and the settings offer only 4 cores.

Boot progress bar: the bar under the Apple logo was not drawn because of the kernel argument `-noprogress` in the product and `-v` in the build script.
`k27/make-avf-boot.py` drops `-noprogress` for boot disks with a display, and the build script no longer adds `-v`.
From gp58 on the bar is drawn. Also fixed: the diagnostic `ctl.sh snap` read the fourth byte as alpha and captured the boot screen as black.

HiDPI (report docs/reports/hidpi.md, patch `0008-DroidVMDisplay-hidpi-mode`):
- Choosing "Sharp (HiDPI, 2560 × 1600)" under Display in the settings makes the framebuffer 2560x1600, and DroidVMDisplay reports to IOMFB
  a `scaleFactor` of 2 and scaling limits of 1. WindowServer draws a 1280x800-sized screen with 2x pixels.
- Tablet (gp60): the menu bar, windows and Dock are the same size as in Standard, and text is smooth at 2x resolution. Standard is unchanged.
- Input coordinates, speed during motion and the battery difference need checking with the screen on. Sharp has 4x the pixels, so it uses more CPU and battery.

Mission Control: in WS2 (WindowServer composites on the GPU), window thumbnails appear correctly (gp60 snapshot).

The "App Background Activity — ddclipd" notification that appeared on every boot:
- It was not a new notification each time: nobody had dismissed the first one, so macOS showed it again at every login. After it was clicked
  once, it stopped appearing from the next boot.
- `ddclipd` changed from a per-user LaunchAgent to a root LaunchDaemon (`-s`). The daemon starts a copy (`-u UID`) in the console user's session
  (docs/reports/clipboard.md section 9).
- A copy started right at login could not send copies made on the Mac. It presumably started before the account's GUI domain existed and could not reach the pasteboard
  server. From gp61 the daemon starts the copy after the account's Dock is up, and Mac→tablet copying works without a restart.

Preparing the disk redeploy (`disk/make-system.sh`, guide docs/bring-your-own-macos.md):
- `--guest-extras` puts what used to be installed at run time (ddnetd, ddpowerd, ddclipd, the microphone driver, the camera extension) on the disk and adds it to the trust
  cache. It turns on apsd and audiomxd and writes the global defaults that turn off WebKit accelerated drawing.
- `--boot-profile` builds additional boot disks for the settings. Only a dry run was done; the actual redeploy has not happened yet.

Power with the screen off (gp60, 10 minutes after boot):
- Guest `top`: kernel_task 7.7%, launchd 1.3%, everything else under 1%. Guest user space is almost idle.
- The VM process uses 50.6% of one core (vCPU0 17.2%, vCPU1 17.9%, vCPU2 7.9%, vCPU3 6.7%).
- Wakeups: kernel_task wakes about 145 times per second, launchd under 1 time per second (its count only looked large because of what accumulated during boot).
- So the remaining cost is the guest kernel's timer wakeups, plus the cost of GenieZone putting the vCPU thread to sleep and waking it at each wakeup. This round it could not
  be reduced.

### Battery icon with the charger unplugged (2026-12-11, gp62)

When the charging cable was unplugged, the menu bar's battery icon disappeared or a plug (AC) icon appeared (report docs/reports/battery.md, last section).
- Cause: powerd decides what the Mac runs on only from the kernel's IOPMPowerSource. A battery registered from user space only goes into the list, so
  even unplugged it said `Now drawing from 'AC Power'`.
- Fix: a new kernel driver `avf/kext/AVFBattery` registers one `AVFBatterySource` (IOPMPowerSource), and `ddpowerd` writes the
  tablet battery values to it (root only, known keys only). On a boot disk without the driver it falls back to the old way.
- Tablet (gp62, unplugged, 80%): `Now drawing from 'Battery Power'`, `80%; discharging; 8:49 remaining`, and a battery icon without a plug in the menu
  bar. How it looks when the cable is plugged back in has not been seen yet.
- `boot-gui.img` and `boot-c4-m4096.img` are gp62.

Plugging the cable back in switches to the charging icon; this was also confirmed on the tablet.

### Performance measurements (2026-12-11, gp62, report docs/reports/benchmark.md)

Geekbench 7.1.0 and 7-Zip 26.06 compared results run directly on Android on the same tablet with the macOS guest (4 vCPUs, 6 GiB).
- CPU single-core 2324 vs 1780 (77%), multi-core 8086 (8 cores) vs 3405 (4 vCPUs, 42%). 7-Zip: 90% with 1 thread, 72% with 4 threads on each side.
- GPU: Android Vulkan 17785. macOS Metal did not finish. At 6 GiB the tablet ran out of memory during the ML workload and
  the app died; at 4 GiB, `m2v-submit` died with SIGSEGV inside the Mali driver in the ray tracing workload.
- Programs started from the console run at utility QoS and so only on the 2 E vCPUs. Measurements are run as a `ProcessType=Interactive` launchd job.
- Without a GPU device Geekbench dies before it can even run the CPU test, so `Geekbench 7` and `geekbench_aarch64` were added to `apps.txt`.

Remaining work:
- Tests to do with the screen on: the settings screen, input and speed with Sharp, 8 cores with the screen on, microphone, camera, tablet→Mac clipboard.
- GPU: fix the `m2v-submit` crash (ray tracing workload) and measure the macOS Metal score again.
- Weather's cube texture (f16), blur position, WebKit GPU drawing, a general fix for transparency layers: not touched this round.
- An actual disk redeploy with `make-system.sh --guest-extras`.
