<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Clipboard sharing: tablet (Android) ↔ macOS guest

> This document is a copy of the project's working notes, cleaned up for publication.

2026-12-10. Something copied on one side can now be pasted on the other. Both Phase 1 (UTF-8 text) and Phase 2 (PNG images) are implemented,
and on this Mac the guest-side program was tested against the app's protocol code (31 checks pass). **It has not yet run on the tablet even
once.** For the Android-side classes (`ClipboardBridge`, `ClipboardProvider`), only compilation was checked.

## 1. Design

```
macOS guest (user login session)                Android app dev.darwindroid.app
┌───────────────────────────┐   AF_VSOCK 5410   ┌────────────────────────────────┐
│ ddclipd (session copy)    │◄──────────────────│ ClipboardBridge                │
│  NSPasteboard general     │   app connects    │  ClipboardManager              │
│  changeCount every 300 ms │  records both ways│  reads on focus and on change  │
└───────────────────────────┘                   │  ClipboardProvider (image URI) │
                                                └────────────────────────────────┘
```

### Guest: `ddclipd`

- (Since 2026-12-10, section 9) When the console user logs in, a daemon (`ddclipd -s`, root) from `/Library/LaunchDaemons/dev.darwindroid.ddclipd.plist`
  starts a copy (`ddclipd -u UID`) in that user's session with `launchctl asuser`, and stops it at logout. The copy drops to that user
  and does the work below. Each login session has its own pasteboard, so a root process outside the session cannot see the user's.
  At first this was a LaunchAgent in `/Library/LaunchAgents`.
- It listens on AF_VSOCK port **5410**, and the app connects. There is no sandbox, so a port outside 5101-5116 can be used.
- One thread, one `poll()` loop.
  - When the app is not connected, it sleeps in `accept()` with no timeout. It never wakes up.
  - When the app is connected, it only checks `NSPasteboard.generalPasteboard.changeCount` every 300 ms. It reads the content only when the value has changed.
  - After seeing a change, it waits 100 ms before reading. A program that copies first clears the pasteboard (the value changes then) and then
    writes the data (the value stays the same); a read in between sees an empty pasteboard and misses that copy for good. This actually
    happened once in the host test. From copy to send takes at most about 400 ms.
  - What was copied while the app was not connected is sent on the next connection (`PENDING` in HELLO).
- The socket is non-blocking. Even when both sides send 16 MiB at the same time, they do not stall waiting on each other. vsock writes follow the same rules as
  `ddnetd` (at most 64 KiB, at most the room `SO_SNDBUF` reports, on ENOBUFS retry after 1~16 ms). This avoids the gp43 problem of "writes split at
  the credit".
- When a new connection arrives, it closes the previous one and switches to the new one (for when the app process has restarted).
- What it sends
  - Text: `NSPasteboardTypeString` → UTF-8.
  - Images: `public.png` as is if present; if it is absent and only `public.tiff` is present, that is converted to PNG.
  - If text and an image are both present, both are sent as one clip (Safari's "Copy Image", copying cells in a spreadsheet app).
  - For copied files (`public.file-url`), only the name (text) is sent, not the icon image. File contents are not sent.
  - Items marked `org.nspasteboard.TransientType` are not sent. `org.nspasteboard.ConcealedType` (password managers) is sent with the `SENSITIVE`
    flag.
- What it receives: it checks that text is UTF-8 and that an image reads as PNG, then calls `clearContents` and puts it in. For images it adds TIFF (LZW) next to the
  PNG (for old AppKit apps that take only TIFF). If `SENSITIVE`, it adds `ConcealedType`.
- Logs go to stderr → `/tmp/ddclipd.log` (it runs with user rights, so it cannot write to `/var/log`). Only types and lengths are logged.

### App: `ClipboardBridge`

- When the VM runs, it connects to 5410. If refused, it retries every second (every 5 seconds after 3 minutes). This is the same approach as `GuestAudio`/`NetBridge`,
  and it starts in `MainActivity.onCreate` right after `startNet`. The intent extra `clip=0` turns it off; `clip=PORT` changes the port.
- Since Android 10, an app can read the clipboard only while it has input focus. So it reads at three moments.
  1. When the window gains focus (`MainActivity.onWindowFocusChanged`)
  2. When `OnPrimaryClipChangedListener` is called while it has focus
  3. When a session starts (only if the guest HELLO has no `PENDING`)
- What comes from the guest is put in with `setPrimaryClip` at any time (even when another app is in front).
- Images: the Android clipboard holds images as URIs, not as bytes.
  - Guest → Android: `ClipboardProvider` serves `clip/clip-N.png` from the app cache as `content://dev.darwindroid.app.clip/clip-N.png`.
    Only the latest one is kept. The provider is not exported (exported=false); the pasting app opens it with the read permission the clipboard service grants.
  - Android → guest: if the clip's URI is `image/*`, it is read and sent. If it is not PNG (JPEG, WebP), it is decoded with `BitmapFactory` and converted to PNG.
  - When text and an image come together, the text and the URI go into one `ClipData.Item`.
- `SENSITIVE` is mapped to and from `ClipDescription.EXTRA_IS_SENSITIVE` (Android hides it in previews).
- Threads: a connect/receive thread (`darwindroid-clip-net`) and a work thread (`darwindroid-clip`: clipboard reads and writes, sending). Logs are `clip:` lines under
  the logcat tag `DarwinDroid`; only connections and session ends appear in the status line.

### Keeping clips from coming back

| Side | Method |
|---|---|
| Guest | Generation number. It remembers the `changeCount` right after its own write, and does not send when the value is that one. It does not compare contents, because copying the same content again on the Mac should send it again (the later copy wins). |
| App | Hash. Android does not say who changed the clipboard, so `ClipPeer.Sync` remembers the SHA-256 of the content last sent or received, and does not send content that is the same. If the URI belongs to the app's own provider (an image the guest sent), it does not even read it. |
| App | Timestamp. If the clip's `ClipDescription.getTimestamp()` is the same as last time, it does not call `getPrimaryClip`. Android shows a "pasted from your clipboard" notice every time an app reads another app's clip, so this keeps the notice from appearing every time focus comes and goes. |

When a new session starts, the app clears what it remembers (the Mac user may have logged in again). So on reconnect the same text may go
across once more, which is harmless because the content is the same.

### Size limits and privacy

- A record is at most 16 MiB (`UXC_MAX_PAYLOAD`). The sender does not send a type that exceeds this and logs only the length. The receiver logs and closes the session when the
  length in the header exceeds it.
- TIFF over 256 MiB is not converted. The guest's send queue drops new clips once it holds more than 80 MiB.
- Clipboard contents are never logged anywhere. The guest log, logcat and the status line all show only the type and the byte count. The host test checks
  this (it puts a marker in every test text and checks that the logs do not contain it).

## 2. Wire format (`avf/clip/ddclip-wire.h`)

Little endian. A record is a 16-byte header followed by `length` bytes.

| Field | Size | Meaning |
|---|---|---|
| `type` | u32 | `UXC_TAG('U','X','C',x)`. The four bytes exactly as sent |
| `length` | u32 | Number of bytes after the header. At most 16 MiB |
| `format` | u32 | Format number for CLIP, otherwise 0 |
| `flags` | u32 | `UXC_CLIP_*` for CLIP, otherwise 0 |

| Record | Direction | Content |
|---|---|---|
| `UXCH` HELLO | guest → app | `struct uxc_hello` |
| `UXCh` APP_HELLO | app → guest | `struct uxc_hello`. The guest sends clips only after receiving this (it closes if this does not arrive within 5 seconds) |
| `UXCC` CLIP | both | The content in that format (not empty) |

`struct uxc_hello` (16 bytes): `version` (1; closes if different), `flags` (`UXC_HELLO_PENDING` = 1), `max_payload`, `formats` (bits of the accepted formats).

| Format number | MIME |
|---|---|
| 1 `UXC_FMT_TEXT` | `text/plain; charset=utf-8` (no terminator, no BOM) |
| 2 `UXC_FMT_PNG` | `image/png` |

| CLIP flags | Meaning |
|---|---|
| 1 `UXC_CLIP_MORE` | Another format of the same clip follows in the next record. The receiver changes the clipboard at the record without MORE |
| 2 `UXC_CLIP_SENSITIVE` | Something like a password. The receiver adds the marks that keep it out of history and previews |

Records with an unknown `type` or `format` are skipped (so formats can be added later). Formats missing from the peer's HELLO are not sent.
`PENDING`: the guest announces "a clip copied while nobody was connected follows shortly"; the app then does not send its own clip at session
start (the two would only swap places).

## 3. Files made or changed

New files (all licensed BSD-2-Clause-Patent, no code taken from other projects):

| File | Role |
|---|---|
| `avf/clip/ddclip-wire.h` | Wire format |
| `avf/clip/guest/ddclipd.m` | Guest LaunchAgent (Objective-C, AppKit). `-p PORT`, `-i MS`, `-b NAME` (a named pasteboard, for tests). With `-DDDCLIP_TCP`, TCP on 127.0.0.1 |
| `avf/clip/build-guest.sh` | WSL build → a single `OUT/guest/ddclipd` |
| `avf/clip/stage-guest.py` | Puts `/usr/local/libexec/ddclipd` and the LaunchAgent plist into the image. `--port`, `--remove` |
| `avf/clip/test/run-host-test.sh` | Mac host test |
| `avf/clip/test/ClipPeerTest.java` | Test program in the app's role |
| `avf/clip/test/pbtool.m` | For tests: reads and writes a named pasteboard |
| `avf/app/src/dev/darwindroid/app/ClipPeer.java` | The app's protocol code (runs without Android): records, session, `Sync` |
| `avf/app/src/dev/darwindroid/app/ClipboardBridge.java` | App: connection, reading and writing the Android clipboard |
| `avf/app/src/dev/darwindroid/app/ClipboardProvider.java` | App: content URIs for images sent by the guest |

Lines added to existing files:

| File | Change |
|---|---|
| `MainActivity.java` | One line `ClipboardBridge.start(...)` after `startNet(getIntent());` in `onCreate`. One line for the `clip` extra in `handleExtras`. One line `ClipboardBridge.stop();` in `onDestroy`. A new method `onWindowFocusChanged` (6 lines) after `onStop` |
| `AndroidManifest.xml` | A `<provider>` entry for `ClipboardProvider` before `</application>` (6 lines including a comment) |

`VmService.java`, `VmRunner.java`, `build.sh` and the two READMEs were not touched. There are no new permissions.

## 4. Build and deploy

**1. WSL, guest build**

```sh
bash /opt/darwindroid/avf/clip/build-guest.sh
# -> /opt/darwindroid/macOS-DroidVM/out/avf-clip/guest/ddclipd   (this folder holds only this one Mach-O)
```

LLVM clang(arm64e, `-std=gnu11 -fobjc-arc -O2 -Wall -Wextra -Werror`), `scripts/apple-ld.py -execute … -framework AppKit
-framework Foundation -lobjc -lSystem`. This is the same combination as `avf/tools/webprobe/build-webprobe.sh`.

**2. WSL, deploy (with the VM stopped).** Append to the values of the usual redeploy.

```sh
EXTRA_STAGE='… ; python3 /opt/darwindroid/avf/clip/stage-guest.py /opt/darwindroid/macOS-DroidVM/out/avf-clip/guest macos-stage.img'
BOOT_ARGS='… --gpu-bundle /opt/darwindroid/macOS-DroidVM/out/avf-clip/guest'
```

- The folder to pass to `--gpu-bundle` is **`out/avf-clip/guest`**. `ddclipd` runs only if its CDHash is in the boot trust cache.
- What the stager puts in: `/usr/local/libexec/ddclipd` (root, 755), `/Library/LaunchAgents/dev.darwindroid.ddclipd.plist` (root, 644).
- To remove it: `python3 /opt/darwindroid/avf/clip/stage-guest.py --remove macos-stage.img`.
- To change the port, use `stage-guest.py --port N` together with the app's `--es clip N`.

**3. Mac, app build**

```sh
avf/app/build.sh        # -> avf/out/darwindroid.apk
```

No native libraries are needed. After installing, run `am force-stop` and then launch the app (the existing caveats still apply).

## 5. Tablet test sequence

The guest console commands use no single quotes and no `log show`. The console shell is root, so it reaches the user session's pasteboard
through `launchctl asuser`.

| # | Action | Expected | If not |
|---|---|---|---|
| 1 | Boot and wait for the desktop, then on the console `U=$(stat -f %u /dev/console); echo $U` | The logged-in user's uid (501 etc., not 0) | If 0, `U=$(id -u USERNAME)` |
| 2 | `launchctl print gui/$U/dev.darwindroid.ddclipd \| grep -E "state\|pid\|last exit"` | `state = running`, a pid is present | If `Could not find service`, check the plist location and permissions. If there is a `last exit code` and it keeps restarting, check the trust cache (`--gpu-bundle`) |
| 3 | `cat /tmp/ddclipd.log` | `waiting for the app on vsock port 5410, pasteboard general, change count every 300 ms`, followed by `the app connected: protocol 1, formats 0x6, at most 16777216 bytes a record` | If `cannot listen on port 5410: …`, record that error (AF_VSOCK listen by an ordinary user may be blocked; open question 1 below) |
| 4 | On the Mac, `adb logcat -s DarwinDroid \| grep clip:` | `clip: waiting for ddclipd on vsock port 5410`, `clip: connected: protocol 1, formats 0x6, …` | If `port 5410 not ready` keeps appearing, see steps 2 and 3 |
| 5 | Mac → tablet text: on the console, `launchctl asuser $U /bin/sh -c "printf mac-to-tablet-1 \| pbcopy"` | Guest log `to the app: clip 1: text 15 bytes, PNG 0 bytes`, logcat `clip: from the guest: text 15 bytes, PNG 0 bytes`. Pasting in an Android app (a notes app etc.) gives `mac-to-tablet-1` | If logcat shows `setting Android's clipboard failed`, record that line |
| 6 | No echo | After step 5, **no** `from the app` line appears in the guest log. The same after leaving DarwinDroid and coming back | If one appears, the hash comparison failed |
| 7 | Tablet → Mac text: copy text in an Android app and return to DarwinDroid | logcat `clip: to the guest (focus): text N bytes, PNG 0 bytes`, guest log `from the app: clip 1: text N bytes, PNG 0 bytes`. On the console, `launchctl asuser $U pbpaste` prints that text. Also test Korean (Hangul) text | If logcat shows no line at all, `onWindowFocusChanged` did not arrive (in split screen or a pop-up window, touch the DarwinDroid window once) |
| 8 | Check on screen: Cmd-V in a macOS app (Notes, the Safari address bar), and paste in Android what was copied with Cmd-C in macOS | Works both ways | |
| 9 | Mac → tablet image: in macOS, copy part of the screen to the clipboard with Cmd-Shift-Ctrl-4 (or Copy Image in Safari) | Guest log `to the app: clip N: text 0 bytes, PNG M bytes`, logcat `from the guest: … PNG M bytes`. Pasting into Samsung Notes etc. gives the image | If pasting does not work, check with another app whether that app accepts images as URIs |
| 10 | Tablet → Mac image: copy an image in the gallery or a browser and return to DarwinDroid | logcat `to the guest (focus): … PNG M bytes`, guest log `from the app: clip N: … PNG M bytes`. On the console, `launchctl asuser $U osascript -e "clipboard info"` shows `PNGf` and `TIFF`. Check the image with Preview's "New from Clipboard" (Cmd-N) | If `the clip's picture cannot be read: SecurityException`, that app does not grant the URI permission |
| 11 | Reconnect: `launchctl kickstart -k gui/$U/dev.darwindroid.ddclipd` | logcat `session ended … (the guest closed the connection)`, then `connected` 1~2 seconds later. After that, steps 5 and 7 work again | |
| 12 | Idle cost: copy nothing, and after 1 minute run `ps -o pid,time,%cpu,command -p $(pgrep ddclipd)` | CPU time barely grows (%cpu 0.0~0.1) | If it grows noticeably, find the cause |

## 6. Tested on this Mac

`bash avf/clip/test/run-host-test.sh` (macOS 26, arm64). `ddclipd` is built with `-DDDCLIP_TCP` and runs on a **named pasteboard**
(`-b`), so the test does not touch the user's real clipboard. The peer is the same `ClipPeer.java` the app uses.

Result: `ClipPeerTest: 31 of 31 checks passed`, `run-host-test: PASS`. It passed six times in a row after the last fix.
It was also run with `SAN='-fsanitize=address,undefined'`; at first UBSan caught one NULL pointer addition, which was fixed.

One more problem was found and fixed during testing. The "copied file" check failed once in five runs: it had read in the "clear, then write"
gap described above. Since the 100 ms wait was added, it has not happened again.

| Check | Result |
|---|---|
| `Sync`: sends a new clip, does not resend the same one, does not send back what came from the guest, sends an old one that is copied again | Pass |
| HELLO exchange (version 1, formats 0x6, 16 MiB, no PENDING) | Pass |
| Text app → guest (Hangul, symbols, emoji, line breaks), no echo | Pass |
| Text guest → app | Pass |
| PNG app → guest: bytes unchanged, TIFF added as well, no echo | Pass |
| Pasteboard with only TIFF → arrives at the app as PNG (64x48) | Pass |
| Text + PNG in one clip, both ways | Pass |
| Concealed → SENSITIVE, SENSITIVE → Concealed, no echo | Pass |
| Transient is not sent | Pass |
| A copied file sends only its name, not its icon | Pass |
| Non-UTF-8 text and non-PNG images are dropped, and the pasteboard is left as it is | Pass |
| 16 MiB of text both ways at the same time (the guest must receive the app's 16 MiB while its own write is blocked because the app is not reading) | Pass, about 1.3 seconds for both together |
| The guest's 16 MiB + 1 byte text is not sent, and the session continues | Pass |
| If the app sends a 16 MiB + 1 byte record, the guest closes the session | Pass |
| Copied while disconnected: arrives with PENDING on reconnect, not sent twice | Pass |
| A second connection ends the first one and takes its place | Pass |
| No clipboard content in the logs (marker search) | Pass |
| Idle cost: `ddclipd` CPU time over 30 seconds with a session connected | 0.00~0.01 seconds (0.03% or less) |
| Compiling `ddclipd.m` with `-target arm64e-apple-macos14.0 … -Wall -Wextra -Werror` | Pass (linking is done in WSL) |
| LaunchAgent plist (`stage-guest.py --print-job`) `plutil -lint` | OK |
| Compiling the whole app with `avf/app/build.sh` (output in a temporary folder, not installed) | Pass |

Not tested:
- Real AF_VSOCK (the `SO_SNDBUF` room calculation and the ENOBUFS retry in the non-blocking write path are left out of the TCP build).
- All of `ClipboardBridge` and `ClipboardProvider` (Android API): focus detection, timestamps, URI permissions, JPEG → PNG conversion.
- The mount part of `stage-guest.py` (WSL only). It follows the same code in the audio stager as is; only the argument handling and the plist were checked.
- Whether the LaunchAgent actually starts in the guest's auto-login session.

## 7. Open questions and known limits

1. **AF_VSOCK listen by an ordinary user.** Until now, only root daemons and `_windowserver` have listened on vsock. Whether a LaunchAgent running with the
   logged-in user's rights can bind/listen on 5410 will first be seen on the tablet. If it is blocked, `/tmp/ddclipd.log` shows
   `cannot listen on port 5410: …` every 5 seconds. The alternative in that case is a root relay (127.0.0.1 TCP ↔ vsock), as for audio,
   by turning the `-DDDCLIP_TCP` path of `ddclipd` into a runtime option.
2. **Android's "pasted from your clipboard" notice.** It appears once when DarwinDroid reads something another app copied (system behavior). The timestamp
   keeps the same clip from being read again, but the notice still appears once for each new clip.
3. **Something copied without focus** (when another app has focus in split screen) goes across the moment the DarwinDroid window gains focus. This is an Android restriction.
4. **`setPrimaryClip` in the background.** According to the Android documentation writes are not restricted, but whether this actually works on One UI 9 must be checked in
   test step 5 (no problem while DarwinDroid is in front).
5. **Formats.** Only text and PNG. Rich text (RTF, HTML) and files are not transferred. For files, use `/Volumes/Tablet`.
6. **When both sides copy at the same time**, within 300 ms the side that arrives later wins. When both sides have a new clip right after connecting,
   the guest's clip wins (`PENDING`).
7. **Image memory.** A 16 MiB PNG is also put in as TIFF, so large images briefly use tens of MB of guest memory.
8. **README.** Nothing was added to `avf/README.md` or `avf/app/README.md`. Whether to add a line about port 5410 and the `clip` extra
   is decided separately.

## 9. From LaunchAgent to LaunchDaemon (2026-12-10, gp59~gp60)

- Trigger: on every boot, the notification "App Background Activity — "ddclipd" can run in the background" appeared.
- Change: `ddclipd -s` (daemon) and `-u UID` (session copy). The daemon only checks the owner of `/dev/console` every 2 seconds (one stat). When the copy exits,
  the daemon starts it again 5 seconds later, and when the user changes or logs out, it stops the copy. Any other leftover copies are cleaned up before a new one starts.
  `stage-guest.py` puts in the daemon plist and deletes the old LaunchAgent plist.
- Tablet result: the daemon started the copy a few seconds after login, and the app connected (`the app connected`). The host test (TCP) on this Mac also passes.
- The real cause of the notification: it was not a new notification each time. Nobody had dismissed the first one, so macOS showed the same notification again
  at every login. After the notification was clicked once (it opens the Login Items settings), it did not appear on the next two boots.
  The switch to a daemon stays. On a new disk the notification appears only once, and that is the end of it once the user dismisses it.
- The copy started right after login sent nothing (found in gp60, fixed in gp61):
  - Symptom: after boot, copying on the Mac produced no `to the app: clip` line, although `pbpaste` had the text. Killing the copy so that the daemon started
    it again made it send right away.
  - Cause (assumed): loginwindow hands `/dev/console` to the user before the user's GUI launchd domain exists. A copy started with `launchctl asuser`
    at that moment gets a bootstrap without the pasteboard server, and keeps reading a pasteboard nobody writes to.
  - Fix: the daemon waits until that user's Dock is up, then waits about 2 seconds more before starting the copy (`desktop_up`).
  - Tablet (gp61): `uid 501 is at the console: waiting for their desktop (Dock)`, then 5 seconds later the copy started and the app connected. Without a restart, 13 bytes copied
    on the Mac reached the app (logcat `clip: from the guest: text 13 bytes`).
