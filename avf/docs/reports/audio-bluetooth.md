<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Guest sound and tablet Bluetooth: audio output, mouse and keyboard on macOS 27.2 (2026-12-07)

> This document is a copy of the project's working notes, cleaned up for publication.

Research and testing were done on the Mac only. The tablet, adb and WSL were not used. The plug-in was newly written from the public header `CoreAudio/AudioServerPlugIn.h`
only. No code from Apple sample code (NullAudio etc.) or from GPL projects (BlackHole etc.) was used, and no third-party code was brought in. All new files are
licensed BSD-2-Clause-Patent (SPDX header). Assumptions are marked **(assumed)**.

## Verdict

**Audio output is ready to test on the tablet.** All Mac host tests pass (section 4).
- Guest: the AudioServerPlugIn `DarwinDroidAudio.driver`. One device, "Tablet Audio", 48 kHz stereo float32. Volume and mute are supported, and their values persist across restarts.
- Transport: **vsock port 5200**. The guest listens, and the app connects every second. GPU is on 5100, and the network on 5300 ([network-bridge.md](network-bridge.md)).
- App: plays through `AudioTrack` (low latency, float). Android picks the route, so the sound follows the speaker and Bluetooth as they are.
- Latency on the speaker is estimated at about 60~75 ms (**assumed**, section 3). The app reports the value it measures to the guest, which applies it to the macOS device latency.
- It is fine if the sandbox blocks AF_VSOCK for the driver host. The plug-in then switches to `ddaudio-relay` (127.0.0.1 TCP → vsock) on its own.

**audiomxd should not be needed for output (assumed).** The HAL that loads the plug-in (`com.apple.audio.audiohald`) is inside coreaudiod. audiomxd handles
MediaExperience services such as routing, AudioSession and the volume controller, behind feature flags. Test with audiomxd off in the image, and turn it on only if the volume in the menu
bar does not work (section 5, section 8 step 7).

**The microphone was implemented on 2026-12-10.** The device is "Tablet Microphone". It is described in [audio-mic.md](audio-mic.md). Section 9 is the design as it was at the time.

**The mouse works without changing the kext.** The AVFInput kext already has absolute pointer ("tablet") and relative mouse reports. It was implemented by adding AVF's
`SingleTouch` and `Mouse` input devices in the app. Hover, right click, wheel, two-finger touchpad scrolling and relative movement with pointer capture are supported.
For the first test, turn it on with `--es pointer 1`. Only horizontal scrolling needs a kext change (section 10).

**On the keyboard, the scan codes of hardware keys go through unchanged.** Cmd, Option, Ctrl, the arrows, F11/F12 and Home/End/PgUp/PgDn all have HID usage values.
However, combinations that Android takes before the app never reach the guest (**assumed**): Meta+letter, Alt+Tab, Ctrl+Space and the language key. The tablet's volume
keys are no longer sent to the guest; they are left to Android's media volume (section 11).

---

## 1. Structure

```
macOS apps (afplay, say, Safari …)
  └ coreaudiod: HAL (com.apple.audio.audiohald)
      └ "Core Audio Driver (DarwinDroidAudio.driver)" (_coreaudiod, uid 202)
          IO thread (WriteMix): volume ramp → one record → SPSC ring 256 KiB (lock-free) → Mach semaphore
          send thread (real-time policy): ring → writev → AF_VSOCK 5200 listen
                                     └ if the sandbox gives EPERM: TCP 127.0.0.1:5200 → ddaudio-relay (LaunchDaemon) → AF_VSOCK 5200
app dev.darwindroid.app
  GuestAudio "darwindroid-audio-net": VmRunner.connectVsock(5200), every second → AudioPeer.Session (HELLO/APP_HELLO, reads records)
  AudioPeer.Jitter: target 40 ms (grows by 20 ms when it runs empty because the guest is late, up to 200 ms; shrinks by 10 ms after 60 quiet seconds), clock difference resampled within ±0.2% (Catmull-Rom)
  GuestAudio "darwindroid-audio-out" (URGENT_AUDIO): AudioTrack float, low latency, USAGE_MEDIA → speaker / Bluetooth / wired
  latency report: AudioTrack pipeline (getTimestamp) + jitter target → LATENCY record → the plug-in changes the device latency
```

- The plug-in never blocks on the IO thread. When the ring is full, it drops only that record and counts it. Only the send thread touches the socket.
- Without the app, the plug-in discards the sound. Playback on the macOS side proceeds as usual.
- Clock: the guest's HAL clock (`mach_absolute_time`, period 16384 frames) is the reference. The app makes up the difference from the tablet's DAC clock through the playback rate.

## 2. Wire format (`avf/audio/ddaudio-wire.h`)

Every record is a 16-byte header (LE `u32 type, u32 length, u64 value`) followed by a body of `length` bytes.

| Type | Direction | value | Body |
|---|---|---|---|
| `UXAH` HELLO | guest → app | guest mach tick/s | `version 1, rate 48000, channels 2, format 1(f32), flags, period 16384` (24 B). flags: 1 through the relay, 2 playing |
| `UXAh` APP_HELLO | app → guest | 0 | `version, flags` (8 B) |
| `UXAS` START | guest → app | 0 | None. IO started (or was already playing at connect time) |
| `UXAX` STOP | guest → app | Sample time of the last sample | None. The app plays everything left and stops |
| `UXAP` PCM | guest → app | Sample time of the first frame | f32 stereo interleaved, volume applied |
| `UXAL` LATENCY | app → guest | Frames | None. Only when the latency changes by more than 10 ms |
| `UXAi` / `UXAI` / `UXAM` | both | | Microphone ([audio-mic.md](audio-mic.md) section 3) |

- If there is a gap in the sample time (100 ms or less), the app fills it with silence. If the gap is larger or goes backward, it refills from the start.
- If the protocol version or the format differs, the app disconnects and writes the reason in the status line.

## 3. Latency budget (speaker)

| Segment | Value | Reason |
|---|---|---|
| HAL IO buffer | about 10.7 ms | Client default of 512 frames **(assumed)** |
| Ring + vsock | around 1 ms | The send thread wakes for each record. 0 drops in the host test |
| App jitter buffer | starts at 40 ms | Changed with `--es audiolatency MS` (10~500). Grows when the guest sends late and it runs empty (up to 200 ms; in YouTube playback in gp45d, 40 ms ran empty about twice a second) |
| AudioTrack pipeline | 10~20 ms | Low-latency path, buffer of 3 bursts. Grows by 1 burst on each underrun **(assumed)** |
| Total | **about 60~75 ms** | The app's `audio: latency …` line shows the real value |

- Bluetooth A2DP adds 150~250 ms of codec latency. We cannot reduce it. However, `getTimestamp` includes this latency, so macOS knows the device latency,
  and video players can keep sound and picture in sync **(assumed)**.
- The jitter target can be lowered to 20 ms. If the sound breaks up while the guest vCPUs are busy, raise it again.

## 4. Mac host test (`avf/audio/test/run-host-test.sh`)

```sh
bash avf/audio/test/run-host-test.sh            # last line "run-host-test: PASS"
```

The plug-in is built as a bundle for this Mac with `-DDDAUDIO_TCP` (127.0.0.1 TCP instead of vsock). `hal-harness.c` loads it through CFPlugIn the way coreaudiod's driver host
does, and mimics the HAL calls. The peer is the app's `AudioPeer.java` as it is. Neither root nor coreaudiod is used.

| Phase | Content | Result |
|---|---|---|
| 1. Ring | `ring-test.c`: edge cases (exactly full, wrap, two-piece peek, discard). Two threads for 2 seconds, records of random size, ThreadSanitizer | About 3.5 million records checked, PASS, no TSan warnings |
| 2. Jitter (offline) | Clock difference −500/0/+500 ppm, arrival jitter 15 ms, simulated 60 seconds | Playback ratio +498/+3/−492 ppm (target ±500), 0 underruns, 0 clicks, 0 drops. Gap, overlap, rewind, burst and STOP drain checks PASS |
| 3. Direct connection | Object model (dozens of properties, volume dB conversion, save/restore 0.9 → 0.7079, mute). IO for 5.5 seconds: phase and channel order of every frame of a 1 kHz tone, volume 1 → 0.25 → mute → unmute, 512 frames skipped, latency reconfiguration (LATENCY 4800 → StopIO/Perform/StartIO), IO stop/resume, a second session (connecting while playing) | 522 records, 0 phase errors, 0 volume jumps, gaps [512], 2 sessions, 0 drops. PASS |
| 4. Through the relay | The plug-in is forced onto the sandbox fallback path. The relay is started 2 seconds late, so retries are exercised too | Same numbers as 3, `transport relay`. PASS |
| 5. arm64e | The three guest files compiled with `-target arm64e-apple-macos14.0 -Wall -Wextra -Werror -fvisibility=hidden` | 0 warnings. Linking with Xcode ld shows `_DarwinDroidAudio_Create` as the only exported symbol |

- The app APK also builds on the Mac (`avf/app/build.sh`). The only warnings are the existing deprecated API notes for GuestInput.
- During testing, the jitter control loop was found to be slow, with a time constant of 20 seconds. It was cut to 10 seconds (divisor 960000 → 480000). With a 100 ppm difference it settles 1 ms
  above the target.

## 5. Sandbox and audiomxd

**Checked on this Mac (macOS 26.3.1)**

| Item | Detail |
|---|---|
| HAL | `com.apple.audio.audiohald` in the MachServices of `com.apple.audio.coreaudiod.plist`. User `_coreaudiod` |
| Third-party drivers | Run not in coreaudiod but in the `Core Audio Driver (NAME.driver)` process (uid 202 `_coreaudiod`). XPC service `com.apple.audio.Core-Audio-Driver-Service.helper`. Outside the sandbox on 26.3 |
| coreaudiod sandbox | `network*` is allowed, `system-socket` is denied. An AF_VSOCK `socket()` falls under `system-socket` and gets EPERM |
| audiomxd | User `_audiomxd`. `com.apple.audio.AudioSession` (SmartRoutingMacOS), `com.apple.coremedia.volumecontroller.xpc`, routing/endpoint services (MoveMXRoutingToAudiomxdOnMac), `com.apple.audio.SystemSoundServer-OSX` (sss_in_audiomxd) etc. All conditional on feature flags |

- If the driver host is also outside the sandbox in the 27.2 guest, the plug-in opens vsock directly. If it is inside, the plug-in goes through the relay. One line in the boot log tells which (section 8, step 1).
- `AudioServerPlugIn_Network = true` was put in the Info.plist. 127.0.0.1 TCP is allowed even inside the sandbox **(assumed, based on the 26.3 profile)**.

**Is audiomxd needed**
- `afplay`, `say`, app playback: AudioQueue/AudioUnit → audiohald. This should work without audiomxd **(assumed)**.
- System alert sounds, the volume in the menu bar and Control Center, the volume key OSD: depending on feature flags, SystemSoundServer and volumecontroller may live in
  audiomxd. If these do not work, turn audiomxd on **(assumed)**.
- Bluetooth retries: the README's diagnosis is that it retries "when no user is logged in". Now the GUI comes up, so this may differ. Turn it on and measure
  the CPU. If it still spins, turn off the guest's Bluetooth power state (section 8, step 7). The guest has no real Bluetooth device; Bluetooth for sound is handled by the tablet.

**Plan C (not implemented): a kernel exemption.** Only for the case where even the relay does not work. The same approach as `avf/patches/xnu-12377/0005`: add one more condition to
`avf_vsock_exempt()` in `security/mac_socket.c`. If the boot argument `avf-audio-vsock` (a nonzero value) is present and the credential's effective uid is 202 (`_coreaudiod`),
`mac_socket_check_*` passes for PF_VSOCK sockets. Other sockets, other processes and boots without the argument are unchanged. The kernel collection must be rebuilt,
so this is separate work on the kernel side.

## 6. Files

| File | Content |
|---|---|
| `avf/audio/ddaudio-wire.h` | Wire format (section 2). Port 5200 |
| `avf/audio/guest/DarwinDroidAudio.c` | AudioServerPlugIn. 5 objects (plug-in, device, output stream, volume, mute). Ring, send thread, direct/relay transport, applying LATENCY |
| `avf/audio/guest/ddaudio-ring.h` | Single-producer/single-consumer byte ring (64-bit positions, acquire/release) |
| `avf/audio/guest/ddaudio-relay.c` | Relays 127.0.0.1:PORT → vsock PORT. Holds the plug-in's first byte until the app arrives |
| `avf/audio/guest/ddaudio-ctl.c` | CoreAudio tool for the console: device list, status, `default`, `volume`, `mute` |
| `avf/audio/driver-plist.py` | Driver Info.plist (factory UUID, AudioServerPlugIn type, `DarwinDroidAudioPort`) |
| `avf/audio/build-guest.sh` | WSL build → `$WS/out/avf-audio/guest/` |
| `avf/audio/stage-guest.py` | Copies onto the Data volume, relay LaunchDaemon, `--remove` |
| `avf/audio/test/*` | The tests of section 4 (`run-host-test.sh`, `ring-test.c`, `hal-harness.c`, `AudioPeerTest.java`) |
| `avf/app/src/dev/darwindroid/app/AudioPeer.java` | App-side receiver and jitter buffer (pure Java, the same code as in the host test) |
| `avf/app/src/dev/darwindroid/app/GuestAudio.java` | vsock connection, AudioTrack, logging of route, latency and statistics |
| `avf/app/src/dev/darwindroid/app/GuestPointer.java` | Mouse/touchpad → SingleTouch (absolute) and Mouse (relative) devices (section 10) |
| `MainActivity.java` | `startGuestAudio` (extras `audio`, `audiolatency`), `GuestAudio.stop()` in `onDestroy`, the `pointer` extra, the "Mouse" button on the bar, one touch listener line |
| `GuestInput.java` | `addPointer` (adds to the device list), volume keys go to Android, language key → Ctrl+Space, one logcat line when there is no key to send |
| `avf/app/stubs/…/InputDevice.java` | `SingleTouch` and `Mouse` added to the compile stub |

## 7. Build and deploy

**1. WSL (user builder).** After syncing the avf tree to `/opt/darwindroid/avf` as usual, run the following.

```sh
bash /opt/darwindroid/avf/audio/build-guest.sh
# → "/opt/darwindroid/macOS-DroidVM/out/avf-audio/guest: DarwinDroidAudio.driver ddaudio-relay ddaudio-ctl (port 5200)"
```

- It builds with `-Werror`. A single warning stops the build.
- Only the three Mach-O files are in `guest/`; the object files are in `obj/`. So a single `--gpu-bundle …/guest` brings in all three CDHashes.
- To change the port, build with `PORT=N`, and pass `--port N` to the deploy and `--es audio N` to the app.

**2. WSL, deploy (with the VM stopped).** Add two values to the usual redeploy. If `EXTRA_STAGE` or `--gpu-bundle` is already in use, append to it.

```sh
EXTRA_STAGE='python3 /opt/darwindroid/avf/audio/stage-guest.py /opt/darwindroid/macOS-DroidVM/out/avf-audio/guest macos-stage.img'
BOOT_ARGS='… --gpu-bundle /opt/darwindroid/macOS-DroidVM/out/avf-audio/guest'
```

- Output: `DarwinDroidAudio.driver: /Library/Audio/Plug-Ins/HAL/DarwinDroidAudio.driver (port 5200)`, `ddaudio-ctl: /usr/local/bin/ddaudio-ctl`,
  `ddaudio-relay: /usr/local/libexec/ddaudio-relay, LaunchDaemon /Library/LaunchDaemons/dev.darwindroid.audio-relay.plist`.
- Everything is owned by root; directories and executables are 755, the rest 644. The relay runs as `nobody` with KeepAlive. While the plug-in is not using it,
  it only waits on 127.0.0.1.
- Rebuilding changes the CDHashes. Redo both phases.
- To remove it: `EXTRA_STAGE='python3 /opt/darwindroid/avf/audio/stage-guest.py --remove macos-stage.img'`. Or on the guest console,
  `rm -rf /Library/Audio/Plug-Ins/HAL/DarwinDroidAudio.driver; killall coreaudiod`.

**3. Mac, APK.**

```sh
avf/app/build.sh            # → avf/out/darwindroid.apk
```

**4. Tablet.** Install it and start the VM as usual. Sound is on by default (port 5200). The mouse is turned on with an extra, only for the first test.

```sh
am start -n dev.darwindroid.app/.MainActivity … --es pointer 1
```

| extra | Default | Meaning |
|---|---|---|
| `audio` | `5200` | vsock port. `0` turns sound off. Sending it again while the VM is up reconnects |
| `audiolatency` | `40` | Jitter target (ms, 10~500) |
| `pointer` | None (off) | `1` adds the SingleTouch and Mouse devices when the VM is created. Read only when the VM is created |

## 8. Tablet test plan

Guest commands are typed into the console shell (root). They can also be sent with `--es console 'COMMAND\r'`. App-side lines are read with the following.

```sh
logcat -v time -s DarwinDroid:V AndroidRuntime:E | grep -E 'audio:|pointer|input:'
run-as dev.darwindroid.app cat files/audio.txt
```

Plug-in lines may appear on the console as `fd2: pid N …: DarwinDroidAudio: …`. If the driver host's stderr does not reach the console, read them in the guest.

```sh
log show --last 5m --style compact --predicate 'subsystem == "dev.darwindroid.audio"' | tail -20
```

| # | Action | Line that decides PASS | If it fails |
|---|---|---|---|
| 1 | Boot | Guest: `DarwinDroidAudio: Tablet Audio ready: 48000 Hz stereo float32, port 5200, volume 0.75, pid N`, followed by `DarwinDroidAudio: listening on vsock port 5200 for the app` or `DarwinDroidAudio: AF_VSOCK refused by the sandbox (Operation not permitted): using ddaudio-relay on 127.0.0.1:5200`. App: `audio: connected: protocol 1, 48000 Hz, 2 ch, format 1, period 16384, direct vsock` (or `, through ddaudio-relay`). Also shown in the status line | If there is no ready line: `ls /Library/Audio/Plug-Ins/HAL`, the trust cache (`--gpu-bundle`). If no connection follows the relay line, `launchctl print system/dev.darwindroid.audio-relay` |
| 2 | `ddaudio-ctl` | `output N: "Tablet Audio" (dev.darwindroid.audio.output) [default] [system]`, `Tablet Audio: device N, default, system output, running 0, 48000 Hz, volume 0.75, mute 0, latency 2400 frames (50.0 ms)` | If `not default`, run `ddaudio-ctl default` and try again |
| 3 | `afplay /System/Library/Sounds/Glass.aiff` | Heard from the speaker. App: `audio: route: speaker …`, `audio: latency NN.N ms (jitter buffer 40.0, output N.N) on speaker` (under 100 ms). `ddaudio-ctl` again → the latency has changed to the app's value. Guest: `DarwinDroidAudio: device latency now N frames` | If it is connected but nothing is heard, check the app line `output: AudioTrack …` and the `fill … underruns …` statistics |
| 4 | `say hello` | Heard | If the speech service does not start from the root console, `say -o /tmp/hello.aiff hello && afplay /tmp/hello.aiff`. Also `say hello` in Terminal in the GUI |
| 5 | Volume and mute | `osascript -e 'set volume output volume 25'` → quieter, and `ddaudio-ctl` shows `volume 0.25`. `osascript -e 'set volume with output muted'` → silent, `mute 1`. `… without output muted` → back. Check that the Sound slider in Control Center agrees | If osascript works but the menu bar does not, step 7 (audiomxd) |
| 6 | Restart | `killall coreaudiod` → `volume 0.25` in the guest's ready line (saved), app `audio: session ended after …`, then `audio: connected: …` within 2 seconds, `afplay` works again. App side: `am start -n dev.darwindroid.app/.MainActivity --es audio 0` → guest `session N: ended`, `--es audio 5200` → `session N+1: app connected` | |
| 7 | audiomxd (optional) | Do 1~6 first with it off. Only if the menu bar volume or the alert sound (`osascript -e beep`) does not work: `launchctl enable system/com.apple.audiomxd; launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.audiomxd.plist`, after 1 minute `top -l 2 -o cpu -n 5 -stats pid,command,cpu \| tail -6`. PASS if audiomxd is under 20% | If it is high, `defaults write /Library/Preferences/com.apple.Bluetooth ControllerPowerState -int 0; killall bluetoothd`, then measure again. To revert: `launchctl bootout system/com.apple.audiomxd; launchctl disable system/com.apple.audiomxd` |
| 8 | Bluetooth | Connect Bluetooth earphones to the tablet while sound is playing → app `audio: route: Bluetooth A2DP "NAME"`, the sound moves over, the latency line appears again (including the Bluetooth latency) | |
| 9 | Long run | `while :; do afplay /System/Library/Sounds/Submarine.aiff; done` (10 minutes, stop with the Ctrl-C button). The app's statistics every 10 seconds: `fill … ratio ±N ppm, underruns 0 …` | If underruns grow, try again with `--es audiolatency 80` |
| 10 | Volume keys | The volume keys on the side of the tablet → Android's volume panel appears and the level of the guest's sound changes. Nothing goes to the guest | |

What only the tablet can show:
- Whether the 27.2 driver host is sandboxed (direct vsock or relay), and whether coreaudiod accepts a linker-signed plug-in through the trust cache.
- Whether the menu bar volume and alert sounds work without audiomxd, and whether Bluetooth retries spin when it is on.
- The real latency, breakups while the guest vCPUs are busy (dragging windows, glass effects), the real difference (ppm) between the tablet DAC and the guest clock.
- Bluetooth route switching and the latency report at that moment.

## 9. Microphone design (not implemented)

> Implemented on 2026-12-10. The actual design is in [audio-mic.md](audio-mic.md). Unlike the table below, input is a separate device, resampling is done by the guest,
> and there is no input volume control.

| Part | Design |
|---|---|
| Wire format | Add 4 "input capable" to the HELLO flags. `UXAi` (guest → app): input IO start/stop, value = start sample time. `UXAI` (app → guest): PCM, value = guest sample time, 48 kHz mono f32 |
| Plug-in | One input stream on the same device (object 6, input scope), input volume/mute controls. The send thread puts the `UXAI` records it reads into a second SPSC ring, and `DoIOOperation(ReadInput)` takes them out. Silence if empty |
| App | `RECORD_AUDIO` permission (asked at runtime). `AudioRecord` (VOICE_COMMUNICATION, 48 kHz, float, low latency) is opened only when the guest starts input, so Android's microphone indicator is on only then. Input is resampled to the guest clock, the reverse of output (the same Jitter method) |
| Privacy | macOS apps get microphone permission through TCC as usual. On the tablet side, Android's permission and indicator |
| Cost | 2~3 days **(assumed)**. Best done after the tablet test of the output is finished |

## 10. Mouse and trackpad

**Conclusion: it can be added to the same input path without changing the kext. It is implemented in the app and turned on with `--es pointer 1`.**

| Evidence | Detail |
|---|---|
| AVF | The `InputDevice` union has `SingleTouch` (pfd, width, height, name) and `Mouse` (pfd). These kinds are older than the `MultiTouch` the app already uses |
| AVFInput kext (read only) | Classifies devices by their virtio-input configuration: with MT axes, touch; with only `ABS_X/ABS_Y`, "tablet" (absolute X/Y, three buttons, wheel); with `REL_X/REL_Y`, "mouse" (boot mouse). Buttons `BTN_LEFT/RIGHT/MIDDLE` and the wheel `REL_WHEEL` are accepted on every pointer except touch |
| PCI order | Two more devices push the vsock slot after them further back. All drivers on this bus poll and find their slot by scanning, so this has no effect |

**App behavior (`GuestPointer.java`)**
- Absolute pointer (SingleTouch "darwindroid pointer"): sends the position of `SOURCE_MOUSE` events in guest pixels. Hover moves without buttons, and only buttons that changed are
  sent, as `BTN_*`. `AXIS_VSCROLL` of `ACTION_SCROLL` is sent as `REL_WHEEL`. Over the VM screen, the Android arrow is hidden; macOS draws its own cursor.
- A two-finger swipe on the touchpad (`CLASSIFICATION_TWO_FINGER_SWIPE`) gives one wheel notch per 24 px of finger travel. The direction matches the Mac default (natural scrolling).
- AVFInput does not send a tablet report that is identical to the previous one. So an extra empty frame is sent after each wheel notch, so that two identical notches in a row both get through.
- Relative movement: the "Mouse" button on the bar turns pointer capture on and off. When it is on, movement from `SOURCE_MOUSE_RELATIVE` is sent to the Mouse device as `REL_X/REL_Y`.
  macOS applies acceleration, and the pointer can be pushed past the screen edge. Touch keeps working, so press the button again to turn capture off. The bar opens with "≡" at the left edge.

**What needs a kext change (not done this time)**
- Horizontal scrolling: add a Consumer page AC Pan (0x0C/0x0238) field to the report descriptors of AVFInput's tablet and mouse. Take `REL_HWHEEL` (0x06) and put it into that
  field. The app then only has to send `AXIS_HSCROLL` and the swipe's X as `REL_HWHEEL` (a few lines).
- Smooth pixel scrolling, pinch, three-finger gestures: wheel notches cannot do these. They need a multitouch trackpad HID like the Magic Trackpad. Extending AVFInput's
  touchscreen path (AppleMultitouchDriver) to a trackpad kind is a big job.

**Lines to check on the tablet**

| Check | Line |
|---|---|
| Devices | Console `AVFInput: function N: tablet, x 0+1281, y 0+801`, `AVFInput: function M: mouse, …`, `AVFInput: 4 device(s) of 4 virtio-input function(s)` |
| Events | App `pointer: first event to the VM`, console `AVFInput: tablet report 1: …` (the first 20) |
| Behavior | The macOS cursor follows on hover, the right-click menu on the desktop, wheel and two-finger scrolling in Finder/Safari, relative movement after the "Mouse" button |

- If the devices do not appear or the VM does not start, starting without the `pointer` extra behaves as before. If the test passes, the default will be changed to on.
- That crosvm also passes on events the device did not declare (SingleTouch's `BTN_RIGHT`, `REL_WHEEL`) is **(assumed)**. If only right click or the wheel fails, this is the reason.
- If One UI has a setting that turns the right mouse button into "Back", BACK reaches the app and the VM screen may close **(assumed)**. In that case, set the secondary button to
  right click in the mouse settings. During pointer capture, buttons arrive unchanged.

## 11. Keyboard

| Key | Hardware keyboard (scan code) | AVFInput HID | Verdict |
|---|---|---|---|
| Cmd / Option / Ctrl / Shift | 125·126 / 56·100 / 29·97 / 42·54 | 0xE3·E7 / E2·E6 / E0·E4 / E1·E5 | Goes through. Meta = Cmd, Alt = Option |
| Arrows | 103 108 105 106 | 0x52 51 50 4F | Goes through |
| F1~F12 | 59~68, 87, 88 | 0x3A~0x45 | Goes through (F11 = Show Desktop) |
| Home / End / PgUp / PgDn / Del | 102 107 104 109 111 | 0x4A 4D 4B 4E 4C | Goes through |
| Volume keys | 114 115 113 | — | **Changed**: left to Android's media volume (the level of the guest's sound) |
| Language key | Taken by Android as `KEYCODE_LANGUAGE_SWITCH` **(assumed)** | — | If it reaches the app, it is sent as Ctrl+Space. If not, there is no logcat line at all |

- The soft keyboard (no scan codes) also maps the keys above through the key code table. A key that is not in that table now leaves one logcat line:
  `input: no guest key for KEYCODE_… (scan code N)`.
- Only scan codes below 256 are sent as they are. AVFInput's keyboard report has no HID usage values for the Linux codes above that.
- **Combinations that Android takes first (assumed, to be checked on the tablet):** app shortcuts such as Meta+B/C/E/K/M/P/S, Meta+Tab, Alt+Tab, Ctrl+Space (keyboard
  layout switch), the language key. This means that macOS's Cmd+C/S/P can launch Android apps. No public API was found that lets the app receive these. There are two workarounds.
  - macOS System Settings > Keyboard > Modifier Keys: for "AVF Keyboard", set Option to Command (Alt+C = Cmd+C).
  - Switch input sources with Caps Lock ("Use the Caps Lock key to switch to and from ABC" in the input source settings).
- What to check on the tablet: Cmd+C/V/Z, Cmd+Space, Option+arrows, Ctrl+A/E, F11, Home/End/PgUp/PgDn and the language key in TextEdit. Note what each key
  did in the guest and what Android did instead, and fix the mapping table.

## 12. Open source check

- All new files are SPDX BSD-2-Clause-Patent. No code was brought in, so there is no notice to add to the APK.
- Apple material: only the public SDK headers are used, for compilation. Only our own binaries go into the image.
- The files and the report contain no personal paths, LAN addresses or task IDs. The only paths follow the repository's WSL convention (`/opt/darwindroid/…`).
