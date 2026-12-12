<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# App settings screen: macOS choice, CPU cores, memory (2026-12-10)

> This document is a copy of the project's working notes, edited for publication.

How this was done: the code was written on a Mac, and only the APK build and unit tests were run. **The tablet, adb and WSL were not used.** So the
real look of the screen, the notification button, the app icon's shortcut and the shutdown command were **not tested.** Section 4 lists what was
and was not tested; section 5 is the tablet test procedure.

## 1. Conclusions first

| Item | Status |
|---|---|
| `SettingsActivity` (English): macOS / Virtual machine / About | Implemented. The APK builds. Not yet tested on the tablet |
| CPU cores and memory: only combinations that have a boot disk can be chosen | Implemented. The selection logic (`BootDisks.java`) tested on a Mac |
| Nothing above 6144 MiB is shown | Implemented, tested |
| Opening the settings while macOS runs: "Settings" on the notification, the "Settings" shortcut from a long press on the app icon | Implemented. Not yet tested on the tablet |
| "Shut down macOS" (after confirmation, `shutdown -h now` + CR to the serial console) | Implemented. Not yet tested on the tablet |
| Extras if given, else the saved settings, else the existing defaults | Implemented (4 lines in `MainActivity.startVm`). Not yet tested on the tablet |
| On-screen text in English | All Korean removed from `OsLibraryActivity`. The 7 buttons of the `MainActivity` top bar and the share sheet title also changed to English |
| `bash avf/app/build.sh` | Succeeds |
| `bash avf/app/test/run.sh` | Passes (Java checks: 33 → 64) |

Points to note:

1. **Extra precedence is "if any is given, everything as before".** If any of `cpus`, `memory`, `boot`, `firmware`, `dir` is given,
   the saved settings are not used at all (section 2.3). Cores, memory and boot disk belong together; mixing only some of them makes the VM stop.
   A start with only `--es system ID` or `--es system dev` uses the saved settings.
2. **The system booted from the list is remembered.** Opened without extras afterwards, the app skips the list and starts that system. It is
   changed in the macOS section of the settings.
3. **The list screen no longer stops a running VM.** Before, "Restart" stopped the VM at once through `CLEAR_TASK`. Now, while
   a VM runs, the screen only says to shut it down first.
4. **One process does not start a VM twice.** After macOS shuts down, the settings screen shows a "Quit DarwinDroid" button, and the app has to be
   opened again to start with the new settings. This follows a comment saying that `RemoteGpu` stays tied to the first VM until the process
   ends. Once a restart in the same process is confirmed to be safe, this can become "Start macOS".
5. Without any `boot-c{CPUS}-m{MIB}.img` yet, the settings show one choice only (4 cores, 6 GB). That is expected.
6. Whether the VM really ends after `shutdown -h now` (whether `VmRunner.isRunning()` becomes false) is unknown. If the guest only halts and
   the VM stays, the settings screen keeps showing "macOS is running.".

## 2. Design

### 2.1 Boot disks = the core and memory choices (`BootDisks.java`)

A profile is "a boot disk file + the core count and memory that disk was made for". A system's profiles are gathered in the order below;
when a combination appears twice, the first one stays.

1. The system's own boot disk: `files.boot` of `manifest.json` for a library system, `boot-gui.img` for the development folder.
   If `boot_disks` lists the same file or the name has the form `boot-cN-mM.img`, those values apply; otherwise it counts as 4 cores, 6144 MiB.
2. The entries of `boot_disks` in `manifest.json` whose file exists.
3. The `boot-c{CPUS}-m{MIB}.img` files in the folder.

- Anything above 6144 MiB or above 16 cores is left out.
- The development folder (`/data/local/tmp/darwindroid`) belongs to the shell, so the app may not be able to list it. Then it tries each possible name (1 to 16 cores,
  1024 to 6144 MiB in steps of 512, 176 names) in turn.
- If no boot disk matches the saved combination (after a change of system), the app takes the largest one with the same core count at or below the saved memory;
  failing that, the smallest one with that core count; failing that, the system's own boot disk. The VM always starts with **the chosen disk's** core count and
  memory, so in every case the disk and the VM agree.

The new entry in `manifest.json` (optional; old manifests without it work as before):

```json
"boot_disks": [{"cpus": 8, "memory_mib": 6144, "file": "boot-c8-m6144.img", "bytes": 123, "sha256": "…"}]
```

`bytes` and `sha256` are optional; when present, they are checked on import. On the host,
`system-manifest.py write … --boot-disk boot-c8-m6144.img --boot-disk boot-c4-m4096.img` writes them. The import copies the listed
boot disks along, and refuses the import if a listed disk is missing from the folder.

### 2.2 Screen (`SettingsActivity.java`)

- At the top: "Changes apply the next time macOS starts." and a status line.
  - While the VM runs: "Back to macOS", "Shut down macOS"
  - When this process has never started a VM: "Start macOS"
  - When the VM was started and has ended: "Quit DarwinDroid" (ends the process only when neither a VM nor an import is running)
- **macOS**: one row per installed system (version, build, disk size, space actually taken on the tablet) with "Remove". The development folder
  gets a row too. Tapping a row makes that system start next. "Import a system…" opens the existing `OsLibraryActivity`.
- **Virtual machine**: "CPU cores" and "Memory" are one row of radio buttons each. A memory size with no boot disk for the chosen core count
  is grey and cannot be tapped. Below the cores row are a hint ("With the screen off, Android keeps background apps on 4 cores, so
  8 cores is faster only while the app is on the screen.") and the file name of the chosen boot disk.
- **About**: "DarwinDroid 0.1 (1)".

The settings open in their own task (`taskAffinity="dev.darwindroid.app.settings"`, `singleTask`). They do not cover the macOS screen, they show
separately in Recents, and the VM keeps running thanks to `VmService`.

### 2.3 Extras / saved settings / defaults

Storage: `shared_prefs/settings.xml`, keys `system` (a system ID or `dev`), `cpus`, `memory_mib`.

| How it starts | System | Cores, memory, boot disk |
|---|---|---|
| Any of `cpus`, `memory`, `boot`, `firmware`, `dir` | As before | **Exactly as before.** The saved settings are not read; missing values take the existing defaults (4, 6144, `boot-gui.img`) |
| `linux` | As before | As before |
| Only `--es system ID` or `--es system dev` | The extra's system | Saved settings |
| No extras, saved settings present | The saved system (when it can boot) | The boot disk of the saved combination |
| No extras, no saved settings | The old rule (the only candidate if there is one, else the list) | The 4-core 6144 MiB profile = the system's own boot disk. If the app can open no boot disk, the existing defaults |

Changes in `MainActivity.java`:

- `startVm`: one call to `SettingsActivity.forStart(this, os)`, applied to `boot`, the `memory` default and the `cpus` default (4 lines).
- Two static methods, `vmRunning()` and `consoleSend()` (used by the settings screen).
- Top bar button labels in English: Console, Keyboard, Keys: macOS / Keys: console, Mouse, Files, Stop. The `OS` button became `Settings`
  and opens the settings screen.

### 2.4 Other changed files

- `VmService.java`: a "Settings" action on the notification; tapping the notification returns to the macOS screen.
- `AndroidManifest.xml`: `SettingsActivity` (exported, but with no intent filter and no launcher entry; its own task). The app has a single launcher icon; the settings open from the app icon's dynamic shortcut (`MainActivity.publishShortcuts`).
- `OsLibraryActivity.java`: English only; `decide()` looks at the saved system; saves the booted system; does not stop a running VM.
- `OsManifest.java`, `OsLibrary.java`: reading and checking `boot_disks`; copying the listed disks along on import.
- `TabletFiles.java`, `GuestPointer.java`: the Korean button names inside messages and the share sheet title in English.
- `avf/disk/system-manifest.py`: `--boot-disk`, checking `boot_disks`.
- `avf/app/README.md`, `avf/docs/bring-your-own-macos.md`: descriptions of the settings screen and boot disks, button names.

## 3. Korean left in the sources

The only Korean left in the sources was three document section titles inside comments (two in `MainActivity.java`, one in `RemoteGpu.java`);
none of it showed on screen.

## 4. Tests

Done (on a Mac):

- `bash avf/app/build.sh`: succeeds. The APK's manifest contains `SettingsActivity` (`aapt2 dump`). (A second LAUNCHER entry for the settings, present at first, was removed later: the app has one launcher icon.)
- `bash avf/app/test/run.sh`: passes. New among the 64 Java checks:
  - Name parsing (`boot-c8-m6144.img` matches; `boot-gui.img`, `boot-c0-…`, `….bak` and the like do not)
  - Gathering profiles: the system's own disk takes 4/6144, above 6144 MiB and above 16 cores left out, a folder that cannot be listed, the manifest's list
  - Choosing: an exact match, the fallback for a missing combination, null when there is no profile
  - Reading `boot_disks` and refusing (`macos.img`, `../boot.img`, `cpus` 0, a name equal to the firmware's)
  - Import: the listed boot disks are copied along; a missing one or a SHA-256 mismatch is refused and leaves nothing behind
  - `system-manifest.py`: writes with `--boot-disk` and passes check; exit 2 when a listed disk is missing

Not done (needs the tablet):

- The real look of the settings screen, how the radio buttons work, the layout in landscape
- The "Settings" action on the notification and the "Settings" shortcut on the app icon
- A real boot with saved settings (including an 8-core boot disk)
- Whether "Shut down macOS" shuts the guest down, then "Quit DarwinDroid" and reopening
- Whether the app can list the development folder (if not, it takes the path that tries each name)

## 5. Tablet test procedure

```sh
adb install -r avf/out/darwindroid.apk

# 1. Open the settings screen without macOS. Check that it is English and that the three sections show
adb shell am start -n dev.darwindroid.app/.SettingsActivity
adb exec-out screencap -p > settings.png

# 2. Make choices: put boot disks in the development folder, named by the rule
adb push boot-c8-m6144.img /data/local/tmp/darwindroid/
adb push boot-c4-m4096.img /data/local/tmp/darwindroid/
adb shell am start -n dev.darwindroid.app/.SettingsActivity      # reopened: CPU cores 4/8, Memory 4 GB/6 GB

# 3. Choose on the screen, then read the saved values
adb shell run-as dev.darwindroid.app cat shared_prefs/settings.xml
#    <string name="system">dev</string>  <int name="cpus" value="8" />  <int name="memory_mib" value="6144" />

# 4. To set the values without the screen (while the app is stopped): write the file directly
adb shell am force-stop dev.darwindroid.app
adb shell "run-as dev.darwindroid.app sh -c 'mkdir -p shared_prefs && cat > shared_prefs/settings.xml'" <<'XML'
<?xml version='1.0' encoding='utf-8' standalone='yes' ?>
<map>
    <string name="system">dev</string>
    <int name="cpus" value="8" />
    <int name="memory_mib" value="6144" />
</map>
XML

# 5. Start without extras: the saved settings apply. Check 8 vCPUs and boot-c8-m6144.img in the log's status line and the crosvm arguments
adb shell am start -n dev.darwindroid.app/.MainActivity
adb logcat -d -s DarwinDroid | tail -40

# 6. Extras win: even with 8 saved, it must start with 4 cores and boot-gui.img
adb shell am force-stop dev.darwindroid.app
adb shell am start -n dev.darwindroid.app/.MainActivity --es cpus 4 --es boot boot-gui.img --es firmware edk2-display-tlbis.fd --ei memory 6144

# 7. Open the settings while macOS runs (the same screen as the app icon's Settings shortcut). "macOS is running." and "Shut down macOS" must show
adb shell am start -n dev.darwindroid.app/.SettingsActivity
#    The notification's Settings button: pull down the notification shade and check
adb shell cmd statusbar expand-notifications

# 8. Delete the settings, back to the initial state
adb shell am force-stop dev.darwindroid.app
adb shell run-as dev.darwindroid.app rm -f shared_prefs/settings.xml
```

With a VM running, `force-stop` cuts the guest off abruptly. Shut the guest down first.

"Shut down macOS" must be tapped on the screen (it has a confirmation dialog). To do the same over adb, use the existing method:
`adb shell am start -n dev.darwindroid.app/.MainActivity --es console 'shutdown -h now\r'`.

## 6. Tablet results (2026-12-10, gp59 to gp60)

Tested over adb with the screen off. The settings screen itself was not seen (see "Not seen" below).

| Test | Result |
|---|---|
| Start without extras, no saved settings | 4 cores, 6 GiB (`hw.memsize` 6369034240), `boot-gui.img`. Same as the old defaults |
| Start with saved settings 4 cores 4096 MiB | Boots `boot-c4-m4096.img`, `hw.ncpu` 4, `hw.memsize` 4221550592 (3.9 GiB) |
| Saved settings 8 cores 6144 MiB | **The VM dies.** 26 and 22 seconds after start, GenieZone `InternalError`, crosvm `unknown gzvm exit reason` |
| Saved settings 8 cores 4096 MiB | **The VM dies.** The same error after 17 seconds |
| Settings deleted, started again | Back to 4 cores, 6 GiB |
| Settings screen opened while the VM runs (`am start .SettingsActivity`) | The screen was off, so only the lock screen was dumped. The VM keeps running |

8 cores:
- The VM died even after the firmware's RAM prefault (all 6 GiB of guest RAM) had finished (after the `AVF: prefaulted RAM …` line).
- Analysis ([gzvm-smp.md](gzvm-smp.md)): `InternalError` is a code from the GenieZone hypervisor itself, and after the prefault the guest RAM is pinned, so swap or
  compression is not the cause. The most likely guess is that more vCPUs than usable cores (with the screen off the app uses only the 4 A720 cores)
  hit a hypervisor bug.
- So the 8-core boot disks on the tablet were deleted (first moved to `experimental/`, then deleted with other unused files when the tablet was
  cleaned up). The settings show only 4 cores, and memory is chosen between 4 GB and 6 GB. Whether 8 cores work with the screen on (the app in front) is
  still unknown. To test it, make an 8-core boot disk again and put it in the folder. But the VM may die if the screen goes off during use.

Also checked:
- Progress bar: the bar under the Apple logo on the boot screen is drawn again. `-noprogress` (the product's kernel argument) and `-v` (the build script)
  were blocking it. For boot disks with a display, `make-avf-boot.py` now drops `-noprogress`. The serial console is
  unchanged.
- The diagnostic `ctl.sh snap` (guest framebuffer to PNG) read the fourth byte (padding) as alpha and captured the boot screen as black and navy.
  `ShellControl.snap` now treats that bitmap as opaque (as `drawLoop`, which draws on the screen, does).

Not seen (needs the screen on):
- The settings screen's layout, the radio buttons, the "Settings" button on the notification, the "Settings" shortcut on the app icon.
- The flow after tapping "Shut down macOS" on the screen, and "Quit DarwinDroid".
