<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# GPU acceleration feasibility: macOS 27.2 guest in AVF on the Galaxy Tab S11 (2026-12-06)

This is a cleaned copy of the project's working notes (internal paths and the locations of run logs are left out).

Method: on the tablet, only reads were done (getprop, `vm info`, `cmd gpu vkjson`, `adb pull` of sepolicy and apex files). The pulled files were analyzed
on a Mac, and the upstream sources (AOSP kernel gzvm, crosvm, gfxstream) and the upstream macOS-DroidVM documents were read. Assumptions are marked **(assumed)**.
The evidence files (the unpacked apex, the crosvm and virtmgr string lists, the vkjson output, sepolicy) were taken off the device, so they are not published.

## Summary of conclusions

### Final verdict (2026-12-06 20:00, runs 4 and 4c): direct approach A is blocked

**GenieZone rejects registering a memory region after the VM has started, with `-EFAULT`.** A host-visible blob cannot be mapped into the guest, so
gfxstream Vulkan cannot even create an instance. This is the case "B fails (`Bad address`): drop path A" under "Summary" in the run sheet.

- Run 4 (patched virtio-gpu.ko; the guest console and logcat logs are not published)
  - The guest side passed everything: `+context_init -blob_alignment`, `PROBE param 9 BLOB_ALIGNMENT: No such file`,
    capset 3(`ringSize 0x3000 … blobAlignment 0x1000 alwaysBlob 1`), `CONTEXT_INIT gfxstream-vulkan: ok`,
    `PROBE blob 0x103000: created (bo 1, res 2)`. The diagnosis of the EINVAL in run 3 (the bit 5 clash) was right.
  - Mapping failed. Guest: `PROBE mmap failed: Invalid argument`, `response 0x1200 (command 0x208)` (RESOURCE_MAP_BLOB → ERR_UNSPEC).
  - Host (crosvm): `Failed to map blob, resource id 2, offset 0, error: … register_memory failed: … failed to add memory region
    when registering memory: Bad address (os error 14)`. The same line came for every resource from 2 to 24.
  - Resource 2 is Mesa's command ring. This blob is backed by neither udmabuf nor Mali memory but by memfd (shmem), memory that can be pinned without trouble.
    It was still rejected, so the cause is not the kind of memory but **the registration itself**: for `GZVM_SET_USER_MEMORY_REGION` (new slot, flags 0),
    EL2 rejected the `MT_HVC_GZVM_MEMREGION_PURPOSE` or `SET_MEMREGION` hypercall (the path in the GenieZone item under Question 1 below).
  - As a result, vulkaninfo gives `vkEnumeratePhysicalDevices failed with ERROR_INITIALIZATION_FAILED`, and vkhv gives `FAIL no physical device`.
- Run 4c (same guest, `--es contexts 'gfxstream-vulkan,fixed-blob-mapping=true'`)
  - This device's crosvm has a `fixed-blob-mapping` GPU option (a help string in the binary taken from the apex). With this option on,
    crosvm does not create a memslot per blob. On the first mapping it registers the whole host-visible window (8 GiB) once as anonymous memory, and the blobs are overlaid inside it with `MAP_FIXED`.
  - It can be passed without changing the app, because virtmgr appends contextTypes as they are. The argument actually passed was
    `--gpu=backend=gfxstream,context-types=gfxstream-vulkan,fixed-blob-mapping=true,surfaceless=true,vulkan=true`.
  - Same result: `lazy prepare_shared_memory_region with CacheCoherent` → `failed to prepare shared memory region: Bad address (os error 14)`.
  - Even a single region, and plain anonymous memory at that, was rejected. So adding a region after VM start is taken to be blocked regardless of slot count or memory kind.
- What could not be checked
  - What EL2 bases the rejection on is unknown. On a user build `dmesg` gives `klogctl: Permission denied`, so gzvm's `pr_err` lines cannot be seen.
    There are two candidates: because it is after start, or because it is at GPA 0x200000000 or above. The app cannot change where crosvm places the window, so the two cannot be told apart.
  - The kernel is `6.6.127-android15-8-abogkiX736NKOSACZK3-4k`, and gzvm is a vendor module (`gzvm`, 61440 bytes).
- The path that remains
  - Only memory registered at VM creation can be shared with the guest: guest RAM, and `customMemoryBackingFiles` (registered at creation, unconfirmed).
  - So the only way to use the GPU is path B, where the app becomes the renderer (it receives guest commands over vsock or shared RAM and runs them on Mali). That is months of work (Questions 3 and 4, "Phased plan").
  - This path uses only guest RAM (in the manner of BLOB_MEM_GUEST) or a window registered at creation.
- Run 5 with the 6.18 kernel was not done. The failure comes from the host's memslot registration, so the guest kernel does not matter.

### Measurements (2026-12-06 18:00, Linux guest experiment runs 1 to 3; the run sheet is not published)

In the old summary below, **the second item (host-visible would be blocked by GenieZone) was partly wrong in its reasoning**, and these results replace the other verdicts too.

- **GpuConfig accepted, gfxstream + Mali works: confirmed.** gfxstream attached to Mali inside the crosvm started by the sideloaded app.
  - logcat: `Selecting Vulkan device: Mali-G925-Immortalis MC12, Version: 1.3.278`, `Using Vulkan externalMemoryMode: AndroidAHB`,
    `Gfxstream initialized successfully!`
  - Guest: `+virgl +edid +resource_blob +host_visible`, `+context_init`, capset `id 3` (gfxstream-vulkan, max-size 112),
    `Host memory window: 0x200000000 +0x200000000` (8 GiB). In 2D, too, `+resource_blob +host_visible` are on.
- **Host-visible memory goes to udmabuf.** The gfxstream feature list has `VulkanAllocateHostVisibleAsUdmabuf: enabled
  (IsAndroidKernel6_6() && HasUdmabufDevice())` and `ExternalBlob: enabled`.
  - What is mapped into the guest is udmabuf (ordinary shmem pages), not Mali kbase's VM_IO/VM_PFNMAP mapping.
  - So the worry that "gzvm `pin_user_pages` cannot pin Mali memory" **most likely does not apply.**
  - One question remains: **memslots at runtime** (does GenieZone accept a new region when a blob is mapped inside the host-visible window).
- **crosvm abort (run 1)**: when the guest fbdev console created a 1280x1024 ColorBuffer, gfxstream went
  `Format VK_FORMAT_B8G8R8A8_UNORM [44] is not supported` → `Failed to create ColorBuffer:2 format:6` → SIGABRT in the `v_gpu` thread.
  - This device's gfxstream/Mali combination cannot create a B8G8R8A8 ColorBuffer, and when that fails the whole crosvm dies.
  - The guest display path must use an RGBA format. In the experiments fbdev is turned off.
- **All blobs EINVAL (run 3): the cause is a feature bit clash.** It is not a host or GenieZone problem.
  - This device's crosvm predates upstream crosvm 04a984836712 (2026-07-14). It unconditionally turns on its own non-standard
    `VIRTIO_GPU_F_FENCE_PASSING` (bit 5) for 3D devices.
  - Linux 7.2+ (commit 7b5121c3374e, 2026-05-20) reads bit 5 as `VIRTIO_GPU_F_BLOB_ALIGNMENT`. It then reads the value at config space offset 16 as
    `blob_alignment`, but this crosvm's `virtio_gpu_config` is 16 bytes, so the value is 0.
  - `IS_ALIGNED(size, 0)` in `verify_blob` is false for every nonzero size, so every `RESOURCE_CREATE_BLOB` gets EINVAL before it reaches the host.
  - Evidence: `-blob_alignment` in 2D (not 3D), `+blob_alignment` with gfxstream. Mesa's request (HOST3D, MAPPABLE, blob_id 0,
    no cmd) passes every other check. The crosvm log has no blob lines.
  - Fix: a virtio-gpu.ko (7.3) patched to ignore bit 5, or Linux 6.18, which lacks this feature. Checked in run 4
    (the patch script is in the experiment folder and is not published; run sheet "Round 2").
- **Updated verdict**: only one barrier is left, "memslots at runtime" (checked by `PROBE … mmap` in run 4, B1, and phase C).
  - If it passes, direct approach A has no host-side barrier left. What remains is the amount of guest-side work (Question 3) and the display problem (a sideloaded app cannot see the scanout).
  - For the display, the app can read the frames back and draw them.

### Summary from the first investigation (2026-12-06 morning, static analysis)

- **The virtio-gpu device will likely attach.** This device's crosvm includes rutabaga, with the backends 2D, gfxstream (statically linked, Vulkan and GLES) and cross-domain.
  virglrenderer is not there. virtmgr passes `GpuConfig` as `--gpu=…`. The SELinux domain of the crosvm started by a sideloaded app is
  `untrusted_app_all_virtmgr_crosvm`, which belongs to `gpu_sphal_domain`, so it can use `/dev/mali0` and `vulkan.mali.so`.
- **gfxstream Vulkan needs host-visible memory, which GenieZone will likely block.** First, mapping a blob needs one more memslot registered at
  runtime, and whether EL2 accepts that is unknown. Second, gzvm handles stage-2 faults with `pin_user_pages(FOLL_LONGTERM)`,
  but the mmaps of Mali and dma-buf are VM_IO/VM_PFNMAP and are expected not to be pinnable (assumed). Mali also lacks `VK_EXT_external_memory_host`,
  so gfxstream's workaround mode (allocate host memory and import it into Vulkan) cannot be used either.
- **A sideloaded app cannot see the virtio-gpu display (scanout).** crosvm registers the Android display with `virtualizationservice`, but
  under the SELinux policy the only app domain that can find and call that service is `vmlauncher_app` (the Terminal app, priv-app only).
- So the direct "virtio-gpu + gfxstream + guest Metal" approach is **nearly impossible on this device for now**. Only one GPU path has no platform barrier:
  **API remoting with the app as the renderer**. The guest's Metal calls are serialized and sent over vsock, and metal2vulkan inside the app runs them on Mali Vulkan and
  shows the result in a SurfaceView. It is months of work.
- **For now, the honest answer is to keep and polish the CPU path.** But the core of Question 1 (adding a memslot at runtime, mapping Mali memory)
  can be checked with a Linux guest within 1 to 2 days ("Next experiment" at the bottom).

---

## Question 1. Does this device's AVF accept a GpuConfig for an unprotected custom VM, and what does the guest see

**Verdict**
- **Configuration path: accepted (certain from static evidence; running it is unconfirmed).** virtmgr is built with paravirtualized_devices and turns `GpuConfig` into crosvm
  arguments. There are no check strings that test the app kind or permissions for GPU or display.
- **Usable backends and context types**
  - The backends are `2d` and `gfxstream`. `virglrenderer` is only parsed as a name; there is no backend code.
  - The context types are `gfxstream-vulkan`, `gfxstream-gles`, `gfxstream-composer`, `cross-domain`.
  - `virgl`, `virgl2`, `venus`, `drm`, `magma` exist only in crosvm's name table and have no implementation (assumed: there are no implementation source path strings).
- **What the guest sees (assumed, based on crosvm defaults)**
  - A virtio-gpu PCI device (1AF4:1050) attaches on CAM bus 0 and uses INTx.
  - The features EDID and RESOURCE_BLOB are always on; with gfxstream, VIRGL (3D), RESOURCE_UUID and CONTEXT_INIT are added.
  - The capsets are gfxstream-vulkan (id 3) and others.
  - The host-visible shared memory region (shmid 1) appears as a 64-bit BAR. The default size `pci_bar_size` is 8 GiB, which fits easily in our VM's
    MMIO64 window (0xff_0000_0000 bytes from 0x1_0000_0000).
- **Does a host-visible blob need a second memory region: yes.** At least one more memslot is needed at runtime.
  - aarch64 crosvm appears to register the whole BAR at once as a "prepared region" (arena) on the first mapping (assumed). Otherwise it uses one slot per blob.
  - This registration goes with `flags=0` (not GUEST_MEM), after the VM has started. It is a different request from the `customMemoryBackingFiles` failure (at VM creation, a GUEST_MEM region),
    so that failure alone does not settle the question.
  - Even if registration works, the step that maps Mali memory pages into stage 2 is expected to be blocked (evidence below).

**Evidence**
- **AVF binaries**: `/system/apex/com.android.virt.apex` (versionCode 370399999) was pulled with `adb pull` and its EROFS unpacked
  (`fsck.erofs --extract`). This was done because `/apex/com.android.virt/bin/crosvm` cannot be read directly with shell permissions.
  - The requireNativeLibs of `apex_manifest.pb` lists `libEGL.so`, `libGLESv2.so`, `libvulkan.so`. They are not in the NEEDED of crosvm (13.6 MB), so
    they are dlopened at runtime.
  - rutabaga source paths inside crosvm: `rutabaga_gfx/src/gfxstream.rs`, `rutabaga_2d.rs`, `cross_domain/mod.rs`, `rutabaga_core.rs`.
    `virgl_renderer.rs`: **0 hits**.
  - The gfxstream host is statically linked: `gfxstream::host::vk::VkEmulation::…`, `hardware/google/gfxstream/host/virtio_gpu_frontend.cpp`,
    `int stream_renderer_init(struct stream_renderer_param *, uint64_t)`.
  - Help text and options: `backend=(2d|virglrenderer|gfxstream)`, `pci-bar-size`, `fixed-blob-mapping`, `external-blob`, `system-blob`, `udmabuf`,
    `context-types`, `renderer-features`.
  - Commands: `ResourceCreateBlob`, `ResourceMapBlob`, `ResourceUnmapBlob`, `SetScanoutBlob`, `CtxCreate`, `Submit3d`, `GetCapset`.
  - Display: `external/crosvm/gpu_display/src/gpu_display_android.rs`, `ANativeWindow_*`, `setDisplayService`,
    `Failed to register display service`, `Failed to find virtualization service`.
  - memslot: `lazy prepare_shared_memory_region failed`. Hypervisor: `GeniezoneVcpu`, `/dev/gzvm`.
- **virtmgr**
  - AIDL fields: `backend contextTypes pciAddress rendererUseEgl rendererUseGles rendererUseGlx rendererUseSurfaceless rendererUseVulkan`,
    `rendererFeatures`, `displayConfig`, `gpuConfig`, `customMemoryBackingFiles`.
  - crosvm argument templates: `--gpu=`, `context-types=`, `renderer-features=`, `gles=true`, `vulkan=true`, `surfaceless=true`,
    `displays=[[mode=windowed[…,…],dpi=[…,…],refresh-rate=…]]`, `--android-display-service=`,
    `--file-backed-mapping …,addr=…,size=…,rw,ram`, `--pcimem=[start=0x2c000000,size=0x2000000],cam=[start=0x2e000000,size=0x1000000]`.
- **This cannot be tested with `vm run` JSON.** The JSON keys of vm and virtmgr are only `kernel initrd params bootloader pflash disks protected memory_mib
  cpu_topology devices console_input_device usb_config instance_id smbios`; there is no gpu or display. The test has to be done from the app (createVm).
- **Framework** (the virtualization classes of the device framework, read with dexdump)
  - The fields of `android.system.virtualizationservice.GpuConfig` are as above.
  - `VirtualMachineRawConfig` has `gpuConfig`, `displayConfig` and `audioConfig` fields. The app's stub does not have them yet.
  - There are `IVirtualMachine.addDisplay/getDisplays/removeDisplay(DisplayConfig)` and `IVirtualMachine.connectVsock(int)`.
- **Terminal app** (AOSP `VmLauncherService.kt` lines 364-378)
  - The gfxstream settings are `backend=gfxstream`, `vulkan=true`, `surfaceless=true`, `egl/gles=false`,
    context types `gfxstream-vulkan` and `gfxstream-composer`. A comment says "taken from the cuttlefish settings".
  - These settings are on only when a test marker file exists on the sdcard. So Google, too, treats it as experimental.
  - The display is attached in `DisplayProvider.kt` lines 42-75 in this order: `ServiceManager.waitForService("android.system.virtualizationservice")`
    → `IVirtualizationServiceInternal.waitDisplayService()` → `ICrosvmAndroidDisplayService.setSurface()`.
- **SELinux** (`plat_sepolicy.cil`, `plat_service_contexts`, pulled from the device)
  - The type of `android.system.virtualizationservice` is `virtualization_service`. The only domains that can find this service are
    `crosvm_domain`, `virtualizationmanager_domain`, `virtualizationservice`, `vmlauncher_app`, and `ker_app` in system_ext.
    There is also `neverallow shell virtualization_service find`.
  - The only app domain that can make binder calls to `virtualizationservice` and `crosvm_domain` is `vmlauncher_app`
    (the others are surfaceflinger, shell, dumpstate).
  - `vmlauncher_app` is assigned in seapp only to `isPrivApp=true name=com.android.virtualization.terminal`. So a sideloaded
    app (untrusted_app) **cannot get the display service**. `pm grant` and `hidden_api_policy` cannot change SELinux.
  - The crosvm side, on the other hand, is open. `crosvm_domain` includes `untrusted_app_all_virtmgr_crosvm`, and `gpu_sphal_domain` includes this domain too.
    - There is `allow gpu_sphal_domain gpu_device (chr_file … open map)`; `/dev/mali0` is labeled `gpu_device`, with permissions crw-rw-rw-.
    - `allow crosvm_domain same_process_hal_file (file … execute)`, `allow crosvm_domain hal_graphics_allocator_server (binder (call))`,
      and `allow crosvm_domain udmabuf_device (chr_file …)` are there too, and `/dev/udmabuf` exists.
- **GenieZone**
  - crosvm source (GenieZone hypervisor module `geniezone/mod.rs` lines 591-631, 910-961)
    - Regions at VM creation are registered with the purpose `GZVM_USER_MEM_REGION_GUEST_MEM`.
    - `add_memory_region` at runtime calls `GZVM_SET_USER_MEMORY_REGION` with `flags = 0` on a new slot.
    - fd mappings inside a prepared region (`add_fd_mapping`) are implemented too.
  - AOSP kernel gzvm (android16-6.12 `drivers/virt/geniezone/gzvm_vm.c`, `gzvm_mmu.c`, `arch/arm64/geniezone/vm.c`)
    - `GZVM_MAX_MEM_REGION 10`, and there is no check that blocks registration after VM start. The region size must equal the VMA size (`size != mem->memory_size` → -EINVAL).
    - The purpose hypercall is `MT_HVC_GZVM_MEMREGION_PURPOSE(vm_id, gpa, size, flags)`; if EL2 rejects it, the result is `-EFAULT` (= "Bad address").
    - Demand-paging faults are handled with `pin_user_pages(hva, 1, FOLL_HWPOISON | FOLL_LONGTERM | FOLL_WRITE, …)`, and a failure gives -EFAULT.
    - GUP rejecting VM_PFNMAP/VM_IO VMAs is normal kernel behavior. Mali kbase's CPU mappings and the mmap of dma-buf heaps (`remap_pfn_range`) are
      such VMAs (assumed; the driver source was not read).
  - gfxstream strings in crosvm
    - `gfxstream-ringblob-shmem-`: the command ring blob is shmem. It has struct pages, so it can be pinned.
    - `If enabled, allocates host private memory and uses VK_EXT_external_memory_host to handle Vulkan VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT allocations.`
      and `VK_EXT_EXTERNAL_MEMORY_HOST is not supported, cannot use VulkanAllocateHostMemory`: this mode cannot be used on Mali (Question 2).
  - Conclusion: mapping the ring may work, but the step that exposes Vulkan's HOST_VISIBLE memory (allocated by Mali) to the guest is expected to be blocked (assumed; to be checked in phase C of the next experiment).
  - **Corrected by measurement (2026-12-06 18:00)**: gfxstream allocates HOST_VISIBLE memory in udmabuf with `VulkanAllocateHostVisibleAsUdmabuf`.
    What the guest sees is not Mali's PFNMAP mapping, so the pin_user_pages worry above most likely does not apply.
    Only the runtime memslot question remains ("Measurements" at the top).
- **`vm info`**: `Both protected and non-protected VMs are supported. Hypervisor version: GenieZone`, `/dev/kvm does not exist`.

## Question 2. Host side: the Vulkan gfxstream runs on, the process, the SELinux domain, and obstacles on a user build

**Verdict**
- **Vulkan implementation**: Mali-G925-Immortalis MC12, Vulkan 1.3.278, driver `v1.r49p1-03bet0` (kernel `mali_kbase_mt6991_r49`, `/vendor/lib64/hw/vulkan.mali.so`).
- **Where it runs**: inside the crosvm process. gfxstream is statically linked and dlopens libvulkan. crosvm is a child of the app's virtmgr, so the domain is `untrusted_app_all_virtmgr_crosvm`, and
  the policy allows GPU use (Question 1).
- **A user build (`ro.debuggable=0`) does not block the GPU path.** The feature ships in the release binaries, and the Terminal app's sdcard gate is only the app's own logic, not a virtmgr check.
- **The real obstacles** are the GenieZone memory problem from Question 1 and Mali's missing features.
  - `VK_EXT_external_memory_host` is missing. So gfxstream's HostAllocation and SystemBlob cannot be used for HOST_VISIBLE allocations.
  - BC texture compression (`textureCompressionBC`) is 0. If a Metal app uses BC textures, emulation is needed.

**Evidence**
- `adb shell cmd gpu vkjson`
  - apiVersion 1.3.278, vendorID 0x13b5, driverInfo `v1.r49p1-03bet0.f8a98b…`, 158 extensions.
  - Extensions present: `VK_KHR_external_memory_fd`, `VK_EXT_external_memory_dma_buf`, `VK_ANDROID_external_memory_android_hardware_buffer`,
    `VK_KHR_timeline_semaphore`, `VK_EXT_image_drm_format_modifier`, `VK_EXT_queue_family_foreign`, `VK_EXT_transform_feedback`.
  - Extensions missing: `VK_EXT_external_memory_host`, `VK_EXT_robustness2`.
  - Memory types: 0x7 (DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT), 0xb (+CACHED), 0x11 (LAZILY_ALLOCATED), 0x21 (PROTECTED).
- getprop: `ro.hardware.vulkan=mali`, `ro.hardware.egl=mali`, `ro.gfx.driver.0=com.samsung.gamedriver.mt6991`, `ro.build.type=user`,
  `ro.debuggable=0`, `ro.boot.hypervisor.version=GenieZone`.
  - The game driver package is for app processes. The native crosvm is expected to use the driver in `/vendor` (assumed).
- Not checked: whether gfxstream really creates a Vulkan instance in the crosvm domain. If Mali's user space has to open more devices or services,
  SELinux denials can happen. Phase B of the next experiment checks this with the avc messages in logcat.

## Question 3. What the macOS guest needs, what can be used from upstream, and what is missing

**Verdict**: the guest side of the direct approach (virtio-gpu + gfxstream) is three pieces. The third (Metal → Vulkan) is almost all in upstream; the second (a gfxstream Vulkan guest
for Darwin) nobody has built. But this path only means something if the GenieZone barrier from Question 1 is lifted.

| Part | Upstream reuse | Missing | Effort (assumed) |
|---|---|---|---|
| virtio-gpu IOKit driver | `overlay/droidvm/drivers/NativeVirtioGpu/NativeVirtioGpu.cpp` (290 lines, virtio-pci 2D scanout, BSD-2-Clause-Patent) and `NativeVirtioPci.h` (243 lines). For 3D, Droid-VM's `DroidVMVirtioGpu.{h,cpp}` (368 lines, shared control queue, fence) and `DroidVMVirtioGpu3D.cpp` (981 lines, capset 6 DRM native context, guest page blobs) | Port to our CAM bus (`AVFVirtioPci.h`). gfxstream capset 3 instead of capset 6 (drm2kgsl). `CONTEXT_INIT`, `RESOURCE_CREATE_BLOB(HOST3D)`, `RESOURCE_MAP_BLOB`, mapping the host-visible BAR into user space with an IOMemoryDescriptor, a user client | 3 to 5 weeks |
| Vulkan ICD (guest, gfxstream protocol) | None. The platform layer of Mesa `src/gfxstream/guest` (gfxstream_vk) covers only Linux, Fuchsia and kumquat | A Darwin `VirtGpuDevice` backend (IOKit user client), an arm64e Darwin build, ring (ASG) mapping, synchronization | 2 to 3 months |
| Metal → Vulkan | The NativeMetal front end and metal2vulkan (Rust), `patches/metal2vulkan-macos/0001-0007`. Upstream runs WindowServer on this (on top of turnip). The Metal registration process is the same as in our `AVFSoftMetal` | Run on gfxstream_vk instead of turnip. Upstream's zero-copy IOSurface import (`VkImportMemoryHostPointerInfoEXT` → turnip `CREATE_BLOB_USER`, guest pages) cannot be used with gfxstream and Mali, so every update needs a copy. BC textures | 1 to 2 months |
| Display | Our DroidVMDisplay + AVFDisplayLink (already working) | The app cannot see the scanout (Question 1), so read the GPU result back into the guest with `TRANSFER_FROM_HOST_3D` and send it over the existing tile stream | 1 to 2 weeks |

- How upstream's GPU path changed (`docs/TODO-gpu.md`, `docs/k27-virtio-gpu-3d-plan.md`)
  - At first it used a KGSL proxy device (`--droidvm-gpu`). From 2026-11-02 it switched to virtio-gpu 3D (capset 6) → host virglrenderer drm2kgsl → KGSL.
  - Both assume **a modified crosvm and virglrenderer (Adreno only) on the phone side**. This device's crosvm has no virglrenderer, so neither can be used as is.
  - According to `docs/k27-gpu-cpu-copy-audit.md`, upstream's zero-copy display is guest page blobs + host udmabuf import + a blit into crosvm's Android window.
    Our app cannot get that window (the display service).
- **Upstream evidence for API remoting**: m2vsim in `TODO.md:48`.
  - WindowServer's `nmb_*` calls (the boundary between the NativeMetal front end and the metal2vulkan bridge) were recorded as a trace and **replayed on the phone host** with a Linux build of the same bridge.
  - For a heavy frame (192 draws), the guest took 7.36 ms and a host big core 1.75 ms.
  - So the `nmb_*` boundary can be serialized, and metal2vulkan runs on the Android host's Vulkan. But `tools/m2vsim` has not been published.
- **Licenses**: upstream macOS-DroidVM and the Droid-VM drivers are BSD-2-Clause-Patent or MIT (reusable with attribution).
  The license of metal2vulkan could not be confirmed from this material. It must be checked before reuse.

## Question 4. Intermediate gains cheaper than full Metal-on-Vulkan

**Verdict**: virtio-gpu 2D scanout gains nothing (the app cannot see it). The cause of today's slowness is not transport but WindowServer's CPU compositing
(`CA::OGL::SW`). So the cheap gains are limited to polishing the CPU path. **For now, the CPU path is the only honest answer.**

1. **Display resolution and scaling**: run the guest at a lower resolution (for example 1280x800, or lower) and let Android HWC or the GPU scale it up with SurfaceView `setFixedSize`.
   WindowServer's cost goes down roughly in proportion to the fewer composited pixels (assumed). Only the app changes; a few days of work.
2. **GPU for the app-side display**: today the app draws on a Canvas with a ColorMatrix (R/B swap). Uploading tiles to a GLES texture (`GL_BGRA_EXT`) or a HardwareBuffer lets the Android GPU do the swap and
   the scaling. It only saves app CPU, so the felt gain is small.
3. **Transport**: first measure whether hvc2 (the log console) is the bottleneck (bytes/s between UXF1s and the kext's copy time). If it is, do one of two things.
   - vsock (`IVirtualMachine.connectVsock`; the guest virtio-vsock 1053 is already attached, but a new driver for XNU is needed)
   - tile compression (LZ4)
4. **Less compositing**: measure the effect of the ROI hook on a moving screen (the README says "no comparison measurement yet"). Measure reduced transparency and turning off backdrop blur again, while moving
   (on an idle screen there was no difference).
5. **(Idea, not recommended)** Put metal2vulkan on a software Vulkan (lavapipe, SwiftShader) inside the guest and composite with 8 vCPUs. Both the JIT permission (WindowServer uses the hardened runtime) and
   the gain are uncertain, and the work is the same as the Metal part of the direct approach.
6. **(The realistic way if a real GPU is wanted)** The app renderer (API remoting). This is path B in "Phased plan" below.
   - It needs none of virtio-gpu, gfxstream, GenieZone memslots or the display service. The app can already use Mali Vulkan and its own Surface.
   - Cost: guest memory cannot be shared, so buffer, texture and IOSurface contents must be copied over the stream whenever they change. Synchronous round trips (getters, readback) must also be reduced.
   - gfxstream GLES's pipe transport (`TRANSFER_TO_HOST` without blobs) also works without hostmem in theory, but it needs Metal → GLES translation, so it is worse than path B.

## Phased plan and effort

| Phase | Contents | Effort | Condition |
|---|---|---|---|
| 0 | Next experiment (Linux guest phases A to C): GpuConfig acceptance, features, runtime memslot, Mali HOST_VISIBLE mapping | 1 to 2 days | None |
| C (CPU path) | Items 1 to 4 of Question 4: resolution and HWC scaling, transport measurement, ROI measurement | a few days to 2 weeks | None. Can start now |
| A (direct approach) | virtio-gpu 3D kext → Darwin gfxstream_vk → metal2vulkan port → readback display | 4 to 6 months or more | Only if B and C of phase 0 **both** pass |
| B (app renderer) | ① guest vsock (or multi-port console) driver (1 to 2 weeks) ② serialization of the NativeMetal front end's `nmb_*` calls (4 to 6 weeks) ③ an Android build of metal2vulkan in the app + Mali + SurfaceView display (4 to 8 weeks) ④ IOSurface and buffer sync, fewer round trips (3 to 4 weeks) ⑤ performance tuning | 3 to 5 months | No platform barrier. Risks: copy bandwidth, BC textures, the metal2vulkan license |

Recommended order: proceed with C now. Run the phase 0 experiment once. If the result is "memslot rejected" or "Mali mapping fails", drop A, and consider B only if the GPU is truly needed
(after first weighing that it is months of work).

## Next experiment (checks Question 1, run on the tablet)

Goals: ① whether the VM starts with a GpuConfig from a sideloaded app, and which features the guest sees ② whether GenieZone accepts adding a memslot at runtime (host-visible mapping)
③ whether the guest can touch HOST_VISIBLE memory allocated by Mali. Do this after stopping the running macOS VM (one app runs only one VM).

**App changes (separate branch)**
1. Add stubs.
   - `stubs/android/system/virtualizationservice/GpuConfig.java`: `String backend; String[] contextTypes; String pciAddress; String rendererFeatures;
     boolean rendererUseEgl, rendererUseGles, rendererUseGlx, rendererUseSurfaceless, rendererUseVulkan;`
   - Add `public GpuConfig gpuConfig;` to `VirtualMachineRawConfig`. The stub is only for compiling, so `displayConfig` can be left out if unused
     (it is null in the real class).
   - Field names and types match the device framework.
2. Add intent extras.
   - `gpu=2d`: `backend="2d"`, no contextTypes.
   - `gpu=gfxstream`: `backend="gfxstream"`, `contextTypes={"gfxstream-vulkan"}`, `rendererUseVulkan=true`, `rendererUseSurfaceless=true`, the rest false.
   - The same as the Terminal app's settings (composer can be left out).
3. Add a Linux mode.
   - `raw.kernel` is the Alpine `Image` (7.3.7-1-virt), `raw.initrd` is `initramfs-virt`. Both are already in the work folder, and they were checked to contain `virtio-gpu.ko`, `drm*.ko`,
     `virtio_dma_buf.ko` and busybox `modprobe`.
   - `raw.params = "console=ttyS0 rdinit=/bin/sh loglevel=7"`, `consoleInputDevice="ttyS0"`, no disk, `memoryMib=1024`, 1 vCPU.

**Phase A: device and features (without Mesa)**
1. Start the app with `gpu=2d`, and run the following in the console.
   ```
   modprobe virtio-gpu; dmesg | grep -i -E 'virtio|drm'
   ls /sys/class/drm; cat /sys/bus/pci/devices/*/vendor /sys/bus/pci/devices/*/device
   ```
2. Repeat with `gpu=gfxstream`.
3. Criteria:
   - If the VM starts and PCI shows `0x1af4`/`0x1050`, **GpuConfig is accepted**. If createVm fails, look for virtmgr and crosvm errors in logcat.
   - If gfxstream shows the following, 3D and the host-visible window are advertised.
     `[drm] features: +virgl +edid +resource_blob +host_visible`, `[drm] features: +context_init`,
     `[drm] Host memory window: 0x… +0x200000000` (8 GiB), `number of cap sets` (including gfxstream-vulkan id 3).
   - In 2D, `-virgl … -host_visible` is expected.
4. Host log: `adb logcat -d | grep -i -E 'crosvm|virtmgr|gfxstream|rutabaga|avc:.*crosvm'`. If gfxstream cannot open Vulkan, it shows up here
   (`Failed to create Vulkan device`, SELinux avc).

**Phase B: runtime memslot (host-visible mapping)**
1. Put the gfxstream Vulkan guest driver into the guest.
   - Build Mesa ≥ 24.2 for aarch64 musl with `-Dvulkan-drivers=gfxstream -Dgallium-drivers= -Dplatforms=`, or use a distribution package if one exists (assumed; needs checking).
   - Put it, with `vulkaninfo` from vulkan-tools, into the initramfs or an extra disk, because the VM has no network.
2. Run: `VK_DRIVER_FILES=/…/gfxstream_vk_icd.aarch64.json vulkaninfo --summary`
3. Criteria:
   - If the device name shows Mali-G925, the ring blob (shmem) mapping, and so the **runtime memslot, passed**.
   - If it is rejected, the crosvm log shows `lazy prepare_shared_memory_region failed` or `Bad address`, or the guest hangs, or crosvm dies.
     Something like the README's `unknown gzvm exit reason` is expected.

**Phase C: Mali HOST_VISIBLE memory**
1. Run a small Vulkan program (about 80 lines, headless).
   - Allocate HOST_VISIBLE|COHERENT memory, `vkMapMemory` it, and write a pattern.
   - Copy it to another HOST_VISIBLE buffer with `vkCmdCopyBuffer`, wait for the fence, then read it back and compare.
2. Criteria:
   - If the values match, guest mapping of Mali memory works. Only then consider path A.
   - If the guest hangs or crosvm dies on the first access, the gzvm `pin_user_pages` and VM_IO problem (assumed) is confirmed.

Add a summary of the results to the "Verdict" of Question 1 in this document.

**Result (2026-12-06 18:00)**: phase A passed (both 2d and gfxstream). gfxstream initialized on Mali. Phase B was blocked before blob creation by the guest kernel's misreading of blob_alignment
(the crosvm bit 5 clash), so the runtime memslot has not been tested yet. Details are in "Measurements" at the top and in the run sheet's "Round 2".
