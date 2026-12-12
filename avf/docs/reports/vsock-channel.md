<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# vsock channel: guest AF_VSOCK ↔ app connectVsock, and benchmarks (2026-12-06)

> This is a cleaned copy of the project's working notes.

To measure the numbers the GPU path needs (the app acting as a Metal renderer on top of Mali Vulkan), we built a virtio-vsock
channel between the macOS guest and the Android app. This document covers building, deploying and measuring it.
Goal: bulk ≥300 MiB/s in both directions, round trip well under 1 ms.

**The first device measurement (2026-12-06) and the fixes after it are in [section 7](#7-first-device-measurement-and-the-cause-of-the-b-stall-2026-12-06).** app→guest stopped at exactly
256 KiB. The cause was the host kernel's credit cap combined with XNU's credit update rule; AVFVsock works around it.

## 1. What was built

**Decision: use XNU's own AF_VSOCK instead of an IOUserClient.** Findings of the investigation (under 1 hour):
- XNU 12377 always includes `bsd/kern/vsock_domain.c`. It implements the whole stream protocol: connection state, REQUEST/RESPONSE/RST/SHUTDOWN, buf_alloc/fwd_cnt credit
  accounting, and CREDIT_REQUEST/UPDATE.
- The domain calls one transport per protocol through `bsd/sys/vsock_transport.h`. The registration functions (`vsock_add_transport`,
  `vsock_put_message`, `vsock_reset_transport`, `vsock_remove_transport`) are in BSDKernel.exports (`com.apple.kpi.bsd`).
- On a Virtualization.framework Mac, `AppleVirtIOSocket` in AppleVirtIO.kext is this transport. But it attaches to the AppleVirtIOTransport on an
  IOPCIDevice. This VM has no IOPCIDevice nub (the CAM bus has no IOPCIFamily bridge and no MSI), so
  `AppleVirtIOSocket` does not start. Our driver registers in its place.
- So the guest-side API is the plain `socket(AF_VSOCK, SOCK_STREAM, 0)`/bind/listen/accept/read/write. The standard protocol (0)
  needs no entitlement (only the private protocol needs `com.apple.private.vsock`). Later, WindowServer's Metal plugin can use the same socket
  (the sandbox still needs checking).
- An IOUserClient or a shared ring stays as the fallback, for when the numbers show the socket path to be the limit (section 5).

| File | Contents |
|---|---|
| `avf/kext/AVFVsock/AVFVsock.cpp` (new file) | The virtio-vsock (1AF4:1053) driver, and the transport for AF_VSOCK protocol 0. |
| `avf/kext/AVFVsock.json` (new file) | The native kext spec. It matches `pci-host-cam-generic` with IOProbeScore 900 and IOMatchCategory `AVFVsock`, and links against kpi.bsd/iokit/libkern/mach/private/unsupported. |
| `avf/k27/product-avf.json` (changed) | Adds `overlay/kext/AVFVsock.json` to `env.NATIVE` and `build-native-kext.py AVFVsock …` to the kexts command (same form as AVFInput). |
| `avf/k27/build.sh` (comments only) | Adds AVFVsock to the description of the kexts phase. The existing loop already copies `avf/kext/*` into the overlay. |
| `avf/tools/vsockbench/vsockbench.c` (new file) | Guest CLI. Tests a to e are driven from this side. Built with `-DVSOCKBENCH_TCP`, it becomes a loopback TCP server for off-device tests. |
| `avf/tools/vsockbench/build.sh` (new file) | WSL build script, done the same way as `avf/metal/build.sh` (arm64e clang + `scripts/apple-ld.py`, linker-signed). |
| `avf/tools/vsockbench/stage-vsockbench.py` (new file) | Copies the binary to `/usr/local/bin/vsockbench` on the Data volume of `macos.img`. It mounts the same way as `stage-avf-disk.py`. |
| `avf/app/src/dev/darwindroid/app/VsockBenchPeer.java` (new file) | The app side of the protocol (uses only java.nio, so it also runs on a desktop JVM). |
| `avf/app/src/dev/darwindroid/app/VsockBench.java` (new file) | Handles the intent extra `vsockbench=PORT`. It retries connectVsock, runs the threads and writes the log. |
| `VmRunner.java` (changed) | One method, `connectVsock(int port)` (calls `vm.connectVsock` only while the VM is running). |
| `MainActivity.java` (changed) | Calls `startVsockBench(intent)` from onCreate (after startVm) and from onNewIntent. The display and input code is untouched. |

### How AVFVsock works
- **Discovery and init.** It opens device 19 (vsock) on CAM bus 0 through the same `AVFVirtioPci.h` transport as the other AVF drivers.
  It negotiates only VERSION_1 and reads the 64-bit guest CID from config with a generation check.
  - rx(0)/tx(1) are enabled with `enableQueue`. event(2) is written directly into the common cfg, because `avf_pci::Transport` handles at most 2 queues.
  - crosvm activates vhost-vsock only when all three queues are enabled.
  - After DRIVER_OK it checks that status is 15.
- **Waiting for IOBSD.** Registration must come after `domaininit` finishes, so a polling thread waits for the `IOBSD` resource, then brings up the device and
  calls `vsock_add_transport`. Once registered, the driver is never released (it keeps its retain), because the domain holds the transport pointer.
- **rx.** By default 64 buffers (44 B header + 64 KiB, vhost-vsock's largest packet) are always posted, each as one descriptor.
  - A completed buffer is copied into an mbuf chain and reposted at once. Up to 32 are handled per pass.
  - The batch is handed over with `vsock_put_message` outside the driver lock.
  - Unsupported types (SEQPACKET and others) get an RST.
- **tx.** 32 slots by default; a descriptor holds up to 64 KiB. Payloads larger than 64 KiB are split.
  - The domain calls `put_message` while holding a mutex shared by all vsock sockets. So `put_message` never waits for the device.
  - When all slots are full, the rest goes into a backlog (up to 128 entries, order kept), which the next call or the polling thread drains.
  - If that is full too, it returns ENOBUFS.
  - Lock order is dom_mtx → txLock; pollLock is a leaf.
- **Notifications.**
  - All queues set `VRING_AVAIL_F_NO_INTERRUPT`.
  - It kicks only when used->flags lacks `VRING_USED_F_NO_NOTIFY` (`dmb osh` between storing avail idx and reading flags).
  - Reading the ISR is an MMIO exit that goes all the way to crosvm, so it happens only about once a second.
- **Polling.**
  - A kernel thread spins for `avf-vsock-spin-us` (default 2000) after the last activity.
  - After that it sleeps, starting at 50 µs and doubling up to `avf-vsock-idle-ms` (default 2 ms).
  - A send wakes the thread and reopens the spin window. So the answer to a message the guest sent is seen at once.
- **Boot arguments.**
  - `avf-vsock=0`: turns the driver off.
  - `avf-vsock-rx=N`, `avf-vsock-tx=N`: buffer counts (8..128).
  - `avf-vsock-spin-us=N`: spin time. 0 means no spin; use it with 1 vCPU.
  - `avf-vsock-idle-ms=N`: longest sleep (1..20).
  - `avf-vsock-debug=N`: logs the first N packets in each direction (default 16).
- **ioreg properties.** `AVF PCI Slot`, `GuestCID`, `SpinMicroseconds`, `IdleMaxMicroseconds`, and `Statistics`
  (RxPackets/RxBytes/TxPackets/TxBytes/TxKicks/RxKicks/Dropped/Backlogged/BacklogPeak/Sockets, updated only when a value changes).
- **Memory.** About 6.4 MiB of wired memory (rx 64 × 68 KiB + tx 32 × 68 KiB + 3 queues).

### INTx path (not built)
Like the other drivers, it only polls. AVF has no MSI; each slot's INTx is a level SPI, and this kernel has no handler for it.
Switching to INTx would need the following.
- Add this slot's interrupt specifier to ADT `/arm-io/pcie`.
- Put an `IOInterruptEventSource` on top of it. Its filter reads the ISR to lower the level (one crosvm userspace exit per interrupt).
- Clear `NO_INTERRUPT` on the rx queue only.

crosvm's INTx is a userspace path through a resample eventfd, so latency while spinning would likely be worse than with polling.
In exchange it uses no CPU when idle, and the first-packet latency (up to idle-ms) goes down. This is a decision for after the numbers are in.

## 2. Build

1. **WSL, kext and KC.** `avf/k27/build.sh kexts` → `avf/k27/build.sh kc`.
   - The kexts phase copies `avf/kext/AVFVsock.json` and `avf/kext/AVFVsock/` into the overlay and builds them with `build-native-kext.py AVFVsock`.
   - Checked only as far as compiling the object with `-Wall -Wextra -Werror` against the Mac SDK's Kernel.framework headers. Not yet built with the WSL recipe (kernel headers `-I out/x12377/xnu-m/osfmk`).
   - All unresolved symbols are exported KPIs (IOLock*, IOLockSleepDeadline/Wakeup, kernel_thread_start, mbuf_*, vsock_add_transport/put_message/reset_transport and others).
2. **WSL, guest binary.** `avf/tools/vsockbench/build.sh` → `$WS/out/avf-vsockbench/vsockbench/vsockbench`.
   - The Metal bundle is built as usual with `avf/metal/build.sh`.
3. **WSL, boot image.** Add one more `--gpu-bundle` argument to the usual `make-avf-boot.py` command.
   ```sh
   python3 avf/k27/make-avf-boot.py … --gpu-bundle $WS/out/avf-metal/AVFSoftMetal.bundle --gpu-bundle $WS/out/avf-vsockbench/vsockbench
   ```
   - `--gpu-bundle` adds the CDHash of every signed Mach-O in the directory as an owner trust module. Despite the name, it does not have to be a bundle.
   - A non-Apple arm64e executable runs only as a platform binary, so it must be in the trust cache.
   - Rebuilding vsockbench changes its CDHash, so boot.img must be rebuilt too.
4. **WSL, disk (VM stopped).**
   ```sh
   python3 avf/tools/vsockbench/stage-vsockbench.py $WS/out/avf-vsockbench/vsockbench/vsockbench <…>/macos.img
   ```
   - It goes to `usr/local/bin/vsockbench` (root, 755) on the Data volume. `/usr/local` is a firmlink to the Data volume and comes first in the console shell's PATH.
   - It can ride along with the usual diff/patch deployment (`run.sh patch`).
5. **Mac, app.** `avf/app/build.sh` → install → force-stop.
   - The app change is only two new classes and small additions to `MainActivity`/`VmRunner`. Without the extra it does nothing.
   - The local build passed (with AVF_WORK set to a temporary folder, so `avf/out/darwindroid.apk` was not overwritten).

## 3. Measurement procedure

Order does not matter. The app retries the connection every 2 seconds and waits up to 20 minutes.

```sh
# From the start: turn on the app side together with VM start (add to the usual extras)
adb shell "am start -n dev.darwindroid.app/.MainActivity … --es vsockbench 5000"
# After the VM is up: send the command to the console shell and turn on the app side (onNewIntent handles both)
adb shell "am start -n dev.darwindroid.app/.MainActivity --es console 'vsockbench -p 5000\\r' --es vsockbench 5000"
```

vsockbench options:
- `-m MiB`: bulk size (default 256).
- `-n N`: number of round trips (default 10000). `-w N` is the warmup (default 100).
- `-t abcde`: selects the tests to run.
  - a: guest→app bulk
  - b: app→guest bulk
  - c: 64 B round trip (timed by the guest)
  - d: 4 KiB round trip
  - e: 64 B round trip (timed by the app)
- `-c KiB`: guest write size (default 1024). `-C KiB` is the app write size (default 256, a multiple of 4 KiB).
- `-r KiB`: guest SO_RCVBUF (default 4096; 0 means the default 512 KiB). This is the credit window for the app→guest direction (the guest buf_alloc).
- `-l`: accept the next connection again after finishing (for repeated runs).
  - The app does not reconnect after one run, so send `--es vsockbench 5000` again for the next run.

Where to read the results:
- Guest console (stdout).
- App: logcat tag `DarwinDroid`, lines starting with `vsockbench:`. Guest results carry a `guest` prefix, as in `vsockbench: guest [a] …`.
- App file `files/vsockbench.txt` (appended): `adb shell "run-as dev.darwindroid.app cat files/vsockbench.txt"`.
- The app's status line also shows the last line.

## 4. What to look for

1. **Boot log (console/dmesg).**
   - `AVFVsock: PCI slot N: guest CID C, queues 128/128/4 (device …), 64 receive buffers and 32 transmit slots of …`
   - `AVFVsock: AF_VSOCK transport registered (cid C)`

   If one of the following messages appears, that is where the problem is.
   - `no usable virtio-vsock function`
   - `feature negotiation failed`
   - `device status … after DRIVER_OK`
   - `vsock_add_transport failed: 17 (another AF_VSOCK transport is registered)`
2. **Packet log right after connecting (first 16).**
   - The normal order is `AVFVsock: rx REQUEST 2:P -> C:5000 …`, then `AVFVsock: tx RESPONSE C:5000 -> 2:P … buf_alloc 4194304 …`.
     buf_alloc is the `-r` value. vsockbench sets SO_RCVBUF on the listen socket too, and new connections inherit it.
   - `RW` and `CREDIT_UPDATE` follow. The buf_alloc in the first rx is the host window (Linux default 262144 expected).
3. **vsockbench output.**
   - `vsockbench: listening on vsock port 5000 (guest cid C, timebase n/d) …`
   - `vsockbench: guest cid C port 5000, receive buffer … KiB; host window (its buf_alloc) 256 KiB; app protocol 1`
   - `[a] guest->app 256 MiB: X MiB/s (guest … ms; app Y MiB/s over … ms, … bytes, 0 bad blocks)`. Y, by the app's clock, is the more reliable figure.
   - `[b] app->guest 256 MiB: X MiB/s (guest … ms, … MiB/s from the first byte; app wrote for … ms, 0 bad blocks)`
   - `[c] round trip 64 B x 10000: median … us, p99 … us, mean …, min …, max … (…; app mean … us; 0 mismatches)`
   - `[d]` has the same format, with 4096 B.
   - `[e] app-timed round trip 64 B x 10000: median … us, p99 … us, mean … us (guest saw … us a round)`. Timed by the Android clock.
     If it differs much from `[c]`, the guest clock (`droidvm-timebase-hz`) is off.
   - Nonzero `bad blocks` or `mismatches` means data corruption. Suspect a ring/descriptor bug.
4. **ioreg.** Look at `Statistics` in `ioreg -l -w0 -c AVFVsock`.
   - If `TxKicks`/`RxKicks` are close to the packet count, NO_NOTIFY is not taking effect, and the cost of kick exits cuts throughput.
   - A large `BacklogPeak` means too few tx slots (raise `avf-vsock-tx`).
   - `Dropped` must be 0.
5. **What failures mean.**
   - `socket(AF_VSOCK): Operation not supported by device` (ENODEV): the transport is not registered.
   - The app repeats only `port 5000 not ready`: the guest is not listening, or the REQUEST does not reach the guest. Check the packet log for an rx REQUEST.
   - The app's `failed: …` / `gave up`: check the packet log, as in section 4 item 2.
   - vsockbench does not run (`Killed: 9` and so on): a trust cache problem (section 2, step 3).

**Off-device check (Mac).** The whole protocol was run with `vsockbench -DVSOCKBENCH_TCP` (loopback TCP) and `VsockBenchPeer` on a desktop JVM
(`-m 512 -n 20000`, a~e).
- Result: 0 bad blocks, 0 mismatches, `vsockbench: done` and a clean exit.
- Numbers (meaningless on loopback): a 7.3 GB/s, 64 B round-trip median 12 µs.
- The local build of the app APK also passed.
- The kernel side (AVFVsock) can only be checked on the device.

## 5. Expectations and limits

**guest→app direction.**
- The window is the host socket's buf_alloc of 256 KiB. The host sends a CREDIT_UPDATE each time it consumes 192 KiB.
- The app cannot change this. SELinux allows only getattr/getopt/read/write on the connectVsock fd, and
  `SO_VM_SOCKETS_BUFFER_SIZE` needs setsockopt.
- At 300 MiB/s, 256 KiB is about 830 µs, and the 64 KiB left after an update is about 200 µs. If the update arrives later than that, the stream stalls.
- While spinning, the update should be seen within tens of µs. If `[a]` is low, this is the first suspect.

**app→guest direction.** (Corrected in section 7: what was first written here was wrong.)
- The window is not the guest buf_alloc (SO_RCVBUF) but min(guest buf_alloc, the host's own buf_alloc of 256 KiB). The host kernel caps the credit
  at its own buf_alloc. So a guest SO_RCVBUF larger than 256 KiB does nothing for this direction.
- 64 rx buffers × 64 KiB = 4 MiB are posted, but at most 256 KiB of them is actually in use ahead of the reader.

**Copies and packets.**
- The guest→app direction copies user→mbuf→DMA slot, and the app→guest direction copies DMA→mbuf→user.
  The two copies on the guest side are a small share of the CPU at 300 MiB/s.
- Packets are 64 KiB, so even at 300 MiB/s there are only about 4800 per second; the packet count is not the bottleneck.

**Kicks, notifications and thread wakeups.**
- A kick is a GZVM ioeventfd (handled in the kernel), so it costs one VM exit, not a crosvm userspace exit.
- While the vhost worker is running, NO_NOTIFY skips the kick.
- The host→guest direction is polled without interrupts, so data is seen at once while spinning, and within 2 ms at most after the thread sleeps.
  The benchmark's 100 warmup rounds put the thread into the spin state.
- One round trip has two thread wakeups on the guest side (polling thread → domain → reading thread, vGIC SGI = exit),
  and on the host side the vhost worker and app thread wakeups.

**Expectations (estimates before measuring).**
- bulk: a few hundred MiB/s in each direction.
- round trip: tens of µs to 200 µs.
- The goal (≥300 MiB/s, ≪1 ms) looks within reach.
- The ceiling is set by the vhost-vsock worker (host kernel, socket buffer copies included), the credit window above, and CPU contention from the guest spin thread.

**If more is needed.**
- Tune `avf-vsock-spin-us`/`idle-ms` (latency against CPU).
- Tune the tx/rx counts.
- `VIRTIO_RING_F_EVENT_IDX` (cuts kicks/notifications further; not negotiated yet).
- Send large data through shared memory instead of vsock: the GPU path's frame/command buffers will have to go this way in the end.
  vsock serves as the control and sync channel; for shared memory, virtio-pmem/file mapping are the candidates.
- If the domain mutex or the socket layer is still the limit, an IOUserClient + shared ring.

## 6. Remaining risks

- **Headers declared by hand.** `vsock_transport.h` is not included; the declarations are written by hand against xnu-12377.121.6 (sizes/offsets
  pinned with static_assert). If the kernel source being built differs, it panics. Comparing once against the `out/x12377` source in WSL is recommended.
- **KC link.** Whether the `vsock_*` symbols resolve from kpi.bsd is first checked by the KC build.
  If they do not, the libraries in `AVFVsock.json` must change to `com.apple.kernel`.
- **Possible panic during boot.** The kext is linked into the KC, so a bad probe panics during boot.
  The `avf-vsock=0` boot argument turns it off. If reset does not respond, it panics on purpose (so as not to free DMA memory the device still holds).
- **Object size.** The native kext glue's IOService limit of 16 KiB is enforced with static_assert (12280 B after the section 7 fix; the backlog pool is allocated with IOMalloc).
- **Spin thread.** A kernel-priority (~81) thread spins for 2 ms after traffic.
  - With few vCPUs, or in contention with the display path, lower `avf-vsock-spin-us` or set it to 0.
  - With no traffic it wakes every 2 ms.
- **Domain mutex.** All vsock sockets share one `dom_mtx`. Concurrent bandwidth over several connections needs its own measurement.
- **Trust cache dependency.** vsockbench depends on the trust cache.
  - If it does not run, an arm64 (not arm64e) ad-hoc build is an alternative (`-target arm64-apple-macos14.0`; apple-ld's arch support needs checking).
- **SELinux.** The code uses only read/write on the sideloaded app's connectVsock fd to fit the SELinux permissions, but this has not been confirmed on the device.
- **WindowServer sandbox.** When the Metal plugin uses it later, check whether the WindowServer sandbox allows AF_VSOCK.
- **Guest clock.** The guest clock can be off (cross-check with `[e]` and the app's DONE time).
- **event queue.** The event queue handles only TRANSPORT_RESET (AVF does not restore snapshots).
  Registration is never undone, so kext unload is not supported.
- **Types other than stream.** Other types (SEQPACKET) are rejected with RST.

## 7. First device measurement and the cause of the b stall (2026-12-06)

Results of the first device measurement (the vsockbench, console and logcat records are not published).
One thing was fixed before measuring. The native kext glue limits the IOService object to 16 KiB, and AVFVsock was 17440 B.
So the backlog pool moved to IOMalloc.

| Test | Result |
|---|---|
| a guest→app 256 MiB | 183.9 MiB/s, 0 bad blocks |
| b app→guest | Stopped after the guest received exactly 256 KiB. The app blocked in write, and got EPIPE when the guest was stopped with Ctrl-C about 8 minutes later |
| c 64 B round trip (guest clock) | median 174.5 µs, p99 496.1 µs, max 4.5 ms |
| d 4 KiB round trip | median 190.2 µs, p99 839.4 µs |
| e 64 B round trip (app clock) | median 179.7 µs, p99 433.5 µs (matches c, so the guest clock is right) |

### Cause: the host's credit cap and XNU's update rule

**Numbers.**
- After the stall, `RxBytes=262208` in Statistics is 64 (HELLO and a's DONE, 32 B each) + 262144.
- The last packet the guest sent before b was the BULK_TO_GUEST control message. Its header had fwd_cnt 64 and buf_alloc 4194304 (`-r` 4 MiB).

**Host (Linux) side.** The amount the host may still send is `min(peer_buf_alloc, buf_alloc) − (tx_cnt − peer_fwd_cnt)`.
- "vsock/virtio: cap TX credit to local buffer size" (Melbin K Mathew, v6 Stefano Garzarella) in the January 2026 net tree added this `min`.
  The patch carries a Fixes tag, so it has likely gone into stable and GKI kernels.
  - [First posting](https://lkml.iu.edu/hypermail/linux/kernel/2512.1/02931.html)
- The host socket's buf_alloc is 256 KiB. So the host stops at tx_cnt = 64 + 262144 = 262208. This matches the measurement exactly.

**Guest (XNU) side.** `vsock_soreceive` sends a CREDIT_UPDATE only when `(fwd_cnt − last_fwd_cnt + 64 KiB) ≥ last_buf_alloc`.
- last_buf_alloc is the last announced `so_rcv.sb_hiwat`, that is, 4 MiB.
- So the guest sends no update before it has read 4 MiB − 64 KiB. The host sends only 256 KiB and waits for an update, so each side waits for the other: a deadlock.

**Effect.**
- Even with the XNU default (512 KiB), 448 KiB must be read first, so it stalls the same way. In other words, a guest socket that only receives could never receive more than 256 KiB.
- Why c/d/e were fine: the guest keeps sending, and every one of its headers carries the new fwd_cnt.
- Setting `-r 256` or lower avoids it, because the update then goes out at 192 KiB. But that cannot be required of every guest program (WindowServer plugin included),
  so it was fixed in the transport.

**Why the other candidates were ruled out.**
- *sb_hiwat at accept time was 256 KiB:* if the guest had really announced 256 KiB, XNU's rule would have sent an update at 192 KiB, and it would not have
  stalled. The stall itself shows "the host's real window of 256 KiB < the window the guest believes it has".
- *The vsockbench b loop:* the guest had read all 256 KiB it received and was waiting in read. It was not waiting for something the app never sent.
- *A failed update put_message or a missed kick:* Dropped 0, Backlogged 0. The condition for XNU to make an update never arose.
- *rx reposting or kicks:* 256 KiB is 4 buffers of 64 KiB, so the 64 rx buffers do not run out.
- The first-round log has no per-packet evidence, because the app's retry REQUEST/RST pairs used up the debug budget of 16.
  In the next measurement, the diagnostics below show it directly.

### Fix (avf/kext/AVFVsock/AVFVsock.cpp)
- **Connection tracking.** A `Flow` table (up to 32 entries) records each connection from REQUEST (in either direction) until RST or the end of send and receive.
  - Host-side buf_alloc and fwd_cnt: taken from rx headers.
  - `received`: running total of RW payload (the host's tx_cnt).
  - Guest-side buf_alloc and fwd_cnt: taken from the tx headers that putMessage receives.
- **`serviceCredit` (polling thread).** The condition is `received − guest fwd_cnt ≥ min(both buf_alloc) / 2` (128 KiB for a 256 KiB window).
  - When it holds, the driver calls `vsock_put_message(CREDIT_REQUEST)` in the host's name. It passes the host's latest buf_alloc/fwd_cnt along, so the host information the domain sees does not change.
  - The domain answers a CREDIT_REQUEST unconditionally with `vsock_pcb_credit_update`. The answer carries the current fwd_cnt.
- **When the answer has nothing new.** If the reading thread has not read yet, the answer is not sent (`redundantUpdate`).
  - The driver asks again after 25 µs, doubling the interval up to `avf-vsock-idle-ms` (2 ms).
  - If the domain returns EINVAL (no socket connected on that port), tracking stops.
- **Locks.** `flowLock` is a leaf. `vsock_put_message` is called without any driver lock held, so the lock order is the same as before
  (socket lock → txLock → flowLock).
- **Cost.** In b, roughly one domain call and one CREDIT_UPDATE packet per 128 KiB. On an older kernel where the host has no cap, updates just go out early, with no harm.
- **Turning it off.** Boot argument `avf-vsock-credit=0` (for an A/B run that shows the stall again).

### Diagnostics added
- **ioreg.** In `ioreg -l -w0 -c AVFVsock`, updated about once a second, only when values change.
  - `RecentRx`, `RecentTx`: the last 16 packets in each direction. Each entry has seconds since boot (to the µs), op, address, len, flags, buf_alloc, fwd_cnt.
  - `Connections`: per connection, received, guest fwd_cnt/buf_alloc, host fwd_cnt/buf_alloc, `outstanding X of WINDOW (peak)`, credit requests, updates.
  - `Statistics` gains `CreditRequests`, `CreditUpdates` (ones that carried a new fwd_cnt), `CreditNothingNew`, and `Connections` (number of tracked connections).
- **Console.** Two lines per connection. The polling thread prints them outside the lock (so that the 16550 console does not block the data path).
  - `AVFVsock: connected 2:P <-> 2073:5000 (host's request): host buf_alloc …, guest buf_alloc …`
  - `AVFVsock: closed … (reason): received N bytes, guest fwd_cnt … buf_alloc …, host buf_alloc …, at most X outstanding, R credit requests and U updates from them`
- **Packet log (`avf-vsock-debug`).** REQUEST/RST get a separate budget of 4 per direction. Packets after the connection is established get the whole default budget of 16.
- **vsockbench.** In [b], if no data arrives for 5 seconds, it prints the following line and keeps waiting.
  `vsockbench: [b] no progress for 5 s at N bytes: guest fwd_cnt … tx_cnt …, receive queue … of … bytes, send queue …; host buf_alloc … fwd_cnt …`
  The values come from `net.vsock.pcblist`. Here guest fwd_cnt is the domain's current value; the guest fwd_cnt in ioreg `Connections` is the last value sent to the host.

### What was checked
- **kext.** Compiles with `-Wall -Wextra -Werror` against the Mac SDK Kernel.framework headers.
  - `sizeof(AVFVsock)` is 12280 B (16 KiB limit, static_assert unchanged).
  - The new external symbols are `absolutetime_to_nanoseconds` (kpi.mach) and `snprintf`/`vsnprintf`/`memcpy` (kpi.libkern), all in libraries that are already linked.
- **vsockbench.** Both the arm64e and the TCP builds pass.
  - Running a to e against the Java peer gave 0 bad blocks, 0 mismatches.
  - A peer made to stall for 6 seconds on purpose made the `no progress` line print (without pcb information, since it is TCP).
- **Device.** Not checked. The kext build with the WSL recipe and the KC link are also still to be done.

### Next measurement
1. Rebuild: kexts → kc → boot.img. vsockbench changed, so its CDHash changed too: add `--gpu-bundle …/vsockbench` again, and rerun `stage-vsockbench.py`.
2. Run with the same commands as in the first round (`vsockbench -p 5000`, app `--es vsockbench 5000`).
3. What to look for:
   - Whether `[b]` runs to the end with 0 bad blocks.
   - Whether `closed … at most X outstanding` on the console is 262144 or less. That confirms the host cap.
   - `R credit requests and U updates`: for 256 MiB, U is expected to be about 2000 (one per 128 KiB).
   - Compare the same b with the first round. Throughput is assumed to be close to a, since the window is the same 256 KiB.
4. A/B (optional): with `avf-vsock-credit=0` in the boot arguments, b should stop at 262144 again. Then the following should show.
   - vsockbench: `no progress … at 262144 bytes: guest fwd_cnt 262208 …, receive queue 0 …; host buf_alloc 262144`
   - ioreg `Connections`: `received 262208, guest fwd_cnt 64 … outstanding 262144 of 262144`

### Notes on a and the round-trip numbers (assumed)
**a, 183.9 MiB/s.** Short of the goal. One 64 KiB packet takes about 340 µs.
- The window in this direction is the host buf_alloc of 256 KiB, and the host sends an update only after reading 192 KiB.
- So the update round trip (about 175 µs over the same path as c; in the guest, polling thread → domain → wakeup of the writing thread) may not be fully hidden in the pipe.
- Comparing the spacing of the host CREDIT_UPDATE times in `RecentRx` with the RW times in `RecentTx` can tell whether the time goes to waiting without credit or to copying.
- The app cannot enlarge the host window (SELinux). The knob left is shortening the update round trip.

**Round trip, about 175 µs.** Each one has at least four wakeups.
- Host side: the vhost worker, the app thread.
- Guest side: polling thread → reading thread. If that vCPU is in WFI, it needs an IPI → GZVM re-entry.
- The max of 4.5 to 10.8 ms looks like the polling thread being asleep (up to 2 ms) or vCPU scheduling.

**To look at next.**
- The difference with a large `avf-vsock-spin-us` (for example 20000).
- The difference when the guest-side read becomes a non-blocking spin, which removes one wakeup.

For the GPU path, keeping vsock for control and sending bulk data through a shared-memory ring looks right.
