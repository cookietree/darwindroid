<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# gp32: why composites take 3.7 to 16 s once Control Center opens, where the page faults come from, and a fix (CPU path, macOS 27.2)

> This is a cleaned copy of the project's working notes.

This report reads the gp32 speed lines, the gp32 guest console (all four runs are in one boot) and the gp28 speed lines (run logs are not published), and checks QuartzCore's behaviour in macOS 27.2. Addresses and code inside Apple's binaries are left out of this copy. **V** means checked in QuartzCore or seen in the logs. **I** means inferred.

## Short answers

1. **What allocates fresh memory on every CA fetch: CA's software renderer, not our code and not sdftiles.**
   - Every software surface CA makes takes its pixels from `CA::Render::aligned_malloc`, which maps fresh anonymous memory (page-rounded, read-write, VM tag 51) for each one (V).
   - `aligned_free` and `aligned_release` (the data provider of an image) unmap the memory again (V).
   - So every surface a render makes is new zero-filled memory, faulted in page by page and unmapped afterwards. Guest pages are 16 KB, not 4 KB.
   - About 100 faults per CA fetch therefore means about 1.6 MB of fresh pages per fetch in B and D, and 472 faults (about 7.7 MB) in A.
   - Our own buffers are small next to that:
     - The glass renders, sdftiles' tiles included, cost 37 to 100 thread-ms per slow composite, against 4000 to 5000 for CA.
     - Memo tiles come from a pool.
     - The CA branch of `fetchRender` allocates nothing.
2. **Why it happens at Control Center (I, strongly supported).**
   - With Control Center open there are five windows with glass: Control Center, the menu bar, the Dock, Safari and Finder.
   - backdropfill took at most 4 glass windows (`kGlassWindows = 4`), counting from the top. So the fifth one, Finder by this reading, was rendered by CA one fetch at a time.
   - memo leaves windows that have backdrop layers to CA. Each fetch covers a run of rows, and for each one CA rendered the window's update again: backdrop capture, blur and glass filter, every surface freshly mapped.
   - This happens in the nested pass of every glass window above it and again in the main pass.
   - In the slow composites the CA fetches cost 2.1 to 11 ms each. In the composites around them the same number of fetches cost 0.02 ms each.
3. **sdftiles is not the cause. C was different because its Safari crashed.**
   - The guest console has `AMFI: Denying core dump for pid 2215 (Safari)` at about 21:10:40 (guest clock), during C's drag. Safari was not relaunched before C's Control Center step (V).
   - So C opened Control Center with four glass windows, and nothing was left over.
   - The other evidence points the same way:
     - gp28 A and gp28 B both ran with sdftiles on, and both had the slow Control Center composites (V).
     - The sdftiles code only reads CA's layers and only changes the pixels of own blur's fill (V).
4. **Fix, in [`avf/metal/AVFSoftMetal.mm`](../../metal/AVFSoftMetal.mm) (on top of [ws-capture2](ws-capture2.md)):**
   - backdropfill now takes up to **8** glass windows. The file `/var/db/AVFSoftMetal.glasswindows` with a number from 1 to 8 sets a lower limit; 4 restores the old behaviour.
   - **capool** pools CA's buffers, as requested (built-in default; `nocapool` turns it off). QuartzCore's GOT slots for `mmap` and `munmap` are pointed at our functions.
     - Only `aligned_malloc`'s call, identified by its return address and its exact arguments, gets a block from a pool of size classes. A reused block is zeroed over the size asked, so it reads exactly like a fresh map.
     - Only `aligned_free` and `aligned_release` return blocks to the pool. Every other call goes straight on to `mmap` or `munmap`.
     - At most 96 MB is kept idle, each block for at most 5 s.
   - **A new speed-log line after each slow composite** names the window whose CA fetches took the most time, and why they went to CA (over the glass-window limit, in a group, glass render declined, backdrop layers not filled, or memo's). A second line per speed line gives the pool's counts.
   - A new host test (kept with the working notes, not published) runs 40 checks, all PASS. The existing `avf/metal/test-soft-metal.mm` also passes, and the bundle source compiles with `-Wall` and no warnings.

## 1. The slow composites (V)

| run | flags | composite | ms | to CA | CA thread-ms | faults | ms / CA fetch | faults / CA fetch |
|---|---|---|---|---|---|---|---|---|
| A | nomemo noglassclip | #212 | 15862 | 1956 | 21995 | 923669 | 11.2 | 472 |
| B | defaults | #199 | 3850 | 1706 | 4137 | 166241 | 2.4 | 97 |
| B | | #200 | 3863 | 1582 | 4265 | 164533 | 2.7 | 104 |
| B | | #201 | 4695 | 2108 | 5028 | 233446 | 2.4 | 111 |
| D | B, no cc snaps | #338 | 4737 | 1699 | 4981 | 165254 | 2.9 | 97 |
| D | | #339 | 3676 | 1576 | 4088 | 162732 | 2.6 | 103 |
| D | | #340 | 4182 | 2095 | 4381 | 230197 | 2.1 | 110 |

For comparison:
- B a few seconds later: 5295 CA fetches in 1 s cost 137 thread-ms and 7791 faults, so 0.026 ms and 1.5 faults per fetch.
- C with Control Center open: 6988 CA fetches cost 135 thread-ms.

What the table shows:
- **The same sequence in B and D.** B's #199, #200, #201 and D's #338, #339, #340 have almost the same counts: CA 1706/1699, memo 1130/1127, glass 2669/2655. Each has 4 passes and 4 glass renders.
- **Timing against the Control Center taps.**
  - In D, the first slow composite starts about 1.3 s after the tap (21:14:32). The close tap (21:14:38) comes as the first ends, and the third renders the closing.
  - B is the same, starting about 3 s after its tap.
  - A has a single 15.9 s composite covering both open and close.
  - The first second after the tap is cheap in every run (D: 11 composites, 356 ms).
- **The time and the faults scale together.** It is 19 to 30 µs of CA thread time per fault (A 24, B 22 to 26, D 19 to 30). That fits CA making surfaces sized by the backdrop's area for every fetch, with every byte of them newly mapped.
- **gp28 had the same composites** (V, the gp28 speed lines; see [gp28-speed.md](gp28-speed.md)), with sdftiles on in both runs:
  - A (memo off): #260, 8953 ms.
  - B (memo on): #226 to #230, 1864 to 3830 ms, with almost identical counts.

## 2. Where the faults come from (V)

- `CA::Render::aligned_malloc` takes each buffer as a new anonymous private mapping, rounded up to the page size and tagged with VM tag 51, and counts its size in CA's stats.
- `aligned_free` and `aligned_release` (a CGDataProvider callback) unmap it again.

Callers of `aligned_malloc` include `SWContext::create_surface_with_properties`, which supplies the pixels of every software surface. That covers the intermediate surface of `Renderer::render` ("ImageRenderPreparedLayers") and the backdrop visitor's ("ImageRenderBackdrop"). The CPU blur and glass filters also make their surfaces through the context (I for which filters).

Nothing keeps these buffers between renders. So on the CPU path every render of a window with glass maps, faults in, and unmaps its capture, blur and filter surfaces.

## 3. Why only with Control Center open: the fifth glass window (I)

`glassBegin` walks the composite's layer list from the top and takes each window whose update has backdrop layers, up to `kGlassWindows`, which was 4. The rest it counted as "over" and left alone; that count was printed only with glasslog, which gp32 did not have. A window left alone goes through `fetchRender` on every fetch:
- `glassServe` does not know it.
- `memoServe` leaves windows with backdrop layers to CA (`gMemoNoGlass`, the default).
- So each fetch, a run of rows as `layer_blit_entry` cuts them, is a full `CARenderOGLRender` of the window's update.

With cabackdrops that render also runs CA's own backdrop path on the CPU: capture, blur, glass. It does this per fetch and again in each nested pass that covers the window, which means each glass window above it plus the main pass.

In the test scenario (scen8), Finder opens, then Safari, then Safari is dragged:
- **Before Control Center:** the glass windows are the menu bar, the Dock, Safari and Finder. That is 4, all filled.
- **With Control Center open:** Control Center joins at the top. That is 5, and the lowest (Finder, as the layer order reads) is left over.
- **In C:** Safari had crashed during the drag. Its last speed lines before and after the crash:

  ```
  speed: composite #156 135.0 ms: below 109.2 ms (4 passes), main 25.8 ms; to CA 1706, memo 1487 (3 renders), glass 3001 (4 renders)
  AMFI: Denying core dump for pid 2215 (Safari)
  speed: composite #157 213.9 ms: below 181.2 ms (4 passes), main 32.7 ms; to CA 4, memo 953 (3 renders), glass 1771 (4 renders)
  ```

  So C's Control Center had 4 glass windows and nothing over. Its composites cost 0.02 ms per CA fetch.

What these logs cannot settle (I):
- They cannot say which window was over, or rule out a second cause.
- During Control Center's open and close animations, the window may sit in a group layer. backdropfill never fills a group, so its fetches would also go to CA one by one.
- The new speed-log line separates "over the glass windows" from "in a group".

## 4. The sdftiles question

- sdftiles is used only inside `ownBlur`, which runs only in `glassRender` (and in `glassProbe`, which is off).
- The `sdfTiles` walk only reads CA's render layers. `ownTiles` writes only into our fill buffer, which is malloc'd per glass window per composite and counted in glass thread-ms.
- No path from it reaches CA's per-fetch renders (V).
- On the evidence:
  - The runs with sdftiles on that had the slow composites are gp28 A, gp28 B, gp32 A, B and D (V).
  - The one run with sdftiles off is C, and C lost Safari during the drag before Control Center (V).
  - So the correlation is explained by the glass-window count.
- A clean check would be a C rerun in which Safari survives.

## 5. The fix

All changes are in `avf/metal/AVFSoftMetal.mm`, documented in the header of section 6 under "Control Center's slow composites".

### 5.1 Up to 8 glass windows

- `kGlassWindows` is now 8. It sizes `gBelow` and `gGlass`.
- `gGlassWindows`, the limit actually applied, defaults to 8. `/var/db/AVFSoftMetal.glasswindows` can set it from 1 to 8.
- The selection is now its own function, `glassPick`, so the test can drive it with fake layer lists. Behaviour is unchanged apart from the limit, and a group's windows are now all recorded instead of stopping at the first.
- The backdrop fill install line now says "N windows".
- What each extra glass window costs:
  - one nested pass, clipped to its glass rect by glassclip;
  - one framebuffer-size IOSurface in `gBelow`, created once and kept;
  - one CA render per composite.
- That is far less than CA one fetch at a time in up to 5 passes.

### 5.2 capool: CA's buffers kept and reused

Install, in `glassFlags`, once per process:
- It checks QuartzCore's code at the three call sites (the `mmap` call in `aligned_malloc` and the `munmap` calls in `aligned_free` and `aligned_release`) against what macOS 27.2 has.
- It follows each call to its stub and the stub to its GOT slot (`stubSlot`, the same as the drag fix's).
- It checks that the slots hold `mmap` and `munmap`, and that `aligned_free` and `aligned_release` share one slot.
- Then it points the munmap slot at `avfPoolMunmap` first and the mmap slot at `avfPoolMmap`, signed for the slot as `redirectSkyLightCall` does.
- Anything else means no change, and the line `glass: CA pool failed (not the QuartzCore it knows)`.
- On this Mac (not macOS 27.2) the install refuses, as the test checks.

`avfPoolMmap`:
- It reads its return address. The stub branches with `braa`, so this is the caller's address in QuartzCore.
- Only `aligned_malloc`'s call (recognised by its return address, slide included) with exactly its arguments (no address, read-write, private anonymous, tag 51, offset 0) goes to `poolTake`. Everything else goes to `mmap` unchanged.
- `poolTake` rounds the size up to a class: 8 classes per doubling, at least one page, at most 1/8 wasted. Requests over 32 MB are passed on.
- It reuses an idle block of that class, newest first, after `memset` to zero over the size asked. If there is none, it maps a new block of the class size with the same tag.

`avfPoolMunmap`:
- Only calls from `aligned_free` and `aligned_release` (recognised by their return addresses) look in the pool. Every other unmap goes straight to `munmap`, without the lock.
- A block the pool gave out goes back idle if the size matches what was asked and the idle total stays at or under 96 MB. Otherwise the whole block is unmapped.

Trimming:
- At most once a second, during a take or a give, blocks idle for 5 s or more are unmapped outside the lock.
- So WindowServer holds at most 96 MB extra, and only while CA keeps rendering. When composites stop altogether, the idle blocks stay until the next CA allocation.

What it changes:
- Reused surfaces are not faulted in again, and there is no unmap with its TLB invalidation.
- The zeroing moves from the kernel's fault path to a `memset` in the render thread.
- CA's stats (`CAGetStatsStruct`) still count the same sizes.

Expected effect, not measured:
- Faults per CA fetch should drop from about 100 toward 0 in the remaining per-fetch renders.
- How much time that saves depends on how much of the 24 µs per fault is the fault itself and how much is the blur and glass work that scales with it. gp34's speed lines will show it.
- The bigger gain should come from 5.1, which removes the per-fetch renders in the first place.

### 5.3 The speed log names the window

With speedlog on, every CA fetch adds its thread-ns to a small per-composite table keyed by window (`tRenderWindow`), with the reason of its first fetch:

| reason | meaning |
|---|---|
| `over the glass windows` | glassBegin found it past the limit |
| `in a group` | a window with glass inside a group layer |
| `its glass render declined` | a glass window whose `glassServe` declined this fetch: state, format, scale, shift or outside the glass rect |
| `backdrop layers, not filled` | backdrop layers but not taken, e.g. not redrawn when glassBegin ran |
| `memo's` / `memo off` | anything else |

After each slow composite's two lines comes one more, for example (numbers made up):

```
speed: #199: CA most: window 87, 1612 fetches 3900 ms (in a group) of 9; 5 glass, 0 over, 1 grouped
```

- "of 9" is how many windows CA rendered.
- The counts at the end are the glass windows taken, those over the limit, and the groups with glass.
- At its longest the line is 170 bytes (test, with a longer process name than WindowServer).

After each speed split line, when the pool did anything (numbers made up):

```
speed: at 21:07:05.9: CA pool 9123 reused, 40 new, 0 passed on; 12.0 MB unmapped idle, 61.0 MB idle now
```

- At most 149 bytes.
- The built-in defaults line now lists capool and reads "no<flag>: off" so that it stays under 200 bytes (194).

## 6. Test

The new host test (kept with the working notes, not published) builds next to a patched `AVFSoftMetal.mm` and runs 40 checks, all PASS:
- Size classes.
- Take, give back and reuse of the same block, zeroed over the size asked.
- A give with a different size unmaps the whole block.
- Addresses the pool never gave are left alone.
- The 96 MB cap, the 5 s trim and the once-a-second trim rule.
- Requests over 32 MB are passed on.
- The hooks' filters:
  - another caller, another tag or other protections go to `mmap`;
  - only CA's two frees reach the pool;
  - `aligned_release` puts a block back.
- The install refuses this Mac's QuartzCore.
- `glassPick` with 9 fake windows:
  - all 8 glass windows taken;
  - with `glasswindows 4`, as in gp32, four left over with the reason recorded;
  - a group's windows recorded with the group counted once.
- The CA-window table: reasons told apart, the 16-slot overflow, cleared after each composite, no line without CA fetches, and the longest line under 200 bytes.
- The pool line: under 200 bytes, and absent when idle.
- Parsing of `glasswindows` (5, 40 gives 8, 0 gives the default, no file gives 8), with capool reported as failed on this Mac.

`avf/metal/test-soft-metal.mm` also builds against the patched file and passes, and the bundle source compiles with `-O2 -Wall` and no warnings (host clang, arm64e).

## 7. What to look for in gp34, and what is left

1. **At start:**
   - `glass: CA pool on (capool: ...)`;
   - `backdrop fill on, ... (margin 32, 8 windows, ...)`;
   - the defaults line listing capool.
   - If the pool line says "failed", the stubs in 27.2's shared cache are not of the form `stubSlot` reads. Then only 5.1 applies.
2. **At Control Center:**
   - No composite over about 200 ms.
   - The same fetch counts as before, with CA fetches near 0.02 ms each.
   - If a slow composite remains, its `CA most` line names the window and the reason:
     - "in a group" means filling grouped windows is the next step;
     - "over the glass windows" with 8 taken means more than 8 glass windows.
3. **Faults per CA fetch** in the split lines should fall to a few, and the pool line should show mostly "reused".
4. **Optional:** C (nosdftiles) again, with Safari alive, would settle the sdftiles question directly.
5. **Not done:**
   - Filling glass windows inside groups. Their fetches are in the group's own space and scale, which `glassServe` declines today.
   - Any change to `glassRender`'s per-composite malloc of the fill. It is a few MB per composite and not where the time goes.
