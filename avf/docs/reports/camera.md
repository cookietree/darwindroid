<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# The tablet camera as "Tablet Camera" in macOS (2026-12-10)

> This document is a copy of the project's working notes, cleaned up for publication.

At first only the design and the code were done. The tablet, adb and WSL were not used. The guest code was written from the public headers only (CoreMediaIO's CMIOExtension
API, AVFoundation), and no third-party code was brought in. All new files are licensed BSD-2-Clause-Patent (SPDX header).
What could not be confirmed is marked **(assumed)**.

## Verdict

**The first experiment (section 1) is ready to run on the tablet. Until its result is in, it cannot be said that "the camera works".**

- Method: a **CoreMediaIO Camera Extension**. Since macOS 14.1, DAL plug-ins are not loaded by default (section 2).
- Registration: **it does not go through sysextd.** It registers directly with CoreMediaIO through a launchd job of the same shape as the ones macOS's built-in camera extensions
  (UVCAssistant etc.) use. The structure was confirmed on this Mac (macOS 26.3), but **whether it works in the guest (27.2) is for the first experiment to answer.**
  Confidence is about 60% (section 3.3).
- One requirement on that path was found. The extension's signature must carry the `com.apple.private.cmio.extension.configuration` entitlement.
  The linker's signature has no entitlements, so `sign-entitlements.py` was written (section 3.2).
- Transport: **raw NV12, 1280x720, 30 fps**. It fits at about 18.5 ms per frame. When transport falls behind, a new frame replaces the old one (section 4).
- Done on the Mac: the app builds, the guest code compiles and links for arm64e, the host test passes (section 7).
- Never run: the Android Camera2 code (`GuestCamera.java`), the actual registration in the guest, transport over vsock (section 9).

## 1. First experiment: does the extension register without sysextd

The app side is not needed. The extension creates the device and produces dark frames even without the app.

### Preparation (WSL)

```
bash avf/camera/build-guest.sh                      # -> $WS/out/avf-camera/guest
python3 avf/k27/make-avf-boot.py ... --gpu-bundle $WS/out/avf-camera/guest     # add this bundle to the arguments in use now
python3 avf/camera/stage-guest.py $WS/out/avf-camera/guest IMAGE
```

`build-guest.sh` re-signs the extension at the end. The CDHash changes at that point, so always run `make-avf-boot.py` after it.

### On the guest console

| # | Command | Expected | If not |
|---|---|---|---|
| 0 | `csrutil status` | `disabled` | This experiment does not need SIP to be off. Only record the value (section 3.1) |
| 1 | `plutil -p /System/Library/LaunchDaemons/com.apple.cmio.uvcassistantextension.plist` | `com.apple.cmio.registerassistantservice.system-extensions.matching` under `LaunchEvents`, `MachServices`, `UserName = _cmiodalassistants` | The structure changed in 27.2. Keep the output as is; our job must be adapted to it |
| 2 | `launchctl print system/dev.darwindroid.camera \| grep -E "state\|pid\|last exit"` | `state = not running` (nobody has looked for a camera yet) | If `Could not find service`, check the plist's location and permissions (root, 644) |
| 3 | `ddcam-ctl list` | `"Tablet Camera"` in the `CoreMediaIO: N devices` list, last line `Tablet Camera is registered`, exit code 0 | See "If it fails" below |
| 4 | `cat /tmp/ddcam.log` | `Tablet Camera published: 1280x720 and 640x480 at 30 fps, port 5420, pid N`, `waiting for the app on port 5420`, `client connected: pid N` | If `cannot listen on port 5420: Operation not permitted`, the sandbox blocked vsock (as with the audio plug-in). Registration itself worked, so record that line |
| 5 | `launchctl print system/dev.darwindroid.camera \| grep -E "state\|pid"` | `state = running` | |

If step 3 passes, the method is right; move on to the full test in section 8.

### What to look at if it fails

```
log show --last 3m --predicate 'process == "com.apple.cmio.registerassistantservice"' | tail -40
log show --last 3m --predicate 'subsystem == "dev.darwindroid.camera" OR process == "DarwinDroidCamera"' | tail -40
log show --last 3m --predicate 'process == "amfid" OR eventMessage CONTAINS "DarwinDroidCamera"' | tail -40
```

| What you see | Meaning | Next |
|---|---|---|
| The job never starts (step 2 stays `not running`, no `/tmp/ddcam.log`) | launchd did not attach our job to that event stream, or CoreMediaIO does not fire the event | Redeploy with `stage-guest.py --run-at-load` to start it at boot, and repeat step 3 |
| It dies right after starting (`last exit code` present, and `Killed: 9`) | The CDHash is not in the trust cache, or the kernel does not accept the entitlements | Check that it was in `--gpu-bundle` and that the boot was made after `build-guest.sh` |
| `entitlement`, `Signature check failed` or `invalid signature` in the register service's log | It failed the check in section 3.2 | Record that line as is. It shows what the signature lacks |
| The extension runs and prints `published`, but is not in the list | The framework inside the extension could not send the registration reply (bundle, Mach service name), or the client side filtered it out | Collect the three logs above |

If this path is blocked, two paths remain, and both are heavy (section 3.4).

## 2. DAL plug-in or Camera Extension

**Camera Extension.**

- Apple's support article (108387) says that from macOS 14.1 only cameras that "use modern system extensions" are supported. To bring back old plug-ins,
  `system-override legacy-camera-plugins-without-sw-camera-indication=on` must be set in recovery mode, and the article says this turns off the camera
  indicator in the menu bar. Apple's developer documentation also recommends replacing DAL plug-ins with CoreMediaIO extensions.
- There is a user report that old plug-ins did not work on macOS 15 even with that override (Canon forum, 2024-09). No report to the contrary was found.
- On this Mac (26.3), `com.apple.cmio.registerassistantservice` still contains the `/Library/CoreMediaIO/Plug-Ins/DAL` path and the name of that override
  key. So the code is still there, but behind the override. How this is in 27 was not checked.
- Our guest has no recovery mode, and where the override is stored is unknown. DAL loads inside the process of each Mac app, so library validation
  also applies per app. The camera indicator also goes off. So it was not chosen.

## 3. Registering without sysextd

### 3.1 What was checked in the repository

- `avf/k27/make-avf-boot.py` does not touch SIP or `csr-active-config`. The only kernel arguments it adds are `REQUIRED_ARGS` such as `mac-amfi-launch-permissive=1`.
  `avf/disk/stage-avf-disk.py` has no SIP settings either.
- The comment in `avf/tools/tcc/tcc-grant.sh` says "AVF guests run with SIP off", and the script prints `csrutil status` itself. That means turning SIP
  off happens in the upstream boot chain, but this could not be checked on this Mac. Step 0 of section 1 records the value.
- `--gpu-bundle` puts the CDHash of every Mach-O in the folder into the boot trust cache. Those files run as platform binaries, and the kernel accepts the entitlements
  written in their signatures as they are **(assumed: this is the general behavior of the trust cache; an ad hoc signature with entitlements has never been tried in our guest)**.

### 3.2 What was checked on this Mac (macOS 26.3)

- macOS's built-in camera extensions are **ordinary LaunchDaemons**, not sysextd extensions. The plists of `com.apple.cmio.uvcassistantextension`,
  `com.apple.cameracaptured` and `com.apple.cmio.videodriverkithostextension` all have the same shape.
  - `MachServices`: the same name as `CMIOExtension` → `CMIOExtensionMachServiceName` in the extension bundle's `Info.plist`
  - `LaunchEvents`: stream `com.apple.cmio.registerassistantservice.system-extensions.matching`, value `CMIOExtensionBundleIdentifier`
  - `UserName`, `GroupName`: `_cmiodalassistants`
  - There is no `RunAtLoad` and no `KeepAlive`. The job starts when someone looks for a camera.
- The plist of `com.apple.cmio.registerassistantservice` has that stream name under `PublishesEvents`. When this service fires the event,
  launchd starts the subscribed job, and the extension replies with its endpoint.
- The code that receives that reply was read (the disassembly is not in the repository). For the process that replied, it
  1. calls `SecCodeCheckValidity` **without a requirement**. It does not require a team ID or an Apple anchor.
  2. requires, if the extension is not one sysextd knows about, **`com.apple.private.cmio.extension.configuration`** in the signature's entitlements dictionary.
     The log message for when it is missing is also in there ("The executable is not signed with the … entitlement").
- On the sysextd path, this service validates the bundle separately (app group, designated requirement). Our path does not go through that code.
- The entitlements of the built-in UVC extension also include `com.apple.private.tcc.manager.check-by-audit-token = [kTCCServiceCamera]`. It appears to be what the extension
  uses to ask about a client's camera permission directly **(assumed)**, so it was added to ours as well.

So what is needed is (a) a LaunchDaemon of the same shape, (b) a bundle with a `CMIOExtension` dictionary, and (c) a signature that carries the two entitlements.
For (c), `avf/camera/sign-entitlements.py` was written. It replaces the linker's signature with an ad hoc signature that carries entitlements. No certificate is used.
The format was taken from XNU's `cs_blobs.h`, and the DER entitlements are byte for byte the same as what `codesign` writes for the same plist (the test compares them every time).
The CDHash is the same as the value `cdhash()` in `make-avf-boot.py` produces (checked with a file linked for arm64e).

### 3.3 Confidence and unknowns

Confidence is 60%. It rests on the 26.3 structure; only the experiment can answer the points below.

1. Whether 27.2 has the same structure (section 1, step 1).
2. Whether launchd attaches a job in `/Library/LaunchDaemons` to that event stream. No evidence was found that event stream subscriptions are restricted.
3. Whether the kernel (AMFI) accepts Apple-private entitlements in an ad hoc signature from the trust cache.
4. Whether the framework needs anything more inside the extension process (sandbox, container). The built-in extensions have sandbox exception entitlements and
   appear to enter the sandbox themselves. Ours runs without a sandbox.
5. Whether AF_VSOCK and IOSurface work under the `_cmiodalassistants` account.
6. Client side: whether the TCC prompt appears as usual when a Mac app sees this device, and whether the camera indicator (green dot) turns on.

### 3.4 If this path is blocked

- **Through sysextd**: `systemextensionsctl developer on` needs SIP to be off, and it only lets the extension live outside `/Applications`.
  Activation still has to be requested by the containing app with `OSSystemExtensionRequest` and allowed by the user in System Settings. Whether sysextd accepts an ad hoc
  signature without a team ID is unknown **(assumed: it does not; the validation for each extension category looks at the team and the app group)**.
- **Through DAL**: the place where the override value is stored must be found and written to the guest disk. The camera indicator goes off.

## 4. Frame transport

| | Frame | 30 fps | vsock cost (14 ms/MiB) | Share of 33.3 ms |
|---|---|---|---|---|
| 1280x720 NV12 | 1,382,400 B = 1.32 MiB | 39.6 MiB/s | 18.5 ms | 55% |
| 640x480 NV12 | 460,800 B = 0.44 MiB | 13.2 MiB/s | 6.2 ms | 18% |

**Raw NV12 was chosen.** 720p30 fits within the measured budget (about 70 MiB/s). There is no encoding or decoding, so neither side spends CPU on it,
and the guest has no hardware decoder. Android's `YUV_420_888` only has to be packed and sent as is, and macOS takes it directly as a `420f` pixel buffer.

- The margin is not generous. It uses more than half of the budget and shares the CPU with the display stream (guest→app). So the app **replaces a waiting frame with the
  new frame.** Even when the transport falls behind, the picture is never more than one frame late; only the frame rate drops.
- The device also offers a 640x480 format. If a Mac app picks it, the cost is a third.
- The app's log prints the actual cost every 300 frames (`… us a frame`). Around 18,500 us at 720p means it matches the calculation. Above 33,000,
  30 fps is not reached, and that is when JPEG comes in. Room for it is reserved in the wire format (`UXCAM_JPEG`, the `codecs` bits in hello). For now
  nothing sends it.
- Color: the Android camera gives full-range BT.601. The guest tags the pixel buffer with `420f` and the 601 matrix.

## 5. Design

```
macOS app (FaceTime, Photo Booth, browser)
  └ CoreMediaIO ── registerassistantservice ──(launch event)── launchd job dev.darwindroid.camera
      └ DarwinDroidCamera (extension, _cmiodalassistants)
          device "Tablet Camera", one stream: 1280x720, 640x480, 420f, 30 fps
          startStream → OPEN to the app      stopStream → CLOSE
          link thread: listens on vsock 5420. FRAME → copy into a pooled IOSurface pixel buffer → sample buffer → stream
          100 ms timer: a dark frame if no frame came for 0.5 seconds
app dev.darwindroid.app
  GuestCamera  "darwindroid-camera": connectVsock(5420), HELLO, reads OPEN/CLOSE
               "darwindroid-camera2": OPEN → check permission → Camera2(ImageReader YUV_420_888) → pack into NV12 → close on CLOSE
               "darwindroid-camera-send": sends the one waiting frame
```

- **Wire format** (`ddcam-wire.h`): a header (type, length) followed by the body, little endian. `HELLO` (the app first, the guest replies), `OPEN` (size, fps, codec,
  which camera), `CLOSE`, `FORMAT` (status and actual format), `FRAME` (sensor time, sequence number, picture). Short records are zero-filled and unknown types are
  skipped. A new connection replaces the previous one.
- **The camera is open only while a Mac app runs the stream**: between `OPEN` and `CLOSE`, and while the connection is alive. Android's
  camera indicator is on exactly then. Same as for the microphone.
- **Permission**: the app asks for `CAMERA` the first time the guest wants the camera (the way `GuestAudio` asks for `RECORD_AUDIO`). Meanwhile the guest
  is told through the status in `FORMAT`, and the app checks again every 0.5 seconds.
- **When there are no frames**: while there is no app, while permission is pending, or while another Android app has taken the camera, the extension produces 10 dark frames
  a second. The Mac app does not freeze and shows a black screen. The reason is logged in one line in `/tmp/ddcam.log`.
- **Time**: the guest stamps the host time at which a frame arrived. The tablet's sensor time travels in the record but is not used for now.
- **Orientation**: if the tablet is upside down (180 degrees), the app rotates the picture before sending. On devices with a sideways-mounted sensor (90/270 degrees), it does not rotate and logs it instead.
- **Background**: if `VmService` has the `CAMERA` permission, it also takes the camera type. Same rule as for the microphone. If Android refuses,
  it retries with only the microphone type, so the microphone is not lost because of the camera.
- **The extension starts when needed.** The app tries to connect every 2 seconds, so after a Mac app turns on the camera, the picture may stay dark for about 2 seconds before the first frame.

## 6. What was made

| File | Content |
|---|---|
| `avf/camera/ddcam-wire.h` | Wire records |
| `avf/camera/guest/ddcam-link.h` | The guest's connection code (listen, session, OPEN/CLOSE, reading frames). C, shared by the extension and the host test |
| `avf/camera/guest/DarwinDroidCamera.m` | Camera extension |
| `avf/camera/guest/DarwinDroidCamera.entitlements` | The two entitlements put into the signature |
| `avf/camera/guest/ddcam-ctl.m` | Console tool: `list` (is it registered), `grab [N]` (try receiving frames) |
| `avf/camera/sign-entitlements.py` | Replaces the linker signature with an ad hoc signature that carries entitlements. `--bundle` also seals Info.plist and an empty resource list |
| `avf/camera/bundle-plist.py` | Info.plist of the extension bundle |
| `avf/camera/build-guest.sh` | WSL build (compile, link, bundle, sign) |
| `avf/camera/stage-guest.py` | Installs into the disk image: bundle, `ddcam-ctl`, LaunchDaemon. `--run-at-load`, `--remove` |
| `avf/camera/test/` | Host test: `run-host-test.sh`, `CameraPeerTest.java`, `seccheck.c` |
| `avf/app/src/dev/darwindroid/app/CameraPeer.java` | The app's wire format and NV12 packing. Runs without Android, so the test uses it |
| `avf/app/src/dev/darwindroid/app/GuestCamera.java` | Camera2, permission, connection |

Changes to existing files:

- `MainActivity.java`: `startGuestCamera(Intent)` added next to `startGuestPower`, one call line in `onCreate`, one `camera` line in
  `handleExtras`, one `GuestCamera.stop()` line in `onDestroy`. `onRequestPermissionsResult` was not touched. It already
  calls `VmService.micUpgrade`, and that function now checks the camera too.
- `AndroidManifest.xml`: one set of `CAMERA`, `FOREGROUND_SERVICE_CAMERA` and `uses-feature` (not required), and `camera` in the service type.
- `VmService.java`: `cameraGranted`, a `camera` flag; `onStartCommand` tries the camera type first and, if that fails, follows the same order as before.
  The log message when only the microphone is present is the same as before.

Intent: `camera=front` (default), `camera=back`, `camera=0` (off). The port is fixed at 5420.

## 7. Compilation and tests (this Mac, macOS 26.3)

- `bash avf/app/build.sh`: **success**. No warnings from the new Java code.
- Guest code: **compiled and linked** against the CLT SDK with `clang -target arm64e-apple-macos14.0 -Werror` (`DarwinDroidCamera`,
  `ddcam-ctl`). Those arm64e files were signed and checked with `codesign -v --strict`. They were not run. `build-guest.sh` (WSL) was not
  run.
- `bash avf/camera/test/run-host-test.sh`: **PASS**. Also PASS with `SAN=-fsanitize=address,undefined` and with `SAN=-fsanitize=thread`.
  - The extension is built for this Mac (TCP on 127.0.0.1 instead of vsock, without the CoreMediaIO service) and run against the app's `CameraPeer`. 31 checks:
    6 NV12 packing cases (separate planes, Cb first, Cr first, each also at 180 degrees), hello, OPEN/CLOSE, the waiting-for-permission status, whether 30 720p frames become
    pixel buffers and sample buffers in order, refusal of frames of another size and of frames before approval, dark frames, skipping unknown records, format switching, connection replacement,
    malformed hello, overlong records, loopback speed.
  - Signing: whether `codesign` calls the signature valid, whether the DER entitlements match those of `codesign`, whether the stamped CDHash is right; and `seccheck` actually runs the signed
    process and asks it the questions the register service asks (`SecCodeCheckValidity`, the entitlements dictionary). This Mac does not run files with Apple-private
    entitlements, so this last step is done with `get-task-allow`.
  - arm64e compilation, format checks of the launchd job and the Info.plist.
- What the host test **cannot see**: the actual registration, the actual `sendSampleBuffer`, Mac apps, Camera2, vsock, the permission dialog, the foreground service.
  The loopback speed (several GiB/s) says nothing about vsock.

## 8. Full test procedure (after the first experiment passes)

App: install `out/darwindroid.apk` built with `bash avf/app/build.sh` and start the VM as usual. Logs: `adb logcat -s DarwinDroid | grep camera:`.

| # | Action | Expected | If not |
|---|---|---|---|
| 1 | Boot only | App: `camera: waiting for the guest on vsock port 5420, front camera`, `port 5420 not ready` once a minute (the extension is not up yet). The tablet's camera indicator is off | |
| 2 | Run Photo Booth in the guest | macOS asks for camera permission. "Tablet Camera" in the Camera menu. A black screen at first | If it is not in the menu, go to section 1 |
| 3 | (First time only) Android's camera permission dialog on the tablet | Once allowed, app: `camera: connected: protocol 1`, `the guest wants 1280x720 at 30 fps`, `open: front camera, 1280x720 at 30 fps ([30, 30]), sensor at N degrees, turning N`. Guest `/tmp/ddcam.log`: `the app connected`, `the tablet's camera: open, …`, `first frame from the tablet`. A picture in Photo Booth. The tablet's camera indicator is on | If the app shows `the camera did not open: …`, record that message. If the picture is upside down, record that together with the `turning` value |
| 4 | App log after 10 seconds | `300 frames sent, N replaced before they went, U us a frame, 1382400 bytes each`. U near 18,500, N small | If U is 33,000 or more or N is large, see section 4 (640x480 or JPEG). Also check whether the display fps dropped at that time |
| 5 | Quit Photo Booth | Guest: `stream stopped: N frames from the tablet (L lost before the guest, R refused), D dark`. App: `closed: …`. The tablet's camera indicator goes **off** | If the indicator stays on, that is a bug |
| 6 | A getUserMedia page in Safari, FaceTime | "Tablet Camera" in the device list, the picture appears | If the browser picks 640x480, the app log shows `the guest wants 640x480` |
| 7 | `am start … --es camera back` during a stream | The app reconnects and logs `open: back camera` | |
| 8 | Photo Booth after `--es camera 0` | Black screen. Guest log `no frames from the tablet (the app is not connected)`. The tablet's camera indicator is off | |
| 9 | Turn off the tablet screen or switch to another app during a stream | If logcat showed `foreground service: special use and microphone and camera` earlier, the picture keeps coming | If `the camera was taken away` appears, the camera type was not obtained. Bringing the app back to the front reopens the camera within 2 seconds |
| 10 | Guest console `ddcam-ctl grab 30` | `30 of 30 frames, 0 of them dark` | If `macOS refuses this process the camera`, the console shell has no TCC permission. The result in a GUI app is what counts |

## 9. Limits and unknowns

- **`GuestCamera.java` has never run.** It only compiles. The Camera2 sequence (open, session, repeating request), the plane layout on Samsung devices
  and the orientation calculation run for the first time on the tablet. The host test covers only the packing of the planes into NV12.
- The registration method is derived from the 26.3 structure (section 3.3).
- On devices with a sideways-mounted sensor, the picture comes out lying on its side. The rate is fixed at 30 fps, there is one device, and switching between front and back is done only by intent.
- There is no horizontal mirroring. Mac apps mirror their own previews.
- No workaround (such as the audio relay) was made for the case where the sandbox blocks vsock for `_cmiodalassistants`. If step 4 of section 1 shows it, it will be made then.
- `sign-entitlements.py` handles only thin 64-bit Mach-O files and signatures written by the linker. `--bundle` works only when the bundle holds nothing but Info.plist and the executable.

## Sources

- [If you can't use your camera or video output device after updating to macOS Sonoma 14.1 (Apple Support 108387)](https://support.apple.com/en-us/108387)
- [Core Media I/O (Apple Developer Documentation)](https://developer.apple.com/documentation/coremediaio.md)
- [How Sonoma 14.1 could stop your camera working (The Eclectic Light Company)](https://eclecticlight.co/2023/10/27/how-sonoma-14-1-could-stop-your-camera-working/)
- [Webcam Utility broken with MacOS 15 Sequoia (Canon forum)](https://community.usa.canon.com/t5/EOS-Webcam-Utility-Pro/Webcam-Utility-broken-with-MacOS-15-Sequoia/m-p/503509)
- On this Mac (macOS 26.3): `/System/Library/LaunchDaemons/com.apple.cmio.*.plist`, `com.apple.cameracaptured.plist` and
  `com.apple.cmio.registerassistantservice` in the CoreMediaIO framework

## Tablet result: first experiment passed (gp57, 2026-12-10, screen off)

| # | Result |
|---|---|
| 0 | `csrutil status`: **enabled** (SIP on). Registered anyway |
| 1 | 27.2's `com.apple.cmio.uvcassistantextension.plist` has the same shape as in 26.3: `com.apple.cmio.registerassistantservice.system-extensions.matching` in `LaunchEvents`, `MachServices`, `UserName`/`GroupName` `_cmiodalassistants`, `POSIXSpawnType Interactive` (27.2 also has `EnablePressuredExit`) |
| 2, 5 | Already `state = running` right after `launchctl bootstrap`. Taken to have been started by CoreMediaIO looking for devices after boot |
| 3 | `ddcam-ctl list`: `CoreMediaIO: 1 devices`, `33 "Tablet Camera"`, `AVFoundation: 1 cameras … 2 formats`, `Tablet Camera is registered`, exit 0. **Registering through a launchd job without sysextd works on macOS 27.2** |
| 4 | `/tmp/ddcam.log`: `Tablet Camera published: 1280x720 and 640x480 at 30 fps, port 5420`, several client connections, `the app connected: protocol 1, cameras front back`. App log `camera: connected: protocol 1` |
| 10 | `ddcam-ctl grab 30`: `macOS refuses this process the camera`. The console shell has no camera permission (TCC). As expected |

The installation was done at runtime (bundle into `/Library/Application Support/DarwinDroid/`, plist into `/Library/LaunchDaemons/`, `launchctl bootstrap`).
The CDHash is in the trust cache of boot-gp57.

Remaining (section 8):
- Whether pictures actually arrive. This needs the screen on, Photo Booth open, and the macOS and Android camera permissions allowed. No test was run that
  turns on the tablet camera remotely with the screen off, because it would film the tablet's surroundings.
- `pm grant … CAMERA` was run before the new APK was installed, so the permission did not stick, and the service had no camera type
  (`foreground service: special use and microphone`). When the app asks for the permission on screen, VmService gets the camera type again.
