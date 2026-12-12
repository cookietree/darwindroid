<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Battery: the tablet's battery as the Mac's battery, fewer guest wakeups with the screen off (gp56, 2026-12-10)

> This document is a copy of the project's working notes, edited for publication.

## Summary

- **The Mac shows the tablet's battery.** The app (`GuestPower.java`) sends Android's battery state over vsock 5400, and the guest daemon
  `ddpowerd` registers it with powerd as an "internal battery" through IOKit's power source call (`IOPSCreatePowerSource`, the way UPS daemons do it).
  `pmset -g batt` shows `InternalBattery-0 100%; charged` (gp56). It fills in the charge level, charging, fully charged, time remaining (estimated from current or charge drop),
  time to full, voltage and condition (Good/Fair/Poor).
- **Android power saving mode → macOS Low Power Mode.** When power saving changes, the daemon runs `pmset -a lowpowermode 0|1` (exit code 0 in gp56).
- **With the screen off the guest wakes up less.** With the screen off and nothing running, the VM's CPU use dropped from
  **about 97% to about 46%** of one core (on and off compared in the same boot, 91 seconds each).

## What used the CPU with the screen off

Booted from the gp55 disk, screen off, measured 12 minutes later. On the tablet side, measured from CPU time differences in `/proc/PID/task/*/stat`.
The crosvm process name is `crosvm_darwindroid_macos`.

| Measurement | Result |
|---|---|
| Whole VM (tablet) | 87.5% of one core: vCPU0 37.3%, vCPU1 37.0%, vCPU2 7.2%, vCPU3 5.8% |
| Guest `top` | `kernel_task` 54.3%. User processes under 2% each |
| Guest `spindump 0` (kernel_task) | One `AVFDisplayLink` thread used 1.16 s of 5 s (running in every sample) |
| Guest `powermetrics` interrupts | CPU0 and CPU1 about 430 per second each (about 310 of them timers) |

The cause was three of our drivers.

1. **`AVFDisplayLink`.** It copies the 4 MiB boot framebuffer 30 times a second (uncached memory, about 5 ms per copy). Under WS2,
   WindowServer holds a lease while the app shows the screen and cuts this to 2, but with the screen off there is no lease and it goes back to 30.
   Nobody sees that picture.
2. **`AVFInput`.** It woke up every 4 ms and on every wakeup read each device's interrupt status (an MMIO read, which exits to the hypervisor).
3. **`AVFVsock`.** It wakes up every 2 ms even when idle (500 times a second).

## What was fixed

| Where | What |
|---|---|
| `kext/AVFInput/AVFInput.cpp` | The interrupt status is read only after an event, otherwise once a second (also with the screen on). While a `debug.avf_input_standby` lease is live, a poll that found no event is followed by 100 ms of rest instead of 4 ms |
| `kext/AVFVsock/AVFVsock.cpp` | While a `debug.avf_vsock_standby` lease is live, the idle sleep goes up to 16 ms instead of at most 2 ms. A send always wakes it at once, and with traffic it starts again from 50 µs. So music playing with the screen off keeps flowing as before |
| `kext/AVFVirtioBlock/AVFVirtioPci.h` | `avf_pci::StandbyLease`: a lease in milliseconds. It ends by itself when nobody renews it |
| `power/guest/ddpowerd.c` | While the tablet's screen is off, renews the three leases (`debug.avf_display_lease`, `debug.avf_input_standby`, `debug.avf_vsock_standby`) for 3 seconds every second. When the screen comes on, it ends the input and vsock leases at once with 0 and lets the display lease run out by itself (WindowServer uses the same lease) |

Responsiveness with the screen on is unchanged: the leases are held only while the screen is off. The fewer interrupt status reads in `AVFInput`,
however, apply with the screen on as well.

### Measurement (gp56d, screen off, idle, 91 seconds each)

| State | vCPU0 | vCPU1 | vCPU2 | vCPU3 | VM total (of one core) |
|---|---|---|---|---|---|
| Leases held (default) | 15.2% | 13.7% | 9.0% | 7.8% | about 46% |
| Leases off (off in `/var/db/ddpowerd.lease`) | 40.2% | 39.6% | 8.7% | 7.6% | about 97% |
| For reference: gp55 (before the fix), after 12 minutes | 37.3% | 37.0% | 7.2% | 5.8% | 87.5% |

In this gp56d boot, WindowServer came up with CPU compositing (see "Caution" below). That is why the leases-off row is a little higher than gp55.
The on and off rows were measured in the same boot, so they can be compared with each other.

## Structure

```
Android                                   guest (macOS)
GuestPower.java  --vsock 5400-->  ddpowerd (root LaunchDaemon)
  ACTION_BATTERY_CHANGED (sticky)        |- IOPSCreatePowerSource / IOPSSetPowerSourceDetails -> powerd (menu bar, pmset, apps)
  ACTION_SCREEN_ON/OFF                   |- pmset -a lowpowermode 0|1 (follows power saving mode)
  ACTION_POWER_SAVE_MODE_CHANGED         |- sysctl debug.avf_{display_lease,input_standby,vsock_standby} (while the screen is off)
  every 30 s (discharging, current)      `- (optional) pmset displaysleepnow / declare user activity (/var/db/ddpowerd.display on)
```

The protocol is `avf/power/ddpower-wire.h`. The app sends a hello first, then records `{u32 type, u32 length, bytes}`,
little endian. The reader uses only the leading part it knows of a longer record, and sets the missing fields of a shorter record to 0. So fields
can be added without raising the version.

- Android reports the current in µA (charging +, discharging −). Some manufacturers give mA or the opposite sign. If the absolute value is under 20000,
  the app takes it as mA and multiplies by 1000, and if it is positive with no charger it flips the sign.
- The time remaining comes from an exponential moving average of the discharge current and the charge counter. Without a current reading, it comes from the rate of drop
  once at least 5 minutes have passed since unplugging and the charge has dropped at least 2%. Before that it is −1 (calculating). powerd reads 0 as "about to shut down", so 0 is never sent.
- If the app connection drops, the battery keeps its last values. When the app reconnects, new values come in. A display the daemon put to sleep is woken when
  the connection drops.

## Switches (guest, no restart needed)

| File | Value | Meaning |
|---|---|---|
| `/var/db/ddpowerd.lease` | `off` | No driver leases (for comparison measurements) |
| `/var/db/ddpowerd.lowpower` | `off` | Low Power Mode does not follow Android's power saving mode |
| `/var/db/ddpowerd.display` | `on` | Puts the Mac's display to sleep when the tablet's screen has been off for more than 10 seconds, and wakes it when the screen comes on. **Off by default**: whether the lock screen appears after sleep and whether DroidVMDisplay comes back on has not been tested yet |

On the app side, the intent extras are `power=0` (off) and `power=PORT` (another port).

## Build and deployment

```sh
# WSL
bash /opt/darwindroid/avf/power/build-guest.sh            # -> $WS/out/avf-power/guest/ddpowerd
# add to make-avf-boot.py (boot-build.sh): --gpu-bundle $WS/out/avf-power/guest
# disk (VM stopped): python3 /opt/darwindroid/avf/power/stage-guest.py $WS/out/avf-power/guest/ddpowerd macos-stage.img
# kexts (AVFInput, AVFVsock): bash avf/k27/build.sh kexts && bash avf/k27/build.sh kc, then the boot image
```

In gp56 the disk was not rebuilt: the file was downloaded from the console and started with `launchctl bootstrap system ...`. The stage line above
has to go into `EXTRA_STAGE` of the next disk redeployment for the daemon to survive a reboot.

## Caution: the boot trust cache and the GPU bundle (hit in gp56)

Rebuilding `out/avf-gpu/metal` drops the CDHash of the old `AVFRemoteMetal.bundle` that was there from the new boot image. If the bundle
installed on the disk is that old one, WindowServer fails to open it with "code signature … not valid" and comes up with AVFSoftMetal (CPU compositing).
Before rebuilding, copy the currently installed bundle to `avf-run/AVFRemoteMetal.bundle.gpNN` and pass it with `--gpu-bundle`.
The audio guest (`avf-audio-guest.gp55`) was handled that way in gp56d.

## Open items

- The leases do not reduce the drawing rate (gp56f, screen off, 30 Hz: leases on 29.4 fps, off 29.5 fps). After the display rate went up to 60 Hz,
  the CPU with the screen off is still about the same (30 Hz 49%, 60 Hz 51%).

- Whether the battery icon really shows in the menu bar is to be checked with a screen snapshot (gp56b).
- Values while discharging: the tablet is always on the charger, so the time-remaining calculation while discharging has not been seen for real yet (confirmed on a Mac with a fake app).
- The remaining about 46% with the screen off: vCPU2/3 use a steady 8 to 9% each. Candidates are the 16550 console input poll (16 ms), the guest daemons and timers.
  These are the next things to measure.
- Display sleep tied to the screen being off (`ddpowerd.display`): whether to turn it on by default is decided after testing the lock screen and wakeup.

## Unplugging the charger: the icon disappears and macOS believes it is on AC (2026-12-10 night, gp61 → gp62)

- Symptom: after unplugging the charger and turning the screen on, the menu bar had no battery icon. The snapshots up to 14:28 (gp56e, gp57c, gp60d) had
  the charging icon.
- The app and the daemon did the right thing. `ddpowerd` log at 22:53:34: `battery 100% status 3 plugged 0` (discharging, no power). `pmset -g batt` also showed
  `InternalBattery-0 100%; discharging; 22:40 remaining`.
- But the first line of the same output was `Now drawing from 'AC Power'`. powerd lists an internal battery registered from user space with `IOPSCreatePowerSource`,
  but decides what the Mac runs on (the providing power source) only from the kernel's IOPMPowerSource (on a real Mac,
  AppleSmartBattery). `notifyutil -g com.apple.system.powersources.source` was 0 too.
- Restarting Control Center (`killall ControlCenter`) brought the icon back, but as the plug (AC) icon, not the discharging icon. When the cord
  was pulled, the state became inconsistent ("battery discharging, power source AC"), and Control Center hid the battery module (assumed).
- Fix (gp62):
  - New kernel driver `avf/kext/AVFBattery`: attaches to IOResources and registers one `AVFBatterySource` (IOPMPowerSource).
    At first `BatteryInstalled` is false (no app, no battery).
  - When `ddpowerd` finds this service, it writes the IOPM keys with `IORegistryEntrySetCFProperties`: BatteryInstalled, ExternalConnected,
    ExternalChargeCapable, IsCharging, FullyCharged, CurrentCapacity (percent, MaxCapacity 100), AvgTimeToEmpty, InstantTimeToEmpty,
    AvgTimeToFull, TimeRemaining (minutes, 65535 if unknown), Amperage, Voltage, CycleCount, Temperature.
  - The driver refuses calls not from root and unknown keys or types (all or nothing). Then `updateStatus()` moves the values into the registry
    and notifies powerd.
  - On a boot disk without the driver, the user-space battery is used as before. With `avf-battery=0` the driver does not start.
- Confirmed on the tablet (gp62, 2026-12-11 06:41, unplugged, 80% charge, screen off):
  - `ddpowerd`: `the battery goes to AVFBattery's kernel power source`.
  - `ioreg -r -c AVFBatterySource`: BatteryInstalled Yes, ExternalConnected No, IsCharging No, CurrentCapacity 80,
    MaxCapacity 100, Voltage 4163, Temperature 1980, AvgTimeToEmpty 529. Amperage shows as 18446744073709550676 because
    ioreg prints a negative number (-940 mA) as unsigned; a real Mac's AppleSmartBattery shows the same.
  - `pmset -g batt`: `Now drawing from 'Battery Power'`, `InternalBattery-0 80%; discharging`. Right after boot it was `(no estimate)`, and
    about 1 minute later it became `8:49 remaining`. As on a real Mac, powerd waits a moment after the power source changes before giving the time remaining.
  - Menu bar (`displaysnap`): a battery icon without a plug, about 80% full.
  - The time remaining is calculated from the whole tablet's current. During boot it is about -0.9 A, so the estimate comes out short; idle with the screen off, it gets longer.
  - Confirmed later (2026-12-12): with macOS on the desktop, plugging the charger in turned the menu bar icon to the charging icon within seconds.
