<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# CPU-path speed: one render per window and tile, clipped glass passes, a speed log

> This is a cleaned copy of the project's working notes.

The change is in [`avf/metal/AVFSoftMetal.mm`](../../metal/AVFSoftMetal.mm) (254 lines added, 101 removed). The host test that came
with it (`cpu-speed-test.mm`) is kept with the working notes and not published.

- **Contents of the change:**
  1. the memo, on by default, now cut into tiles and kept per fill (section 2);
  2. `glassclip`: each nested glass pass composites only the rect its glass window reads (section 3);
  3. `speedlog`: a timing line per second, plus a line for each slow composite. These are the A/B's deciding lines (section 4);
  4. the layerlog follow-up, which walks into hosted contexts (section 5).

**V** means checked against macOS 27.2's SkyLight and QuartzCore. **I** means inferred. Addresses and offsets inside those binaries are left out of this copy.

## Short answer

- **Where the time went** (the glass-parity tablet runs; see [glass-parity-summary.md](glass-parity-summary.md)):
  - Every fetch was a whole `CARenderOGLRender` of its window for a chunk of 1 to 3 rows.
  - Every glass window added a nested pass that re-composited every layer below it over the whole frame.
  - With 4 glass windows, that made 4 full-frame passes before the main pass, each re-rendering the windows below chunk by chunk.
- **Change 1, memo (default on).**
  - A window's update is rendered in tiles of 256 rows by 256 columns or more. Each tile is rendered at most once per display composite, and every fetch inside it is served by a copy.
  - The memo spans the nested passes and the main pass, so a window under glass is rendered once per composite, not once per pass and chunk.
  - Narrow fetches are now served too: corners, separators, and the strips of a clipped pass.
  - The two fills each have their own memo, so no fetch falls back to CA because of the other fill.
  - Windows with backdrop layers stay as they are: the glass path already renders those once per composite.
- **Change 2, glassclip (default on).** A nested pass sets the destination rect to the glass rect, so SkyLight's walk draws only that rect. The pixels inside the rect are the same as a full pass gives.
- **Host test** (a fake SkyLight walk and a fake CA over a 7-layer scene with 2 glass windows):
  - All four combinations of the two flags give a framebuffer byte-identical to the old behaviour, on a full composite and on a partial "scroll" composite.
  - A full composite went from 13403 fetches and 10580 CA renders to 7236 fetches and 23 CA renders.
- **Flags:**

  | Flag | Effect |
  |---|---|
  | `nomemo` | turns the memo off |
  | `noglassclip` | turns the clip off |
  | `nodefaults` | turns both off, with the other built-in defaults |
  | `memoglass` | also memoizes windows with backdrop layers |
  | `speedlog` | the timing lines |
  | `memolog` | the existing per-memo lines (format updated) |

- **A/B plan:** section 7. Two boots with the same scene:
  - A: `nomemo noglassclip speedlog`, which behaves as the current tree;
  - B: `speedlog` alone.

  The `speed:` lines decide it. Keep glasslog, memolog and layerlog off in the timing boots: at gp24o #70, own blur's log step alone took 390 ms.
- **The 319 ms own blur (#69):** I agree it was a stall, not work. #65 did the same blur (window 30, the same 768,0 512x744 rect, "1 blurred, 0 cached") in 6.10 ms. The same run has more such stalls: #65 CA 547.1 ms, #68 CA 411.4 ms, and #70's 390 ms log step. `rendersample` would tell CPU starvation from page-ins. See section 6.
- **The accent tint:** section 6. The deeper-blue tiles are the toggles that are on (AirDrop, Focus), which take the accent colour. sdftiles draws every tile with one neutral tint. The node-walking layerlog should show what those tile layers carry.

## 1. What was slow

From the glass-parity tablet runs (gp20o and gp17o):

- **Chunks.** SkyLight's `layer_blit_entry` cuts each blit entry into chunks that fit a 16 KB scratch: 1 to 3 rows of a 1240-pixel entry. Each chunk's fetch is a whole CA render of the window's update.
  - Safari: 2094 fetches over 4 passes for 758 rows.
  - Dock: 2015 over 3 passes.
  - Control Center: 604.
- **Nested passes.** glassBegin re-composites every layer below each glass window into a full-frame surface, bottom first. The passes stack: composite #266 had below times of 80 ms, 877 ms, 1877 ms and 1915 ms, then about 1.8 s in the main pass.
- **The old memo** (off by default) rendered 128-row bands across a window's whole width. A fetch under 64 columns, or under half the window's width, still went to CA. Every strip of a pass clipped to a glass rect would have been such a fetch.

## 2. The memo, on by default (section 4 of the file)

- **Tiles.** A memo (one window update, one fill, one display composite) is cut into tiles of `kMemoBand` = 256 rows by `kMemoTile` = 256 columns. A memo wider than 16 tiles gets wider tiles.
  - A fetch finds the tiles it needs that nobody has started. It marks each run of them and renders each run with one CA render: a fetch across the whole width renders the band at once.
  - It then waits for the tiles other blit threads are rendering, and copies its rows.
  - A thread never waits while it holds a tile, so threads cannot deadlock.
- **Any width.** Every fetch inside the memo is served. A narrow fetch costs one tile once per composite, instead of one CA render per 1 to 3 rows.
- **Per fill.** layer_blit_entry leaves 0x00 under a fetch whose format has alpha and 0xAA under the others (header of 4.). b47 showed that one window has fetches of both fills.
  - Before, a memo took the fill of its first fetch, and fetches of the other fill went to CA ("on the other fill").
  - Now each (update, fill) pair has its own memo, which starts its tiles from that byte. `kMemos` rose from 32 to 48, the per-composite cap from 64 MB to 96 MB, and the buffer pool from 4 to 8.
  - **A latent bug went with it.** After a fetch rendered one band, a later band of the other fill made it return false. CA then rendered with the renderer still pointed at the band, so that fetch's own pixels were never drawn. That path no longer exists.
- **Scope.** The memo spans the nested passes and the main pass of one display composite (`gCompositeDepth` 1).
- **Windows with backdrop layers go to CA, as before** (`memonoglass` is now the default).
  - The glass path already renders the filled glass windows once per composite (glassServe).
  - The rest keep their exact old look: a fifth glass window, a group with glass, a displaced one.
  - `memoglass` memoizes them too, as the old memo did. It is faster for those windows, but their glass would then blur over tiles instead of 1 to 3 rows: a change of look.
- **What stays the same:** a memo is made from the first fetch's source (its redrawn region within its bounds) at integer scales; fetches with another drag shift still go to CA; memozero still works.
- **`memolog` line** (format updated):
  `memo window 26 backdrops 0 ink 812: 1080x688 fill aa shift 0,0, 1412 fetches, 9 CA renders of 15 tiles (256 wide), 1412 served (40 narrow)`
  The composite line now counts memos rather than windows, and its "CA renders" includes the tile renders.

## 3. glassclip (section 6 of the file, before glassBegin)

The composite destination carries a rect (max exclusive). For each nested pass, glassBegin sets it to the glass rect and sets it back afterwards. Why that is safe:

- **V** `CompositorSW::CompositeLayersToDestination` only checks that the rect is well ordered. For an IOSurface destination it takes the surface's own base and row bytes, not offset by the rect, and hands the rect to `layer_tile_walk`.
- **V** `layer_tile_walk` clamps every piece it recurses into to the bounds it is given, and emits each blit entry with exactly those bounds. So no entry leaves the rect.
- **V** `layer_blit_entry` addresses each pixel relative to the rect's corner.
- **So the pass draws the rect alone, with the rect's corner at the surface's first pixel.**
  - glassCopyFrame writes the framebuffer's rect to that place.
  - glassRender reads it from there (`Glass::originX/originY`).
  - The pixels inside the rect are what the full pass would have put there. Pixels outside it were never read.
- **Scale.** The clip applies only at destination scale 1 (a destination scale of 0 or 1 means none, as `layer_tile_walk` reads it). The rest of the glass path assumes scale 1 anyway.
- **What it saves.** Every layer below each glass window used to be fetched and blitted over the whole frame. Now only the glass rect is: Control Center's 512x744 at gp24o #69 instead of 1280x800, and the menu bar's rect, its own rows plus the 32-row margin, instead of 1280x800.
  - In the host scene, fetches fell from 13403 to 7236.
  - With the memo on as well, what remains in a pass is mostly copies.
- **I** In the nested pass, `layer_tile_traverse` still visits every layer below and calls `CARenderUpdateAddedAllContexts`, as before. That cost is per layer, not per pixel.

## 4. speedlog (new; `/var/db/AVFSoftMetal.speedlog`)

Counters are always kept: one atomic increment per fetch, and one per tile-run or glass render. Lines are printed only with the flag.

- **Once a second, if there were display composites:**
  `speed: 1.0 s: 24 composites 412 ms (max 61 #1234), below 120 ms, 31 passes; to CA 210, memo 1180 (14 renders), glass 33 (3 renders)`
  - **composites … ms:** the summed time of the display composites. This is WindowServer's composite busy time in that second; the max is given with its serial.
  - **below:** time spent before the main pass (glassBegin's copies and nested passes); **passes** is how many nested passes ran.
  - **to CA:** fetches that went to a CA render of their own.
  - **memo:** fetches served from a memo, with the CA renders of tile runs.
  - **glass:** fetches served from a glass render, with those renders.
- **For each display composite over 100 ms, at most 10 a second:**
  `speed: composite #1234 412.1 ms: below 300.2 ms (3 passes), main 110.3 ms; to CA 120, memo 600 (40 renders), glass 80 (3 renders)`
- Both lines stay under 200 bytes at the widest numbers (194 in the test).

## 5. layerlog follow-up: into hosted contexts

- **Why gp24o printed nothing.** It printed "5 walked (9 nodes up), 0 printed" twice. The backdrop's layer node sat 9 nodes below the top. The top node's layer tree held only 5 layers. So the path from the top to the backdrop leaves that tree: Control Center's content is a hosted context, as guessed earlier.
- **What the walk does now.** After the window's own tree, layerlog walks the update's layer nodes.
  - **V** LayerNode keeps its sublayer nodes in a linked list, as `LayerNode::hit_test_sublayers_` walks them, and each node points at its layer. The new walk follows the same list.
  - A node whose layer the walk has not reached yet starts a layer walk of its own (a hosted context's root). That walk is placed by the node's transform (sdfToRoot), so each layer prints once.
- **Lines.** The per-layer lines keep their format; depth may now reach 31. Lines per log rose from 60 to 100. The summary gains `; N nodes, M hosted`:
  `layers window 30: 214 walked (9 nodes up), 100 printed, 37 more; 240 nodes, 1 hosted; 1.2 ms`
- **What to look for (I):**
  - "1 hosted" or more: the hosted context was reached.
  - The titles are text layers, so they should have `cont` set. Compare a title's line (Wi-Fi's title, around x 1010 to 1060, y 55 to 70) with a subtitle that does draw: opacity, `comp` (a vibrancy compositing filter is likely), `filt`.
- **Host test.** A root with a host layer, and a hosted context (a platter and two titles) reachable only through the nodes. The titles print once, at the right screen rects, with "4 nodes, 1 hosted".

## 6. Answers to gp24's other items

- **Item 1, #69's 319 ms own blur.** Probably a stall, not work.
  - At #65 the same window drew the same blur in 6.10 ms: window 30, the same 768,0 512x744 rect, "1 blurred, 0 cached, … 1 under glass". At #69 the same line reads 319.10 ms.
  - The run has other stalls of the same size: CA 547.1 ms at #65 against 7.7 to 85.8 ms elsewhere, CA 411.4 ms at #68, and at #70 own blur's log step ("log 390 ms") took 390 ms. The log step is the layerlog and glasslog writes.
  - Two causes fit: the vCPU not running, or stderr blocking.
  - To decide, `rendersample` gives the counters line: whether the thread ran, whether CPUs were busy, page-ins. A timing boot with the logs off removes the second cause.
- **Item 3, the accent tint (I).**
  - The deeper-blue tiles are AirDrop, Focus and the Focus-row icon tile. On the GPU these are the toggles that are on, which take the system accent colour.
  - sdftiles draws every SDF element as one neutral glass tile (`gTileTint`), and own blur reads no per-element colour.
  - The accent probably comes from the element's fill colour, or from a colour filter or background colour on the active tile's layer.
  - Next step: one layerlog boot with Control Center open. Compare the AirDrop tile's lines with Wi-Fi's (`bg`, `comp`, `filt`, `cont`), then give sdftiles a per-tile tint from what differs. Not in this diff.

## 7. Tablet A/B plan

Flags are read when WindowServer starts, so each arm is a boot.

| Boot | Flags in `/var/db` | Meaning |
|---|---|---|
| **A** | `AVFSoftMetal.nomemo`, `AVFSoftMetal.noglassclip`, `AVFSoftMetal.speedlog` | as the current tree, with the timing lines |
| **B** | `AVFSoftMetal.speedlog` | the new defaults |
| C (optional) | `noglassclip`, `speedlog` | the memo alone, to split the gain |
| D (optional) | `nomemo`, `speedlog` | the clip alone |

Keep `glasslog`, `memolog` and `layerlog` off in A and B (section 6: logging stalls). Keep the other flags as in gp24, for example `sdftiles`.

**The scene.** Run the same steps in each boot, noting the wall-clock time of each step so the `speed:` lines can be cut into phases:

1. Idle desktop, 10 s.
2. Open Finder, wait 5 s. Open Safari on a page, wait 5 s. (Launch.)
3. Drag the Safari window around for about 5 s. (Drag.)
4. Scroll Safari for 5 s, then a Finder list for 5 s. (Scroll.)
5. Open Control Center. Take snaps at 2 s and 4 s, then close it. (CC.)
6. Take snaps of Finder (sidebar items, toolbar), Safari's toolbar, and the menu bar.

**The deciding lines:**

- **`speed: 1.0 s: N composites X ms (max Y #S), below B ms, P passes; to CA C, memo M (R renders), glass G (H renders)`.** Per phase, the median and maximum of X, and the sum of C.
  - X is WindowServer's composite time per second. This is the number that should fall.
  - C is the number of per-chunk CA renders. In B the memo serves the plain windows' fetches, so C should keep only the glass windows that the glass path does not fill (a fifth one, a group, a dragged one). In A it runs to thousands per second.
  - B, the time before the main pass, should fall with the clip: compare A against D.
- **`speed: composite #S T ms: below … main …`.** The number of such lines per phase and the worst T. Composites over 100 ms should be rarer in B, and B should have none over 1 s that A does not.
- **The sweep.** Its app-launch timings, against the built-in app sweep now running (the current tree, as A).

**B keeps the defaults if:**

1. its snaps match A's: Finder's sidebar items and toolbar buttons, Safari's toolbar, the Control Center tiles and their titles, the menu bar, and no seams at 256-row or 256-column tile edges;
2. X per second is lower in drag, scroll and CC;
3. no composite is slower than A's worst in the same phase.

**If a snap differs,** boots C and D tell which change it is. `nomemo` or `noglassclip` turns that change off. `memolog` then shows the memo's ink per window, with the "(off)" memos that hit the 96 MB cap.

## 8. Checks done on the host (macOS 26)

All built from the patched file (these host tests are kept with the working notes, except `test-soft-metal`):

| Test | Result |
|---|---|
| `test-gp7` | the same output as gp9's |
| `test-ownblur7` | the same PNG as gp7's |
| `test-soft-metal` | the same output as before (glass-parity 6) |
| `test-gp10` | 0 failed; the same tiles PNG as gp20's |
| `test-gp8` | the same output with timings masked |
| `test-gp9`, `test-gp20` | as before (timings differ) |
| `test-gp24` | 0 failed; its layerlog lines unchanged, its summary line gains "; 1 nodes, 0 hosted" |
| `cpu-speed-test` | 10 checks, 0 failed (below) |

The cpu-speed host test drives fetchRender, memoServe, glassBegin, glassServe and glassRender through a fake `CompositeLayersToDestination`:

- **The fake walk:**
  - blit entries are clamped to the destination rect, cut at every layer edge, and fetched in chunks of 1 to 3 rows on several threads;
  - pixels are addressed from the rect's corner;
  - garbage is written into the surfaces below before every composite, so a read outside a pass's rect would show.
- **The fake CA:**
  - each pixel is a function of its place in the update;
  - a glass window blends over what lies under it;
  - one window has holes, so a fill served from the other fill's memo would show.
- **Results:**

  | Mode | Full composite | Scroll composite |
  |---|---|---|
  | both off (the reference) | 13403 fetches, 10580 CA renders | 1551 fetches, 1252 CA renders |
  | memo alone | 13403 fetches, 16 CA renders (14 tile runs, 2 glass) | 6 CA renders |
  | glassclip alone | 7236 fetches, 5773 CA renders | 1491 fetches, 1192 CA renders |
  | both (the defaults) | 7236 fetches, 23 CA renders (21 tile runs, 2 glass) | 10 CA renders |

  Every mode gives the reference's bytes.
- **Other checks:**
  - At scale 2, glassclip is not applied.
  - Every render's rect matched its destination, and nothing was written outside a surface.
  - Tile runs: a 16-column fetch renders one tile; a fetch inside it renders nothing; a fetch over 3 unrendered tiles renders one run; a fetch over 4 tiles with the last already rendered renders one run of 3.
  - The defaults: `nomemo`, `nodefaults`, `memoglass`.
  - speedlog's widest lines.
  - The node walk (section 5).
- **Mutations are caught:**
  - glassRender reading at the framebuffer's origin with the clip on fails both clip modes;
  - a memo keyed without the fill fails both memo modes.

**Build.** The test builds next to a copy of `avf/metal/AVFSoftMetal.mm` with `-DAVF_SOFT_METAL_TEST`, as `avf/metal/test-soft-metal.mm` does, and runs with an empty flag directory (the built-in defaults).

**Object build.** `-O2 -Wall -Wextra` gives only the 2 old missing-field warnings. `nm` finds no `_CG` symbol.

**Not testable on the host:** the real SkyLight and CA. The fakes follow the behaviour described in section 3. The tablet A/B is the real test.

## 9. Next steps (not in this diff)

- **Reuse across composites.** When a glass window's rect and every layer under it are unchanged since the last composite (`CARenderUpdateCopyRegion` empty, the same seeds), its surface below could be kept and its nested pass skipped. The risks are occluded changes, hosted contexts and animations, so it needs its own flag and an A/B. B's `below` numbers will show whether it is worth doing.
- **More glass windows.** `kGlassWindows` is 4: a fifth glass window is left to CA (grey glass). Raising it would change how such a window looks, though with the clip each extra pass now costs only its rect.
- **`memoglass`.** Worth an A/B for scenes with more than 4 glass windows.

## 10. Rules

- No Apple disassembly goes into the repository; this work was done without adb or WSL.
