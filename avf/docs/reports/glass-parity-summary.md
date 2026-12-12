<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Matching Liquid Glass (glass parity), summary: the CPU compositing path

This document is a summary, edited for publication, of the project's working notes (glass-parity 1 to 10 and the tablet run reports). The original notes are mostly static analysis of Apple binaries and are not published; this summary keeps only what differed, what we changed on our side, and how it turned out. The run logs and screenshots are not published either.

## Scope

- When the VM has no GPU, WindowServer (SkyLight) composites the screen with the CPU compositor `CompositorSW`. QuartzCore's software renderer draws each window's Core Animation (CA) content.
- All the work in these notes is about that CPU path. The code is in section 6 of [`avf/metal/AVFSoftMetal.mm`](../../metal/AVFSoftMetal.mm), the plug-in loaded into WindowServer.
- Today the GPU compositing path (WS2, boot argument `avf-gpu-ws=2`) is the default. There CA draws real Liquid Glass with the tablet GPU, so this work is not needed. The screen seen in the GPU tests was the reference for the comparison below. The CPU path is for when the GPU path is turned off or cannot be used.

## What looked different from a MacBook

| Element | First look on the CPU path | On a MacBook (or the GPU path) |
|---|---|---|
| Dock | No platter; the icons sit directly on the wallpaper | A blurred glass platter |
| Control Center | Panel and modules fully transparent; later a flat grey platter | A separate glass tile per module, no large back platter |
| Menu bar | The same opaque grey across the full width | A transparent bar the wallpaper shows through |
| Notification banner | No platter, or not visible at all | A blurred glass platter |
| Finder, TextEdit | Sidebar and toolbar the same white as the content. After reactivation, the Finder sidebar items disappeared | The sidebar shows the background blurred; the toolbar has glass capsules |
| Calculator | When inactive, the body and the button areas are black | A glass body |
| Control Center text | The "Wi-Fi", "Bluetooth", "AirDrop", "Focus" titles missing, and the Bluetooth disc white | All drawn, and the disc translucent |

## Causes (in the order runs confirmed them)

The guesses of the first few rounds later turned out wrong. Below are the explanations that held in the end.

1. **Each window drawn separately.** The CPU compositor draws each window's CA content into its own buffer and then blends them. So a window's backdrop (the layer that shows what is behind it, blurred) cannot see the windows below it. The Metal path draws the windows into the framebuffer in order from the bottom, so the backdrop sees what is below. On top of that, the CPU path fetches a window in small pieces (at most 16 KB), so blurring each piece leaves a seam at every boundary.
2. **Menu bar.** "Reduce transparency" was on in the guest, so SkyLight drew an opaque substitute background. Also, the desktop capture that makes the MacBook's transparent menu bar is made only with the Metal compositor.
3. **No backdrops at all.** The base disk image's global preferences contained `CADisableBackdrops=YES`, so CA made no backdrop layers. So the many tests before that had in effect tested nothing.
4. **Solid grey.** With backdrops on, CA's software renderer did not capture backdrop layers but filled them with solid 50% grey (in a software context `CA::OGL::render_background` takes the solid-fill path instead of the backdrop visitor).
5. **Empty even through the visitor.** Sent to the backdrop visitor, nothing is drawn: the software context does not report support for in-place capture, and `capture_backdrop` also returns early on the software path.
6. **Intermediate surface.** The software renderer draws a window that has backdrops onto an intermediate surface that starts as transparent black, then writes that over the destination. So the capture sees only the window's own layers, not what is below. The Metal path passes the destination texture as CA's current surface, so it does not have this problem.
7. **WindowServer-aware backdrops.** The backdrops of the Dock, banners and part of Control Center are captured only when WindowServer invalidates them. SkyLight makes that call (`CARenderUpdateInvalidateBackdrops`) only on the Metal path. On a real Mac, the WindowServer side draws this material.
8. **Liquid Glass material.** With the CPU renderer, Liquid Glass does not come out as on a MacBook (no refraction and no glowing rim).
9. **White toolbars and sidebars.** The backdrop layers inside a window draw nothing on the CPU path, so the window's own white background shows. Forcing `capture_backdrop` (`cacapture`) leaves the capture buffer unfilled, so they come out black.
10. **The invisible banner.** Writing the diagnostic log (`glasslog`) to the guest console blocked WindowServer for 5 to 10 ms per line, at worst for over 1 second, and the banner animation passed in the meantime. The snapshots were also taken too late. With the log off, the banner is drawn.
11. **Control Center back platter.** As Control Center opens, the spring animation makes a glass platter overshoot the blur entry behind it by a few pixels. Our rule did not recognize this as "an entry under glass", so it drew the blur entry as a frosted back platter.

## What we changed on our side

Disk preparation (the `--default` arguments of [`avf/disk/stage-avf-disk.py`](../../disk/stage-avf-disk.py)):
- `.GlobalPreferences:CADisableBackdrops=false`: turns backdrop layers back on.
- `~com.apple.universalaccess:reduceTransparency=false`: turns Reduce transparency off.

The switches of the WindowServer plug-in (`AVFSoftMetal.mm`). Each switch is a file `/var/db/AVFSoftMetal.<name>` in the guest, and a `no<name>` file turns a default off. `nodefaults` turns all defaults off.

| Switch | Default | What it does |
|---|---|---|
| `backdropfill` | On | For each glass window, first composites what lies below it (the windows below, over a copy of the current screen), then draws the whole glass window on top in one pass. No seams between pieces. The window limit is `glasswindows` (default 8) |
| `backdropsurface` | On | Passes the pixels made above as CA's current surface, so CA draws onto them without an intermediate surface and the backdrop captures them |
| `cabackdrops` | On | Sends backdrops through CA's backdrop visitor instead of the solid grey |
| `ownblur` | On | Draws ourselves the glass platters that CA cannot draw in software (see below) |
| `sdftiles` | On | Draws glass made of several SDF elements, such as Control Center, as a separate tile per element |
| `memo`, `glassclip`, `capool` | On | Speed: draw each window only once per composite, clip the underlying composite to the rectangle the glass window reads, reuse CA surface buffers |
| `wsbackdrops` | Off | Invalidates the WindowServer-aware backdrops. Off because the Control Center glyphs disappear |
| `cainplace`, `cacapture` | Off | Force CA's own in-place capture and `capture_backdrop` on the software path. Experimental. `cacapture` turns toolbars black and is not used |
| `glasslog`, `glasslist`, `glassprobe`, `animwatch`, `rendersample`, `layerlog` | Off | Diagnostics: per-glass-window timing, layer list, pixel classification by re-rendering over black, white and a checkerboard, watching the frames after an animation, stack samples of slow renders, layer content dumps |

Implementation notes:
- Some switches replace one slot of QuartzCore's software context vtable with our function, or call QuartzCore functions that are not exported. At install time the plug-in checks that the target code matches macOS 27.2's QuartzCore; if it differs, it writes nothing, logs `failed` on the install line and falls back to the previous behaviour.
- A glass platter's position and radius come from `CARenderUpdateGetAllBackdropLayerInfo`, which QuartzCore exports, and from CA's backdrop list. The platter is the entry's bounds minus the capture margin.
- The look of `ownblur` uses values we chose from Apple's published description of Liquid Glass, not Apple code: 3 box blurs at 1/4 size (approximating a Gaussian), saturation 1.25, 18% white, a bright rim of 35% over the outer 1.5 px and 12% out to 3 px, corner radius 24. The numbers can be changed in the file as `corner tint saturation`.
- `ownblur` skips these entries: entries inside a window (toolbars: the window's own content covers them), a blur entry under a glass platter (when 90% or more of the platter lies inside the blur entry), blur entries with radius 0, and entries a window covers. Whether an entry is covered is decided by comparing up to 256 points before and after the render. Blurred results are cached.
- `sdftiles` walks the sublayers of a glass backdrop layer with CA's rules (hidden, opacity, position, anchor, transform) to find the SDF elements, and draws a rounded tile for each element. The tiles are lighter than the platter (tint 0.08, blur 8, rim 0.5). Cases such as rotation, perspective or uneven corners fall back to a single platter.
- Log lines are kept shorter than 200 bytes, because the guest console breaks lines there, and entry lines are written only when they change (at most once a second, and every 30 seconds).

## Results

Confirmed on the tablet:
- Right after backdrops were turned on, all CA backdrops came out 50% grey; `cabackdrops` then removed the grey.
- With `ownblur` the Dock's and Control Center's platters became blurred glass. The menu bar is transparent, as on a MacBook.
- After the log cost was fixed, the median `ownblur` time for windows with nothing to blur (Finder and others) is 0.05 ms or less.
- Control Center's opening animation runs to the end on the CPU path too. With the diagnostic log on, though, composites are a little over 0.2 seconds apart, so the frames are sparse.
- `sdftiles`: Control Center's 11 modules came out as separate glass tiles at almost the same places as on the GPU screen. The Software Update banner shown at startup was also drawn as one tile. After later runs also passed with the back platter fix, it became a default.
- A test banner raised without the diagnostic log showed as glass in a 2-second snapshot. The banner issue is closed.
- Speed: with five glass windows (when Control Center opens) a composite took several seconds. Fixed by raising the glass window limit to 8 and reusing CA surface buffers (`capool`).

Open:
- Toolbars and sidebars are white. On the GPU the Finder sidebar shows the background blurred and the toolbar capsules are glass. This needs the content inside the window to be blurred, so the render order has to change; not done yet.
- The black body of the inactive Calculator is assumed to be Calculator's own layer drawing black over the backdrop; not fixed.
- Some Control Center titles are missing and the Bluetooth disc is white. Only the diagnostic (`layerlog`) is in place.
- The tiles are whiter than on the GPU, and the refraction and rim lens effects are not imitated.
- When an app opens, the CA render of the Dock area takes 0.2 to 0.6 seconds per composite. The samples show the Dock's time going to CA's Liquid Glass filter reading a half-precision texture one pixel at a time, and the desktop's to software alpha blending.
- This code is fitted to macOS 27.2's QuartzCore. On other versions the check fails, so the affected features turn off (falling back to grey or transparent).
