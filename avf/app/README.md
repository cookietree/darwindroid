# DarwinDroid app: the macOS VM's screen on the tablet

A VM started with `vm run` from the adb shell has no screen. This app starts the same macOS VM directly through the AVF service binder. The call is
the same `IVirtualizationService.createVm` that `vm run` makes. The app receives the guest's screen and shows it on the tablet, and it also handles
the serial console's (ttyS0) text and key input.

## The display path

```
edk2 (patch 0002)                               XNU                             AVFDisplayLink kext                   app
darwindroid.fb=1280x800  →  GOP framebuffer  →  boot framebuffer (PE_Video)  →  changed 64x64 tiles  →  hvc2 pipe  →  SurfaceView
(kernel command line)       (RAM below the kernel window, reserved)             (30 Hz)                 (createVm's osLog)
```

- The app puts `darwindroid.fb=WxH` into the VM config's `params` (crosvm `--params`, FDT `/chosen/bootargs`). edk2's
  `SimpleFbFdtClientLib` (patch `avf/firmware/patches/edk2-gunyah/0002-…`) reads this argument, reserves a framebuffer and offers it
  as GOP. DarwinBoot hands the GOP to XNU as the boot framebuffer.
- The framebuffer goes at the lowest free RAM, in 2 MiB units (0x80000000 in the tests). DarwinBoot puts the kernel window (768 MiB) at the
  first free place that fits (0x84404000) and gives the kernel everything from there to the end of RAM with `darwinboot-memory-limit`. So with the framebuffer just below 4 GiB
  (0xffbf0000), XNU handed its pages out as free memory and panicked with `pmap_assert_free: Found at least one mapping to
  0xffced000`. Below the kernel window it looks like a framebuffer outside DRAM, as on a real Mac.
- `avf/kext/AVFDisplayLink` copies that framebuffer periodically. It writes only the 64x64 tiles that differ from what it sent the app to the last virtio
  console (hvc2, AVF's log console). AVF passes the hvc2 output to the pipe it got as the fourth argument of `createVm` (osLog).
- The app (`GuestScreen`) pastes the received tiles into its own copy and draws it on a `SurfaceView`. The byte order is B,G,R,X; when drawing,
  a ColorMatrix swaps R and B.

Stream format (little endian, 16-byte header):

| magic | Meaning | Payload |
|---|---|---|
| `UXM1` | Screen size | w x h, no payload. Once, at the start |
| `UXT1` | Tile | w x h pixels at (x, y), B8G8R8X8, rows packed with no gaps. length = w*h*4 |
| `UXF1` | End of one copy pass | No payload |

The header is `u32 magic, u16 x, u16 y, u16 w, u16 h, u32 length`, in that order. On an unknown header the app skips one byte at a time
until a known magic appears.

### Why not shared memory

Inserting shared memory into guest RAM, as HyperWin does (`customMemoryBackingFiles`, crosvm `--file-backed-mapping …,ram`), would be
simpler. But this tablet's GenieZone accepts only one guest memory region per VM. So wherever the window went, inside RAM, at the end of RAM
or right after RAM, crosvm ended with `failed to create vm: Bad address` (tested 2026-12-05). Raising only the RAM to 7168 MiB or more
gives the same error (up to 6144 MiB works).

## The input path (2026-12-06)

```
SurfaceView touch / keys  GuestInput                              crosvm --input                AVFInput kext
MotionEvent, KeyEvent  →  virtio-input events  →  socket pair  →  virtio-input PCI function  →  HID reports  →  WindowServer
                          (8 bytes, guest coordinates)            (multi-touch, keyboard)       (CAM bus, 4 ms polling)
```

- Into `VirtualMachineRawConfig.inputDevices`, `VmRunner` puts `InputDevice.multiTouch` (the guest framebuffer's size) and
  `InputDevice.keyboard`. Each is one end of a `ParcelFileDescriptor.createSocketPair()`; the app keeps the other end.
- An event is `u16 type, u16 code, s32 value` (little endian), as in the framework's `VirtualMachine.writeEventsToSock`.
  Touches follow the framework's order (slot, tracking ID, MT position, single-touch position, BTN_TOUCH, SYN_REPORT) and are mapped to
  guest coordinates through the rectangle drawn on the screen. Writes are non-blocking: when the guest does not read and the socket fills, events are dropped.
- Keys: a hardware keyboard's `scanCode` (Linux key code) is passed as is; the soft keyboard goes through an Android key code table and a US layout character table (`commitText`).
  The "Keys: macOS / Keys: console" button in the top bar chooses whether keys go to the guest keyboard or to the serial console.
- The console overlay is hidden at first (the "Console" button). The top bar covers the guest's menu bar, so it hides once the guest's screen shows; the
  translucent `≡` at the middle of the left edge opens it again. The soft keyboard does not come up by itself (the "Keyboard" button).
- `am start -n dev.darwindroid.app/.MainActivity --es console 'shutdown -h now\r'` sends text to the running VM's serial console
  (`\r` is Enter). The activity is singleTask, and one process does not start two VMs (the same macos.img).
- There are also the intent extras `cpus` (`host` or a count) and `affinity` (a taskset mask, for example `0f`). The mask is set on the thread that
  creates the VM, and the app's virtmgr and crosvm inherit it.
- The intent extra `fb` (for example `2560x1600`) changes the guest framebuffer size (`darwindroid.fb`) and the touch device size. The default is 1280x800.
  Without the extra, the Display choice in the settings applies: Standard 1280x800, Sharp 2560x1600 (DroidVMDisplay patch 0008 offers that size as a
  HiDPI screen, so macOS draws at 2x "like 1280x800" and the app shows it 1:1). A development start (`cpus`, `memory`, `boot`,
  `firmware`, `dir`) stays at 1280x800 as before (`GuestDisplay.java`, [hidpi.md](../docs/reports/hidpi.md)).
  Right after an APK install, the install may end the app and the system may start it again without the extras, so run `am force-stop` after installing, then start it.
- The activity is singleTask, so use `am start -S` to start it again with other extras.

## Build and install

```sh
brew install openjdk@21 && brew install --cask android-commandlinetools
sdkmanager --sdk_root=$HOME/Library/Android/sdk "build-tools;37.0.0" "platforms;android-36"
avf/app/build.sh                                  # -> avf/out/darwindroid.apk (AVF_WORK changes it)
adb install -r avf/out/darwindroid.apk
adb shell pm grant dev.darwindroid.app android.permission.MANAGE_VIRTUAL_MACHINE
adb shell pm grant dev.darwindroid.app android.permission.USE_CUSTOM_VIRTUAL_MACHINE
adb shell settings put global hidden_api_policy 1  # undo: settings delete global hidden_api_policy
```

- On this device both permissions have `development` in their protection level, so `pm grant` can grant them.
- AVF's AIDL classes (`android.system.virtualizationservice.*`) are on the boot class path but are hidden API.
  Without `hidden_api_policy=1` ART blocks them (`api=blocked … denied`). `stubs/` holds shells used only at compile time; they do not go
  into the APK.
- `android.system.virtualmachine.VirtualizationService` is package-private, so the app calls it through reflection. This class's
  `getInstance()` starts a virtmgr for the app alone.
- The disks are `boot.img` and `macos.img` in `/data/local/tmp/darwindroid` (where `avf/vm/run.sh` put them), and the firmware is `edk2-display.fd`.
  The app could open the shell's files for reading and writing. The intent extras `dir`, `firmware` and `memory` change them.

## What shows now (2026-12-05)

- The screen shows XNU's verbose boot log up to `kernel_bootstrap: PE_init_iokit` and does not change after that. XNU
  redraws the message buffer on the screen once in `PE_init_iokit` (`vcattach`). Because of `serial=3`, later console output goes
  only to the serial port.
- The rest of the boot log and the root shell (`root@Apple-Virtual-Machine-1 / #`, after about 90 seconds) appear in the app's console overlay (ttyS0).
  Type with the Keyboard button.
- No GUI (WindowServer) yet. It needs a display driver that draws into the framebuffer above. Upstream's `DroidVMDisplay`
  (imitates IOMobileFramebuffer and copies into the GOP framebuffer) is a candidate. Upstream's Metal path is Adreno (KGSL) only, so
  it cannot be used on this tablet's Mali. Whether WindowServer comes up without a GPU is unconfirmed.
- Two clues:
  - When upstream turned on only DroidVMDisplay without a GPU, SkyLight ended with "No suitable Metal devices present after 30 seconds"
    (docs/TODO-gpu.md).
  - According to macos-pixel8a (github.com/Rubanoxd/macos-pixel8a, GPL-3.0, consulted for ideas only), when the Metal device's `acceleratorPort` is
    0, SkyLight falls back to CPU compositing (`compositor_sw`).
  - So a fake Metal device with acceleratorPort 0 might give a desktop composited on the CPU. Not tested yet.
- The app's VM used to die 12 seconds after start: when the framework's `VirtualizationService` object is garbage-collected, virtmgr exits and
  kills the VM ("Shutdown requested"). So `VmRunner` holds on to this object.

## OS library (2026-12-10)

Keeps several macOS systems that users built themselves in the app's storage (`files/systems/ID/`) and lets the user choose one. The user guide is
[avf/docs/bring-your-own-macos.md](../docs/bring-your-own-macos.md); the design and the test procedure are in
[avf/docs/reports/os-library.md](../docs/reports/os-library.md).

- With any of the `dir`, `firmware`, `boot` extras, the app works exactly as before. The same holds when no system is installed and `/data/local/tmp/darwindroid`
  has a `macos.img`.
- New extras: `system=ID` (boot that system), `system=dev` (the development folder), `library=1` (the list screen).
- Code: `Json.java`, `OsManifest.java`, `OsLibrary.java` (no Android classes; tested on a Mac with `avf/app/test/run.sh`),
  `OsLibraryActivity.java` (list, import). `build.sh` puts `avf/disk/supported-macos.json` into `assets/`.

## Settings screen (2026-12-10)

All of the app's on-screen text is English. The settings are `SettingsActivity`; the design and the test procedure are in
[avf/docs/reports/app-settings.md](../docs/reports/app-settings.md).

- How to open them: the "Settings" shortcut from a long press on the app icon, the "Settings" button in the top bar, the "Settings" action on the
  notification while the VM runs, or `adb shell am start -n dev.darwindroid.app/.SettingsActivity`. The app has one launcher icon; there is no separate Settings icon.
- macOS: chooses which installed system starts next. Importing goes to the OS library screen.
- Virtual machine: CPU cores and memory. Both are values inside the boot disk, so no free numbers can be entered; only the combinations of the boot disks
  in that system's folder can be chosen (`BootDisks.java`). A boot disk is named `boot-c{CPUS}-m{MIB}.img`
  (for example `boot-c8-m6144.img`) and can also be listed in `boot_disks` in `manifest.json`
  (`system-manifest.py write --boot-disk NAME`). Anything above 6144 MiB is not shown.
- The saved values are in `shared_prefs/settings.xml` (`system`, `cpus`, `memory_mib`) and apply at the next start. If the intent has any of `cpus`,
  `memory`, `boot`, `firmware`, `dir`, the saved values are not used and the app starts exactly as before.
- "Shut down macOS" asks for confirmation, then sends `shutdown -h now` to the serial console. The settings screen does not kill the VM process.
