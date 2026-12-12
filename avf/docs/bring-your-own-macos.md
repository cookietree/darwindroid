<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Bring your own macOS

This guide shows how to build a macOS system on your own PC from Apple's restore images (IPSW) and import it into the
DarwinDroid app on the tablet. This project does not contain, distribute or license macOS: you obtain it yourself, and the
files you build hold Apple's software (section 1). Only the builds listed in `avf/disk/supported-macos.json` work (section 3).
The build is not one click: it needs a Linux/WSL build environment, adb and a Mac (section 4.1).

---

## 1. Licence and responsibility

This is not legal advice. It states facts only.

- This project **does not contain, distribute or license macOS.** The repository and the app (APK) hold no Apple files.
  You obtain the macOS restore image (IPSW) yourself. The project does not publish download addresses and does not download
  the image for you.
- Apple's macOS software licence agreement permits installing and virtualizing macOS **only on Apple-branded hardware**.
  A Galaxy tablet is not Apple hardware. Running macOS on the tablet is therefore outside what that agreement permits, and
  **whether to do so is your own decision and your own responsibility.** This holds even when you download the IPSW and build
  the system yourself. For the exact wording, read Apple's original text (<https://www.apple.com/legal/sla/>).
- The files made by the steps below (`macos.img`, `macos.img.gz`, `boot.img`) contain Apple's software. **Do not give them
  to others or upload them.** The app keeps these files in its private storage and leaves them out of Android backups (`android:allowBackup="false"`).
- The background and the reasons are in sections 4 and 8 of [macos-versions.md](reports/macos-versions.md).

## 2. Overall flow

```
[User's PC, Linux/WSL]                                   [Tablet, DarwinDroid app]
Two IPSWs ──check-ipsw.py──▶ supported build? ─no─▶ stop
      │ yes
      ▼
make-system.sh: kernel collection → disk → settings → boot disk → pack
      │
      ▼
OUT_DIR/macos-27.2-26B8125/                              files/systems/macos-27.2-26B8125/
  manifest.json                    ──import──▶             manifest.json
  edk2-display.fd                  (folder picker or       edk2-display.fd
  boot.img                          adb push)              boot.img
  macos.img.gz                                             macos.img  (sparse)
```

## 3. Supported macOS

Only the builds listed in [supported-macos.json](../disk/supported-macos.json) work. Today there is one.

| macOS | Role | Build | What is used |
|---|---|---|---|
| 27.2 | `os` | 26B8125 | System volume, cryptex, trust cache |
| 27.2 | `kernel` | 26B123 | Kernel collection and DeviceTree of the virtual Mac (`vma2macosap`) |

- There are two roles, so you need **two IPSWs** (about 17 GB each). Whether one is enough has not been checked yet.
- A build that is not on the list is **refused**, not "warned about and continued". The kernel collection is linked against the
  kexts of one build and the display code is fitted to the shared cache of one build, so another build does not boot or shows
  nothing on the screen (section 2 of [macos-versions.md](reports/macos-versions.md)).
- Do not use "Software Update" inside the guest. The install either fails or, if it succeeds, the next boot fails. A new build
  must first be added to the list, and then the system must be built again.

You can check the IPSWs on their own first. The check reads only two small plists through the list at the end of the zip, so it finishes quickly.

```sh
python3 avf/disk/check-ipsw.py --role os     OS.ipsw        # exit code 0: supported, 2: not supported, 1: cannot read
python3 avf/disk/check-ipsw.py --role kernel KERNEL.ipsw
```

## 4. Building on a PC: `make-system.sh`

```sh
avf/disk/make-system.sh \
  --os-ipsw OS.ipsw --kernel-ipsw KERNEL.ipsw \
  --fdt vm.dtb --firmware edk2-display.fd \
  --gpu-bundle PATH/AVFSoftMetal.bundle \
  --user NAME:PASSWORD --timezone Asia/Seoul \
  OUT_DIR
```

With `--dry-run` added to the same arguments, it makes nothing and prints the commands it would run, in order (only the IPSW
check really runs). `--dry-run` also works on a Mac. The real build works only on Linux (WSL).

### 4.1 What it does not do in one step

`make-system.sh` is a wrapper that calls the existing scripts in order. It cannot do the things below for you. Today only **people
with a development environment** can get to the end.

| What you need | Why | How |
|---|---|---|
| Build environment | The kernel (xnu) and the kexts are built from source. This needs the AppleClang container in Docker, which runs only on x86-64 | `avf/wsl/bootstrap.sh` (WSL Ubuntu 24.04). The first time takes hours and tens of GB |
| VM device tree `--fdt` | The boot disk's ADT is made from this tablet's VM configuration (RAM, vCPUs, devices) | On the tablet, `vm run --dump-device-tree` (`avf/vm/run.sh xnu-fdt`). **Needs adb.** It must be the FDT of the configuration the app starts (8 vCPUs, the same as the host) |
| Firmware `--firmware` | `edk2-display.fd`, built from patched edk2 | `avf/firmware/build.sh`. Written for a Mac with Homebrew LLVM |
| Guest programs | Display (Metal plug-in), sound, network, clipboard, battery | Each `avf/*/build*.sh` (same toolchain). Without `--gpu-bundle` there is no Metal device and **the desktop does not come up** (console only) |
| `sudo` | `losetup`, `mount`, `insmod apfs.ko` while making the APFS disk | sudo rights for the build user |

The firmware, the kernel built from source, our kexts, the guest programs and the per-model FDTs contain no Apple material. If
the project built these ahead of time and distributed them, your part would shrink to "unpack the IPSW, make the disk, link, pack".
They are not packaged that way yet (the plan in section 5 of [macos-versions.md](reports/macos-versions.md)).

### 4.2 Phases

| Phase | Calls | Result |
|---|---|---|
| check | `check-ipsw.py --role os`, `--role kernel` | An unsupported IPSW stops here (exit code 2), before anything is made |
| build | `avf/k27/build.sh all` | Patches, boot loader, the inputs taken from the IPSW, kernel, kexts, kernel collection. If already done, `--skip-build` |
| apfs | `avf/disk/build-apfs-ko.sh` | `apfs.ko` for the running Linux kernel (only when missing) |
| disk | `avf/disk/make-avf-disk.py` | `OUT_DIR/work/disk/macos.img` (48 GiB sparse, about 21 GB actual), `disk.json` |
| stage | `avf/disk/stage-avf-disk.py`, and the commands given with `--stage` | Puts the Setup Assistant skip, time zone, account, Metal plug-in and so on into the Data volume |
| boot | `avf/k27/make-avf-boot.py` | `OUT_DIR/work/boot/boot.img`. Tied to this disk's System volume UUID and to this FDT |
| pack | `gzip`, `system-manifest.py write`, `check` | `OUT_DIR/ID/`: the folder the app imports |

Guest programs such as sound or network have their own stagers. A command given with `--stage` runs with the disk image path
appended, and a binaries folder given with `--trust` goes into the boot disk's trust cache.

```sh
  --stage "python3 avf/audio/stage-guest.py OUT/guest" --trust OUT/guest
```

`--guest-extras` alone puts in the configuration that was tested together on the tablet. Run each `build-guest.sh` and
`avf/gpu/remote/metal/build-metal.sh` first.
- Guest programs: network (`avf/net/guest`), battery (`avf/power`), clipboard (`avf/clip`), sound (`avf/audio`), camera (`avf/camera`).
  Each is staged from `$WS/out/avf-*/guest` and put into the trust cache.
- The tablet's GPU: `AVFRemoteMetal.bundle` and `avf-metal-probe` from `$WS/out/avf-gpu/metal`. Without them the desktop is drawn
  by the CPU (`AVFSoftMetal`, the bundle given with `--gpu-bundle`) and apps get no Metal device.
- Settings: turns on apsd and audiomxd (needed for Music, TV and web sound). Makes WebKit draw on the CPU. WebKit in the guest has
  no Metal device, so with accelerated drawing on, transparent images came out wrong and Safari drew at half speed.

`--boot-profile CPUS:MIB:FDT` makes one more boot disk, `boot-cCPUS-mMIB.img`, for another CPU count and memory size. FDT is the
`vm run --dump-device-tree` of a VM started with that configuration. The app's settings show only combinations that have a boot disk. The main boot disk
(`--fdt`) counts as the app's default, 4 cores and 6144 MiB. Memory goes up to 6144 MiB. With 8 cores GenieZone stopped the VM on
the tablet (2026-12-10, `avf/docs/reports/app-settings.md`), so add 8 cores only after testing them.

```sh
  --guest-extras --boot-profile 4:4096:vm-c4-m4096.dtb
```

### 4.3 Open points

- Where the `inputs` phase of `build.sh all` finds the IPSW files (local files in a set folder, or a download) is decided by the
  profile of upstream macOS-DroidVM (`configs/macos-*.json`). `make-system.sh` uses the files given with `--os-ipsw` and `--kernel-ipsw`
  only for the **check** and does not pass them to that phase. How to make that phase use the files you downloaded still has to be
  written here, after checking the upstream tools.
- The default stage arguments are only `--setup-done` and the ones you give. `--guest-extras` adds the settings of the tested
  configuration. Other settings (launchd jobs to turn on or off, defaults and so on) are given with `--stage-arg`.

### 4.4 The output folder and `manifest.json`

```
OUT_DIR/macos-27.2-26B8125/
  manifest.json      version, builds, verdict, size and SHA-256 of the three files, creation date
  edk2-display.fd    firmware
  boot.img           boot disk
  macos.img.gz       system disk (gzip). With --no-pack, the sparse macos.img
```

```json
{
 "schema": 1,
 "id": "macos-27.2-26B8125",
 "name": "macOS 27.2",
 "product_version": "27.2",
 "builds": {"os": "26B8125", "kernel": "26B123"},
 "verdict": {"status": "supported", "entry": "27.2", "tool": "check-ipsw.py", "checked": "2026-12-10T03:00:00Z"},
 "created": "2026-12-10T03:00:00Z",
 "files": {
  "firmware": {"name": "edk2-display.fd", "bytes": 0, "sha256": "…"},
  "boot": {"name": "boot.img", "bytes": 0, "sha256": "…"},
  "disk": {"name": "macos.img", "bytes": 0, "allocated": 0, "sha256": "…", "packed": "macos.img.gz", "packed_bytes": 0}
 }
}
```

- `bytes` and `sha256` refer to the file the VM opens (the unpacked one). `allocated` is the space the disk actually took on the
  PC that built it, and the app checks that this much free space is available.
- Before moving the folder, you can run the app's checks on the PC: `python3 avf/disk/system-manifest.py check OUT_DIR/ID`
  (`make-system.sh` runs them once at the end).

## 5. Importing to the tablet

The app's on-screen text is English. In the settings (long-press the app icon and choose **Settings**, tap **Settings** in the top bar, or
tap the **Settings** action on the VM notification), tap **Import a system…** to get the system list. With no system installed, this screen comes first when the app opens.

### 5.1 Importing from a folder (Storage Access Framework)

1. Copy the whole output folder (`macos-27.2-26B8125`) to the tablet's storage (for example Download) or to a USB drive (exFAT).
2. In the app, tap **Import from a folder** and choose that folder. It must be the folder that directly contains `manifest.json`.
3. The app checks, then copies and shows the progress. When it is done, the system appears in the list. The app does not delete the source folder; delete it yourself.

### 5.2 Pushing with adb

```sh
adb push OUT_DIR/macos-27.2-26B8125 /sdcard/Android/data/dev.darwindroid.app/files/import/
```

Then tap **Import what adb pushed** in the app. When the import is done, the app deletes the copy in this folder (it would take the
same space a second time). The app also finds a system pushed to `/data/local/tmp/darwindroid-import/ID/` (the app cannot delete that one; delete it yourself).

### 5.3 What the app checks

| When | Check | On failure |
|---|---|---|
| Before copying | The format of `manifest.json`. File names must be plain names, not paths | Refused |
| Before copying | Version and builds against the `supported-macos.json` inside the app. The app does not trust the manifest's own "supported" and checks again | **Refused** (a build not on the supported list) |
| Before copying | Whether a system with the same id exists already, whether the three files exist, whether their sizes match, free space (the disk's `allocated` + 512 MiB) | Refused |
| After copying | Size and SHA-256 of each file | The copy is deleted and the import refused |

Only when every check passes is the system moved to `files/systems/ID/`, in one step. If the import stops or is cancelled midway, the partial copy is deleted.

### 5.4 Sparse files

`macos.img` is a 48 GiB file, but it holds about 21 GB of data and the rest is holes. Holes are easily lost on the way to
the tablet.

- `adb push`, MTP, exFAT/FAT drives and Android's document streams do not keep holes. Moved as it is, the file takes the full
  48 GiB.
- So the disk travels as `macos.img.gz`. Zero-filled areas take almost no space in gzip.
- While unpacking (or while reading an uncompressed `macos.img`), the app **skips every 64 KiB block on a 64 KiB boundary that is all zeros.**
  The file system leaves those places as holes. At the end the app sets the file length. This is the same method as the on-device tool
  [sparse-write.c](../disk/sparse-write.c), and it works even when the source does not report its holes.
- The SHA-256 covers the whole content, zeros included, so the skipped parts are verified too.
- Space needed during the import: the transferred folder (the size of `macos.img.gz`) + the disk's actual size (about 21 GB). The app deletes
  the `adb push` folder when it is done.

An import takes from a few minutes to tens of minutes. **Keep the screen on and the app in front.** In the background Android may pause the app;
the import continues when you open it again. If the app is closed, the import has to start over.

## 6. Booting and choosing a system

| Situation | What the app does |
|---|---|
| One system installed | Boots it directly |
| Two or more | You choose from the list |
| None | The list screen explains how to import |
| The development folder (`/data/local/tmp/darwindroid`) has a `macos.img` | It counts as one more candidate. With no system installed, the app boots straight from that folder, as before |

- **Remove** in the list deletes that system's disk with it. The accounts and files inside that macOS are gone too.
- `boot.img` and `macos.img` are always a pair. The boot disk's ADT holds the System volume UUID of its disk, so with a mixed pair the
  root is not found. That is why each system keeps both in one folder.
- The boot disk is tied to the tablet model and the VM configuration the FDT was dumped from. A system made on another model may not boot.
- The CPU core count and the memory size are in the boot disk too. To use another combination, make one more boot disk with that
  combination's FDT, put it in the same folder under the name `boot-c{CPUS}-m{MIB}.img` (for example `boot-c8-m6144.img`), and
  add `--boot-disk boot-c8-m6144.img` to `system-manifest.py write`. It then goes into `boot_disks` in `manifest.json`,
  is copied along on import, and can be chosen under **Virtual machine** in the settings. Memory goes up to 6144 MiB.
- A system booted once from the list starts without asking from then on. To change it, choose another under **macOS** in the settings.

Intent extras for developers (the existing ones are unchanged):

| extra | Meaning |
|---|---|
| Any of `dir`, `firmware`, `boot` | Works as before, without the library (`dir` defaults to `/data/local/tmp/darwindroid`) |
| `system=ID` | Boots that system from the library |
| `system=dev` | Boots from the development folder (skips the list even when systems are installed) |
| `library=1` | Opens the list screen |
