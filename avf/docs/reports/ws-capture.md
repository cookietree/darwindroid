<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# WindowServer abort on window capture (CPU path): capture surfaces in BGRA

> This is a cleaned copy of the project's working notes. Addresses, offsets and code inside Apple's binaries are left out.

- **The change:** in [`avf/metal/AVFSoftMetal.mm`](../../metal/AVFSoftMetal.mm); it only adds lines (+52).
- **Checks:**
  - The change applies cleanly from the repository root.
  - The `-O2 -Wall -Wextra` object build gives only the 2 old warnings, and still has no `_CG` symbols.
  - The new host test passes (below), and the [cpu-speed](cpu-speed.md) and gp24 host tests still pass.

## Cause

What follows was checked against SkyLight in macOS 27.2.

1. `WS::Capture::create_iosurface_for_window_list` chooses the capture's pixel format. It picks either 'BGRA' or 'RGhA' (half float):
   - **'RGhA'** in two cases:
     - the capture has no stream and the client's options ask for dynamic range. `WSCaptureCreateIOSurfaceMachPortForWindowList` passes that request on. Digital Color Meter asks for it. It reaches WindowServer through `_XHWCaptureWindowListToIOSurface`, which is the crash's path.
     - the capture has a stream in a high dynamic range mode, and the display's framebuffer is itself a deep format ('RGhA', '&RhA', 'RGfA' or 'l64r').
   - **'BGRA'** otherwise.
2. The capture surface comes from the display's compositor through `Compositor::CreateCaptureSurface`. On the CPU path that compositor is `CompositorSW`.
   - `CompositorSW::CreateCaptureSurface` is the only place that makes a `CaptureSurfaceSW`.
   - Its IOSurface is "CaptureSurface (sw)", made by `WSIOSurfaceCreateWithFormat` in the requested format.
3. Both `CaptureSurfaceSW::Populate` variants then call `WSCompositeDestinationCreateWithIOSurface` directly, inside SkyLight (no GOT entry).
   - That function accepts only 32ARGB, 'BGRA', 'RGBA', 'R10k', 'l10r', 'b64a' and 'RGfA'.
   - For any other format it logs "Unimplemented pixel format" and aborts. That is gp26's crash.

So the CPU destination can draw a capture only in 'BGRA', 'l10r', 'RGfA' or 'b64a' (of the formats a capture can ask for), and a dynamic-range capture asks for 'RGhA'.

## Fix

The chosen option: make the capture use a format the software path supports.

- **The hook:** a wrapper on `CompositorSW`'s `CreateCaptureSurface` vtable slot (`createCaptureSurfaceBGRA`). It changes any format the CPU destination cannot draw to 'BGRA' and calls the original method.
- **How it is installed:** the same way as the existing CompositeLayersToDestination, FillSurface and CopySurface hooks (`hookCompositorSW`).
  - It checks that the slot points at the method macOS 27.2 has there, and checks the method's code before changing anything.
  - It is installed independently of `nocarry`.
- **Why BGRA:**
  - The client's `create_image_from_iosurface` (CGSCapture.c) makes a CGImage only from 'BGRA' or 'RGhA'. Any other format, 'RGfA' included, returns no image. So switching to RGfA would stop the abort but give clients no image.
  - The CPU path's framebuffers are 'BGRA' already, so a BGRA capture loses nothing that is on screen.
  - The other ten SkyLight callers of the slot already ask for 'BGRA'.
- **Rejected options:**
  - *Interposing `WSCompositeDestinationCreateWithIOSurface`:* not possible through the GOT, because the call is direct. It would also mean converting after every capture.
  - *The Metal capture path:* it would need CompositorMetal running on the software device.
- **Flags:**
  - On by default, including with `nodefaults`, because it prevents a crash.
  - `/var/db/AVFSoftMetal.nocapturebgra` leaves the slot alone.
  - `/var/db/AVFSoftMetal.capturelog` logs every capture surface. Without it, only the first 8 surfaces, the first 8 remaps, and then every 1000th are logged. WindowServer makes surfaces of its own (for example the menu bar's per-connection images), so those first 8 may be used up before a test starts.
- **Host test** (kept with the working notes, not published):
  - It calls the wrapper from assembly with the registers set as SkyLight's caller sets them, and replaces the original method with an assembly fake that records every argument register.
  - Result: formats 'BGRA', 'l10r', 'RGfA' and 'b64a' pass unchanged; every other format becomes 'BGRA'. All other registers arrive unchanged, the return value passes through, and the log limits and `capturelog` work.

## GPU path (WS1, AVFRemoteMetal)

It does not share the abort.

- With `avf-gpu-ws=1`, SkyLight composites with `CompositorMetal`.
  - Captures come from `CompositorMetal::CreateCaptureSurface` as `CaptureSurfaceMetal` and are drawn into a Metal texture, not through `WSCompositeDestinationCreateWithIOSurface`.
  - The hook is installed, but this slot is never called there.
- An 'RGhA' capture on WS1 would need an RGBA16Float texture on the remote device. Mali supports that format natively, but this is untested.
- If WS1's gate fails and WindowServer falls back to the software device, the path is CompositorSW again, and this fix applies.

## Mission Control thumbnails

The abort probably does not explain them. Mission Control did not restart WindowServer, and the window clones Mission Control is likely to use already ask for 'BGRA' (`CreateCloneOfWindow`).

The `capturelog` lines in step 4 below will show whether Mission Control makes capture surfaces at all, and of which size and format. If the lines show 'BGRA' and the thumbnails are still gray, it is a separate bug in what gets drawn into the clone. (The follow-up is [ws-capture2.md](ws-capture2.md).)

## Guest test

Run from the guest console as root, with the user (uid 501) logged in.

- `launchctl asuser 501` puts a command into that user's GUI session, so it can reach WindowServer. A plain root shell outside the session may fail to connect, which has nothing to do with this bug.
- The "as root" lines run as uid 0 in that session. The "uid 501" lines run as the user.
- WindowServer's lines appear on the console as `fd2: pid <ws> WindowServer: AVFSoftMetal: WindowServer: ...`.

```sh
touch /var/db/AVFSoftMetal.capturelog          # log every capture surface; read at WindowServer's start
# restart WindowServer or reboot, log in as uid 501, then:
R() { launchctl asuser 501 "$@"; }                 # uid 0 in the user's GUI session (functions, as zsh does not split variables)
U() { launchctl asuser 501 sudo -u '#501' "$@"; }   # uid 501

# 1. the display
R screencapture -x /tmp/sc-root.png;  sips -g pixelWidth -g pixelHeight -g bitsPerSample /tmp/sc-root.png
U screencapture -x /tmp/sc-501.png;   sips -g pixelWidth -g pixelHeight -g bitsPerSample /tmp/sc-501.png

# 2. the Finder window: CGWindowListCreateImage (JXA), then screencapture -l of the same window
U open /Applications
cat > /tmp/cgshot.js <<'EOF'
ObjC.import('CoreGraphics'); ObjC.import('AppKit');
function run(argv) {
  var out = argv[0];
  var info = ObjC.deepUnwrap(ObjC.castRefToObject($.CGWindowListCopyWindowInfo($.kCGWindowListOptionOnScreenOnly, 0))) || [];
  var w = info.filter(function (i) { return i.kCGWindowOwnerName === 'Finder' && i.kCGWindowLayer === 0; })[0];
  if (!w) return 'no on-screen Finder window';
  var b = w.kCGWindowBounds;
  var img = $.CGWindowListCreateImage({origin: {x: b.X, y: b.Y}, size: {width: b.Width, height: b.Height}},
                                      $.kCGWindowListOptionIncludingWindow, w.kCGWindowNumber, $.kCGWindowImageBoundsIgnoreFraming);
  var width = img ? $.CGImageGetWidth(img) : 0;
  if (!width) return 'window ' + w.kCGWindowNumber + ': no image';
  $.NSBitmapImageRep.alloc.initWithCGImage(img).representationUsingTypeProperties($.NSBitmapImageFileTypePNG, $())
    .writeToFileAtomically(out, true);
  return 'window ' + w.kCGWindowNumber + ': ' + width + 'x' + $.CGImageGetHeight(img) + ', ' +
         $.CGImageGetBitsPerComponent(img) + ' bits per component -> ' + out;
}
EOF
chmod 644 /tmp/cgshot.js
R osascript -l JavaScript /tmp/cgshot.js /tmp/cg-root.png
U osascript -l JavaScript /tmp/cgshot.js /tmp/cg-501.png
U screencapture -x -l <window number printed above> /tmp/win-501.png

# 3. Digital Color Meter: move the pointer over the desktop and a window for a few seconds, then quit it
U open -a 'Digital Color Meter'

# 4. Mission Control: on, take a screenshot of the thumbnails, off
U open -a 'Mission Control'; sleep 3; R screencapture -x /tmp/mc.png; U open -a 'Mission Control'
```

### What to expect

**At WindowServer's start:**

```
AVFSoftMetal: WindowServer: CompositorSW::CreateCaptureSurface hook in vtable slot 0x...
```

If you see `CompositorSW::CreateCaptureSurface hook: not the SkyLight of macOS 27.2` instead, the fix is not active, and step 3 will still abort.

**Steps 1 and 2:**
- Each capture logs lines like:
  ```
  CompositorSW::CreateCaptureSurface #N <w>x<h> scale <s> format 4 BGRA, 0 remapped
  ```
  The PNGs have 8 bits per sample. The JXA line ends in `8 bits per component -> /tmp/cg-...png`.
- If a step logs `format 7 RGhA -> 4 BGRA (not drawable on the CPU), <k> remapped`, that client asked for dynamic range. Before this fix, that step would have aborted WindowServer.
- If the root or uid 501 picture shows only the wallpaper and menu bar, or the JXA line prints `no image`, Screen Recording (TCC) refused window contents. That is not this bug; check it for the user in System Settings.

**Step 3:**
- Expect at least one line:
  ```
  CompositorSW::CreateCaptureSurface #N <w>x<h> scale 1.0 format 7 RGhA -> 4 BGRA (not drawable on the CPU), <k> remapped
  ```
- The meter shows the screen and its values follow the pointer.
- WindowServer is not restarted: no lock screen, and no `SkyLight says: Unimplemented pixel format of 1380411457` on the console.
- The line `Digital Color Meter: no device outside WindowServer` is expected and harmless. It means only WindowServer gets the software Metal device.

**Step 4:**
- No restart.
- Keep the `CreateCaptureSurface` lines logged while Mission Control was open, together with `/tmp/mc.png`. Their sizes and formats show whether the thumbnails come from this path (see "Mission Control thumbnails" above).

**To confirm the cause:** touch `/var/db/AVFSoftMetal.nocapturebgra` and restart WindowServer. Step 3 should then abort as in gp26.

Remove `capturelog` afterwards: with it, every menu-bar update logs a line.
