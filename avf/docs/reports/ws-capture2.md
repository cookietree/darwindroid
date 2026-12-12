<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# gp31 follow-up: why screenshots get no image, and why Mission Control's window clones draw gray and black (CPU path, macOS 27.2)

> This is a cleaned copy of the project's working notes. The original also traced SkyLight's and QuartzCore's code step by step; addresses, offsets and those reconstructions are left out, and only what they showed is kept. The gp31 evidence (logs and snaps) is not published.

**V** means checked in SkyLight/QuartzCore or seen in the gp31 evidence. **I** means inferred. replayd and ScreenCaptureKit were not examined, so anything about them is I.

This follows [ws-capture.md](ws-capture.md).

## Short answers

1. **Screenshots: TCC (Screen Recording) is the cause of both failures, and a TCC.db row is the right fix.**
   - The gp31 Finder snap shows the alert "“sh” would like to record this computer's screen and audio" (V). The process responsible for the test commands is `/bin/sh`, and it has no `kTCCServiceScreenCapture` grant.
   - `screencapture -x` fails before WindowServer is asked for any surface. cgshot.js's request gets as far as surface #4, but the image is refused to the client.
   - The row and the commands are in section 1.
2. **Mission Control: the thumbnails are not windows with a scale transform. They are CAPluginLayers in the Dock's own layer tree** (type `com.apple.WindowServer.CGSWindow`).
   - On the CPU path, CA's software renderer asks SkyLight's window plugin (`windowPluginRenderBitmap`) to draw the window into the Dock's fetch tile.
   - SkyLight draws a plugin window only from the window's **flattened copy**, and no flattened copy existed: gp31 logged no capture surface while Mission Control was open, and a flattened copy's surface comes only from the hooked `CreateCaptureSurface` slot.
   - So nothing is drawn into the tile. The gray is SkyLight's scratch fill of 0xAA, exactly (170,170,170) in the snap. The black is pixels that CA cleared and nothing then drew into (I).
3. **The piece of Finder at the bottom right is the real Finder window while it carries Mission Control's scale transform.**
   - The CPU fetch (`_CGLayerKitFetch`) never applies a window's transform. It only offsets the update to the transformed bounds.
   - So a scaled window is drawn at full size, and only its top-left corner shows, clipped to the scaled rectangle (V for the code; the snap matches).
4. **Change:** a small change to the capture log in [`avf/metal/AVFSoftMetal.mm`](../../metal/AVFSoftMetal.mm) (on top of [gp28-speed](gp28-speed.md)).
   - Each `CreateCaptureSurface` line now names its SkyLight caller: `by flatten`, `by window list`, `by device` and so on, or the address for any other caller.
   - That settles the two open points below in one run: whether WindowServer ever flattens a window for Mission Control, and where surface #4 came from.
   - Its host test (kept with the working notes, not published) runs 15 checks, all PASS.

## 1. Screenshots

### `screencapture -x` (S1 as root via `launchctl asuser 501`, S2 as uid 501): "could not create image from display"

- No `CreateCaptureSurface` line was logged during S1 or S2 (V), so WindowServer was never asked to composite anything.
- On macOS 15 and later, `screencapture` captures through ScreenCaptureKit. ScreenCaptureKit checks `kTCCServiceScreenCapture` for the responsible process before it asks WindowServer for anything (I). The alert in the Finder snap names "sh", which is the test script's shell (V).
- Running it as root does not help: TCC judges the responsible process (`/bin/sh`), not the uid.

### cgshot.js (`CGWindowListCreateImage` of the Finder window): `cgImage != NULL` in S4

**Client side, in SkyLight (V):** `CGWindowListCreateImage` goes through `SLSHWCaptureWindowListInRect`. It first preflights screen capture for the window list. A process without the private direct-capture entitlement whose windows are not capturable by default sends the request to the ScreenCaptureKit proxy (replayd), and falls back to the direct MIG call `__CGSHWCaptureWindowListToIOSurface` only when the proxy says so. On success the client looks the surface up from its Mach port and makes a CGImage from it (`create_image_from_iosurface`, which accepts only 'BGRA' and 'RGhA').

**Server side, in SkyLight (V):** `_XHWCaptureWindowListToIOSurface` checks each window with `WSWindowIsDefaultScreenCapturableByConnection`. If any window fails, it checks whether the caller is allowed to capture the screen (`WSCallerHasDirectScreenCaptureAllowed`, `WSAuditTokenIsScreenCaptureAllowed`) and, if not, trims the list to the windows that caller may capture. An empty list returns an error **before any surface is made**. Only a caller that passes reaches `WSCaptureCreateIOSurfaceMachPortForWindowList` → `create_iosurface_for_window_list` → `Compositor::CreateCaptureSurface`.

**What that means for surface #4 (920x436, format 4 BGRA, Finder's exact size):**
- An unauthorized direct caller cannot get as far as making a surface. So #4 was made for a caller that passed the check.
- Most likely that was replayd serving the proxied request; replayd holds the direct entitlement. ScreenCaptureKit then refused the result to the unauthorized client, and the client ended with a NULL image (I).
- **Other possibility:** #4 is a flattened copy of the Finder window, which has the same size (section 2).
- The new log tag tells these apart: `by window list` means a capture, `by flatten` means a flattened copy.

### The fix: grant Screen Recording to the responsible process

The grant goes in the system database `/Library/Application Support/com.apple.TCC/TCC.db`, as a path client (`client_type` 1).
- Check the table's columns first, because they change between releases. The insert below names its columns, so the others keep their defaults.
- Writing the system TCC.db needs SIP off, or a writer with Full Disk Access. Root alone is not enough with SIP on.

```sh
DB="/Library/Application Support/com.apple.TCC/TCC.db"
sqlite3 "$DB" '.schema access'          # confirm the column names
for c in /bin/sh /bin/zsh /bin/bash /usr/bin/osascript /usr/sbin/screencapture; do
  sqlite3 "$DB" "INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, flags, last_modified)
                 VALUES ('kTCCServiceScreenCapture', '$c', 1, 2, 4, 1, NULL, 0, CAST(strftime('%s','now') AS INTEGER));"
done
killall tccd                            # the system and the per-user tccd re-read the database
```

- `auth_value` 2 = allowed; `auth_reason` 4 = set by the system.
- `/bin/sh` is the row that matters for the gp31 scripts. The others cover the same tests run from another shell, or launched directly.
- If tccd ignores rows with a NULL `csreq`, put in the code requirement blob instead. For `/bin/sh`:
  ```sh
  echo 'identifier "com.apple.sh" and anchor apple' | csreq -r- -b /var/tmp/sh.csreq
  ```
  Then insert `X'<xxd -p of that file>'` in place of NULL.

**After staging the row, expect (I):**
- S1 and S2: a PNG, with a capture line `by window list` or `by device`.
- S4: a non-NULL image.
- No alert in the Finder snap.

Side observation (V, Finder snap): the TCC alert panel's background draws transparent, with Finder's content showing through it. This is a material/backdrop issue of its own, unrelated to capture.

## 2. Mission Control's window clones

### Which path draws them (V)

- **Registration.** SkyLight registers a CA render plugin for the layer type `com.apple.WindowServer.CGSWindow` (`CARenderRegisterPluginVTable`). WindowServer's window debug dump reports "CAPluginLayer ref", and its flattening logic asks `WSWindowHasIncomingVisiblePluginLayerReferences`. The Dock's Mission Control thumbnails are layers of this type in the Dock's own CA tree (I for "the Dock"; V for the mechanism).
- **The Dock's window is drawn like any CA window.** SkyLight's `layer_blit_entry` fills a scratch tile with 0xAA, and `_CGLayerKitFetch` points CA's software renderer at that tile (`CARenderSoftwareSetDestination`) and calls `CARenderOGLRender`.
- **At the plugin layer, CA calls back into SkyLight.** CA's software context asks the plugin whether it can render into a bitmap (`windowPluginCanRenderBitmap`) and then has it render (`windowPluginRenderBitmap`) into **CA's own destination**: the scratch tile, its row bytes and its clip rectangle.
- **SkyLight's plugin render** builds a composite destination on CA's bitmap, marks the window as "plugin layer rendering" (`WSWindowIsPluginLayerRendering`) for the duration, and composites the window into it with the plugin transform (`WSCompositeWindowToDestination`). It only draws into bitmap destinations, and only for connections allowed plugin access.
- **While the window is marked that way,** SkyLight never takes the direct CA branch for it. It draws the window only from its flattened representation, warped by the plugin transform (on the CPU: RenderAffineSW), and only if that flattened copy exists and is complete. **Otherwise it draws nothing.**
- **Where the flattened copy comes from.** Its only source is `WSCALayerBacking::Flatten`, and Flatten gets its surface from `Compositor::CreateCaptureSurface` (the surface is labelled "Flattened copy (wid = %x, sid = %x)"). That is the same CompositorSW slot the gp31 `capturelog` hook logs. gp31 logged **no** capture surface while Mission Control was open (V). So no window had a flattened copy, and every clone drew nothing.

### Why exactly gray and black

- The plugin draws straight into the Dock fetch's destination, which is the scratch tile filled with 0xAA. Where neither CA nor the plugin writes a pixel, the tile stays 0xAA. The snap's gray is exactly (170,170,170) (V).
- The black (0,0,0,255) bars are pixels that CA itself touched, i.e. its clear of the parts of the Dock's tree it rendered, left transparent black and composited as opaque (I).
- The thin white strip with a blue end above the bars is the only real CA content in that rectangle. It was not identified.

### Why nothing was flattened (open; partly I)

- WindowServer does want a flat copy here. `WSWindowOrSurfaceMustFlatten` answers yes for a transformed window and for a window with incoming visible plugin-layer references.
- But the copy is made only through `WSCAWindowBacking::UpdateFlatteningIfNeeded`, which flattens only when forced, when "flatten always" is set, or once the window has been idle past the flatten delay.
- `Flatten` itself gives up before `CreateCaptureSurface` when there is no compositor for the accelerator, or when the flattening request is not valid.
- Which of these stops it on the CPU path was not found.
- **Where to look next:**
  - The flatten pixel format comes from `determine_required_pixel_format`. If that is 'RGhA', the existing remap to BGRA keeps WindowServer alive, and the line says so.
  - WindowServer has debug options that set "flatten always" (`0x80000083`) and "flatten never" (`0x800000a0`), reached from the MIG handler `_XSetDebugOptionsPSN`. A client should reach them with `SLSSetDebugOptions(0x80000083)`. The client side was not verified: whether the value is passed through unchanged, and whether it needs an entitlement.

### The piece of Finder at the bottom right (V for the code)

- For a window whose transform is more than a translation (`CGXIsTransformedWindow`, as with Mission Control's scale), the direct branch takes its source bounds from the bounding box of the transformed shape and keeps the transform alongside, but `_CGLayerKitFetch` never uses that transform. It renders the window's CA update at the display scale, offset only by the bounds' origin. So the window is drawn at full size, its top-left corner clipped to the scaled rectangle.
- In the snap, the piece's traffic lights sit 24 px from its left edge, at full size, as on the window at rest (V). The Dock seems to clip the piece at the bottom (I).
- AVFSoftMetal does not change this:
  - The fetch's `scale` is the display's (1.0), not the window's.
  - The memo serves what CA would render.
  - Snapshots and glass refuse anything but scale 1 and fall back to `caRender` (`fetchRender` in `AVFSoftMetal.mm`).
- Metal is different: its composite applies the inverse of the window's transform, so the GPU path places transformed windows correctly.

### Fix options, in order

1. **Get flattening to happen on the CPU path.** This is SkyLight's own design.
   - With a flattened copy, the clones draw through the plugin branch (RenderAffineSW, scaled).
   - Transformed windows qualify for flattening as well (`WSWindowOrSurfaceMustFlatten`), so they would stop going through the transform-blind direct branch (I).
   - **First run:** keep `capturelog`, open Mission Control. If no `by flatten` line appears, repeat after `SLSSetDebugOptions(0x80000083)`; a WindowServer restart undoes it.
   - If `by flatten` lines appear and the clones still draw gray, the next suspect is the flattened branch's RenderAffineSW on the CPU.
2. **Fallback inside AVFSoftMetal:** draw plugin windows ourselves. Wrap `windowPluginRenderBitmap` and render the window's CA update into CA's bitmap with the plugin transform (the gstate's affine).
   - This is more work: CA's renderer is per thread and is in use at that moment, so it would need a second software renderer.
3. **For transformed windows on the direct branch:** a scale-aware wrapper of `_CGLayerKitFetch`, as for the drag shift. Scale the update into the tile using the inverse of the window's transform.
   - Only worth doing if option 1 does not cover transformed windows.

## 3. The change: the capture log names the caller

+40/−3 in `avf/metal/AVFSoftMetal.mm`.

- **What changed:** `createCaptureSurfaceBGRA` now ends its log line with `, by <caller>`.
  - The caller comes from the return address, minus SkyLight's slide (`gCaptureSlide`, set where the hook is installed).
  - The 11 SkyLight call sites of the slot are named: `flatten`, `tile snapshot`, `transition`, `menu desktop`, `freeze`, `device`, `menu bar image`, `pip zoom`, `clone`, `window list`, `capture list`. Any other caller is printed as a hex address.
- **What did not change:** the remap and which lines get logged.
- **Example line** (157 bytes):
  ```
  AVFSoftMetal: WindowServer: CompositorSW::CreateCaptureSurface #2 920x436 scale 1.0 format 7 RGhA -> 4 BGRA (not drawable on the CPU), 1 remapped, by flatten
  ```
- **Test:** 15 checks, all PASS (four of them the same wrapper-return check, once per call):
  - the names of three call sites;
  - neither a call site's own address nor 0 gets a name;
  - BGRA passes through and RGhA is still remapped;
  - unknown callers are printed as an address;
  - both line kinds stay under 200 bytes;
  - the slide is taken off the return address.

## Next run, in one boot

1. Build with the change. Set the `capturelog` flag file.
2. Stage the TCC rows (section 1), then `killall tccd`.
3. Rerun S1, S2 and S4. Expect images, and `by window list` or `by device` lines.
4. Open Mission Control (S9). Expect `by flatten` lines, one per window shown.
   - If there are none, run `SLSSetDebugOptions(0x80000083)` and open it again.
   - Snap Mission Control both times.
