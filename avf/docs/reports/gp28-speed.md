<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# gp28 cpu-speed A/B: what the speed lines say, a second line for the next run, sdftiles as a default

> This is a cleaned copy of the project's working notes.

Input: the speed lines and phase timings of the gp28 A and B runs (run logs are not published).

- **The change:** in [`avf/metal/AVFSoftMetal.mm`](../../metal/AVFSoftMetal.mm) (+88 −11 against the file with [ws-capture](ws-capture.md) applied).
- **The new host test** (kept with the working notes, not published) replaces the [cpu-speed](cpu-speed.md) host test, which now fails one check by design (its speedlog check expects 3 lines and now gets 6).
- **Checks:**
  - The change applies cleanly from the repository root.
  - The `-O2 -Wall -Wextra` object build gives only the 2 old warnings and has no `_CG` symbols.
  - The new test passes 17 of 17 checks.
  - The gp7, soft-metal, gp8, gp9, gp10, gp20, gp24 and ownblur7 host tests pass, and their PNGs are byte-identical to base.
  - The tree file is unchanged.

## Short answers

1. **B is a real win where the memo and glassclip apply.** The drag-phase cost is not mainly the memo.
   - The memo makes the startup burst 1.6× faster for the same 28k fetches, and repeating phases about 2.5× cheaper per fetch.
   - glassclip makes Control Center composites 2–3× cheaper.
   - The per-composite averages taken from the run compare different work: B's lines hold 2.2× the fetches in fewer composites, and A's capture may be incomplete. Per fetch, B is 1.4–1.5× cheaper.
   - In the drag the memo does only 5–7 tile renders per composite. Most of each drag composite is "below", the 4 nested passes.
   - Which part of "below" costs most (the memo's tiles, the glass renders, or the blur) can't be read from these lines. The diff's second line measures exactly that.
2. **The multi-second composites are stalls, not work.**
   - The same fetch counts run 10–27× slower than earlier composites with the same counts.
   - "below" and "main" slow down together. A slow code path would show in only one of them.
   - The same thing happens in both runs, with and without the memo.
   - The diff's second line tells which kind of stall it is (below).
3. **Yes, make sdftiles a default.** The diff makes it one, and `nosdftiles` turns it off.
   - It passed gp22o and gp24.
   - A and B both ran with sdftiles on, so gp28 has no on/off speed data. Run a third WindowServer with `nosdftiles` for the CC phase.
4. **The diff:**
   - A second speedlog line after each slow line and each period line: render thread-ms, the memo's pixels rendered and served, WindowServer's CPU time, how busy the CPUs were, faults and paging, and a wall-clock tag that places each period among the host's phases.
   - sdftiles as a built-in default.

## 1. Is B a real win?

### The startup burst: the same work, 1.6× faster

The first period of each run is WindowServer's start: 19 composites and about 28k fetches.

| | Composites | Time | Each | Fetches |
|---|---|---|---|---|
| A | 19 | 162 ms | 8.5 ms | 28 002, all to CA |
| B | 19 | 102 ms | 5.4 ms | 28 800 served by the memo with 144 tile renders, 1 to CA |

It is the same scene and the same number of fetches. Only the memo differs. 144 renders of tile runs replace 28 002 chunk renders.

### The totals are not comparable

| | Periods | Covered | Composites | Time | Fetches (CA / memo / glass) |
|---|---|---|---|---|---|
| A | 24 | 54.5 s | 257 | 23.8 s | 192 333 (100 437 / 0 / 91 896) |
| B | 38 | 74.9 s | 227 | 35.1 s | 417 220 (71 130 / 135 008 / 211 082) |

- **B's lines hold 2.2× A's fetches in fewer composites.**
  - B's drag composites alone (#168–#193) fetch 5–6k each.
  - B's last five composites (#226–#230) take 14.5 s, which is 41% of B's total.
- **A's capture may be incomplete.**
  - The guest shell's prompt redrew over the console twice (the `root@…#` fragments before #80 and #102).
  - For runs of about the same length, A's 24 periods cover 54.5 s and B's 38 cover 74.9 s.
  - The serial numbers can't settle this, because they count every composite, not only the logged ones.
- **Per fetch:**
  - Over everything: A 0.124 ms, B 0.084 ms.
  - Without the periods that hold a stall (over 1.5 s): A 0.072 ms, B 0.053 ms.
  - Fetches don't all cost the same (a memo-served fetch is a memcpy), so this is a rough measure. It still points the other way from the per-composite averages (A 92.7 ms, B 154.7 ms).

### The repeating phases: about 2.5× cheaper per fetch

| | Composites | Rate | Each | Per second |
|---|---|---|---|---|
| B, #103–#161 | 6 identical seconds | 9/s | 15–28 ms | 36 passes; CA 2466, memo 2466 (9 renders), glass 3672 |
| A, #81–#129 | | 10–13/s | 57–73 ms | 30–40 passes; CA 2478–4273, glass 6121–8946 |

- The two phases aren't the same work: A serves about twice as many glass fetches.
- Per fetch, B is still about 2.5× cheaper.
- In B the counts are identical every second, which looks like an animation with fixed damage, probably the Dock icon bouncing while an app launches.

### Control Center: glassclip's win, not the memo's

- **A** (noglassclip), probably its CC phase (#226–#257): 4-pass composites with almost no fetches still take 150–330 ms.
  - For example #255: 232.6 ms, of which "below" is 208.7 ms, with 85 to CA and 782 glass.
  - Without glassclip, each nested pass composites the whole screen below a glass window.
- **B** (#194–#225): 9–11 composites a second at 40–57 ms each, with 36–44 passes.

### The drag: not the memo's tiles

These are the composites logged at 5–6 per second (B #168–#193). The counts change steadily from one composite to the next, which fits a window being dragged.

- **"below" is most of each composite:** 70–127 ms out of 110–170 ms. "main" is 23–48 ms.
- **The memo does 5–7 tile renders per composite** and serves 1200–1800 fetches with them.
  - The memo lasts one composite, so a moving window's tiles are rendered again in every composite. The earlier hypothesis is right on that point.
  - A rendered the same rows as about 1600 chunk renders per composite, so the memo does less CA work than A. The exception is thin strips: a fetch of 1–3 rows costs a whole 256-row band across the run. The diff's line shows this directly as rendered/served Mpx.
- **Through #179, "to CA" is exactly "memo" + 3:**

  | Composite | to CA | memo |
  |---|---|---|
  | #174 | 1726 | 1723 |
  | #175 | 1713 | 1710 |
  | #176 | 1662 | 1659 |
  | #177 | 1653 | 1650 |
  | #178 | 1610 | 1607 |
  | #179 | 1598 | 1595 |

  The steady phase above shows the same pairing: 2466 and 2466.
  - This most likely means the same rectangle is fetched twice. The nested pass of a glass window fetches what lies under it (the memo serves that). The main pass fetches the glass window itself, which goes to CA because windows with backdrops are left to CA.
- **At #180 those fetches move from CA to glass serving, and the composite gets no cheaper.**
  - "to CA" drops from 1598 to 6, and glass rises from 3018 to 4515.
  - The time does not fall: #179 is 122 ms, #180 is 169.5 ms, and #180–#193 average about 128 ms against about 136 ms for #168–#179.
  - So about 1600 CA chunk renders per composite were not the drag's cost either.
- **What is left in "below":** the memo's tile renders of what lies under the moving window, the 4 glass renders, and the glass windows' blur. The blur must be computed again whenever what lies below a glass window changes.
  - The diff's line gives the memo's thread-ms and the glass renders' thread-ms separately.
  - On a short drag-only run, `glasslog` would also give the own-blur ms.

A possible next step, not in the diff: section 5 already draws backdrop windows from a snapshot while they are dragged. If the dragged window has no backdrop layers, a snapshot of any dragged window would replace those 5–7 tile renders per composite with copies. I would wait for the second line to show whether the memo's ms in "below" is worth it.

## 2. What makes the multi-second composites

| | Composite | Time | below / main | to CA, memo, glass | Same counts earlier |
|---|---|---|---|---|---|
| B | #226 | 2930 ms | 1552 / 1378 | 1864, 1423 (5), 2801 | #95: 1918, 1644 (7), 3304 in 151 ms |
| B | #227, #228, #230 | 2955, 2873, 1864 ms | 1632/1323, 1503/1370, 1043/821 | 1748, 1303 (4), 2681, identical each time | |
| B | #229 | 3830 ms | 1807 / 2023 | 1791, 1280 (9), 2810 | |
| A | #260 | 8953 ms | 4974 / 3979 | 1485, 0, 1522 | #256/#257: 1436, 0, 782 in 306–331 ms |
| A, B | #33 (A), #28/#38/#50 (B) at startup | 0.4–0.9 s | almost all main | 2–83 fetches | |

- **The same counts run 10–27× slower.** B's #227, #228 and #230 have identical counts, which means the same frame. Their times are 2.9 s, 2.9 s and 1.9 s. Composites with nearly the same counts took 110–170 ms in the drag.
- **"below" and "main" slow down together.** In #226 they are 1552 and 1378 ms. In #260 they are 4974 and 3979 ms. A slow code path would show in one part only, for example the blur in "below". Here the whole thread slows.
- **Both runs show it, with and without the memo:** at startup (#28–#55 in B, #33–#48 in A) and at the end.
- **Where it happens:** B's last five composites cover 14.5 s, roughly its whole CC and final phases (12:42:02–12:42:16). A's #260 sits in a 9.8 s period at its end. I can't place them more exactly, because the lines carry no time. The diff adds one.

**Candidate causes:**
- Other guest processes on the CPUs. Control Center's open and the final step both launch work.
- Memory pressure: compressor or swap with Safari, Finder and Control Center up.
- The host taking the vCPUs: load on the tablet, throttling, or the VM's threads moved to small cores.

What the test scenario script (scen7) does at `cc` and `final` is now known; see section 2a.

**How the diff's line tells them apart, for each slow composite and each period:**

| What the line shows | Meaning |
|---|---|
| WindowServer's cpu far under the wall time, CPUs near 100% | Other processes had the CPUs |
| cpu far under the wall time, with page-ins or decompressions | Paging |
| cpu far under the wall time, neither | A lock or I/O |
| cpu near the wall time, but CA thread-ms per CA render many times an earlier composite's | The vCPUs ran slower |

About the last row: the guest has no steal time, so time the host takes from a vCPU is billed to the guest thread that was running. A host stall therefore looks like work, and only the per-render cost gives it away.

## 2a. The snaps (the scen7 scenario script)

A snap runs on the tablet, and the guest does nothing for it:
- The app copies the framebuffer into a Bitmap, swaps R and B, and runs `Bitmap.compress(PNG)` at full size on one Java thread. That is about 1 s of one host core.
- Then adb reads the file over Wi-Fi.

The VM has 4 vCPUs on the tablet's 8 cores (1 X925, 3 X4, 4 A720). The screen is off and the app runs as a foreground service. The guest has 6144 MiB.

**B's timeline** (host times; the guest is within about a second):

| Time | Step |
|---|---|
| 12:41:54 | Drag (5 s) |
| about :59 | Snap |
| 12:42:02 | cc: tap on Control Center |
| :04 and :06 | Snaps |
| about :07–:11 | Close tap, then a 4 s wait with no snap |
| :14 | final: snap |
| :16 | `pkill -x Safari; pkill -x Finder` |

**How the snaps line up with the stalls:**

- **B:**
  - After the drag composites, about 3 s of normal composites follow (#194–#225, 40–57 ms each). Then come the five stall composites, back to back, covering at least 14.8 s of periods.
  - If the log ends near the pkill, the stall run began around the cc tap or the first snap. It then lasted through the second snap, the 4 s wait with no snap, the final snap and the quits.
- **A:**
  - A had the same snaps. Around its cc snaps its composites were 103–331 ms, with no multi-second ones.
  - A's one stall, #260 (8.95 s in a 9.8 s period), sits at the end, with the final snap and the quits.

**Verdict: the snaps fit where the stalls end, but not how long they last.**
- B's stall run covers a 4 s wait with no snap, and A's two cc snaps did not stall A.
- One busy host core for about 1 s is a small load against 4 vCPUs on 8 cores. A uniform 20× slowdown means the vCPU threads ran about 5% of the time.

**What does fit:**
- **The host starving the vCPU threads for longer than a snap.** With the screen off, a foreground service's process can be held to some cores or capped in frequency (cpuset, uclamp, governor). The snap's thread and adb then compete for exactly those cores.
- **Memory pressure in the 6144 MiB guest** once Control Center opens on top of Safari and Finder. The pkill at the end would relieve that.

### How the rerun can settle it

1. **The guest's new split line** for each stall:

   | What it shows | Cause |
   |---|---|
   | `page-ins` or `vm` rising | The guest is paging |
   | `cpu` far under the wall time with `CPUs` near 100% | Guest processes are competing |
   | `cpu` near the wall time, CA ms per CA render many times an earlier composite's | The host. The guest bills stolen time to its own threads, so this looks like work in the guest |

2. **The host side.** Read these at each phase boundary, and before and after each snap. They are cheap to read with `cat`:
   - **Each crosvm vCPU thread** (thread name `crosvm_vcpu*`): `/proc/<pid>/task/<tid>/schedstat`. Its fields are running ns, runqueue-wait ns and timeslices. Runqueue wait that rises during a stall means the host is starving the vCPUs.
   - **Field 39 of `/proc/<pid>/task/<tid>/stat`**: the core each vCPU thread last ran on.
   - **`/proc/pressure/cpu` and `/proc/pressure/memory`.**
   - **Each cluster's `scaling_cur_freq`.**
3. **A control run** (B's flags) with the two cc snaps replaced by sleeps, keeping only the final snap.
   - If the long stall run goes away, the snaps cause it.
   - If it stays, Control Center or memory causes it.
4. **Making snaps cheaper**, if they must stay inside the timed phases: write the copied RGBA bytes raw and convert them to PNG on the Mac after the run. A snap then costs a copy instead of about 1 s of PNG encoding.

## 3. sdftiles as a built-in default

- The glass-parity notes (summarised in [glass-parity-summary.md](glass-parity-summary.md)) said it would take "one flagOrDefault("sdftiles") plus the default list". That is what the diff does.
  - `gSdfTiles = flagOrDefault("sdftiles")`.
  - Its file is still read for the tint, blur and rim.
  - `nosdftiles` or `nodefaults` turns it off.
  - The header comments and the defaults line at start-up now list it.
- The defaults line is now 195 bytes as WindowServer's.
- sdftiles still needs ownblur and the backdrop list, as before. Its start-up line reports `off (no own blur)` or `off (needs the backdrop list)` when it can't run.
- The new test runs glassFlags with an empty flag directory and gets sdftiles on. It gets off with `nosdftiles`, off with `nodefaults`, and on under `nodefaults` with its file, with the numbers read. The flags that install hooks are turned off for the test, so the host's QuartzCore is untouched.
- test-gp10's flag check still passes, because it runs under `nodefaults`.

## 4. The diff

**Accumulators.** With speedlog only, each counted with relaxed atomics:
- The thread-time of the fetches' CA renders (`fetchRender`), of the memo's tile renders (`memoRenderTiles`), and of the glass renders (`glassServe`). These are summed over the blit threads, so they can exceed wall time.
- The memo's pixels: those its tiles rendered and those it served.

**Counters.** `speedMark()` takes rendersample's `sampleCount()` at the start of each display composite. `SampleCounters` gains `taskUs`, WindowServer's CPU time over all threads, from `getrusage`.

**The line.** `speedEnd` prints one after each slow line (the first 10 a second) and after each period line. The counters at the end are sampled once per printed line.

```
speed: #226: CA 410, memo 95 (3.1/1.4 Mpx), glass 220 thread-ms; cpu 2600 ms, 8 CPUs 97%; faults 120, page-ins 0, vm 0/0
speed: at 12:42:03.4: CA 900, memo 300 (9.0/6.2 Mpx), glass 800 thread-ms; cpu 2400 ms, 8 CPUs 60%; faults 400, page-ins 3, vm 0/0
```

These numbers are made up, to show the shape. How to read the fields:

| Field | Meaning |
|---|---|
| `#N` | The slow composite above it |
| `at hh:mm:ss.t` | The guest's local time when the period line was printed, to place it among the run's phase timings |
| `CA`, `memo`, `glass` | Render thread-ms |
| `(r/s Mpx)` | The memo's pixels, rendered/served. r much larger than s means thin fetches cost whole tiles |
| `cpu` | WindowServer's CPU time over the same wall time |
| `N CPUs P%` | The guest's CPUs and how busy they were |
| `faults`, `page-ins` | WindowServer's |
| `vm` | The system's decompressions/swap-ins |

- Every number is capped at 6 digits, because a period can span an idle hour. The widest line is 195 bytes as WindowServer's.
- **Cost:** two clock reads per render (well under 1 µs) and one `sampleCount` per display composite, only with speedlog. Without speedlog, the only change is one branch per render.

**sdftiles default:** see section 3.

## Test (host test, not published)

It is test-speed's fake SkyLight walk and fake CA over the same 7-layer scene with 2 glass windows, plus these checks:

| Check | Result |
|---|---|
| sdftiles default through glassFlags (section 3) | PASS |
| Renders timed in each of the 4 modes: CA ms only without memo; memo ms and pixels only with it; glass ms in all | PASS (memo alone: 2.29 Mpx rendered for 6.39 Mpx served; with glassclip: 2.29 for 3.01) |
| The memo's pixels exact: 256×256 for the first tile, then two runs of 768×256; 2444 px served | PASS (458 752 rendered, 2444 served) |
| test-speed's speedlog check, now with the split lines: 6 lines at their widest, each split line right after its own line, all numbers capped, the `at` tag parsed | PASS (195 bytes) |
| Work told from waiting: 150 ms of spinning gives cpu 150 ms; 150 ms of sleep gives cpu 0 ms; the period line covers both | PASS |
| test-speed's other 9 checks (defaults, the same bytes in all 4 modes, glassclip at scale 2, nothing outside the surface, tiles, layerlog) | PASS |

It builds next to a copy of `avf/metal/AVFSoftMetal.mm` with `-DAVF_SOFT_METAL_TEST`, as `avf/metal/test-soft-metal.mm` does, and runs with an empty flag directory (the built-in defaults).

## For the next A/B

- **Keep each run's whole console log**, or send the log to a file in the guest (`2>>/var/tmp/ws-speed.log` in ws-run), so the shell prompt can't redraw over lines.
- **Use the diff's `at` tags to cut each run by phase** and compare the same phase. Totals mix phases and stalls.
- **Run C = `nosdftiles speedlog`** (memo and glassclip on) over the CC phase. That is the only speed data sdftiles still needs.
- **For the stalls:** the `cpu` / `CPUs %` / `page-ins` / `vm` fields of #226–#230 (or their successors) settle which kind each one is.
- **If the drag's "below" turns out to be the memo's ms:** consider a snapshot of every dragged window, not only backdrop windows.
