<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Benchmarks: the tablet (Android) and the macOS guest (2026-12-11, gp62)

> This document is a copy of the project's working notes, edited for publication.

On a Galaxy Tab S11 (MediaTek MT6991: 4 Cortex-A720 at 2.40 GHz, 3 X4 at 3.30 GHz, 1 X925 at 3.73 GHz, Mali-G925-Immortalis MC12),
results run directly on Android were compared with results from macOS 27.2 in our app's VM.

## Conditions

- Time 23:00 to 23:58 (KST). Run with the charger plugged in; the charge rose from 68% to 100%. The battery temperature was 20.6 to 27.8 °C.
- The screen was on and the app in front. For macOS, the VM process was in the top-app cpuset (0-7, all eight cores).
- macOS: gp62, default profile (4 vCPUs, 6 GiB). In the ADT, CPUs 0 to 1 are E and 2 to 3 are P (`hw.nperflevels` 2). The reason for this split is in
  the README section "utility and background QoS work does not run".
- Android Geekbench was measured while the VM was not running (at 23:10:50 the app's task was closed from the Recents screen, which ended the VM too). Android
  7-Zip was measured while macOS was idle.
- Both sides ran the same Geekbench 7.1.0. It is the free edition, so results are uploaded to the Geekbench Browser automatically.

## Results

| Benchmark | Tablet (Android) | macOS guest | Ratio |
|---|---|---|---|
| Geekbench 7 CPU single-core | 2324 | 1780 | 77% |
| Geekbench 7 CPU multi-core | 8086 (8 cores) | 3405 (4 vCPUs) | 42% |
| Geekbench 7 GPU | 17785 (Vulkan) | Did not finish (below) | — |
| 7-Zip 26.06 `b`, 1 thread (MIPS) | 8007 | 7238 | 90% |
| 7-Zip, 4 threads | 32141 | 23169 (Interactive job) | 72% |
| 7-Zip, 8 threads | 45647 | — | — |

- Single-core is 77 to 90% of native. Most of the multi-core gap is the core count (4 vCPUs against 8 cores). Comparing the same 4 threads,
  7-Zip gives 72%.
- The Geekbench multi/single ratio is 1.9x on macOS and 3.5x on Android. The Interactive 7-Zip run used all 4 vCPUs at 363% CPU
  usage. So 1.9x is taken to be how far Geekbench 7's multi-core method scales on 4 cores (assumed).

## Found while measuring

1. **Programs started from the console run only on the 2 E vCPUs.** The console shell has utility QoS (PRI 20). `sched_amp` puts utility threads on the E cluster,
   so 7-Zip with 4 threads from the console reached 185% usage and 15136 MIPS. Started as a `ProcessType=Interactive` launchd job it reached 363% and
   23169 MIPS. Apps opened from the Dock or Finder are not affected. Benchmarks must be run as Interactive jobs.
2. **Geekbench dies at once without a GPU device.** Even for the CPU benchmark it puts the GPU name into the system information. With a nil device
   it ends with `fmt::format_error: string pointer is null` (both the CLI `geekbench_aarch64` and the app `Geekbench 7`). With both names added to the guest's
   `AVFRemoteMetal.bundle/Contents/Resources/apps.txt`, they got the remote device (Mali-G925) and ran.
   The names were also added to the source `avf/gpu/remote/metal/apps.txt`.
3. **Both macOS GPU (Metal) runs ended with the VM going down midway.**
   - 6 GiB: right after Super Resolution (ML, 18 MB metallib, 1837 functions), at 23:49:45, the app in the foreground died with signal 9. There was no lmkd
     line for it; just before, lmkd had killed everything up to adj 200 (`swap is low`). Taken to be a kernel OOM (assumed). The GPU server keeps a
     tablet-side copy (shadow) of every guest buffer, so the GPU work memory added to the guest's 6 GiB overflowed.
   - 4 GiB (`boot-c4-m4096.img`): 3.5 GB of memory stayed free, and the run got past Background Blur, Super Resolution, Horizon Detection,
     Photo Filter, Feature Matching and others. Then, in the ray tracing workloads (`trace_bvh`, `generate_rays` and others),
     the app died with SIGSEGV at 23:57:34: a null dereference (address 0x18) in thread `m2v-submit`, inside `libGLES_mali.so`, called from
     `metal2vulkan_runtime::submit::submit+3076`. It is inside the Vulkan driver, but the submission we passed is the likely cause.
     Next: reproduce with this workload, and log the submitted handles (descriptors, buffers) to find the null.
   - Also seen: `nmb_compute_pipeline_reflection is not forwarded to the app (a stub)`, 6 times.
4. **A heavy app on the tablet can kill the VM.** During the Android Geekbench GPU run (23:38:41) memory ran short, lmkd killed
   most processes, and the app (FGS, adj 200) died too. Closing DarwinDroid from the Recents screen also ends the VM (23:10:50, `removeTask`).
5. The first boot after a forced stop showed the lock screen (`autoLoginUserScreenLocked`) once. Deleting the key and restarting WindowServer
   led to the desktop. After two later forced stops it went straight to the desktop.
6. The guest CPU information Geekbench sees: "ARM processor", a clock of 2.69 to 3.54 GHz that differs every time, and L1 256 B, L2 768 B: the ADT values differ from the
   real ones. This does not affect the scores. The warning `CPU supports 0x6000000020000000, software requires 0x2000000030000000` appeared
   once.

## Open items

- macOS GPU score: measure again with the 4 GiB profile after the `m2v-submit` crash is fixed.
- Measurements unplugged. Mobile devices are usually benchmarked on battery, because charging adds heat and can cause throttling sooner. All values here
  were taken while charging.
