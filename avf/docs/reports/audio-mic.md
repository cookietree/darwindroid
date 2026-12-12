<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Guest microphone input: the tablet microphone as "Tablet Microphone" in macOS (2026-12-10)

> This document is a copy of the project's working notes, cleaned up for publication.

Implementation and testing were done on the Mac only. The tablet, adb and WSL were not used. The plug-in was written from the public header `CoreAudio/AudioServerPlugIn.h`
only, and no third-party code was brought in. New files are licensed BSD-2-Clause-Patent (SPDX header). Assumptions are marked **(assumed)**.
The output-side design is in [audio-bluetooth.md](audio-bluetooth.md).

## Verdict

**Ready to test on the tablet.** All Mac host tests pass (section 6). What can only be learned on the tablet is collected in section 8.

- Guest: the same plug-in (`DarwinDroidAudio.driver`) gets a second device, **"Tablet Microphone"** (48 kHz, mono, float32).
- Transport: three record types were added to the existing session (vsock 5200). There is no new port. The relay and the deploy scripts are unchanged.
- App: `AudioRecord` is open only while the guest runs input IO. Android's microphone indicator is on only while a Mac app is recording.
- Clock difference: the guest-side ring buffer watches its fill level and resamples (±0.5%). On overflow it drops, and when empty it produces silence. The counters appear in `ddaudio-ctl`.
- Old app with new guest, and new app with old guest: in both cases output works as before (section 3, confirmed by tests).

## 1. Structure

```
macOS apps (Voice Memos, Zoom, Safari, QuickTime …)
  └ coreaudiod: HAL
      └ DarwinDroidAudio.driver
          device 2 "Tablet Audio"       output stream 3, volume 4, mute 5   (same as before)
          device 6 "Tablet Microphone"  input stream 7 (mono f32)
            StartIO(6) → the send thread sends MIC 1        StopIO(6) → MIC 0
            receive thread (per session, real-time policy): MIC_PCM → ddaudio-mic.h ring (SPSC, lock-free, 0.68 s)
            IO thread ReadInput: ring → resampling (Catmull-Rom) → HAL buffer. Silence if empty
app dev.darwindroid.app
  AudioPeer.Session: MIC record → Events.onMic(true/false), sendMicState, sendMic
  GuestAudio "darwindroid-audio-mic": onMic(true) → check permission → AudioRecord(VOICE_COMMUNICATION, 48 kHz mono 16-bit)
                                 → read 10 ms (480 frames) at a time, convert to float, MIC_PCM → release on onMic(false)
```

- The IO thread never blocks. It only takes from the ring. Only the send thread and the receive thread touch the socket.
- The receive thread is new. Before, the send thread scanned the app's records every 50 ms, but microphone frames must go into the ring as soon as
  they arrive. The app's LATENCY records are now also received by this thread. When a session ends, the send thread calls `shutdown` and joins it. The receive socket has
  a 1-second timeout, so the thread ends within 1 second even if `shutdown` cannot wake `recv`.
- With no app or an old app, the device stays and gives silence. Recording on the macOS side proceeds as usual.

## 2. Design decisions

### 2.1 A second device, not an input stream on the same device

**"Tablet Microphone" was made a separate device.** The reasons are as follows.

| Reason | Detail |
|---|---|
| An honest microphone indicator | `StartIO`/`StopIO` in AudioServerPlugIn are per device. They do not tell the direction. With an input stream on "Tablet Audio", merely playing sound would start device IO, and each time the tablet microphone would have to be opened, or the direction guessed from whether `ReadInput` calls arrive. With a separate device, `StartIO(6)` means exactly "someone is recording" |
| Recording does not break | When the app reports latency, the output device requests a configuration change. The HAL then stops and restarts device IO. With a single device, recording would break every time the Bluetooth route changes. The host test covers this case (the input tone continues during output reconfiguration) |
| The same shape as a real Mac | A Mac's built-in microphone and speakers are separate devices too. Zoom, Safari and voice processing (VPIO) all assume this shape |
| The output path stays untouched | The object model of the output device confirmed on the tablet (stream list, scopes, controls) stays as it is |

- Both devices count the same `mach_absolute_time`. So both report the same clock domain (`'DDAc'`). Before, the output device reported 0 (unknown).
  This means coreaudiod does not need drift correction when it combines the two (the VPIO aggregate) **(the effect is assumed)**.
- No input volume or mute controls were made. Android's voice processing (AGC) sets the level. The input level slider in System Settings will probably look disabled **(assumed)**.

### 2.2 Format, latency, safety offset

| Item | Value | Reason |
|---|---|---|
| Format | 48 kHz, mono, float32 | Android `VOICE_COMMUNICATION` capture is mono. The app reads 16-bit samples (the format every device guarantees), converts them to float and sends them |
| Device latency (input scope) | 2880 frames (60 ms), fixed | Ring target 40 ms + the app's capture path of about 20 ms **(assumed)**. Why fixed: changing the latency needs a configuration change, and that breaks recording |
| safety offset | 0 | `ReadInput` fills from the ring at the time of the call. There is no hardware buffer that needs room past the timestamp. What the ring holds is included in the latency |
| Stream latency | 0 | Same as the output stream |
| zero time stamp period | 16384 frames | Same as the output device. Each device has its own anchor time (its own StartIO time) |

Real latency budget **(assumed)**: AudioRecord about 20 ms + 10 ms read unit + vsock around 1 ms + ring 40 ms (up to 200 ms if data arrives late) + HAL IO buffer about 11 ms = **about 80 ms**.

### 2.3 The existing session, not a new port

Records were added to the same connection. The reasons are as follows.
- The relay (`ddaudio-relay`) carries bytes unchanged in both directions, so **there is nothing to fix**. A new port would need a second pair in the relay, LaunchDaemon
  arguments and a second connection loop in the app.
- There is one session lifetime. When coreaudiod restarts or the app reconnects, output and input are cleaned up together.
- Bandwidth is not a problem. Input is 192 kB/s, in the opposite direction from output (384 kB/s).

## 3. Wire format (`avf/audio/ddaudio-wire.h`)

The record header is the same as before (LE `u32 type, u32 length, u64 value`). Only the additions are listed.

| Type | Direction | value | Body |
|---|---|---|---|
| `UXAi` MIC | guest → app | 1: start input IO (open the microphone), 0: stop (close it) | None. Sent only if the app announced `UXA_APP_INPUT` |
| `UXAI` MIC_PCM | app → guest | Number of frames captured since the microphone was opened, up to this record (from 0 on each open) | f32 mono, at most 4096 frames (the app sends 480 at a time). Only if the guest announced `UXA_HELLO_INPUT` |
| `UXAM` MIC_STATE | app → guest | 0 closed, 1 recording, 2 no RECORD_AUDIO permission, 3 open failed, 4 turned off in the app (`mic=0`) | None. For the guest log and `ddaudio-ctl`. 1 also means that the MIC_PCM position starts again from 0 |

Changes to HELLO:

| Field | Change |
|---|---|
| Guest HELLO `flags` | 4 = `UXA_HELLO_INPUT` (it has a microphone device and accepts MIC_STATE/MIC_PCM) |
| `u32 reserved` at the end of the guest HELLO | `u16 input_channels` (1) + `u16 reserved`. The size stays 24 bytes |
| App APP_HELLO `flags` | 1 = `UXA_APP_INPUT` (it can record) |

**The version was not bumped; flags extend the protocol instead.** The `version` in both HELLOs is still 1. Apps from before the microphone disconnect if the version is
not 1, so bumping the version would make old apps lose output as well.

| Combination | Behavior | Checked by |
|---|---|---|
| Old app + new guest | The app's flags are 0, so the guest sends no MIC. The input device is silent. Output as before | Host test `old` (section 6) |
| New app + old guest | The guest HELLO has no `UXA_HELLO_INPUT`, so the app sends neither MIC_STATE nor MIC_PCM. This is required, because an old guest drops the session when it receives a record of more than 240 bytes from the app | `AudioPeerTest offline` (only the 24-byte APP_HELLO goes to a fake old guest) |
| New app + new guest | The microphone works | Host tests `direct`, `relay` |

- Old apps skip unknown records, and the new guest's receive thread also skips unknown records (bodies up to 131072 bytes).
- If the position jumps forward (the app lost frames), the guest fills up to 100 ms with silence to keep time. Larger jumps, or jumps backward, are taken as they are and counted (`jumps`).

## 4. Clock difference and jitter (`avf/audio/guest/ddaudio-mic.h`)

The tablet's capture clock and the guest's sample clock differ. The app's records also sometimes arrive in bunches. What the app's `AudioPeer.Jitter` does for output,
the guest does for input, because the reader (the HAL) runs on the guest's clock.

| Part | Behavior |
|---|---|
| Ring | Mono float, 32768 frames (0.68 s). The producer is the receive thread, the consumer is the IO thread. Positions are 64-bit atomics, no locks |
| Fill control | Silence until the ring fills to the target (40 ms). After that, read ratio = 1 + (smoothed fill − target) / 480000, within ±0.5%. 1 ms above the target reads 100 ppm faster (loop of about 10 seconds). Catmull-Rom interpolation |
| overrun | When the fill exceeds target + 100 ms, the oldest frames are dropped down to the target in one go (`dropped`). This happens when the HAL has not read for a while |
| underrun | When the ring is empty, it gives silence and refills to the target (`underruns`). Gaps are filled with silence; frames are not repeated |
| Target adaptation | +20 ms per underrun (up to 200 ms), −10 ms after 60 quiet seconds (down to 40 ms). Same rule as the app-side Jitter |
| Ring full | The producer drops that record (`overflowed`). Only when input IO runs but the HAL has not read for more than 0.68 seconds |
| Restart | When `StartIO` bumps the epoch, the consumer drops what is left on its next read and fills from the start |
| After a stop | Records that arrive after input IO has stopped are not put into the ring but counted (`late records`), so that the next recording does not start with old sound |

**Counters** appear in two places.
- The line under "Tablet Microphone" in `ddaudio-ctl` (no arguments). It reads the plug-in's custom property `'uxst'` (CFString). The output device has the same
  property too, which shows the session count, bytes sent and dropped records.
- One plug-in log line when input IO stops (`DarwinDroidAudio: microphone: input IO stopped (N starts), …`).

```
input IO running (2 starts), app connected, tablet microphone: recording; fill 38.5 ms (target 40.0: 0 up, 0 down), ratio +221 ppm;
frames in 186720, out 184832, silence out 2048; underruns 0, dropped 0, overflowed 0, gaps 0 frames, jumps 0, late records 0
```

## 5. App (`GuestAudio.java`, `AudioPeer.java`)

| Part | Behavior |
|---|---|
| When the microphone is open | `AudioRecord` exists only from the guest's MIC 1 until MIC 0 (or the end of the session). At all other times it is `release`d, so Android's microphone indicator is off |
| Source | `VOICE_COMMUNICATION` by default (Android's echo cancellation, noise suppression, AGC). If `AcousticEchoCanceler.isAvailable()`, the effect is also created on the session and enabled, because the speaker plays the guest's sound at the same time. With `--es mic mic`, only the `MIC` source + `AcousticEchoCanceler` |
| Format | 48 kHz, mono, 16-bit. Reads 480 frames (10 ms) at a time, blocking, converts them to float and sends them. Thread priority URGENT_AUDIO |
| Permission | `RECORD_AUDIO` in the manifest. The Activity asks once when the guest first wants the microphone (once per process). Meanwhile the guest is told status 2, and the permission is checked again every 0.5 seconds. Once it is allowed, recording starts right away. No `onRequestPermissionsResult` hook is needed |
| Off | `--es mic 0`: does not open even if the guest wants it, and reports status 4. `--es mic voice` (default) turns it back on. If sent while the VM is running, it applies from the next open |
| Failure | If opening or reading fails, the app reports status 3 and retries after 1 second (as long as the guest still wants it) |
| Log | `audio: mic: recording 48000 Hz mono from built-in microphone "…", source VOICE_COMMUNICATION, echo canceller on, buffer N frames`, `audio: mic: closed after 12.3 s (the guest stopped input): 590400 frames (48003 Hz by the tablet's clock), peak -18.2 dBFS`. Also kept in the status line and in `files/audio.txt` |

- "Hz by the tablet's clock" in the `closed` line is the capture rate measured by the tablet's clock. Read together with the guest-side `ratio`, it shows the difference between the two clocks.
- A `peak` of −120 dBFS means that Android gave silence (the background restriction in section 8).

## 6. Mac host test (`avf/audio/test/run-host-test.sh`)

```sh
bash avf/audio/test/run-host-test.sh            # last line "run-host-test: PASS"
```

It passed three times in a row. It also passed once each with `SAN='-fsanitize=address,undefined'` and `SAN='-fsanitize=thread'`, with no warnings.

| Phase | Content | Result |
|---|---|---|
| 1. `ring-test.c` (TSan) | `ddaudio-mic.h` added to the existing ring test. Edge cases: silence from an empty ring, a 480-frame gap → 480 frames of silence, a position that jumps backward, reaching the target, a 200 ms burst → cut back to the target, ring full → the refused count is right, restart, new capture, an underrun counted only once and the target +20 ms | PASS |
| | Simulated 60 seconds, tablet clock −500 / 0 / +500 ppm, arrival jitter 8 ms, 1 kHz tone | Read ratio −496 / −14 / +485 ppm, 0 underruns, 0 drops, 0 breaks (sine recurrence error at most 0.00001) |
| | Simulated 120 seconds, an app that stalls for 30~90 ms about twice a second | Target 40 → 110 ms (raised 4 times); of the 4 underruns, 1 in the last 60 seconds; 0 drops |
| | Two threads for 2 seconds (about 20 times real-time speed), a restart in the middle | No TSan warnings, the number of frames out matches the counters, values in the normal range |
| 2. `AudioPeerTest offline` | The existing jitter test + microphone records: only the 24-byte APP_HELLO goes to a fake old guest; to a new guest the bytes of MIC_STATE and MIC_PCM follow the format; 5000 frames are split into 4096 + 904; a session that does not offer input has flags 0 | PASS |
| 3. `direct` | `hal-harness.c` checks the object model of device 6 and stream 7 (name, UID, streams per scope, no controls, mono layout, latency 2880, a clock domain that equals the output's and is not 0, custom property, format refusal, per-stream active). IO: input starts at 0.4 s, `ReadInput` of 512 frames each cycle, stop at 4.3 s, restart at 4.6 s, up to a second session. The app side (`AudioPeerTest live`) sends a 1 kHz tone in 10 ms pieces on a clock 300 ppm fast once it receives MIC 1 | Of the first span of 3.89 s, 3.85 s is tone (the first 0.04 s is silence while filling to the target), 0 underruns, 0 breaks, at the stop `fill 38~48 ms, ratio +176~+407 ppm` (range over six runs; the sender is at +300 ppm). The app receives MIC in the order `1, 0, 1`. After the stop, status 0 comes back and no more records arrive. The input tone continues during output reconfiguration (latency change). Not reading for 0.5 seconds dropped 23842~24829 frames in one go (one break). The second session gets MIC 1 immediately on connect. Output-side numbers are as before (0 phase errors, 0 volume jumps, 0 drops) |
| 4. `relay` | The same test through the relay (the unchanged relay carries both directions) | Same as 3, `transport relay` |
| 5. `old` | The app set to its pre-microphone behavior (`Session(channel, false)`, flags 0) | The guest sends no MIC, 0 microphone records, the input is silent for all 5.85 seconds, output as before. PASS |
| 6. arm64e | Compile `DarwinDroidAudio.c`, `ddaudio-relay.c` and `ddaudio-ctl.c` with `-target arm64e-apple-macos14.0 -Wall -Wextra -Werror -fvisibility=hidden` | 0 warnings |
| 7. APK | `avf/app/build.sh` (output into a temporary directory) | Builds. The only warnings are the existing deprecated API notes for GuestInput |

- The test caught one bug. `sendMic` wrote the samples through a float view and did not reset the buffer position, so it sent the body without the header. This was fixed, and
  the offline test checks the bytes.
- When the session changes (between the app disconnecting and reconnecting), the ring empties, one underrun occurs, and the target rises to 60 ms. This is by design.
- What the host test **cannot see**: behavior with the real coreaudiod (device registration, default input, TCC, delivery of the custom property), the real `AudioRecord`, vsock.

## 7. Files

| File | Change |
|---|---|
| `avf/audio/ddaudio-wire.h` | MIC, MIC_PCM, MIC_STATE, status values, `UXA_HELLO_INPUT`, `UXA_APP_INPUT`, `input_channels` in HELLO (section 3) |
| `avf/audio/guest/ddaudio-mic.h` | **New file.** Microphone ring and fill control (section 4) |
| `avf/audio/guest/DarwinDroidAudio.c` | Device 6 and stream 7, the object model generalized to two devices and two streams, a receive thread per session (replaces `read_app`), MIC sending, `ReadInput`, clock domain `'DDAc'`, custom property `'uxst'`, 16 slots in `DarwinDroidAudio_TestState` |
| `avf/audio/guest/ddaudio-ctl.c` | Input device list and default input, "Tablet Microphone" status and counters, `default` also sets the default input, `record [SEC]` |
| `avf/audio/guest/ddaudio-relay.c` | No change |
| `avf/audio/build-guest.sh`, `stage-guest.py`, `driver-plist.py` | No change (same output names and locations) |
| `avf/audio/test/ring-test.c` | Microphone buffer tests |
| `avf/audio/test/hal-harness.c` | Microphone object model and input IO, `HARNESS_OLD_APP` |
| `avf/audio/test/AudioPeerTest.java` | Bytes of the microphone records, the tone-sending thread, the `old` mode |
| `avf/audio/test/run-host-test.sh` | Added the `old` run (one more port) |
| `avf/app/src/dev/darwindroid/app/AudioPeer.java` | Constants, `Hello.input()`, `Session(channel, offerInput)`, `Events.onMic` (with a default implementation), `sendMicState`, `sendMic` |
| `avf/app/src/dev/darwindroid/app/GuestAudio.java` | `darwindroid-audio-mic` thread, permission request, `AudioRecord`, `setMicSource` |
| `avf/app/AndroidManifest.xml` | Two `RECORD_AUDIO` lines (one comment line + one permission line), right below ACCESS_NETWORK_STATE |
| `avf/app/src/dev/darwindroid/app/MainActivity.java` | One line in `handleExtras`: `GuestAudio.setMicSource(intent.getStringExtra("mic"));` |
| [audio-bluetooth.md](audio-bluetooth.md) | Section 9 changed to point to this document |

`avf/README.md`, `avf/app/README.md`, `VmService.java`, `VmRunner.java` and `build.sh` were not touched.

## 8. Build and deploy

The commands are the same as before. The output directory and the directory to put into the trust cache are also the same.

**1. WSL, guest build.**

```sh
bash /opt/darwindroid/avf/audio/build-guest.sh
# → "/opt/darwindroid/macOS-DroidVM/out/avf-audio/guest: DarwinDroidAudio.driver ddaudio-relay ddaudio-ctl (port 5200)"
```

- `DarwinDroidAudio.c` includes `guest/ddaudio-mic.h`. It is in the same directory, so the build script is unchanged.
- `ddaudio-ctl` uses `sqrt` and `log10`. They are in libSystem, so the link line (`-framework CoreAudio -framework CoreFoundation -lSystem`) is unchanged.
  If the link cannot find `_sqrt` or `_log10`, the link line must be changed **(assumed to work as is)**.

**2. WSL, deploy (with the VM stopped).**

```sh
EXTRA_STAGE='python3 /opt/darwindroid/avf/audio/stage-guest.py /opt/darwindroid/macOS-DroidVM/out/avf-audio/guest macos-stage.img'
BOOT_ARGS='… --gpu-bundle /opt/darwindroid/macOS-DroidVM/out/avf-audio/guest'
```

- **The directory to pass to `--gpu-bundle`: `/opt/darwindroid/macOS-DroidVM/out/avf-audio/guest`** (same as before). The only Mach-O files in it are `DarwinDroidAudio`, `ddaudio-relay`
  and `ddaudio-ctl`.
- The CDHashes of `DarwinDroidAudio` and `ddaudio-ctl` change. Both the deployment and the boot image must be rebuilt.

**3. Mac, APK.**

```sh
avf/app/build.sh            # → avf/out/darwindroid.apk
```

**4. Tablet.** After installing, grant the permission in advance, or allow it in the dialog that appears at the first recording.

```sh
pm grant dev.darwindroid.app android.permission.RECORD_AUDIO
```

| extra | Default | Meaning |
|---|---|---|
| `mic` | `voice` | `0`: do not open the microphone. `voice`: VOICE_COMMUNICATION. `mic`: MIC source + AcousticEchoCanceler. If sent again while running, it applies from the next open |

## 9. Tablet test sequence

Guest commands are typed into the console shell (root). They contain no single quotes. App-side lines are read with `logcat -s DarwinDroid:V | grep "audio:"` and in `files/audio.txt`.

If plug-in lines do not reach the console as `fd2: … DarwinDroidAudio: …`, dump the log to a file and read it (run in the background).

```sh
log show --last 3m --style compact --predicate "subsystem == \"dev.darwindroid.audio\"" > /tmp/ddaudio.log 2>&1 &
tail -30 /tmp/ddaudio.log
```

| # | Guest console | What to look for |
|---|---|---|
| 1 | (boot) | Guest: `DarwinDroidAudio: Tablet Microphone ready: 48000 Hz mono float32, latency 2880 frames, …`. `DarwinDroidAudio: session 1: app connected (protocol 1, with the microphone)`. App: `audio: connected: protocol 1, …, microphone`. **First check that output works as before**: `afplay /System/Library/Sounds/Glass.aiff` |
| 2 | `ddaudio-ctl` | `input N: "Tablet Microphone" (dev.darwindroid.audio.input)`, `Tablet Microphone: device N, …, running 0, 48000 Hz, latency 2880 frames (60.0 ms)`, below it `input IO stopped (0 starts), app connected, tablet microphone: closed; …`. If `(no counters: …)` appears instead of the counter line, coreaudiod does not pass the custom property through (section 10, item 3). The tablet's microphone indicator must be **off** |
| 3 | `ddaudio-ctl default` | `input N: "Tablet Microphone" … [default]`, `Tablet Microphone: device N, default input, …` |
| 4 | `ddaudio-ctl record 5` | The microphone indicator in the tablet's status bar is on **for 5 seconds only**. The first time, a permission dialog (or `pm grant`). App: `audio: mic: recording 48000 Hz mono from built-in microphone …, source VOICE_COMMUNICATION, echo canceller on` → after 5 seconds `audio: mic: closed after 5.0 s (the guest stopped input): about 240000 frames (about 48000 Hz …), peak -NN dBFS`. Guest: `second 1: 48000 frames, peak 0.NNNN …` (speaking into the tablet raises the peak), last line `record: … frames in 5 s, peak 0.NNNN: sound`. `underruns 0, dropped 0` in the counter line |
| 4a | (when step 4 gives `only silence`) | If `frames out` in the counters grows and the app's `peak` is not −120, macOS's TCC gave the console process silence. Move on to step 5 (GUI app). If the app's `peak` is −120 dBFS, Android gave silence (check that the app is visible on screen) |
| 5 | GUI: record in Voice Memos | macOS's microphone permission dialog → allow. The tablet's microphone indicator is on only while recording. Playing the recording is heard from the tablet speaker. Afterwards, `underruns`, `dropped` and `ratio` in `ddaudio-ctl` |
| 6 | GUI: QuickTime Player > New Audio Recording | The input level bar moves when speaking. Closing the window turns the microphone indicator off |
| 7 | GUI: a microphone test page in Safari, Zoom's audio test | Sites and apps can pick "Tablet Microphone" and show a level. How much of Zoom's speaker test sound comes back into the microphone (echo cancellation) |
| 8 | `ddaudio-ctl record 120` | Around 48000 frames each second for 2 minutes. Counters at the end: `ratio ±N ppm` (difference between the two clocks, within a few hundred ppm), `underruns` 0 or a few at the start (stopping once the target has risen with `N up`), `dropped 0`, `overflowed 0` |
| 9 | Together with playback: `afplay /System/Library/Sounds/Submarine.aiff & ddaudio-ctl record 5` | Playback does not break. If the recording's peak stays low in a quiet room, echo cancellation works. If it is high, try again with `--es mic mic` |
| 10 | App side: `am start -n dev.darwindroid.app/.MainActivity --es mic 0`, then `ddaudio-ctl record 3` | The microphone indicator does not turn on. App: `audio: mic: the guest wants the microphone, but it is off (mic=0)`. Guest: `tablet microphone: turned off in the app (mic=0)`, `only silence`. Turn it back on with `--es mic voice` |
| 11 | `killall coreaudiod`, then `ddaudio-ctl record 3` | App `audio: session ended …`, then it reconnects. Recording works again |
| 12 | Without permission: `pm revoke dev.darwindroid.app android.permission.RECORD_AUDIO` (the app restarts), then record | The dialog appears; meanwhile the guest shows `microphone: the app says: no RECORD_AUDIO permission on the tablet`. Once allowed, `recording` within 0.5 seconds |

## 10. Open questions

1. **`ddaudio-ctl record` on the console and TCC.** It is not known whether macOS gives the microphone to a root console process. Even if it gives silence, input IO should
   still run **(assumed)**, so the plug-in and app path can still be checked (section 9, 4a). Real sound is checked in a GUI app.
2. **A daemon that keeps holding input IO.** If `ddaudio-ctl` shows `input IO running` while nobody is recording, some process (for example, a speech recognition listener) is holding the default
   input. Then the tablet's microphone indicator stays on. In that case, the device must not be left as the default input, or a way to turn that job off
   must be found.
3. **Custom property.** Whether `'uxst'` actually reaches `ddaudio-ctl` through the real coreaudiod could not be seen in the host test. If it does not, the counters are read from the plug-in
   log (one line when input IO stops).
4. **When the app is not on screen.** Android silences the microphone of an app that is not visible. To keep recording, the foreground service needs the
   `microphone` type (`foregroundServiceType` of `VmService`, the `FOREGROUND_SERVICE_MICROPHONE` permission, starting with that type only when the permission is
   granted). That change affects the whole VM service, and a failure could kill the VM service, so it was not included this time. It can be done separately if needed.
5. **Effect of echo cancellation.** Playback is `USAGE_MEDIA` and capture is `VOICE_COMMUNICATION`. Depending on the device, media playback may not be used as the echo reference
   signal **(assumed)**. Check with step 9 of section 9, and if the result is bad, compare with `mic=mic`. Also check whether `VOICE_COMMUNICATION` changes the playback volume or route.
6. **Bluetooth headset microphones.** For now the input Android picks (usually the built-in microphone) is used. Using a headset microphone requires turning SCO on with
   `AudioManager.setCommunicationDevice`, which drops output quality to call level. Not included.
7. **clock domain.** The output device's clock domain was changed from 0 to `'DDAc'`. This should have no effect when only output is used **(assumed)**. If output
   misbehaves, setting `CLOCK_DOMAIN` in `DarwinDroidAudio.c` to 0 restores the previous behavior.
8. **Fixed latency of 60 ms.** It may differ from the real value (about 80 ms, **assumed**). This does not matter unless a recording must keep picture and sound in sync.
9. **`shutdown` and vsock.** If the `shutdown` that wakes the receive thread at the end of a session does not work on the guest's AF_VSOCK, the 1-second timeout ends the thread. In that case
   the gap between sessions grows by up to 1 second.

## 11. Open source check

- The new file `ddaudio-mic.h` is SPDX BSD-2-Clause-Patent. No code was brought in, so there is no notice to add to the APK.
- The only Apple material is the public SDK headers used for compilation.
- The files and the report contain no personal paths, LAN addresses, email addresses or device serial numbers. The only paths follow the repository's WSL convention (`/opt/darwindroid/…`).

## Tablet results (gp56b~gp57b, 2026-12-10, screen off)

| Check | Result |
|---|---|
| Device | "Tablet Microphone" (dev.darwindroid.audio.input) is picked up as the default input in the guest. It stays after a reboot |
| Open and close | The app opens AudioRecord only during `ddaudio-ctl record N` (`audio: mic: recording 48000 Hz mono from built-in microphone`), and closes it at the end |
| Android's silencing | At first (gp56b), `dumpsys audio` showed `silenced`. When the app is not on screen, Android fills the recording with 0. After the `microphone` foreground service type was added to VmService (only when RECORD_AUDIO is granted), it showed `not silenced` (gp56e) |
| Values the app received | Still 0 (peak −120 dBFS), even though `not silenced`. The cause cannot be narrowed down with the screen off. To be checked again with the screen on and sound playing |
| The guest's 0 | Cause found: **macOS's microphone permission (TCC)**. coreaudiod log `Client is not granted access to the input device.` The root process on the console (`ddaudio-ctl`) has no microphone permission, so the HAL runs IO but does not call the driver's ReadInput and gives 0. Driver instrumentation (gp56f, gp57): WillDo 10 times, zero time stamp hundreds of times, Begin and DoIOOperation 0 times, last value of stream active set 1 |
| Format error line | `Invalid stream virtual format 73 sample rate is 0` in the same log is not from our device. It belongs to the Continuity Capture input that attached at the same moment |

So the end-to-end test is done with the screen on and a GUI app. Open Voice Memos or QuickTime's New Audio Recording, allow it in macOS's microphone permission
dialog, and speak into the tablet. If the value in the app log `audio: mic: closed … peak -NN dBFS` is above −120, the Android side works.
If the `out` counter of `ddaudio-ctl` in the guest grows, the HAL side works.

HAL instrumentation was left in the driver's status line: `HAL: will-do N (operations, yes), zero time stamps N, begin N, IO calls N (reads N, …),
stream active set N (last N), output device asked to read N`. The bitmask means nothing, because the operations are 4-character codes (values of 32 and above).
The console cuts lines at about 250 characters, so split them with `ddaudio-ctl … | tr ";" "\n"` to read them.
