<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# OS library: the app and host implementation of "bring your own macOS" (2026-12-10)

> This document is a copy of the project's working notes, cleaned up for publication.

Method: the code was written on this Mac, and only the build and unit tests were run. **The tablet, adb and WSL were not used.** So the Android
side (list screen, folder picker, actual import, booting a library system) and an actual build with `make-system.sh` were **not
tested.** Section 4 covers what was and was not tested; section 5 is the tablet test procedure.

## 1. Conclusions first

| Item | Status |
|---|---|
| App: one folder per system (`files/systems/ID/`), choosing from a list, import, delete | Implemented. The APK builds. Not yet tested on the tablet |
| Existing development path (`/data/local/tmp/darwindroid` + extra) | Unchanged. If any of `dir`, `firmware`, `boot` is present, the library code changes nothing |
| Import: folder picker (SAF) + `adb push` folder, progress, cancel | Implemented. The copy, verification and sparse logic was tested on the Mac (33 checks pass). The SAF part can only be tested on the tablet |
| Refusing unsupported builds | Implemented and tested (both the app-side Java and the host-side Python) |
| `avf/disk/make-system.sh` | Implemented. Passes `bash -n` and `--dry-run`. The actual build is not yet tested in WSL |
| User guide `avf/docs/bring-your-own-macos.md` | Written (including the licensing position) |

To decide or confirm (details in section 6):

1. **It is not known where `build.sh inputs` looks for the IPSW.** The upstream checkout is not on this Mac. `make-system.sh` uses the IPSW the user
   gives only for checks and does not pass it to that phase. Until this is resolved, "built from files the user obtained" does not hold
   end to end.
2. **The development folder counts as one candidate.** After one system has been imported, opening the app without extras shows the list instead of booting right away
   (imported + development folder = two). If that is not wanted, use `--es system dev` or the existing extras.
3. `android:allowBackup="false"` was added to the manifest (so that macOS disks do not go out in backups).

## 2. Design

### 2.1 Storage layout

```
/data/user/0/dev.darwindroid.app/files/systems/
  macos-27.2-26B8125/
    manifest.json      version, build, verdict, size and SHA-256 of the three files, creation date, import date
    edk2-display.fd    firmware (the manifest sets the name)
    boot.img           boot disk (the manifest sets the name)
    macos.img          system disk, sparse (fixed name: VmRunner opens this name)
  .incoming-ID/        unfinished import. When it finishes, one rename makes it ID/; otherwise it is deleted
```

- **App-internal storage** was chosen. It sits directly on `/data`, not on shared storage (`/sdcard`, FUSE), which is better for VM disks, and other
  apps cannot read it. `VmRunner` takes only a folder and file names, so **`VmRunner.java` was not changed.**
- The boot disk and the system disk are always a pair (the ADT contains the System volume UUID). So they are handled only as a whole folder.

### 2.2 Which system boots

`OsLibraryActivity.decide()` decides this in one place.

| Intent | Result |
|---|---|
| `linux`, or any of `dir`/`firmware`/`boot` present | As before (library ignored) |
| `system=dev` | Development folder |
| `system=ID` | That system. If it is missing or its files are broken, the list screen |
| `library=1` | List screen |
| No extras, 0 installed systems, the development folder's `macos.img` can be opened | Boots the development folder as before |
| No extras, 0 installed, no development folder either | List screen (import instructions) |
| No extras, exactly one candidate (installed systems + development folder) | Boots that one |
| No extras, two or more candidates | List screen |

Whether the development folder exists is decided by actually opening `macos.img`, not by `File.exists()`. A shell-owned file can be readable
while stat on it is blocked.

### 2.3 What was added to `MainActivity` (two places)

1. In `onCreate`, one line right before `VmService.start`: `if (OsLibraryActivity.attach(this, bar, linux)) return;`
   - Adds an `OS` button to the bar.
   - If the list must be shown, it opens `OsLibraryActivity` and finishes this activity. In that case neither the VM nor any other service starts.
2. In `startVm`, right after the extras are read: if a library system was chosen, `dir`, `firmware`, `boot` and the name in the status line are replaced with that
   system's values.

Touching a system in the list relaunches `MainActivity` as a new task with the `system=ID` extra (`CLEAR_TASK`). If a VM has already been started in this
process, the app asks first, because that VM shuts down when the existing `MainActivity` finishes.

### 2.4 Import

`OsLibrary.importFrom(Source, …)` does all of it. A `Source` is "read the files of one folder by name".

- `OsLibrary.Folder`: a folder in the tablet's file system (adb push). It looks in
  `/sdcard/Android/data/dev.darwindroid.app/files/import/NAME/` and `/data/local/tmp/darwindroid-import/NAME/`.
- `TreeSource`: a folder the user picked with `ACTION_OPEN_DOCUMENT_TREE`. It gets the listing with `DocumentsContract` and reads through `ContentResolver`
  streams. No storage permission is needed.

Order: read the manifest → format check → **match against supported builds** → duplicate id, file presence and sizes, free space → copy the three files
to `.incoming-ID/` while computing SHA-256 → compare hashes → save the manifest → rename. If any step fails or the user cancels, the copied files are
deleted. The copy runs on a thread of the process, not in the activity, and the screen reads the progress every 0.5 seconds.

**Sparse handling**: the disk is taken as `macos.img.gz`, because none of adb, MTP, exFAT or document streams preserve holes.
While decompressing, the app skips writing any block on a 64 KiB boundary that is all zeros, and sets the length at the end
(`OsLibrary.copySparse`, the same method as `sparse-write.c`). An uncompressed `macos.img` is taken the same way. Asking the source for its holes
(`SEEK_HOLE`) was not used, because streams and gzip have no such thing, so a zero check is needed anyway. The hash is
computed over the whole content, zeros included.

**Refusing unsupported builds**: `OsManifest.refusals()` compares the manifest's version and per-role builds with the `supported-macos.json` bundled in the APK.
The verdict written in the manifest (`verdict`) is not trusted (but if it is not "supported", that alone is a refusal). Entries whose status in the list is
`testing` are also refused by the app. There is no option to force an import.

### 2.5 Host

- `avf/disk/make-system.sh`: check → build → apfs → disk → stage → boot → pack. It calls the existing scripts unchanged.
  `--dry-run` only prints the commands.
- `avf/disk/system-manifest.py`: `write` (writes the manifest) and `check` (the same checks as the app, on a PC). It uses only the standard library.
- The script header and section 4.1 of the guide list "the parts that do not work in one go": the build environment (Docker, x86-64), the FDT dumped on the tablet
  with adb, the firmware built on a Mac, and building the guest programs.

## 3. Files made

| File | Content |
|---|---|
| `avf/app/src/dev/darwindroid/app/Json.java` (new) | Small JSON reader and writer. `org.json` was not used so that the two classes below can be tested on the Mac's JVM |
| `avf/app/src/dev/darwindroid/app/OsManifest.java` (new) | Manifest format check, matching against supported builds |
| `avf/app/src/dev/darwindroid/app/OsLibrary.java` (new) | List, lookup, delete, import, sparse copy |
| `avf/app/src/dev/darwindroid/app/OsLibraryActivity.java` (new) | List screen, SAF, adb folder, progress, `attach`/`chosen` for `MainActivity` |
| `avf/app/src/dev/darwindroid/app/MainActivity.java` | Two places (section 2.3) |
| `avf/app/AndroidManifest.xml` | `OsLibraryActivity`, `android:allowBackup="false"` |
| `avf/app/build.sh` | Copies `supported-macos.json` into `assets/` (always `-A`) |
| `avf/app/test/OsLibraryTest.java`, `avf/app/test/run.sh` (new) | Tests that run on the Mac |
| `avf/app/README.md` | A short section added at the end |
| `avf/disk/make-system.sh`, `avf/disk/system-manifest.py` (new) | Host tools |
| `avf/docs/bring-your-own-macos.md` (new) | User guide |

The UI text is English (kept in the code; the app's only resources are its launcher icon).

## 4. Tests

### 4.1 Done on this Mac

```sh
bash avf/app/build.sh            # success: avf/out/darwindroid.apk, confirmed to contain assets/supported-macos.json
bash -n avf/disk/make-system.sh  # pass
bash avf/app/test/run.sh         # pass
```

What `run.sh` does:

1. `check-ipsw.py` on a made-up IPSW (a zip holding only two small plists; version, build and component names are those in `supported-macos.json`): the supported
   pair passes, a different build (27.3) gives exit code 2.
2. `make-system.sh --dry-run`: for a supported pair, the commands of every phase are printed and no output folder is created. For a different build, exit code 2 before the build
   phase.
3. `system-manifest.py write` and `check`. Given a kernel-only image in the os role, it writes nothing.
4. `OsLibraryTest` (Java, 33 checks): JSON, manifest refusal (ids and file names containing paths, schema), verdict (different os build, different kernel
   build, unknown version, manifest verdict not supported, `testing`, missing role), import from gzip, size and SHA-256, **sparse
   (an 8196 KiB file gets only 256 KiB allocated, APFS)**, refusal of a duplicate id, refusal of an unsupported build, corrupt gzip (not installed, no
   leftovers), missing disk, disk of the wrong size, import from an uncompressed disk, cancel, marking of a broken system, delete.

### 4.2 Not tested

| What | Why | Risk |
|---|---|---|
| List screen, buttons, text, progress | Needs the tablet | The layout may look awkward (a screen built only in code) |
| SAF folder picking and stream reading | Needs the tablet | Some providers may have no size column (in that case the size pre-check is skipped) |
| Whether `adb push` into `/sdcard/Android/data/dev.darwindroid.app/files/import/` works, and whether the app can delete those files | Needs adb | If not, use `/data/local/tmp/darwindroid-import/` (there the app cannot delete the source) |
| Import time at real size (48 GiB, gzip) and sparse files on f2fs | Needs the tablet | Same logic, but the speed is unknown. The screen must stay on (the import may stop if the app goes to the background; no foreground service was made for imports) |
| Actually booting a library system | Needs the tablet | crosvm opening files in app-internal storage is expected to work, since it is the same uid as for `console.txt` etc. today, but this is unconfirmed |
| Shutting down the VM and starting another system in the same process | Needs the tablet | There is no record that the existing code tested this path either. If there is a problem, closing the app fully and reopening it is safe |
| Actual build with `make-system.sh` | Needs WSL | The argument combinations were taken from the README and the description of each script. It must be confirmed that `--cpu-regs all --display` matches the combination in use today |

## 5. Tablet test procedure

APK: `avf/out/darwindroid.apk` after `bash avf/app/build.sh`. (If an APK with the GPU libraries is needed, build with `GPU_LIBS` as
usual.)

### 5.1 Is the existing path unchanged (first of all)

```sh
adb install -r avf/out/darwindroid.apk
adb shell am force-stop dev.darwindroid.app
adb shell am start -n dev.darwindroid.app/.MainActivity --es boot boot-gui.img      # the usual extras, unchanged
```

Expected: boots as before. The only difference is one more `OS` button on the bar. Then without extras:

```sh
adb shell am force-stop dev.darwindroid.app
adb shell am start -n dev.darwindroid.app/.MainActivity
```

Expected: no system is installed yet, so it boots `boot-gui.img` from `/data/local/tmp/darwindroid` as before. **If the list screen appears here**,
the app could not open `/data/local/tmp/darwindroid/macos.img` for reading (check with `adb logcat -s DarwinDroid`).

### 5.2 Import screen and refusal (fake system, 2 MB)

Only the screen and the checks are tested here, with a made-up system that cannot boot.

```sh
KEEP=/tmp/fake-system bash avf/app/test/run.sh
adb shell am force-stop dev.darwindroid.app
adb shell am start -n dev.darwindroid.app/.MainActivity --es library 1      # list screen
adb push /tmp/fake-system /sdcard/Android/data/dev.darwindroid.app/files/import/
# if the line above gives a permission error: adb shell mkdir -p /data/local/tmp/darwindroid-import && adb push /tmp/fake-system /data/local/tmp/darwindroid-import/
```

1. On the screen, **Import what adb pushed** → "Imported: macos-27.2-26B8125". A row appears in the list.
2. Check:
   ```sh
   adb shell run-as dev.darwindroid.app ls -ls files/systems/macos-27.2-26B8125
   adb shell run-as dev.darwindroid.app cat files/systems/macos-27.2-26B8125/manifest.json
   ```
   `macos.img` must have length 8392704 and far fewer allocated blocks than that (sparse). `/sdcard/…/import/fake-system` should have been
   deleted.
3. Push the same folder again and import again → refused with "installed already".
4. Refusal test: on the PC, change `"26B8125"` to `"26B9999"` and `"id"` to `"bad"` in `manifest.json`, push → import → refused with "os is build
   26B9999; the app's list names 26B8125 …", and `bad` must not be in the list.
5. SAF: put `/tmp/fake-system` on the tablet with `adb push /tmp/fake-system /sdcard/Download/` (with the id changed to `fake2`), **Import from a
   folder** → pick Download/fake-system → imported.
6. **Remove** the fake systems from the list (confirmation dialog) → the rows disappear and `files/systems/` must be empty.

### 5.3 Real system (package the current images in WSL as they are)

A system folder can be made from the files in use now, without a new build. In WSL:

```sh
python3 avf/disk/check-ipsw.py --json --role os     OS_26B8125.ipsw     > verdict-os.json
python3 avf/disk/check-ipsw.py --json --role kernel KERNEL_26B123.ipsw  > verdict-kernel.json
mkdir sys && cp edk2-display.fd sys/ && cp boot-gui.img sys/boot.img
gzip -1 -c macos.img > sys/macos.img.gz                 # the same macos.img the tablet uses now, taken while the VM is off
python3 avf/disk/system-manifest.py write --os-verdict verdict-os.json --kernel-verdict verdict-kernel.json \
  --firmware edk2-display.fd --boot boot.img --disk macos.img --packed macos.img.gz sys
python3 avf/disk/system-manifest.py check sys
```

(If no IPSW is at hand, `check-ipsw.py` also accepts an extracted `BuildManifest.plist` or a folder with the unpacked IPSW.) This also
covers "verify the list with a real BuildManifest" in section 10.1 of [macos-versions.md](macos-versions.md). If `check-ipsw.py` refuses the real image
here, the component names in `supported-macos.json` are wrong.

To the tablet:

```sh
adb push sys /sdcard/Android/data/dev.darwindroid.app/files/import/      # free space: gzip size + about 21 GB
adb shell am start -n dev.darwindroid.app/.MainActivity --es library 1   # → Import what adb pushed, check the progress
adb shell run-as dev.darwindroid.app ls -ls files/systems/macos-27.2-26B8125      # is the allocated size of macos.img ≈ 21 GB?
adb shell am force-stop dev.darwindroid.app
adb shell am start -n dev.darwindroid.app/.MainActivity --es system macos-27.2-26B8125     # boot the library system
```

Expected: a normal boot, with "macOS 27.2" at the start of the status line. After that, starting without extras gives two candidates (imported + development folder),
so the list appears, and the one touched must boot. Fill in the numbers in the documents with the time taken and the allocated size from `ls -ls`.

## 6. Open points

| # | Content | Effect |
|---|---|---|
| 1 | Where `k27/build.sh inputs` (upstream `product.py inputs`) gets the IPSW. If it accepts a local path, `make-system.sh` must be changed to pass `--os-ipsw`/`--kernel-ipsw` to it | Without this, the user's IPSW is used only for checks |
| 2 | How the user gets the FDT. Today: `vm run --dump-device-tree` over adb. Keeping per-model FDTs in the repository (not Apple material) removes this step. Whether the app can dump it itself is Q5 in [macos-versions.md](macos-versions.md) | Ordinary users cannot do this step today |
| 3 | An import that replaces only the boot disk (updating only the kernel or the trust cache, keeping the disk and user data) was not made. Today the same id is refused, and removing a system removes its disk too | For repeated deployment during development, the development folder is still easier |
| 4 | The import may stop if the app goes to the background. No foreground service like `VmService` is attached | The app only tells the user to keep the screen on |
| 5 | The app does not know exactly whether a system is the one a running VM uses. For "the system booted in this process", removal is blocked and the user is told to reopen the app | A choice made to avoid touching `MainActivity` further |
| 6 | The layout that puts user data on a separate disk (section 7.2 of [macos-versions.md](macos-versions.md)) is outside this scope | Removing a system also removes the data inside it |
