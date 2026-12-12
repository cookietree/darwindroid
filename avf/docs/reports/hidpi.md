<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Sharp screen (HiDPI, 2x): analysis, DroidVMDisplay patch 0008, the app's Display setting (2026-12-10)

> This document is a copy of the project's working notes, edited for publication.

How this was done: the system binaries of a Mac (macOS 26.3.1) were analysed, the patch and the app code were written, and only the APK build and unit tests were run.
**The tablet, adb and WSL were not used.** So the kext was not built and nothing was checked on the screen (sections 5 and 6).

## 1. Conclusions

| Item | Status |
|---|---|
| The conditions under which macOS picks a 2x mode | Found (section 2). The keys are `scaleFactor` in `ParavirtDisplayPrefs` and the display's scaling range |
| `avf/patches/macos-droidvm/0008-DroidVMDisplay-hidpi-mode.patch` | Written. Passes `git apply --check` on top of 0007. Not built |
| When it turns on | Automatically when the boot framebuffer is 2048x1280 or larger (can be forced with the boot argument `droidvm-display-scale`) |
| AVFDisplayLink | Nothing to change (already works at 2560x1600, README line 525) |
| App setting "Display": Standard / Sharp | Implemented. `bash avf/app/build.sh` succeeds, `bash avf/app/test/run.sh` passes (25 new checks) |
| Touch, mouse and on-screen keyboard coordinates | Confirmed that nothing needs to change; the calculation was gathered into `GuestDisplay` and tested |
| The app shows it 1:1 | A 2560x1600 frame on a 2560x1600 surface is 1:1, no filter (tested) |

## 2. When macOS offers and picks a HiDPI (2x) mode

For an IOMobileFramebuffer display on Apple silicon, SkyLight's `WS::Displays::GenerateModeListForDisplay` builds the mode list
(CoreDisplay's IOFramebuffer path is for Intel Macs and has nothing to do with our display). The addresses in Apple code and the detailed notes
are not published. What follows describes the behaviour in words.

1. The base modes are the modes of the CoreAnimation display, that is, the timings the driver offers. DroidVMDisplay offers a single timing (the boot
   framebuffer size). This is the "native" size.
2. For the native size a 1x mode is added, and **if HiDPI is allowed, a 2x mode with the same pixels (a mode that looks like half the size) is added.**
   At 2560x1600 that is "a 2x mode that looks like 1280x800". This mode gets no scale check.
3. Whether HiDPI is allowed: only when the service's class name is `AppleParavirtDisplay` is the `ParavirtDisplayPrefs` dictionary read; if its
   `scaleFactor` (an integer) is 1, no HiDPI mode is made at all. 2 allows it, and so does a missing key. The override
   plist's `IOGFlags` bit 2 and one virtual function not yet worked out (it seems to ask whether the display is virtual) can also block it.
4. 1x modes of other sizes (the override's `scale-resolutions` or a built-in list) are added only when their scale relative to native is within the
   display's scaling range. CoreAnimation takes m = `RGBLayer_MinScaleFraction` and M = `RGBLayer_MaxScale` from `IOMFBScalingLimits` and sets the range to
   1/m to M (QuartzCore `DisplayLimits::update_display_scaling`). That SkyLight's check uses exactly this range is
   assumed (it is only confirmed that both read the same CA display object).
5. Default mode: without the override's `target-default-ppmm` or `default-resolution`, of the display's PPI (native width / physical width in inches) and
   half of it, the scale **closer to 110 PPI** is picked (4K and above are handled separately). With `scaleFactor`, only modes of that scale are
   default candidates. If a saved user setting (`com.apple.windowserver.displays.plist`, per display UUID) points to a mode on the list,
   that one comes first.
6. Physical size: DroidVMDisplay reports `MaxHorizontalImageSize` 29 cm (13.3 inches, 16:10). At 2560 pixels that is 224 PPI,
   and half is 112 PPI, close to 110, so 2x is the default. Nothing needs to change.

### Why the earlier test (`--es fb 2560x1600`) came out as 1x 1280x800 (assumed)

The list then probably held 2560x1600 1x, 1280x800 2x, and the 1x scaled modes within the scaling range (1/4 to 4), 1280x800 1x among
them. The setting saved for the display UUID (`44726F69-…-000000000001`, always the same) had always been 1280x800 1x until then, so WindowServer
restored that mode, which was on the list. 1x 1280x800 is a mode the display pipe has to scale up 2x, but DroidVMDisplay cannot scale
and copies 1:1, so the picture was drawn in the top-left 1/4 of the screen. Changing only Scale to 2 in the plist probably had no effect because it did not match the other keys (size and so on)
or because WindowServer rewrote it. This was not confirmed with logs.

## 3. What patch 0008 does

File: `avf/patches/macos-droidvm/0008-DroidVMDisplay-hidpi-mode.patch` (changes only `overlay/kext/DroidVMDisplay/DroidVMDisplay.cpp`).

- New boot argument `droidvm-display-scale`: 0 or absent = automatic, 1 = 1x, 2 = HiDPI.
- **Automatic means HiDPI when the boot framebuffer is 2048x1280 or larger.** The app cannot change the boot arguments (they are inside the boot disk), but
  it sets the framebuffer size (`darwindroid.fb`) at every start. So the framebuffer size serves as the switch. At 1280x800 nothing
  changes: the same scaling range, an empty `ParavirtDisplayPrefs`, no new log line.
- With HiDPI:
  - `scaleFactor = 2` in `ParavirtDisplayPrefs`: HiDPI allowed, and the default mode is picked among the 2x modes.
  - `IOMFBScalingLimits` from 4/4 to 1/1: scaling range 1 to 1. The 1x scaled-up and scaled-down modes of other sizes disappear, so the saved 1280x800 1x
    setting cannot be restored, and the only modes left are 2560x1600 2x (the default, "like 1280x800") and 2560x1600 1x. This driver cannot scale,
    so it could never show the removed modes anyway.
- `droidvm-display-scale=1` gives `scaleFactor = 1` (no HiDPI modes) and the old scaling range.
- The display UUID stays the same, because it has to match the `displayUUID` of AVFInput's touch screen.
- New kernel log line (only with HiDPI or with the boot argument): `DroidVMDisplay: scale 2 (droidvm-display-scale=0): HiDPI, looks like half the framebuffer`
- Cursor: WindowServer gives a 2x cursor image (256 pixels or less) and the coordinates are framebuffer pixels, so the soft cursor code stays correct as is.

AVFDisplayLink was not changed. It already follows the framebuffer size and worked at 2560x1600 (README line 525).

## 4. App: the Display setting

- A "Display" section in `SettingsActivity`: "Standard (1280 × 800)" and "Sharp (HiDPI, 2560 × 1600) — uses more CPU and battery".
  Stored as `display` (`standard`/`sharp`) in `settings.xml`. Like the other settings it applies from the next start. The Sharp description
  includes the sentence "If macOS shows up small in the top-left corner, this system's boot disk is too old for Sharp: choose Standard."
  (which is what happens with a boot disk without patch 0008).
- New `GuestDisplay.java` (no Android classes): the framebuffer to start with, fitting to the screen, touch/mouse coordinate calculation.
  - Precedence: intent extra `fb=WxH` (64 to 4096) > development start (any of `cpus`, `memory`, `boot`, `firmware`, `dir`:
    1280x800 as before) > the saved Display choice.
  - `MainActivity.startVm` gets the size from `SettingsActivity.framebufferFor`, and that size goes into `GuestScreen`, `GuestInput`,
    `GuestPointer` and `darwindroid.fb` alike (the same path as the old `fb` extra).
  - Drawing: `GuestDisplay.fit` and `filtered`. A 2560x1600 frame on a 2560x1600 surface is 1:1 with no filter. Standard's 2x is
    also unfiltered, as before.
- Coordinates: touch and mouse become guest pixel coordinates as "position within the visible rectangle × framebuffer size"; the crosvm input device's range is
  the framebuffer size too, and the guest's AVFInput maps that range to 0 to 0x7fff to fit the screen. So at 2560x1600 they point at the same
  place (test: the same screen position lands at the same fraction of the screen in both settings). The on-screen keyboard sends key events and has no coordinates.
  Note: `ShellControl`'s tap (ctl.sh tap) uses guest framebuffer coordinates, so under Sharp they are in 2560x1600.
- Tests: `avf/app/test/GuestDisplayTest.java` (run.sh phase 5, 25 checks). The existing 64 pass too. The duplicate
  `clamp` of `GuestInput`/`GuestPointer` moved to `GuestDisplay.toGuest`.

## 5. Cost estimate

| | Standard 1280x800 | Sharp 2560x1600 |
|---|---|---|
| Frame pixels | 1,024,000 | 4,096,000 (4x) |
| Frame bytes (BGRA) | 3.9 MiB | 15.6 MiB |
| 3 WindowServer framebuffers | 12 MiB | 47 MiB |

- What the guest draws on the CPU: app windows' backing stores (AppKit/CoreGraphics drawing, text rasterization) all have 4x the pixels. The CPU time and
  memory for the areas a window redraws are also roughly 4x. Under WS2 the tablet GPU does the compositing (WindowServer), so the CPU load is small and
  the GPU composites 4x the pixels.
- Transfer (WS2, the default path): the final screen is made on the tablet GPU, so it does not cross vsock. What crosses is the content of CPU-drawn window
  surfaces when they change. At the roughly 14 ms/MiB measured earlier, a full change of a 1280x800 window, 3.9 MiB (about 55 ms), becomes
  15.6 MiB (about 220 ms) under Sharp. Small areas such as typed text are affected little; scrolling a large window or resizing windows may become noticeably
  slower. This is the largest cost.
- DroidVMDisplay copy (without WS2, AVFSoftMetal): a 1280x800 copy took 5.4 ms (gp50), so about 22 ms. During a WS2 lease
  there is no copy.
- AVFDisplayLink: reading write-combined memory took about 5 ms for 4 MiB, so about 20 ms for 16 MiB. During a WS2 lease it runs every 500 ms, so
  about 40 ms per second (4% of one core). With WS2 off it runs every 33 ms, more than half of one core, and a full-screen change has to send 16 MiB
  over the console, so Sharp is not usable without WS2.
- App: under WS2 the overlay draws on the GPU. Without WS2, `drawLoop` copies 16 MiB into a bitmap every frame.
- Battery: the sum of the above. The numbers have to be measured on the tablet (section 6, item 8).

## 6. Not tested

- The kext build and everything on the tablet. In particular: whether `scaleFactor` and the 1/1 scaling range make a 2x mode the default, whether the 1x scaled modes really
  disappear (the assumption in section 2, item 4), whether the unresolved virtual function does not block HiDPI, whether the saved 1280x800 1x setting does not linger and interfere.
- The SkyLight of the macOS 27 guest was not examined (the Mac used runs 26.3.1). The logic is assumed to be the same.
- The real frame rate, CPU and battery under Sharp, and whether the WS2 overlay draws the 2560x1600 frame 1:1.
- The look of the settings screen (only built).

## 7. Build and tablet test

Build (WSL):
1. Build the kext collection as usual with `avf/k27/build.sh`. Patch 0008 is applied automatically after 0001 to 0007, and
   `patched overlay/kext/DroidVMDisplay/DroidVMDisplay.cpp (... 0008-DroidVMDisplay-hidpi-mode.patch)` is printed.
   No new boot argument is needed. Make the boot disk (boot-gui.img) from that collection.
2. On a Mac, `bash avf/app/build.sh`, then install the APK.

Tablet test:
1. **Regression (Standard)**: start with Display in the settings left at Standard (the default). The console must **not** have a `DroidVMDisplay: scale` line,
   the status must be `display 1280x800`, and screen and input must be as before.
2. Settings → Display → Sharp → "Quit DarwinDroid" (or close the app) → open again and start.
3. Console (kernel log): `DroidVMDisplay: scanout … 2560x1600`, `DroidVMDisplay: scale 2 (droidvm-display-scale=0): HiDPI, looks like half the framebuffer`.
   App status `display 2560x1600`.
4. In the guest shell:
   - `ioreg -l -w0 | grep -E 'ParavirtDisplayPrefs|IOMFBScalingLimits'` → `"scaleFactor"=2`, `RGBLayer_MinScaleFraction=1`, `RGBLayer_MaxScale=1`.
   - `system_profiler SPDisplaysDataType` → Resolution 2560 x 1600 (Retina), UI Looks like 1280 x 800.
   - `log show --last 10m --info | grep 'Display:Mode'` → "Generating modes", "native size: 2560 x 1600", "min, max scale"
     (1.000, 1.000 means the assumption in section 2, item 4 is right), and the mode list.
5. By eye: the menu bar and window sizes must be the same as under Standard, and text edges must be smooth, without jaggies. Comparing a capture (ctl.sh) with
   Standard helps.
6. Input: touching menu bar items, dragging windows, mouse moves and clicks (is the pointer where the finger/mouse is?), typing into TextEdit with the on-screen
   keyboard. `ctl.sh tap` takes 2560x1600 coordinates under Sharp.
7. On failure:
   - Small in the top-left corner: keep the `log show` lines and the `ioreg` output from step 4. Then, in the guest, run
     `sudo rm /Library/Preferences/com.apple.windowserver.displays.plist ~/Library/Preferences/ByHost/com.apple.windowserver.displays.*.plist`
     and reboot, then look again (this tells whether the saved setting is the cause).
   - 1x 2560x1600 (very small text): HiDPI was not allowed. Keep the `log show` lines (it may be the unresolved virtual function).
8. Cost: do the same actions (scrolling a large Safari window, dragging a window for 30 seconds) under Standard and under Sharp, and compare the frame rate (probe or the existing fps log),
   WindowServer and kernel_task in the guest's `top -l 2 -o cpu`, and the battery drop over 10 minutes.
9. Switch back to Standard and start: it must be 1280x800 1x, as before.

## 8. Tablet results (2026-12-10, gp60)

Build: `avf/k27/build.sh kexts` and `kc` applied 0008 and rebuilt only DroidVMDisplay. Boot disk gp60 was made from that collection and
placed as the tablet's `boot-gui.img`. Tested with the screen off.

| Test | Result |
|---|---|
| Standard (no extra) | 1280x800. 0 `DroidVMDisplay: scale` lines. Boot 80 s, screen and Mission Control normal |
| Sharp (`--es fb 2560x1600`) | Boot 69 s. `ioreg`: `scaleFactor=2`, `RGBLayer_MinScaleFraction=1`, `RGBLayer_MaxScale=1`. App status `display 2560x1600` |
| Sharp's screen (`ctl.sh displaysnap`, 2560x1600) | Menu bar, windows and Dock the same size as under Standard, text smooth at 2x resolution. Not small in the top-left corner |
| Back to Standard | 1280x800, 0 scale lines |

- The `DroidVMDisplay: scale 2` line was not found in `dmesg`; the boot-time lines seem to have been pushed out of the buffer. Confirmed through the ioreg
  values.
- `system_profiler SPDisplaysDataType` printed no Resolution line for this display.
- Under Sharp, WindowServer presented 19.9 times per second (a 2-second window right after boot). Comparing speed when moving a large window, and battery, needs
  the screen on.
- Input coordinates (touch, mouse, on-screen keyboard) have to be checked with the screen on.
