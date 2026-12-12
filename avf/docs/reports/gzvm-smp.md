<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Why an 8 vCPU macOS VM dies on GenieZone and how to prevent it (2026-12-10, analysis only)

> This document is a copy of the project's working notes, cleaned up for publication.

## Summary

- The `InternalError` in the crosvm log is `GZVM_EXIT_INTERNAL_ERROR` (0x92920007), which the GenieZone hypervisor writes itself. Failures in the kernel driver's
  stage 2 handling (pinning, mapping) do not produce this code. They come out as `GZVM_EXIT_EXCEPTION` and become a different message in crosvm ("vcpu hit unknown error").
  So the error originates inside the GenieZone hypervisor, which is closed source.
- The `unknown gzvm exit reason` in the panic that follows is `GZVM_EXIT_UNKNOWN` (0x92920000). crosvm only warns on InternalError and runs the same vCPU
  again, and on that next run the hypervisor returns UNKNOWN. One fault shows up as two lines.
- After the prefault, all guest RAM is pinned with `FOLL_LONGTERM`. So swap, LRU, compaction, page migration and KSM cannot touch guest
  RAM. They are unlikely to explain today's crash.
- The strongest remaining hypothesis (guess) is: "when there are more vCPU threads than usable host cores, vCPU threads are preempted between hypervisor runs
  and moved to other cores more often, and this hits a bug inside GenieZone". With the screen off, the cpuset shrinks to 4 A720 cores, and 8 vCPUs overlap
  2:1.
- The cheapest and surest fix is to keep the vCPU count at or below the number of cores usable at that moment (4 with the screen off). If 8 vCPUs are really needed, keep the screen on
  to hold the top-app cpuset (8 cores), and try pinning each vCPU thread to its own core. It is best to separate the hypotheses first with the tests below.

## 1. Sources read and versions

- The GenieZone driver is not in mainline Linux master (torvalds/linux has no `drivers/virt/geniezone/` and no `include/uapi/linux/gzvm.h`,
  checked today). It is in the Android Common Kernel (ACK).
  - `kernel/common` `android15-6.6` @ `403443e0a004` (taken as the closest to this device, because Dimensity 9400 family devices ship with a 6.6 kernel; guess)
  - `kernel/common` `android16-6.12` @ `65a6a9137938`. The GenieZone files are nearly the same as in 6.6 (only the trace hook location in `gzvm_mmu.c` and the `remove` return type differ),
    and this does not affect the conclusions below.
  - Line numbers below refer to `android15-6.6`.
- Samsung's SM-X736N kernel source (opensource.samsung.com) was not obtained (login/download required). Whether Samsung changed the GenieZone parts is unknown.
- crosvm: AOSP `platform/external/crosvm` `main` @ `853aaa9bdb28`. The device's crosvm differs slightly from this. The panic location in the device log is
  `mod.rs:1225:34`; in main the same line is 1222. Column 34 matches exactly the position of `panic!` in `            GZVM_EXIT_UNKNOWN => panic!(`,
  and does not match the final `r => panic!(...)` (column 18). Also, the device message has no number. So the device's panic is the `GZVM_EXIT_UNKNOWN` line.
- AVF: `platform/packages/modules/Virtualization` `main` @ `175a51b30123` (`android/virtmgr/src/crosvm.rs`, `VirtualMachineRawConfig.aidl`,
  `CpuOptions.aidl`). The device's AIDL has more fields than this (`osName`, `pflash`, `hostServices`; used by the app's `VmRunner.java`).

## 2. Meaning of the exit codes

### 2.1 Definitions (`include/uapi/linux/gzvm.h`)

- Lines 181-195: `GZVM_EXIT_UNKNOWN=0x92920000`, `MMIO=…01`, `HYPERCALL=…02`, `IRQ=…03`, `EXCEPTION=…04`, `DEBUG=…05`, `FAIL_ENTRY=…06`,
  `INTERNAL_ERROR=…07`, `SYSTEM_EVENT=…08`, `SHUTDOWN=…09`, `GZ=…0a`, `IDLE=…0b`, `IPI=…0d`.
- Lines 285-290: `INTERNAL_ERROR` carries `suberror`, `ndata` and `data[16]`. The only description is "The errors from hypervisor"; the suberror values are not defined
  in the public header. crosvm neither reads these values nor logs them.
- The `exception` subcodes are only `GZVM_EXCEPTION_UNKNOWN=0` and `GZVM_EXCEPTION_PAGE_FAULT=1` (lines 197-201). Stage 2 faults take this path.

### 2.2 Who produces what (driver, `drivers/virt/geniezone/gzvm_vcpu.c`)

- `gzvm_vcpu_run()` lines 132-210. It enters the hypervisor with HVC `MT_HVC_GZVM_RUN` and branches on the reason it came back out (`res.a1`)
  (`arch/arm64/geniezone/vcpu.c` lines 51-62; the HVC return value `ret` is ignored).
  - Handled in the kernel, then re-entered: `MMIO` (ioeventfd write), `HYPERCALL` (PTP time, MEM_RELINQUISH), `EXCEPTION` (page fault),
    `IRQ`, `GZ`, `IDLE` (arms a timer and sleeps), `IPI` (wakes all vCPUs).
  - Passed up unchanged to user space (crosvm): `DEBUG`, `FAIL_ENTRY`, `INTERNAL_ERROR`, `SYSTEM_EVENT`, `SHUTDOWN` (lines 174-182), and
    `UNKNOWN`/anything else (lines 193-197; in that case the kernel log shows `vcpu unknown exit`).
  - The driver never produces `INTERNAL_ERROR` itself. The `exit_reason` in the `run` page (a page shared by the driver and the hypervisor) is
    written by the hypervisor. So InternalError is a value produced by the GenieZone hypervisor.
- Page faults (`gzvm_exception.c` lines 18-41, `gzvm_mmu.c` lines 256-274): if handling fails, the code returns `false` and `EXCEPTION` goes up to user space unchanged.
  crosvm turns it into `GZVM_EXIT_EXCEPTION => Err(EINVAL)` (mod.rs line 1190), and the vCPU loop prints `vcpu hit unknown error: Invalid argument` and
  ends the VM as Crash (`src/crosvm/sys/linux/vcpu.rs` lines 490-496). Today's log does not have this shape, so failures in the driver's stage 2 handling
  (`pin_user_pages` failure, `MAP_GUEST` failure) are not the direct cause.
- When a signal arrives (`signal_pending`), the driver ends the loop, calls the `gzvm_arch_inform_exit()` HVC and returns `-ERESTARTSYS` (lines 204-208).

### 2.3 The crosvm side (`hypervisor/src/geniezone/mod.rs` lines 1186-1224, `src/crosvm/sys/linux/vcpu.rs` line 489)

- `GZVM_EXIT_INTERNAL_ERROR => Ok(VcpuExit::InternalError)` (line 1220). The vCPU loop has no case for this, so it only prints the warning `unexpected vcpu exit: InternalError`
  (line 489) and calls `run()` again.
- On the re-entered run the hypervisor writes `GZVM_EXIT_UNKNOWN`, and `GZVM_EXIT_UNKNOWN => panic!("unknown gzvm exit reason\n")` (line 1222, on the device
  line 1225) makes that vCPU thread panic. crosvm uses panic=abort, so it ends with SIGABRT (signal 6).
- So "InternalError followed by unknown" is not two causes. It reads as the hypervisor marking the VM (or that vCPU) as being in an error state and then refusing it from then on
  (guess: the state after an error is not publicly documented). Several vCPU threads printing the same warning also fits the reading "the whole VM is in an error state".
  The first vCPU to print the warning, and the time it did, are the clue.

### 2.4 Memory handling (`gzvm_mmu.c`, `gzvm_vm.c`, `arch/arm64/geniezone/vm.c`)

- Demand paging: if `GZVM_CAP_ENABLE_DEMAND_PAGING` is accepted at VM creation, memory is demand paged; otherwise everything is populated up front
  (`gzvm_vm.c` lines 600-615, `setup_mem_alloc_mode`). If the hypervisor supports block granularity, the driver maps 2 MiB at a time (`GZVM_BLOCK_BASED_DEMAND_PAGE_SIZE = PMD_SIZE`,
  `gzvm_drv.h` line 71) (`handle_block_demand_page`, `gzvm_mmu.c` lines 193-245, under `demand_paging_lock` and `mem_lock`).
- Pinning: every guest page is pinned with `pin_user_pages(FOLL_HWPOISON | FOLL_LONGTERM | FOLL_WRITE)` (`gzvm_mmu.c` lines 63-119, line 66).
  LONGTERM-pinned pages are not subject to reclaim (swap, zram), LRU moves, compaction, migration or KSM. They are released only when the guest
  issues the `MEM_RELINQUISH` hypercall (`gzvm_handle_relinquish`, lines 129-138) and when the VM ends. The macOS guest does not issue this hypercall.
- When two vCPUs fault on the same page at the same time, the driver accepts it as `-EEXIST` and moves on (comment at lines 90-115). So the "concurrent fault race"
  hypothesis of 2026-12-06 is handled at the driver level. If the crashes back then became rarer with the prefault, the race was on the hypervisor side (guess).
- Adding memory regions after VM start is not accepted, which matches the README's observation (outside the scope of this document).

### 2.5 vCPUs and scheduling

- vCPU limit: `GZVM_MAX_VCPUS 8` (`gzvm_drv.h` line 66). 8 is the limit itself. Any hypervisor-side limit, or internal resources that depend on the vCPU count, are not
  public.
- vCPU execution is a synchronous HVC. When a host interrupt arrives, the hypervisor exits with `GZVM_EXIT_IRQ`, and the driver loop re-enters right away
  (lines 183-186). GKI is a preemptible kernel, so in between the thread can be preempted and moved to another core. The next `MT_HVC_GZVM_RUN` then calls the same (vm, vcpu) from a different
  physical core. How well the hypervisor handles a vCPU moving between cores (vGIC state, timer, TLB/VMID cleanup) is unknown, because there is
  no source.
  - Note: this project's xnu 0009 (8-bit ASID aliasing + vCPU migration) has already once shown signs that "the TLB is not clean when a vCPU migrates". That was
    fixed on the guest side, but it is also a sign that the hypervisor may not handle migration as carefully as KVM (guess).
- Idle: if `GZVM_CAP_ENABLE_IDLE` is accepted (`gzvm_vm.c` lines 618-628), guest WFI exits as `GZVM_EXIT_IDLE` and the vCPU thread sleeps in the kernel
  (`gzvm_exception.c` lines 67-109). The wake flag `idle_events.virtio_irq += 1` is not atomic and can lose wakeups, but that causes stalls, not
  InternalError.
- IPI: a guest IPI exits as `GZVM_EXIT_IPI` and wakes all vCPU threads of that VM (`gzvm_exception.c` lines 111-114). More vCPUs means more wakeups.

## 3. Hypotheses (ordered by evidence)

Evidence: (a) it dies even after the prefault has finished (b) it dies every time when 8 vCPUs share 4 cores; 4 vCPUs are fine (c) 15-30 seconds, unrelated to the boot phase
(d) never once with 1 vCPU (e) the error code is produced by the hypervisor.

### H1. vCPU count > usable host cores → frequent preemption and core migration hit a hypervisor bug (most likely, guess)

- Fits (a)(b)(e). 15-30 seconds overlaps the part of boot where the guest keeps all vCPUs busy (the daemons after launchd), so a probabilistic bug is likely to
  fire within it. The 2026-12-06 result "dies even with 4 vCPUs pinned to the 4 A720 cores" was from before the prefault, so it was mixed with the concurrent fault problem.
- Weakness: there was also the 2026-12-06 match_host crash (one vCPU pinned per core on 8 cores), but that was also before the prefault. Whether the screen was on at the time was not recorded.

### H2. Host power policy with the screen off (core pause/hotplug, cluster power-off) and the hypervisor's vCPU state (guess)

- MediaTek devices pause cores or power off clusters when the screen goes off. If the hypervisor mishandles the moment a core that still holds vCPU state
  powers off, the symptom is the same. This is a variant of H1, and screen on/off separates the two.

### H3. A remaining memory event: a region the prefault did not cover, or the hypervisor's own memory (unlikely)

- The prefault covers only RAM (6 GiB from 0x80000000). If there are other memslots (firmware region etc.), those still demand-fault. But a driver-side
  fault failure gives a different log shape (2.2), so what remains is the hypervisor's internal memory pool for stage 2 tables and vCPU structures running short.
  Such allocations usually finish during the prefault, so there is little reason for a crash 20 seconds later.
- Host swap (1.5 GB of zram in use), LRU, compaction, KSM and disabled THP cannot affect pinned guest pages, so they are effectively ruled out (2.4).

### H4. The hypervisor fails to handle something the guest does only when it has many vCPUs (unlikely)

- Examples: PSCI CPU_SUSPEND/CPU_OFF, broadcast IPIs with IRM=1 (all except self) in `ICC_SGI1R_EL1`, accesses to the 5th and later redistributors. The irregular timing
  and the lack of a link to the boot phase fit this hypothesis less well. Still, 4 and 8 vCPUs differ in the guest's cluster layout (`EEEEPPPP`) and power management,
  so an action that puts cores to sleep at some point could come into play.

### H5. A limit on the vCPU count in the hypervisor (unlikely)

- The driver limit is exactly 8. If 8 vCPUs with the screen on stay up for a long time, this hypothesis drops out.

## 4. Tests to separate the hypotheses (without root)

Every test records "after how many seconds it died, and how many times out of how many runs" in the same table. At least 3 runs per condition; staying up more than 5 minutes counts as success.

- T0 (first, common to all tests): `adb bugreport` right after the crash. dumpstate collects the kernel log with root, so search it for `gzvm`, `geniezone`, `GZ`,
  `vcpu unknown exit`, `failed to allocate page`, `Failed to`. If the hypervisor left anything in the kernel log or in a separate log, that can stand in for
  the suberror. Also note, from logcat, the vCPU number and the time of the first `unexpected vcpu exit`.
- T1 (separates H1 and H2, most important): boot 8 vCPUs with the screen on and the app in the foreground (charger connected, screen kept on). Meanwhile, use
  `adb shell cat /dev/cpuset/top-app/cpus /dev/cpuset/foreground/cpus /dev/cpuset/moderate/cpus` and
  `adb shell ps -T -o tid,psr,pcy,comm -p <crosvm pid>` to check which cpuset/core the vCPU threads are in.
  If it stays up, it is H1 or H2. Also check whether it dies under the same conditions when only the screen is turned off.
- T2 (reproduces H1 directly): make 4 vCPUs overlap on purpose. Use the app's affinity setting to put 4 vCPUs on `taskset 3` (2 cores). If it dies even with the screen on,
  oversubscription is the cause. Conversely, run 8 vCPUs with the screen on + affinity `ff` to see the condition without overlap.
- T3 (H1, degree of overlap): run 5, 6 and 7 vCPUs with the screen off (4 cores). If it starts dying at 5, "more vCPUs than cores" is the threshold.
- T4 (H1, migration vs. preemption): pin each vCPU thread to one core. crosvm runs with the same uid as the app (virtmgr is forked from the app), so the app
  can apply `/system/bin/taskset -p <mask> <tid>` to each `crosvm_vcpuN` thread (the same method as the current `VmRunner.setAffinity`). If 8 vCPUs pinned two per core on 4 cores
  (no migration, with preemption) stay up, "core migration" is the trigger; if it still dies, preemption itself is the trigger.
- T5 (H1, host load): with 4 vCPUs and the screen on, run 8 busy loops from `adb shell` (`for i in 1 2 3 4 5 6 7 8; do (while :; do :; done) & done`) so that
  the host preempts the vCPUs. If this kills 4 vCPUs, H1 is confirmed. Always stop the loops after the test.
- T6 (record preemption and migration): use `adb shell perfetto` to record `sched/sched_switch`, `sched/sched_migrate_task`, `power/cpu_idle` and `power/cpu_frequency`
  up to the crash (these events also work on user builds). Also try adding the `geniezone/mtk_vcpu_exit` event (the tracepoint at driver line 153). It may be refused on a user
  build, but if it works, the order of the last exits can be seen directly. Check which cores the vCPU threads moved between just before the crash, and whether a core
  was off. For hotplug, printing `adb shell cat /sys/devices/system/cpu/online` every second is also enough.
- T7 (whether the guest rests): while the guest is idle, check the vCPU threads' CPU usage with `adb shell top -H -p <crosvm pid>`. If each vCPU is close to
  100% even while idle, either idle (`GZVM_EXIT_IDLE`) is not working or the guest is busy-spinning, and the cost of overlap grows.
- T8 (H4): from a guest root shell, print `sysctl hw.activecpu` and `sysctl kern.sched_recommended_cores` until just before the crash, and make the guest kernel log PSCI
  calls (CPU_ON/OFF/SUSPEND) (this needs guest kernel work). If a specific PSCI call or core sleep repeats just before the crash, it is H4.
  Also check whether an 8 vCPU VM in which a boot argument such as `cpus=4` makes the guest use only 4 (the other 4 never start) stays up. If it does, the problem is
  "the number of vCPUs actually running", not "the number of vCPUs created", so H5 drops out.
- T9 (H3): run 8 vCPUs with 2 GiB instead of 6 GiB. If it dies at a similar time regardless of memory size, H3 gets weaker (today 4 GiB also died at 17 seconds).

## 5. Fixes (ranked)

1. **vCPU count ≤ cores usable at the time** (app; cost: performance). 4 vCPUs if the VM starts with the screen off or the screen may go off. The macOS guest cannot add or
   remove vCPUs while running, so this must be decided at boot. A realistic choice is an app default of 4, with 8 selectable only in a "charging + screen kept on" mode.
   If T1 and T3 support H1, this is the root workaround.
2. **Keep the top-app cpuset with 8 vCPUs** (app; cost: screen on, battery). `FLAG_KEEP_SCREEN_ON` and keeping the app in the foreground. Use it after confirming in T1 with `/dev/cpuset/*/cpus`
   that Samsung's cpuset policy gives 8 cores with the screen on and the app in the foreground. Preemption by other apps' threads remains.
3. **Pin vCPU threads 1:1** (app; cost: low, less scheduler flexibility). Right after VM start, `taskset -p` each `crosvm_vcpuN` thread to a different core.
   If migration is the trigger (T4), the effect is large. When the cpuset shrinks to 4 cores, the pin mask is intersected with the cpuset and breaks down, so use it together with 2.
4. **`boostUclamp = true`** (app `raw.boostUclamp`, crosvm `--boost-uclamp`; virtmgr `crosvm.rs` lines 1393-1395; cost: power). vCPU threads may stay on the big
   cores and migrate less (the effect is a guess). It is a one-line setting, so it is easy to test.
5. **Make vCPU threads actually sleep when the guest is idle** (guest; cost: guest work). If T7 shows vCPU threads busy even while idle, check whether the guest idle path
   exits through WFI (hypervisor idle exit) and whether spin waits (WFE loops) are long. When idle vCPUs release host cores, the cost of overlap goes down.
6. **Reduce guest-side IPIs and core sleeps** (guest; cost: high; only if H4). If T8 shows a specific PSCI call or broadcast IPI, a boot argument or
   kernel patch that turns it off.
7. Expected to have no effect: `hugePages` (already no effect; `shmem_enabled=never`, so no THP either), memory locking (mlock; guest RAM is already LONGTERM
   pinned), less memory (4 GiB also dies), turning off the balloon (the app does not enable `balloon`, so it is already `--no-balloon`; virtmgr `crosvm.rs` lines 1078-1082).
   `matchHost` becomes `--host-cpu-topology` (one core pinned per vCPU) only on a `virt_cpufreq` build and only when virtmgr's own `Cpus_allowed_list` contains all cores
   (lines 1178-1192, `check_if_all_cpus_allowed` line 855). With the screen off and a 4-core cpuset it cannot take that path and becomes `--cpus <core count>`.
   It only matters with the screen on.
8. Vendor report: crosvm discards `suberror`/`data[]`, so sending the reproduction steps (T2 or T5) and a bugreport to Samsung/MediaTek is the only path to a
   root fix. The hypervisor and the system crosvm cannot be changed without root.

## 6. Remaining unknowns

- The GenieZone hypervisor has no source, so the exact condition for InternalError (suberror) is unknown. If the T0 bugreport has no hypervisor log, the hypotheses
  above can only be separated by test results.
- Whether Samsung's kernel changed ACK's GenieZone driver is not confirmed.
- There is no record of whether the 2026-12-06 crashes happened with the screen on, so the data from then cannot separate H1 from H2.
