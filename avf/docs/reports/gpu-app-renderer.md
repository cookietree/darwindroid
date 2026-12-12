<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# The app as the GPU renderer: a remote Metal design for the macOS 27.2 guest (2026-12-06)

This document is a copy of the project's work notes, edited for publication (internal paths, run logs and Apple binary addresses were removed, and the dated work log was shortened).

Method: the first design (the verdict and sections 1 to 7) was written from reading alone. The tablet, adb and WSL were not used. The sources read were this repository's reports and sources, the upstream repositories (macOS-DroidVM
524d27b, its XNU patch tree 283f251), and AdrenoMetal bfb49d4, the upstream boot loader tree f383c9f (shallow clone) and steelbrain/metal2vulkan 555b13d.
Assumptions are marked **(assumed)**.

## Verdict

**It is feasible. There is no platform barrier, and almost all the parts needed are public.**
- The guest-side Metal frontend is MIT: `NativeBridgeMetalFrontend.mm`, 7,966 lines.
- metal2vulkan is pure Rust and needs only Vulkan 1.2. Its license is GPL-2.0-or-later OR LGPL-3.0-or-later, so it can be reused.
- The tablet's Mali-G925 has all the core features.
- Upstream recorded WindowServer's `nmb_*` calls and replayed them on a phone host (m2vsim). Upstream AdrenoMetal also has a prototype that runs Metal
  remotely over virtio-console ("Offline Metal").

**The biggest risk is Mali.** metal2vulkan has never run on ARM's proprietary driver. Its driver fact table has no `ARM_PROPRIETARY` row.
It is unknown whether all QuartzCore shaders translate, compile and draw correctly on Mali, and whether pipeline compile times are bearable.
The second risk is the bandwidth and latency of the polled virtio-vsock.

**The first 2 weeks**
- Week 1: build metal2vulkan and the AdrenoMetal bridge for `aarch64-linux-android`. Run `nmb_selftest` inside the app. This test covers compute,
  render, host import, and pipeline creation for the shader pairs of the guest QuartzCore `default.metallib`. It measures the first risk directly.
- Week 2: write wire protocol v0 and the skeleton of the app-side server. The server is a decoder, bridge calls and Vulkan display on a SurfaceView. Test it with a loopback
  client inside the app. In the same period, compile the guest's remote bridge stub together with the frontend on WSL.

The whole, through glass and blur, is about 15 weeks (4 months). Phase 1 (the app shows a texture drawn by a guest test tool) is targeted for week 5.

---

## 1. Parts and licenses

| Part | Repository, commit | License | Language, build | Size |
|---|---|---|---|---|
| Metal frontend (guest) | The upstream macOS branch is Droid-VM/NativeMetal `macOS` 7e5c521 (2026-11-18). macOS-DroidVM names 6dcd4cb (`configs/sources.lock.json:23`) and wip/hackintosh 935c468. The latest source is AdrenoMetal bfb49d4 (2026-12-02) | MIT (`AdrenoMetal/LICENSE`) | Objective-C++. Upstream builds it on WSL with clang 21 + MacOSX26.1.sdk + Darling ld64 (`macOS-DroidVM/scripts/build-metal-plugin.sh`, the same toolchain as our `avf/metal/build.sh`) | `NativeBridgeMetalFrontend.mm` 7,966 lines, plugin 990 lines |
| bridge (C ABI, host side) | `bridge/` in the same repository | MIT | Rust staticlib + C header (`NativeMetalObjects.h` 550 lines, 230 `nmb_*`). Cargo; the build makes AIR test data with `llvm-as` | Rust 9,913 lines |
| metal2vulkan | steelbrain/metal2vulkan 555b13d (2026-11-10). This is macOS-DroidVM's pin; the patches are `patches/metal2vulkan-macos/0003-0007` and NativeMetal's `bridge/patches`. Upstream moved to the metal2vulkan fork's `development` 87a869f (`scripts/data/gpu-metal-vulkan-inputs.json`, based on steelbrain 0c9db49) | **GPL-2.0-or-later OR LGPL-3.0-or-later** (`Cargo.toml:20`, `LICENSE`) | Rust, Cargo workspace. `rust-toolchain.toml` pins nightly-2026-11-03 | Checkout 1.8 GB (validation data 1.5 GB). Translator 396,000, AIR 90,000, runtime 329,000 lines (tests excluded) |
| Offline Metal prototype | AdrenoMetal's `OfflineMetal*.h`, `OfflineMetalFrontend.mm` (1,001 lines), `NativeOfflineGPU.cpp` (kernel broker, virtio-console), `HostMetalCommandServer.mm` (real Metal on a Mac host, UNIX socket) | MIT | ObjC++, C++ | About 2,200 lines |
| Upstream plugin, display, test tools | macOS-DroidVM `overlay/metal/{NativeAdrenoMetalPlugin,metal-probe,gpu-bench}.mm`, Droid-VM `package/{metalcheck,gfxprobe}` | BSD-2-Clause-Patent | ObjC++ | A few hundred lines each |

**License verdict: nothing blocks it.** Choosing LGPL-3.0 is best.
- metal2vulkan (+ the MIT bridge) stays a separate shared library, `libnmb.so`, inside the APK. Our server, `libddgpu.so`, loads and uses it.
- Obligations arise only when the APK is distributed. Then the modified source and a means to relink must be provided with it.
- In this design **metal2vulkan does not go into the guest.** The guest gets only the MIT frontend and our BSD stub.
  The upstream plugin links metal2vulkan statically (`libnative_metal_bridge.a`).
- macos-pixel8a (GPL-3.0) and HyperWin are used for ideas only; none of their code is used.
- There is in effect no alternative if metal2vulkan becomes unusable. It is the only AIR → SPIR-V translator. The license allows its use, so no alternative is needed.

**NDK build (`aarch64-linux-android`): feasible. A few small patches are needed.**
- The dependencies are light.
  - metal2vulkan: `ash 0.38` (`loaded`: the Vulkan loader is dlopened at run time, no link at build time), `libc`, `sha2`, `serde`/`serde_json`.
  - It uses none of LLVM, SPIRV-Tools or naga. Its own crate, `metal2vulkan-air`, reads AIR bitcode.
  - The Vulkan headers are in ash.
- The bridge uses only `libc`. Its Darwin-only parts already have `cfg(not(target_vendor = "apple"))` alternatives
  (`NativeMetalHostMapping.rs:19,106`, `NativeMetalObjects.rs:926,972`). This means upstream ran m2vsim and host tests on Linux.
- Patches needed (assumed, to be confirmed while compiling)
  1. Add `android` to the runtime's `cfg(target_os = "linux")`. The files are `host_memory.rs`, `host_ram.rs` and `submit_check.rs`; in Rust,
     Android's `target_os` is not `linux`.
  2. Replace the bridge's `sys_dcache_flush` extern (`NativeMetalBridge.rs:80`, a libSystem function) with a stub outside Apple platforms.
  3. Make the Turnip hooks (`nmb_device_set_turnip_*`) do nothing.
  4. The loader name is `libvulkan.so` (passed as the bridge's `loader` argument).
- Toolchain
  - nightly-2026-11-03 + `rustup target add aarch64-linux-android`. It is tier 2, so `-Zbuild-std` is not needed.
  - The linker is the NDK's `aarch64-linux-android3x-clang`. The AIR for test data is made with `llvm-as` 21.
- Build time: long, because of fat LTO (`codegen-units=1`). The first build is expected to take tens of minutes (assumed).

## 2. Where to cut

**The cut is at the `nmb_*` boundary.** The guest frontend stays as it is. In place of `libnative_metal_bridge.a` we link a **remote stub** that implements the same C ABI (`NativeMetalObjects.h`).
The stub serializes calls into records. The app-side server decodes the records and calls the real bridge (`NativeMetalBridge.rs`)
with them.

- **Reasons**
  - The frontend handles all of Metal's ObjC surface. IOSurface import, seed tracking, lifetimes and protocol conformance live there.
  - The frontend already wraps `nmb_*` calls in closures and runs them on an encoding thread (`NativeBridgeMetalFrontend.mm:2646` `gEncodeThread`,
    `:3282-3301` `encodeLater`, a flush every 128). So a place to serialize exists from the start.
  - Upstream recorded and replayed this boundary (`macOS-DroidVM/TODO.md:48`). On a 192-draw frame, bridge work that took 7.36 ms inside the guest WindowServer
    took 1.75 ms on a phone's big core. The number also shows the gain from moving heavy translation and lowering to the tablet's big cores.
- **Rejected alternatives**
  - The Metal API boundary (the Offline Metal approach): the frontend would have to be rewritten. The prototype is synchronous, and one request is at most 4,080 bytes
    (`OfflineMetalFrontend.mm:43-57`).
  - The Vulkan boundary (the Venus or gfxstream approach): several times as many calls, and it assumes host-visible mappings. That does not fit this device, which has no shared memory.
- `tools/m2vsim` is not public. Instead, our stream itself is the trace. If the app saves the stream it receives to a file, it can be
  replayed offline, for debugging and benchmarks.

### Calls at the boundary (230 declared, 216 used by the frontend)

| Group | Calls (prefix `nmb_` omitted) | Reply |
|---|---|---|
| Device, queries | `device_open[_with_worker_start]`, `device_name/vendor_name/max_buffer_length/max_threads_per_threadgroup/family_waivers`, `device_answer_selector`+`device_answer` (selector table, `NativeMetalObjects.h:157-158`), `device_linear_bytes_per_row`, `device_heap_{texture,buffer}_size_and_align`, `runtime_build`, `system_cache_*` | **Once, at connect** (the whole capability table is fetched up front). Sizes and alignments are cached in the guest keyed by descriptor; only keys not seen before get a reply |
| Diagnostics | `device_*_counts/stats/report/metrics`, `phase1_*`, `stage_ring_read`, `purge*`, `*_set_purgeable_state`, turnip hooks and others, 47 in all | The guest answers with 0 or a default. If needed, the app pushes statistics periodically |
| Object creation, release | `buffer_new[_no_copy[_releasing]]`, `heap_new`, `heap_new_{buffer,texture}`, `texture_new[_on_buffer/_on_surface/_linear/_view[_swizzle]]`, `sampler_new`, `depth_stencil_new`, `queue_new`, `event_new`, `fence_new`, `binary_archive_*`, every `*_release` | **None** (guest-chosen handles, below) |
| Libraries, functions, pipelines | `library_new`, `library_function_{count,name}`, `function_new[_specialized…]`, `function_{type,patch_type,constant_*,attribute_*}`, `{render,compute,tile}_pipeline_new*`, `*_pipeline_reflection`, `compute_pipeline_{max_threads,execution_width}` | **Only the first time**. Function lists and metadata, and pipeline errors, reflection and thread counts, are cached on the guest disk keyed by (runtime build ID, library SHA-256, descriptor hash). No reply after that |
| Encoding | `*_encoder_new`, `encoder_set_{buffer,buffer_offset,bytes,texture,sampler}`, `render_set_*`, `render_draw*`, `compute_*`, `blit_*`, `encoder_{use_resource,use_heap,memory_barrier,update_fence,wait_fence,end,discard}` (55) | None |
| Submission | `command_buffer_new`, `command_buffer_{commit,enqueue,signal_event,wait_event}`, `on_completed/on_scheduled` | None. Completion and scheduling are **asynchronous events** (app → guest) |
| Synchronous queries, readback | `command_buffer_{wait,wait_scheduled,status,error,gpu_time}`, `shared_event_{value,wait,notify}`, `texture_get_bytes`, `command_buffer_uses_{buffer,texture}` (`:352-355`) | wait/status/value wait in the guest for values received as events (no round trip). For `uses_*` the guest records the resources a CB references itself and answers from that. **Only `texture_get_bytes` is a real round trip** (data reply) |
| Memory, IOSurface | `buffer_contents`, `buffer_gpu_address` (`:176-179`), `buffer_hold/unhold`, `texture_replace`, `buffer_set_surface_seed_source`, `texture_set_surface_seed`, `*_make_aliasable` | `contents` is a pointer to the guest copy. `gpu_address` is an address the guest chose (below). `replace` is an upload record. Seeds decide uploads (section 3) |

### Guest-chosen handles

- For each create call the guest stub picks a per-session 32-bit ID itself, sends it in the record and returns at once. 0 is null.
- The app executes in stream order, so when a later record uses that ID the object already exists. There is no round trip.
- If creation fails in the app, the app marks the ID "failed" and sends `OBJECT_FAILED(id, reason)`. CBs that used the ID complete with an error.
  Metal must report a creation failure at once as nil, but the set of QuartzCore shaders WindowServer uses is fixed. So checking synchronously the first time
  and caching the result is enough.
- **The guest picks GPU addresses too.** metal2vulkan does not expose Vulkan device addresses. Instead it translates its own Metal address space `[2^32, 2^47)`
  through a "resident table". It already has `AddressPlacement::At`, which places a buffer at an address the caller chose (`metal2vulkan-runtime/src/address.rs:1-40,115-127`).
  If the guest stub hands out addresses by the same rules (16 KiB pages, 32 KiB granule) and the bridge gets one more extension such as `nmb_buffer_new_at`,
  `gpuAddress` needs no round trip either.

### Where shaders are translated, and caches

- **Translation happens in the app.** `library_new` receives the metallib bytes; at pipeline creation metal2vulkan translates AIR → SPIR-V and then
  calls `vkCreate*Pipelines`.
- The guest identifies libraries by SHA-256. At connect the app sends the list of library hashes it has, and the guest sends the bytes of only the missing ones.
- **The app can cache.**
  - The bridge's translation cache directory (`nmb_device_open(loader, cache)`, keyed by the runtime build ID `NMB_RUNTIME_ID`) and the driver pipeline cache
    go in the app's `files/`. Both survive VM reboots and app restarts.
  - Per upstream's notes (`TODO.md` "着色器缓存"), pipeline compiles on the first run took 37 s in all, the longest 19.8 s, and a change of runtime ID invalidated
    the whole cache. So the runtime ID is pinned, and at app start the previous run's pipeline list is compiled ahead of time.

### Wire format summary (v0)

- **Guest → app (a single ordered stream)**
  - The record header is `u16 op, u16 flags(bit0 LZ4, bit1 reply wanted), u32 bytes`, aligned to 8 bytes. Encoding records carry the encoder ID.
  - The frontend writes into a per-process ring (1-4 MiB) that the kernel maps for it. It flushes on commit, on synchronous calls, on PRESENT and when the ring is half full.
  - The kernel passes the ring pages unchanged as virtqueue descriptors. There is no byte copy inside the guest.
- **App → guest**
  - `REPLY(seq, status, data)`, `CB_SCHEDULED`, `CB_COMPLETED(cb, status, gpu_start, gpu_end)`, `EVENT_SIGNALED(event, value)`,
    `BUFFER_WRITEBACK(buffer, ranges)` (before the matching `CB_COMPLETED`), `OBJECT_FAILED`, `PRESENTED(frame, time)`.
- **Sessions**
  - The kernel broker keeps a session per process (user client) and splits traffic by the session number in the header. This is the structure of Offline Metal's `NativeOfflineGPU.cpp`.
  - The kernel picks the session, not the request bytes (`OfflineMetalSessionWire.h`).
  - Phases 1 to 3 have only WindowServer.

## 3. Resources without shared memory

Rule: **guest RAM contents go into the stream only when they change, only as much as changed, and before the commands that read them.** The app applies them in the order received.
Upstream imports IOSurface pages into the GPU without a copy through `VkImportMemoryHostPointerInfoEXT` (AdrenoMetal README "Read-only host-memory buffer
imports", frontend `:1466-1481`). We copy, as follows.

**MTLBuffer**
- Private storage has no guest memory. It exists only in the app, which also saves guest RAM.
- Shared/managed storage
  - The guest stub makes a copy (malloc) and returns its pointer as `contents`.
  - The frontend's `didModifyRange` does nothing (`:1325`). So the stub finds changed ranges by itself.
  - At CB commit, each shared buffer the CB uses is compared with the state last sent. Buffers of 4 KiB or less are sent whole; for larger buffers, 256-byte
    block hashes find the changed ranges, and only those are sent as `BUFFER_WRITE`.
  - CA's vertex and uniform rings are a few hundred KiB, so the compare costs about 0.1 ms per frame (assumed).
  - Metadata goes straight into the record, as with `setBytes`.
- Texture `replaceRegion` is a `TEXTURE_REPLACE` record. BC1-5 are decoded to RGBA8 on the CPU before upload. This is the same approach as the frontend's CPU decoding
  of PVRTC (`:1700-1730`).

**IOSurface (the core)**
- **When**
  - The frontend reads `IOSurfaceGetSeed` each time it binds an IOSurface texture to an encoder (`syncSurfaceSeed` `:3306-3317`, `setTexture` `:3595-3615`).
    The kernel raises the seed each time another process releases a write lock.
  - If it differs from the seed last sent and the last write was not the GPU's (the CPU caused the seed change), an upload is made right there. The upload goes ahead of
    that encoder's records.
  - Surfaces used only as render targets ignore the seed. Framebuffers and intermediate GPU results are such surfaces.
- **How much**
  - Locking the surface with `kIOSurfaceLockReadOnly` does not raise the seed. After locking, a 64-bit hash (xxh3 or similar) is computed for each 64x8-pixel (2 KiB) tile
    and compared with the previous hash table.
  - Only changed tiles are sent, as `SURFACE_WRITE(surface, tile list, data)`, optionally compressed with LZ4. UI screens shrink 3 to 10 times (assumed).
  - The hash table is about 16 KiB for one 1280x800 surface, so the guest need not keep a copy of the surface. Hashing costs around 0.5 ms per 4 MB (assumed).
  - The key, as in the frontend, is (IOSurface ID, address, size) (`:1466-1470`). This guards against reused IDs.
  - On first use, `SURFACE_NEW(w, h, format, rowBytes, planes, allocSize, usage)` is sent.
- **Representation in the app**
  - A surface the CPU writes is made with `nmb_buffer_new_no_copy` on the app's mirror memory (anonymous memory). Mali has no `VK_EXT_external_memory_host`,
    so the runtime handles it as a **copied host buffer**. At commit it puts the bytes the CPU changed into the device copy, and at completion it copies the bytes the GPU changed
    back (`metal2vulkan-runtime/src/copied.rs:1-40`).
  - The runtime already has a `DirtyPages` extension for VMMs (`dirty_pages.rs:1-30`, `HostMemory::with_dirty_pages` `host_memory.rs:408`).
    If the server reports the pages it wrote for `SURFACE_WRITE` through this log, the runtime copies only the changed pages. There is no compare cost either.
  - Surfaces declared for render-target use (framebuffers and the like) are kept as optimal-tiling images. They are moved to a buffer only for readback.
- **Order relative to commands**
  - The upload record comes before the encoder that reads it, so stream order is the semantics.
  - An earlier CB may still be reading the old contents on the GPU. So what was written to the mirror must reach the device copy only through the next commit's copy-in
    (a copy on the GPU timeline).
  - If the runtime's copy-in is a path where the CPU writes device memory directly, the server defers applying the mirror until the in-flight CBs that use the surface finish.
    To be checked in the code in phase 1 (assumed).

**Readback (when the guest CPU looks at GPU results)**
1. `getBytes` (`texture_get_bytes`): a synchronous round trip. The app replies with the data after finishing the writes that come earlier in the stream.
2. Shared buffers the GPU wrote (blit, compute output): at completion the runtime's merge-back result, that is the changed ranges, is sent first as `BUFFER_WRITEBACK`,
   then `CB_COMPLETED`. When the guest completion handler runs, the copy is already current.
3. Another process reading with the CPU an IOSurface the GPU drew: screenshots, window thumbnails, ScreenCaptureKit. Not supported in phase 2
   (old contents show). When needed, a "readback request + write the guest pages and raise the seed" path is turned on per surface.

### Bytes for a 1280x800 desktop (assumed)

Assumptions: 4 bytes per pixel, 1x resolution. Commands are taken as about 0.5 KB per draw, including state, uniforms and vertices. Upstream's heavy scene was 53 to 56 passes, about 195 draws.

| Scenario | Commands | IOSurface uploads | Total |
|---|---|---|---|
| Idle screen | WindowServer does not draw | 0 (a few KB for the per-minute clock update) | **< 10 KB/s** |
| TextEdit typing (10 characters per second, blinking cursor) | About 12 frames per second × 30 draws ≈ 0.2 MB/s | One line per key (about 700x18 px) → about 45 64x8 tiles ≈ 90 KB, about 0.9 MB per second (about 0.2 MB with LZ4) | **About 1.1 MB/s, about 0.4 MB/s with LZ4** |
| Dragging a 1240x691 Safari window (60 fps) | 60 × 20-60 draws ≈ 0.6-1.8 MB/s | 0 (the window contents do not change; 3.4 MB once when it first appears) | **About 1-2 MB/s** |
| For reference: the first screen right after login | | Wallpaper 4 MB + windows, Dock and so on, 20-40 MB at once | Once |
| For reference: scrolling a large window, 1280x720 30 fps video (YUV) | | 5-40 MB/s | Worst case |

The current tile stream resends the whole area a dragged window passes over. With the remote renderer only the transform matrix changes during a drag, so the traffic is a few tens of times smaller.

### What the vsock transport must provide

| Item | Target |
|---|---|
| Guest → app sustained bandwidth | 50 MB/s or more for interaction; **120 MB/s** for full-screen updates at 30 fps |
| Bursts | 4 MB within 40 ms (new window, login) |
| App → guest | 10 MB/s or more (events, occasional readback) |
| Latency | Small messages, one way: p50 ≤ 1 ms, p99 ≤ 3 ms |
| Receiving completion events | p50 ≤ 1 ms. While GPU work is in flight, an RX poll interval ≤ 0.5 ms, or INTx. AVFInput's current 4 ms polling would slow CA's buffer reuse and swap rate |
| Synchronous round trip | p50 ≤ 2 ms (used only for device open, pipelines not seen before and readback) |
| Write count | 200-500 per second, one per flush (commit or 64 KiB). Records are not sent one by one |
| Guest CPU | 10% of one vCPU or less at 50 MB/s (the pages of a fixed ring are passed directly as descriptors) |
| Ordering and flow control | One ordered stream per session. Guest TX must be able to hold 1-4 MB; when the ring is full the frontend waits |
| Connection direction | On AVF the app connects with `IVirtualMachine.connectVsock(port)`, so the guest kext is the listening side |

## 4. Display

**How SkyLight puts frames on screen (facts)**
- In QuartzCore 27.2, `CA::WindowServer::IOMFBDisplay::fb_swap_set_layer(CA::IOMobileFramebuffer&, unsigned, __IOSurface*, Rect, Rect, …)`
  tail-calls `IOMobileFramebufferSwapSetLayer`.
- `CA::IOMobileFramebuffer::swap_end` calls `IOMobileFramebufferSwapEnd`. A secondary path is `IOMFBDisplay::present_surface`.
- In the kernel, `DroidVMDisplay::program_hardware_gated` receives the swap.
  - Layer 1 is the cursor. The largest layer is taken as the desktop.
  - On the first frame it turns off the boot console.
  - It copies to the GOP framebuffer with the CPU through `requestCopy`, then finishes the swap with `swap_complete_gated`.
  - After that, AVFDisplayLink sends the changed tiles over hvc2.
- `scanOut` is the virtio-gpu zero-copy path. AVF has no such device, so it is not used. The cursor is held by `updateCursor` and `moveCursor`
  as a 64x64 glyph.

**Proposal: put "show surface N" into the command stream**
1. The plugin in WindowServer wraps QuartzCore's `IOMobileFramebufferSwapSetLayer` and `IOMobileFramebufferSwapEnd` GOT slots.
   AVFSoftMetal already uses this technique: the `CARenderOGLRender` GOT hook, `vm_protect(VM_PROT_COPY)`, a check of the 27.2 machine code.
2. SetLayer collects (IOSurface, source and destination rectangles) per layer. SwapEnd puts `PRESENT(frame, layers[])` into the frontend's FIFO.
   - CA calls SwapEnd on the same thread **after** committing the CB that drew the frame. So PRESENT lands after that commit in the stream.
3. Flow control: when more than 2 PRESENTs lack the app's `PRESENTED` acknowledgment, the SwapEnd hook waits. CA then paces itself.
4. `DroidVMDisplay` gets a "remote mode" sysctl. The plugin turns it on once it connects.
   - When on, it skips `requestCopy` and finishes the swap at once (a branch before `requestCopy`). The existing VBL timer does the pacing; in remote mode it is raised to 60 Hz.
   - For the cursor, the glyph and position DroidVMDisplay holds are sent as new records in the AVFDisplayLink stream: `UXC1` position, `UXI1` 64x64 image, `UXG1` remote mode on/off.
     The app draws it over the GPU frame.
5. The app
   - A native renderer makes a Vulkan swapchain (`VK_KHR_android_surface` + `VK_KHR_swapchain`) on the SurfaceView's `ANativeWindow`.
   - When a PRESENT arrives, it waits for the frame's CB to complete and runs `vkCmdBlitImage` from surface N's image to a swapchain image. The blit also does the BGRA → RGBA conversion and
     layer composition; then the cursor is drawn on top and `vkQueuePresentKHR` is called.
   - There is no CPU readback; the GPU copies 4 MB once (under 1 ms, assumed).
   - Scaling is left to HWC with `setFixedSize(1280, 800)`.
   - The runtime can adopt a VkDevice the app made (`Device::from_raw`, `device/adopt.rs`). One accessor that returns a texture's VkImage
     must be added to the bridge and the runtime.
6. A later optimization: allocate framebuffer surfaces as AHardwareBuffers and hand them over unchanged with `ASurfaceTransaction_setBuffer` (zero copies). It needs release-fence handling,
   so it is deferred until after phase 3.

- Alternative: as in upstream's GPU hand-off, the kernel can hand swaps to a user-space thread (`AdrenoMetal/GpuScanoutClient.h`, `NGP_METHOD_WAIT_SWAP`/`COMPLETE_SWAP`).
  This is kept as a fallback in case the hooks break. The kernel would need to get the IOSurface ID (`IOSurface::getID`, assumed).
- A Canvas producer and a Vulkan producer cannot be attached to the same Surface at once. Phase 1 adds a second SurfaceView for the GPU, layered on top. In phase 2
  the tile display also moves to the native renderer (tiles are uploaded into a VkImage).

**Where the old tile stream is still needed**
- The boot console (before WindowServer).
- When there is no app renderer or the connection fails: the plugin falls back to the AVFSoftMetal device, CPU compositing → tiles.
- When WindowServer dies and restarts.
- Cursor and mode records.
- Screenshots inside the guest are not accurate until a readback path exists. Captures on the app side (adb `screencap`) take the SurfaceView as it is.
- In remote mode the GOP does not change, so tile traffic drops to 0 by itself.

## 5. Which processes

**Phase 1 with WindowServer only and everything else as it is now: this works.**
- The per-process decision is made in the `getprogname()` check of `-[AVFSoftMetalDevice initWithAcceleratorPort:]` (`avf/metal/AVFSoftMetal.mm:1187-1195`; the file was changing while this was written, so line numbers are as of the time of this report).
  The new bundle (working name `AVFRemoteMetal`) uses the same place.
  - WindowServer: the remote device. `acceleratorPort` must return the port it received (not 0) for SkyLight to composite with Metal (`WSGetDefaultMetalAccelerator`).
    Today it is 0 (`:89`).
  - Test tools: allowed by name or environment variable.
  - Everything else: nil. They draw with the CPU, as now.
  - If the app does not answer within a few seconds, the current soft device (port 0) is returned and compositing falls back to the CPU. SkyLight waits up to 30 seconds for a device.
- **IOSurfaces going from apps to WindowServer are no problem.**
  - An app process draws its backing store into an IOSurface with the CPU and unlocks it (the seed goes up).
  - When WindowServer's CA render server makes a texture from that surface, the WindowServer process reads the pages and uploads them as in section 3.
  - Nothing changes in the app process.
- **In the other direction (someone else reads with the CPU a surface WindowServer drew with the GPU), old contents show in phase 2.** This is readback item 3 in section 3.
- Points to watch
  - AVFAccelerator refuses user clients (`avf/kext/AVFAccelerator/AVFAccelerator.cpp:47`). If the Metal compositing path opens an IOAccelerator
    user client on that port, it fails. Check with `note()` logs early in phase 2; if needed, accept an empty user client or put a remote-transport user client on this
    service.
  - The WindowServer process must keep `CAEnableIOSurfaceCompression=false` (as in the upstream plugin).
  - The framebuffer format may change from BGRA to RGBA16F. The blit converts, so display is fine.
  - AVFSoftMetal's CPU-path workarounds (option 11, carry, shadows off, the drag fix) are for CompositorSW only. They are turned off on the Metal path. The GPU draws shadows too,
    so they are turned back on. The Metal path finishes backdrop invalidation itself in `___MetalCompositeLayer_block_invoke` (the README's analysis), so the blur assert goes away too.
- Giving the device to other processes (Safari's WebKit GPU process, Metal apps) is phase 4. That needs session multiplexing and sharing app-side surface objects
  between sessions by IOSurface ID.

## 6. Mali fit (from the tablet's `cmd gpu vkjson` output; the raw output is not published)

metal2vulkan's floor is Vulkan 1.2 alone (README:58). Beyond that it checks what each shader needs and, if something is missing, substitutes or issues a typed refusal
(`metal2vulkan/src/device/requirements.rs`, `enables.rs`). The values in the table below come from vkjson's core11/core12 structures. Non-extension copies of the same names
that show 0 are a vkjson artifact.

| Item | Mali | Verdict, handling |
|---|---|---|
| API | 1.3.278, driver r49p1 | Pass |
| descriptor indexing (runtime array, partially bound, variable count, update-after-bind, nonuniform) | All 1, limit 500,000 | Pass |
| buffer device address | 1 (capture replay 1) | Pass |
| push descriptor | `VK_KHR_push_descriptor`, `maxPushDescriptors` 32 | Pass |
| dynamic rendering, synchronization2, timeline semaphore | 1, 1, 1 (+ `dynamic_rendering_local_read`) | Pass |
| scalar/std layout, Vulkan memory model, 8/16-bit storage, int8/16/64, float16 | All 1. float64 0 | Pass. Metal has no double |
| int64 atomics, image int64 atomics | 1 | Pass |
| **robustness2** (robustBufferAccess2, robustImageAccess2, nullDescriptor) | **Absent**. robustBufferAccess 1, image_robustness 1 | The translator's containment puts bounds checks into shaders and fills empty slots with dummy descriptors. Shaders get slightly more instructions (assumed) |
| **BC1-5** | **Absent** (`textureCompressionBC` 0). BC6H and BC7 can be sampled | Decoded to RGBA8 on the CPU at upload. WindowServer and CA hardly use them |
| `VK_EXT_attachment_feedback_loop_layout` | Absent | In-place linear textures that use the same image as attachment and sample in one pass fall back to a shadow copy (a GPU copy). Keeping render-target surfaces as optimal images avoids most of this |
| `VK_EXT_external_memory_host` | Absent | Irrelevant: the app side is a copying design anyway (copied host buffer) |
| B8G8R8A8 UNORM/SRGB | SAMPLED, STORAGE, COLOR, BLEND for both optimal and linear | Pass. gfxstream's B8G8R8A8 failure ([gpu-feasibility.md](gpu-feasibility.md) "Measurements") is taken to be an external-memory problem (assumed) |
| RGBA16F, A2R10G10B10, R8, RG8, A8(KHR), E5B9G9R9, D32, D32S8, 2-plane 420 | Supported | Pass (including YCbCr for wallpaper videos) |
| vertexPipelineStoresAndAtomics | 0 | Refused if a vertex shader writes memory. CA shaders do not (assumed) |
| shaderClipDistance, CullDistance | 0 | `[[clip_distance]]` refused. CA does not use it (assumed) |
| fillModeNonSolid | 0 | No line fill mode (only for debugging anyway) |
| Subgroup size | 16 (Apple: 32) | The translator emulates or refuses simd-group functions (`device/subgroup.rs`). Rare in CA (assumed) |
| Threadgroup memory | 32 KiB | Same as Metal |
| maxBoundDescriptorSets | 7 | Check in phase 0 that the translator's set layout stays within 7 |
| Memory type | 0x7 DEVICE_LOCAL+HOST_VISIBLE+COHERENT (unified memory) | Received data is written straight into device memory |
| **Driver fact table** | No `ARM_PROPRIETARY` row (only RADV, Intel, NVIDIA, lavapipe, MoltenVK, NVK) | **The biggest unknown.** The runtime decides by measurement rather than by driver name, but the Mali shader compiler's bugs and compile times are known only by testing. This is the purpose of phase 0's `nmb_selftest` |

## 7. Plan

| Phase | Content | Duration | Testable milestone | Build and run |
|---|---|---|---|---|
| 0 | Android build of metal2vulkan + bridge (section 1 patches). A JNI test hook in the app (intent extra `gpuselftest=1`) runs `nmb_selftest`. The input is `/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib` from the guest disk | 1 week | `stage 0x650f` in logcat (all stages pass), 0 wrong answers in compute and render, QuartzCore `qc_pairs_ok/failed` and pipeline times | WSL: nightly-2026-11-03 + android target, NDK linker, `llvm-as` 21 → `libnmb.so`. WSL: extract the metallib from the guest image. Mac: add `lib/arm64-v8a/*.so` to `build.sh` (native libraries are not packaged today; `zip -0` + `zipalign -p`). Tablet: run and collect logcat |
| 1 | Minimal end-to-end proof. ① Guest kext `AVFRemoteGPU`: a user client over vsock, per-process rings, event reception ② Remote bridge stub (about 40 of the 230 really implemented, the rest stubs) + frontend → `AVFRemoteMetal.bundle` ③ Test tool `avf-gpu-probe`: clear a 1280x800 IOSurface texture, a triangle with a precompiled metallib, a `getBytes` compare, a debug PRESENT ④ App `libddgpu.so`: vsock connection, decode, bridge execution, Vulkan display on an overlaid SurfaceView | 4 weeks (weeks 2 to 5), assuming the vsock driver arrives in week 2 | The tool's drawing shows on the app screen. Readback matches. Measured empty-CB round trip and 4 MB upload MB/s | WSL k27/Darwin: the kext into the KC (`make-avf-boot.py`), the bundle (CDHash into the trust cache, `--gpu-bundle`), the tool onto the data volume (`stage-avf-disk.py`). WSL NDK/Rust: `libddgpu.so`. Mac: APK. Tablet: run the tool |
| 2 | WindowServer composites with the GPU. All 216 `nmb_*`, capability table fetched up front, pipeline and reflection caches, IOSurface seed and tile-hash uploads (LZ4), writeback, shared events, SwapSetLayer/SwapEnd hooks → PRESENT, DroidVMDisplay remote mode and cursor records, the fallback to AVFSoftMetal, the app's switch between tiles and GPU, and the cursor overlay | 6-7 weeks (weeks 6 to 12) | Login → Finder → TextEdit typing → Safari window drag at 30 fps or more (target 60). WindowServer CPU 50% or less while dragging. Transfer MB/s within the section 3 estimates | WSL: DroidVMDisplay and AVFDisplayLink patches, bundle, KC. NDK: server. Mac: APK. Tablet: run and measure the desktop scenarios |
| 3 | Glass and blur. Turn off the CPU-path workarounds and turn on shadows and backdrops. Verify the glass of the Dock, menus and lock screen on Mali. Pipeline prewarming (binary archive); AHB zero-copy display if needed | 3 weeks (weeks 13 to 15) | Dock glass and menu blur draw correctly. Dragging over glass at 30 fps or more. No compile stutter once the caches are warm | Same as phase 2 |
| 4 (optional) | The device for other processes too (session multiplexing, surface sharing), screenshot readback | Open | WebGL in Safari, running Metal apps | Same |

**Risks by phase**
- Phase 0
  - The Mali driver may refuse the translated SPIR-V or draw it wrongly.
  - Some QuartzCore shaders may be refused for missing features.
  - Pipeline compiles may take tens of seconds.
  - If the results are bad, the whole plan is reconsidered. This phase is the gate.
- Phase 1
  - The vsock driver's schedule and performance (the requirements table in section 3).
  - The frontend assumes iOS and Turnip in many places, so the part to cover with stubs may be larger than expected.
  - Upstream AdrenoMetal and Droid-VM/NativeMetal change fast. Pin one commit (Droid-VM/NativeMetal `macOS` 7e5c521 recommended) and manage changes as patches.
- Phase 2
  - The Metal compositing path may require AVFAccelerator's user client (section 5).
  - Remaining synchronous calls may make frames wait for round trips. Measure and remove them one by one.
  - Where a surface the GPU drew is read with the CPU, old contents show.
  - App GPU memory (hundreds of MB of windows) and Android memory pressure.
- Phase 3
  - Accuracy and cost on Mali of the glass shaders (GlassBackgroundFilter and others).
  - The GPU cost of multi-pass shadow copies (no feedback-loop extension).

**Not done**: virtio-gpu and gfxstream (closed, [gpu-feasibility.md](gpu-feasibility.md) "Final verdict"), metal2vulkan inside the guest, software Vulkan in the guest.

## Appendix: source references

- This repository
  - `avf/metal/AVFSoftMetal.mm:89` (port 0), `:1187-1195` (device for WindowServer only).
  - `program_hardware_gated`, `requestCopy`, `scanOut` and the cursor functions of `DroidVMDisplay` (the upstream macOS-DroidVM driver).
  - QuartzCore 27.2's `IOMFBDisplay::fb_swap_set_layer`, `IOMobileFramebuffer::swap_end` (function names only; addresses are not included).
  - `avf/kext/AVFDisplayLink/AVFDisplayLink.cpp:1-48` (tile format; hvc2 is TX only).
  - `avf/kext/AVFAccelerator/AVFAccelerator.cpp:47`, `avf/app/build.sh:25-29`.
- AdrenoMetal bfb49d4
  - `bridge/NativeMetalObjects.h` (230 `nmb_*`), `bridge/NativeMetalBridge.h` (`nmb_selftest`).
  - `NativeBridgeMetalFrontend.mm:1319,1325,1466-1481,2646,3282-3317,3595-3615,6321-6366`.
  - `OfflineMetalWire.h`, `OfflineMetalFrontend.mm:43-57`, `NativeOfflineGPU.cpp`, `HostMetalCommandServer.mm`, `GpuScanoutClient.h`.
- metal2vulkan 555b13d
  - `Cargo.toml:20`, `rust-toolchain.toml`, `README.md:58`.
  - `crates/metal2vulkan-runtime/src/{copied.rs,dirty_pages.rs,host_memory.rs:408,address.rs:115-127,device/adopt.rs,device/create.rs}`.
  - `crates/metal2vulkan/src/device/{requirements.rs,enables.rs,driver_facts.rs}`.
- macOS-DroidVM 524d27b
  - `TODO.md:48`(m2vsim), `scripts/build-metal-bridge-macos.py`, `scripts/build-metal-plugin.sh`, `configs/sources.lock.json:23`.
  - `overlay/metal/{NativeAdrenoMetalPlugin,metal-probe,gpu-bench}.mm`.
- Upstream f383c9f: `scripts/data/gpu-metal-vulkan-inputs.json` (translator 87a869f), `scripts/build-adreno-metal-bridge.py` (targets ios/macos/host only, no Android).

---

## Phase 0: how to run (added 2026-12-06)

Phase 0 (the Mali gate) is ready to build and run. WSL builds `libnmb.so` and the JNI shim, the Mac packages a separate test app,
`dev.darwindroid.gputest`, and the tablet runs it and collects logcat. The test app is a different package, so installing it leaves `dev.darwindroid.app` and the VM untouched.

### Pins, and changes from section 1

| Source | Commit | What is used |
|---|---|---|
| steelbrain/metal2vulkan | 555b13d | Translator and runtime. A sparse checkout (260 MB) without `crates/metal2vulkan-validation/corpus` (1.5 GB) |
| AdrenoMetal | **9a9da56** (2026-11-16) | The bridge (`bridge/`, `shaders/`) and the translator patch `bridge/patches/0046-main-optimizations-on-development-555b13d5.patch` |
| Droid-VM/macOS-DroidVM | 524d27b | `patches/metal2vulkan-macos/0003-0007`, `configs/metal-bridge.Cargo.lock`. The repository has no license file, so these are read at build time and not put in our repository |

- **The bridge is 9a9da56, not bfb49d4.** (2026-12-06: this decision now applies only to `PINS=guest`. The script's default is `PINS=licensed`, which uses bfb49d4 and its fork. See the section "The clearly licensed combination" below.)
  - bfb49d4 targets the metal2vulkan 87a869f fork (`README.md:7`). Its 15 patches are also against that fork, so they do not fit 555b13d.
  - 9a9da56 is the last AdrenoMetal main that cut the translator stack (0046) on top of 555b13d.
  - The AdrenoMetal half of the guest bridge is also this commit. macOS-DroidVM's local branch `macos-hackintosh` is a merge of Droid-VM `wip/hackintosh` 935c468 and AdrenoMetal main 9a9da56 (`REPO-LAYOUT.md:141`).
  - So the runtime in `libnmb.so` is the same stack as the guest's (0046 + 0003-0007).
- The patch list in section 1 was corrected by actually compiling.
  - The Turnip hook patch is not needed. 9a9da56 has no hooks.
  - The loader name needs no fix either. The runtime already uses `libvulkan.so` on Android (`device/create.rs`).
  - One new patch was needed (bridge-0002, below).
- The "intent extra `gpuselftest=1` in the app" of the phase 0 row in section 7 is replaced by this separate app.

### Files

- `avf/gpu/nmb/build-android.sh`: does the whole WSL build, in this order:
  1. Fetch the sources.
  2. Apply the patches.
  3. Install the nightly and the target (only if missing).
  4. Make the AIR.
  5. Build `libnmb.so` with `cargo build`.
  6. Build the JNI shim.
  7. Check the SONAME and symbols.
  8. Write `BUILD-INFO.txt`.
- `avf/gpu/nmb/patches/` (one header paragraph each, for `git apply`)
  - `m2v-0001-android-runtime-linux-paths.patch`
    - Applies to: 555b13d + 0046 + 0003-0007.
    - Changes `target_os = "linux"` to `any(linux, android)` in 7 runtime files.
    - These cover the `/proc/self/maps` check, `process_vm_readv`, memfd, dma-buf and the submit check.
    - `sched_setattr` in `exit_guard.rs` is left out on purpose. It risks seccomp, and phase 0 does not need it.
  - `bridge-0001-dcache-flush-off-apple.patch`
    - Outside Apple platforms it uses its own implementation instead of libSystem's `sys_dcache_flush` (`DC CIVAC` + `DSB ISH`).
    - Without this patch `dlopen` fails.
  - `bridge-0002-selftest-on-mali.patch`
    - **Mali has no `VK_EXT_external_memory_host`** (section 6). So the runtime refuses `new_buffer_with_bytes_no_copy` with `Unsupported`.
    - The original selftest treated this refusal as a 0x6505 failure and ended before the QuartzCore stage (0x6506).
    - Now it only records the refusal (`import_bad = 0xffffffff`, the reason in `message`, `stage` 0) and goes on to the next stage.
    - With `NMB_LIST` on, it also prints the kernels and pairs that succeeded to stderr, with their pipeline creation times (ms).
    - The C ABI and the struct layout are unchanged.
- `avf/gpu/selftest-app/`
  - `AndroidManifest.xml`(`dev.darwindroid.gputest`, debuggable, `extractNativeLibs="true"`)
  - `src/dev/darwindroid/gputest/MainActivity.java`
    - On start it runs the selftest on a background thread.
    - It updates the stage display on screen.
    - When done it shows the full report on screen.
  - `jni/ddgputest.c`
    - Maps the metallib with mmap and calls `nmb_selftest`.
    - Records the start time and duration of each stage.
    - Redirects fd 2 to a pipe and passes stderr to logcat `DarwinDroidGpu`.
    - Appends device information (name, vendor, the Metal GPU family rows not met).
  - `build.sh`
    - Works the same way as `avf/app/build.sh`.
    - Stores the two `.so` files uncompressed in `lib/arm64-v8a/` and aligns with `zipalign -P 16`.

### Commands, step by step

**1. WSL (user builder).** Sync the avf tree to WSL as usual, then run it. The script finds the patches and the shim source relative to its own location.

```sh
PINS=guest bash <avf>/gpu/nmb/build-android.sh   # the 9a9da56 stack (this section). Default OUT=/opt/darwindroid/gpu-out
# → /opt/darwindroid/gpu-out/arm64-v8a/libnmb.so, libddgputest.so (strip-debug)
#   /opt/darwindroid/gpu-out/symbols/ (with symbols), BUILD-INFO.txt, build.log
bash <avf>/gpu/nmb/build-android.sh              # PINS=licensed (the default, section "The clearly licensed combination" below). Default OUT=/opt/darwindroid/gpu-out-licensed
```

- **The script's default changed to `PINS=licensed` (2026-12-06).** To build the 9a9da56 stack, add `PINS=guest`. The two modes have separate source trees, crates, targets and OUT, so alternating between them does not force either to rebuild.
- First run
  - Download: about 300 MB. `metal2vulkan`, `AdrenoMetal` and `macOS-DroidVM-files` appear in `/opt/darwindroid/gpu-src`.
  - If `/opt/darwindroid/macOS-DroidVM` has 524d27b, the files are read from its git objects.
  - If the nightly is missing, about 0.5 GB is installed.
  - The release fat LTO build is expected to take 10-30 minutes **(assumed)**. It is the same profile as macOS-DroidVM's bridge build.
- On a rerun the sources are left alone when the stamp matches. Otherwise they are reset to the pin and patched again.
- Environment variables can change: `PINS` (`licensed` or `guest`), `ANDROID_NDK` (default `/opt/darwindroid/android-ndk`), `ANDROID_API` (default 34), `LLVM` (default `/usr/lib/llvm-21/bin`), `GPU_SRC`, `JOBS`.
- If the NDK's `Pkg.Revision` is not 28.2.13676358, it only warns.

**2. Upload the metallib.** It is `/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib` from the guest disk. Both fat (AIR64 + Apple GPU) and thin work. The bridge's `air_slice` picks the AIR64 slice.

```sh
adb shell mkdir -p /data/local/tmp/darwindroid/gpu
adb push default.metallib /data/local/tmp/darwindroid/gpu/
adb shell chmod 755 /data/local/tmp/darwindroid/gpu
adb shell chmod 644 /data/local/tmp/darwindroid/gpu/default.metallib
```

- If the app cannot read this path, it looks for the app's `files/default.metallib` instead. To put it there (after installing):
  ```sh
  adb shell "cat /data/local/tmp/darwindroid/gpu/default.metallib | run-as dev.darwindroid.gputest sh -c 'mkdir -p files && cat > files/default.metallib'"
  ```

**3. Mac.**

```sh
mkdir -p avf/out/gpu/arm64-v8a      # copy the two /opt/darwindroid/gpu-out/arm64-v8a/*.so from WSL here (licensed: gpu-out-licensed)
avf/gpu/selftest-app/build.sh       # → avf/out/ddgputest.apk
```

**4. Tablet.**

```sh
adb install -r avf/out/ddgputest.apk
adb shell am start -S -n dev.darwindroid.gputest/.MainActivity     # -S force-stops only this app, then starts it
adb logcat -v time -s DarwinDroidGpu:V AndroidRuntime:E DEBUG:V      # done when "DarwinDroidGpu selftest finished" appears
adb logcat -d -v time -s DarwinDroidGpu:V > gputest-cold.log
adb shell am start -S -n dev.darwindroid.gputest/.MainActivity --ez fresh false   # second (warm) run with the same cache
adb logcat -d -b crash                                       # when the process died (tombstone, SIGSEGV/SIGSYS)
```

There are four intent extras.

| extra | Default | Meaning |
|---|---|---|
| `--es metallib <path>` | `/data/local/tmp/darwindroid/gpu/default.metallib` | The QuartzCore library |
| `--ez list false` | true | Turns off the per-shader lines. When on, `NMB_LIST` is on |
| `--ez fresh false` | true | Does not clear the runtime shader cache `files/nmb-cache`. For warm measurements |
| `--es loader <path>` | `libvulkan.so` | The Vulkan library the runtime opens |

### Reading the results

Lines in logcat `DarwinDroidGpu` (the same report also appears on screen)

- `mark 0x650N <stage> (t=… ms)` and the `  <stage>: … ms` right after it: the start time and duration of each stage. If it hangs, the last `mark` is the stage.
  - The command buffer wait limit is 10 seconds (`WAIT` in `finish`).
  - If it hangs longer than that, it is inside a pipeline compile.
- `result 0x…, stage 0x… (…)`, `compute_bad n/1000`, `render_bad n/64`
  - `import_bad: skipped (no buffer over host pages here; reason in message)` is the expected value on Mali. The reason is on the `message:` line (guest: the runtime's `Unsupported`; licensed: `stable host aliases require the Darwin VM API`).
- `qc_functions`, `kernels ok/failed`, `pairs ok/failed`
  - Refusals also appear on screen as `  refused: kernel …` or `  refused: pair …` (at most 200 lines).
  - Creation times of the successful ones are the `stderr: kernel <name>: ok N ms` and `stderr: pair …: ok N ms` lines in logcat.
- `GATE:` has one of four values.
  - `PASS`
  - `PASS WITH REFUSALS`: the refusal list must be reviewed. According to the bridge's comments, function constant and tile function refusals are expected.
  - `FAIL`
  - `INCOMPLETE`: when the metallib is missing.
- `device:`, `vendor:`, `max threads per threadgroup`, `Metal GPU families, rows this device does not meet:`
- The gate criteria from section 7
  - stage 0, 0 wrong answers in compute and render, and the QuartzCore stage runs to the end.
  - Only refusals whose cause is explained.
  - Bearable QuartzCore stage times (cold and warm).

**The selftest needs no other input files.**
- The three test AIR files (`runtime_examples`, `function_constant`, `scanout_convert`) are made at build time with `llvm-as` 21 and put into `libnmb.so`.
- The app makes the cache folder.
- The Vulkan loader is the system's.

### What was and was not confirmed on the Mac

- Confirmed
  - rustup nightly-2026-11-03 and `aarch64-linux-android` were installed on the Mac (about 0.55 GB).
  - The script's source steps (fetch, sparse checkout, 7+2 patches) were run in an empty folder. A second run leaves the sources alone.
  - On that tree, `cargo check --locked --target aarch64-linux-android` was run with the script's manifest and lock, in both the dev and release profiles. The only warning is the pre-existing one at `creation.rs:153`.
  - The dev build was linked as a trial with rust-lld and fake bionic libraries.
    - The SONAME is `libnmb.so`; LOAD alignment is 16 KiB.
    - There are 194 `nmb_*` exports, including all 10 that the shim calls.
    - All 99 imports are bionic or libunwind symbols. There is no `sys_dcache_flush` and no `mach_*`.
    - The only raw syscalls are std's.
  - The shim passed a host clang `-Wall -Wextra -Wpedantic -Werror` syntax check. The JNI names match the output of `javac -h`.
  - The APK build was run to the end with fake `.so` files. Uncompressed storage, `zipalign -c -P 16` and aapt2 badging are all fine.
- Not confirmed
  - The NDK link, the release fat LTO build time and size, and running on the device are all left to WSL and the tablet.
  - On failure the script shows the last 60 lines of `build.log`.

---

## The clearly licensed combination (added 2026-12-06)

The whole project will be published, so we checked whether the `libnmb.so` that goes into the APK can be built from clearly licensed sources only.

### Conclusion

- **It can.** metal2vulkan 87a869f (development) with AdrenoMetal bfb49d4 (MIT) builds an Android `libnmb.so`.
  - `cargo check --locked --target aarch64-linux-android` passes in both the dev and release profiles.
  - The fake link is fine too (below, "What was confirmed").
- So the default of `avf/gpu/nmb/build-android.sh` was changed to `PINS=licensed`. The 9a9da56 stack builds exactly as before with `PINS=guest`.
- In the app-renderer design the guest does not run metal2vulkan. The guest has only the frontend and our remote stub. So the app's bridge need not match the guest's old stack.
  - It is in fact better to align both sides on bfb49d4. The frontend that will later go into the guest (`NativeBridgeMetalFrontend.mm`, `NativeAdrenoMetalPlugin.mm` and others, all MIT) uses the same `bridge/NativeMetalBridge.h` as the app's bridge.
  - That way one file defines the C ABI the remote stub forwards.
- **The first Mali measurement can be done with `PINS=guest` as planned.**
  - But the two stacks have different runtimes: different base commits and different runtime patches.
  - What will actually ship is licensed. So before settling on it, the licensed build should also be run once on the tablet. The same test app works unchanged; the shim's C prototypes are the same for both bridges.

### License check

- **metal2vulkan 87a869f**
  - `LICENSE` is byte-for-byte the same as steelbrain/metal2vulkan's. It is the dual license "GPL-2.0-or-later OR LGPL-3.0-or-later".
  - The sha256 of `LICENSE-GPL-2.0`, `LICENSE-GPL-3.0` and `LICENSE-LGPL-3.0` also match steelbrain's.
  - The workspace `Cargo.toml` has `license = "GPL-2.0-or-later OR LGPL-3.0-or-later"`, and every crate has `license.workspace = true`. The README's License section says the same.
  - Authors: `authors` is Anees Iqbal. No file has a separate copyright line.
  - The fork's `rust-toolchain.toml` pins nightly-2026-11-03, the same toolchain as our script.
- **AdrenoMetal bfb49d4**
  - `LICENSE` is MIT: "Copyright (c) 2026 NativeMetal contributors".
  - 117 of 129 source files have an SPDX line.
  - The 12 without SPDX are the following. None of them goes into `libnmb.so`.
    - 5 smoke shaders.
    - 6 scripts in `tools/`.
    - `shaders/ycbcr_convert.ll`. This one does go in, but it is generated from `ycbcr_convert.metal`, which is SPDX MIT.
  - The bridge files are MIT. The two exceptions are `NativeMetalCacheStore.rs` and `NativeMetalSystemCache.rs`.
    - These two are cache readers taken from metal2vulkan, so they are GPL-2.0-or-later OR LGPL-3.0-or-later.
    - The full texts are in `bridge/licenses/metal2vulkan/`.
  - The 15 runtime patches (`bridge/patches/0001-0014`, `0096`) have no SPDX lines of their own, so the repository's MIT applies.
  - The result of applying these patches to metal2vulkan is distributed under metal2vulkan's license. MIT contributions are compatible with GPL/LGPL.
- **The licensed build reads nothing from macOS-DroidVM**, neither patches nor lock. The lock is `avf/gpu/nmb/licensed.Cargo.lock`, which we made with cargo.
- The `PINS=guest` build compiles in macOS-DroidVM's unlicensed 0003-0007. So it is used only for measurements and not distributed. The script's header says so too.
  - The context lines of our `m2v-0001` patch are in files that 0003-0007 do not touch. So the patch file in our repository itself contains no macOS-DroidVM content.

### Changed files

- `avf/gpu/nmb/build-android.sh`
  - Accepts `PINS=licensed` (the default) or `PINS=guest`.
  - The two modes have separate source trees.
    - licensed: `gpu-src/metal2vulkan-fork`, `gpu-src/AdrenoMetal-licensed`, `gpu-src/licensed-files`.
    - guest: as before, `gpu-src/metal2vulkan`, `gpu-src/AdrenoMetal`, `gpu-src/macOS-DroidVM-files`.
  - The default OUT is separate too: licensed uses `/opt/darwindroid/gpu-out-licensed`, guest uses `/opt/darwindroid/gpu-out` as before. So crates and targets do not mix either.
  - For licensed it adds `sha2 = "0.10"` to the manifest and builds `ycbcr_convert.air` (`NMB_YCBCR_AIR`).
  - `NMB_RUNTIME_ID`
    - licensed sets it the way upstream's `build-adreno-metal-bridge.py` does: a sha256 over the tree with the translator pin and all patches (ours included) applied, of which the first 32 characters are used.
    - For the current tree it is `925d676e0d0e7931a945b02b94d71678`.
    - guest keeps `upstream-rate-map-20261113` as before.
  - cargo runs in the generated crate folder. Both metal2vulkan trees have a `.cargo/config.toml` for their own workspace (a relative-path `rustc-wrapper`, `-Zthreads`). This way those settings are not read even when the script is run inside a source tree.
  - `mach_*` was added to the import check.
  - `BUILD-INFO.txt` records `PINS` and the lock hash.
- `avf/gpu/nmb/patches/`. A new patch set for licensed. Each patch has SPDX on its first line and a one-paragraph header.
  - `licensed-m2v-0001-android-os-thread-id.patch`(GPL-2.0-or-later OR LGPL-3.0-or-later)
    - Makes `os_thread_id` in `counters.rs` use `gettid` on Android too.
    - Without this patch every runtime thread id is 0 on Android, and all threads then share slot 0 of the thread gauge.
    - Tests aside, this is the only Linux-only code in the fork's runtime.
  - `licensed-bridge-0001-dcache-and-host-copy-off-apple.patch`(MIT)
    - `sys_dcache_flush`: the same own implementation as bridge-0001.
    - `copy_readable`: in bfb49d4 it was implemented only with Darwin's `mach_vm_read_overwrite`. On Linux/Android it is now implemented with `process_vm_readv`. It reads its own process and continues after a short read. Unreadable pages return EFAULT instead of faulting.
    - Without this patch, every `nmb_buffer_new` call that passes initial contents (bytes) fails on Android. The selftest does not use this path, but the remote stub of the later phases does.
  - `licensed-bridge-0002-selftest-on-mali.patch`(MIT)
    - The same change as bridge-0002. It skips the import and records it (`import_bad = 0xffffffff`), and with `NMB_LIST` prints the creation times of pipelines that succeeded.
    - One difference: bfb49d4's `Buffer::import` returns a `String` error. So every buffer creation error, of any kind, counts as a skip. Texture, render and read failures after that are still failures.
  - The existing guest patch set also got an SPDX first line: `m2v-0001` is GPL-2.0-or-later OR LGPL-3.0-or-later, `bridge-0001` and `bridge-0002` are MIT. `git apply` ignores text before the first `diff --git`.
- `avf/gpu/nmb/licensed.Cargo.lock`
  - A file cargo generated. 35 packages.
  - It has no SPDX line. It is a generated version list, and the line would be lost when `cargo` rewrites the file.
- SPDX headers (BSD-2-Clause-Patent)
  - `build-android.sh`, `selftest-app/build.sh`, `MainActivity.java`, `AndroidManifest.xml` (an XML comment).
  - `jni/ddgputest.c` was changed from MIT to BSD-2-Clause-Patent. It is our own code.
    - It includes AdrenoMetal's `NativeMetalBridge.h` and `NativeMetalObjects.h` but does not copy them.
    - The two headers hold only declarations and structs, and are MIT. The AdrenoMetal notice in item 2 below covers them.
  - The shim's skip line was changed to `import_bad: skipped (no buffer over host pages here; reason in message)`, because the reason differs between the two modes.

### Differences from the 9a9da56 stack (`PINS=guest`)

| | guest | licensed |
|---|---|---|
| Translator | steelbrain/metal2vulkan 555b13d | metal2vulkan 87a869f (development, 5 fork commits on top of steelbrain 0c9db49) |
| Runtime patches | AdrenoMetal 0046 + macOS-DroidVM 0003-0007 + `m2v-0001` (7 files, linux→android) | AdrenoMetal 0001-0014, 0096 + `licensed-m2v-0001` (one place in `counters.rs`) |
| bridge | 9a9da56, 3 bridge sources, 194 `nmb_*` exports | bfb49d4, 18 bridge sources, 231 `nmb_*` exports |
| crates.io lock | macOS-DroidVM `configs/metal-bridge.Cargo.lock` (unlicensed, read at build time) | `avf/gpu/nmb/licensed.Cargo.lock` (ours) |
| Dependencies | — | `sha2 0.10` (the bridge uses it directly). That adds `digest 0.10`, `crypto-common 0.1`, `block-buffer 0.10`, `generic-array 0.14` and `cpufeatures 0.2`, and brings in `version_check` (build only). Slightly newer versions: `itoa` 1.0.19, `memchr` 2.8.4, `sha2` 0.11.3 |
| AIR | `runtime_examples`, `function_constant`, `scanout_convert` | Plus `ycbcr_convert` (`NMB_YCBCR_AIR`) |
| `NMB_RUNTIME_ID` | `upstream-rate-map-20261113` | First 32 characters of the sha256 of the tree after pin and patches |
| Host memory Linux paths | The runtime has the `/proc/self/maps` check, `process_vm_readv` in `copied.rs`, memfd, dma-buf. `m2v-0001` turns them on for Android | The fork has no such code |
| Host byte copy | The runtime (`copied.rs`) | The bridge's `copy_readable`. It was Darwin-only; `licensed-bridge-0001` ports it |
| no-copy import | The runtime refuses it on Mali with `Unsupported` | The bridge's `HostMapping::alias` needs `mach_vm_remap`, so it fails on Android with any GPU. **The remote stub must always copy** |
| Turnip hooks | None | `nmb_device_set_phase1_turnip_hooks`, `nmb_device_set_turnip_store_dontcare_hook`, `nmb_device_set_turnip_surface_gen_hook`. They only store function pointers, so no patch is needed. **The remote stub must not forward them to the Mali side** |
| selftest skip rule | Only on `Error::Unsupported` | Every buffer creation error |
| New bionic imports | — | `flock`, `mkdirat`, `pread64`, `pwrite64`, `renameat` (cache store). `process_vm_readv`, `getpid`, `getauxval` in both |
| Runtime warnings | One, `creation.rs:153` | `floor.rs:1103` unused `check`, `counters.rs:1938` missing docs. Both come from AdrenoMetal patches |

There are also differences from upstream's own build (`build-adreno-metal-bridge.py`).

- Upstream builds with Rust 1.98.0, as a staticlib, for iOS/macOS. We use nightly-2026-11-03 (the same as the fork's `rust-toolchain.toml`), a cdylib, for Android.
- Upstream turns on the `asm` feature of `sha2`. We did not.
  - Turning it on enables a path that uses the ARMv8 SHA-256 instructions on aarch64. On Android it decides with `getauxval`.
  - In exchange the `sha2-asm` crate comes along, and its build script needs a C compiler for the target (NDK clang). The lock changes too.
  - It affects only the hashing speed of shader cache keys. Phase 0 does not need it; it can be turned on in the remote rendering phases if profiles call for it.

### What was confirmed

- **licensed**
  - Tested with the script's real code: a copy in which only the toolchain check and the steps from `cargo build` on were replaced with `cargo check`.
  - It started from an empty `GPU_SRC`, fetching from GitHub. 16+2 patches, 4 AIR files, crate generation and `cargo check --locked` all passed, in that order. The release profile check passed too.
  - A rerun leaves both trees as "kept".
  - The resulting tree is identical to a hand-made tree, down to `git diff HEAD`.
  - The dev build of that tree was linked with rust-lld and fake bionic libraries.
    - The SONAME is `libnmb.so`; LOAD alignment is 0x4000.
    - There are 231 `nmb_*` exports, including all 10 that the shim calls.
    - All 90 imports are bionic symbols. There is no `sys_dcache_flush` and no `mach_*`.
- **guest**
  - Rerun the same way. The 7+2 patches apply, and the lock is byte-for-byte the same as macOS-DroidVM's. `cargo check --locked` passes.
  - Paths and the default OUT were not changed.
- **Not confirmed**
  - For both modes, the real NDK link, release LTO and running on the device were still to be done at this point.

### Third-party notices the APK must carry (licensed build)

The list below counts only what actually goes into `libnmb.so` and `libddgputest.so`. The crates.io list was taken with `cargo metadata --filter-platform aarch64-linux-android`, following only normal dependencies from the root. Copyright lines are copied verbatim from each crate's LICENSE file.

**1. metal2vulkan (GPL-2.0-or-later OR LGPL-3.0-or-later)**

- What goes in: `metal2vulkan`, `metal2vulkan-air`, `metal2vulkan-runtime` 0.2.0, bfb49d4's `NativeMetalCacheStore.rs` and `NativeMetalSystemCache.rs`, AIR `runtime_examples` and `function_constant`.
- Source: metal2vulkan 87a869f with AdrenoMetal bfb49d4's 15 patches and our `licensed-m2v-0001` applied. Authors: Anees Iqbal, the fork's contributors, NativeMetal contributors.
- To carry: the fork's `LICENSE`, `LICENSE-LGPL-3.0`, `LICENSE-GPL-3.0` (required, because LGPL-3.0 incorporates GPL-3.0), `LICENSE-GPL-2.0`. The last one is carried to keep the GPL-2.0 option open.
- For distribution, **LGPL-3.0-or-later** is the right choice.
  - The Java app and the shim link dynamically with `libnmb.so`. That is the "shared library" case of LGPL §4(d)(1), and the app code stays BSD-2-Clause-Patent.
  - `libnmb.so` itself is a "modified Library". So the Corresponding Source must be provided with it (GPL-3.0 §6). That covers the whole patched tree, the build script and the lock.
  - Once our repository is public, the script, patches and lock are in it. But the pinned upstream commits (metal2vulkan 87a869f, AdrenoMetal bfb49d4) are on someone else's server.
  - §6(d) allows a third-party server, but the distributor is responsible for keeping the source available. So we recommend mirroring the two commits in our organization, or attaching a patched source tarball (the two trees in `gpu-src`) to every release.
  - The APK notice states where the source is.
- This is an engineering judgment, not legal advice.

**2. AdrenoMetal bridge (MIT)**

- What goes in: bfb49d4's `bridge/*.rs` (except the two files above), our `licensed-bridge-0001/0002`, AIR `scanout_convert` and `ycbcr_convert`.
- To carry: the MIT text and "Copyright (c) 2026 NativeMetal contributors".

**3. crates.io (statically linked)**

| crate | License (our choice) | Copyright line |
|---|---|---|
| ash 0.38.0+1.3.281 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2016 ASH; Copyright 2016 Maik Klein |
| block-buffer 0.10.4 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2018-2019 The RustCrypto Project Developers |
| block-buffer 0.12.1 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2018-2025 The RustCrypto Project Developers |
| cfg-if 1.0.5 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2014 Alex Crichton |
| cpufeatures 0.2.17 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2020-2025 The RustCrypto Project Developers |
| cpufeatures 0.3.1 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2020-2026 The RustCrypto Project Developers |
| crypto-common 0.1.7 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2021 RustCrypto Developers |
| crypto-common 0.2.2 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2021-2026 RustCrypto Developers |
| digest 0.10.7 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2017 Artyom Pavlov |
| digest 0.11.3 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2017 Artyom Pavlov; Copyright (c) 2017-2025 RustCrypto Developers |
| generic-array 0.14.7 | MIT | Copyright (c) 2015 Bartłomiej Kamiński |
| hybrid-array 0.4.15 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2022-2026 The RustCrypto Project Developers |
| itoa 1.0.19 | MIT OR Apache-2.0 (MIT) | No copyright line in LICENSE. authors: David Tolnay |
| libc 0.2.191 | MIT OR Apache-2.0 (MIT) | Copyright (c) The Rust Project Developers |
| libloading 0.8.9 | ISC | Copyright © 2015, Simonas Kazlauskas |
| memchr 2.8.4 | Unlicense OR MIT (MIT) | Copyright (c) 2015 Andrew Gallant |
| serde_core 1.0.229 | MIT OR Apache-2.0 (MIT) | No copyright line in LICENSE. authors: Erick Tryzelaar, David Tolnay |
| serde_json 1.0.154 | MIT OR Apache-2.0 (MIT) | No copyright line in LICENSE. No authors in Cargo.toml either (the serde-rs project) |
| sha2 0.10.9 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2006-2009 Graydon Hoare; Copyright (c) 2009-2013 Mozilla Foundation; Copyright (c) 2016 Artyom Pavlov |
| sha2 0.11.3 | MIT OR Apache-2.0 (MIT) | The three above and Copyright (c) 2016-2026 The RustCrypto Project Developers |
| typenum 1.20.1 | MIT OR Apache-2.0 (MIT) | Copyright (c) 2014 Paho Lurie-Gregg |
| zmij 1.0.23 | MIT | No copyright line in LICENSE. authors: David Tolnay |

- Choosing MIT, one copy of the MIT text with the copyright lines above, plus the ISC text (libloading), is enough. There is no need to choose Apache-2.0. Choosing MIT also does not conflict with the GPL-2.0 option.
- Build only, so not in the binary: `version_check` 0.9.5 (generic-array's build.rs). No notice is needed.

**4. Rust standard library (statically linked)**

- What goes in: `std`, `core`, `alloc`, `panic_unwind`, `unwind`, `std_detect`, `hashbrown`, `addr2line`, `gimli`, `object`, `rustc-demangle`, `cfg-if`, `libc`, `memchr`, `miniz_oxide`, `adler2`, `compiler_builtins`, `rustc-std-workspace-*`. The names were checked in the toolchain's `aarch64-linux-android` rlibs.
- Most are Apache-2.0 OR MIT, "The Rust Project Developers".
- The exceptions:
  - The `core::unicode` tables: Unicode-3.0, "1991-2024 Unicode, Inc". This license requires carrying its notice.
  - Parts from LLVM compiler-rt: Apache-2.0 WITH LLVM-exception AND (Apache-2.0 OR MIT), "2003-2019 University of Illinois at Urbana-Champaign". The toolchain document's rendering omits the path, so this is assumed to be `compiler_builtins` (not confirmed from the files, since rust-src is not installed).
  - `memchr`: Unlicense OR MIT. `miniz_oxide`: MIT OR Zlib OR Apache-2.0. `adler2`: 0BSD OR MIT OR Apache-2.0.
- The surest way is to carry `share/doc/rust/COPYRIGHT-library.html` (2.6 MB) from the toolchain used for the build, as is. It is the official notice bundle for the whole standard library.

**5. What the NDK links in statically (both `.so` files)**

- `crtbegin_so.o`, `crtend_so.o` (bionic): BSD family, "The Android Open Source Project". Binary distribution needs a notice. The text can be copied from the `NOTICE` file in the NDK on WSL. The Mac has no NDK, so the text was not checked.
- `libunwind.a`, `libclang_rt.builtins-aarch64-android.a` (LLVM): Apache-2.0 WITH LLVM-exception. Under the LLVM exception, parts embedded as object code carry no notice obligation. Carrying it does no harm.
- `libvulkan.so`, `liblog.so`, `libc.so`, `libdl.so` and `libm.so` are the device's, used dynamically. They do not go into the APK.

**6. What does not go into the APK**

- QuartzCore's `default.metallib` is Apple's file. The tester takes it from the guest disk and uploads it to the device separately. **It never goes into the APK or the repository.**
- The four AIR files that do go in are each project's own `.metal` sources compiled with Apple's Metal compiler. The only trace of Apple is the "Apple metal version 32023.x" string in `!llvm.ident`.
- On the Mali path, Turnip/Mesa do not go into the APK.

**7. Our code**

- `avf/` and `selftest-app/` are BSD-2-Clause-Patent. Patch files follow the license of what they apply to: m2v is GPL-2.0-or-later OR LGPL-3.0-or-later, bridge is MIT.

**Compared with the guest build**

- The crates.io list is almost the same. It lacks the 6 crates of the sha2 0.10 family and version_check, and has `itoa` 1.0.18, `memchr` 2.8.3, `sha2` 0.11.1.
- But it includes the code of macOS-DroidVM 0003-0007 and its lock. These have no license, so they cannot be distributed with any notice.

**Remaining work (outside this section's scope)**

- The test app's `build.sh` has no step yet that gathers the notices above into `assets/licenses/`. That belongs in the main app (`dev.darwindroid.app`), added when `libnmb.so` goes in.
- At that point the bionic text from the NDK `NOTICE` and the toolchain's `COPYRIGHT-library.html` can be copied from the build outputs.

## Phase 1a: how to run, remote C calls (added 2026-12-06)

**1a is ready to run on the tablet. 1b (the Metal API) has not been started.** 1b is much larger than expected, so work stopped at 1a for now ("1b assessment" at the end of this section). 1a passed on the tablet at 22:48, and 1b is in the section "Phase 1b: Metal API" below.

- The guest C program `avf-gpu-probe` calls `nmb_*` through the remote bridge stub `nmb-remote.c`. The calls go to the app over AF_VSOCK.
- The app's `libddgpu.so` receives the calls and runs them in the tablet's `libnmb.so` (Mali Vulkan).
- The default build is `PINS=licensed`. Phase 0 passed on Mali with licensed-bridge-0004 (`result 0x0000`; the tablet run log is not published), so this is the one used for distribution.
- The calls and structs the server uses are byte-for-byte the same in bfb49d4 and 9a9da56. So it also builds with `PINS=guest`.

### Changes from the section 7 plan

- **There is no guest kext `AVFRemoteGPU`.** XNU's AF_VSOCK works on top of AVFVsock, so the guest user-space program opens the socket itself.
  - The guest listens (`listen`) and the app connects. On AVF the app can only connect, with `IVirtualMachine.connectVsock(port)`. This is the same as VsockBench.
  - So nothing in `avf/kext`, `avf/k27`, `avf/metal` or `avf/patches` was changed.
- **Plain textures instead of IOSurfaces.** 1a's texture is a 1280x800 BGRA8Unorm from `nmb_texture_new`. IOSurfaces come in 1b and later.
- **The shaders are ours.** `shaders/dd-probe.ll` is hand-written AIR (LLVM IR). At build time `llvm-as` turns it into bitcode, which goes into the program as a C array. No Apple shaders, metallibs or binaries are used.
- **Display is a debug copy, not a Vulkan swapchain.** On PRESENT the app reads the texture and copies it with the CPU to an overlay `ANativeWindow` (swapping B and R).

### Structure

**Connection and threads**
- Guest
  - `nmb_device_open` waits on a vsock port (default 5100, `-p` or `$AVF_GPU_PORT`) and sends HELLO when the app connects. One device per process.
  - A reader thread receives everything the app sends. Replies are read straight into the waiting caller's memory; completions are handed to a callback thread.
- App
  - The reader thread queues the socket's records as they arrive, so the guest never stalls on a full socket. The reader thread handles UG_ACK itself.
  - One executor thread calls the bridge in record order. Only this thread touches the session's object table.
  - Command buffer completions come on the bridge's runtime thread, which sends the write-back and UG_CB_DONE.
  - The device is opened once, at the first HELLO, and used until the process ends. When a session ends, the app waits for that session's command buffers to finish (at most 10 seconds) and releases all its objects. The app then tries to reconnect.

**Wire format v1** (`avf/gpu/remote/ddgpu-wire.h`)
- A record is a 16-byte header `{u16 op, u16 flags, u32 bytes, u32 seq, u32 id}` and a body. Lengths are multiples of 8.
- The guest picks object ids. So creation does not wait for a reply.
  - A failure in the app comes back as UG_OBJECT_FAILED; the guest logs and counts it.
  - Only creations whose answer is needed at once wait: libraries (the function name list), functions (the kind), pipelines. With `-s` every creation waits.
- Records with `seq != 0` get a UG_REPLY. The reply carries the time spent in the app (`app_us`).
- App→guest flow control: in HELLO the guest sets the window (default 128 KiB) and the chunk (default 32 KiB). The app keeps unacknowledged bytes below the window, and the guest sends UG_ACK each time it has read half a window.
  - Since the AVFVsock credit fix (KC 662aff09) it is not strictly needed. But it works either way, and `-W 0` turns it off.

**No shared memory: everything is copied**
- A shared/managed buffer has two copies in the guest: the contents and a shadow (a copy of what the app has).
- At commit the guest compares the 4 KiB pages of the buffers the command buffer uses with the shadow and sends only the changed ones as UG_BUFFER_WRITE.
- After completion the app sends back the pages the GPU changed, the same way, as UG_BUFFER_DATA. They go before UG_CB_DONE, so when a wait returns the guest contents are already current.
- `HostMapping::alias` (`mach_vm_remap`) is not used. The three Turnip hook setters are not forwarded.
- In the app a command buffer holds the objects it names (buffers, textures, pipelines) until it finishes. It is safe for the guest to release them in the meantime.

**PRESENT**
- The app waits for the last commit to finish, reads the texture, copies it to the overlay window and calls `unlockAndPost`.
- Status: 0 shown, 1 no overlay surface. Only a session's first PRESENT waits for the surface, at most 2 seconds.

### Files

| File | Contents |
|---|---|
| `avf/gpu/remote/ddgpu-wire.h` | Wire format v1. Shared by the guest and the app |
| `avf/gpu/remote/guest/nmb-remote.h`, `nmb-remote.c` | The guest's remote bridge stub. About 55 of the bridge C ABI + 6 remote-only calls (`nmb_remote_*`: settings, HELLO info, ping, app-side hash, present, buffer read, statistics). The list of what is implemented is in the `nmb-remote.c` header |
| `avf/gpu/remote/guest/avf-gpu-probe.c` | Test tool |
| `avf/gpu/remote/shaders/dd-probe.ll` | Our shaders: `dd_probe_vertex`, `dd_probe_fragment`, `dd_probe_fill` (compute) |
| `avf/gpu/remote/air-header.py` | AIR bitcode to a C array |
| `avf/gpu/remote/build-guest.sh` | WSL: arm64e build (LLVM 21 clang, macOS SDK, `scripts/apple-ld.py`). The output is a directory holding only `$WS/out/avf-gpu/probe/avf-gpu-probe` |
| `avf/gpu/remote/stage-guest.py` | WSL: copies to `/usr/local/bin` on the disk's Data volume (the same way as `stage-vsockbench.py`; several files allowed) |
| `avf/gpu/remote/app/ddgpu.c` | The app server `libddgpu.so` (NDK C, JNI `dev.darwindroid.app.RemoteGpu`) |
| `avf/gpu/remote/build-app-lib.sh` | WSL: builds `libddgpu.so`. `build-android.sh` calls it at the end; when only the server changed it can run alone (a few seconds) |
| `avf/gpu/nmb/build-android.sh` | Calls the script above and adds a line to BUILD-INFO |
| `avf/app/src/dev/darwindroid/app/RemoteGpu.java` | New file. Only with the extra `gpuserver=PORT`: library load, overlay SurfaceView, connection and reconnection |
| `avf/app/src/dev/darwindroid/app/MainActivity.java` | One method, `startRemoteGpu(intent)`, and two call lines (`onCreate`, `onNewIntent`) |
| `avf/app/build.sh` | If `GPU_LIBS` (default `$AVF_WORK/gpu/arm64-v8a`) has `libnmb.so` and `libddgpu.so`, stores them uncompressed in `lib/arm64-v8a/` and runs `zipalign -P 16`. Otherwise the APK is as before |
| `avf/gpu/remote/test/` | End-to-end test on the Mac (below, "What was confirmed on the Mac") |
| `avf/gpu/nmb/patches/licensed-m2v-0002-…`, `licensed-bridge-0003-…`, `licensed-bridge-0004-…` | Mali fixes for the licensed stack (below) |

- The intent extra is named `gpuserver`. `gpu`, `contexts` and `display` are already taken.
- Without the extra, the `RemoteGpu` class is not even loaded. No overlay view is made either, so the VM screen is exactly as before.
- The overlay sits at the bottom right, 1/3 of the screen width (16:10). It shows only during a session; tapping it toggles between that and 2/3 size. It is above the VM screen and below the top bar and the console.

### Commands, step by step

**1. WSL (user builder).** Sync the avf tree to `/opt/darwindroid/avf` as usual, then run:

```sh
PINS=licensed bash /opt/darwindroid/avf/gpu/nmb/build-android.sh
# → /opt/darwindroid/gpu-out-licensed/arm64-v8a/libnmb.so, libddgputest.so, libddgpu.so
#   at the end of BUILD-INFO.txt: "libddgpu.so: … bytes, NEEDED: libnmb.so libandroid.so liblog.so …"
bash /opt/darwindroid/avf/gpu/remote/build-guest.sh
# → /opt/darwindroid/macOS-DroidVM/out/avf-gpu/probe/avf-gpu-probe
```

- If `libnmb.so` already exists and only `ddgpu.c` changed, running `bash /opt/darwindroid/avf/gpu/remote/build-app-lib.sh` alone is enough.
- `build-guest.sh` reads the bridge headers from `$GPU_SRC` (default `/opt/darwindroid/gpu-src`). So `build-android.sh` must have run at least once before.

**2. WSL, deploy (with the VM stopped).** Add two values to the usual redeploy. If a `--gpu-bundle` is already in use (AVFSoftMetal.bundle and so on), append after it.

```sh
EXTRA_STAGE='python3 /opt/darwindroid/avf/gpu/remote/stage-guest.py /opt/darwindroid/macOS-DroidVM/out/avf-gpu/probe/avf-gpu-probe macos-stage.img'
BOOT_ARGS='… --gpu-bundle /opt/darwindroid/macOS-DroidVM/out/avf-gpu/probe'
```

- `stage-guest.py` puts it at `usr/local/bin/avf-gpu-probe` (root, 755) on the Data volume. `/usr/local/bin` is in the console shell's PATH.
- `--gpu-bundle` puts the CDHash of the signed Mach-O files in the directory into the trust cache. Non-Apple arm64e executables run only then.
- Rebuilding the probe changes its CDHash. Both steps must then be redone.

**3. Mac, APK.** Bring `/opt/darwindroid/gpu-out-licensed/arm64-v8a/libnmb.so` and `libddgpu.so` from WSL to the Mac.

```sh
mkdir -p avf/out/gpu-licensed/arm64-v8a      # copy the two .so files here
GPU_LIBS=avf/out/gpu-licensed/arm64-v8a avf/app/build.sh
# → "app: packaged libnmb.so and libddgpu.so from …", avf/out/darwindroid.apk (about 26 MB larger because of libnmb.so)
```

- `licenses/` must now be brought along too (the section "APK third-party notices" below). Without it the build stops.
- With `GPU_LIBS` given, both files must be there. Without it, they are added only when both are in `avf/out/gpu/arm64-v8a`.
- The manifest has `extractNativeLibs="false"`, so no compression and 16 KiB alignment are required. The script checks with `zipalign -c -P 16`.

**4. Tablet.** Install, and add one extra when starting the VM as usual.

```sh
am start -n dev.darwindroid.app/.MainActivity … --es gpuserver 5100
```

- If the VM is already running, `onNewIntent` receives it, so just send the same command again. It can go together with a console command:
  ```sh
  am start -n dev.darwindroid.app/.MainActivity --es gpuserver 5100 --es console 'avf-gpu-probe\r'
  ```
- The app tries to connect every 2 seconds (with no deadline). Order does not matter. When a session ends it waits again.

**5. Guest console.** Type this in the console shell (or send it with `--es console` as above).

```
avf-gpu-probe
```

Options:
- `-p PORT`: default 5100. Must match the app's `gpuserver`.
- `-t ckrubp`: the tests to run. c draw and compare, k compute and blit, r round trips, u upload, b readback, p present.
- `-n N`: number of round trips (default 200). `-f N`: number of present frames (default 120).
- `-W KiB`: flow control window (default 128, 0 turns it off). `-T seconds`: how long to wait for the app (default 1200).
- `-s`: every creation waits for its reply (a failure shows at the creating call). `-v`: log every record. `-l`: wait again when done (repeated measurements).

### Reading the results

**Guest console** (the lines below show the shape of the output, not values from the Mac test)

```
avf-gpu-probe: waiting for the app (start DarwinDroid with --es gpuserver 5100)
nmb-remote: waiting for the app on vsock port 5100
avf-gpu-probe: connected after 2.0 s
avf-gpu-probe: device Mali-G925-Immortalis MC12 (ARM), runtime c2bfb5a9…, max buffer 2048 MiB, threads 1024, device open in the app … ms, session 1, window 128 KiB chunk 32 KiB
avf-gpu-probe: library (3648 bytes of AIR) in … ms: 3 functions: dd_probe_vertex dd_probe_fragment dd_probe_fill
avf-gpu-probe: render pipeline … ms, compute pipeline … ms (max threads …, execution width …)
avf-gpu-probe: render 1280x800 (clear + triangle): status 4, gpu … ms, commit to completion … ms
avf-gpu-probe: readback 4096000 bytes in … ms (… MiB/s): 1024000 pixels, 0 wrong, … off by one, … on an edge skipped
avf-gpu-probe: hash of the texture in the app = hash of the readback: …
avf-gpu-probe: compute 65536 words + blit copy: status 4, … ms, 0 wrong, 0 wrong in the copy
avf-gpu-probe: ping 64 B x200: median … us, p99 … us
avf-gpu-probe: empty command buffer (new, commit, completion) x200: median … us, p99 … us
avf-gpu-probe: upload 4 MiB texture (replace, until a ping returns), best of 3: … ms (… MiB/s), hash matches
avf-gpu-probe: readback 1280x800 BGRA8, best of 3: … ms (… MiB/s)
avf-gpu-probe: present: status 0 (0 shown, 1 no overlay surface yet), app readback … ms, post … ms
avf-gpu-probe: 120 frames drawn and presented in … s: … fps, slowest frame … ms
avf-gpu-probe: traffic: sent … MiB in … records (…), received … MiB in … records (…), … acks, 0 objects failed in the app
avf-gpu-probe: PASS
```

- **Pass criteria**
  - The last line is `avf-gpu-probe: PASS`.
  - `0 wrong`: every pixel is compared with the same triangle rasterized here. A difference of 1 is counted separately as `off by one` and is not a failure. Pixels on an edge (|e| < 1e-4) are skipped.
  - The app's hash equals the readback's hash. 0 wrong answers in compute and the blit copy.
  - `0 objects failed in the app`.
- On failure the last line is `FAIL (n: first failure)`, and the first failing line is above it.
- **Measurements to report**: empty command buffer round trip (median/p99), 64 B ping, 4 MiB upload MiB/s, readback time and MiB/s, pipeline times, present fps.
  - For reference, vsock itself does 64 B RTT median 151 µs, guest→app 311.9 MiB/s, app→guest 321.7 MiB/s (vsockbench measurements, see [vsock-channel.md](vsock-channel.md)). Upload and readback are capped near these.
- **App screen**: the bottom-right overlay shows a blue background and a yellow triangle, which spins during the `p` test. The overlay disappears when the session ends. The status line shows `gpuserver: …`.
- **App logs**
  - logcat tags `DarwinDroid` (`gpuserver: …` lines: connection, session summary) and `DarwinDroidGpu` (server: device, library and pipeline times, refusals, failed command buffers).
    ```sh
    logcat -v time -s DarwinDroid:V DarwinDroidGpu:V AndroidRuntime:E DEBUG:V
    ```
  - The file `files/gpuserver.txt` (both append to it): `run-as dev.darwindroid.app cat files/gpuserver.txt`.
  - Example session summary: `session with avf-gpu-probe ended after 3.2 s: 1042 records, 12.3 MiB in, 16.1 MiB out, 0 refusals`.
  - If the library cannot be loaded, `gpuserver: libddgpu.so not loaded (was the APK built with GPU_LIBS?)` appears.

### What was and was not confirmed

**What was confirmed on the Mac**
- **End-to-end test** `bash avf/gpu/remote/test/run-host-test.sh` (`BRIDGE=<bridge header folder>`).
  - It builds the guest side (`nmb-remote.c` + `avf-gpu-probe.c`) and the app side (`ddgpu.c`) for the Mac and connects them over TCP loopback instead of vsock.
  - It uses `test/mock-nmb.c` instead of `libnmb.so`: a stand-in that runs the probe's two shaders (the triangle and the fill kernel) on the CPU.
  - All tests pass: 0 wrong, hashes match, 0 wrong answers in compute and the copy, write-back, present (the center pixel of the last frame is yellow, `ff cc 00 ff`).
  - Windows of 128 KiB, 16 KiB and 4 KiB (4159 ACKs), flow control off, `-s`, and two sessions in a row (device reuse, object cleanup) all passed.
  - Both sides built and run with AddressSanitizer + UBSan and with ThreadSanitizer are clean. One alignment problem UBSan found (queued record bodies misaligned by 4 bytes) was fixed.
  - This test checks the wire format, flow control, object lifetimes, copying, readback, hashes and the present path. It says nothing about the real GPU.
- The guest code compiles for arm64e (macOS SDK) with `-Wall -Wextra -Werror` against both bridge headers.
- The server compiles against both headers (clang 23, `-Wall -Wextra -Wshadow -Wpedantic`, with test stand-ins for the Android headers).
- The APK builds both with and without `GPU_LIBS`. With it, the libraries go into `lib/arm64-v8a/` as Stored and pass `zipalign -c -P 16`. `AVF_WORK` was set to a temporary folder so `avf/out/darwindroid.apk` was not overwritten.

**What was not confirmed**
- Building `libddgpu.so` with the real NDK. The Mac has no NDK. `-Werror` was dropped so that NDK warnings do not stop the build.
- AF_VSOCK `listen`/`accept` in the guest. vsockbench runs the same way, so it is expected to work.
- The whole run on the tablet. The risks:
  - Translation of our AIR on Mali. The phase 0 fixtures passed, but this shader is new. If it is refused, the reason shows in the `DarwinDroidGpu` log and the probe's `render pipeline` line.
  - The licensed stack's shared memory is uncached on Mali (licensed-m2v-0002). The app's write-back compare and readback may be slow.
  - The Z order of the SurfaceView overlay. If it does not show, check the present status (whether it is 0) and the logs. Drawing and comparing do not depend on the overlay.

### Mali fixes for the licensed stack (same day)

- `licensed-m2v-0002-android-mali-floor.patch`: lowers the 87a869f runtime's floor on Android only.
  - What Mali lacks: the `VK_EXT_robustness2` extension, seven features (robustness2's nullDescriptor and robustImageAccess2, bresenhamLines, shaderClipDistance, shaderTessellationAndGeometryPointSize, multiViewport, vertexPipelineStoresAndAtomics), and a memory type that has HOST_VISIBLE|HOST_COHERENT|HOST_CACHED together.
  - None of them is required; the translator already has other forms. Only what is reported gets enabled, and shared memory falls back to HOST_VISIBLE|HOST_COHERENT.
  - One compromise remains. Without nullDescriptor, the texture array in set 1 is not filled with nulls. A program that reads a nil or stale index gets undefined values instead of 0. Metal does not define this case either.
- `licensed-bridge-0003-selftest-full-message.patch`: the full selftest message to stderr (that is, logcat).
- `licensed-bridge-0004-selftest-keeps-registry.patch`: a bug in the upstream selftest. `Ok((device, _registry)) => device` dropped the registry (the device's consumer allocation context) at once, so every pipeline failed with "device has no consumer allocation context". It has nothing to do with Android or Mali. `nmb_device_open` is not affected (`NmbDevice` holds the registry), so the phase 1 server is not affected either.
- With these three, licensed phase 0 passed on Mali: compute wrong 0/1000, render wrong 0/64, QuartzCore kernels ok 41 failed 13, pairs ok 13 failed 8, 532 ms in total.
- The max buffer of 2 GiB is the licensed runtime's limit `MAX_BUFFER_LENGTH = 1 << 31`. It equals Mali's maxStorageBufferRange.

### 1b assessment: why it was not done

- The AdrenoMetal frontend that `AVFRemoteMetal.bundle` would be based on is `NativeBridgeMetalFrontend.mm`, 7966 lines. It has 214 distinct `nmb_*` calls and 36 `@implementation`s (bfb49d4).
- What exposes it as a Metal device is `NativeAdrenoMetalPlugin.mm` (990 lines). It is discovered along IOAcceleratorES → `MetalPluginName` → bundle → an `IOGPUMetalDevice` subclass. That wiring is work on the `avf/metal` (AVFSoftMetal.bundle) and AVFAccelerator side, and 1a did not touch it.
- Implementing only 40 and leaving the rest as logging stubs is possible in itself. But the frontend calls the other 170 or so on every object creation path, so for any Metal program to run, the stubs must return plausible success values. That work plus the plugin wiring is several times the size of 1a.
- Proposal: decide 1b together with the `avf/metal` design. First settle plugin registration (which bundle gets MetalPluginName), then link the frontend against this section's `nmb-remote.c`. The stub's ABI is the bridge header as is, so the frontend needs almost no changes.

### Remaining work

- A tablet run and recording the measurements.
- Third-party notices (`assets/licenses/`): done. See the section "APK third-party notices" below.
- 1b: done. See the section "Phase 1b: Metal API" below.

## APK third-party notices (added 2026-12-06)

**When `libnmb.so` goes into the APK, the notices always go in with it.** The list in the section "Third-party notices the APK must carry" above is gathered from the real files at build time. None of the notice texts was written by hand.

- **WSL** `avf/gpu/nmb/build-android.sh` (`PINS=licensed`) calls `avf/gpu/nmb/collect-licenses.py` at the end. The result is `OUT/licenses/` (default `/opt/darwindroid/gpu-out-licensed/licenses/`).
  - `metal2vulkan/`: the pinned tree's `LICENSE` (the dual-license statement), `LICENSE-LGPL-3.0`, `LICENSE-GPL-3.0`, `LICENSE-GPL-2.0`. Distribution is under LGPL-3.0-or-later.
  - `AdrenoMetal/LICENSE`(MIT).
  - `crates/NAME-VERSION/`: for each crates.io package linked into `libnmb.so`, that crate's LICENSE/COPYING/NOTICE files. The list follows only the root's normal dependencies in `cargo metadata --filter-platform aarch64-linux-android` and leaves out proc-macros.
  - `rust/`: `share/doc/rust/COPYRIGHT-library.html` and `licenses/` from the toolchain used for the build.
  - `ndk/`: the NDK's `sysroot/NOTICE` (bionic crt) and the toolchain `NOTICE` (libunwind, compiler-rt). The paths were checked against the r28c zip listing.
  - `README.txt`: what is in which library under which license, and the crate list. Crates that offer a choice get MIT. `libddgpu.so` is BSD-2-Clause-Patent.
  - `SOURCE-AND-RELINKING.txt`: the LGPL Corresponding Source and how to relink. The two pinned commits, the patches in the order applied (sha256 prefix and location), the lock hash, the toolchain, the NDK, `NMB_RUNTIME_ID`, the rebuild commands, and how to swap in a different `libnmb.so` (`libddgpu.so` loads it by SONAME).
  - If any needed file is missing, the script stops.
  - With `PINS=guest` it writes only `NOT-FOR-DISTRIBUTION.txt` instead of the notices.
- **Mac** When `avf/app/build.sh` adds the libraries, it adds `$GPU_LICENSES` (default `GPU_LIBS/../licenses`) as `assets/licenses/`.
  - If the libraries are there but the notices are not, the build stops.
  - If `NOT-FOR-DISTRIBUTION.txt` is present, it warns.
  - Without the libraries the APK is as before.
- So step 3 of 1a's "Commands, step by step" must now also bring `licenses/`.
  ```sh
  mkdir -p avf/out/gpu-licensed/arm64-v8a       # the two .so files
  cp -R <from WSL: /opt/darwindroid/gpu-out-licensed/licenses> avf/out/gpu-licensed/licenses
  GPU_LIBS=avf/out/gpu-licensed/arm64-v8a avf/app/build.sh
  # → "app: packaged libnmb.so and libddgpu.so from …, notices from …/licenses as assets/licenses/"
  ```
- Confirmed on the Mac: adding the libraries without notices is an error; with notices there are 65 assets and Stored, aligned libraries; without libraries, the same 6 files as before. `collect-licenses.py` produced 65 files from the real pinned trees (metal2vulkan, AdrenoMetal), a `cargo metadata` built from the Mac's crate cache, the Rust docs of the Mac's nightly-2026-11-03, and a fake NDK tree containing only two `NOTICE` files with test sentences. It has not yet been run with the real NDK's `NOTICE` files or in the WSL build.

---

## Work log (2026-12-06 to 12-10, summary)

What follows is the shortened, dated work log from 1b on. Only causes, design decisions, wire format changes, measurements and tablet results are kept; run commands, expected log lines and file lists were removed.
gpNN numbers a test boot (run) on the tablet, and "Task N" numbers a work item. The supporting logs and screenshots are not published.

## Phase 1b: Metal API (2026-12-06)

After 1a (remote C calls) passed on the tablet, the Metal side was built on top of it.

- The guest test tool `avf-metal-probe` draws the same scene as 1a **with the Metal API only**. It uses a library from a metallib made from our AIR, render and compute pipelines, textures, a command queue and buffers, render, compute and blit encoders, and `getBytes`.
- The device comes from a new bundle, `AVFRemoteMetal.bundle`. AdrenoMetal's Metal frontend `NativeBridgeMetalFrontend.mm` (MIT, bfb49d4) is linked against 1a's remote bridge `nmb-remote.c` **without a single line changed**. The app side (wire, `libddgpu.so`) is unchanged from 1a.
- The test tool `dlopen`s the bundle and calls `AVFRemoteMetalCreateDevice()`. Plugin registration (MetalPluginName) is not used, so AVFSoftMetal and the kexts were not touched.
- The device is the frontend's `NativeBridgeMetalDevice`, a class that inherits dynamically from system Metal's `_MTLDevice`; the other objects (NBTexture, NBCommandBuffer and so on) are also the frontend's classes. macOS-DroidVM's `IOGPUMetalDeviceShim.h` and `NativeAdrenoMetalPlugin.mm` are not used (they are needed only for plugin registration, and their provenance is unclear).
- **The library is a metallib.** The frontend's `newLibraryWithData:` passes it to the bridge as a metallib. `split-ll.py` splits 1a's `dd-probe.ll` into one module per function, and `metallib.py` packs the three bitcode modules into a thin metallib container (the documented layout: header, NAME/TYPE/HASH/MDSZ/OFFT/VERS tags in the function table, the LLVM bitcode wrapper; no Apple tools or bytes go in).
  - Each function must be a module that declares only its own entry point. metal2vulkan refuses a module that declares more than one entry point with `Abi(ContainerMismatch)` at pipeline creation. The first metallib was refused for this, and a small check program on the Mac caught it.
- **Stubs**: the frontend calls 214 `nmb_*` (216 by link), of which 63 really work and 153 are stubs. `gen-stubs.py` generates the stubs in C++ from the bridge header at build time. They are in the same translation unit as the header, so a signature mismatch fails the compile.
  - A stub logs its name the first time it is called and returns that type's zero. When an encoder call is refused, the frontend ends that command buffer with an error, so a program that uses an unsupported feature fails visibly rather than going silently wrong.
  - This test calls seven stubs (`device_family_waivers`, `device_answer_selector`, `function_patch_type`, `buffer_hold`/`unhold`, `texture_hold`/`unhold`), and 0 is the right answer for all of them.
- Added to `nmb-remote.c` (no new wire records): `command_buffer_on_scheduled` (always before the completion handler), `_enqueue`, `_wait_scheduled`, `_metal_error_code`, `_keep`, `_uses_buffer`/`_uses_texture`, pipeline creation with options, `queue_new_with_max_command_buffer_count`. Binary archives and linked functions are refused.
- On the Mac the end-to-end test over TCP loopback (`avf/gpu/remote/test/run-metal-host-test.sh`) passes, and the AddressSanitizer, UBSan and ThreadSanitizer builds are clean. The empty command buffer round trip on the Mac is 54 µs for 1a and 70 µs for 1b, so the frontend's share is about 30%.
- Main sources: `avf/gpu/remote/metal/AVFRemoteMetal.mm`, `gen-stubs.py`, `split-ll.py`, `metallib.py`, `avf-metal-probe.m`, `build-metal.sh`.

## 1b tablet results and the slow readback (2026-12-07)

**1b passed on the tablet** (gr51): `PASS`, 0 wrong pixels, the app's hash = the readback's hash, 0 wrong answers in compute and blit, 0 failed objects on the app side, no missing selectors. The only stubs called were the expected seven.

**The two slow numbers (getBytes 1502 ms, first render commit→completion 1599 ms) were caused by the tablet sleeping, not by the protocol.**
- The screen was off and the app held no wake lock, so Android kept suspending and waking the SoC (12 times during a 13.5-second session, 8.95 seconds in all). During a suspend the app, crosvm and the VM all stop, but the guest's clock (the system counter) keeps running.
- Evidence: the `SystemSuspend: write mem+/-` entries in logcat; the 7.2-second gap between the app's `CLOCK_MONOTONIC` session length (6.3 s) and the wall clock (13.5 s); and the guest DroidVMDisplay's "VBL ticks … late (1367~1438 ms)" matching the longest suspend (1.43 seconds).
- Each of the two numbers is one suspend (about 1.43 seconds) + 70-170 ms. A vsock credit problem would repeat a stall for every window; this was a single 1.4-second stall. During the 5.2 seconds awake, the 120 frames ran at 77.3 fps.
- The empty command buffer median of 1303 µs (1a: 642 µs) is not suspend; it comes from the CPU budget while the screen is off (cpuset "moderate") and the frontend's share.

**Fixes**
- The app's `VmService` holds a partial wake lock (`DarwinDroid:vm`) while the VM runs (`WAKE_LOCK` permission). A foreground service alone does not keep the CPU on.
- `ddgpu.c`'s session summary records the time spent suspended (`CLOCK_BOOTTIME` − `CLOCK_MONOTONIC`).
- After the first draw and readback, `avf-metal-probe` measures three more times and reports the best value and the slowest round trip. A single stall then shows as "first value ≫ best" instead of becoming the number.
- The wire and flow control were not changed.

## Phase 1c: as the system device (2026-12-07)

**Our test process gets the remote device through Metal's normal path.** `MTLCreateSystemDefaultDevice` and `MTLCopyAllDevices` give a process that has a flag AVFRemoteMetal's device (the tablet GPU). WindowServer stays on AVFSoftMetal.

```
MTLCreateSystemDefaultDevice() / MTLCopyAllDevices()
  → IOGPU registers AVFAccelerator's MetalPluginName (AVFSoftMetal)
  → -[AVFSoftMetalDevice initWithAcceleratorPort:]
       WindowServer                        → AVFSoftMetal's device (unchanged)
       /var/db/AVFRemoteMetal.<name> found → AVFRemoteMetal.bundle's AVFRemoteMetalSystemDevice (registry id)
       anything else                       → nil (no device, draws with the CPU)
```

- **Flag** `/var/db/AVFRemoteMetal.<name>`: `<name>` is `getprogname()`; the optional contents are `[PORT [SECONDS]]` (the vsock port, default `$AVF_GPU_PORT` or 5100; the time to wait for the app, default 30 seconds). There is one file per process, so a process whose name has no file costs one `access()` and does not open the bundle.
- **`AVFRemoteMetalSystemDevice`**: opens the same device as 1b and answers with the accelerator's registry id as its own. Our code answers the five selectors that Metal's registration calls outside the protocol (`acceleratorPort`, `_setAcceleratorService:`, `acceleratorService`, `_setDeviceWrapper:`, `_deviceWrapper`). There is one device per process.
- **The IOGPUMetalDevice question (clean-room)**: a real driver's device inherits from `IOGPUMetalDevice`, and that base class handles memory, IOSurfaces and submission over the kernel IOGPU connection. A remote device needs no kernel-side work; all it needs is Metal registration and a few selectors that clients send.
  - AVFSoftMetal already solved registration cleanly. `AVFSoftMetalDevice` inherits by name only, uses none of the base class's state, and returns a different object from its initializer. The information needed (one class name, one selector name) came from observation at run time.
  - For a missing selector the frontend logs the name and answers 0/nil, so the process does not die and the name shows up under `missing selectors`. Answers are added starting with those whose meaning is clear.
  - Truly inheriting from `IOGPUMetalDevice` to reuse its methods is not done. It would need the instance layout, and where that information would come from is the problem.
  - Proposal: if AVFSoftMetal also made its subclass at run time with `objc_allocateClassPair` instead of linking against an `IOGPUMetalDevice` stub framework, one more external file dependency would go away.
- `avf-metal-probe -s` tests the device obtained through Metal registration; `-S` tests a device from calling `AVFRemoteMetalSystemDevice` directly, without registration (this tells registration failures from device failures).
- In run gp2 (wake lock and 1c applied, 4 vCPUs, screen off), 1c and measurements M2 to M4 all passed.
- Noted as remaining work: several processes (one process per port → a port pool or broker on the app side), vsock listen from sandboxed processes, pictures visible on screen (a `CAMetalLayer` drawable is an IOSurface texture, so it has to be brought back).

## Two small fixes: the suspended value and the default window (2026-12-07)

**Underflow of the suspended value**: the session summary printed `suspended 18446744073709.6 s`. The difference between two clocks read one after the other was subtracted as an unsigned value. Now it reads MONOTONIC, BOOTTIME, MONOTONIC in that order, compares BOOTTIME with the midpoint, computes in signed µs, and clamps values below 0 to 0.

**The default app → guest flow control window is now 1 MiB (`UG_DEFAULT_WINDOW`).**
- M3 measurement: window 128 KiB 268 MiB/s, window 0 (none) 494 MiB/s, 1 MiB 526 MiB/s. With 128 KiB, every full window waits for an ack round trip (about 150 µs).
- Why 1 MiB and not 0: both exceed the host vsock credit (buf_alloc 256 KiB) and so rely on the AVFVsock kext's CREDIT_UPDATE requests, but with a window the guest's `UG_ACK` packets themselves carry fwd_cnt, so it stays safe even when the kext cannot request credit (the 33rd flow, `avf-vsock-credit=0`, older kexts).
- At first it acked at least every 64 KiB, but in gp5 that dropped readback to 273-276 MiB/s, so it was changed (below, "WS1 part 2").

## WindowServer on the remote device: a step-by-step design (2026-12-07)

A step-by-step design for having WindowServer composite on the app's Mali. The milestones are called **WS1-WS4** so they are not confused with the measurement names M1-M4. The basis is a static reading of macOS 27.2's SkyLight and QuartzCore (symbol names and strings) and the 1b and 1c measurements.

### How SkyLight picks a compositor

- **The switch for Metal compositing is the accelerator port of the first Metal device.** If the value `WSGetDefaultMetalAccelerator` gets from the first device of `MTLCopyAllDevices()` is 0, it is CompositorSW; otherwise `_WSGetCompositorMetal` makes it CompositorMetal. Judging by its use, the value is assumed to be `acceleratorPort` (consistent with "compositor_sw when acceleratorPort is 0" in the macOS-DroidVM README).
- **The compositor is chosen only once in WindowServer's lifetime** (`dispatch_once`). If the app goes away midway, it cannot switch to the CPU; WindowServer must be restarted.
- With no Metal device at all, SkyLight waits 30 seconds for `MTLDeviceWasAddedNotification` and then aborts. On the 1c path the remote device is registered instead of the soft device, so there is only one device and the "first" condition holds by itself.
- With that device CompositorMetal makes a command queue, completion and submission dispatch queues, sampler and depth-stencil states, `SkyLightShaders.air64.metallib` (AIR, so metal2vulkan can take it), and QuartzCore's Metal renderer (`CARenderOGLNew` + Metal callbacks). Most rendering is handed to QuartzCore by `___MetalCompositeLayer_block_invoke` through `CARenderOGLRender` and others.
- Note for the glass work: the menu bar's desktop capture looks at other conditions besides `_WSMetalCompositorEnabled`, so what actually blocks the capture under CompositorSW may be one of the other conditions (see [glass-parity-summary.md](glass-parity-summary.md)).

### What the Metal compositor calls

- **SkyLight**: `MTLCopyAllDevices` in several places, shared events (between client render contexts and WindowServer, and on the display side), MPS (`MPSSupportsMTLDevice`, `MPSImageIntegral`, `MPSImageScreenTelemetry`). Direct IOAccelerator calls such as `IOAccelCreateSurface` are only on the OpenGL surface path, which ordinary apps drawing with CA do not take. WindowServer itself does not use `CAMetalLayer`.
- **QuartzCore (`CA::OGL::MetalContext`)**: the shaders of `default.metallib` are **specialized with function constants** at run time (`fc_base_color`, `fc_texcoord_count%d`, `fc_vertex_layout` and others). **A pipeline failure is fatal**: WindowServer dies through `abort_with_payload`. IOSurfaces become textures through `create_surface_from_iosurface`. It also uses heaps, shared events, memoryless textures and tile pipelines (only on Apple GPU families, decided by `supportsFamily`), compute blur, mipmaps, texture reinterpretation, textures on buffers, and Core Image.

**Of the 163 stubs, what WS1 really needs**: function constants (specialization), IOSurface textures, samplers, depth-stencil, scissor, raster and blend state, indexed draws, texture views, blit texture copies, events and fences (the app has one queue and executes in order, so fences are only marked). Heaps will be judged from the WS1a logs. Cross-process shared events, textures on buffers, linear textures and mipmaps are WS2-WS3; binary archives, tile, memoryless, tessellation and diagnostic instrumentation stay refused. For MPS and Core Image the problem is not bridge stubs but those frameworks' own shaders (a WS3 risk).

### The final frame and IOSurfaces

| | WS1: read back (to the GOP) | WS2: the app shows it directly on an Android Surface |
|---|---|---|
| Flow | CA draws on the app's Mali → `getBytes` of the changed rectangle into the guest IOSurface → DroidVMDisplay `requestCopy` (GOP) → AVFDisplayLink tiles → app | CA draws → `PRESENT` record → the app blits that texture to the Surface, overlays the cursor and presents |
| Full frame (1280x800 BGRA, 4 MB) | readback 7.4 ms (526 MiB/s) + DroidVMDisplay copy about 6.7 ms + the same bytes again as tiles | 0 pixels, a record of a few tens of bytes |
| Size | Small | Large (hooks, kext patches, cursor records, the app's switching) |

- **Decision**: WS1 reads back; from WS2 on, frames are shown directly. Readback is kept for capture surfaces that other processes read with the CPU, for when there is no Surface, and for the moment of switching.
- **For IOSurfaces there is only copying.** GenieZone does not allow run-time memslots, so shared memory, virtio-gpu blobs and host-pointer import are all ruled out. The gain comes from sending less: what the GPU made (framebuffers, intermediate results, blur mips) stays in the app, and only what the CPU changed is picked by seed and tile hash and uploaded.
- Bandwidth estimate: a Safari window's first appearance 3.43 MB ≈ 10.5 ms, 20-40 MB once right after login, typing tiles 0.3% of the channel, and with direct display a window drag is only commands, 0.6-1.8 MB/s. **Uploading window contents is not a bandwidth problem; getting the result back every frame is, and direct display removes that.**

### How WindowServer gets the device

- Giving the device while leaving the port at 0 would keep compositing on the CPU, so that is not done. Answering a nonzero port gives CompositorMetal, with these risks:
  - One pipeline that hits a stub aborts WindowServer (end of the login session).
  - If the app disconnects, every CB fails and the screen freezes. Remedy: on losing the connection, end WindowServer so that launchd restarts it, and fall back to the soft device if the app is not there. The GPU server lives in VmService, not in the Activity.
  - AVFSoftMetal's `CARenderOGLRender` wrapper (the backdrop assert workaround, memo) is called on the Metal path too, so with the remote device it only passes through. The CompositorSW vtable hooks are not called on the Metal path.
  - Pipeline compiles for the first frame (tens to 200) may take a few seconds.
- **Flag and fallback**: it turns on only with both the file `/var/db/AVFRemoteMetal.WindowServer` and the boot argument `avf-gpu-ws=1|2` (the boot argument can be changed from the app, so if the desktop does not come up it can be reverted without fixing the disk). Default wait 10 seconds; if the app does not come, nil → soft device (port 0) → CompositorSW.
- **Crash guard**: choosing the remote device creates a `.trying` file, which is deleted once it survives. If the file is still there at start, the last attempt died, so this time it goes to the soft device. One death costs one attempt.

### Milestones

| | WS1 first GPU-composited frame | WS2 whole desktop | WS3 glass | WS4 drag at 30 fps or more |
|---|---|---|---|---|
| Flag | `avf-gpu-ws=1` | `avf-gpu-ws=2` | `avf-gpu-ws=2` | `avf-gpu-ws=2` + statistics |
| Content | Port answer, crash guard, WS1 stubs, IOSurface upload and render target readback, AVFSoftMetal pass-through | Remaining stubs, tile hash upload, `PRESENT`, DroidVMDisplay remote mode, cursor and mode records, gpuserver into VmService | Backdrops and blur, MPS refusal path, fp16 precision, framebuffer fetch | App-side pipeline cache, VBL 60 Hz, encoding cost |
| Risks | Function constants, CA abort, first-frame compiles, watchdog | Swap pacing, app lifetime, cross-process shared events | Liquid Glass shaders (subgroup 16 vs 32, fetch), MPS and Core Image shaders | Frame pacing, Mali compile stutter |

- WS1 is split in two. **WS1a**: a test tool runs CA's same Metal renderer on the remote device through the public API `CARenderer` and lists what is needed (WindowServer is not touched). **WS1b**: WindowServer.
- The app-side caches (translated shaders, pipelines) derive from Apple shaders, so they stay on the device only and never go into the repository or the APK.

## WS1a: CARenderer census (2026-12-07)

`avf-ca-census` (`avf/gpu/remote/metal/avf-ca-census.m`) is a tool that runs CA's Metal renderer on the remote device, without touching WindowServer, and lists what WS1 needs.

- It gets the remote device through the 1c path, draws a small layer tree (solid color, image, rounded corners and shadow, backdrop blur, filter blur, text) with `+[CARenderer rendererWithMTLTexture:options:]`, and checks 14 things with getBytes. The reference run on the Mac's own Metal (`-m`) gets 14/14.
- CA aborts on the first pipeline failure, so the renderer runs in a child process and the parent reports. The parent collects the stubs passed through, missing selectors, CA's messages and the refusal lines of the frontend's pipeline journal (for specializations, the function name and all constants) and prints them under `---- census ----`.
- **Findings (Mac, remote device + test mock bridge)**
  1. The device answers were stubs, so the frontend did not install `supportsFamily:` and others, and CA reached the base class's implementation and died with SIGSEGV. New records `UG_DEVICE_ANSWERS` (25, the full list of answers without arguments) and `UG_DEVICE_ANSWER` (26, answers with arguments, once per (selector, argument)) forward the answers of the app's libnmb.so.
  2. QuartzCore's `default.metallib` is a 154 MiB fat file (one AIR slice and 18 binaries, one per Apple GPU), so it hit the wire limit. The guest now sends only the AIR slice (about 1.6 MiB), and `UG_MAX_RECORD` was raised to 512 MiB.
  3. The next stop is function specialization. At `fixed_frag_lph_cpf` (60 constants), `nmb_function_new_specialized` is a stub, so CA logs "Metal failed to specialize fragment function" and aborts.
  4. With `nmb_depth_stencil_new`, `nmb_binary_archive_new` (only a cache, so 0 is the right answer) and `nmb_device_linear_bytes_per_row` refused, CA carried on.
- In CARenderer's texture, row 0 is the bottom of the layer tree (as in GL).
- Planned order: function constants → depth-stencil and `linear_bytes_per_row` → the missing fields of render pipelines (vertex descriptor) → samplers, scissor, indexed draws → IOSurface textures → texture views, blit texture copies, shared events. After each fix, the Mac and tablet census shows the next stop.

## WS1 part 2: from function constants to the first frame (2026-12-07)

In run gp5 the tablet census stopped at the same place as on the Mac (the `fixed_frag_lph_cpf` specialization, SIGABRT, 0 frames).

- **New wire records**: `UG_OBJECT_CALL` (5, an object call without a reply, for example the name of a specialized function), `UG_TEXTURE_VIEW_NEW` (17), `UG_DEVICE_CALL` (19, for example `linear_bytes_per_row`; the guest remembers 64 answers), `UG_FUNCTION_SPECIALIZED` (27, library, method and constant array → function kind), `UG_DEPTH_STENCIL_NEW` (28), `UG_SAMPLER_NEW` (29), `UG_ENC_CALL` (47, 16 small encoder commands without a record of their own: set_sampler, set_depth_stencil, set_scissor, set_raster, draw_indexed, set_buffer_offset, copy_texture, buffer_to_texture, texture_to_buffer, generate_mipmaps and others). `UG_RENDER_PIPELINE_NEW` (22) now carries a vertex descriptor.
- **Progress of the Mac census**: after function constants and the rest were added, specialization worked, but the `nmb_function_set_specialized_name` stub returned false and the frontend dropped the function → with `UG_OBJECT_CALL` added, **CA drew 2 frames on the remote device** (9 specializations, 11 render pipelines, no refusals, `WS1 needs: none`). 184 encoder calls over the two frames (set_sampler 39, set_scissor 32, draw_indexed 56, set_buffer_offset 57). The mock cannot run shaders, so pixel checks mean something only on the tablet. IOSurface textures did not come up on the CARenderer path (they will on the WindowServer side).
- **Framebuffer fetch stays YES.** CA's `fc_framebuffer_fetch` is decided by a single device answer, `isFramebufferReadSupported`. libnmb.so answers 1 unconditionally, and Mali has the extensions needed (`VK_EXT/ARM_rasterization_order_attachment_access`, `VK_KHR_dynamic_rendering_local_read`, `VK_EXT_shader_tile_image`). For A/B tests there is a guest-side switch, `AVF_GPU_FRAMEBUFFER_FETCH=0|1`.
- **"what QuartzCore said: none"**: in the guest, `OS_ACTIVITY_DT_MODE=1` does not send os_log to stderr. Now the child's SIGABRT handler reads the Metal and QuartzCore entries from its own process's unified log through OSLogStore.
- **"device after 15.3 s"**: mostly taken to be the time for the guest to start the census and listen (process start and framework loading). nmb-remote now prints "process start to listen" and "listen to app connection" separately.

**Readback did not get faster even with a 1 MiB window because of our ack interval.**

| Run | ack interval | best getBytes |
|---|---|---|
| M3, window 0 | None | 494 MiB/s |
| M3, window 1 MiB | 512 KiB (half the window) | 526 MiB/s |
| M3, window 128 KiB | 64 KiB | 268 MiB/s |
| gp5, window 1 MiB (64 KiB cap) | 64 KiB | 273-276 MiB/s |

- Each `UG_ACK` is one `write()` in the guest; it goes through the XNU vsock domain lock and a virtqueue notification and contends with receiving on the same socket.
- **Fix** (guest only): ack every half window (more often with `AVF_GPU_ACK=<bytes>`). **Stall ack**: with 64 KiB or more unacked, set `SO_RCVTIMEO` to 2 ms, and if a read times out, ack what has been read so far. Even when the kext cannot request credit this does not stall; it only slows by 2 ms per 256 KiB. The number of acks in the Mac 1a test fell from 224 to 31.

## WS1 part 3: the backdrop cause, no-copy, ENOBUFS, frame times, dry run (2026-12-07)

The gp7 tablet census passed 13 of 14; the one failure was `check backdrop blur: step 255, mean 126`.

**The backdrop failure was caused not by the remote GPU but by QuartzCore's user default `CADisableBackdrops`.**
- The tablet had 8 of the Mac's 11 pipelines, and the three missing were all backdrop ones. libnmb did not draw wrongly; CA did not draw the backdrop at all.
- On the Mac, matching the tablet's GPU family, framebuffer fetch and slow pipeline creation still produced the backdrop pass. It was confirmed that QuartzCore's `CABackdropLayer` reads `CADisableBackdrops` from `NSUserDefaults` and turns off backdrops in render layers. With this value set on the Mac, the remote census made the same 8 as the tablet, and the Mac GPU reference run failed the same way, with `step 255, mean 126`.
- Why the guest has this value (assumed): it was once set to avoid the CPU renderer's backdrop assert and stayed in the disk image.
- The census now says in one line which domain holds the value, and runs the renderer with `-CADisableBackdrops NO` (the argument domain, not written to disk). `-B` leaves the system value as it is.

**`nmb_buffer_new_no_copy_releasing` implemented** (guest only): the caller's memory is used directly as `contents`. Each buffer has a hold count (1 at creation, +1 at each commit of a CB that uses the buffer, −1 at each completion); at 0 the release callback is called on the callback thread. What the GPU wrote comes back to the caller's memory through write-back. Test `n` was added to the 1a probe.

**ENOBUFS now means wait, not fail.**
- The AVFVsock kext returns ENOBUFS when its TX slots (32) and queue (128) are full, and XNU reports even a partly sent write as a whole failure. One `sosend` is at most 64 KiB, and the kext accepts or refuses a message whole.
- `write_all` writes at most 64 KiB at a time, so on ENOBUFS or EAGAIN that whole piece did not go and it is safe to write it again. It waits from 50 µs, doubling up to 5 ms, and fails after more than 10 s in total.
- (Corrected 2026-12-08) This alone was not enough. XNU vsock sets the high-water mark of `so_snd` to the peer's credit, so even a 64 KiB piece can be split in two. Writes are now also cut to the socket's free space (the "gp43 results" section below).

**Frame times**: census frame 1 takes 4-5.5 s, of which one pipeline takes 3.2-3.7 s. Frame 2's 56-102 ms is the time to make one pipeline that CA first uses then. Pipeline creation in the guest is a round trip that needs the reflection reply, and the app executes records in order, so even if sent asynchronously the next record queues behind the compile. The right answer is a persistent cache on the app side; the app now writes libnmb's cache statistics (`shader cache: … hits, … misses`) at the end of a session.

**WindowServer milestone 1, step 1: dry run** (`avf-gpu-ws=dry`)
- Compositing is not changed. It only checks whether WindowServer (user `_windowserver`, early in boot) reaches the app over vsock, whether the wait does not delay login, whether it falls back when the app is absent, and whether the crash guard file is written.
- On its own thread it waits for the app, then does 20 pings and a clear and readback of a 64x64 texture, and disconnects. The crash guard file is `/tmp/AVFRemoteMetal.WindowServer.trying` (`_windowserver` cannot write to `/var/db`).
- The AVFSoftMetal side is a separate patch that adds 14 lines to `-initWithAcceleratorPort:` (`avf/gpu/remote/metal/avfsoftmetal-ws1-dry.patch`). A Mac test (`avf/gpu/remote/test/ws-dry.c`) checked four cases: off, no app, app present (ping median 0.09 ms, readback 0.4 ms), and a leftover `.trying`.
- Debug switch `AVF_GPU_TRACE=1`: the remote bridge writes one line per record it sends (texture, pipeline, encoder attachment, draw, commit).

## WS1 part 4: WindowServer's vsock EPERM and kernel patch 0005, linear textures, shader cache (2026-12-07)

In the tablet run of WS1 part 3 (gp10), the census (14/14, backdrop included) and no-copy passed. But the WindowServer dry run ended both times with
`nmb-remote: socket: Operation not permitted` (the fallback to AVFSoftMetal was correct), `nmb_texture_new_linear` remained in the census,
and the app log had no shader cache line.

### The cause of EPERM: WindowServer's sandbox

- Right at start, WindowServer changes its effective uid to `_windowserver` (uid 88) and immediately enters the `com.apple.WindowServer` sandbox profile.
  The Metal plugin (AVFSoftMetal and the AVFRemoteMetal it `dlopen`s) is always called after that, so there is no point at which to create the socket before the sandbox.
- The profile is `(deny default)` and has no rule allowing AF_VSOCK sockets. The same bridge works as root (probe, census) because there is no sandbox there.
- In XNU's vsock code the only place where `socket()` returns EPERM is the entitlement check for the private protocol, and the bridge uses protocol 0.
  So this EPERM comes from the MAC socket check (`mac_socket_check_create`), that is, from Sandbox.kext's system-socket rule.
- This conclusion came from a static reading of WindowServer on a macOS 26 Mac and of the public XNU source (nothing was copied).

**Choosing the fix**

| Approach | Verdict |
|---|---|
| Create the socket before the sandbox | Impossible. The plugin is called after the sandbox |
| A root helper passes the fd | The profile allows no rendezvous (a fixed mach-lookup list, no unix socket rule) |
| sandbox extension | The profile has no network or mach extension classes |
| Change the profile | It is an Apple file on the sealed system volume. It would also break the project rule of not shipping Apple material |
| IOKit proxy (open a user client named `IOAccel…` and have a kext relay vsock) | The profile allows it, but it needs a new kext and protocol, and is large |
| **Kernel: AF_VSOCK, uid 88, `avf-gpu-ws` in the MAC socket check** | **Adopted.** 62 lines in one file (`security/mac_socket.c`), switched on and off by a boot argument |

**Patch 0005** (`avf/patches/xnu-12377/0005-mac-AF_VSOCK-for-_windowserver-past-the-socket-check.patch`)
- It skips the MAC socket check only when the domain is `PF_VSOCK`, the boot argument `avf-gpu-ws` is present and not 0, and the effective uid is 88.
  It applies to `mac_socket_check_create` and the other 12 socket checks (accept, bind, connect, listen, send, receive, setsockopt and so on).
- Other sockets, other processes and boots without the boot argument are unchanged. This exception skips every MAC policy for that socket, so it is kept as a development flag.
- `mac_socket.c` is the same file in all six public xnu-12377 tags, and the k27 tree does not modify it.
- On failure (a kernel without the patch, no boot argument) the dry run ends as now and WindowServer stays on AVFSoftMetal. The socket error line now names the cause (sandbox, 0005, `avf-gpu-ws`).

### Linear textures and textures on buffers

- `newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:` (the guest CA calls it once in the first frame) and `newTextureWithDescriptor:offset:bytesPerRow:`
  (also used by the frontend to import IOSurfaces without planes) make textures on a buffer's bytes. There is no shared memory, so the texture's bytes travel like the buffer's pages.
- Wire: `UG_TEXTURE_BUFFER_NEW = 18`, `struct ug_texture_on_buffer` (152 bytes: buffer id, kind `UG_ON_BUFFER`/`_SURFACE`/`_LINEAR`, offset, bytes per row,
  bytes per image, texture descriptor 15 x u64). `UG_TEXTURE_REPLACE` on a texture on a buffer carries a seq and gets a reply. The wire version stays 1, and an old APK refuses with `unknown op 18`.
- Guest (`nmb-remote.c`): textures and views hold their buffer, and every place that uses the texture (attachment, resolve, `setTexture`, copies, mipmaps, `useResource`)
  adds that buffer to the command buffer (`texture_track`). So commit sends the pages the guest changed, and at completion the pages the GPU wrote come back.
  `replaceRegion` waits for the reply, per Metal's semantics (it must be done when it returns), and the app sends back the changed pages whole after the replace (`UG_BUFFER_DATA`) before replying.
- Probe test `l` (default list `cknlrubp`) checks five cases (buffer → texture, commit upload, write-back, replace, after the buffer is released). In mutation tests that remove the tracking and the sync, all 2,048 pixels are wrong in each case.

### Shader cache

- Why the line was missing: in the pinned AdrenoMetal's libnmb (runtime v2), `nmb_device_shader_cache_stats` always answers with a failure ("runtime-v1 statistics schema is unavailable").
- The same information is in `nmb_device_runtime_metrics` (32 words: 10 pipeline count, 11 their time, 12 lowering count, 13 cache reads, 14 bytes written to the cache, 15 dropped writes), but
  libnmb returns it only with `SHENG_DIAG=1`. `SHENG_DIAG` also turns on tracing and allocation logging, so it is not on by default.
- The app always writes one line at the end of a session: the counters if there are any, otherwise a note saying so, and the size of the cache directory (`files/nmb-cache`) at device open and now.
- The cache is already working. gp10's first frame:

| Run (gp10) | Frame 1 | Round trips | Of which pipelines |
|---|---|---|---|
| backdrop | 889.2 ms | 23, 362.1 ms | 10, 262.3 ms (average 26 ms) |
| `-B` | 169.6 ms | 19, 59.6 ms | 8, 16.5 ms (average 2 ms) |
| Rerun | 383.6 ms | 24, 333.6 ms | 11, 140.7 ms |

- Before the cache, frame 1 was 5,558 ms, and one shadow shader took 3.2-3.7 s. Of the 889 ms, the roughly 530 ms outside round trips is first-frame preparation on the guest side.

### Plan for milestone 1, step 2 (`avf-gpu-ws=1`)

Planned for after the dry run passes: a gate (connect, ping, readback, a short wait); the remote device answers a nonzero `acceleratorPort` so that CompositorMetal is chosen;
window IOSurfaces imported through no-copy buffers and `nmb_texture_new_on_buffer` (changed pages only); the composited frame read back into the display surface (measured readback about 500 MiB/s);
and later direct present to the app overlay (WS2).

## WS1 part 5: the first piece of `avf-gpu-ws=1`, purge, the first frame's 3.1 s (2026-12-07)

The dry run passed in gp12 (connected to the app at 1.8 s, ping median 2.95 ms, clear and readback 153.6 ms). The linear texture test also passed, and the census was 14/14.
This time step 2 was implemented behind a flag, as the smallest testable piece.

### Summary

- **`avf-gpu-ws=1`**: when the flag file (`/var/db/AVFRemoteMetal.WindowServer`: port, wait SECONDS, TRIAL), this boot argument and a passed gate are all there, WindowServer composites on the tablet GPU. If any is missing, it is AVFSoftMetal as now.
- **Gate**: runs on a separate thread when Metal registers WindowServer's device (inside SkyLight's `MTLCopyAllDevicesWithObserver`; in gp12, 33 s after start).
  SkyLight chooses the compositor only once (`WSGetDefaultMetalAccelerator`), so everything that can be checked is checked before answering.
  - Checks: open the very frontend device WindowServer will use (waiting SECONDS for the app, default 3 s), 20 pings, an IOSurface round trip.
    The IOSurface round trip imports two 64x64 BGRA surfaces through no-copy buffers and `nmb_texture_new_on_buffer`, has the GPU copy a CPU pattern, and has the CPU read the result directly. This is the same path by which a composited frame reaches the display surface.
  - The whole takes no more than SECONDS + 5 s. On timeout the thread is abandoned and nil (AVFSoftMetal) is answered.
  - On a pass, the device gets the IOGPU answers attached (`iogpu::install`: `acceleratorPort` as AVFAccelerator's port, queue priorities, `userDictionary`, protocol conformance, IOGPU selector stubs)
    and is returned. SkyLight then chooses CompositorMetal. The shim is AdrenoMetal's `IOGPUMetalDeviceShim.h` (BSD-2-Clause-Patent), and the port is found by registry ID.
  - CA is told not to compress framebuffers and IOSurfaces (`CA_DISABLE_FRAMEBUFFER_COMPRESSION=1`, `CAEnableFramebufferCompression`/`CAEnableIOSurfaceCompression` NO).
    The frontend imports only plain rows. The NO values are set with `registerDefaults:` so they apply only in this process (nothing is left in the settings domains on disk).
  - Every call to the app waits at most 30 s and then ends as a refusal.
- **What the gate found on its first run**: `nmb_command_buffer_native_presentation` was a stub, so the frontend refused every CB that writes an IOSurface.
  On a system running natively on the tablet, the runtime stamps a display fence after driver submission, but here the app's write-back (`UG_BUFFER_DATA`) arrives before `UG_CB_DONE` in the same stream,
  so there is nothing to do. The remote bridge answers true. The two seed functions on the same path (`nmb_buffer_set_surface_seed_source`, `nmb_texture_set_surface_seed`) are used only for optimization, so 0 and ignoring them are correct.
- **Purge**: the remote bridge does not send purgeable state to the app, so the app's objects stay NonVolatile and the guest copies are not discarded either. So
  answering 0 for `nmb_device_purge_pending` and `nmb_device_purge` is correct. `setPurgeableState:` keeps a state per object and answers as Metal does (the state before the call; KeepCurrent is a query).
  gen-stubs now reports 230 / 108 real / 122 stubs.

### Watchdog: WindowServer must not stay frozen

A WindowServer that has taken the device has no way back to the CPU compositor within that process. So a thread checks `nmb_remote_health` every second (connection, pending CBs and the age of the oldest,
when the app last sent, counts of completed and failed CBs), and under the conditions below writes the reason into the crash guard file and calls `abort()`. The crash guard file stays in place as long as the remote device composites, so
however WindowServer ends, the next WindowServer logs the reason and comes up on AVFSoftMetal (the start after that tries again).

| Case | What ends it | Time taken |
|---|---|---|
| App absent or late | Gate time limit → nil | SECONDS (3 s), at most SECONDS + 5 s |
| IOSurface round trip wrong | Gate → nil | Immediately |
| App exit, vsock disconnect | Watchdog | Within 1 s |
| App hangs while connected | Watchdog: a CB pending over 20 s and the app silent for 10 s | About 20 s |
| Tablet GPU lost | Watchdog: 10 or more failures and 0 completions in 10 s | About 10 s |
| CA or SkyLight abort | WindowServer dies by itself → leftover file | Immediately |
| Everything answers but the screen is black or wrong; WindowServer's own deadlock | TRIAL (default 180 s, 0 means no limit) | TRIAL |

Ending WindowServer also ends the login session. The TRIAL exit is only a mechanism for returning unattended runs to AVFSoftMetal, not a failure.
Status lines (at 5, 15, 30, 60 s, then every minute) report CB counts, traffic in both directions (changed pages and write-back separately), round trips and pipelines, and surface imports.

### The first frame's 3.1 s

| | First census (first after boot) | Second census (same boot, new process) |
|---|---|---|
| frame 1 | 3611.8 ms | 248.7 ms |
| Round trips (of which 11 pipelines) | 499.2 ms (296.3 ms) | 115.7 ms (38.7 ms) |
| GPU, app | 4.0 ms, 28.3 ms | 3.5 ms, 24.5 ms |
| Sent | 477 records, 0.48 MiB | 425 records, 0.48 MiB |
| Time outside round trips | About 3,110 ms | About 130 ms |

- Both runs sent the same work, and the library transfer is not inside frame 1 (the 1.6 MiB QuartzCore AIR slice already went when the renderer was created).
- Each process does the same work, so the difference of about 3.0 s lies in state that outlives the process: the guest's file cache and daemons (fontd, cfprefsd and others).
  In frame 1 CA draws a text layer for the first time, and the CA Metal renderer code in the dyld shared cache is read for the first time since boot (WindowServer is on the software path until then).
- The census now prints the process's own `getrusage` line (CPU, disk page faults, block reads, waits and preemptions) to tell disk from CPU.

### The AVFSoftMetal side

`avf/gpu/remote/metal/avfsoftmetal-ws1-step2.patch` (+19, -5 lines): when the remote device composites, it sets `gRemoteCompositing`. Without the app it falls back to this device, so all hooks are still installed,
and the SkyLight → QuartzCore wrappers that are also called on the Metal path (backdrop finalizer, memo/glass, the drag fix) pass the call straight through. Window shadows off (debug option 0x4000, turned on with `/var/db/AVFSoftMetal.shadows`) and
CA option 11 stay as they are in the first piece.

**Remaining risks**: whether SkyLight actually chooses CompositorMetal (an assumption from static analysis), what else CompositorMetal wants from the remote device (shared events, MPS and so on),
whether WindowServer hands over the framebuffer after CB completion, and the memory cost of one more same-size shadow in the guest for every surface import.

## WS1 part 6: gp14's SIGBUS (write-back into read-only pages), display order, heaps, the first frame's wait (2026-12-07)

What was read from gp14 (part 5's first piece, `avf-gpu-ws=1`, flag `5100 3 180`) and fixed. The gate passed at 1.1 s and CompositorMetal was chosen, but
WindowServer died of SIGBUS 8.2 s later.

- **The cause of the SIGBUS**: the reader thread memmoved the app's write-back into a no-copy buffer whose pages CoreAnimation had made read-only (r--/r--, VM tag 51
  `VM_MEMORY_LAYERKIT`). QuartzCore fills image bytes, lowers the protection with `vm_protect`, and makes buffers and textures on that memory
  (the same pattern in the CA functions that render or copy images). The app sends back every page whose bytes changed on its side, so even a buffer the GPU only read comes back if the app-side copy changed
  (candidate: the synchronized-copy form runtime v2 uses for textures on buffers; unconfirmed).
- **Fix 1, write-back only into writable pages**: a `UG_BUFFER_DATA` bound for a no-copy buffer checks `VM_PROT_WRITE` per region with `mach_vm_region` and writes only those parts.
  For skipped parts the shadow still takes the app's bytes, so the next commit sends the guest's real bytes to the app again. Skips are counted, and the first 8 are reported in a line with the last texture on the buffer (size, format, kind).
  The new probe test `o` dies with the same SIGBUS (exit code 138) on the code before the fix and passes after it.
- **The "black screen" was not the GPU period**: both snapshots were taken after the GPU session ended. In the 8.2 s period one frame was composited (write-back of about 3.9 MiB after 5 s =
  one 1280x800 BGRA frame). The next WindowServer saw the guard and came up on AVFSoftMetal, and because the session had ended, the login window appeared.
- **Fix 2, display order (`present_after_write_back`)**: SkyLight swaps after `commitAndWaitUntilSubmitted` (commit and waitUntilScheduled),
  and DroidVMDisplay takes the surface's guest pages when it receives the swap (without waiting for the GPU). But in nmb-remote "scheduled" meant the moment the commit record went out,
  so the swap could come before the write-back. Now in WindowServer, `wait_scheduled` on a CB marked with `nmb_command_buffer_native_presentation`
  waits until completion (the write-back has arrived), at most 30 s. The price is that the compositing thread waits the GPU time plus the write-back time every frame; the status line reports the count, average and worst.
- **`nmb_heap_new` is not needed**: when QuartzCore's MetalContext cannot get a texture from the surface heap, it makes one from the device. So heaps are not implemented,
  and the call was changed to a refusal that states the reason.
- **From stubs to answers**: `nmb_buffer_hold`/`nmb_texture_hold` return false ("never discarded"), unhold does nothing, `nmb_buffer_set_surface_seed_source` returns true and marks the surface
  (commit compares pages directly, so the seed is not needed), `nmb_function_patch_type` returns 0 (tessellation is not forwarded). gen-stubs is 230 / 116 / 114.
- **The first census's 4 s frame 1**: mostly disk page-ins right after login.

| | First census (first GPU user of this boot) | Second |
|---|---|---|
| Creating the CARenderer | 12,043 ms, page-ins 743 | 94 ms, page-ins 6 |
| frame 1 | 4,070.5 ms | 493.0 ms |
| Of which round trips | 24, 736.3 ms (11 pipelines, 193.3 ms) | 23, 108.8 ms |
| This process's CPU | 161.4 ms | 163.3 ms |
| page-ins (disk) | 202 | 1 |

  About 16 ms per page-in, the same rate as when creating the renderer (12.0 s for 743). It is the cost of first reading the code pages of the QuartzCore and Metal paths
  while the disk (virtio-blk on the tablet's storage) is busy right after login, not a cost of the app or the GPU. The first frames of GPU compositing pay the same cost.
- Test tools: `run-host-test.sh` was fixed to actually read `SAN` (the earlier "with ASan" runs did not get the flags).

## WS1 part 7: planned ends as exit, a command buffer time split, write-back by surface name, the pipeline cache (2026-12-07)

In gp16 (part 6), WindowServer composited on Mali for 180 s, the real Liquid Glass of Control Center and the Dock appeared on screen, and there was no SIGBUS.

**What gp16 showed**

| Interval (from session start) | CB | GPU | App | write-back | Round trips (pipelines) |
|---|---|---|---|---|---|
| 0–5 s | 2 | 3 ms | 114 ms | 0.16 MiB | 52, 460 ms (6, 105 ms) |
| 5–15 s | 14 | 28 ms | 751 ms | 12.65 MiB | 13, 437 ms (7, 324 ms) |
| 15–30 s | 22 | 11 ms | 1572 ms | 1.22 MiB | 11, 512 ms (5, 215 ms) |
| 30–60 s | 34 | 91 ms | 3114 ms | 23.30 MiB | 97, 5440 ms (52) |
| 60–120 s | 31 | 226 ms | 4104 ms | 55.72 MiB | 42, 1963 ms (23) |

- 44 frames reached the screen during the 127 s GPU period (28 during the 37 s of opening and closing Control Center). After the return to CPU compositing there were 178 in about 57 s.
- 48 presentations, average 57.4 ms, worst 145.2 ms. A CB's app time averages 90–130 ms while the GPU takes 3–7 ms, and at the tablet's readback rate of 270–526 MiB/s the 1.8 MiB write-back per CB is 4–7 ms.
  Where the rest went was unknown.
- There were 93 pipelines, 4.0 s in total (76 of them 10 ms or more, the slowest 228.4 ms). That still does not explain why the Dock first appeared only at +150 s.
- The `abort()` at the end of TRIAL produced a crash report and a "WindowServer quit unexpectedly" dialog at the next login. The fallback itself worked as designed.

**Changes**
- **Planned ends are `_exit(75)` (EX_TEMPFAIL)**: the end of TRIAL, app disconnection, and the GPU failing every CB. No crash report is produced. `abort()` is kept only for hangs
  (a CB pending 20 s and the app silent for 10 s), to get every thread's stack. launchd restarts WindowServer regardless of the exit code (when loginwindow looks up the Mach service again).
- **The 3 refused CBs were MPS**: `computeCommandEncoderWithDispatchType:` was a stub. Now `nmb_compute_encoder_with_dispatch` uses the app's serial compute encoder
  (serial execution is one of the orders a concurrent encoder allows). `nmb_texture_allocated_size` and `nmb_device_heap_texture_size_and_align` answer an estimate without a round trip
  (all mips and slices summed at bytes per pixel, rounded up to 16 KiB). gen-stubs 230 / 119 / 111.
- **CB time split**: `UG_CB_DONE` appends a `struct ug_cb_split` after the error string: executor wait (queued), the `nmb_command_buffer_commit` call (commit), from then to completion (run),
  write-back, bytes compared and bytes sent, and the number of buffers kept in the app. The wire version stays 1, and old guests skip what follows the string.
- **Write-back totals by surface name**: WindowServer names its IOSurfaces with `kIOSurfaceName`. nmb-remote queries the name, ID, size and format on every import and counts, per name,
  imports and write-back bytes. Part 6's guess "largest surface = framebuffer" was wrong (the 6684 KiB surface never received a write-back).
- **Write-back narrowing experiment (`wbonly=TEXT`, the flag's fourth field)**: surfaces whose name does not contain TEXT keep the GPU-written bytes in the app (new call 2 of `UG_OBJECT_CALL`, `UG_OBJECT_KEEP`).
  The app neither compares nor sends that buffer; pages the guest writes still go to the app and overwrite the whole page. An old app refuses this call, and write-back is as before. Off by default.
- Every 5 s one line reports the presentation count, app time per CB, presentation wait and write-back MiB.

**Which surfaces need their bytes back**
- The display framebuffer does. At this stage the screen is not the app showing Mali's result directly; DroidVMDisplay hands over the swap's IOSurface and
  virtio-gpu blits those guest pages into the app window. To remove this round trip (Mali → app → vsock → guest → virtio-gpu → app window) the app must draw the framebuffer
  itself (overlay present, later WS2).
- The rest (CA's intermediate surfaces) are read again by the GPU too, so they probably do not need their bytes back. Only CPU readers (screenshots, window snapshots) would see stale bytes.

**The pipeline cache is used across sessions**: the cache directory `files/nmb-cache` survives app restarts and APK reinstalls that keep data. In gp16 it had 54 files (2.0 MiB) at device open
and 204 (4.2 MiB) at the end. The app prints `pipelines this session: N made in X s, K of them 10 ms or more` at the end of a session. If only `libddgpu.so` is replaced without rebuilding libnmb,
the runtime ID stays the same and the cache entries still match.

## WS1 part 8: extended-range formats (BGR10_XR, BGRA10_XR, 552–555) as RGBA16Float in the app (2026-12-07)

In gp18 (the second GPU test of the part 6 image), WindowServer aborted at about +22 s on a restored TextEdit window.

- **Cause**: the glass inside the window (the toolbar material) draws into a 586x488 BGR10_XR (format 554) intermediate render target. In the app, `nmb_texture_new(586x488 format 554)`
  failed with `Unsupported(BGR10XR)`, and the four render pipelines that use that target (`fixed_vert_lph_*` + `fixed_frag_lph_cpf`) were refused with `Format … at Color(0)`.
  To the frontend a refused pipeline is nil, and QuartzCore aborts on a nil pipeline (assumed). This path did not come up with gp16's Finder.
- **libnmb has no switch to turn on**: all four XR formats are `refused` in the runtime's conformance list. The translator has an emulation that keeps raw bits and unpacks and packs them in the shader, but
  runtime textures refuse them. So the substitution happens in nmb-remote (the guest).
- **Substitution: send RGBA16Float (115) to the app**
  - In `nmb_texture_new`, render pipeline color attachments and XR views of substituted textures, 552–555 are sent as 115. The guest keeps the original format, so what the frontend and QuartzCore see is unchanged.
  - RGBA16Float holds the whole XR range (−0.752941 … 1.250980). Metal gives shaders an XR texel as the float it represents and decodes the sRGB twins (553, 555) to linear, so the substitute texture holds linear values.
  - BGR10_XR (554, 555) has no alpha, and Metal reads alpha as 1. So for such attachments, alpha is removed from the pipeline write mask, destination-alpha blend factors are replaced with their values at alpha 1
    (DestinationAlpha → One, OneMinusDestinationAlpha → Zero, SourceAlphaSaturated → Zero), the render pass's clear alpha becomes 1, and load DontCare becomes Clear (0, 0, 0, 1).
    The runtime does not allow swizzles on render target textures, so forcing alpha to 1 on the sampling side was not possible.
  - The bytes the CPU sees are Metal's: `nmb_texture_replace`/`get_bytes` convert between the XR layout and RGBA16Float, and hashes are also computed on the bytes converted in the guest.
  - GPU copies that would need conversion (buffer↔substitute texture, between substituted and unsubstituted textures) are refused at the call, and the frontend refuses only that CB. XR textures on IOSurfaces are refused by the app as before.
- **XR layout (measured on the Mac's Metal by clearing a 1x1 texture and calling `getBytes`)**: the code q = round(v · 510 + 384), clamped to 0–1023, rounding half to even.
  BGRA10_XR (552) is four 16-bit words (B, G, R, A, q in the top 10 bits, alpha also XR); BGR10_XR (554) is one 32-bit word (B bits 0–9, G 10–19, R 20–29, the top two bits padding set to 1);
  the sRGB twins encode R, G, B with the sRGB curve (sign-symmetric for negatives) and keep alpha linear. nmb-remote's conversion reproduces all 24 measured codes exactly, and its half conversion has 0 mismatches in an exhaustive comparison with `_Float16`.
- **Differences from Metal**: values are not clamped to the XR range on store, so highlights above 1.25 may be slightly brighter at the next sample (clamped when read by the CPU). Views between sRGB twins
  read the same values without sRGB conversion. 554/555 use 8 bytes per texel in the app (for 586x488, 1.1 MiB → 2.2 MiB).
- The status line gains `extended range (…held as RGBA16Float in the app): N textures and views, P pipelines, C CPU copies converted, R GPU copies refused, V views passed on`, and a new probe test `x` covers this path.
  It passed in gp21 boot D (the TextEdit repro).

## WS1 part 9: write-back compares only bytes the commands can write (2026-12-07)

The first speed work, done after reading gp19 (part 7) and gp21.

- **The compare itself was slow**: almost all of the 33–130 ms write-back per CB was the compare of 'CA Framebuffer' (1280x800). Even an interval that compared 3.3 MiB per CB and sent only 0.04 MiB took 33 ms
  (about 100 MiB/s, 40 µs per 4 KiB page). During interaction one CB took 74–140 ms in the app and presentation waited 156–175 ms for the write-back, so WindowServer was blocked about 0.3 s per frame.
  Part 7's app compared every shared buffer a CB held, whole (including framebuffers it did not draw, window surfaces it only sampled, and vertex buffers the CPU wrote).
- **Write tracking (app)**: for each CB and each shared buffer it holds, the byte ranges the commands can write are collected, and only those ranges (in pages) are compared.

| Command | Bytes counted as written |
|---|---|
| Render pass color attachment, load = Clear/DontCare | That texture's whole buffer |
| Render pass color attachment, load = Load (level and slice 0) | The rows of the union of the pass's draw scissors. All if a draw has no scissor; none if there are no draws |
| Other attachments, resolve, depth, stencil, visibility | All |
| Blit destination (texture) | The destination rows (all if not 2D) |
| blit `texture_to_buffer` / `copy_buffer`, `fill_buffer` | From the offset to the end / that range |
| `generate_mipmaps`, `set_buffer` (any stage) | All |
| `set_texture`, `use_resource` | All, only if the usage includes write or is Unknown |
| Other references | Read only |

- **Modes (`UG_OBJECT_WRITE_BACK`, 3)**: `ranges` (default), `written` (whole written buffers), `held` (part 7 behavior). Chosen with the WindowServer flag options `wb=…` and `wbcheck=N`, and sent before the gate.
  An old app refuses this call and compares everything as before.
- **Safety net**: every 30th CB (`wbcheck=N`) compares the held buffers whole, counts bytes changed outside the tracked ranges as `missed`, and sends them too. If tracking misses a write, the screen is at most 29 CBs late and does not stay wrong.
- **Measurements**: `ug_cb_split` grew from 56 to 88 bytes (send time, write-back thread CPU, held bytes, missed; old guests read only the first 56 bytes).
  After first holding a buffer of 1 MiB or more (and every 60 s after that) the app measures **read speed** (mapping vs shadow compare, compare of two malloc copies, thread CPU ratio). On the Mac both are about 25 GiB/s.
- **Hypothesis**: the libnmb runtime asks for `HOST_VISIBLE | HOST_COHERENT | HOST_CACHED` for Shared storage, so the compare should run at GB/s. 100 MiB/s is close to the speed of reading uncached memory.
  Either (1) the mapping is effectively uncached, or (2) the thread does not get CPU. The `read speed:` line of the next run will tell.
- Small fix: a negative in-flight CB age was printed as unsigned (`oldest 18446744073709.4 s`); fixed.
- Probe test `w` checks the compared and sent bytes per mode (the mock's draws now respect the scissor).

## WS1 part 10: write-back reads cached memory (2026-12-07)

A build made after reading gp23 boots E and F. This time libnmb.so changes (new patches `licensed-m2v-0003`, `licensed-bridge-0005`), so the runtime ID changes and the shader cache fills again from scratch.

- **The mapping was uncached (part 9's hypothesis 1)**: `read speed: buffer 55 (3.9 MiB) compared with its shadow at 125 MiB/s (CPU 99%), two malloc copies at 10253 MiB/s`.
  The CPU was busy the whole time, yet the mapping alone was 80 times slower. Mali-G925's host memory types are either coherent or cached, never both, and an earlier patch (`SHARED_FALLBACK` in licensed-m2v-0002)
  had put Shared storage in the coherent type (no cache). Both E and F took about 13.5 ms per MiB compared, and the write-back per CB of 47.3 ms (60–120 s) and 62.2 ms (120–180 s) was almost all this reading.
- **A SharedCached memory class in the runtime (licensed-m2v-0003)**: among the types a buffer can use, it picks HOST_VISIBLE | HOST_CACHED | HOST_COHERENT, else HOST_VISIBLE | HOST_CACHED,
  else the Shared type. On the Tab S11 that is type 1 (cached, not coherent). It is used only when the caller asks for it; the Shared memory the runtime uses internally (function tables, staging, fill)
  stays coherent. Range flush and invalidate (`Buffer::flush_range`/`invalidate_range`, no-ops on coherent types) and a memory type report (`Device::memory_report`) were added.
  The pool gets a third class; if the two types are the same (desktop GPUs) it stays merged with Shared.
- **Bridge C API (licensed-bridge-0005)**: `nmb_buffer_new_cached`, `nmb_buffer_host_cached`, `nmb_buffer_flush`, `nmb_buffer_invalidate`, `nmb_device_memory_report`.
  The app declares these functions weak, so with an old libnmb it uses `nmb_buffer_new` as now.
- **Why this choice**: blitting with the GPU into cached staging and comparing there would also need cached memory in the end, so putting the buffer directly in cached memory saves one GPU job and one delay.
  Building a dirty-page bitmap on the GPU is too large for this step. Switching the whole Shared class to cached (every Shared user in the runtime would need flushes), a dedicated allocation per buffer,
  and dma-buf/AHB import (no path in the licensed fork) were rejected.

| Type (Tab S11) | Flags | Before | After |
|---|---|---|---|
| 0 | DEVICE_LOCAL \| HOST_VISIBLE \| HOST_COHERENT | Private, Shared, ring | Private, Shared, ring |
| 1 | DEVICE_LOCAL \| HOST_VISIBLE \| HOST_CACHED | Unused | SharedCached (the app's Shared and Managed buffers) |
| 2 | DEVICE_LOCAL \| PROTECTED | Unused | Unused |
| 3 | DEVICE_LOCAL \| LAZILY_ALLOCATED | Unused | Unused |

- **Coherence rules (app, `ddgpu.c`)**: (1) CPU writes are flushed at once. An invalidate discards unflushed CPU writes in its range, and completion runs on another thread,
  so the app's writes and flushes and completion's invalidates all happen under the buffer lock. (2) Before reading bytes the GPU may have written, the range is invalidated after the writing CB finishes.
  Ranges are widened to nonCoherentAtomSize (64 bytes on Mali) but never beyond the buffer's slot (256-byte alignment for small buffers, 64 KiB granules for large ones).
  Where applied: zeros and initial bytes of new buffers (runtime, bridge), the first shadow copy, `UG_BUFFER_WRITE`, the write-back compare, `UG_BUFFER_READ`, replace on textures on buffers (flush in the runtime's `did_modify_range`) and get_bytes/hash (invalidate).
- The mock emulates non-coherent memory (the CPU copy of a cached buffer is synchronized only by flush/invalidate). Removing the write-back's invalidate or `UG_BUFFER_WRITE`'s flush makes the host test fail.
- **More detail in the missed line**: the `a whole compare found` line now carries the buffer number, size, tracked ranges, first changed page and a summary of that CB's commands. Boot E's 3 CBs (8–60 KiB) are writes that test w does not cover; they have not been found yet.
- **Formats 550/551 (boot F's crash)**: RGB10A8_2P_XR10 failed with `Unsupported`, followed by pipeline refusals and a QuartzCore abort. Measured on an Apple GPU, the color plane
  uses the same codes as BGR10_XR (only the top 2 bits are 00), alpha is a separate unorm8 plane, and CPU copies and blits move only the color plane. So, like 552–555, they are held as RGBA16Float (115),
  and a CPU replace first reads the stand-in's alpha and keeps it. Blits to and from buffers are refused with a reason, as in part 8.
- gen-stubs is now 235 / 119 / 116 (the five new bridge functions are stubs that refuse in the guest). The wire (`ddgpu-wire.h`) did not change.
- **Expectations**: once the mapping compare in `read speed:` is at GiB/s and `write-back, each:` is single-digit ms, the next limits are sending (vsock) and the guest side, and the next step is to reduce the amount sent (app-side overlay present, WS2).

## WS2 part 1: the app shows the display itself (2026-12-07)

Turned on with the new boot argument value `avf-gpu-ws=2`. What changes is the bundle (AVFRemoteMetal), `libddgpu.so` and the app's Java. libnmb.so, the kernel, the kexts and AVFSoftMetal are unchanged, and the shader cache (`files/nmb-cache`) is used as is.

- **In gp27 the remaining cost was bytes sent, and almost all of them were the framebuffer.**
  - One write-back took 26.5 ms (24.8 ms of it sending, 3.3 ms CPU), and 12.1 ms with `wb=held`. Part 10's cache made the CPU share small; what remains is sending at 70–80 MiB/s.
  - Of the 290 MiB sent down, 279.0 MiB was `'CA Framebuffer' 1280x800 BGRA`. The presentation wait averaged 36.1 ms and 24.1 ms.
  - This framebuffer went down to the guest, DroidVMDisplay's swap copied it to the GOP, and AVFDisplayLink turned it into tiles and sent it back up to the app over hvc2. The same picture made a full loop: tablet → guest → tablet.
- **The change: the framebuffer stays in the app, and the app shows it on its own surface.**
  - When the guest (nmb-remote) imports a single-plane surface with 4-byte elements whose name contains 'CA Framebuffer', it marks it as "the display's" (`UG_OBJECT_DISPLAY`). The app keeps it and does not write it back.
  - On each presentation (waiting in waitUntilScheduled for a CB that wrote an IOSurface), the guest sends `UG_DISPLAY_PRESENT` after the CB finishes. The app copies the last-written framebuffer to the overlay surface (RGBX_8888) and posts it, and HWC scales it to the size of the picture area in the screen view.
  - The app's overlay (SurfaceView, `setZOrderMediaOverlay(true)`) covers the guest picture area of the screen view. It does not take clicks, so touch and mouse go straight through to the screen view below.
  - Capture surfaces (screenshots) and all other surfaces are written back as now.
- **Why this version is the smallest**
  - The frame boundary is the existing presentation. SkyLight swaps after `commitAndWaitUntilSubmitted`, and nmb-remote waits for a CB that wrote an IOSurface to finish (since WS1 part 5). This wait also does the flow control.
  - The app knows which buffer to show. The app's completion stores the id of "the display buffer the GPU wrote last" in one atomic variable (`display_next`), and the executor takes it at the present record. If nothing new was written, the answer is "nothing new".
  - The copy is one full-frame CPU copy on the executor thread (`ANativeWindow_lock`, invalidate, BGRA→RGBA row copy, `unlockAndPost`). The executor handles records in order, so there is no tearing.
  - Rejected: DroidVMDisplay remote mode (needs a kernel patch, deferred), zero-copy display (the licensed fork has no AHB/dma-buf path), a Vulkan swapchain blit (needs a WSI path in the runtime), copying only changed rows (the full copy is timed first).
- **wire(`avf/gpu/remote/ddgpu-wire.h`)**
  - `UG_OBJECT_DISPLAY` (object call 4): args[0] = `1 | fourcc << 32` (0 releases), args[1] = `w | h << 16 | bytes_per_row << 32`. The app accepts it only for a shared buffer, BGRA/RGBA, at most 8192, with a row that is a multiple of 4 and at least `w*4`, and `row*h` within the length.
  - `UG_DISPLAY_PRESENT` (op 51), answered by `UG_PRESENTED` id 0. Status is 0 shown, 1 no surface, 2 surface failed, 3 nothing new.
  - An app from before WS2 refuses op 51 and object call 4. The guest then stops marking and writes the framebuffer back as with ws=1.
- **Screen off**: when the overlay's SurfaceView goes away the app calls `setSurface(null)`, and meanwhile the answer is "without a surface". When the screen comes back on, `setSurface` shows the last framebuffer (`display_last`) again at once. When the session or trial ends, the overlay hides and the tile screen (DroidVMDisplay) returns.
- **Guest screenshots**: SkyLight draws into a capture surface (`SL.1:CaptureSurface` and others) and then reads it with the CPU, so write-back makes them come out right. If some screenshot path reads 'CA Framebuffer' itself with the CPU, there remains a risk of getting a stale frame.
- **Mac tests**: the WindowServer stand-in `ws-frames` gained the cases `ws2 frames`, `ws2 late` and `ws2 oldapp`, and plain, ASan+UBSan and TSan builds all pass. Running the Metal host test under TSan for the first time found a race in the test harness (reading the fake window without a lock), which was fixed; the mock's existing race (a thread per CB) was left as is.
- **Limits**: the cursor is only Android's arrow (no macOS cursor shapes). HWC scales 1280x800 bilinearly, so text is a little soft. DroidVMDisplay keeps copying the stale picture on every swap (about 6.7 ms, assumed). During the copy, that session's next record waits.

## WS2 part 2: flicker when dragging windows, a GPU copy (2026-12-07)

In gp35 the screen flickered when a window was dragged.

- **Observed**: there are two framebuffers, and frames alternated exactly between good and broken. In a broken frame the dragged window is a white rectangle without content, and the layers drawn over windows inside the damaged area were missing. There were 0 refused commands and 0 failed CBs, and about 66 render passes per frame.
- **First hypothesis** (shown wrong later, in part 4): the framebuffer bytes the CPU read are not the picture the render passes left in the render target. Candidates were A (the runtime keeps textures on buffers in copy form and misses the copy back), B (the CPU reads stale lines from cached, non-coherent memory) and C (the rendering itself is wrong).
- **Fix: the GPU makes the picture that is shown.** When a CB that drew into a framebuffer is committed, the app appends one blit as the last command, copying the render target into an app buffer kept per framebuffer (`display_copy`, 4 MiB at 1280x800). It comes after the passes in the same CB, so it sidesteps both A and B. If the texture is a 4-byte picture of the whole framebuffer it uses `nmb_blit_texture_to_buffer`, otherwise `nmb_blit_copy_buffer`.
- **A compare to identify the cause**: on each presentation, one row in 8 of the framebuffer's bytes is compared with the GPU copy, and if they differ the reply gets `UG_DISPLAY_BYTES_BEHIND` (0x100, a flag ORed into the status). No records are added.
- The app logs a render target line (format, load/store, rows) per (framebuffer, texture) pair. Two or more textures on one framebuffer are aliases, and in copy form they can make each other's image stale.
- In the Mac test `ws2 copyform` (the mock emulates copy form without copy back), the overlay shows the right picture and the app logs that the bytes are behind.
- Cost: one 4 MiB buffer per framebuffer, and a 4 MiB GPU copy per frame.

## WS2 as the default path (2026-12-07)

A boot with gpuserver on now always comes up in WS2, runs without a trial, and does not drop permanently to the CPU path when the tablet screen turns off and on. If the app is not serving, it comes up on AVFSoftMetal as now.

- For a macOS VM the app turns on gpuserver on port 5100 (`RemoteGpu.PORT`) without any extra. `gpuserver=0` turns it off and `gpuserver=PORT` moves it.
- The fields of the guest flag `/var/db/AVFRemoteMetal.WindowServer` are port, gate seconds, trial seconds (0 means no limit) and options. The new option `quiet` drops the 5-second frame lines and prints the status line only every 10 minutes after the first minute.
- **Why screen off and on need no more code**: the VM lives in MainActivity, and VmService (foreground service, partial wake lock) keeps the process alive while the screen is off. The gpuserver threads are daemon threads independent of the Activity lifecycle, so the session continues and the guest watchdog sees nothing. MainActivity handles rotation, size, uiMode and density itself through `configChanges`.
- **Fallback**: if the app is not serving, the gate fails within 5 s and it is AVFSoftMetal. If the session ends while the VM runs, the watchdog ends WindowServer (the GUI session ends too), and the next WindowServer sees the crash guard and comes up on AVFSoftMetal. A reboot clears the guard in `/tmp`, so every boot tries WS2 again.
- While the screen is off, the guest still draws and the app still does the GPU copy. Only the copy to the overlay is skipped.

## The apps' Metal device: a second session (2026-12-07)

Weather and Games die in VFX with `swift_getObjectType(nil)`, because AVFSoftMetal gives no device outside WindowServer. This time only the design was settled; no code was changed.

- **While WindowServer holds the session, another process cannot get the remote device on the same port.**
  - On AVF the app can only connect (`connectVsock`), so the guest listens. XNU's vsock keeps an accepted connection as a socket bound to that local port (5100), so a new listener's bind gets `EADDRINUSE`.
  - The app side also has one connection thread and one port, and `serve()` does not return during a session.
- **The smallest change: one port per process, handed out from a small pool.** The connection direction stays the same. The app has a connection thread per port (5100 for WindowServer, 5101–5104 for apps), and `ddgpu.c` only needs to decide who owns the display (each session already has a `struct conn`). On `EADDRINUSE` the guest binds the next port.
- **Cost**: an app's drawable (IOSurface) is composited by WindowServer, so it goes down to the guest through that session's write-back (70–80 MiB/s) and goes back up when the WindowServer session imports it. The right way is IOSurface sharing between sessions, which is a bigger job. This is still enough to turn "dies on nil" into "slow but runs".
- **A default device for every app is not given.**
  - The soft device (AVFSoftMetal) is a CPU stand-in for WindowServer compositing. When it was given to other processes, SecurityAgent's RenderBox got nil from `newBufferWithBytes:` and died. Without a device, most apps draw with the CPU.
  - Giving everyone the remote device would make even daemons that ask Metal once take a port, and when the app is not serving, every process's first Metal call would stall for the wait.
  - So a per-process allow list is used.

## WS2 part 3: a tracing build to pin down the flicker (2026-12-07)

gp36 showed that the flicker stays the same even with part 2's GPU copy. All 495 frames shown came from the GPU copy, and 0 of 49500 framebuffer rows were behind that copy. So it is neither A nor B: the render target itself is wrong. In a broken frame, everything drawn after the window's white background inside the damaged area (the glass material, the window content, the layers above it) was missing.

This build is not a fix but tracing, to see what differs between the CBs that draw into the two framebuffers. It is on only when `ddgpu-trace.txt` exists in the app's files directory.

| Setting | Meaning |
|---|---|
| `trace=N`, `rate=R`, `after=S`, `bursts=K` | When presentations arrive 8 times in a row at R per second or more, a burst starts and every CB is logged per encoder, up to N CBs that drew into a framebuffer |
| `dump=M`, `dumpmax=MiB` | In the first M CBs of the first burst, copies the color attachment of each render pass into an app buffer and writes it to `files/ddgpu-dumps/`. `avf/gpu/remote/app/trace-dumps.py` turns them into PNG |
| `METAL2VULKAN_*=V`, `SHENG_*=V` | Set as runtime environment variables before the device is opened |

- A CB line records, per pass, the attachments, load/store, size, draw count, scissor and bound textures. With `SHENG_DIAG=1`/`SHENG_PHASE1_OBS=1` it adds the runtime's counts (submissions, passes, barriers, framebuffer fetch draws, shadow draws).
- Always (even without the file), up to 16 textures that sit on framebuffer bytes are logged, to see aliases.

## WS2 part 4: the 63-pass CB is the front piece of a frame (2026-12-07)

The gp37 trace found the cause. A broken frame was not another framebuffer or another run but **the front piece of one frame**.

- **Observed**
  - One frame is two CBs that draw into the same framebuffer. The front one has 63 passes, the back one 20, and the framebuffer changes each frame. There was one presentation per CB, so the screen alternated between a half frame and a whole frame.
  - In the dumps, the picture before the back CB Loads the framebuffer was the same as the picture at the end of the front CB. The back CB composites into the framebuffer the window layers the front CB drew into its own textures. The runtime's counts also showed that almost all the window compositing (framebuffer fetch 54 draws, shadow 58 draws) is on the 20-pass side.
  - Checked with every CB: the framebuffer CB after a CB with 63 or more passes was the same framebuffer in 67 of 70 while dragging and 146 of 150 on a still screen. Pass counts are spread over 4–93 (one render target can become several passes).
  - Part 2's "it sticks to only one framebuffer" was wrong. What alternated was time (piece, whole, piece, whole).
- **Cause: CoreAnimation's flush every 64 render targets.** QuartzCore's `CA::OGL::MetalContext::set_surface` calls `flush` each time the frame's render target count reaches a multiple of 64, and usually waits for it to finish (the counter restarts from 0 each frame). So a frame with more than 63 render targets is committed in pieces, and the frontend issues that wait as `commitAndWaitUntilSubmitted`.
  - On the Mac and in WS1 the display takes the framebuffer only at SkyLight's swap (after the last piece), so the front piece is not seen.
  - The WS2 guest sent a presentation for every CB that wrote an IOSurface, and the piece's wait and the frame's wait are the same call, so the guest cannot tell them apart.
  - Even a still screen goes over 63, assumed to be because the glass layers that show the moving page behind them are redrawn every frame. What was wrong was not the drawing but the time of showing.
- **Fix: the app holds the presentation.**
  - If there have been `hold_passes` (default 48) or more render passes since the previous presentation, that presentation is answered at once with `UG_DISPLAY_HELD` (status 4; `UG_DISPLAY_OUTCOMES` is 5) and is kept without being shown. The guest does not wait.
  - The next render pass that draws into a display framebuffer decides. If it is the same framebuffer, the frame continued, so the held one is dropped; if it is a different framebuffer, the next frame has started, so the held one is shown then. It is also shown when there are no records for `hold_ms` (default 50 ms), and if records come but no framebuffer pass does, it is shown after 4 × `hold_ms`.
  - Why 48: CoreAnimation's pieces are 63 or 64 render targets, and no smaller front piece occurs. The whole-frame pieces were 20 passes (still) and 3 passes (dragging).
  - Why in the app: the app's executor sees the next CB's render passes in stream order. The guest does not know what CoreAnimation will do next, and fixing QuartzCore would mean touching an Apple binary.
  - The settings are `hold=N` (0 turns it off) and `holdms=M` in `ddgpu-trace.txt`.
- Added the Mac tests `ws2 split` (a piece's color never reaches the screen) and `ws2 nohold` (reproduces gp37's flicker as is).
- **Limits**: a whole frame with 48 or more passes in one piece is shown late, at the next frame's first framebuffer pass or after 50 ms of quiet. The more correct way is to use the end of the frame (SkyLight's swap) as the presentation, but for now the guest has no hook to see it.

## WS2 part 5: default path, screen off and on, a device per session (2026-12-08)

In gp38 the flicker was gone (still screen 0/101, dragging 0/229). So WS2 became the default path, the screen off-and-on path was finished, and the app crash on WindowServer restart was fixed.

- **Default path**: without a flag file, the boot argument `avf-gpu-ws=2` alone means WS2.
  - `avf/k27/make-avf-boot.py` adds `avf-gpu-ws=2` when `--gpu-bundle` is given (an explicit value or `drop:avf-gpu-ws` takes precedence).
  - AVFSoftMetal opens AVFRemoteMetal.bundle in WindowServer if the flag exists or the boot argument `avf-gpu-ws` (a nonzero value, `kern.bootargs`) is present.
  - Without the flag, AVFRemoteMetal tries port `$AVF_GPU_PORT` or 5100, gate 5 s, no trial, `quiet`.
  - There are three ways to turn it off: `off` in the flag file, the boot argument `avf-gpu-ws=0`, or launching the app with `--es gpuserver 0`. The crash guard (`/tmp/AVFRemoteMetal.WindowServer.trying`) and the watchdog stay as they were.
- **Screen off and on**: when the surface goes away, presentations are still received and answered. When the surface comes back, the remembered frame is shown at once from the GPU copy. Added `snapDisplay` (ShellControl `--es displaysnap NAME` → `files/display-NAME.bmp`), which writes the frame the app would show as a BMP, even with the screen off.
- **gp38's session 2 crash**: when WindowServer was restarted with `killall -9`, session 2 opened and about 90 ms later the whole app died with SIGSEGV (thread `m2v-submit`, inside the Mali driver).
  - It died where the runtime ends its own upload command buffer (zero fill, texture copies, layout transitions of new textures) with `vkEndCommandBuffer`, at session 2's first submission.
  - On our side (`ddgpu.c`) nothing survives across sessions. At the end of a session it waits for all committed CBs (up to 10 s) and then releases the objects.
  - On the runtime side there is. There was one device per process, so unsubmitted upload records, the reused command pool and the staging ring remain, and releasing session 1's objects itself flushes uploads and passes them to the next submission. The exact defect was not found in the runtime source; it is assumed to depend on timing.
- **Fix: a device per session.** At HELLO the session's device is opened with `nmb_device_open`, and at the end of the session, after all objects are released, it is released with `nmb_device_release`.
  - The cost is one device open per session (77.8 ms in gp38). Shaders and pipelines come from the cache directory, which outlives the device.
  - Concurrent sessions (the apps' Metal device) also no longer share runtime state with each other.
  - The switch to go back is `device=shared` in `files/ddgpu-trace.txt` (one device per process, as before).
  - The reproduction order to report to the runtime: release all objects of one session → a new queue on the same device → first commit.
- Added the Mac tests `ws2 dark`, `ws2 restart` (SIGKILL with a held presentation, CBs in flight and uncommitted CBs), `ws2 restart-shared` and `ws2 default and off`. The mock gives each object its device and aborts a commit that uses another device's objects.
- **Limits**: the runtime's defect itself remains (only reusing the same device is avoided). While the screen is off, the app and VM processes may be in the small-core cpuset, so only the app's CPU-side work slows down.

## The apps' Metal device: a port pool (2026-12-08)

For Weather and Games dying with a nil `MTLDevice`, the path chosen in "a second session" above (one port per process, a small pool) was built. Port 5100 stays WindowServer's.

- **Path**
  1. When an app process looks for a Metal device, AVFSoftMetal's `-initWithAcceleratorPort:` is called.
  2. AVFSoftMetal sees the boot argument `avf-gpu-apps` (a nonzero value) and looks for its own name in AVFRemoteMetal's list `apps.txt`. If it is there, it opens AVFRemoteMetal.bundle and calls `AVFRemoteMetalSystemDevice`.
  3. nmb-remote listens on the first port in the pool 5101–5104 that nobody holds (the next port on `EADDRINUSE`).
  4. The app's (APK's) pool thread (one per port, trying to connect every second) connects to that port, and `libddgpu.so` opens a session for that process. The device belongs to that session.
  5. Metal registers that device as the process's system device, and VFX gets a device instead of nil.
- **List**: `avf/gpu/remote/metal/apps.txt` (in the bundle's `Resources`), one `NAME [PORT[-LAST] [SECONDS]]` per line. For now it is `Weather` and `Games`. The default is the pool 5101–5104 and a 5 s wait. Apps inside the sandbox cannot read `/var/db`, so the list is kept inside the bundle. The `/var/db/AVFRemoteMetal.NAME` flag still comes first (for processes outside the sandbox).
- **Kernel patch 0008** (`avf/patches/xnu-12377/0008-mac-AF_VSOCK-on-the-apps-ports-past-the-socket-check.patch`, on top of 0005): the apps' sandbox also has no AF_VSOCK rule, so `socket(2)` gave EPERM. When the boot argument `avf-gpu-apps` is present:
  - Anyone can create an AF_VSOCK socket and bind to ports 5101–5116.
  - A socket whose local port is in that range passes the remaining MAC checks (listen, accept, send, receive, sockopt, ioctl, stat).
  - **connect is checked as before** (only 0005's rule). So no way out of the VM is opened.
  - The range is wider than the app's pool, so the kernel need not be rebuilt if the app adds ports.
- **Owner of the display**: sessions are already independent of each other (threads, objects, devices), and only the overlay and the display are shared. The session that first marked a framebuffer (WindowServer) is the owner until it ends; another session's `UG_OBJECT_DISPLAY` is refused, and that session goes to write-back. Another session's debug `UG_PRESENT` is answered with status 3.
- **Why a port pool and not multiplexing**: with one connection per process, the session, object table, flow control, device and end-of-session cleanup are used as they are, and when a process dies its connection drops and that session is cleaned up. Multiplexing over one connection needs wire version 2 (a session number on every record, a window and ack per session) and a relay daemon in the guest. The pool's cost is one app thread per port, and up to four apps at once.
- `make-avf-boot.py` also adds `avf-gpu-apps=1` when `--gpu-bundle` is given. The app turns the pool on by default in a macOS VM; `--es gpuapps 0` turns it off and `FIRST-LAST` moves it. The wire did not change (version 1).
- Found and fixed in testing: a race on `g.stopping` in `nmb-remote.c`, which was used without a lock, and the watchdog thread taking a frontend mutex that was already gone at process `exit` (now stopped first with `atexit`). When symbolizing TSan reports, this Mac's `atos` hangs, so llvm-symbolizer is used through `external_symbolizer_path`.
- **Limits**: it is slow. An app's drawable comes to the guest through that session's write-back, and the WindowServer session sends it up again. Booting with `avf-gpu-apps` lets any process listen on 5101–5116, so it is a development boot argument. The frontend's stub calls (116) are answered with a refusal on the remote device.

## The apps' Metal device: gp40 results, a refused texture view, CAMetalLayer tests (2026-12-08)

- **What worked in gp40**: the port pool ran as designed. Weather got session 2 on port 5101 and ran for 836 s, and Games got session 3 on 5102, so three Mali devices were open at once, counting WindowServer's. After `killall` each device was released in about 30 ms, and when Weather was opened again, 5101 was used again.
- In the first session, Weather and Games stalled before drawing with Metal (Weather made one VFX library of 9 MB and 649 functions, then 0 CBs for 836 s). The first real drawing was in session 4, after reopening. There the app refused one RGBA16Float texture view with `Unsupported(TextureView { kind: TextureType })`, and about 0.3 s later Weather died (a PAC error on the main thread while freeing an Observation dictionary). Just before, there were signs that another thread had swallowed an ObjC exception.
- **What a refused view is in the guest**: nmb-remote makes object numbers on the spot and does not wait for the answer, so the caller gets an ordinary non-nil object (+1). If the app refuses, `UG_OBJECT_FAILED` arrives; after that only the commands that use that view are refused with `no such object`, and the CB finishes without an error. The new Mac probe test `v` confirmed a reference count of 1 and that releasing frees it. So Weather did not die because of how the object is handled. Still, a refused view is an empty picture, so the cast must be fixed.
- **Views that change the type**: the runtime patch `avf/gpu/nmb/patches/licensed-m2v-0004-texture-view-casts.patch` adds two that Metal allows but were missing: 1D ↔ 1D array, and 2D multisample ↔ 2D multisample array (one slice each). Ones Metal validation also blocks, such as 3D → 2D or 2D → cube, are still refused. The app's refusal line now records the parent's and the request's type, size, levels, slices, samples and usage.
  - This patch's device tests could not be run on this Mac (MoltenVK is below the runtime's floor, and there is no lavapipe). Also found that the `--cfg m2v_gpu` runtime test build has been broken since the 0002/0003 patches.
- **CAMetalLayer tests (probe `l`, `w`)**: they check whether what an app draws into its own CAMetalLayer reaches the IOSurface and the screen. On the Mac, what is drawn into the drawable of a layer with `framebufferOnly` off reaches the IOSurface, and in a window (`w`) it ran at 29.4 fps.
  - New finding: for a layer with `framebufferOnly` on, the app default, this Mac's CoreAnimation gives a `'&BGA'` surface (lossless compression in 16x16 tiles). The bridge cannot import it. This is assumed to be decided by the Mac's own GPU and IOSurface, regardless of the device's answer to `supportsFamily:`.

## The apps' Metal device: gp41 results, extended range (XR) CAMetalLayer (2026-12-08)

In gp41 Weather died with a `CAMetalLayerInvalid` exception from `-[CAMetalLayer setPixelFormat:]`. gp40's PAC crash is also assumed to be the same exception unwinding through SwiftUI and corrupting Observation's dictionary. In gp41's Weather session there were no view refusals after `licensed-m2v-0004`.

- **Cause: two answers of the device disagreed.**
  - The frontend answers NO to `supportsExtendedXR10Formats` except in processes that contain `Poster` (an upstream choice, to keep a render server that gets XR from choosing a 64-bit framebuffer).
  - The same device answers YES to `supportsFamily:` Apple3. WeatherUI reads Apple3 as XR support and gives `CLKUIMetalQuadView`'s CAMetalLayer BGR10_XR_sRGB (555) or BGRA10_XR_sRGB (553). CoreAnimation asks `supportsExtendedXR10Formats` for that format and throws an exception if it is NO.
- **The device's answer (fix)**: the apps' devices (`AVFRemoteMetalCreateDevice`, `AVFRemoteMetalSystemDevice`) now answer YES to `supportsExtendedXR10Formats` (`class_replaceMethod`). **WindowServer's device stays NO.** WS2's display path assumes an 8-bit BGRA framebuffer, and CARenderer imports XR window surfaces regardless of the device's answer, so YES would only add risk.
- **What CoreAnimation does with an XR layer (measured on the Mac)**
  - A BGR10_XR layer gets `'w30r'` (4 bytes) with `framebufferOnly` NO and `'&w3r'` (tile compressed) with YES, and a BGRA10_XR layer gets `'w40a'` (8 bytes) and `'&w4a'`. For a surface without planes, the frontend sends it with `nmb_texture_new_on_buffer` in the drawable's format as is.
  - WindowServer's CARenderer imports `'w30r'` as BGR10_XR (554) and `'w40a'` as BGRA10_XR (552), non-sRGB formats, and composites them in extended sRGB.
  - The code is q = round(v × 510 + 384) clamped to 0–1023, and the sRGB pair encodes R, G and B with the sRGB curve (symmetric for negatives). 555 is one 32-bit word (B, G, R, 10 bits each), and 553 is four 16-bit values (the code in the top 10 bits).
- **The app's RGBA16Float stand-in** (`avf/gpu/remote/app/ddgpu.c`, "extended range over a buffer"): the bridge (libnmb) has no XR formats, so the app makes a texture on an XR buffer (formats 552–555) into an RGBA16Float stand-in on the app's own buffer.
  - Import: before the commit of a CB that holds that texture, if the buffer's bytes have changed since the stand-in last took them (a guest write, a CPU replace, another stand-in's write-back; compared by generation number), they are all converted and put in.
  - Write back: after completion and before the write-back, only the rows the CB could have written are converted from the stand-in's values to XR codes and written to the buffer. So the bytes the guest, the surface and WindowServer see are the same codes as with the Mac's Metal.
  - CPU copies (replace, getBytes, hash) use the buffer's bytes as they are. The conversion is done on the CPU with tables (code → half, 1024 entries; half → code, 65536 entries).
  - The formulas are in one place, the new `avf/gpu/remote/ddgpu-xr.h`, shared by the guest and the app. The wire and libnmb were not changed.
  - Why in the app: the app is where the bytes, the GPU and the completion time all are. Doing it in the guest would need a separate conversion for each write-back and a wire change.
- **Mac tests**: the new probe test `e` checks that `setPixelFormat:` passes for both formats, and that a clear inside 0–1 and a triangle outside 0–1 go into the surface exactly as Metal's codes (difference 0). The window test `E` ran at 18.0 fps, and the app's write-back took about 5 ns/texel (around 5 ms per frame for a 1280x800 drawable).
- **gp41 probe**: the guest's CoreAnimation gave an uncompressed `'BGRA'` surface even with `framebufferOnly` on (unlike the Mac). The window test `w` passed 300 frames at 8.0 fps. So the guest is assumed to give plain `'w30r'`/`'w40a'` for XR formats too.
- **VFX lines** (`couldn't find function for script __vfx_script_…`, `GraphScriptConfig … unable to find output`): in gp41 they appeared only while Weather was dying after the exception, and nothing was refused on our side. To tell whether we are at fault (the frontend's function lookup), the app now logs the function names of libraries with 32 functions or fewer.
- **Limits**: if a compressed surface (`'&w3r'`, `'&w4a'`) is received, that view looks empty as now (no crash). Whatever the GPU writes to the same rows in another format is overwritten with the stand-in's values at completion. Textures on buffers in the two-plane formats (550/551) are still refused. If the conversion is slow, the next step is converting on the GPU (compute).

## The apps' Metal device: gp43 results, why the guest record stream went out of step (split vsock writes) and stamps (2026-12-08)

In gp43 the XR (extended range) CAMetalLayer worked, but about 130 seconds after Weather came up, both times the app ended the session with `bad record from the guest`.

### Summary

- **What worked in gp43**: probe `-s -t eE -d 30` PASS (`supportsExtendedXR10Formats YES`, 228 frames in 30.1 seconds, 7.6 fps). Weather (with the exception option on) had no `CAMetalLayerInvalid`, and the sky background was drawn.
- **Problem**: session 3 ended at 131.7 seconds (1070 records, 24.0 MiB) and session 4 at 127.3 seconds (1065, 22.4 MiB). In the first, the header size the app read was 1852139876 = 0x6E657264 = ASCII `dren`. The app had read the middle of some record's body as a header. VFX's `Unable to allocate render target` after that is only a consequence.
- **The first hypotheses (multibyte UTF-8, long strings, encoders on two threads) cannot be the cause.** Every guest write goes through the single `send_record`, which writes one whole record under the lock. The header's `bytes` is counted from the iovec length actually written. The app's reader is one thread.
- **Cause**: the guest's `write_all` assumed that one piece (64 KiB or less) is "one transfer" on vsock, and that was wrong (below).
- **Fix** (`avf/gpu/remote/guest/nmb-remote.c`, `write_all`): each write is cut to at most the socket's current free space (room). Then one write is always one transfer, ENOBUFS really means "nothing was sent", and writing again is safe.
- **Guard (stamps)**: the record number within that stream is put in the header's reserved field `flags` (on both sides). The receiver checks it on every header, and if it is out of step, it logs the record number, byte position, the header read and the record before it on the spot, and tells the other side.
- **Reproduced on the Mac**: a vsock credit emulation, `AVF_GPU_FAKE_CREDIT=N`, was added to the TCP test build. With the old write path the first test breaks right after a 256 KiB `UG_BUFFER_WRITE`, and both sides report the same record number. With the fixed path, all tests PASS while varying the credit (5003~262144) and ENOBUFS injection.

### Cause: XNU's vsock cuts a write to the credit

The source is the public source of xnu-12377 (`bsd/kern`), the base of our kernel.

- When a vsock socket attaches, it sets the high-water mark of `so_snd` to 0 (`SB_LIMITED`), and on every send and every credit update from the host it sets it to min(send space, the peer's remaining credit). vsock keeps no data in `so_snd`, so `sbspace(so_snd)` is exactly this value.
- `sosend` looks at this free space again on each pass of its outer loop, sends only that much (at most `sosendmaxchain`, 64 KiB) and sends the rest separately. If the free space is at least the low-water mark (2048), it does not wait for the rest. So when the credit is below 64 KiB, a 64 KiB piece becomes two transfers.
- The host (Linux virtio-vsock) reports fwd_cnt only after the reader has taken 192 KiB of 256 KiB, so when large writes pile up, the credit is always short.
- If the kext (`AVFVsock`) refuses the later transfer with ENOBUFS (the transfer slots and pool shared by all connections are full), XNU reports the whole write as failed even though the front part has already gone (`dofilewrite` turns only ERESTART, EINTR and EWOULDBLOCK into partial success).
- `write_all` writes that whole piece again. The front part goes twice, and the app reads what follows out of step. The earlier 64 KiB piece fix looked only at `sosendmaxchain` and missed the high-water mark that follows the credit.
- Writes on the app (Android) side have no problem. A Linux vsock write that went only in part returns the amount that went.

### Fix and stamps

- The length of one write is the smallest of: the record's remaining bytes, `WRITE_PIECE` (64 KiB), the socket's free space (on vsock `getsockopt(SO_SNDBUF)` returns the min value above), or the low-water mark when the free space is below 2048. The free space does not shrink until we write, so the written amount is subtracted as we go, and it is asked again only when a piece is larger than the remaining space.
- On ENOBUFS and EAGAIN the same write is written again (from 50 µs, doubling up to 5 ms, 10 s in all). Writes shortened to fit the free space are counted as `room_cuts` and appear in the WindowServer console line as `N writes waited for the transport, M cut to its room`. A nonzero M is normal.
- On an old XNU whose kernel does not set the high-water mark to the credit, `SO_SNDBUF` returns the send space, and then `sosend` does not cut for the credit either, so it is still safe.
- **Stamps** (`avf/gpu/remote/ddgpu-wire.h` "Stamps"): the `flags` of the first record (the guest's HELLO, the app's answer) gets `UG_STAMPED` (0x5354, "ST"), and every record after that gets a number (modulo 65536). The receiver checks only if the first record carries the mark, so it works mixed with an old peer too.
- When it catches a mismatch, the app sends `UG_STREAM_LOST_APP` (0x8006) and the guest sends `UG_STREAM_LOST` (6), and the peer logs the records it wrote near that number (write count, times cut to the free space, refusals waited on). The byte positions of the two sides should match. The guest's lines go to stderr and the unified log (os_log).
- Limits: the guest remembers the last 64 records and the app 16. The stamp is 16 bits, so the chance of a match by accident is 1/65536, and even then the size check remains. If the app is in the middle of writing its own record, it does not send the notice.
- The guest network daemon ddnetd (`avf/net/guest/ddnetd.c`, `flush_out`) was doing the same kind of write. It was fixed the same way (in gp44).

## The apps' Metal device: gp43e, why Weather's VFX scene never comes up (linked functions) (2026-12-08)

In gp43e Weather received the weather data, yet the window stayed at "--", gray bars and an empty right pane. The log had (1) seven lines of VFX's `Unable to compile render pipeline state … nmb-remote: tessellation and linked functions are not forwarded yet`, (2) `GraphScriptConfig … unable to find output` and twelve `couldn't find function for script __vfx_script_…`, and (3) `isVfxSceneLoaded=false`.

- **(1) Pipeline refusals: our fault, fixed.** VFX's custom shaders call functions in VFX's own library (`vfx::api::applySystemTreatments` and others) and pass those functions as each stage's `MTLLinkedFunctions` (`air.externally_defined` and `MTL_VISIBLE_FN_REF` in the shader AIR). nmb-remote refused every pipeline with even one linked function. The error line's `linked 0` counted only the fragment stage's `functions` and not `privateFunctions` or the vertex stage, which hid this. Tessellation is not the cause (nmb-remote's `nmb_function_patch_type` is always none, so `tessellates` is always 0).
- **Fix**: the new records `UG_RENDER_PIPELINE_LINKED` (52) and `UG_COMPUTE_PIPELINE_LINKED` (53) send the pipeline to the app together with the list of function ids, and the app passes them as is to libnmb's `nmb_render_pipeline_new` and `nmb_compute_pipeline_new_with_descriptor` (libnmb already accepted them).
  - `struct ug_linked { uint32_t counts[4]; }`: for render, in the order vertex functions, vertex private, fragment functions, fragment private. For compute, functions, private, 0, 0. At most `UG_MAX_LINKED` (4096) in total.
  - Why not 39 or 48: an old app treats 36-47 as encoder commands. With 52 and 53 an old app refuses with `unknown op 52`, and the stream does not go out of step.
  - A pipeline without a link list goes as a record identical to before, down to the byte. The refusal line ends with `(linked functions: vertex A + B private, fragment C + D private)`. Tessellation is still refused, but with its own sentence (`tessellation is not forwarded yet`).
- **(2) graph script functions: not our fault.** Opening the same Weather on a Mac (macOS 26.3, real Metal) gives exactly the same `GraphScriptConfig` lines and twelve `couldn't find function for script` with the same UUIDs, and the scene comes up 0.15 seconds later. That WeatherUI lacks the script table or compiled scripts VFX looks for is how Apple's build is, and VFX logs it and moves on.
- **(3) `isVfxSceneLoaded=false` is normal.** It appears on the Mac too when the window is created. What was really missing in the guest was `Publishing VFX background responses`.
- **"--" is judged to be on the data side.** VFX makes only the background (behind the right pane and the list pane), and the text comes from the weather data model. On the Mac too the list model updates before the VFX background, and in the guest the app itself logged `Weather missing for location` at that moment. The scene not coming up explains only the plain blue gradient in the right pane.
- **Remaining limits**: tessellation (would need the app to answer the patch type when a function is made), visible function tables (no API in the bridge), binary archives, `binaryFunctions` and `groups`, and tile pipelines are still refused.

## gp44 results: the write fix and stamps confirmed (2026-12-08)

Run with the screen off, on battery, with kernel 0009. ddnetd's `flush_out` fix was also in.

- Every session line ends with `; records stamped` (WindowServer, probe, both Weathers). probe `-t e` PASS.
- Weather was left open twice (exception option on and off) for more than 5 minutes. The sessions ended 325.5 and 324.3 seconds after `killall` (D had 1211 records, 22.0 MiB), with no `stream broke` or `lost this side` lines. There were no new crash reports in 40 minutes either.
- The WindowServer line in the console: `224 writes waited for the transport, 169 cut to its room`. The fixed path was actually taken. These are writes that could have gone out of step in gp43.
- ddnetd: `vsock refusals 3, writes cut to the vsock's room 0` (the guest sent only 1.8 MB in this run).
- Weather's screen is the same as gp43e. The VFX scene is expected with linked pipelines (gp45).

## The apps' Metal device: speed, the time of one probe window frame and surface hand-off (2026-12-08)

What an app draws with its own Metal reaches the screen at about 8 fps (gp41 `probe -t w` 300 frames in 37.6 seconds, gp43 `-t eE` 228 frames in 30.1 seconds).

### Summary

- **8 fps is set by waiting, not by the amount of bytes.** gp43's window moves 0.49 MiB more surface per frame than gp41, yet the frame is only 6.7 ms longer (132.0 vs 125.3 ms). So all the byte work (the app's write-back, WindowServer's re-upload, the guest-side copy) is about 14 ms per MiB of the frame's surface, about 3.4 ms for gp41's 250 KB window. A 1024x1024 window (4 MiB) would take about 55 ms by the same figure, and then bytes would set the frame.
- **One app-side loop is at most 21 ms** (from encode through tablet rendering, readback, write-back, surface update and CPU check). About 100 ms of the 125 ms is not work but waiting for a turn.
- **The most likely place is the path by which a drawable comes back (`nextDrawable`).** The whole loop is serial: the probe waits for each command buffer, the frontend presents the drawable only after completion, WindowServer waits for that command buffer to finish at each composite (`present_after_write_back`), DroidVMDisplay takes the swap at VBL, copies to the GOP with the CPU and then finishes the swap, and only after that does CoreAnimation return the old drawable.

### The time of one frame (probe -t w, gp41, 320x200 BGRA, three drawables)

| Part | Per frame | Basis |
|---|---|---|
| Guest encode | Under 1 ms | At most 11 records per frame, 7.4 KB |
| Transfer (up) | On the order of 0.1 ms | |
| Tablet rendering (clear and triangle) | A few ms or less | WindowServer compositing is also `run 7.2 ms` |
| Readback and compare (app CPU) | 0.3 ms | App `write-backs this session` line |
| Write-back transfer (down, 0.237 MiB) | About 2-3 ms | 70-80 MiB/s |
| Guest surface update | Under 1 ms | 250 KB memcpy |
| All of the above (one app-side loop) | At most 21 ms | `layer: 3 drawables … (63.4 ms)` |
| WindowServer re-upload | Up to about 3 ms | |
| One WindowServer composite loop | About 8 ms plus a round trip | `queued 0.1 ms, commit 0.2 ms, run 7.2 ms, write-back 0.3 ms` |
| Display swap (DroidVMDisplay) | At most 8 ms to VBL, plus a copy of about 10 ms | The VBL timer takes the swap, the CPU copies to the GOP, then the swap finishes |
| Fixed waits | 0 | `0 writes waited for the transport` |
| What remains (`nextDrawable` and events) | About 100 ms | Not explained by any work |

### Order of fixes (gain vs risk)

| Order | Fix | Gain | Risk | State |
|---|---|---|---|---|
| 1 | Surface hand-off: WindowServer's re-upload becomes a copy inside the app | Up to 3 ms for the probe window, 10-50 ms for a 1-4 MiB window | Small | Added (gp46) |
| 2 | Skip DroidVMDisplay's CPU copy in WS2 | About 10 ms per WindowServer frame, and that much CPU | Medium (kext change) | Covered in Task 16 |
| 3 | Shorten WindowServer's presentation wait | One composite loop (about 10-20 ms) | Medium to large | Task 9 (frames in flight) |
| 4 | Pipelining | None for the probe | Medium | Not done |
| 5 | Skip the write-back of app drawables | All the bytes going down | Large (guest CPU reads see old bytes) | Not done |

- Why the WindowServer session does not sample app textures directly: each session has its own Vulkan device, and the bridge (libnmb) has no export or import of external memory between devices. So the app copies the producer's copy (shadow) into the consumer's buffer inside the same process (0.02-0.03 ms for 128 KB on the Mac).

### Surface hand-off (gp46, on by default)

- Inside one APK process, the WindowServer session takes the bytes of a surface an app session drew from the copy the app holds, instead of receiving them again from the guest. The guest still receives the write-back, so the surface content is always right.
- **Wire**: `UG_HANDOFF_QUERY` (54, answered with a token the app drew at startup), `UG_BUFFER_HANDOFF` (55, `struct ug_handoff`, 48 bytes: offset, length, token, hash, surface, session, buffer), `UG_OBJECT_SURFACE` in `UG_OBJECT_CALL` (5, "this buffer is all the pages of that IOSurface"), `ug_handoff_hash` (the same 64-bit hash on both sides).
- **Producer** (the app process): after the write-back has come in, and before the completion handler, the surface is stamped with the IOSurface value `DarwinDroidGpuHandoff` (magic `UXH1`, session, token, seed, buffer, generation). IOSurface values do not move the seed.
- **Consumer** (WindowServer): when sending changed pages at commit, it reads the stamp, and if it is this app's token, from another session, with the same seed (a CPU write moves the seed), it sends `UG_BUFFER_HANDOFF` (including a range hash) instead of the bytes. The app copies only if the hash matches, and otherwise refuses. On a refusal the guest sends the bytes at the next commit, and only that one frame is the old picture.
- **Switches**: the guest environment `AVF_GPU_HANDOFF=0` or `/var/db/AVFRemoteMetal.handoff`, the app's `ddgpu-trace.txt` `handoff=0`, an old APK.
- **New measurement lines**: probe `-t w`'s `-d SECONDS`, `-r RATE`, the frame breakdown line (`nextDrawable A ms, encode and commit B ms, until completed C ms, surface check D ms, the rest E ms`), `AVF_METAL_PROBE_DISPLAY_SYNC=0`, `AVF_METAL_PROBE_FRAME_POOL=0`. In the app's logcat, `display: presentations A-B in T s (R a second); pages uploaded X MiB, handed over in the app Y MiB`.
- Mac tests: in a two-process test, GPU frames are handed over, CPU writes under the lock are uploaded, and CPU writes without the lock and a vanished producer are corrected after one frame of old picture. No ASan+UBSan or TSan reports.

## Video frames: YCbCr textures on decoder surfaces (2026-12-08)

In gp45d, with audiomxd turned on, Safari's YouTube sound played on the tablet, but the video area was white. During playback the WindowServer console showed `texture over surface refused: nmb_texture_new_on_surface is not forwarded to the app (a stub)` 2656 times.

- **QuartzCore makes a new texture every frame.** For each decoder CVPixelBuffer (a two-plane IOSurface) it is one texture in a YCbCr pixel format over plane 0. `'420v'` and `'420f'` are format 500, `'x420'` and `'xf20'` (10-bit) are 505, the usage is ShaderRead, and the size is the surface size. Even when the same surface is reused, the texture is made anew each time. In an experiment that drew one layer with CARenderer and intercepted the device calls, the Mac's real GPU (M4) and our device behaved the same.
- **How it was forwarded**
  - `UG_FEATURES` (56): right after connecting, the guest asks whether the app converts YCbCr surfaces (`UG_FEATURE_YCBCR_SURFACE`). An old app refuses with `unknown op 56`, and the guest refuses as before.
  - `UG_TEXTURE_SURFACE_NEW` (57, `struct ug_texture_on_surface`, 192 bytes): the app calls `nmb_texture_new_on_surface`, which libnmb already has (it converts on the GPU to RGBA8Unorm or RGB10A2Unorm). The guest refuses up front what libnmb would refuse.
  - Bytes: the changed pages are sent before the create record. For apps that keep a texture and reuse it, they are sent again before bind, `use_resource` and blit if the seed has moved. The app-side seed is the number of guest writes to that buffer, so the conversion always reads this frame's bytes. **libnmb.so was not changed.**
  - Plane textures (R8, RG8, R16, RG16 over plane 0 or 1) go as textures on buffers. Others (4:2:2, three planes, compressed, HDR variants) are refused with a reason.
- **Switches**: guest `AVF_GPU_VIDEO=0` or `/var/db/AVFRemoteMetal.video`, app `ycbcr=0`, an old APK.
- **Cost**: the whole decoder surface goes up every frame. 1280x720 `'420v'` is 1.3 MiB, 1920x1080 is 3 MiB.
- **Weather's remaining 3 pipelines**: metal2vulkan's (pin 87a869f) texture lowering refuses `air.sample_texture_cube.v4f16` in `particle_quad_frag`. Cube sampling itself is supported, so one use in this shader is assumed to be what is blocked **(assumed)**. Finding the spot needs running the translator on that shader's AIR (Task 12, 14).
- **Weather's end at 15.3 seconds**: the connection did not drop; the guest side closed it normally. There is no crash report, so the process is assumed to be set to end after repeating a pipeline compile failure 75 times in 3 seconds **(assumed)**.

## gp46 results: hand-off and the cause of 8 fps (2026-12-08)

The first boot died in UEFI with crosvm's `vcpu hit unknown error: Invalid argument`. At that time Android was running a protected VM (VerifiedOdRefresh). After rebooting, WindowServer came up at 85 seconds.

| Measurement | Result | nextDrawable | The app's summary line |
|---|---|---|---|
| `-t w -d 30`, hand-off on | 10.5 fps, frame 95.2 ms | 74.2 ms | In 24.0 seconds, uploaded 1.47 MiB, handed over 57.34 MiB (306 times, 0 refused) |
| Hand-off off | 11.0 fps, 91.0 ms | 71.6 ms | In 24.5 seconds, uploaded 55.61 MiB |
| `-f 300` | 27.2 seconds (11.0 fps). gp41 was 37.6 seconds (8.0 fps) | 72.0 ms | |
| `-r 0` | 11.2 fps | 70.2 ms | |
| `DISPLAY_SYNC=0 -r 0` | **23.3 fps**, 43.0 ms | 28.4 ms | Still 11.3 per second reached the screen |
| `FRAME_POOL=0` | 10.7 fps | 73.8 ms | |

- Hand-off works correctly (0 refused). WindowServer's upload dropped from 55.6 MiB to 1.5 MiB in 24 seconds, but fps is unchanged.
- With display sync off, the probe draws twice as much, but WindowServer still shows about 11 per second. The speed seen on screen is set by WindowServer's composite cycle.
- DroidVMDisplay is not late. VBL 30 Hz, 0 late ticks, copy average about 5.8 ms (reading 4.5 ms), maximum about 10 ms, and `at most 12 frames in a second` on every 10-second line.
- On an idle desktop, kernel_task was at 53%.

## gp47 results: video frames (2026-12-08)

- **YouTube (Safari)**: the video shows. Three snaps 20 seconds apart are all different scenes with correct colors. The decoder output was `'420v'` 854x480, and the sound kept playing.
- **QuickTime Player**: both the HEVC video that ships with macOS and an H.264 file converted from it with `avconvert` (`'420v'` 1280x912) draw the first frame correctly. The snap 12 seconds after pressing play was a black screen (Task 10).
- **Desktop**: the 4K `'x420'` (format 505, 27.7 MB) aerial video also goes through this path.
- **Refusals**: WindowServer's `texture over surface refused` occurred 0 times (2656 in gp45d).
- **Composite rate**: during YouTube playback WindowServer presented 18~24 times per second (about 11 for the still desktop and the probe). It is fast even though uploads are about 15 MiB per second, so 11 per second is not a fixed limit but the composite cycle set by that scene (Task 9).
- **`probe -t y` was FAIL**. Only the two steps that read a YCbCr texture with CPU `getBytes` were wrong. The tablet's libnmb refuses them with `Refused(TextureBytesPrivate)`. The step that read the same texture with a blit was right (Task 10 changed the test to read with a blit).

## Task 9: WindowServer's composite cycle, frames in flight (2026-12-08)

### Summary

- **90 ms is three VBL slots.** SkyLight starts compositing in step with DroidVMDisplay's VBL (30 Hz, 33.3 ms). In WS2 one composite is (a) the guest's encode and commit (E), (b) the wait until that command buffer finishes in the app and `UG_CB_DONE` comes back (W, `present_after_write_back`), and (c) the swap (about 50 µs). The cycle is E+W rounded up to units of 33.3 ms. Two slots give 15 per second, three give 10. gp46's `at most 12 frames in a second` means almost every frame goes over two slots.
- **W (the GPU round trip) is 6~16 ms.** In WS2 the framebuffer write-back is 0 (`UG_OBJECT_DISPLAY`: the app shows the GPU copy made at the end of the command buffer).
- **DroidVMDisplay is not on the loop.** The swap is handed off in about 50 µs, and the copy runs separately. VBL was not late either.
- **There is no fixed sleep or poll in this loop.** AVFVsock's poll thread spins for 2 ms after a packet and then sleeps for growing times starting at 50 µs, so the receive-side delay during traffic is close to 0.
- **Why video reaches 24**: during YouTube playback WindowServer uploaded about 0.67 MiB per presentation and still did 18~24 per second. The cycle is set not by bytes but by the E+W of one composite of that scene. It is not specific to CAMetalLayer either (the still desktop with no Metal layer is also 11).

### Frames in flight (gp48, on by default)

- In WS2, a composite command buffer that writes only the display framebuffer sends `UG_DISPLAY_PRESENT` at once (with `UG_PRESENT_AFTER` and that command buffer's id) without waiting for it to finish. The app shows that frame after that command buffer finishes. The guest encodes the next frame while the app runs this one, so W drops out of the loop.
- **Why it is safe**: the reason for waiting on W was that DroidVMDisplay reads the framebuffer's pages at swap. In WS2 the app shows the display framebuffer directly and does not write those pages back. Buffer reuse is still after the completion handler (`UG_CB_DONE`).
- **Conditions**: for each command buffer it counts what it can write. Only calls that are certainly read-only (texture binds without ShaderWrite, copy sources, indices, `use_resource` without Write) count as reads; everything else counts as a write. It is sent in flight only when it writes the display framebuffer and **does not write other surfaces or no-copy buffers**. The depth is 1 by default. If the app cannot finish within `flightms` (default 1000 ms), it does not show the frame and answers with `UG_DISPLAY_FLIGHT_LATE` (0x200); after four of those it is turned off for that process.
- **Wire**: `UG_FEATURE_DISPLAY_FLIGHT` (2), and `UG_PRESENT_AFTER` (1) in `struct ug_present`'s `reserved`. An old app does not offer this feature, so the guest takes the old path.
- **Switches**: guest environment `AVF_GPU_FLIGHT=0` (2 or 3 is the depth), the file `/var/db/AVFRemoteMetal.flight` (reread every second and changed on the spot), app `flight=0`, `flightms=N`, an old APK.
- **New measurement**: added `a presentation: N records written in T ms, commits compared C MiB in S ms` (the two parts of E) to the activity line.
- Mac test (emulating a 30 ms guest encode and 30 ms app run): the frame went from 73.8 ms to 38.7 ms.

### kernel_task and the AVFDisplayLink lease

- AVFDisplayLink reads the boot framebuffer (4 MiB) from write-combining (uncached) memory every 33 ms and sends the changed tiles. Each pass takes about 5 ms, that is, about 16% of one CPU. In WS2 the app's overlay covers it, so it is useless.
- **Fix**: sysctl `debug.avf_display_lease` (ms, at most 10000). WindowServer's AVFRemoteMetal writes 3000 every second while the app is showing the screen, and while the lease lasts AVFDisplayLink copies every `avf-display-slow-ms` (boot argument, default 500). If WindowServer goes away, the original cycle returns within 3 seconds. The switch is `/var/db/AVFRemoteMetal.scan`.
- AVFVsock's poll spin (`avf-vsock-spin-us`, default 2000) is assumed to be the largest share of kernel_task **(assumed)**. DroidVMDisplay's copy (10 per second × 5.8 ms) is also useless in WS2.

## gp48 results: frames in flight, lease, Maps (2026-12-08)

Run with the screen off, plugged into the charger.

- **Frames in flight work correctly.** `1873 presentations sent before their command buffer was done, 81 waited for an earlier one (4.50 ms each …)`. Dragging a Finder window, `presentations waited` was 0 ms, and with the switch off it went back to 16~17 ms. The picture was right.
- **The presentation rate did not rise** (screen off).

  | probe `-t w -d 30` | On | Off |
  |---|---|---|
  | Display sync (30 Hz) | 9.0 fps, nextDrawable 87.5 ms | 10.3 fps, 75.3 ms |
  | Sync off (`-r 0`) | 17.2 fps, 41.9 ms | 23.1 fps, 29.3 ms |
  | vsock spin 200 µs, on | 11.1 fps, 72.8 ms | |

  The app's `display: presentations` is 9~11 per second in every case, and the differences are within the run-to-run variation.
- **Reading**: record writing is 93~118 records per presentation, 2.8~3.0 ms, and waiting for the previous frame is rare. One loop on the WindowServer side is now small. Almost all of the probe's time is `nextDrawable` (73~88 ms). The cycle of an app window is set by the path by which a drawable returns to the probe (Task 13). During YouTube WindowServer composited 30.2 times per second, so WindowServer itself does 30 Hz.
- **lease**: with the screen off the app had no surface, so no lease was taken (`0 in a lease`). To be checked with the screen on.
- **vsock spin 200 µs**: no difference, so it is not made the default.
- **Maps**: it got a device, but 66 of 218 render pipelines were refused with `Unsupported { feature: ClipDistance … }` (Mali has no `shaderClipDistance`, so licensed-m2v-0002 refuses such functions by name). Command buffers were also refused 39 times with `foreign fence`. Passed on to Task 12.
- **Spotlight**: cannot open the index store (Task 11, [spotlight.md](spotlight.md)).

## Task 10: why QuickTime's paused frame is black, blit reads in `probe -t y` (2026-12-08)

- **The cause is not the conversion but QuartzCore's "detached layers".** WindowServer's QuartzCore takes a layer whose contents are an IOSurface that can go to the display as is (the `'420v'` frame of a paused video) out of the frame, hands it to the display as a separate layer, and leaves a transparent hole in that place in the framebuffer (`CA::OGL::detach_contents`, `CA::WindowServer::IOMFBDisplay::detach_layer`). Nothing on our side shows that layer. In WS2 the app shows only `'CA Framebuffer'`, and DroidVMDisplay shows only one surface. So the hole looked black.
- **Evidence**: the DroidVMDisplay lines in gp47's console have `swap layers 0x7: 1: 1280x800 0x42475241 2: 1280x912 0x34323076` 7 times. 1280x912 `'420v'` is the same size as the H.264 file opened in QuickTime. `854x480` (YouTube 480p) also appeared 3 times.
- **This does not happen in a VZ guest.** When it looks like a virtual device, CA does not detach. But we hide `kern.hv_vmm_present` from WindowServer with the boot argument `vmm-hidden=WindowServer`, to make it choose a BGRA framebuffer. So CA sees this as real hardware and detaches layers.
- **Fix**: inside WindowServer, after passing the gate, AVFRemoteMetal turns on the debug option `CA_DISABLE_DETACHED` with QuartzCore's SPI `CASetDebugOption`. The option number is looked up by name. This option is not one of CA's "visual" options, so turning it on does not make every frame redraw in full. The switch is `AVF_GPU_DETACH`, otherwise `/var/db/AVFRemoteMetal.detach` (`on` allows detaching as before; reread every second).
- **How the other candidates were ruled out**: `probe -t y` gained the steps "a new texture over an unchanged surface" and "make again after releasing all imports", and a CARenderer experiment (redrawing with no new frame through visible controls, window moves and so on) confirmed that the renderer does not ask the device again when it recomposites a paused frame (on both the Mac's M4 and our device). The conversion and the import are not the cause.
- **`probe -t y`**: reads every picture with a blit. CPU reads are only reported, not counted as failures. If the mock converts wrongly on purpose (matrix, no reconversion), both methods FAIL.
- To recognize a surface imported again, the IOSurface value `DarwinDroidGpuVideoImport` (pid) is attached to imported surfaces (IOSurface ids are soon reused for new surfaces and cannot be trusted).
- **Limits**: the case where WindowServer composites with AVFSoftMetal (gate failure) was not handled. A separate compositor for detached layers was not built. Not detaching is simpler, and its cost was already being paid during YouTube playback.

## gp49 results: detached layers off, `probe -t y` (2026-12-08)

- Boot: `QuartzCore's detached layers: off; CA_DISABLE_DETACHED (debug option 22) set`.
- **`probe -t y`: PASS.** All three formats: `planes right; made right, off 0 (worst 1)`, `drawn again … right`, `imported again … right`. The app-side `NEVER GOT` (textures on buffers that never received the guest's bytes) occurred 0 times.
- **QuickTime (looping HEVC video)**: after the window came up the video showed, both while the switch was set to `on` and after it was turned off again. The switch line appeared within 1 second.
- **DroidVMDisplay**: there was never a `'420v'` (0x34323076) layer during the whole run. The layers were only the framebuffer and the cursor (gp47 had `854x480 0x34323076` 3 times).
- **Reading**: CA did not detach even while the switch was on, so this run could not show the cause again. In gp47 it went black after playing an H.264 file (1280x912) larger than the window. The fix stays on, and no side effects were seen.
- **YouTube**: played to the end, and in the snap after that the video area was drawn.

## Task 13: where the probe window's `nextDrawable` 73~88 ms waits (2026-12-10)

- **This step did not fix it; it added lines that measure the wait in three parts.** A drawable returns to the app's pool only when WindowServer's QuartzCore
  releases the picture (`_CACImageQueueCollectable`). So the 80 ms is one of these three.
  - (a) from present until WindowServer composites that frame
  - (b) after compositing, until WindowServer releases the picture
  - (c) after the release, until `nextDrawable` returns that drawable
- **There was no wait on the app side (Mac).** The new test `-t R` composites at 30 Hz with a CARenderer in the same process instead of WindowServer.
  Our device (`-S`, mock app) and Apple's Metal (`-m`) came out the same: 29.9~30.0 fps, 119~120 of 120 `nextDrawable` under 2 ms,
  and the drawable came back 98~99 ms after present (3 frames later). CAMetalLayer's pool, our device's drawables and IOSurface use counts add no
  wait. (With a CARenderer in the same process, the presented handler comes late, in a few batches, not at the time of release. It is the same on both
  devices, so it is CA's behavior.)
- **gp48's numbers point to (a).** With sync off (`-r 0`) the probe produced 17~23 fps, but WindowServer presented 9~11 per second.
  That means WindowServer composites this window only about every 100 ms.
- **The path by which a drawable returns (static analysis, summary)**
  - The app's `nextDrawable` looks for a free one in CAMetalLayer's pool (3), and if there is none it waits on a semaphore. The semaphore is raised when CA's mach IPC
    thread receives a collectable notice.
  - WindowServer's QuartzCore releases a picture in three cases: when SkyLight releases the present (display finished), when the window is not visible (at once),
    and when a new picture takes its place (the old picture).
  - The probe's presented handler is called when WindowServer releases the picture. `presentedTime` is always 0, so the handler's arrival time is the release
    time (except with a CARenderer in the same process).
  - IOSurface use counts have nobody waiting on them, so they are only a sign of who holds the surface.
  - With hand-off (gp46), the surface is stamped when the app's command buffer finishes (`UG_CB_DONE`), and when WindowServer commits a command buffer that reads that surface,
    it sees the stamp and takes over the pages. From the stamp to this commit is (a).
- **Measurements added**
  - probe `-t w`: the distribution of `nextDrawable` times (a single average cannot tell "80 ms every time" from "occasional long stalls"), the drawable's round trip
    (from present until it comes back and the number of frames in between, and from present to the presented handler = (a+b)), the order of the handler and `nextDrawable`
    (from the handler to the return = (c)), and whether the window was on screen.
  - probe `-t R` (a CARenderer in the app, the same round trip without SkyLight and the display) and `-m` (this machine's Metal without the bundle, for comparison on the Mac).
  - WindowServer's `hand-off:` line (every 5 seconds): the number of app frames taken over, the average (= (a)) and maximum from stamp to commit, those over 1 second,
    and frames that were not composited.
  - Times are the guest's `CLOCK_MONOTONIC` (the low 32 bits of µs). The stamp's spare field `reserved` was used as `stamped_us`, so the stamp's size
    is unchanged, and reading does not break when mixed with an old bundle.
- Main sources: `avf/gpu/remote/metal/avf-metal-probe.m`, `avf/gpu/remote/guest/nmb-remote.c`, `avf/gpu/remote/metal/AVFRemoteMetal.mm`.
- Limits: the Mac's WindowServer does not put this session's window on screen (`on screen no`) and releases the picture at once, so the WindowServer side cannot be
  reproduced on the Mac. The end of (a) is WindowServer's commit, not the time it reached the screen.

## Task 12: Maps' clip distance and foreign fence, Weather's cube f16 (2026-12-10)

- **clip distance (66 of 218 Maps render pipelines refused): fixed (`licensed-m2v-0005-clip-distance-varying.patch`).**
  - The tablet (Mali-G925) has no `shaderClipDistance`. licensed-m2v-0002 stopped the floor from requiring it, but in exchange the translator
    refused vertex functions that use `[[clip_distance]]` with `Unsupported { ClipDistance, needs ShaderClipDistance }`. In Maps,
    `elevatedStrokeWithDistance_vertex` (2 distances) and `elevatedFill_vertex` (1) are affected.
  - Vertex side: up to 4 distances are written to one user output (`float`~`float4`, `IoRole::ClipDistances`) instead of the builtin. 5 or more are
    refused as before.
  - Fragment side: the fragment function compiled for that pipeline gets `LoweringInputs::clip_distance_varying` (the number of distances), and the function,
    before anything else, demotes the pixel to a helper if any distance is less than 0 (`FOrdLessThan` → `OpAny` → `OpDemoteToHelperInvocation`;
    the tablet has `shaderDemoteToHelperInvocation` 1). A helper writes nothing, but the quad's derivatives remain (the difference from discard).
    A NaN distance keeps the pixel.
  - Still refused: `[[early_fragment_tests]]` (early tests write depth/stencil before the shader), rasterization without a fragment, devices without demote,
    and linking with a fragment compiled without reading the varying.
  - Cost: the clipped part is also rasterized and shaded. Pipelines that can demote lose early ZS tests and Mali's Forward Pixel Kill.
    The test is once at the pixel center, so MSAA clip edges differ from hardware clipping. Pipelines that do not use clip distance
    are unchanged.
  - Cache: `SEMANTICS_VERSION` 2303→2304, `ARTIFACT_FORMAT_VERSION` 595→596, and the runtime ID also changes, so the tablet's shader cache is filled
    again.
- **foreign fence (Maps command buffers refused 39 times): our side's fault, fixed.**
  - What actually arrived was not another implementation's fence but **nil**. The guest's `nmb-remote.c` lacked `nmb_fence_new`, `_release`,
    `nmb_encoder_update_fence` and `_wait_fence`, so gen-stubs.py's stubs returned NULL and `newFence` became nil.
    The frontend's fence check (`isKindOfClass:[NBFence class]`) treated nil as "foreign" too and refused the command buffer.
  - `MTLFence` is a public API since macOS 10.13, and on Apple devices nil never comes back. libnmb already had the four functions, so only the remote
    path was changed.
  - Wire: `UG_FENCE_NEW = 58` (id only), encoder calls `UG_CALL_UPDATE_FENCE = 17` and `UG_CALL_WAIT_FENCE = 18` (`objects[0]` fence,
    `args[0]` stages), `UG_FEATURE_FENCES = 4` (fences are made only for an app that answers this bit). A command buffer holds the fences it used until completion.
  - The guest now asks `UG_FEATURES` on every connection. With an old app that lacks the bit (or with `fences=0` in `ddgpu-trace.txt`) it is nil as before, and
    one line with the reason appears on stderr.
  - probe `-t F`: checks, for every word and texel, command buffers ordered only by three fences (resources with hazard tracking off: fill → compute → copy, render pass clear → texture
    copy).
- **Weather's `air.sample_texture_cube.v4f16` refusal: not fixed in this step.** The cube f16 sample itself is translated, and the error comes from one of 34 generic "not implemented" exits in texture
  lowering. It did not reproduce with this Mac's VFX library, so the guest-side input had to be
  examined (Task 14 found the cause).
- Main sources: `avf/gpu/nmb/patches/licensed-m2v-0005-clip-distance-varying.patch`, `avf/gpu/remote/ddgpu-wire.h`,
  `avf/gpu/remote/guest/nmb-remote.c`, `avf/gpu/remote/app/ddgpu.c`, `avf/gpu/remote/test/mock-nmb.c`.
- On the Mac: the two Maps shader pairs translated with the tablet profile give `verified: PASS`, and `run-metal-host-test.sh` PASSes 49 steps (including 3 new fence steps;
  the probe's fence test took 1.09 ms, 0 wrong values).
- Limits: fences were tested only within one command buffer. Whether QuartzCore uses `MTLFence` was not confirmed (if it does, each update/wait
  adds one 144-byte record).

## Task 14: refusal of Weather's VFX particle pipeline (dead 2D sample), licensed-m2v-0006 (2026-12-10)

- **Cause**: the refusal was not about the cube sample itself, but about a **preceding 2D (or 3D, 2D array) sample** whose result is unused and which remained.
  - VFX's `particle_quad_frag` first samples the texture member of the material argument buffer according to function constants (`enable_texture_2d`/`_3d`/`_2d_array`),
    and if `enable_texture_cube`, samples the same handle again as a cube. The phi after the branch holds the cube result.
  - When the constants are bound, SCCP folds the phi, and the earlier sample's result is unused. But canon's "remove unobserved code"
    (`interface::unobserved_code`) did not treat texture calls as values, so it kept that sample.
  - So the texture slot plan (`HeapPlan::observe`) saw two shapes (2D and Cube) in one heap group and refused. On Metal, LLVM
    removes this dead readonly sample (Apple's declaration marks this sample `memory(argmem: read)`, `willreturn`).
- **Fix (`licensed-m2v-0006-dead-texture-reads.patch`)**: canon's `value_only` treats read-only texture operations (`reads_texture_only`:
  `Sample`, `SampleGrad`, `Gather`, `Read`, `Query`, `IsNull`, `GetNull`, `CalculateLod`) as values. A read whose result nobody looks at
  is removed before lowering, together with the handle load only it read. `Write`, `Atomic`, `Fence`, barriers, discard, simd/quad operations and unknown
  calls remain. Even for a `convergent` call, removing a call whose result is dead is not moving it, so it is fine.
- **Not chosen**: making the slot/heap plan ignore unused operations. Then the dead sample would stay in the SPIR-V and keep requiring an image
  type, descriptor and sampler of another shape, and several places in lowering would have to know the same exception.
- **Result (Mac, guest 27.2's VFX library, tablet profile)**: 2D+cube, 3D+cube and 2D array+cube all give `verified: PASS`, and in the fragment
  only that member's cube image type and one sample remain. All 32 combinations of bool constants all false/all true × the two mode constants PASS (before,
  the 16 with all true were refused).
- Cache: `SEMANTICS_VERSION` 2304→2305 (`ARTIFACT_FORMAT_VERSION` 596 unchanged), and the runtime ID changes.
- In the evidence so far, this pipeline was the only `Lowering(Texture)` refusal. A real shape conflict that uses both results is refused
  as before.
- New test `tests/engine_dead_texture_reads.rs` (hand-written AIR, no Apple code): with the fix off it fails with the same refusal as the guest.

## gp50 results: fences, Maps, Weather, `nextDrawable` (Task 12, 13, 14) (2026-12-10)

Booted twice with libnmb (licensed-m2v-0001~0006), kernel 0010, and a frontend with the hand-off age line. The screen was off. (The logs
are not published.)

- **Fences**: probe `-t kF` PASS, 0 wrong values.
- **Maps**: it draws. In a 108-second session, clip distance refusals and `foreign fence` were 0, and 30 pipelines were made in 0.6 seconds. Maps was
  added to `apps.txt`. The remaining 62 refusals are 2 render passes into a BGRA8Unorm_sRGB texture without RenderTarget usage
  (`Refused(AttachmentUsage)`), 41 commands of those encoders (`no such encoder`), and 6 Core Image function lookups (Task 15).
- **Weather**: in gp50b (screen off, 5 minutes) it received two VFX graph libraries and made 11 render pipelines. 8 of them use linked
  functions (13 private), and there were 0 refusals (in gp45, 3 of 10 linked pipelines were refused). No crash. The weather value "--" is
  still judged to be a data-side problem.
- **`nextDrawable`**

| Test | fps | `nextDrawable` | WindowServer |
|---|---|---|---|
| `-t w` display sync on | 10.2 | 75.7 ms (worst 240) | Composites app frames 190~240 ms after the command buffer finishes, presentations 10.2/s |
| `-t w` display sync off | 20.7 | 36.8 ms | Composites after about 105 ms, 24~39 frames every 5 seconds not composited, presentations 14.9/s |
| `-t R` (CARenderer in the app) | 30.0 | 0.5 ms | 777 composites in the app, 13.9 ms each |

- The app side is not the limit. The app's GPU command buffer is about 5 ms, and the time a presentation waited for a command buffer is about 4.4 ms. The presented
  handler had arrived before `nextDrawable` in 280 of 303 cases. The wait comes from WindowServer releasing the drawable.
- DroidVMDisplay trace: from submit to programmed 54 µs on average, 0 late VBL ticks, 11~18 swaps per second. But each swap has a 5.4 ms CPU copy (of which
  4.4 ms is reading the IOSurface), and it waits for that before the next swap. In WS2 these bytes are not used on screen. 0005's stale-swap
  line also appears on every WS2 swap (about 11 lines per second) (GPU writes do not change the seed).
- WindowServer activity line: one presentation on an idle desktop was "1062 records written in 30.8 ms". nmb-remote calls `writev` on the vsock
  once per record, so a frame takes about 1000 system calls.
- Judgment: the limit is the cost of the guest WindowServer sending out one frame. Record coalescing, skipping DroidVMDisplay's copy in WS2,
  and logging the activity line to `os_log` were passed on to Task 16.

## Task 16: reducing the guest cost of one WindowServer frame (record coalescing, skipping DroidVMDisplay's copy) (2026-12-10)

- **Why one write is expensive**: `write_all` matches one write to one transport send (the condition that fixed gp43's desync). Each AVFVsock
  send goes into the virtqueue and wakes the host. gp50's 30.8 ms / 1062 ≈ 29 µs per write. Most records are tens to hundreds of
  bytes, so the cost is not the bytes but the number of writes (at the byte cost of about 14 ms/MiB, a 100 KiB frame is about 1.4 ms).
- **Records are coalesced.** Records of 8 KiB or less are copied into a send buffer in the process (64 KiB), and the buffer goes out in one `write_all` when 32 KiB fill up, before
  waiting for the app, and 2 ms after the first byte comes in (flusher thread). Large records are not copied but are attached
  after the buffer as iovecs.
  - Why coalescing is fine: the places where the guest waits for a result are fixed (`call()` waiting for an answer, completion after commit, presentation, the app's
    credit). The buffer is always emptied before those, so the order and content the app sees are the same, and only arrival is at most 2 ms later.
  - The flusher sleeps without a time limit when the buffer is empty (it does not wake an idle process). It writes holding the write lock (`wmu`), so the order is not mixed.
  - Kept: record numbers, stamps, the `g.sent` record, credit handling (64 KiB pieces, room, lowat cuts, ENOBUFS/EAGAIN retries). The wire format and
    `UG_VERSION` are unchanged, and the app, libnmb.so and the APK do not change.
  - How to turn it off: `off` in the guest's `/var/db/AVFRemoteMetal.coalesce`, or the environment variable `AVF_GPU_COALESCE=0` (`AVF_GPU_COALESCE_US` sets the flusher
    delay, default 2000).
- **WindowServer's periodic lines are also logged to `os_log`** (the activity line, `hand-off:`, `from N to M s:`). The activity line gained the number of writes per presentation and
  the number the timer did.
- **DroidVMDisplay does not copy during the lease (patch `0007-DroidVMDisplay-no-copy-while-the-app-shows-the-display`).** In WS2
  the guest pages of the swapped IOSurface hold no picture, and the app's overlay covers the boot framebuffer, so the copy (5.4 ms of CPU per swap) and the
  `waitForCopy` before it are work nobody sees.
  - AVFRemoteMetal renews the new sysctl `debug.droidvm_display_lease` by 3 seconds every second, together with AVFDisplayLink's lease (the two kexts
    cannot read each other's variables, so one more sysctl of the same shape is kept). During the lease a swap finishes at once with no copy and no wait, and when the lease
    ends, the surface on screen is copied once and things go back to before.
  - 0005's stale-swap check is off for seed 0 (the GPU path) and during the lease.
  - How to turn it off: `off` in `/var/db/AVFRemoteMetal.skipcopy`.
- On the Mac: `run-host-test.sh` PASSes in all ENOBUFS and credit injection combinations (13.3 MiB, 2484 records, identical bytes). If room is made to be ignored,
  it still catches a stream desync at record 44. In ws-frames, 40 frames, one presentation of 7 records went from 7.0 writes to 2.6.
- Limits: the lease takes up to 3 seconds to end (if WindowServer dies without ending the lease, the first swaps of the CPU path that comes back up are not copied during that
  time). Records arrive at most 2 ms later. One more flusher thread per process.

## Task 15: Maps' BGRA8Unorm_sRGB render pass refusal (AttachmentUsage), licensed-m2v-0007 (2026-12-10)

- **Cause**: some framework inside Maps (macOS 27.2) draws with a render pass into a texture (or its sRGB view) made without RenderTarget usage.
  metal2vulkan-runtime's `TextureObject::attachment` refused if the usage was not empty and lacked RenderTarget. Metal's validation
  layer blocks this, but Apple's driver without validation draws it.
- **Our path does not narrow the usage.** The frontend's texture descriptor, nmb-remote (passes the descriptor byte for byte), `ddgpu.c`, the bridge,
  and the runtime's views (the parent's usage) were all read. It is not Core Image either (intercepting and drawing this Mac's CI filters showed they were all compute).
- **Fix (`licensed-m2v-0007-render-without-render-target-usage.patch`)**: if the texture's image usage (`views_usage` for views in other formats)
  **already has** attachment usage, a color texture without RenderTarget is also accepted as an attachment. The runtime has always given 1-sample color textures
  `COLOR_ATTACHMENT` for resolve, so **no image changes at all**, and memory and compression stay the same (no Mali cost, assumed).
  Depth/stencil, multisample color textures, cases where the format cannot be used as an attachment, and linear images on buffers are still refused.
- Not chosen: adding RenderTarget in the frontend (the `usage` the app reads would become false).
- Diagnostics: `ddgpu.c` logs up to 6 lines per session for passes into textures without RenderTarget (texture, format, usage, whether it is a view/IOSurface), and at the end of the session logs
  the count.
- **The 6 EntryNotFound lines of op 27 (`_betterDown2`, `_blendWithMaskB0`, `_maskedVariableBlur`)**: this is Core Image's normal search. CI
  looks in the stdlib library first (nil), and then in the filters library. On a real Mac the first lookup is nil too. There is nothing
  to fix, and they keep counting in the refusals count at the end of the session.
- Explaining the 62 refusals: 2 passes × (1 encoder + 27 commands) = 56, plus 6 from op 27. This patch removes the 56.

## Task 17: Safari's YouTube playback bar icons break on the GPU path, a test to tell causes apart (`-t S`) (2026-12-10)

- Symptom (gp50c): in the playback bar (one `WebKit LayerBacking` 772x72 surface) the play triangle and the time text are right, but in the place of the right-hand icons
  shapes like pieces of other icons are stamped. It is deterministic (two snaps 36 seconds apart are the same), and other icons on the same page are right.
- WebKit's GPU process and WebContent do not get a device, so this bar's pixels are **an IOSurface drawn by the guest's CPU (CoreGraphics)**, and
  the GPU path does only WindowServer's compositing.
- Hypotheses ruled out in this step
  - WebKit's display lists (`UseCGDisplayListsForDOMRendering`): WebKit on this Mac (26.3) does not use the CGDisplayList family of APIs.
    This setting cannot be turned off with a defaults key.
  - Stencil and winding direction: QuartzCore's path/mask drawing does not use depth/stencil (coverage values are added with blending into a float attachment, and
    the cover step reads them with framebuffer fetch). The passing of stencil, face and winding from the frontend down to m2v was read, and nothing was wrong.
  - Float formats that cannot be blended (tablet R32_SFLOAT): such pipelines are refused, which does not match 0 refusals.
- Remaining suspicion: Mali has no `VK_EXT_attachment_feedback_loop_layout`, so m2v's framebuffer fetch takes the shadow copy path. QuartzCore's
  path/mask drawing uses exactly this path (memoryless float attachment + fetch).
- The test to tell them apart, `avf-metal-probe -t S` (`dd_probe_coverage` and `dd_probe_cover` in `avf/gpu/remote/shaders/dd-probe.ll`): at 64x64 it draws
  (1) coverage added with blending + a cover that reads it with fetch, (2) counterclockwise front-face stencil, (3) a shape with a hole made by clockwise front-face stencil, and checks every pixel.
  On Apple Metal (`-m`) all three pictures are 0/4096 wrong.
- This task did not find a wrong translation in m2v, so no patch was made. The cause was found in the following runs (gp51~gp55 below).

## gp51, gp52 results: the cost of one WindowServer frame, playback bar icons (2026-12-10)

(The logs are not published.)

- **Maps (Task 15)**: licensed-m2v-0007 was confirmed on the tablet. Maps runs render passes on two 900x900 sRGB textures given only ShaderRead usage.
  Both now draw, and the session's refusals went from 62 to 6 (Core Image's normal nil).
- **Record coalescing (Task 16) was a small share.** gp51 (screen off, probe `-t w`): 12.2 fps with coalescing, 11.6 fps without. The records of one presentation
  went out in 4.4 writes in 0.6 ms.
- **The real cost was the compare at commit.** Sampling WindowServer for 15 seconds (601 samples), 474 main-thread samples were waiting for the encode thread in the frontend's
  `waitUntilScheduled`, and 530 encode-thread samples were in `memcmp`
  (`sync_buffer_locked`) of `nmb_command_buffer_commit`. The activity line said "commits compared 4.5 MiB in 55-60 ms": about one 1280x800 BGRA framebuffer was being read every
  frame at 80 MiB/s.
- **Fix (gp52): the display framebuffer is not compared at commit.** In WS2 the 'CA Framebuffer' the app shows directly is not written back by the app
  and not written by the guest CPU either, so the compare has nothing to find. If the app refused the display, or `/var/db/AVFRemoteMetal.fbskip` is `off`,
  it compares as before. If one buffer's compare takes over 10 ms, one line is logged.

| gp52b (same boot, probe `-t w` for 40 seconds each) | fps | Per frame | `nextDrawable` |
|---|---|---|---|
| Skipped (WindowServer sampled at the same time) | 20.2 | 49.4 ms | 32.4 ms |
| Compared as before (fbskip off) | 11.7 | 85.6 ms | 70.2 ms |
| Skipped again | **29.7** | 33.7 ms | 16.8 ms |

- In the samples after the fix (281), main-thread waits are 50 and `memcmp` 7.
- **Swapping in only the bundle**: putting a new bundle directly into the guest is refused because the boot image's trust cache lacks the new hash ("mapping process is a
  platform binary, but mapped file is not"). Only the boot image was rebuilt (about 1 minute), with the old bundle directory included as well, so that both bundles are trusted.
  The build is deterministic, so the hashes of unchanged binaries stay the same.
- **The next cost**: the probe's compare of its own CAMetalLayer drawable (320x200, 252 KiB) at commit took 12~18 ms (60 µs per 4 KiB page).
  This is assumed to be pages leaving and re-entering memory, or an uncached mapping.
- **Playback bar icons (Task 17): GPU compositing is not the cause.**
  - gp51c: with CPU compositing (AVFSoftMetal) it broke exactly as in WS2.
  - gp52/gp52b: drawing the player script's 170 paths with ImageIO/CoreSVG, and as a static page in the guest's Safari, was all right.
    Path parsing and CoreGraphics itself are right.
  - gp52c: a static page made from the playback bar's real DOM and the player CSS is right on this Mac and broken in the guest. Turning off only the SVG's
    `filter: drop-shadow(...)` makes it right. Turning off only `backdrop-filter: blur(16px)` on the pill background makes all filtered icons disappear.
    The cause is the path by which the guest's WebKit draws CSS filters on SVG.

## gp52d-gp54 results: the cause and fix of the playback bar icons (2026-12-10)

- **Cause**: when the guest's WebKit 27.2 draws SVG with CSS filters or opacity through "accelerated drawing" (`AcceleratedDrawingEnabled`, drawing into an IOSurface with CoreGraphics),
  the result disappears or is stamped in another place. On a real Mac, CoreGraphics draws IOSurface contexts with Metal, but in the guest
  WebKit's GPU process has no Metal device.
- **Fix**: accelerated drawing is turned off with two user defaults. Both are read from NSGlobalDomain, so they apply to every WebKit app.
  - `WebKitDebugAcceleratedDrawingEnabled = false`: WKPreferences without an identifier (usually an app's WKWebView)
  - `WebKit2.AcceleratedDrawingEnabled = false`: WKPreferences made with an identifier (Safari)
  - Written with `defaults write -g` (or `/Library/Preferences/.GlobalPreferences`). They go in as stage arguments when the disk is made.
  - In gp54 both Safari's static bar and the bar during real YouTube video playback were drawn correctly.
- **Giving the WebKit GPU process a Metal device (gp52d, gp52e) is blocked by the sandbox.** Putting `com.apple.WebKit.GPU` in `apps.txt` makes it start looking for a
  device, but it cannot open the vsock port (`bind port 5101: Operation not permitted`). Going this way would need a broker outside the sandbox (an XPC/Mach
  service).
- **Changing settings one at a time (gp53, `avf/tools/webprobe/avf-web-probe.m`)**: several WKWebViews are laid out in a grid, and each view turns a WebKit feature
  on or off.

| Setting | Filter test page | Playback bar |
|---|---|---|
| Default | Broken | Broken |
| `IOSurfaceLosslessCompressionEnabled=0` | Broken | Broken |
| `UseGPUProcessForDOMRenderingEnabled=0` | Blank | Blank |
| `GraphicsContextFiltersEnabled=0` | **Right** | **Right** |
| `LayerBasedSVGEngineEnabled=0` or `=1` | Broken | Broken |
| `AcceleratedDrawingEnabled=0` | **Right** | **Right** |
| `AcceleratedFiltersEnabled=1` | Broken | Broken |

  - `GraphicsContextFiltersEnabled` did not change with any defaults key (only through the app-side setting), and `AcceleratedDrawingEnabled` changes with the two keys
    above (each key name tested through the argument domain).
- **Root cause: the CoreGraphics IOSurface context in a process without a Metal device (gp55, `avf/tools/webprobe/avf-cg-probe.m`)**
  - The same scene was drawn into `CGIOSurfaceContextCreate` (where WebKit's accelerated image buffers and layer backing stores draw) and into an ordinary bitmap context, and compared
    cell by cell.
  - This Mac (macOS 26): the IOSurface context draws with the GPU, and all six cells are the same as the bitmap.
  - Guest, no device (the state of WebKit's GPU process): filled shapes, the blur style and an IOSurface image with a shadow are right, but shadow + transparency layer
    is clipped and shifted up, and `CGStyleCreateShadow2` + transparency layer (WebKit's drop-shadow) and an alpha 0.5 transparency layer (CSS opacity) are empty.
  - Guest, the same program given the AVFRemoteMetal device: only the blur style cell differs (the blur spreads to the lower left, 530 pixels), and the rest match this Mac
    down to the pixel. The blur cell is a separate bug in the remote Metal path, and does not apply to WebKit now.
  - Conclusion: macOS 27.2 CoreGraphics's device-less IOSurface path loses or moves transparency layers. A real Mac always has a GPU and does not use this path.
    WebKit's filters and SVG opacity are drawn as transparency layers, so turning off accelerated drawing (drawing into a bitmap) avoids it.
  - CPU drawing in the guest is not slow: without a device, translucent fills run at 1159 MiB/s into an IOSurface and 817 MiB/s into a bitmap. With a device,
    the IOSurface runs at 585 MiB/s and the first drawing takes 1.4 seconds (the shaders are made on the tablet).
- **With accelerated drawing off, Safari is twice as fast (gp55).** The requestAnimationFrame count of a page that moves 60 boxes every frame:

| Order | Accelerated drawing | Steady-state fps |
|---|---|---|
| 1 | Off | About 20.5 |
| 2 | On (WebKit default) | About 10.0 |
| 3 | Off | About 21.0 |

  So the off value is kept as the default.
- Remaining: this fix avoids the problem only for WebKit. Other apps that draw transparency layers into an IOSurface with CoreGraphics can hit the same problem. The root
  fix is to make the device-less IOSurface context draw like a bitmap context (a workaround on the AVFSoftMetal side), or to give the WebKit GPU process a device through a broker
  outside the sandbox.
