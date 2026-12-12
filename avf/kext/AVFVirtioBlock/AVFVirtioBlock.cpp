// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-FileCopyrightText: 2026 ArmVirtPlatform contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// AVFVirtioBlock: the virtio-blk disks of the Android AVF VM (crosvm on GenieZone) for the k27 kernel, read and write.
//
// Adapted from macOS-DroidVM's NativeVirtioBlock (overlay/droidvm/drivers/NativeVirtioBlock, 524d27b, BSD-2-Clause-Patent): the same
// split queue of 8 entries, one polled request at a time through a physically contiguous bounce buffer. What differs:
//   - the bus: AVF's crosvm has PCI only, on a CAM host bridge (pci-host-cam-generic, AVFVirtioPci.h), not ECAM;
//   - writes: the Data volume lives on the disk itself (no NativeRamBlock window, no data store; macOS-DroidVM's MACOS_DATA_PCI
//     layout), so VIRTIO_BLK_T_OUT and FLUSH are sent, and only a device that offers VIRTIO_BLK_F_RO is write-protected;
//   - no verified-root policy (rootauth=0).
//
// One instance matches /arm-io/pcie (the ADT node avf/adt/make-avf-adt.py adds for the FDT's PCI host) and starts one sibling per
// further virtio-blk function: the boot disk (boot.img) and the macOS disk. All are published together, from a thread start() leaves,
// once IOResources has matched IOBSD: AppleAPFSContainer::start on a disk published earlier takes APFS's module lock and waits for
// IOBSD, while that matching waits in com_apple_filesystems_apfs::start for the lock, and the root never appears (macOS-DroidVM's
// NativeVirtioBlock.patch and build-native-ram-block.py).
//
// IOStorageFamily's ABI is the one of TARGET_OS_OSX: built without -D TARGET_OS_OSX=1 (and the SDK's IOKit/storage headers under an
// empty TargetConditionals.h, avf/k27/build.sh), 35 slots of IOBlockStorageDevice's vtable differ and the storage stack panics.
//
// A write completes when crosvm has written it to the image file, so it is in the host's page cache and survives a stop or crash of
// the VM. A synchronize without the barrier option also asks crosvm to flush the file (fdatasync) when the device offers
// VIRTIO_BLK_F_FLUSH; avf-blk-flush=0 skips that. Requests are serialized, so a barrier needs nothing more.
//
// Polling only for now: no INTx is attached (AVF has no MSI; slot N's INTx is SPI 3+N, the /arm-io/pcie gic-spi). Used-buffer
// notifications are suppressed and the ISR status is read after each completion.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "AVFVirtioPci.h"

extern "C" {
// For a debugger or a memory dump: devices started, requests done, requests failed.
volatile uint32_t avf_virtio_block_devices = 0;
volatile uint64_t avf_virtio_block_requests = 0;
volatile uint32_t avf_virtio_block_failures = 0;
}

namespace {
constexpr unsigned queueSize = 8;
constexpr unsigned transferSize = 128 * 1024;
constexpr unsigned maxFunctions = 8;
const char *const indexKey = "AVFVirtioIndex";
enum : uint32_t { featureReadOnly = 1u << 5, featureFlush = 1u << 9 };          // VIRTIO_BLK_F_RO, VIRTIO_BLK_F_FLUSH
enum : uint32_t { requestIn = 0, requestOut = 1, requestFlush = 4 };             // VIRTIO_BLK_T_*
enum : uint16_t { descriptorNext = 1, descriptorWrite = 2 };
struct Descriptor { uint64_t address; uint32_t length; uint16_t flags; uint16_t next; };
struct Request { uint32_t operation; uint32_t reserved; uint64_t sector; };
struct Used { uint32_t id; uint32_t length; };
static_assert(sizeof(Descriptor) == 16 && sizeof(Request) == 16 && sizeof(Used) == 8, "VirtIO wire layout");
// The queue page: descriptors at 0, the available ring at 128, the used ring at 256, the request header at 512, its status at 528.
enum : unsigned { availableAt = 128, usedAt = 256, requestAt = 512, statusAt = 528 };
inline void dmaBarrier() { __asm__ volatile("dmb osh" ::: "memory"); }
}

class AVFVirtioBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(AVFVirtioBlock)
  IOMemoryMap *bus = nullptr;
  avf_pci::Transport transport;
  IOBufferMemoryDescriptor *queueMemory = nullptr;
  IOBufferMemoryDescriptor *transferMemory = nullptr;
  IOLock *gate = nullptr;
  uint64_t queuePhysical = 0;
  uint64_t transferPhysical = 0;
  uint64_t capacity = 0;
  uint32_t features = 0;
  uint16_t availableIndex = 0;
  uint16_t usedIndex = 0;
  bool online = false;
  bool flushes = true;
  AVFVirtioBlock *siblings[maxFunctions] = {};

  unsigned index() const;
  bool mapBus(IOService *provider);
  bool configure();
  bool readCapacity();
  void fail();
  IOReturn transfer(uint32_t operation, uint64_t sector, uint32_t bytes);
  void startSiblings(IOService *provider);
  static void publish(void *, wait_result_t);
public:
  IOService *probe(IOService *, SInt32 *) override;
  bool start(IOService *) override;
  void stop(IOService *) override;
  void free() override;
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("VirtIO"); }
  char *getProductString() override { return const_cast<char *>("AVF block"); }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("modern PCI (CAM), polled"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = capacity - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = (features & featureReadOnly) != 0; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override { return doSynchronize(0, 0, 0); }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override;
  IOReturn getWriteCacheState(bool *value) override { *value = (features & featureFlush) != 0; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors(AVFVirtioBlock, IOBlockStorageDevice)

IOService *AVFVirtioBlock::probe(IOService *provider, SInt32 *score)
{
  static const char name[] = "pci-host-cam-generic";
  OSData *compatible = OSDynamicCast(OSData, provider->getProperty("compatible"));
  if (!compatible || compatible->getLength() < sizeof(name) || memcmp(compatible->getBytesNoCopy(), name, sizeof(name))) return nullptr;
  return IOBlockStorageDevice::probe(provider, score);
}

unsigned AVFVirtioBlock::index() const
{
  OSNumber *number = OSDynamicCast(OSNumber, getProperty(indexKey));
  return number ? number->unsigned32BitValue() : 0;
}

// Bus 0 only: the first 64 KiB of the host bridge's configuration window (16 MiB for 256 buses).
bool AVFVirtioBlock::mapBus(IOService *provider)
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

bool AVFVirtioBlock::readCapacity()
{
  // The 64-bit capacity through aligned 32-bit configuration reads, stable across a configuration generation.
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    uint8_t generation = transport.generation();
    uint64_t low = transport.config<uint32_t>(0), high = transport.config<uint32_t>(4);
    if (generation == transport.generation()) {
      capacity = low | (high << 32);
      return capacity && capacity <= UINT64_MAX / 512;
    }
  }
  return false;
}

bool AVFVirtioBlock::configure()
{
  int64_t accepted = transport.negotiate(featureReadOnly | featureFlush);
  if (accepted < 0 || transport.queueMaximum(0) < queueSize) return false;
  features = static_cast<uint32_t>(accepted);
  const IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
  queueMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, 4096, 4096);
  transferMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, transferSize, 4096);
  if (!queueMemory || !transferMemory) return false;
  IOByteCount queueLength = 0, transferLength = 0;
  queuePhysical = queueMemory->getPhysicalSegment(0, &queueLength);
  transferPhysical = transferMemory->getPhysicalSegment(0, &transferLength);
  if (!queuePhysical || !transferPhysical || queueLength < 4096 || transferLength < transferSize) return false;
  auto *queue = static_cast<unsigned char *>(queueMemory->getBytesNoCopy());
  bzero(queue, 4096);
  *reinterpret_cast<volatile uint16_t *>(queue + availableAt) = 1;   // VRING_AVAIL_F_NO_INTERRUPT: this driver polls
  availableIndex = usedIndex = 0;
  dmaBarrier();
  if (!transport.enableQueue(0, queueSize, queuePhysical, queuePhysical + availableAt, queuePhysical + usedAt)) return false;
  if (!readCapacity()) return false;
  transport.setStatus(avf_pci::statusAcknowledge | avf_pci::statusDriver | avf_pci::statusFeaturesOk | avf_pci::statusDriverOk);
  online = (transport.status() & 15) == 15;
  return online;
}

// A request the device did not complete properly: stop its DMA and take the disk offline.
void AVFVirtioBlock::fail()
{
  online = false;
  __atomic_fetch_add(&avf_virtio_block_failures, 1, __ATOMIC_RELAXED);
  if (!transport.reset()) panic("AVFVirtioBlock: PCI slot %u did not acknowledge the DMA reset", transport.pciSlot());
}

// One request through the bounce buffer, polled to completion. The caller holds the gate (or owns the device before publication).
IOReturn AVFVirtioBlock::transfer(uint32_t operation, uint64_t sector, uint32_t bytes)
{
  if (!online) return kIOReturnNotReady;
  if (bytes > transferSize || (bytes & 511) || (operation != requestFlush && (!bytes || sector >= capacity ||
      bytes / 512 > capacity - sector))) return kIOReturnBadArgument;
  auto *queue = static_cast<unsigned char *>(queueMemory->getBytesNoCopy());
  auto *descriptors = reinterpret_cast<Descriptor *>(queue);
  auto *request = reinterpret_cast<Request *>(queue + requestAt);
  volatile uint8_t *status = queue + statusAt;
  *request = {operation, 0, operation == requestFlush ? 0 : sector};
  *status = 0xff;
  descriptors[0] = {queuePhysical + requestAt, sizeof(Request), descriptorNext, static_cast<uint16_t>(bytes ? 1 : 2)};
  if (bytes)
    descriptors[1] = {transferPhysical, bytes,
                      static_cast<uint16_t>(descriptorNext | (operation == requestIn ? descriptorWrite : 0)), 2};
  descriptors[2] = {queuePhysical + statusAt, 1, descriptorWrite, 0};
  auto *available = reinterpret_cast<volatile uint16_t *>(queue + availableAt);
  available[2 + availableIndex % queueSize] = 0;
  dmaBarrier();
  ++availableIndex;
  available[1] = availableIndex;
  dmaBarrier();
  transport.notify(0);
  // Spin for 20 us, then sleep twice as long each time up to 256 us (macOS-DroidVM's NativeVirtioBlock.patch: IODelay(1) each time
  // took ~26000 timer interrupts a second while the disk was busy). A phone's flash can stall a write for seconds.
  auto *used = reinterpret_cast<volatile uint16_t *>(queue + usedAt);
  uint64_t deadline, spinEnd;
  clock_interval_to_deadline(30000, kMillisecondScale, &deadline);
  clock_interval_to_deadline(20, kMicrosecondScale, &spinEnd);
  uint32_t sleep = 16;
  while (used[1] == usedIndex) {
    if (mach_absolute_time() >= deadline) {
      IOLog("AVFVirtioBlock: PCI slot %u: request %u at sector %llu timed out\n", transport.pciSlot(), operation, sector);
      fail();
      return kIOReturnTimeout;
    }
    dmaBarrier();
    if (mach_absolute_time() < spinEnd) continue;
    IODelay(sleep);
    if (sleep < 256) sleep *= 2;
  }
  dmaBarrier();
  auto *element = reinterpret_cast<volatile Used *>(queue + usedAt + 4) + usedIndex % queueSize;
  bool consistent = used[1] == static_cast<uint16_t>(usedIndex + 1) && element->id == 0 &&
                    (operation != requestIn || element->length >= bytes + 1);
  uint8_t result = *status;
  ++usedIndex;
  transport.acknowledgeInterrupt();
  if (!consistent) {
    IOLog("AVFVirtioBlock: PCI slot %u: inconsistent completion of request %u\n", transport.pciSlot(), operation);
    fail();
    return kIOReturnIOError;
  }
  if (result) {
    __atomic_fetch_add(&avf_virtio_block_failures, 1, __ATOMIC_RELAXED);
    IOLog("AVFVirtioBlock: PCI slot %u: request %u at sector %llu: status %u\n", transport.pciSlot(), operation, sector, result);
    return result == 2 ? kIOReturnUnsupported : kIOReturnIOError;
  }
  __atomic_fetch_add(&avf_virtio_block_requests, 1, __ATOMIC_RELAXED);
  return kIOReturnSuccess;
}

bool AVFVirtioBlock::start(IOService *provider)
{
  if (!IOBlockStorageDevice::start(provider)) return false;
  if (!provider->getProperty("dma-coherent") || provider->getResources() != kIOReturnSuccess || !mapBus(provider)) {
    IOLog("AVFVirtioBlock: the PCI bus of %s could not be mapped\n", provider->getName());
    return false;
  }
  if (!transport.open(static_cast<uintptr_t>(bus->getVirtualAddress()), avf_pci::deviceBlock, index()) ||
      !transport.hasDeviceConfig()) {
    IOLog("AVFVirtioBlock: no usable virtio-blk function %u on PCI bus 0\n", index());
    return false;
  }
  uint32_t flush = 1;
  if (PE_parse_boot_argn("avf-blk-flush", &flush, sizeof(flush))) flushes = flush != 0;
  gate = IOLockAlloc();
  if (!gate || !configure()) {
    IOLog("AVFVirtioBlock: PCI slot %u: queue setup failed (status %#x)\n", transport.pciSlot(), transport.status());
    transport.reset();
    online = false;
    return false;
  }
  if (IOReturn status = transfer(requestIn, 0, 512)) {
    IOLog("AVFVirtioBlock: PCI slot %u: reading sector 0 failed: %#x\n", transport.pciSlot(), status);
    return false;
  }
  if (OSDictionary *protocol = OSDictionary::withCapacity(2)) {
    // An Apple silicon Mac's internal SSD: without these DiskArbitration calls the disk External, and Storage in System Settings
    // counts internal disks only (build-native-ram-block.py).
    OSString *type = OSString::withCString("Apple Fabric");
    OSString *location = OSString::withCString(kIOPropertyInternalKey);
    if (type) protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, type);
    if (location) protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, location);
    setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
    OSSafeReleaseNULL(type);
    OSSafeReleaseNULL(location);
    protocol->release();
  }
  setProperty("AVF PCI Slot", transport.pciSlot(), 32);
  __atomic_fetch_add(&avf_virtio_block_devices, 1, __ATOMIC_RELAXED);
  IOLog("AVFVirtioBlock: PCI slot %u: %llu sectors (%llu MiB)%s%s\n", transport.pciSlot(), capacity, capacity >> 11,
        (features & featureReadOnly) ? ", read-only" : "", (features & featureFlush) ? ", flush" : "");
  if (index() == 0) {
    startSiblings(provider);
    retain();
    thread_t thread;
    if (kernel_thread_start(publish, this, &thread) != KERN_SUCCESS) {
      release();
      return false;
    }
    thread_deallocate(thread);
  }
  return true;
}

// Every further virtio-blk function is set up before any disk is published.
void AVFVirtioBlock::startSiblings(IOService *provider)
{
  unsigned total = avf_pci::count(static_cast<uintptr_t>(bus->getVirtualAddress()), avf_pci::deviceBlock);
  for (unsigned at = 1; at < total && at < maxFunctions; ++at) {
    AVFVirtioBlock *sibling = new AVFVirtioBlock;
    OSNumber *number = OSNumber::withNumber(at, 32);
    bool ok = sibling && number && sibling->init(nullptr) && sibling->setProperty(indexKey, number) && sibling->attach(provider);
    if (ok && !sibling->start(provider)) {
      sibling->detach(provider);
      ok = false;
    }
    OSSafeReleaseNULL(number);
    if (ok) {
      siblings[at] = sibling;   // the provider retains it while attached; this reference is dropped after publication
    } else {
      IOLog("AVFVirtioBlock: virtio-blk function %u did not start\n", at);
      OSSafeReleaseNULL(sibling);
    }
  }
}

void AVFVirtioBlock::publish(void *argument, wait_result_t)
{
  auto *self = static_cast<AVFVirtioBlock *>(argument);
  if (OSDictionary *matching = resourceMatching("IOBSD")) {
    if (IOService *resources = waitForMatchingService(matching)) resources->release();
    matching->release();
  }
  self->registerService();
  for (auto &sibling : self->siblings) {
    if (!sibling) continue;
    sibling->registerService();
    sibling->release();
    sibling = nullptr;
  }
  IOLog("AVFVirtioBlock: disks published\n");
  self->release();   // returning ends the thread
}

IOReturn AVFVirtioBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                          IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= capacity || count > capacity - block ||
      count > UINT64_MAX / 512 || buffer->getLength() < count * 512) return kIOReturnBadArgument;
  IODirection direction = buffer->getDirection();
  if (direction != kIODirectionIn && direction != kIODirectionOut) return kIOReturnBadArgument;
  bool write = direction == kIODirectionOut;
  if (write && (features & featureReadOnly)) return kIOReturnNotWritable;
  const uint64_t total = count * 512;
  uint64_t actual = 0;
  IOReturn result = kIOReturnSuccess;
  void *bounce = transferMemory->getBytesNoCopy();
  IOLockLock(gate);
  while (actual < total) {
    uint32_t bytes = static_cast<uint32_t>(total - actual > transferSize ? transferSize : total - actual);
    if (write && buffer->readBytes(actual, bounce, bytes) != bytes) { result = kIOReturnIOError; break; }
    if ((result = transfer(write ? requestOut : requestIn, block + actual / 512, bytes))) break;
    if (!write && buffer->writeBytes(actual, bounce, bytes) != bytes) { result = kIOReturnIOError; break; }
    actual += bytes;
  }
  IOLockUnlock(gate);
  completion->action(completion->target, completion->parameter, result, actual);
  return kIOReturnSuccess;
}

IOReturn AVFVirtioBlock::doSynchronize(UInt64, UInt64, IOOptionBits options)
{
  if (!online) return kIOReturnNotReady;
  // Requests are serialized and each is in the image file when it completes: a barrier is already kept.
  if ((options & kIOStorageSynchronizeOptionBarrier) || !(features & featureFlush) || !flushes) return kIOReturnSuccess;
  IOLockLock(gate);
  IOReturn result = transfer(requestFlush, 0, 0);
  IOLockUnlock(gate);
  return result;
}

void AVFVirtioBlock::stop(IOService *provider)
{
  if (gate) IOLockLock(gate);
  online = false;
  if (!transport.reset()) panic("AVFVirtioBlock: device did not acknowledge the DMA reset");
  if (gate) IOLockUnlock(gate);
  IOBlockStorageDevice::stop(provider);
}

void AVFVirtioBlock::free()
{
  if (transport.isOpen() && !transport.reset()) panic("AVFVirtioBlock: refusing to free active DMA buffers");
  for (auto &sibling : siblings) OSSafeReleaseNULL(sibling);
  OSSafeReleaseNULL(queueMemory);
  OSSafeReleaseNULL(transferMemory);
  transport.close();
  OSSafeReleaseNULL(bus);
  if (gate) { IOLockFree(gate); gate = nullptr; }
  IOBlockStorageDevice::free();
}
