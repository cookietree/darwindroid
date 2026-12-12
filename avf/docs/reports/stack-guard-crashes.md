<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Random crashes in guest processes (stack guard, PAC, metadata): TLB entries of other processes (2026-12-08)

> This is a cleaned copy of the project's working notes.

Method: no tablet, adb or WSL was used. The crash reports already collected were read (run logs are not published): the 13 from the gp40 app sweep, Weather, Games and WeatherWidget from gp40, and the Dock summary from gp30. The `/usr/lib/system` libraries of this Mac (libdispatch, libsystem_c, libsystem_pthread) were disassembled to match the crash sites. The disassembly is not in the repository. The xnu source was read from a tree built in a work folder: public xnu-12377.121.6 with the k27 series and avf 0001-0008 on top. Assumptions are marked **(assumed)**.

## Verdict

**Most likely cause: a guest CPU uses another process's TLB entries.** A process reads or writes another process's physical page at the same virtual address. When the hypervisor (GenieZone) moves a vCPU to another physical core, the guest kernel does not know. There are two holes.

1. **Sharing of 8-bit ASIDs.** k27's board (BCM2837) lacks `HAS_16BIT_ASID`. There are 255 hardware ASIDs, but with the GUI running there are more live processes than that. xnu handles the sharing like this. Each CPU records "the process that last used this ASID" (`cpu_sw_asids`). On a switch to a different process, it flushes the ASID **only on that core** (`tlbi aside1`, `dsb nsh`). This is correct only while one CPU is one core.
2. **Global mappings of the shared region (dyld shared cache).** The flush on a switch to a different shared region is also done only on that core (`tlbi vmalle1`).

GenieZone's vCPUs are host threads that move between physical cores. They do not flush the TLB when they move. The firmware patch `avf/firmware/patches/edk2/0002` is the evidence: with core-local TLBI, 3 boots out of 3 failed, and switching to inner-shareable (broadcast) TLBI fixed it. So the core a vCPU moves to still holds entries that another vCPU filled for another process. The guest kernel's per-CPU record follows the vCPU, while the TLB stays with the core. When the two disagree, the CPU uses another process's entries without any flush.

The crash reports look exactly like this. Processes die after reading values that every process keeps at the same address but whose contents differ per process.
- `___stack_chk_guard`: written at random at startup, so each process has its own copy.
- pthread's global variables and `_main_thread`
- the objc class cache
- the malloc metadata at 0x1007e0000

The values read are not garbage but **values that are right in another process**: heap pointers not mapped in this process, zeros where this process had written nonzero values, and signatures and tokens that do not match each other.

**Tablet result (gp42, 2026-12-08, section 9): confirmed.** On the same disk, the current kernel gave `asid-test` alias FAIL (foreign=40, secret=4), and 14 crash reports came out in 3 minutes. 0009 gave PASS (foreign=0), and in the 30 minutes that followed, with 68 apps run, there were 0 crashes of this kind.

**Confidence (before the tablet run): high (about 80%).** That the holes exist was confirmed with the source and a model (section 4). The condition that opens them, no TLB flush on migration, was shown by edk2 0002. The remaining 20% was whether this is the **only** cause of these crashes. The tablet's `asid-test` result and a sweep with the 0009 kernel decide that (section 6).

**Fix: kernel patch 0009** (`avf/patches/xnu-12377/0009-pmap-a-hardware-ASID-per-address-space-and-non-globa.patch`).
- Give each process its own 16-bit ASID. The hardware supports it: in `ID_AA64MMFR0_EL1 0x2100022200101122` from the firmware console, ASIDBits is 2.
- Make the shared region mappings non-global.

Then one process's TLB entries cannot match for another process. No place is left where correctness depends on a core-local TLBI. The only flushes left are the broadcasts (`...is`) when a process ends and when a mapping changes, and those reach every core.

**Ruled out** (evidence in section 3):
- copyout overruns
- loss of registers or of the thread pointer
- 0006, 0007, 0008
- the difference between the host's 16K and the guest's 4K page size
- ulock errors (they are only a consequence)

---

## 1. Evidence: what the crashes have in common

The gp40 sweep (4 vCPUs, 69 apps opened one after another, 32 minutes, 2026-12-07 09:51-10:18 guest time) produced 14 crash reports (Weather's not yet collected). Earlier gp40 runs and gp30 were looked at too.

| Process | Time | Kind | Location | What was read |
|---|---|---|---|---|
| coreauthd | 09:51:42 | stack guard | `_dispatch_mach_msg_send` (after mach_msg2) | the canary on the stack differs from `___stack_chk_guard` read again |
| accessoryupdaterd | 09:51:54 | stack guard | `_xpc_graph_unpack_impl` (after receive) | same |
| WebContent | 09:54:57 | PAC failure | `pthread_self` | the main thread's `sig` and munge token do not match each other (XOR 0xbd01948d3736613a, not a thread address). Each looks normal on its own |
| Freeform | 09:56:40 | stack guard | Foundation `writeToFileNoAux` (after write) | canary |
| iconservicesagent | 09:56:55 | stack guard | `_dispatch_event_loop_wait_for_ownership` (after kevent_id) | canary |
| Image Capture | 09:57:47 | stack guard | `_dispatch_mach_msg_send` (same place as coreauthd) | canary |
| hybridsearchd | 10:00:20 | stack guard | libswift_Concurrency | canary |
| opendirectoryd | 10:03:25 | PAC failure | the PAC-authenticated call in `_pthread_wqthread`, function pointer = 0 | below |
| cfprefsd | 10:05:04 | libdispatch assertion | `_dispatch_alloc_continuation_free` (thread exit) | continuation bitmap "failed to clear bit exclusively" |
| akd | 10:06:21.982 | libmalloc assertion | `_xzm_xzone_fresh_chunk_init.cold.2` | xzone metadata 0x1007e0f88 |
| BackgroundShortcutRunner | 10:06:22.153 | libmalloc assertion | `_xzm_xzone_malloc_freelist_outlined` | **same VA 0x1007e0f88**, 170 ms later. ulock_wait on the lock word's owner 0x64cf gave EOWNERDEAD (105) |
| trustd | 10:06:34 | SIGBUS (translation fault) | `objc_msgSendSuper2`, `-[__NSSingleObjectSetI dealloc]` | the class cache points to unmapped 0x78e8c21950 |
| Siri AI | 10:06:34 | abort | ICU `uhash_get` | hash table corrupted (less specific) |
| Games (earlier gp40 run) | 09:19 | crash | objc message send | class cache 0x003f007b10d97800: bucket 0x7b10d97800 is not mapped |
| WeatherWidget (earlier gp40 run) | 09:36 | crash | CF | class_rw_t 0x7302000820 of `__NSCFBoolean` is not mapped |
| Weather (earlier gp40 run) | 09:27 | PAC failure | `autda` | the isa of a stack object is 0 |
| Dock(gp30) | | SIGSEGV 0x10027b010 | `mach_msg2_trap` | asi "stack buffer overflow" |

**opendirectoryd is the cleanest example.** `_pthread_wqthread` reads the workqueue function pointer in libpthread `__DATA`, and an init flag on another page 16 KiB
away. If the flag is 1, it calls the pointer with a PAC-authenticated call.

The flag read as 1 (initialized) and the function pointer read as 0. Workqueue threads exist only after that function is registered, so in this process the pointer cannot be 0. The two globals are on different 4K pages. One page read its own copy, and the other page read a different copy, one where the function had not been registered. This is what a wrong translation of a single page looks like.

Common points:
- **The code paths vary.** The 14 crashes happen in more than ten different functions. Even the stack guard failures come after a mach_msg2 send, an xpc receive, write, kevent_id and Swift concurrency. They also happen in malloc, objc and pthread paths with no system call at all. A copyout bug in one system call does not explain this.
- **What is wrong is always "private data that every process keeps at the same address".**
  - `___stack_chk_guard` (libsystem_c `__DATA`, written at startup)
  - pthread data (`_main_thread`, the token, the workqueue function)
  - objc class caches and rw data in the shared cache's dirty `__DATA`
  - the fixed range 0x1007e0000 of xzone malloc
  - libdispatch's continuation bitmap
- **The values read are right somewhere else.** Heap addresses absent from this process, signed pointers that pass authentication, zeros, and signatures and tokens that do not match each other. With k27 0009 (`ml_default_jop_pid` is 1), all processes share the PAC keys. So another process's signed pointer passes authentication too. That is why PAC failures are rare. The two that failed were a zero and a mismatched pair.
- **akd and BackgroundShortcutRunner** died 170 ms apart in malloc metadata at the same VA. The kernel answered that the owner written in BackgroundShortcutRunner's lock word (0x64cf) was dead (EOWNERDEAD). It looks like a thread name written by another process **(assumed)**.
- **The thread pointers are intact.** The pthread checks on the abort paths all pass. In coreauthd, Freeform, Image Capture and iconservicesagent, `sig ^ token` is the process's own stack address (for example coreauthd 0x16f984000). The TSD (TPIDRRO_EL0) and the process's own pthread are consistent.
- **The stack guard breaks after a blocking system call.** The canary code reads `___stack_chk_guard` at function entry, keeps it on the stack, and reads it again at the end to compare. In between, the thread slept (mach_msg2, kevent, write). Other processes ran, the vCPU idled (WFI exits to the hypervisor), and the host thread can wake on a different core. The second read goes through the new core's TLB.
- **Same shared region.** All 14 are arm64e Apple platform binaries with the same shared cache base. So the crashes so far are explained by hole 1 (ASID sharing) alone. For hole 2, see section 2 below.
- **It starts when the GUI runs.** ASID sharing needs more than 255 live processes. In the model (section 4), too, ASID sharing is 0 with 200 live processes.

## 2. The shape of the holes

**8-bit ASIDs**
- xnu splits a virtual ASID (up to `MAX_ASIDS` 2048) into a hardware ASID (255 of them) and the upper bits (`sw_asid`).
- `pmap_switch_internal` compares this CPU's `cpu_sw_asids[hw]` with the new pmap's `sw_asid`. If they differ, it does `pmap_flush_core_tlb_asid_async` (`tlbi aside1`) and `sync_tlb_flush_local` (`dsb nsh`).
- This record lives in the guest CPU's per-CPU data.

Here is an example of how it goes wrong.
1. vCPU0 runs process A (hardware ASID h, sw 0) on core 1. A's entries (tag h) build up on core 1.
2. vCPU1 ran process B (h, sw 1) on core 2. vCPU1's record is h = sw 1.
3. The host moves vCPU1 to core 1.
4. B runs again. The record matches B, so there is no flush.
5. When B reads VA v, it hits A's entry left on core 1. B reads A's `___stack_chk_guard` and aborts. A write corrupts A's memory instead, as with the malloc metadata and the bitmap.

**Global shared region.** The shared region's PTEs are global. Several processes share the entries of the same shared region. The core is flushed only on a switch to a process in a different shared region (`flush_core_tlb_async` when `cpu_nested_pmap` changes). This record also follows the vCPU. It is a problem only when there is more than one shared region.

xnu makes a separate shared region when any of the following differ (the key of `vm_shared_region_lookup`).
- CPU subtype: arm64 versus arm64e
- `shared_region_id`, set by Team ID or entitlement
- whether it is DriverKit
- reslide

So when an arm64 app runs (a third-party app such as VS Code), hole 2 opens **(assumed; the shared regions in the guest were not counted)**. All crashes in this sweep are in one region.

**The other TLB flushes are broadcasts, so they are fine.**
- `pmap_destroy_internal`: `flush_tlb_async` → `tlbi aside1is`, then `free_asid`
- Mapping changes: the `...is` in `flush_mmu_tlb_region_asid_async`. For the nested pmap it flushes all ASIDs.
- unnest and the CPU copy windows
- The only core-local TLBIs at runtime are the three in `pmap_switch_internal` and the idle path in `cpu.c` (wfi flag 2).

The holes are exactly in those three.

## 3. Ruled out

- **copyout overrun**
  - The crash sites vary. Some paths have no system call.
  - Right below the canary in `_dispatch_mach_msg_send` are the buffers passed to mach_msg2. In a send-only call, the kernel does not write past them into this stack **(assumed)**.
  - The direct test is `asid-test guard` (section 5). It checks mach_msg receive (exact size, small buffer), kevent64, fstat, getattrlist, proc_pidinfo and sysctl with guard bytes right after the buffer.
- **Loss of registers or state**
  - The thread pointer checks are consistent.
  - The values read are not values with flipped bits but another process's values.
  - The direct test is `asid-test regs`. It checks x19-x28, d8-d15 and TPIDRRO_EL0 across blocking system calls.
- **0006** (B keys off for arm64): all crashes are arm64e, and 0006 changes only threads whose keys are off.
- **0007** (16K layout): changes only the layout. It gives a layout that is consistent within a process; it does not make other processes' data visible.
- **0008**: changes only vsock rules.
- **k27 0009** (shared PAC keys): not the cause. It only lets other processes' pointers pass authentication.
- **Host 16K / guest 4K**: the stage-2 granule has nothing to do with stage-1 ASID tags.
- **ulock_wait error** (Abort Cause 105, EOWNERDEAD): the result of a lock word that points to a thread not present in this process.
- **cpus=1 boot argument panic** (`recount_track_cpu_kind: element modified after free`): taken to be a separate problem, caused by the mismatch between the 4 CPUs in the ADT and `cpus=1` **(assumed, not investigated)**. A single vCPU also moves between cores, so this is not an A/B that separates causes.

## 4. Kernel patch 0009 and the model test on the Mac

### What 0009 does

| File | What changed |
|---|---|
| `pexpert/pexpert/arm64/BCM2837.h` | `HAS_16BIT_ASID 1`, `PMAP_NESTED_NONGLOBAL 1`. A comment giving the reason |
| `osfmk/arm/pmap/pmap.c` | The four changes below |
| `osfmk/arm64/cpu.c` | Wraps the `cpu_sw_asids` bzero in `cpu_data_init` in `#if !HAS_16BIT_ASID`. With 16 bits that field does not exist, so it was a compile error |

Changes in `pmap.c`:
- `pmap_nested_nonglobal` (default true)
- boot argument `avf-nested-ng=0` goes back to the old global mappings (for A/B)
- `pmap_construct_pte` also sets nG on PTEs of the nested pmap
- at the end of `pmap_init`, it panics if ID_AA64MMFR0_EL1.ASIDBits is not 2, and prints one line if it is

With `HAS_16BIT_ASID` on, xnu's existing paths are used as they are.
- `TCR_EL1.AS` is set (`TCR_EL1_ASID` in `proc_reg.h`).
- `alloc_asid` uses the virtual ASID directly as the hardware ASID (vasid + 1, up to 2048). There is no sharing.
- The sharing check in `pmap_switch_internal` is not compiled.

The ASID part is the `HAS_16BIT_ASID` path that already exists in `pmap.c` (Apple turns this macro on for its H16 and H17 boards). Making the whole shared region nG is new, added for AVF. The PTEs of unnested twigs already become nG today, so this amounts to treating every other twig as unnested too. Flushes of the nested pmap already target all ASIDs (`PMAP_TYPE_NESTED` in `flush_mmu_tlb_region_asid_async`).

**Cost**
- The shared cache's TLB entries are filled separately for each process. The first touch of a shared cache page after a process switch is a page table walk.
- This is expected to be small **(assumed)**. An A/B with `avf-nested-ng=0` can measure it.
- 16-bit ASIDs themselves cost nothing. If anything, the flushes for ASID sharing go away.

**Applying**
- k27's base is xnu-12377.121.6 (ac9718f), not 12377.1.9. Like 0006, 0009 applies only to the k27 tree (`k27_tree` in `env.lock.json`).
- `git am` of 0001-0009 onto that tree succeeds. The resulting tree is the same as the working tree used here (confirmed).

### Model test `avf/tools/asidtest/model/run.sh XNU`

At build time it cuts code out of the xnu tree and puts it in `$TMPDIR/asidmodel`. None of it goes into the repository.
- `pmap.c`: the ASID globals, `pmap_update_plru`, `alloc_asid`, `free_asid`, `pmap_flush_core_tlb_asid_async`, `pmap_switch_user_ttb`, `pmap_switch_internal`, and the nG decision chain of `pmap_construct_pte`
- `pmap.h`: the ASID constants
- `kern/bits.h`

This code is compiled per configuration together with `asid-model.c`. The machine the model simulates:
- 8 physical cores, each with a TLB (256 sets × 8 ways)
- 4 vCPUs. A vCPU now and then moves to a free core, and the TLB stays as it is when it moves.
- A core-local TLBI flushes only the current core; a broadcast flushes every core.

Processes and addresses:
- 600 live processes. At each step, with 2% probability, one ends (broadcast, then `free_asid`) and a new process starts (`alloc_asid`).
- Every process keeps the following at the same addresses.
  - 24 private pages: stack, heap
  - 48 shared cache text pages: nested pmap
  - 16 shared cache `__DATA` pages: 90% unnested into a private copy, the rest nested
- 3% are in a different shared region.

An access that hits a physical address that is not the process's own counts as stale. Results on this Mac with the 0009 tree (seed 0x5eed, 300,000 steps, 4.7 seconds):

```
board: HAS_16BIT_ASID=1 PMAP_NESTED_NONGLOBAL=1; cpu.c cpu_sw_asids guarded
today: stale=124056 (alias=3320 global=120736 cow=673) accesses=19200000 live=600 asid-shared=556 ... migrations=19107 ... [8-bit ASIDs, shared region global]
today-pinned: stale=0 (alias=0 global=0 cow=0) ... migrations=0 ... [8-bit ASIDs, shared region global]
board: stale=0 (alias=0 global=0 cow=0) ... asid-shared=0 ... migrations=18976 ... [16-bit ASIDs, shared region non-global]
board-avf-nested-ng=0: stale=115679 (alias=0 global=115679 cow=0) ... [16-bit ASIDs, shared region global]
8bit-ng: stale=2667 (alias=2667 global=0 cow=608) ... [8-bit ASIDs, shared region non-global]
today-200-processes: stale=111746 (alias=0 global=111746 cow=0) live=200 asid-shared=0 ...
asid-model: PASS board (16-bit ASIDs, non-global shared region) stale=0 with moving guest CPUs; today stale=124056 moving, 0 pinned
```

How to read it:
- `today` (before 0009) reads other processes' memory when vCPUs move.
  - `alias`: ASID sharing
  - `global`: global entries of another shared region
  - `cow`: of these, the dirty `__DATA` cases, that is, the `___stack_chk_guard` case
- `today-pinned` is 0. xnu's logic is right on hardware where a CPU stays on its core, and the model's TLB semantics are right too.
- `board` (0009) is 0 even with moving vCPUs.
- Half a fix leaves some.
  - `board-avf-nested-ng=0`: 16-bit ASIDs with a global shared region. A problem only when another shared region exists.
  - `8bit-ng`: 8-bit ASIDs with an nG shared region
- `today-200-processes`: with fewer than 255 processes there is no ASID sharing. Only the global entries remain.

The global numbers are large because of the 3% second shared region in the model. That value is an assumption. The numbers to compare with the real sweep's crashes are `alias` and `cow`.

Running the same script on the 0008 tree (without 0009) gives `asid-model: FAIL` and names each missing piece.
- the two definitions in BCM2837.h
- the wrapping in cpu.c
- the nG branch
- the boot argument
- the ASIDBits check
- board stale

## 5. Guest test `asid-test`

`build.sh` builds `avf/tools/asidtest/asid-test.c` for arm64 and arm64e. It is ad hoc linker-signed, like exctest. The last line is always `asid-test MODE: PASS|FAIL ...`, and the exit status is 0 or 1.

**alias** (default): `asid-test [-p 300] [-t 120] [-n 16] [-c 1]`
- One parent forks 300 children. The children keep the following at the same addresses, each with its own physical pages.
  - the stack
  - this binary's `__DATA` copy (`g_secret`)
  - a 16-page block (one tag per 4K)
- Each child loops in this order.
  1. Write a `{magic, pid, page, gen}` tag on each page.
  2. Block. Four ways, in rotation: nanosleep, a 1 ms mach_msg receive on an empty port (mach_msg2), a 1 ms kevent64, sched_yield plus a 50 µs spin.
  3. Check the tags and the two secret values (`__DATA`, stack).
  4. Write a new generation every four rounds.
- Verdicts:
  - `FOREIGN`: another child's pid is seen
  - `GARBAGE`: not a tag
  - `STALE`: an old generation of its own tag. Its own write went elsewhere
  - `SECRET`: a secret value changed
  - `deaths`: a child died from a signal
- Any one of these means FAIL. Up to 8 event lines are printed. `cpu A>B` is the guest CPU number before and after blocking (the low 12 bits of TPIDR_EL0).
- A progress line is printed every 30 seconds. The start line gives the number of processes on the system. If it is under 255, the PASS line says so.
- `-c 1` is the control. It maps the block MAP_SHARED, so it must FAIL.

**regs**: `asid-test regs [-t 30]`
- 8 threads put values in x19-x28 and d8-d15 with an asm helper.
- In that state they make the same four blocking calls, and compare on return.
- TPIDRRO_EL0 (TSD) is compared too, and so is TPIDR_EL0 without the CPU and cluster numbers.

**guard**: `asid-test guard [-t 30]`
- 4 threads watch 64 bytes of 0xa5 guard right after the buffer in these calls.
  - mach_msg receive of the exact size. The trailer mixes AV and AUDIT.
  - a buffer that is too small, with MACH_RCV_LARGE
  - one kevent64 slot
  - fstat
  - getattrlist of the exact size
  - proc_pidinfo
  - sysctl
- It prints the first overrun.

**Results on this Mac (M series, macOS 26) with arm64** (the hardware is correct, so all must PASS):

```
asid-test alias: PASS foreign=0 garbage=0 stale=0 secret=0 deaths=0 procs=300 system=1014 pages=16 rounds=2748022 secs=10 cpus=0x3ff
asid-test regs: PASS calls=31881 changed=0 first-mask=0 tpidr-changed=0 secs=5
asid-test guard: PASS calls=12951540 overruns=0 secs=3
asid-test alias: FAIL foreign=820113 garbage=0 stale=145 secret=0 deaths=0 procs=20 ... (processes saw other processes' memory)   ← -c 1 control
```

The arm64e build does not run on this Mac (third-party arm64e). Only compiling and linking were checked. The SHA-256 of the built binaries is below. If the binaries are missing, rebuild them with `build.sh`.
- `asid-test-arm64e`: a40bbc445d718b34ccc2edfba917fabee9b667a8f0cc62dba6f1fcb74c7098f5
- `asid-test-arm64`: 3bae32a42ff5703f536583a112f1bc6e364f8369c7b16a7c3c653a839397e711

## 6. What to do on the tablet

**1. Mac, build**

```sh
avf/tools/asidtest/build.sh OUT          # OUT/asidtest/asid-test-arm64, asid-test-arm64e
avf/tools/asidtest/model/run.sh XNU      # optional: model test with the 0009 tree, last line "asid-model: PASS ..."
```

Move `OUT/asidtest` to WSL as with exctest (for example `/opt/darwindroid/macOS-DroidVM/out/asidtest`).

**2. WSL, deploy with the current kernel (VM stopped)**: add the two to the usual redeploy. If `EXTRA_STAGE` or `--gpu-bundle` is already in use, append to it.

```sh
EXTRA_STAGE='python3 /opt/darwindroid/avf/gpu/remote/stage-guest.py /opt/darwindroid/macOS-DroidVM/out/asidtest/asid-test-arm64e /opt/darwindroid/macOS-DroidVM/out/asidtest/asid-test-arm64 macos-stage.img'
BOOT_ARGS='… --gpu-bundle /opt/darwindroid/macOS-DroidVM/out/asidtest'
```

**3. Guest, current kernel (A).** Run after logging in, once the GUI is up. The console commands contain no single quotes. Do not use `log show`.

```sh
ps -A | wc -l
asid-test-arm64e -p 20 -t 5 -c 1
asid-test-arm64e regs -t 30
asid-test-arm64e guard -t 30
asid-test-arm64e -p 300 -t 120 > /tmp/asid-a.txt 2>&1 &
```

- The first line is the number of processes on the system. It is expected to be over 300 **(assumed)**.
- The control must give `asid-test alias: FAIL foreign=…`. PASS means the test does not run as intended in the guest; report that line.
- regs and guard each give one last line.
- alias runs 300 children for 2 minutes. The console is slow, so run it in the background and read it with `tail -12 /tmp/asid-a.txt` after 2 minutes 30 seconds.
- The host moves vCPUs more often when it is busy **(assumed)**. So it is better to have a few apps open at the same time (such as `launchctl asuser 501 open -a Maps`).
- If there is time, run once more for longer: `-p 600 -t 600`, 10 minutes.

**4. WSL, build 0009**

```sh
bash /opt/darwindroid/avf/k27/build.sh patches   # 0009 as a commit on the k27 tree (0001~0008 are "have")
bash /opt/darwindroid/avf/k27/build.sh kernel
bash /opt/darwindroid/avf/k27/build.sh kc
```

- The output of `build.sh patches` must contain `apply 0009-pmap-a-hardware-ASID-per-address-space-and-non-globa.patch`.
- Deploy as in 2, with the new kernel collection and the same disk.

**5. Guest, 0009 kernel (B)**
- The boot console must have this line.
  `pmap: a hardware ASID per address space (16-bit, 2048), shared region mappings non-global, ID_AA64MMFR0_EL1 0x2100022200101122`
- If the panic `pmap: this kernel gives each address space a 16-bit ASID of its own, but ID_AA64MMFR0_EL1 0x… has 8-bit ASIDs` appears instead, the register the guest sees differs from what the firmware saw. Go back to the current kernel and report that line.
- Run the commands from 3 in the same order. Use `/tmp/asid-b.txt` as the output file.
- Then do one 69-app sweep as in gp40. The baseline for A is 14 crash reports in 32 minutes.

**6. Optional: half A/B.** Add `--kernel-arg avf-nested-ng=0` to `BOOT_ARGS`.
- The boot line changes to `shared region mappings global (avf-nested-ng=0)`.
- All crashes in this sweep are in one shared region, so this boot is also expected to be clean **(assumed)**.
- Running an arm64 app (VS Code) alongside may make a difference.
- The performance difference (the cost of nG) is also measured with this A/B.

**Expected results and how to read them**

| Line | Current kernel (A) | 0009 (B) |
|---|---|---|
| `-c 1` control | `FAIL foreign=…` | `FAIL foreign=…` |
| `regs` | `PASS … changed=0 … tpidr-changed=0` | same |
| `guard` | `PASS … overruns=0` | same |
| `alias` last line | `FAIL foreign=N …` (if the hypothesis is right and the test triggers it), preceded by `FOREIGN pid … pid …'s tag … cpu A>B` lines | `PASS foreign=0 garbage=0 stale=0 secret=0 deaths=0 …` |
| boot console | (no line) | `pmap: a hardware ASID per address space (16-bit, 2048), shared region mappings non-global, …` |
| app sweep | 14 in 32 minutes (stack guard, PAC, malloc, dispatch, objc) | 0 of this kind |

Judging each case:
- **alias FAIL on A, PASS on B, and a clean sweep**: the cause and the fix are confirmed.
- **alias PASS on A**: the test did not cause migrations (a frequency problem). It does not mean the hypothesis is wrong. Run `-p 600 -t 600` together with apps, and let B's sweep result decide.
- **alias FAIL or the same kind of crash on B**: there are more stale paths. Report the following.
  - the `FOREIGN`/`STALE` lines
  - the pmap line from boot
  - the new .ips files
- **regs FAIL**: register state changes across system calls. A separate bug. Report `first-mask` (bit N = xN, 32+N = dN).
- **guard FAIL**: copyout overruns. Report the `first overrun:` line.
- **deaths>0 and foreign=0**: a child died. Collect `/Library/Logs/DiagnosticReports/asid-test-*.ips`.

## 7. What remains

- The tablet results are in section 9. Confirmed.
- How many shared regions there really were in this sweep was not counted (the weight of hole 2). Checking whether arm64 (not arm64e) processes or apps with a Team ID run in the guest would tell **(assumed)**.
- Weather's report from the gp40 sweep has not been collected yet.
- 0009 does not stop vCPU migration. It only keeps the TLB from mixing processes. The same process's entries stay on several cores, but their contents are the same, so they are correct. When they change, broadcasts remove them.
- The cpus=1 panic (`recount_track_cpu_kind`) was not investigated.

## 8. Changed files

| File | Contents |
|---|---|
| `avf/patches/xnu-12377/0009-pmap-a-hardware-ASID-per-address-space-and-non-globa.patch` | New file. Kernel patch (section 4). `git am` on top of 0001-0008 |
| `avf/tools/asidtest/asid-test.c` | New file. Guest test (alias, regs, guard) |
| `avf/tools/asidtest/build.sh` | New file. arm64 and arm64e builds |
| `avf/tools/asidtest/model/asid-model.c` | New file. Mac-side model for 0009 (the xnu code is taken from the tree at build time) |
| `avf/tools/asidtest/model/run.sh` | New file. Tree check, code extraction, per-configuration build and run, verdict |
| `stack-guard-crashes.md` | This report |

All new files are SPDX BSD-2-Clause-Patent. No Apple code or disassembly is in the repository. The model takes code from the xnu tree only at build time, and keeps its output in `$TMPDIR`.

## 9. Tablet results (gp42, 2026-12-08)

Run in the order of section 6. One disk with asid-test on it, and two boot images: A is the current kernel (0001-0008), B is 0009. Screen off, on battery, 4 vCPUs, 6 GiB of memory. The run logs are not published.

| | A: current kernel | B: 0009 |
|---|---|---|
| pmap line on the boot console | none | `pmap: a hardware ASID per address space (16-bit, 2048), shared region mappings non-global, ID_AA64MMFR0_EL1 0x2100022200101122` |
| Time to WindowServer | 88 seconds | 85 seconds |
| Processes on the system | 550 | 518 |
| `-c 1` control | `FAIL foreign=495808 …` (as expected) | `FAIL foreign=521356 …` (as expected) |
| `regs -t 30` | the test process aborted with `__stack_chk_fail` | `PASS calls=90474 changed=0 first-mask=0 tpidr-changed=0` |
| `guard -t 30` | `PASS calls=10179449 overruns=0` | `PASS calls=11573842 overruns=0` |
| alias `-p 300 -t 120`, with 5 apps open (Maps, Safari, Music, Photos, Notes) | `FAIL foreign=40 garbage=0 stale=0 secret=4 deaths=3`, 850 processes on the system | `PASS foreign=0 garbage=0 stale=0 secret=0 deaths=0`, 820 processes on the system |
| alias rounds | 2,797,178 | 4,308,681 |
| New crash reports during the 3 minutes of tests | 14 | 0 |
| 68-app sweep (about 30 minutes) | (gp40 sweep: 13 to 14 in 32 minutes) | 1: Weather's `CAMetalLayerInvalid`, not this problem |

A's `FOREIGN` lines come in pairs. When pid 1160 sees pid 1378's tag, 1378 also sees 1160's tag. It looks as if the two processes had the same hardware ASID and used each other's TLB entries. Some lines have the same vCPU number before and after (`cpu 0>0`). Even when the guest sees the same CPU, the vCPU may have been moved to another physical core in between, which fits the picture in section 2.

13 of the reports collected on A have the same shape as the crashes in section 1.
- `stack buffer overflow` (`__stack_chk_fail`): Dock (2), WindowServer, logd, com.apple.dock.extra, asid-test (2; the regs test is one of them)
- SIGSEGV: `malloc_type_zone_malloc` (IntelligencePlatformComputeService), `_dyld_get_objc_selector` (Music), objc_msgSend in `FPCAMetalLayerState` (avf-metal-probe)
- WebKit.Networking: `os_unfair_lock_assert_owner` failure in libpas

B's alias ran 1.5 times as many rounds as A's. No cost of the nG mappings was visible. If anything, crashes and restarts ate time on A **(assumed)**.

Verdict: the cause and the fix are confirmed (the first case under "Judging each case" in section 6). 0009 is the default kernel. The `avf-nested-ng=0` half A/B was not run.
