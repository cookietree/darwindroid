// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-FileCopyrightText: 2026 ArmVirtPlatform contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// AVFDisplayLink: shows the guest's framebuffer in the Android app that started the VM (avf/app/README.md).
//
// The Android AVF VM on this tablet (crosvm on MediaTek GenieZone) has no display device, and GenieZone takes a single guest memory
// region per VM, so the app cannot map shared memory into the guest either. What the app does get is the VM's log console: the
// third virtio console (hvc2), whose output AVF hands to whoever creates the VM as a pipe. The app asks the firmware for a
// framebuffer (darwindroid.fb=WxH on the kernel command line, edk2 patch 0002), DarwinBoot passes it to XNU as the boot framebuffer, and
// this driver copies it thirty times a second, finds the 64x64 tiles that changed since the last copy and writes them to that
// console:
//
//   u32 magic, u16 x, u16 y, u16 w, u16 h, u32 length          (little endian, 16 bytes)
//   'UXM1'  mode: the framebuffer is w x h; no payload           (once, first)
//   'UXT1'  tile: w*h pixels B8G8R8X8, rows packed
//   'UXF1'  the tiles of one copy are complete; no payload
//
// Nothing starts without a boot framebuffer, so a VM started by `vm run` (no darwindroid.fb) is unaffected. avf-display=0 disables the
// driver; avf-display-port=N picks another virtio console (default: the last one).
//
// The lease (gp48): with WindowServer on the tablet's GPU showing the display itself (avf-gpu-ws=2, the app's overlay over this
// stream), the boot framebuffer holds a still picture under the overlay, and copying its 4 MiB out of write-combined (uncached)
// memory thirty times a second only costs kernel_task's time (about 5 ms a copy on the tablet, as DroidVMDisplay's reads of such
// memory take). AVFRemoteMetal, in WindowServer, writes the sysctl debug.avf_display_lease (milliseconds, at most 10000) once a
// second while the app shows the display: until the lease runs out the copies come every avf-display-slow-ms (default 500; 0 keeps
// the period always). WindowServer gone, the lease runs out within seconds and the period is the normal one again. Reading it gives
// the lease's milliseconds left; debug.avf_display_scans the copies so far and how many of them came in a lease.
//
// Transmission is polled, one descriptor at a time, through a physically contiguous buffer; the receive queue is enabled (crosvm's
// console wants both) but given no buffers.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include "../AVFVirtioBlock/AVFVirtioPci.h"

extern "C" {
// For a debugger or a memory dump: copies taken, tiles sent, transmit stalls.
volatile uint64_t avf_display_frames = 0;
volatile uint64_t avf_display_tiles = 0;
volatile uint32_t avf_display_stalls = 0;
volatile uint64_t avf_display_slow_frames = 0;   // of avf_display_frames, those taken while a lease ran (see "the lease")
}

namespace {
constexpr unsigned tileSide = 64;
constexpr unsigned stagingSize = 512 * 1024;
// One copy every 33 ms, counted from the start of the last one: DroidVMDisplay swaps at 30 Hz. (A 50 ms sleep after each copy made
// about 16 frames a second on a window drag, 2026-12-06.) avf-display-ms=N changes it.
constexpr unsigned defaultPeriodMs = 33;
constexpr uint16_t receiveQueue = 0, transmitQueue = 1;
constexpr uint32_t magicMode = 0x314d5855, magicTile = 0x31545855, magicFrame = 0x31465855;   // "UXM1" "UXT1" "UXF1"
enum : uint16_t { descriptorNext = 1, descriptorWrite = 2 };
struct Descriptor { uint64_t address; uint32_t length; uint16_t flags; uint16_t next; };
struct Header { uint32_t magic; uint16_t x, y, w, h; uint32_t length; };
static_assert(sizeof(Descriptor) == 16 && sizeof(Header) == 16, "wire layout");
// One 4 KiB page per queue (at most 32 entries): descriptors at 0, the available ring at 1024, the used ring at 2048.
enum : unsigned { availableAt = 1024, usedAt = 2048, queuePage = 4096 };
inline void dmaBarrier() { __asm__ volatile("dmb osh" ::: "memory"); }

// The lease (see the top): mach_absolute_time() until which the copies are slow, 0 none.
uint64_t leaseUntil = 0;
constexpr int leaseMostMs = 10000;
int leaseLeftMs()
{
  const uint64_t until = __atomic_load_n(&leaseUntil, __ATOMIC_RELAXED), now = mach_absolute_time();
  uint64_t left = 0;
  if (until > now) absolutetime_to_nanoseconds(until - now, &left);
  return static_cast<int>(left / NSEC_PER_MSEC);
}
int leaseHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *request)
{
  int value = leaseLeftMs();
  int error = sysctl_handle_int(oid, &value, 0, request);
  if (error || !request->newptr) return error;
  if (value < 0) value = 0;
  if (value > leaseMostMs) value = leaseMostMs;
  uint64_t interval = 0;
  nanoseconds_to_absolutetime(static_cast<uint64_t>(value) * NSEC_PER_MSEC, &interval);
  __atomic_store_n(&leaseUntil, value ? mach_absolute_time() + interval : 0, __ATOMIC_RELAXED);
  return 0;
}
int scansHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *request)
{
  char text[64];
  snprintf(text, sizeof text, "%llu copies, %llu in a lease", static_cast<unsigned long long>(avf_display_frames),
           static_cast<unsigned long long>(avf_display_slow_frames));
  return sysctl_handle_string(oid, text, 0, request);
}
// Spelled out as DroidVMDisplay's (avf/patches/macos-droidvm/0003): the kernel's SYSCTL_PROC marks a node permanent, which
// sysctl_register_oid refuses. Anybody may write the lease: WindowServer runs as _windowserver.
struct sysctl_oid leaseOid = {
  .oid_parent = &sysctl__debug_children, .oid_number = OID_AUTO,
  .oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2),
  .oid_arg1 = nullptr, .oid_arg2 = 0, .oid_name = "avf_display_lease", .oid_handler = leaseHandler, .oid_fmt = "I",
  .oid_descr = "AVFDisplayLink: milliseconds of slow copies (the app shows the display itself)", .oid_version = SYSCTL_OID_VERSION,
};
struct sysctl_oid scansOid = {
  .oid_parent = &sysctl__debug_children, .oid_number = OID_AUTO,
  .oid_kind = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2),
  .oid_arg1 = nullptr, .oid_arg2 = 0, .oid_name = "avf_display_scans", .oid_handler = scansHandler, .oid_fmt = "A",
  .oid_descr = "AVFDisplayLink: framebuffer copies so far", .oid_version = SYSCTL_OID_VERSION,
};
}

class AVFDisplayLink : public IOService {
  OSDeclareDefaultStructors(AVFDisplayLink)
  IOMemoryMap *bus = nullptr;
  IOMemoryMap *framebufferMap = nullptr;
  avf_pci::Transport transport;
  IOBufferMemoryDescriptor *queueMemory = nullptr;
  IOBufferMemoryDescriptor *staging = nullptr;
  uint64_t queuePhysical = 0;
  uint64_t stagingPhysical = 0;
  uint8_t *current = nullptr;      // this period's copy of the framebuffer, cached memory
  uint8_t *shadow = nullptr;       // what the app has
  size_t frameBytes = 0;
  uint32_t width = 0, height = 0, rowBytes = 0;
  uint16_t queueEntries = 0;
  uint16_t availableIndex = 0, usedIndex = 0;
  uint32_t stagingUsed = 0;
  volatile bool running = false;
  volatile bool finished = true;
  bool sysctls = false;

  bool mapBus(IOService *provider);
  bool configure();
  bool send(const void *bytes, uint32_t length);
  bool flush();
  bool append(const Header &header, const uint8_t *rows, uint32_t rowLength, uint32_t rowStride);
  void scan();
  static void loop(void *, wait_result_t);
public:
  IOService *probe(IOService *, SInt32 *) override;
  bool start(IOService *) override;
  void stop(IOService *) override;
  void free() override;
};
OSDefineMetaClassAndStructors(AVFDisplayLink, IOService)

IOService *AVFDisplayLink::probe(IOService *provider, SInt32 *score)
{
  static const char name[] = "pci-host-cam-generic";
  OSData *compatible = OSDynamicCast(OSData, provider->getProperty("compatible"));
  if (!compatible || compatible->getLength() < sizeof(name) || memcmp(compatible->getBytesNoCopy(), name, sizeof(name))) return nullptr;
  return IOService::probe(provider, score);
}

bool AVFDisplayLink::mapBus(IOService *provider)
{
  IODeviceMemory *memory = provider->getDeviceMemoryWithIndex(0);
  if (!memory || memory->getLength() < avf_pci::busLength) return false;
  IOMemoryDescriptor *descriptor = IOMemoryDescriptor::withPhysicalAddress(memory->getPhysicalAddress(), avf_pci::busLength,
                                                                           kIODirectionNone);
  if (!descriptor) return false;
  bus = descriptor->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
  descriptor->release();
  return bus != nullptr;
}

bool AVFDisplayLink::configure()
{
  if (transport.negotiate(0) < 0) return false;
  uint16_t receiveMax = transport.queueMaximum(receiveQueue);
  uint16_t transmitMax = transport.queueMaximum(transmitQueue);
  if (!receiveMax || transmitMax < 2) return false;
  queueEntries = transmitMax < 32 ? transmitMax : 32;
  uint16_t receiveEntries = receiveMax < 32 ? receiveMax : 32;
  const IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
  queueMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, 2 * queuePage, queuePage);
  staging = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, stagingSize, queuePage);
  if (!queueMemory || !staging) return false;
  IOByteCount queueLength = 0, stagingLength = 0;
  queuePhysical = queueMemory->getPhysicalSegment(0, &queueLength);
  stagingPhysical = staging->getPhysicalSegment(0, &stagingLength);
  if (!queuePhysical || !stagingPhysical || queueLength < 2 * queuePage || stagingLength < stagingSize) return false;
  auto *queues = static_cast<unsigned char *>(queueMemory->getBytesNoCopy());
  bzero(queues, 2 * queuePage);
  for (unsigned q = 0; q < 2; ++q)
    *reinterpret_cast<volatile uint16_t *>(queues + q * queuePage + availableAt) = 1;   // VRING_AVAIL_F_NO_INTERRUPT: polled
  dmaBarrier();
  uint64_t receive = queuePhysical, transmit = queuePhysical + queuePage;
  if (!transport.enableQueue(receiveQueue, receiveEntries, receive, receive + availableAt, receive + usedAt) ||
      !transport.enableQueue(transmitQueue, queueEntries, transmit, transmit + availableAt, transmit + usedAt)) return false;
  transport.setStatus(avf_pci::statusAcknowledge | avf_pci::statusDriver | avf_pci::statusFeaturesOk | avf_pci::statusDriverOk);
  return (transport.status() & 15) == 15;
}

// Hand the staging buffer's first length bytes to the device and wait until it has taken them. A reader that stops reading (the
// app gone) blocks crosvm's write, and this then waits, sleeping, instead of failing.
bool AVFDisplayLink::send(const void *, uint32_t length)
{
  auto *queue = static_cast<unsigned char *>(queueMemory->getBytesNoCopy()) + queuePage;
  auto *descriptors = reinterpret_cast<Descriptor *>(queue);
  descriptors[0] = {stagingPhysical, length, 0, 0};
  auto *available = reinterpret_cast<volatile uint16_t *>(queue + availableAt);
  available[2 + availableIndex % queueEntries] = 0;
  dmaBarrier();
  ++availableIndex;
  available[1] = availableIndex;
  dmaBarrier();
  transport.notify(transmitQueue);
  auto *used = reinterpret_cast<volatile uint16_t *>(queue + usedAt);
  uint64_t warnAt;
  clock_interval_to_deadline(5000, kMillisecondScale, &warnAt);
  bool warned = false;
  while (used[1] == usedIndex) {
    if (!running) return false;
    if (!warned && mach_absolute_time() >= warnAt) {
      warned = true;
      __atomic_fetch_add(&avf_display_stalls, 1, __ATOMIC_RELAXED);
      IOLog("AVFDisplayLink: the app is not reading the display stream\n");
    }
    IOSleep(1);
    dmaBarrier();
  }
  dmaBarrier();
  ++usedIndex;
  transport.acknowledgeInterrupt();
  return true;
}

bool AVFDisplayLink::flush()
{
  if (!stagingUsed) return true;
  bool ok = send(nullptr, stagingUsed);
  stagingUsed = 0;
  return ok;
}

bool AVFDisplayLink::append(const Header &header, const uint8_t *rows, uint32_t rowLength, uint32_t rowStride)
{
  uint32_t need = sizeof(Header) + header.length;
  if (need > stagingSize) return false;
  if (stagingUsed + need > stagingSize && !flush()) return false;
  auto *out = static_cast<uint8_t *>(staging->getBytesNoCopy()) + stagingUsed;
  memcpy(out, &header, sizeof(Header));
  out += sizeof(Header);
  for (uint32_t r = 0; rowLength && r < header.h; ++r, out += rowLength) memcpy(out, rows + r * rowStride, rowLength);
  stagingUsed += need;
  return true;
}

// One period: copy the framebuffer, send the tiles that differ from what the app has.
void AVFDisplayLink::scan()
{
  const auto *framebuffer = reinterpret_cast<const uint8_t *>(framebufferMap->getVirtualAddress());
  const uint32_t packed = width * 4;
  for (uint32_t y = 0; y < height; ++y) memcpy(current + y * packed, framebuffer + y * rowBytes, packed);
  bool any = false;
  for (uint32_t y = 0; y < height && running; y += tileSide) {
    uint32_t h = height - y < tileSide ? height - y : tileSide;
    for (uint32_t x = 0; x < width; x += tileSide) {
      uint32_t w = width - x < tileSide ? width - x : tileSide;
      size_t at = static_cast<size_t>(y) * packed + x * 4;
      bool changed = false;
      for (uint32_t r = 0; r < h && !changed; ++r) changed = memcmp(current + at + r * packed, shadow + at + r * packed, w * 4) != 0;
      if (!changed) continue;
      Header header = {magicTile, static_cast<uint16_t>(x), static_cast<uint16_t>(y), static_cast<uint16_t>(w),
                       static_cast<uint16_t>(h), w * h * 4};
      if (!append(header, current + at, w * 4, packed)) return;
      for (uint32_t r = 0; r < h; ++r) memcpy(shadow + at + r * packed, current + at + r * packed, w * 4);
      __atomic_fetch_add(&avf_display_tiles, 1, __ATOMIC_RELAXED);
      any = true;
    }
  }
  if (any) {
    Header end = {magicFrame, 0, 0, 0, 0, 0};
    append(end, nullptr, 0, 0);
    flush();
  }
  __atomic_fetch_add(&avf_display_frames, 1, __ATOMIC_RELAXED);
}

void AVFDisplayLink::loop(void *argument, wait_result_t)
{
  auto *self = static_cast<AVFDisplayLink *>(argument);
  Header mode = {magicMode, 0, 0, static_cast<uint16_t>(self->width), static_cast<uint16_t>(self->height), 0};
  uint32_t periodMs = defaultPeriodMs, slowMs = 500;
  PE_parse_boot_argn("avf-display-ms", &periodMs, sizeof(periodMs));
  if (periodMs < 5 || periodMs > 1000) periodMs = defaultPeriodMs;
  PE_parse_boot_argn("avf-display-slow-ms", &slowMs, sizeof(slowMs));   // the lease's period (see the top); 0: none
  if (slowMs && (slowMs < periodMs || slowMs > 5000)) slowMs = 500;
  uint64_t period, slowPeriod;
  nanoseconds_to_absolutetime(static_cast<uint64_t>(periodMs) * NSEC_PER_MSEC, &period);
  nanoseconds_to_absolutetime(static_cast<uint64_t>(slowMs ? slowMs : periodMs) * NSEC_PER_MSEC, &slowPeriod);
  if (self->append(mode, nullptr, 0, 0) && self->flush()) {
    uint64_t next = mach_absolute_time();
    while (self->running) {
      const bool slow = slowMs && mach_absolute_time() < __atomic_load_n(&leaseUntil, __ATOMIC_RELAXED);
      self->scan();
      if (slow) __atomic_fetch_add(&avf_display_slow_frames, 1, __ATOMIC_RELAXED);
      next += slow ? slowPeriod : period;
      uint64_t now = mach_absolute_time(), wait = 0;
      if (next <= now) next = now + period / 4;   // behind (a long scan): a short pause, then a new schedule from here
      absolutetime_to_nanoseconds(next - now, &wait);
      IOSleep(static_cast<unsigned>(wait / NSEC_PER_MSEC) ? static_cast<unsigned>(wait / NSEC_PER_MSEC) : 1);
    }
  }
  self->finished = true;
  self->release();   // returning ends the thread
}

bool AVFDisplayLink::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  uint32_t enabled = 1;
  if (PE_parse_boot_argn("avf-display", &enabled, sizeof(enabled)) && !enabled) return false;
  PE_Video video = {};
  if (PE_current_console(&video) || !video.v_baseAddr || video.v_depth != 32 || video.v_rotate || video.v_width < 64 ||
      video.v_height < 64 || video.v_width > 4096 || video.v_height > 4096 || video.v_rowBytes < video.v_width * 4) {
    IOLog("AVFDisplayLink: no boot framebuffer, no display\n");
    return false;
  }
  width = static_cast<uint32_t>(video.v_width);
  height = static_cast<uint32_t>(video.v_height);
  rowBytes = static_cast<uint32_t>(video.v_rowBytes);
  if (!provider->getProperty("dma-coherent") || provider->getResources() != kIOReturnSuccess || !mapBus(provider)) {
    IOLog("AVFDisplayLink: the PCI bus of %s could not be mapped\n", provider->getName());
    return false;
  }
  uintptr_t busAddress = static_cast<uintptr_t>(bus->getVirtualAddress());
  unsigned consoles = avf_pci::count(busAddress, avf_pci::deviceConsole);
  uint32_t port = consoles ? consoles - 1 : 0;
  PE_parse_boot_argn("avf-display-port", &port, sizeof(port));
  if (!consoles || port >= consoles || !transport.open(busAddress, avf_pci::deviceConsole, port)) {
    IOLog("AVFDisplayLink: no virtio console %u (of %u) on PCI bus 0\n", port, consoles);
    return false;
  }
  IOMemoryDescriptor *descriptor = IOMemoryDescriptor::withPhysicalAddress(video.v_baseAddr,
                                                                           static_cast<IOByteCount>(rowBytes) * height,
                                                                           kIODirectionNone);
  if (descriptor) {
    framebufferMap = descriptor->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
    descriptor->release();
  }
  frameBytes = static_cast<size_t>(width) * height * 4;
  current = static_cast<uint8_t *>(IOMallocData(frameBytes));
  shadow = static_cast<uint8_t *>(IOMallocData(frameBytes));
  if (!framebufferMap || !current || !shadow || !configure()) {
    IOLog("AVFDisplayLink: PCI slot %u: setup failed (status %#x)\n", transport.pciSlot(), transport.status());
    transport.reset();
    return false;
  }
  memset(shadow, 0xa5, frameBytes);   // nothing matches: the first period sends the whole picture
  running = true;
  finished = false;
  retain();
  thread_t thread;
  if (kernel_thread_start(loop, this, &thread) != KERN_SUCCESS) {
    running = false;
    finished = true;
    release();
    transport.reset();
    return false;
  }
  thread_deallocate(thread);
  sysctl_register_oid(&leaseOid);   // the lease (see the top)
  sysctl_register_oid(&scansOid);
  sysctls = true;
  setProperty("AVF PCI Slot", transport.pciSlot(), 32);
  IOLog("AVFDisplayLink: %ux%u framebuffer at %#lx to virtio console %u (PCI slot %u)\n", width, height, video.v_baseAddr, port,
        transport.pciSlot());
  registerService();
  return true;
}

void AVFDisplayLink::stop(IOService *provider)
{
  if (sysctls) {
    sysctl_unregister_oid(&leaseOid);
    sysctl_unregister_oid(&scansOid);
    sysctls = false;
  }
  running = false;
  for (unsigned i = 0; i < 200 && !finished; ++i) IOSleep(5);
  if (!transport.reset()) panic("AVFDisplayLink: device did not acknowledge the DMA reset");
  IOService::stop(provider);
}

void AVFDisplayLink::free()
{
  if (transport.isOpen() && !transport.reset()) panic("AVFDisplayLink: refusing to free active DMA buffers");
  OSSafeReleaseNULL(queueMemory);
  OSSafeReleaseNULL(staging);
  OSSafeReleaseNULL(framebufferMap);
  if (current) IOFreeData(current, frameBytes);
  if (shadow) IOFreeData(shadow, frameBytes);
  current = shadow = nullptr;
  transport.close();
  OSSafeReleaseNULL(bus);
  IOService::free();
}
