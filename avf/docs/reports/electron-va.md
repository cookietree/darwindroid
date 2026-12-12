<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Electron renderers die at V8 startup: cause, reservation list, fix

> This is a cleaned copy of the project's working notes.

The subject is `Code Helper (Renderer)` of VS Code 1.149.0 (Electron 43.8.13, Chromium 150, V8 15.0). The crash logs collected in gp30 were
read (run logs are not published).

Files made along with this report:

- `avf/patches/xnu-12377/0007-vm-user-space-anywhere-placements-and-image-slides-o.patch`: the kernel fix. On the reconstructed k27 tree it passed both
  `git apply --check` and `git am`.
- `avf/tools/exctest/vm-probe.c` (extended) and `avf/tools/exctest/vm-probe-v8flags.c` (new dylib): probes that check everything in the guest with
  a single boot.
- `avf/tools/exctest/build.sh`: builds the two above for arm64 and arm64e.

## Summary

- **The trap is not an address space shortage.** V8's `FlagList::FreezeFlags` calls `OS::SetDataReadOnly(&v8_flags, 16K)`, and
  that function's first CHECK (whether the address is a multiple of 16K) fails. It is neither OOM nor cppgc.
- **The cause is where Electron Framework is placed.** dyld loaded Electron Framework on a 4K boundary (0x10cb53000), because the guest kernel's
  user maps have 4K pages and macOS-DroidVM 0044 aligns only mmap to 16K. So `v8_flags`, which assumes 16K alignment, ended up at
  0x1181e3000.
- **Why the main process survives:** Electron passes `--no-freeze-flags-after-init` only in the main process.
- **The large reservations the renderer makes at startup all fit in the current guest VA.** This is because Blink takes the cppgc cage in the lower range
  before V8 does (section 4, corrected after gp32). The main process gets through the same reservations too. Removing the GPU carve-out (a) and a 48-bit VA (c) are
  not needed for this crash. But the room left above the sandbox is about 38 GiB or less.
- **Confirmed in gp32:** with the workaround in place, the VS Code renderer came up and drew the workbench. vm-probe's renderer reproduction FAILed because its cppgc order was wrong,
  and its executable freeze check was folded at compile time into a false PASS. Both are fixed (section 9).
- **Fix:**
  - Workaround usable at once (b, zero cost): put `"js-flags": "--no-freeze-flags-after-init"` in VS Code's `argv.json`.
  - Root fix: kernel patch 0007. It aligns user-space anywhere placements and the executable and dyld slides to 16K boundaries.
- **README needs a correction:** the README's app compatibility section says "dies in `cppgc::InitializeProcess`, VA is the cause", which is wrong.
  That name in the crash log is only the nearest exported symbol in a stripped binary (section 1 below).

## 1. Identifying the trap

The exception is `EXC_BREAKPOINT` (ESR brk #0). Subtracting Electron Framework's load address (0x10cb53000) from the crash PC and looking the result up in the binary
lands inside `v8::base::OS::SetDataReadOnly(void* address, size_t size)`. In official builds a CHECK becomes an inline
`IMMEDIATE_CRASH` (brk #0; hlt #0; brk #1). This function checks in turn whether the address and the size are multiples of 16K, and if not, goes to that
brk. If they pass, it calls `mprotect(PROT_READ)` and CHECKs the result. The crash PC is the brk of the first check (the address).

The call chain was confirmed by following the branches in the binary. From the outside in:

- `gin::V8Initializer::Initialize`: the V8 initialization path of the Blink renderer.
- `v8::V8::Initialize(int)`: matches backtrace frame 2.
- `v8::internal::V8::Initialize`: backtrace frame 1. The crash log labels this frame `cppgc::InitializeProcess+…`
  because that is the nearest exported symbol in the stripped binary.
- `FlagList::FreezeFlags`: writes 1 to `flags_frozen` and tail-calls `SetDataReadOnly(&v8_flags, 16K)`. The position of `v8_flags`
  in the binary is a multiple of 16K.

Mapping to the V8 15.0 source:

- `src/init/v8.cc`, `V8::Initialize`: after handling flag implications, if `freeze_flags_after_init` (default true) is on, it calls
  `FlagList::FreezeFlags()`. This comes **before** the sandbox, IsolateGroup and cppgc.
- `src/flags/flags.cc`, `FlagList::FreezeFlags`: sets `flags_frozen`, then
  calls `base::OS::SetDataReadOnly(&v8_flags, sizeof(v8_flags))`. `v8_flags` is 16K in size with 16K alignment
  (`alignas(kMinimumOSPageSize)`), and it has default values, so it goes into `__DATA,__data`.
- `src/base/platform/platform-posix.cc`, `OS::SetDataReadOnly`: CHECKs that the address and size are multiples of `CommitPageSize()`, then
  CHECKs `mprotect(PROT_READ)`. On macOS arm64, `AllocatePageSize` and `CommitPageSize` do not ask the kernel; they
  return `kAppleArmPageSize` (16K).

Electron Framework was placed at 0x10cb53000, and 0x10cb53000 % 0x4000 = 0x3000. So `v8_flags` = 0x1181e3000 is also 0x3000 off a 16K boundary,
and the first CHECK hits the brk.

## 2. Why the framework lands on a 4K boundary

- The guest kernel uses 4K pages, and the 64-bit user map is 4K too (macOS-DroidVM 0002).
- dyld reserves the range for a dylib outside the shared cache with `vm_allocate(VM_FLAGS_ANYWHERE)`, then maps the segments over it with `MAP_FIXED`.
  Anywhere placement is aligned only to the map's page mask, 4K (`vm_map_locate_space_anywhere`).
- The kernel slides the executable and dyld in units of 4K pages (`load_machfile`: a random page count `<< vm_map_page_shift(map)`).
- Measured in the crash log: main executable 0x100bef000, Squirrel 0x100c59000, Electron Framework 0x10cb53000. None of the three is on a 16K boundary.
- macOS-DroidVM 0044 (included in our pinned commit 524d27b) aligns only **mmap**'s anywhere placement to 16K (`kern_mman.c`, mask 0x3fff).
  `vm_allocate`, `mach_vm_map` and the kernel slides are unchanged. So the MAP_JIT page (mmap) in gp30's vm-probe was on a 16K boundary, but
  dylibs are not.
- Since placement is in 4K units, some runs may land on a 16K boundary by chance and pass. But that cannot be relied on.

## 3. Why the main process survives, and hypotheses ruled out

- Before calling `gin::IsolateHolder::Initialize`, Electron's Node path puts
  `--no-freeze-flags-after-init ` in front of the V8 flag string. The Blink renderer path does not do this, so the default (freeze) applies.
- The main process completes the same V8 and PartitionAlloc initialization (PartitionAlloc pools, V8 sandbox, TrustedRange, cppgc cage) and goes on to
  open a window. This is the measured evidence that the renderer's VA needs also fit in the guest.
- Per-thread W^X is not the cause.
  - Electron Framework imports `pthread_jit_write_protect_np` but does not import
    `pthread_jit_write_protect_supported_np`. That means there is no code that CHECKs for support.
  - The renderer helper's entitlements are `com.apple.security.cs.allow-jit` and the hardened runtime, and MAP_JIT allocations work in the guest (gp30).

## 4. The large reservations the Electron 43 renderer makes at startup

This section was corrected to match the gp32 results (section 9). The first version got two things wrong: the order of the cppgc cage and the end of the upper free range.

### Guest VA (measured with vm-probe in gp30 and gp32)

- The page tables cover 512 GiB (4K pages, 39 bits).
- The lower free range is [14, 63) GiB, about 49 GiB. [63, 64) GiB is commpage nesting, and [64, 256) GiB is the GPU carve-out
  (macOS-DroidVM 0043).
- The upper free range starts at 256 GiB but does not reach 512 GiB. macOS 27's libmalloc takes a fixed range above about 454 GiB
  (comment in macOS-DroidVM 0010).
  - gp32: the 128 GiB sandbox went into [288, 416) GiB (requesting 132 GiB for 4 GiB alignment), so the end is at 420 GiB or above.
  - gp32: after that, cppgc could not get 48 GiB, so the end is below 464 GiB.
  - The `map self` line of the new vm-probe gives the exact value.
- The first version's "[256 GiB, 0x7f_fe00_0000)" was an unfounded assumption. "highest reservation end: 0x6000000000" is only where the 128 GiB test reservation
  ended.
- Hints are effectively ignored. PartitionAlloc's hint is [1, 1.25) TiB, and V8's `GetRandomMmapAddr` is a 46-bit random number, so both are above the end of the
  map. When XNU mmap gets an unusable hint, it searches again from the bottom after `KERN_NO_SPACE`, so placement is first-fit.

### Order (confirmed in the binary)

1. PartitionAlloc core pools: at process start.
2. cppgc cage: Blink's platform initialization calls gin's cppgc initialization after the WTF and Partitions initialization.
   This function runs only once and tail-calls `cppgc::InitializeProcess(gin allocator, 16 GiB)`. It comes **before** V8.
   - After finishing `i::V8::Initialize`, `v8::V8::Initialize(int)` calls `cppgc::InitializeProcess` only if cppgc is not
     initialized yet. In the renderer it is already initialized, so this is skipped.
   - The main process's Node path is the same: if `cppgc::IsInitialized()` is false, `cppgc::InitializeProcess`, then
     `v8::V8::Initialize`.
3. V8 startup (`i::V8::Initialize`): `FreezeFlags`, sandbox, IsolateGroup (TrustedRange, pointer tables).
4. First isolate: code range.

### Reservation list

| Order | Reservation | Size | Alignment | Allocator | Guest result (first-fit model) |
|---|---|---|---|---|---|
| 1 | PartitionAlloc core pools (regular+BRP together) | 32 GiB | 32 GiB | PA `AllocPagesWithAlignOffset`: 3 tries at the exact size, then reserves size+alignment−page and trims. Tag 253 | [256, 288) GiB (gp32 measured 0x4000000000) |
| 2 | cppgc cage (`cppgc::InitializeProcess`) | reserves 32 GiB, uses 16 GiB | 16 GiB, the half with bit 34 set | gin (PA), tag 255 | The 3 exact-size tries land at 14 GiB and fail the alignment. 48 GiB is reserved at [14, 62), trimmed to [16, 48), and [16, 32) GiB, the half with bit 34 set, is used as the cage. On failure, OOM "Oilpan: CagedHeap reservation." (after 4 tries at 16 GiB) |
| 3 | Whole V8 sandbox (1 TiB + a 64 GiB guard at each end + 224 GiB after) | 1376 GiB | 4 GiB | V8 `OS::Allocate` (size+alignment−16K, then trim). Tag 255 | Fails. This is the normal fallback |
| 3′ | Partial V8 sandbox reservation (halving from 512 GiB down to 8 GiB, hint % 64 TiB, up to 10 tries per size) | 128 GiB | 4 GiB | V8 `OS::Allocate` | 512 and 256 fail, 128 goes to [288, 416) GiB (gp32 measured 0x4800000000-0x6800000000) |
| 4 | Pointer compression cage, external pointer table | 4 GiB, 512 MiB | — | inside the sandbox | fits |
| 5 | TrustedRange | 1 GiB (at least 512 MiB) | 4 GiB | gin (PA) | [14, 16) GiB is too narrow, so [32, 33) GiB |
| 6 | Code pointer, trusted pointer and JS dispatch tables | 128, 64, 256 MiB | 64 KiB | V8 `VirtualAddressSpace` | lower range (near 4 GiB) |
| 7 | Code range (MAP_JIT, `kNoAccessWillJitLater`) | 256 MiB | 16K | gin (PA) | lower range |
| 8 | gin ArrayBuffer pool (PA configurable pool) | 16 GiB (at least 1 GiB) | its own size | inside the sandbox | fits |
| 9 | wasm memory32 and guards (later, when needed) | about 10 GiB each | — | inside the sandbox | about 10 in a 128 GiB sandbox |

- **Result:** every reservation fits, because cppgc takes a large slot in the lower range before V8. The real renderer in gp32
  matches this result.
- **Headroom:** the room left above the sandbox is [416 GiB, upper end), about 38 GiB or less. An embedder whose cppgc comes after V8 would die
  in this guest. The first version of vm-probe failed exactly that way.
- **Without the carve-out:** the pools move down to [64, 96) GiB, and the partial sandbox reservation becomes 256 GiB (about 10 wasm memories → about 22).
  It does not block startup; it only adds headroom.

## 5. Fixes (cheapest first)

### (b) App-side setting: right now, zero cost

- **VS Code:** put the following line in `~/.vscode/argv.json` (inside the JSON object; comments are allowed).

  ```json
  "js-flags": "--no-freeze-flags-after-init"
  ```

  VS Code merges `js-flags` from `argv.json` with the CLI's `--js-flags` and passes them via `app.commandLine.appendSwitch('js-flags', …)`.
  Chromium propagates this switch to renderers, and a renderer applies the flags before initializing V8, so `FreezeFlags` is skipped.
- **Other Electron or Chromium apps:** `open -a "<App>" --args --js-flags=--no-freeze-flags-after-init`
- **What is lost:** the V8 flag memory does not become read-only. One defense against memory tampering is gone; functionality is not affected.
- **Limits:** each app needs its own setting. For apps that also freeze in the browser process, like Chrome, the flag must be added to the launcher.

### Kernel 0007: the root fix (+19 lines)

`avf/patches/xnu-12377/0007-vm-user-space-anywhere-placements-and-image-slides-o.patch`

- **`osfmk/vm/vm_map.c`, `vm_map_locate_space_anywhere`:** for a user map with pages smaller than 16K, aligns the start address to 16K
  (`mask |= SIXTEENK_PAGE_MASK`). Every anywhere placement in a user map goes through this function: `vm_allocate`, `mach_vm_map`, mmap,
  `mach_vm_remap`, and copyout of OOL message memory. The kernel map is excluded by a `kernel_pmap` check.
- **`bsd/kern/mach_loader.c`, `load_machfile`:** rounds the executable and dyld slides up to 16K.
- **What does not change:**
  - Sizes and fixed (`MAP_FIXED`) placements stay in 4K units.
  - `vm_page_size` stays 4K.
  - `VM_FLAGS_RANDOM_ADDR` placements stay in 4K units. dyld, mmap and V8 do not use it.
  - It only overlaps 0044's mmap mask (same alignment) and does not conflict with it.
- **Effect:** every image base lands on a 16K boundary, as with Apple's 16K kernel. So the `FreezeFlags` CHECK of every app that uses V8,
  Electron, Chrome and others, passes without per-app settings.
- **Risks:**
  - Each small anywhere allocation costs up to 12K more VA, and fragmentation grows a little. It costs no more physical memory.
  - The placement rules of all of user space change, so boot regressions (launchd, WindowServer, launching the built-in apps) must be checked once.
  - OOL copyout and IOKit mappings move the start by multiples of 4K, so offsets within a page are preserved.
- `avf/k27/build.sh` runs `git am` for patches whose titles are not yet in the git log, so 0007 goes into the next kernel build automatically.

### (a) GPU carve-out patch: not needed for this crash

- The trap is not a VA problem, so removing the carve-out leaves the crash as it is. The renderer's reservations already fit in the current VA (section 4).
- The only gain is headroom: the partial sandbox reservation grows from 128 GiB to 256 GiB. So the number 0007 went to the 16K alignment patch, and the carve-out
  patch was not made. If a wasm-heavy app later runs short of sandbox, it will be made as 0008.

### (c) 48-bit VA: not needed (design notes only)

- Reserving the whole 1 TiB sandbox with its guards (1376 GiB) would need the user VA widened from 39 bits to 47 bits.
- That means changing these: with the 4K granule, T0SZ 25→17 and translation levels 3→4, pmap's user limit and table allocation,
  the `MACH_VM_MAX_ADDRESS` family of constants, the shared region and commpage positions, and the carve-out placement.
- XNU's 4K arm64 path is a configuration Apple does not ship, so the regression risk is high. The only gain is avoiding a fallback (partial reservation) that V8 already
  handles well. Not doing it is recommended.

## 6. vm-probe extension: checking with a single boot

- **Build:** running `avf/tools/exctest/build.sh OUT` on the Mac creates the following in `OUT/exctest`. All are ad hoc linker-signed.
  - `vm-probe-arm64`, `vm-probe-arm64e`
  - `vm-probe-v8flags-arm64.dylib`, `vm-probe-v8flags-arm64e.dylib`
- **Staging:**
  - Put the four files together into `/usr/local/bin` with `avf/gpu/remote/stage-guest.py`. The probe looks for the dylib in its own directory.
  - Put the CDHashes in the trust cache with `make-avf-boot.py --gpu-bundle OUT/exctest`. arm64e runs only as a platform binary and
    loads only platform dylibs.
- **Existing output:** left as it was. Only `VMPROBE DONE` moved to the very end.
- **New output:**
  - `pages:` getpagesize, vm_page_size, vm_kernel_page_size, hw.pagesize.
  - `image <address> 16K|4K <path>`: every image outside the shared cache (the executable, dlopened dylibs) and dyld. If dyld runs from the shared cache, it is only
    shown, not counted.
  - `anywhere:` after neighboring allocations of 4K-multiple sizes, the fraction of `vm_allocate` (the way dyld reserves a dylib's range), `mach_vm_map` and mmap results that land on a 16K
    boundary.
  - `freeze executable|dylib:` mimics `FreezeFlags` exactly. It checks the address and size of a 16K-aligned 16K object (`__DATA,__data`),
    does `mprotect(PROT_READ)`, then restores it. If the alignment is wrong, it prints "V8's OS::SetDataReadOnly CHECK would trap here".
    In the gp32 version the executable-side check was folded at compile time and always PASSed (section 9). Fixed.
  - `map self|renderer: user range / used / free`: the process's user range (min/max of `TASK_VM_INFO`), runs of 1 GiB
    or more with the same VM tag (shared region, commpage, GPU carve-out, libmalloc's fixed range, PA pools 253, V8/gin/cppgc 255), and free ranges of 1 GiB or more.
    `self` is before the reproduction; `renderer` is with the reproduced reservations held.
  - `renderer …`: reproduces the reservations of section 4 in the same order with the same algorithms, prints each range, then frees them all.
    - PA: after 3 exact-size tries, over-reserves and trims. Tags are set the same as Chromium's.
    - cppgc (before V8): picks the bit-34 half.
    - V8 `OS::Allocate` and the sandbox fallback.
    - The MAP_JIT code range.
    - The ArrayBuffer pool inside the sandbox and the wasm count.
  - `RESULT images / anywhere / freeze / renderer-va / electron-renderer`.
- **Another process's map:** `vm-probe-arm64 --map PID` (root) prints only that process's `map` lines (ranges of 64 MiB or more).
  With SIP on, it may not get the task port of a hardened-runtime app. In that case use vmmap (section 9).
- **Host check:** running the arm64 build on this Mac (16K kernel) gives PASS for every RESULT and "should start". The arm64e build was
  only checked as far as compiling.

Expected results:

| Line | Current kernel (no 0007) | 0007 kernel |
|---|---|---|
| `pages:` | expected 4096 | same (`vm_page_size` stays 4K) |
| `RESULT images` | some likely on 4K boundaries (slides and dyld placement are in 4K units) | all 16K |
| `RESULT anywhere` | "some on 4K boundaries only". Only mmap 8/8 (0044) | "all on 16K boundaries" |
| `RESULT freeze` | dylib FAIL likely. The executable depends on the slide (FAIL at gp32's 0x100e25000) | executable PASS, dylib PASS |
| `RESULT renderer-va` | PASS: pools 0x4000000000, cppgc 0x400000000-0x800000000, sandbox 128 GiB 0x4800000000, TrustedRange 0x800000000 | PASS (same placement) |
| `RESULT electron-renderer` | "would die at V8's start" | "should start" |

If `renderer-va` FAILs, the model in section 4 is wrong. In that case the FAILED line tells which reservation it is, and the `map` lines show the room left.
gp33 runs the same vm-probe as gp32 (before the fix), so gp33's `renderer-va: FAIL` (cppgc) and `freeze executable: PASS` are errors of the probe,
not results of the kernel. The lines to look at in gp33 are `image`, `anywhere`, `freeze dylib`, and VS Code itself.

## 7. Run order in the guest

1. On the Mac, run `avf/tools/exctest/build.sh OUT`, and prepare the staging and the trust cache as in section 6.
2. **Boot with the current kernel:**
   1. Run `vm-probe-arm64` and `vm-probe-arm64e` to record a baseline. freeze and anywhere are expected to FAIL, renderer-va to PASS.
   2. In the same boot, put js-flags into `~/.vscode/argv.json` and launch VS Code. If the workbench draws, the workaround is confirmed.
   3. If it still dies, collect the new crash log. The problem at the step after `FreezeFlags` shows up in it.
3. **0007 kernel:**
   1. Build with `avf/k27/build.sh` and boot.
   2. Run vm-probe again. Every RESULT must PASS, with "should start".
   3. Remove js-flags from `argv.json` and launch VS Code.
   4. Check for regressions in launching the built-in apps at the same time.

## 8. Not yet confirmed

- The workaround (js-flags) was confirmed in gp32 (section 9). The 0007 kernel is next, in gp33.
- vm-probe's `renderer` reproduction is a model that transcribes the order of V8, PartitionAlloc and Blink. It must be checked against the map of a live renderer (section 9).
- The Electron entry in the README's app compatibility section must be corrected to match this report. It was not changed as part of this work.

## 9. gp32 results (0006 kernel, without 0007) and probe fixes

Run logs and screenshots are not published.

### The workaround works

- With `{"js-flags": "--no-freeze-flags-after-init"}` in `~/.vscode/argv.json`, VS Code worked.
  - After 80 seconds, `Code Helper (Renderer)` was alive at 518 MB RSS. The GPU process, utility processes and the plugin host were up too.
  - There is no Code crash report.
  - The window drew the workbench and the sign-in sheet (confirmed with a screenshot).
- This confirms the cause in section 1 (the 16K CHECK in `FreezeFlags`), and that no other problem blocks the renderer after it.

### What vm-probe confirmed

- All page sizes are 4096.
- The executable landed on a 4K boundary: `image 0x000100e25000 4K /private/tmp/vm-probe-arm64`.
- `anywhere`: vm_allocate 9/16, mach_vm_map 0/8, mmap 8/8. This matches the explanation in section 2 that 0044 aligns only mmap to 16K.
- `freeze dylib` was skipped. dlopen refused the ad hoc dylib in `/tmp` (different Team ID, non-platform file). gp33 puts both files
  in `/usr/local/bin` together with trust cache entries.
- The renderer reproduction gave PA pools 0x4000000000, sandbox 128 GiB 0x4800000000-0x6800000000, TrustedRange 0x400000000. Up to here it
  matched the first model, but cppgc failed.

### Two errors in the probe (fixed)

1. **`freeze executable` was a false PASS.**
   - `exe_v8flags` was declared `aligned(16384)`, so after inlining, clang folded `address % 16K` to 0.
   - The real address 0x100e2d000 is 0x1000 off a 16K boundary, a place where V8 would have trapped.
   - Now the address is wrapped in an empty asm and checked at run time.
2. **The cppgc order was wrong.**
   - The first model put cppgc after the V8 sandbox and TrustedRange. Then only 46 GiB is left below and 38 GiB or less above the sandbox,
     so the 48 GiB over-reservation has nowhere to go.
   - In reality Blink takes cppgc before V8 (the order in section 4). Then 48 GiB fits in the lower [14, 62) GiB, and the cage
     becomes [16, 32) GiB.
   - cppgc failing in gp32 is also a measurement showing that the upper free range ends before 464 GiB. The first version's "free up to near 512 GiB" was wrong.

The fixed vm-probe was checked again on the host (every RESULT PASS; the `map` lines show the carve-out [63, 448) GiB and the reproduced reservations
with their tags). arm64e was only checked as far as compiling.

### What to collect on the next boot

After opening VS Code, get the renderer PID:
`pid=$(pgrep -f 'Code Helper \(Renderer\)' | head -1)`

1. `sudo vmmap -interleaved -wide $pid > vmmap-renderer.txt`
   - Collect the full output. `-summary` has no addresses, so the placement cannot be seen.
   - vmmap has the `com.apple.system-task-ports.read` entitlement, so it reads hardened-runtime apps even with SIP on.
2. `sudo /usr/local/bin/vm-probe-arm64 --map $pid > map-renderer.txt`
   - Only ranges of 64 MiB or more, free ranges of 1 GiB or more, and the user range come out, one per line.
   - "no task port" means SIP is in the way; item 1 is enough then.
3. The main process, for comparison: `sudo vmmap -interleaved -wide $(pgrep -x Code) > vmmap-main.txt`
4. The output of the new vm-probe (including the `map self` and `map renderer` lines).

The expected renderer placement is as follows. Tag 253 is PartitionAlloc; 255 is V8, gin and cppgc.

| Range | Expected address | Tag |
|---|---|---|
| cppgc cage | 0x400000000-0x800000000 (16 GiB) | 255 |
| TrustedRange | 0x800000000-0x840000000(1 GiB) | 255 |
| PA core pools | 0x4000000000-0x4800000000 (32 GiB) | 253 |
| V8 sandbox (partial reservation) | 0x4800000000-0x6800000000 (128 GiB) | 255 |
| libmalloc fixed range | above about 454 GiB | — |

If cppgc is somewhere else, refit the model to that address.
