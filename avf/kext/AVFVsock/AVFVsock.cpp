// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-FileCopyrightText: 2026 ArmVirtPlatform contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// AVFVsock: the Android AVF VM's virtio-vsock device (crosvm's vhost-vsock, PCI 1AF4:1053 on the CAM bus) as the transport of XNU's
// own AF_VSOCK sockets, so that a guest process uses socket(AF_VSOCK, SOCK_STREAM, 0), bind, listen, accept, read and write, and the
// Android app reaches it with IVirtualMachine.connectVsock(port) (avf/docs/reports/vsock-channel.md).
//
// XNU has the stream protocol already: bsd/kern/vsock_domain.c (connection state, REQUEST/RESPONSE, RST, SHUTDOWN, the buf_alloc /
// fwd_cnt credit accounting and CREDIT_REQUEST/CREDIT_UPDATE, in the socket buffers' terms) talks to one transport per protocol
// through bsd/sys/vsock_transport.h, whose four functions are exported in BSDKernel.exports. On a Virtualization.framework Mac that
// transport is AppleVirtIO.kext's AppleVirtIOSocket, which attaches to an AppleVirtIOTransport on an IOPCIDevice. This VM has no
// IOPCIDevice nubs (no IOPCIFamily bridge over the CAM host, no MSI), so AppleVirtIOSocket never starts and this driver registers
// in its place. What it does is move packets: the domain's messages become virtio-vsock packets (VirtIO 1.2 5.10) on the transmit
// queue, and the packets on the receive queue become vsock_put_message calls.
//
//   - Receive: 64 buffers of a 44-byte header plus 64 KiB (vhost-vsock's largest packet), each one descriptor, kept posted. A
//     completed buffer is copied into an mbuf chain and posted again at once, then the batch goes to the domain.
//   - Transmit: 32 slots of the same size, one descriptor each; a payload larger than 64 KiB is split. The domain calls
//     put_message with its socket lock (one mutex for every vsock socket) held, so put_message never waits for the device: when
//     every slot is with the device the rest waits in a backlog that the next call or the poll thread drains, in order.
//   - Event queue: crosvm activates the device only with all three queues enabled; four buffers are posted, and a
//     TRANSPORT_RESET event (snapshot restore, which AVF does not do) resets the connections.
//
// Polling, as the other drivers on this bus: AVF has no MSI, and each slot's INTx is a level SPI with no handler in this kernel.
// Interrupts are suppressed (VRING_AVAIL_F_NO_INTERRUPT) and the ISR status is read about once a second only, since it is an MMIO
// read that exits to crosvm. Kicks are skipped while vhost says it is running (VRING_USED_F_NO_NOTIFY). A kernel thread polls the
// used rings: it spins while there is traffic (avf-vsock-spin-us after the last packet either way, default 2000; a send wakes it
// and starts that window, so the reply to a guest's message is seen at once), then sleeps 50 us, doubling up to avf-vsock-idle-ms
// (default 2). An INTx path would need the ADT's /arm-io/pcie interrupt specifier of this slot, an IOInterruptEventSource on it whose
// filter reads the ISR (deasserting the level), and NO_INTERRUPT cleared on the receive queue only.
//
// Credit (serviceCredit): the host sends no more than its own buf_alloc (256 KiB) beyond the guest's last fwd_cnt, while XNU's domain
// sends a CREDIT_UPDATE only after its reader has consumed nearly its own, larger buf_alloc; so the driver watches each connection's
// counters and, when the host has used half of its window, asks the domain for a CREDIT_UPDATE in the host's name.
//
// Diagnostics (ioreg -l -w0 -c AVFVsock, refreshed about once a second): Statistics; RecentRx and RecentTx, the last 16 packets each
// way; Connections, the watched connections' credit counters. The console gets a line when a connection is set up and when it ends.
//
// Boot arguments: avf-vsock=0 disables the driver; avf-vsock-rx=N and avf-vsock-tx=N set the buffer counts (8..128);
// avf-vsock-spin-us=N (0: never spin, which a one-vCPU VM wants) and avf-vsock-idle-ms=N (1..20) the polling; avf-vsock-debug=N
// logs the first N packets each way (default 16; REQUEST and RST packets have a budget of 4 of their own); avf-vsock-credit=0 stops
// the credit requests (the stall of a guest socket that only receives comes back).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include "../AVFVirtioBlock/AVFVirtioPci.h"

// kpi_mbuf.h marks the mbuf KPI deprecated unless PRIVATE is defined (the kernel's own flags, which build-native-kext.py uses, do).
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

// bsd/sys/vsock_transport.h of xnu-12377.121.6 (a private kernel header): the same names and layout, declared here rather than
// included, since it pulls in sys/socketvar.h. vsock_domain.c calls these function pointers as plain C function pointers.
enum vsock_operation {
  VSOCK_REQUEST = 0, VSOCK_RESPONSE = 1, VSOCK_PAYLOAD = 2, VSOCK_SHUTDOWN = 3, VSOCK_SHUTDOWN_RECEIVE = 4, VSOCK_SHUTDOWN_SEND = 5,
  VSOCK_RESET = 6, VSOCK_CREDIT_UPDATE = 7, VSOCK_CREDIT_REQUEST = 8,
};
struct vsock_address {
  uint32_t cid;
  uint32_t port;
};
struct vsock_transport {
  uint16_t protocol;   // VSOCK_PROTO_STANDARD (0) or VSOCK_PROTO_PRIVATE (1, entitled sockets only)
  void *provider;
  int (*get_cid)(void *provider, uint32_t *cid);
  int (*attach_socket)(void *provider);
  int (*detach_socket)(void *provider);
  int (*put_message)(void *provider, struct vsock_address src, struct vsock_address dst, enum vsock_operation op,
                     uint32_t buf_alloc, uint32_t fwd_cnt, mbuf_t m);
};
static_assert(sizeof(vsock_address) == 8 && __builtin_offsetof(vsock_transport, provider) == 8 &&
              __builtin_offsetof(vsock_transport, put_message) == 40 && sizeof(vsock_transport) == 48, "vsock_transport.h layout");
extern "C" {
int vsock_add_transport(struct vsock_transport *transport);
int vsock_remove_transport(struct vsock_transport *transport);
int vsock_reset_transport(struct vsock_transport *transport);
int vsock_put_message(struct vsock_address src, struct vsock_address dst, enum vsock_operation op, uint32_t buf_alloc,
                      uint32_t fwd_cnt, mbuf_t m, uint16_t protocol);
}

namespace {
constexpr unsigned deviceVsock = 19;                         // virtio device ID: PCI 1AF4:1053
constexpr uint16_t rxQueue = 0, txQueue = 1, eventQueue = 2;
constexpr unsigned headerSize = 44;
constexpr unsigned maxPayload = 64 * 1024;                   // vhost-vsock: VIRTIO_VSOCK_MAX_PKT_BUF_SIZE
constexpr unsigned bufferSize = headerSize + maxPayload;
constexpr unsigned bufferAllocation = (bufferSize + 4095) & ~4095u;
// backlogEntries: the domain sends payload only within the peer's credit (256 KiB for a host socket), so a connection rarely has more
// than a few messages waiting (the pool is IOMalloc'd: the native kext glue allows IOService objects up to 16 KiB).
constexpr unsigned maxRing = 128, maxBuffers = 128, eventBuffers = 4, backlogEntries = 128, rxBatch = 32;
constexpr unsigned defaultRxBuffers = 64, defaultTxSlots = 32, defaultSpinUs = 2000, defaultIdleMs = 2, minIdleUs = 50;

// gp56 (battery, avf/docs/reports/battery.md): while the tablet's screen is off (debug.avf_vsock_standby, a lease ddpowerd renews
// every second; avf_pci::StandbyLease) an idle poll loop sleeps up to standbyIdleUs instead of idleMaxUs (default 2 ms: 500 wakeups a
// second for an idle guest). A send wakes the loop at once as always, and traffic brings the sleep back to minIdleUs, so a stream
// (music playing with the screen off) keeps its pace; only the first packet from the app after a quiet spell waits longer.
constexpr unsigned standbyIdleUs = 16000;
static avf_pci::StandbyLease gStandby;
static int standbyHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *request)
{
  int value = gStandby.leftMs();
  int error = sysctl_handle_int(oid, &value, 0, request);
  if (error || !request->newptr) return error;
  gStandby.set(value);
  return 0;
}
// Spelled out as AVFDisplayLink's lease: the kernel's SYSCTL_PROC marks a node permanent, which sysctl_register_oid refuses.
static struct sysctl_oid standbyOid = {
  .oid_parent = &sysctl__debug_children, .oid_number = OID_AUTO,
  .oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
  .oid_arg1 = nullptr, .oid_arg2 = 0, .oid_name = "avf_vsock_standby", .oid_handler = standbyHandler, .oid_fmt = "I",
  .oid_descr = "AVFVsock: milliseconds of long idle sleeps (the tablet's screen is off)", .oid_version = SYSCTL_OID_VERSION,
};
static bool gStandbyRegistered = false;
// maxFlows: connections whose credit is watched (more work, untracked: see serviceCredit); recentPackets: the RecentRx / RecentTx rings;
// controlLogLimit: REQUEST and RST packets logged each way (the app's connection attempts before anything listens are REQUEST/RST pairs).
constexpr unsigned maxFlows = 32, recentPackets = 16, controlLogLimit = 4, creditRetryUs = 25;
enum : uint16_t { opRequest = 1, opResponse = 2, opReset = 3, opShutdown = 4, opRw = 5, opCreditUpdate = 6, opCreditRequest = 7 };
enum : uint16_t { typeStream = 1 };
enum : uint32_t { shutdownReceive = 1, shutdownSend = 2 };   // VIRTIO_VSOCK_SHUTDOWN_F_RECEIVE / _SEND: what the sender will not do
enum : uint16_t { descriptorWrite = 2, availNoInterrupt = 1, usedNoNotify = 1 };
enum : uint8_t { statusNeedsReset = 0x40, statusFailed = 0x80 };
struct Descriptor { uint64_t address; uint32_t length; uint16_t flags; uint16_t next; };
struct UsedElement { uint32_t id; uint32_t length; };
// struct virtio_vsock_hdr: every field is at its natural alignment; packed only drops the tail padding.
struct __attribute__((packed)) Header {
  uint64_t srcCid, dstCid;
  uint32_t srcPort, dstPort, length;
  uint16_t type, op;
  uint32_t flags, bufAlloc, fwdCnt;
};
static_assert(sizeof(Descriptor) == 16 && sizeof(UsedElement) == 8 && sizeof(Header) == headerSize, "VirtIO wire layout");
// One 8 KiB region per queue (at most 128 entries): descriptors at 0, the available ring at 2048, the used ring at 4096; the event
// queue's buffers at 6144 of its region.
enum : unsigned { queueStride = 8192, availableAt = 2048, usedAt = 4096, eventBuffersAt = 6144 };
inline void dmaBarrier() { __asm__ volatile("dmb osh" ::: "memory"); }

struct Ring {
  uint8_t *base = nullptr;
  uint64_t physical = 0;
  uint16_t size = 0;
  uint16_t availableIndex = 0;   // the next available ring entry (published by writing it to the ring's idx)
  uint16_t usedIndex = 0;        // the used entries taken so far
  Descriptor *descriptors() const { return reinterpret_cast<Descriptor *>(base); }
  volatile uint16_t *available() const { return reinterpret_cast<volatile uint16_t *>(base + availableAt); }   // flags, idx, ring
  volatile uint16_t *used() const { return reinterpret_cast<volatile uint16_t *>(base + usedAt); }             // flags, idx
  const volatile UsedElement *usedRing() const { return reinterpret_cast<const volatile UsedElement *>(base + usedAt + 4); }
};

struct Pending {                 // a message the transmit ring had no room for
  Pending *next;
  Header header;
  mbuf_t payload;                // owned; null for a control message
  size_t offset, length;         // the payload still to send is [offset, length)
};

struct Delivery {                // a received packet for vsock_put_message
  vsock_address source, destination;
  vsock_operation operation;
  uint32_t bufAlloc, fwdCnt;
  mbuf_t payload;
};

// A connection whose credit the driver watches (serviceCredit), from its REQUEST (either way) to a RST or the end of the host's
// sending. The counters are the wire's, modulo 2^32.
struct Flow {
  uint32_t hostCid, hostPort, guestPort;   // hostCid 0: a free entry
  uint32_t hostBufAlloc, hostFwdCnt;       // from the host's latest header
  uint32_t received;                       // payload bytes from the host (its tx_cnt for this connection)
  uint32_t guestBufAlloc, guestFwdCnt;     // from the guest's latest header
  uint32_t peakOutstanding;                // the most the host had sent beyond the guest's last fwd_cnt
  uint32_t requests, updates;              // credit requests made, and the CREDIT_UPDATEs they produced that went out
  uint64_t nextRequest, backoff;           // mach time: no request before nextRequest; the wait after one that brought nothing
  bool hostKnown, connected, requesting;
};

struct Recent {                  // a packet in the RecentRx / RecentTx rings
  uint64_t time;                 // mach_absolute_time
  Header header;
};

uint32_t windowOf(const Flow &flow) { return flow.guestBufAlloc < flow.hostBufAlloc ? flow.guestBufAlloc : flow.hostBufAlloc; }

const char *opName(uint16_t op)
{
  static const char *const names[] = {"INVALID", "REQUEST", "RESPONSE", "RST", "SHUTDOWN", "RW", "CREDIT_UPDATE", "CREDIT_REQUEST"};
  return op < sizeof(names) / sizeof(names[0]) ? names[op] : "?";
}

uint16_t ringSize(uint16_t maximum)   // the largest power of two the device allows, up to maxRing
{
  uint16_t size = 1;
  while (size * 2 <= maximum && size * 2 <= static_cast<int>(maxRing)) size = static_cast<uint16_t>(size * 2);
  return maximum ? size : 0;
}

size_t chainLength(mbuf_t m)
{
  size_t length = 0;
  for (mbuf_t at = m; at; at = mbuf_next(at)) length += mbuf_len(at);
  return length;
}

IOBufferMemoryDescriptor *contiguous(unsigned bytes, uint64_t *physical)
{
  IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous), bytes, 4096);
  IOByteCount length = 0;
  *physical = memory ? memory->getPhysicalSegment(0, &length) : 0;
  if (!*physical || length < bytes) { OSSafeReleaseNULL(memory); return nullptr; }
  bzero(memory->getBytesNoCopy(), bytes);
  return memory;
}
}  // namespace

class AVFVsock : public IOService {
  OSDeclareDefaultStructors(AVFVsock)
  IOMemoryMap *bus = nullptr;
  avf_pci::Transport transport;
  IOBufferMemoryDescriptor *queueMemory = nullptr;
  IOBufferMemoryDescriptor *rxMemory[maxBuffers] = {};
  IOBufferMemoryDescriptor *txMemory[maxBuffers] = {};
  uint8_t *rxBuffers[maxBuffers] = {};
  uint8_t *txBuffers[maxBuffers] = {};
  uint64_t rxPhysical[maxBuffers] = {};
  uint64_t txPhysical[maxBuffers] = {};
  Ring rings[3];
  unsigned rxCount = defaultRxBuffers, txCount = defaultTxSlots;
  uint32_t guestCid = 0;
  vsock_transport vsockTransport = {};

  // Transmit state, under txLock (taken inside the domain's socket lock, never the other way round).
  IOLock *txLock = nullptr;
  uint16_t txFree[maxBuffers] = {};
  unsigned txFreeCount = 0, txUnpublished = 0;
  bool txBusy[maxBuffers] = {};
  Pending *pool = nullptr;            // backlogEntries entries, from IOMalloc (the object must stay within 16 KiB)
  Pending *poolFree = nullptr, *backlogHead = nullptr, *backlogTail = nullptr;
  unsigned backlogCount = 0;          // also read without the lock, as a hint
  uint16_t txUsedSeen = 0;            // rings[txQueue].usedIndex, for reading without the lock

  // The poll thread.
  IOLock *pollLock = nullptr;
  bool pollSleeping = false;          // atomics
  uint64_t lastActivity = 0;
  uint64_t spinTicks = 0;
  uint32_t idleMaxUs = defaultIdleMs * 1000;
  uint32_t debugPackets = 16;
  volatile bool running = false, finished = true, online = false, registered = false;

  // Connections (flowLock: a leaf, taken alone or inside txLock and never held across a call into the domain).
  IOLock *flowLock = nullptr;
  Flow flows[maxFlows] = {};
  unsigned activeFlows = 0;           // also read without the lock, as a hint
  uint32_t flowChanges = 0;           // for publishing
  uint64_t creditRetryTicks = 0, creditBackoffMax = 0;
  bool creditEnabled = true;          // avf-vsock-credit=0 turns the credit requests off (to see the stall again)
  char flowLog[4][224] = {};          // connection lines, IOLog'd by the poll thread outside every lock (the console is a 16550)
  unsigned flowLogCount = 0;          // also read without the lock, as a hint

  // The last packets each way: rx from the poll thread, tx under txLock. Published as RecentRx / RecentTx.
  Recent recentRx[recentPackets] = {}, recentTx[recentPackets] = {};
  uint32_t recentRxCount = 0, recentTxCount = 0;

  // Statistics (atomics): published as the Statistics property about once a second.
  uint64_t rxPackets = 0, rxBytes = 0, txPackets = 0, txBytes = 0, txKicks = 0, rxKicks = 0, dropped = 0, backlogged = 0;
  uint64_t creditRequested = 0, creditUpdated = 0, creditSuppressed = 0;
  uint32_t sockets = 0, backlogPeak = 0, rxLogged = 0, txLogged = 0, rxControlLogged = 0, txControlLogged = 0;
  uint64_t publishedSum = 0;

  bool mapBus(IOService *provider);
  bool allocate();
  bool configure();
  bool enableEventQueue(uint64_t descriptors, uint64_t driver, uint64_t device);
  uint16_t eventQueueMaximum();
  bool readGuestCid();
  bool registerTransport();
  void pollLoop();
  bool serviceRx();
  bool serviceTx();
  void serviceEvents();
  bool handlePacket(const uint8_t *buffer, uint32_t written, Delivery *delivery);
  bool reclaimTx();
  bool drainBacklog();
  bool post(Header header, mbuf_t payload, size_t *offset, size_t length);
  void publishTx();
  void sendReset(const Header &to);
  void noteActivity();
  void publishStatistics(bool force);
  void publishDiagnostics();
  void logPacket(const char *direction, const Header &header, uint32_t *logged, uint32_t *controlLogged);
  static void record(Recent *ring, uint32_t *count, const Header &header);
  Flow *findFlow(uint32_t hostCid, uint32_t hostPort, uint32_t guestPort);
  Flow *addFlow(uint32_t hostCid, uint32_t hostPort, uint32_t guestPort);
  void removeFlow(Flow *flow, const char *why);
  void logFlow(const char *format, ...) __attribute__((format(printf, 2, 3)));
  void flushFlowLog();
  void noteRx(const Header &header);
  bool redundantUpdate(const Header &header);
  void noteTx(const Header &header);
  bool serviceCredit(uint64_t now);
  static void threadMain(void *argument, wait_result_t);
  static int getCidEntry(void *provider, uint32_t *cid);
  static int attachEntry(void *provider);
  static int detachEntry(void *provider);
  static int putMessageEntry(void *provider, vsock_address src, vsock_address dst, vsock_operation op, uint32_t bufAlloc,
                             uint32_t fwdCnt, mbuf_t m);
  int putMessage(vsock_address src, vsock_address dst, vsock_operation op, uint32_t bufAlloc, uint32_t fwdCnt, mbuf_t m);
public:
  IOService *probe(IOService *, SInt32 *) override;
  bool start(IOService *) override;
  void stop(IOService *) override;
  void free() override;
};
OSDefineMetaClassAndStructors(AVFVsock, IOService)
static_assert(sizeof(AVFVsock) <= 16 * 1024, "the native kext glue allows IOService objects up to 16 KiB");

IOService *AVFVsock::probe(IOService *provider, SInt32 *score)
{
  static const char name[] = "pci-host-cam-generic";
  OSData *compatible = OSDynamicCast(OSData, provider->getProperty("compatible"));
  if (!compatible || compatible->getLength() < sizeof(name) || memcmp(compatible->getBytesNoCopy(), name, sizeof(name))) return nullptr;
  return IOService::probe(provider, score);
}

// Bus 0 only: the first 64 KiB of the host bridge's configuration window (AVFVirtioBlock maps it the same way).
bool AVFVsock::mapBus(IOService *provider)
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

// The rings and the buffers, before the device is touched. Fewer buffers than asked for are fine down to 8 each.
bool AVFVsock::allocate()
{
  uint64_t physical = 0;
  queueMemory = contiguous(3 * queueStride, &physical);
  if (!queueMemory) return false;
  auto *base = static_cast<uint8_t *>(queueMemory->getBytesNoCopy());
  for (unsigned q = 0; q < 3; ++q) {
    rings[q].base = base + q * queueStride;
    rings[q].physical = physical + q * queueStride;
  }
  unsigned got = 0;
  for (; got < rxCount; ++got) {
    if (!(rxMemory[got] = contiguous(bufferAllocation, &rxPhysical[got]))) break;
    rxBuffers[got] = static_cast<uint8_t *>(rxMemory[got]->getBytesNoCopy());
  }
  rxCount = got;
  for (got = 0; got < txCount; ++got) {
    if (!(txMemory[got] = contiguous(bufferAllocation, &txPhysical[got]))) break;
    txBuffers[got] = static_cast<uint8_t *>(txMemory[got]->getBytesNoCopy());
  }
  txCount = got;
  if (!(pool = static_cast<Pending *>(IOMalloc(backlogEntries * sizeof(Pending))))) return false;
  bzero(pool, backlogEntries * sizeof(Pending));
  for (unsigned i = 0; i < backlogEntries; ++i) {
    pool[i].next = poolFree;
    poolFree = &pool[i];
  }
  return rxCount >= 8 && txCount >= 8;
}

bool AVFVsock::readGuestCid()
{
  // The 64-bit guest_cid through aligned 32-bit reads, stable across a configuration generation. The domain's addresses are 32-bit.
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    uint8_t generation = transport.generation();
    uint64_t low = transport.config<uint32_t>(0), high = transport.config<uint32_t>(4);
    if (generation != transport.generation()) continue;
    uint64_t cid = low | (high << 32);
    if (cid < 3 || cid >= 0xffffffffull) return false;
    guestCid = static_cast<uint32_t>(cid);
    return true;
  }
  return false;
}

// avf_pci::Transport handles a console's two queues; the event queue (2) is programmed here through its common configuration window.
uint16_t AVFVsock::eventQueueMaximum()
{
  transport.write<uint16_t>(avf_pci::capCommon, avf_pci::queueSelect, eventQueue);
  if (transport.read<uint16_t>(avf_pci::capCommon, avf_pci::queueEnable)) return 0;
  return transport.read<uint16_t>(avf_pci::capCommon, avf_pci::queueSize);
}

bool AVFVsock::enableEventQueue(uint64_t descriptors, uint64_t driver, uint64_t device)
{
  using namespace avf_pci;
  transport.write<uint16_t>(capCommon, queueSelect, eventQueue);
  if (transport.read<uint16_t>(capCommon, queueSelect) != eventQueue) return false;
  transport.write<uint16_t>(capCommon, queueSize, rings[eventQueue].size);
  transport.write<uint32_t>(capCommon, queueDesc, static_cast<uint32_t>(descriptors));
  transport.write<uint32_t>(capCommon, queueDesc + 4, static_cast<uint32_t>(descriptors >> 32));
  transport.write<uint32_t>(capCommon, queueDriver, static_cast<uint32_t>(driver));
  transport.write<uint32_t>(capCommon, queueDriver + 4, static_cast<uint32_t>(driver >> 32));
  transport.write<uint32_t>(capCommon, queueDevice, static_cast<uint32_t>(device));
  transport.write<uint32_t>(capCommon, queueDevice + 4, static_cast<uint32_t>(device >> 32));
  transport.write<uint16_t>(capCommon, queueEnable, 1);
  return true;
}

bool AVFVsock::configure()
{
  int64_t accepted = transport.negotiate(0);   // VIRTIO_F_VERSION_1 only: stream sockets need no feature bit (SEQPACKET is bit 1)
  if (accepted < 0) {
    IOLog("AVFVsock: PCI slot %u: feature negotiation failed (device features %#x %#x)\n", transport.pciSlot(),
          transport.deviceFeatures(0), transport.deviceFeatures(1));
    return false;
  }
  if (!readGuestCid()) {
    IOLog("AVFVsock: PCI slot %u: no usable guest CID\n", transport.pciSlot());
    return false;
  }
  uint16_t maximum[3] = {transport.queueMaximum(rxQueue), transport.queueMaximum(txQueue), eventQueueMaximum()};
  for (unsigned q = 0; q < 3; ++q) rings[q].size = ringSize(maximum[q]);
  if (rings[eventQueue].size > eventBuffers) rings[eventQueue].size = eventBuffers;
  if (rxCount > rings[rxQueue].size) rxCount = rings[rxQueue].size;
  if (txCount > rings[txQueue].size) txCount = rings[txQueue].size;
  if (rxCount < 8 || txCount < 8 || !rings[eventQueue].size) {
    IOLog("AVFVsock: PCI slot %u: queues too small (%u %u %u)\n", transport.pciSlot(), maximum[0], maximum[1], maximum[2]);
    return false;
  }
  Ring &rx = rings[rxQueue], &tx = rings[txQueue], &event = rings[eventQueue];
  for (unsigned i = 0; i < rxCount; ++i) {
    rx.descriptors()[i] = {rxPhysical[i], bufferSize, descriptorWrite, 0};
    rx.available()[2 + i] = static_cast<uint16_t>(i);
  }
  rx.availableIndex = static_cast<uint16_t>(rxCount);
  for (unsigned i = 0; i < txCount; ++i) {
    tx.descriptors()[i] = {txPhysical[i], 0, 0, 0};
    txFree[txFreeCount++] = static_cast<uint16_t>(txCount - 1 - i);
  }
  for (unsigned i = 0; i < event.size; ++i) {
    event.descriptors()[i] = {event.physical + eventBuffersAt + 8 * i, 8, descriptorWrite, 0};
    event.available()[2 + i] = static_cast<uint16_t>(i);
  }
  event.availableIndex = event.size;
  for (auto &ring : rings) ring.available()[0] = availNoInterrupt;   // polled: no used-buffer notifications
  rx.available()[1] = rx.availableIndex;
  event.available()[1] = event.availableIndex;
  dmaBarrier();
  if (!transport.enableQueue(rxQueue, rx.size, rx.physical, rx.physical + availableAt, rx.physical + usedAt) ||
      !transport.enableQueue(txQueue, tx.size, tx.physical, tx.physical + availableAt, tx.physical + usedAt) ||
      !enableEventQueue(event.physical, event.physical + availableAt, event.physical + usedAt)) {
    IOLog("AVFVsock: PCI slot %u: a queue could not be enabled\n", transport.pciSlot());
    return false;
  }
  transport.setStatus(avf_pci::statusAcknowledge | avf_pci::statusDriver | avf_pci::statusFeaturesOk | avf_pci::statusDriverOk);
  uint8_t status = transport.status();
  if ((status & 15) != 15 || (status & (statusNeedsReset | statusFailed))) {
    IOLog("AVFVsock: PCI slot %u: device status %#x after DRIVER_OK\n", transport.pciSlot(), status);
    return false;
  }
  transport.notify(rxQueue);
  transport.acknowledgeInterrupt();
  IOLog("AVFVsock: PCI slot %u: guest CID %u, queues %u/%u/%u (device %u/%u/%u), %u receive buffers and %u transmit slots of "
        "%u KiB, device features %#x %#x\n", transport.pciSlot(), guestCid, rx.size, tx.size, event.size, maximum[0], maximum[1],
        maximum[2], rxCount, txCount, maxPayload / 1024, transport.deviceFeatures(0), transport.deviceFeatures(1));
  return true;
}

bool AVFVsock::registerTransport()
{
  vsockTransport.protocol = 0;   // VSOCK_PROTO_STANDARD: AF_VSOCK sockets without an entitlement
  vsockTransport.provider = this;
  vsockTransport.get_cid = getCidEntry;
  vsockTransport.attach_socket = attachEntry;
  vsockTransport.detach_socket = detachEntry;
  vsockTransport.put_message = putMessageEntry;
  online = true;
  int error = vsock_add_transport(&vsockTransport);
  if (error) {
    online = false;
    IOLog("AVFVsock: vsock_add_transport failed: %d%s\n", error, error == EEXIST ? " (another AF_VSOCK transport is registered)" : "");
    return false;
  }
  // The domain keeps pointers to vsockTransport in every socket made while it was registered, so this object stays alive from now on.
  registered = true;
  retain();
  setProperty("GuestCID", guestCid, 32);
  IOLog("AVFVsock: AF_VSOCK transport registered (cid %u)\n", guestCid);
  return true;
}

bool AVFVsock::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  uint32_t value = 1;
  if (PE_parse_boot_argn("avf-vsock", &value, sizeof(value)) && !value) return false;
  if (!provider->getProperty("dma-coherent") || provider->getResources() != kIOReturnSuccess || !mapBus(provider)) {
    IOLog("AVFVsock: the PCI bus of %s could not be mapped\n", provider->getName());
    return false;
  }
  if (!transport.open(static_cast<uintptr_t>(bus->getVirtualAddress()), deviceVsock, 0) || !transport.hasDeviceConfig()) {
    IOLog("AVFVsock: no usable virtio-vsock function on PCI bus 0\n");
    return false;
  }
  if (PE_parse_boot_argn("avf-vsock-rx", &value, sizeof(value)) && value >= 8 && value <= maxBuffers) rxCount = value;
  if (PE_parse_boot_argn("avf-vsock-tx", &value, sizeof(value)) && value >= 8 && value <= maxBuffers) txCount = value;
  uint32_t spinUs = defaultSpinUs;
  if (PE_parse_boot_argn("avf-vsock-spin-us", &value, sizeof(value)) && value <= 1000000) spinUs = value;
  nanoseconds_to_absolutetime(static_cast<uint64_t>(spinUs) * NSEC_PER_USEC, &spinTicks);
  if (PE_parse_boot_argn("avf-vsock-idle-ms", &value, sizeof(value)) && value >= 1 && value <= 20) idleMaxUs = value * 1000;
  if (PE_parse_boot_argn("avf-vsock-debug", &value, sizeof(value))) debugPackets = value;
  if (PE_parse_boot_argn("avf-vsock-credit", &value, sizeof(value)) && !value) creditEnabled = false;
  nanoseconds_to_absolutetime(static_cast<uint64_t>(creditRetryUs) * NSEC_PER_USEC, &creditRetryTicks);
  nanoseconds_to_absolutetime(static_cast<uint64_t>(idleMaxUs) * NSEC_PER_USEC, &creditBackoffMax);
  txLock = IOLockAlloc();
  pollLock = IOLockAlloc();
  flowLock = IOLockAlloc();
  if (!txLock || !pollLock || !flowLock || !allocate()) {
    IOLog("AVFVsock: PCI slot %u: out of memory for the queues\n", transport.pciSlot());
    return false;
  }
  setProperty("AVF PCI Slot", transport.pciSlot(), 32);
  setProperty("SpinMicroseconds", spinUs, 32);
  setProperty("IdleMaxMicroseconds", idleMaxUs, 32);
  setProperty("CreditRequests", creditEnabled);
  // The device comes up from the thread once IOResources has IOBSD: the vsock domain (domaininit, before IOKitBSDInit) must exist
  // before a packet is handed to it.
  running = true;
  finished = false;
  retain();
  thread_t thread;
  if (kernel_thread_start(threadMain, this, &thread) != KERN_SUCCESS) {
    running = false;
    finished = true;
    release();
    return false;
  }
  thread_deallocate(thread);
  if (!gStandbyRegistered) {   // gp56: one device per VM; a second instance shares the lease
    sysctl_register_oid(&standbyOid);
    gStandbyRegistered = true;
  }
  registerService();
  return true;
}

void AVFVsock::threadMain(void *argument, wait_result_t)
{
  auto *self = static_cast<AVFVsock *>(argument);
  if (OSDictionary *matching = resourceMatching("IOBSD")) {
    if (IOService *resources = waitForMatchingService(matching)) resources->release();
    matching->release();
  }
  if (self->running && self->configure() && self->registerTransport()) {
    self->pollLoop();
  } else if (!self->transport.reset()) {
    panic("AVFVsock: PCI slot %u did not acknowledge the DMA reset", self->transport.pciSlot());
  }
  self->finished = true;
  self->release();   // returning ends the thread
}

// ---- receive ----

// The first avf-vsock-debug packets each way, and apart from them the first few REQUEST/RST packets (connection attempts that found
// nothing listening used up the whole budget before).
void AVFVsock::logPacket(const char *direction, const Header &header, uint32_t *logged, uint32_t *controlLogged)
{
  uint32_t *budget = header.op == opRequest || header.op == opReset ? controlLogged : logged;
  if (*budget >= (budget == controlLogged ? controlLogLimit : debugPackets)) return;
  ++*budget;
  IOLog("AVFVsock: %s %s %llu:%u -> %llu:%u len %u flags %u buf_alloc %u fwd_cnt %u\n", direction, opName(header.op),
        static_cast<unsigned long long>(header.srcCid), header.srcPort, static_cast<unsigned long long>(header.dstCid),
        header.dstPort, header.length, header.flags, header.bufAlloc, header.fwdCnt);
}

void AVFVsock::record(Recent *ring, uint32_t *count, const Header &header)
{
  Recent &entry = ring[*count % recentPackets];
  entry.time = mach_absolute_time();
  entry.header = header;
  ++*count;
}

// ---- connections (flowLock held) ----

Flow *AVFVsock::findFlow(uint32_t hostCid, uint32_t hostPort, uint32_t guestPort)
{
  if (!activeFlows || !hostCid) return nullptr;
  for (Flow &flow : flows)
    if (flow.hostCid == hostCid && flow.hostPort == hostPort && flow.guestPort == guestPort) return &flow;
  return nullptr;
}

// A new connection, or none when the table is full (that connection then works without credit requests).
Flow *AVFVsock::addFlow(uint32_t hostCid, uint32_t hostPort, uint32_t guestPort)
{
  if (!hostCid) return nullptr;
  for (Flow &flow : flows) {
    if (flow.hostCid) continue;
    flow = {};
    flow.hostCid = hostCid;
    flow.hostPort = hostPort;
    flow.guestPort = guestPort;
    __atomic_store_n(&activeFlows, activeFlows + 1, __ATOMIC_RELAXED);
    ++flowChanges;
    return &flow;
  }
  return nullptr;
}

void AVFVsock::removeFlow(Flow *flow, const char *why)
{
  if (flow->connected) {
    logFlow("AVFVsock: closed %u:%u <-> %u:%u (%s): received %u bytes, guest fwd_cnt %u buf_alloc %u, host buf_alloc %u, at most %u "
          "outstanding, %u credit requests and %u updates from them", flow->hostCid, flow->hostPort, guestCid, flow->guestPort, why,
          flow->received, flow->guestFwdCnt, flow->guestBufAlloc, flow->hostBufAlloc, flow->peakOutstanding, flow->requests,
          flow->updates);
  }
  flow->hostCid = 0;
  __atomic_store_n(&activeFlows, activeFlows - 1, __ATOMIC_RELAXED);
  ++flowChanges;
}

void AVFVsock::logFlow(const char *format, ...)
{
  if (flowLogCount >= sizeof(flowLog) / sizeof(flowLog[0])) return;   // more than the poll thread took since: dropped
  va_list arguments;
  va_start(arguments, format);
  vsnprintf(flowLog[flowLogCount], sizeof(flowLog[0]), format, arguments);
  va_end(arguments);
  __atomic_store_n(&flowLogCount, flowLogCount + 1, __ATOMIC_RELAXED);
}

// From the poll thread, holding no lock.
void AVFVsock::flushFlowLog()
{
  if (!__atomic_load_n(&flowLogCount, __ATOMIC_RELAXED)) return;
  char lines[sizeof(flowLog) / sizeof(flowLog[0])][sizeof(flowLog[0])];
  IOLockLock(flowLock);
  unsigned count = flowLogCount;
  memcpy(lines, flowLog, count * sizeof(flowLog[0]));
  __atomic_store_n(&flowLogCount, 0u, __ATOMIC_RELAXED);
  IOLockUnlock(flowLock);
  for (unsigned i = 0; i < count; ++i) IOLog("%s\n", lines[i]);
}

// A packet from the host (the poll thread, before the batch goes to the domain).
void AVFVsock::noteRx(const Header &header)
{
  const uint32_t hostCid = static_cast<uint32_t>(header.srcCid);
  IOLockLock(flowLock);
  Flow *flow = findFlow(hostCid, header.srcPort, header.dstPort);
  if (header.op == opRequest) {
    if (flow) removeFlow(flow, "its ports used again");
    flow = addFlow(hostCid, header.srcPort, header.dstPort);
  }
  if (flow) {
    if (header.op == opReset) {
      removeFlow(flow, "reset by the host");
    } else if (header.op == opShutdown && (header.flags & shutdownSend)) {
      removeFlow(flow, "the host sends no more");   // credit for the host's sending no longer matters
    } else {
      flow->hostBufAlloc = header.bufAlloc;
      flow->hostFwdCnt = header.fwdCnt;
      flow->hostKnown = true;
      if (header.op == opRw) {
        flow->received += header.length;
        uint32_t outstanding = flow->received - flow->guestFwdCnt;
        if (outstanding > flow->peakOutstanding) flow->peakOutstanding = outstanding;
      }
      if (header.op == opResponse && !flow->connected) {
        flow->connected = true;
        logFlow("AVFVsock: connected %u:%u <-> %u:%u (guest's request): host buf_alloc %u, guest buf_alloc %u", flow->hostCid,
              flow->hostPort, guestCid, flow->guestPort, flow->hostBufAlloc, flow->guestBufAlloc);
      }
    }
  }
  IOLockUnlock(flowLock);
}

// A CREDIT_UPDATE the domain made for serviceCredit's request that tells the host nothing new: not worth a packet (txLock held).
bool AVFVsock::redundantUpdate(const Header &header)
{
  if (header.op != opCreditUpdate) return false;
  IOLockLock(flowLock);
  Flow *flow = findFlow(static_cast<uint32_t>(header.dstCid), header.dstPort, header.srcPort);
  bool redundant = flow && flow->requesting && header.fwdCnt == flow->guestFwdCnt && header.bufAlloc == flow->guestBufAlloc;
  IOLockUnlock(flowLock);
  return redundant;
}

// A message to the host that putMessage has taken (posted or in the backlog; txLock held).
void AVFVsock::noteTx(const Header &header)
{
  const uint32_t hostCid = static_cast<uint32_t>(header.dstCid);
  IOLockLock(flowLock);
  Flow *flow = findFlow(hostCid, header.dstPort, header.srcPort);
  if (header.op == opRequest) {
    if (flow) removeFlow(flow, "its ports used again");
    flow = addFlow(hostCid, header.dstPort, header.srcPort);
  }
  if (flow) {
    if (header.op == opReset) {
      removeFlow(flow, "reset by the guest");
    } else if (header.op == opShutdown && (header.flags & shutdownReceive)) {
      removeFlow(flow, "the guest receives no more");
    } else {
      flow->guestBufAlloc = header.bufAlloc;
      flow->guestFwdCnt = header.fwdCnt;
      if (header.op == opCreditUpdate && flow->requesting) ++flow->updates;
      if (header.op == opResponse && !flow->connected) {
        flow->connected = true;
        logFlow("AVFVsock: connected %u:%u <-> %u:%u (host's request): host buf_alloc %u, guest buf_alloc %u", flow->hostCid,
              flow->hostPort, guestCid, flow->guestPort, flow->hostBufAlloc, flow->guestBufAlloc);
      }
    }
  }
  IOLockUnlock(flowLock);
}

// Credit for the host's sending. The domain advertises buf_alloc = so_rcv.sb_hiwat (512 KiB by default, more with SO_RCVBUF) and
// sends a CREDIT_UPDATE from vsock_soreceive only once the reader has consumed nearly all of it since the last one. The host's vsock
// sends no more than min(that, its own buf_alloc) beyond the last fwd_cnt it saw (Linux's "vsock/virtio: cap TX credit to local
// buffer size", 2026; 256 KiB by default), so a guest socket that only received stalled after 256 KiB: the host waited for credit,
// the domain for consumption that could not come. When the host has used half of that window here, this hands the domain a
// CREDIT_REQUEST in the host's name (with the host's latest buf_alloc and fwd_cnt, so the domain's view of the host is unchanged);
// the domain answers with a CREDIT_UPDATE carrying its current fwd_cnt. An answer with nothing new (the reader has not read yet) is
// not sent (redundantUpdate), and the request is made again after 25 us, then after twice as long, up to avf-vsock-idle-ms.
bool AVFVsock::serviceCredit(uint64_t now)
{
  if (!creditEnabled || !__atomic_load_n(&activeFlows, __ATOMIC_RELAXED)) return false;
  struct Request {
    vsock_address host, guest;
    uint32_t bufAlloc, fwdCnt, updates;
    int error;
  } requests[maxFlows];
  unsigned count = 0;
  IOLockLock(flowLock);
  for (Flow &flow : flows) {
    if (!flow.hostCid || !flow.hostKnown || !flow.connected || flow.requesting || now < flow.nextRequest) continue;
    uint32_t window = windowOf(flow);
    if (!window || flow.received - flow.guestFwdCnt < window / 2) continue;
    flow.requesting = true;
    ++flow.requests;
    requests[count++] = {{flow.hostCid, flow.hostPort}, {guestCid, flow.guestPort}, flow.hostBufAlloc, flow.hostFwdCnt, flow.updates, 0};
  }
  if (count) ++flowChanges;
  IOLockUnlock(flowLock);
  if (!count) return false;
  for (unsigned i = 0; i < count; ++i) {
    Request &request = requests[i];
    request.error = vsock_put_message(request.host, request.guest, VSOCK_CREDIT_REQUEST, request.bufAlloc, request.fwdCnt, nullptr, 0);
  }
  __atomic_fetch_add(&creditRequested, count, __ATOMIC_RELAXED);
  bool progress = false;
  IOLockLock(flowLock);
  for (unsigned i = 0; i < count; ++i) {
    const Request &request = requests[i];
    Flow *flow = findFlow(request.host.cid, request.host.port, request.guest.port);
    if (!flow || !flow->requesting) continue;   // closed meanwhile
    flow->requesting = false;
    if (request.error == EINVAL) {   // no connected socket of these ports in the domain any more (a missed RST)
      removeFlow(flow, "unknown to the vsock domain");
      continue;
    }
    if (flow->updates != request.updates) {   // the reader had read: the host has its credit back
      __atomic_fetch_add(&creditUpdated, 1, __ATOMIC_RELAXED);
      flow->backoff = 0;
      flow->nextRequest = now + creditRetryTicks;
      progress = true;
    } else {
      __atomic_fetch_add(&creditSuppressed, 1, __ATOMIC_RELAXED);
      flow->backoff = flow->backoff ? (flow->backoff * 2 < creditBackoffMax ? flow->backoff * 2 : creditBackoffMax) : creditRetryTicks;
      flow->nextRequest = now + flow->backoff;
    }
  }
  IOLockUnlock(flowLock);
  return progress;
}

// One received packet: true and a delivery for the domain, or false when it is dropped (answered with RST where that is due).
bool AVFVsock::handlePacket(const uint8_t *buffer, uint32_t written, Delivery *delivery)
{
  Header header;
  if (written < headerSize) { __atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED); return false; }
  memcpy(&header, buffer, headerSize);
  record(recentRx, &recentRxCount, header);
  logPacket("rx", header, &rxLogged, &rxControlLogged);
  if (header.length > written - headerSize || header.length > maxPayload) {
    __atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED);
    return false;
  }
  if (header.dstCid != guestCid) { __atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED); return false; }
  if (header.type != typeStream) {   // SEQPACKET was not negotiated
    if (header.op != opReset) sendReset(header);
    __atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED);
    return false;
  }
  noteRx(header);
  *delivery = {{static_cast<uint32_t>(header.srcCid), header.srcPort}, {guestCid, header.dstPort}, VSOCK_CREDIT_UPDATE,
               header.bufAlloc, header.fwdCnt, nullptr};
  switch (header.op) {
  case opRequest: delivery->operation = VSOCK_REQUEST; break;
  case opResponse: delivery->operation = VSOCK_RESPONSE; break;
  case opReset: delivery->operation = VSOCK_RESET; break;
  case opCreditUpdate: break;
  case opCreditRequest: delivery->operation = VSOCK_CREDIT_REQUEST; break;
  case opShutdown:
    // The flags say what the peer will no longer do; the domain's SHUTDOWN_RECEIVE stops this side's sends, SHUTDOWN_SEND its receives.
    switch (header.flags & (shutdownReceive | shutdownSend)) {
    case shutdownReceive | shutdownSend: delivery->operation = VSOCK_SHUTDOWN; break;
    case shutdownReceive: delivery->operation = VSOCK_SHUTDOWN_RECEIVE; break;
    case shutdownSend: delivery->operation = VSOCK_SHUTDOWN_SEND; break;
    default: break;   // no flags: only the credit fields
    }
    break;
  case opRw:
    if (!header.length) break;
    if (mbuf_allocpacket(MBUF_WAITOK, header.length, nullptr, &delivery->payload) ||
        mbuf_copyback(delivery->payload, 0, header.length, buffer + headerSize, MBUF_WAITOK)) {
      // Dropping data would break the stream silently: reset the connection on both sides instead.
      if (delivery->payload) mbuf_freem(delivery->payload);
      delivery->payload = nullptr;
      sendReset(header);
      delivery->operation = VSOCK_RESET;
      __atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED);
      break;
    }
    delivery->operation = VSOCK_PAYLOAD;
    __atomic_fetch_add(&rxBytes, header.length, __ATOMIC_RELAXED);
    break;
  default:
    __atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED);
    return false;
  }
  __atomic_fetch_add(&rxPackets, 1, __ATOMIC_RELAXED);
  return true;
}

// The receive ring, from the poll thread only: take what the device wrote, post the buffers again, then hand the batch to the domain
// (outside every lock of this driver: vsock_put_message takes the socket lock and may call putMessage).
bool AVFVsock::serviceRx()
{
  Ring &ring = rings[rxQueue];
  uint16_t usedIndex = ring.used()[1];
  if (usedIndex == ring.usedIndex) return false;
  dmaBarrier();
  Delivery batch[rxBatch];
  unsigned count = 0, reposted = 0;
  while (ring.usedIndex != usedIndex && count < rxBatch) {
    const volatile UsedElement &element = ring.usedRing()[ring.usedIndex % ring.size];
    uint32_t id = element.id, written = element.length;
    ++ring.usedIndex;
    if (id >= rxCount) {   // not a buffer of this driver: nothing to post again
      __atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED);
      continue;
    }
    if (handlePacket(rxBuffers[id], written < bufferSize ? written : bufferSize, &batch[count])) ++count;
    ring.available()[2 + ring.availableIndex % ring.size] = static_cast<uint16_t>(id);
    ++ring.availableIndex;
    ++reposted;
  }
  if (reposted) {
    dmaBarrier();
    ring.available()[1] = ring.availableIndex;
    dmaBarrier();
    if (!(ring.used()[0] & usedNoNotify)) {   // vhost stopped for want of buffers: tell it there are some
      transport.notify(rxQueue);
      __atomic_fetch_add(&rxKicks, 1, __ATOMIC_RELAXED);
    }
  }
  for (unsigned i = 0; i < count; ++i) {
    const Delivery &d = batch[i];
    vsock_put_message(d.source, d.destination, d.operation, d.bufAlloc, d.fwdCnt, d.payload, 0);   // takes the mbuf
  }
  return true;
}

// TRANSPORT_RESET (snapshot restore): the CID may have changed and every connection is gone.
void AVFVsock::serviceEvents()
{
  Ring &ring = rings[eventQueue];
  uint16_t usedIndex = ring.used()[1];
  if (usedIndex == ring.usedIndex) return;
  dmaBarrier();
  while (ring.usedIndex != usedIndex) {
    uint32_t id = ring.usedRing()[ring.usedIndex % ring.size].id;
    ++ring.usedIndex;
    if (id >= ring.size) continue;
    uint32_t event = *reinterpret_cast<volatile uint32_t *>(ring.base + eventBuffersAt + 8 * id);
    IOLog("AVFVsock: event %u\n", event);
    if (event == 0) {
      readGuestCid();
      vsock_reset_transport(&vsockTransport);
    }
    ring.available()[2 + ring.availableIndex % ring.size] = static_cast<uint16_t>(id);
    ++ring.availableIndex;
  }
  dmaBarrier();
  ring.available()[1] = ring.availableIndex;
}

// ---- transmit (txLock held) ----

bool AVFVsock::reclaimTx()
{
  Ring &ring = rings[txQueue];
  uint16_t usedIndex = ring.used()[1];
  if (usedIndex == ring.usedIndex) return false;
  dmaBarrier();
  while (ring.usedIndex != usedIndex) {
    uint32_t id = ring.usedRing()[ring.usedIndex % ring.size].id;
    ++ring.usedIndex;
    if (id < txCount && txBusy[id]) {
      txBusy[id] = false;
      txFree[txFreeCount++] = static_cast<uint16_t>(id);
    }
  }
  __atomic_store_n(&txUsedSeen, ring.usedIndex, __ATOMIC_RELAXED);
  return true;
}

// Posts the message from *offset in packets of at most 64 KiB until it is all posted (true) or the slots run out (false). A control
// message (no payload) is one packet.
bool AVFVsock::post(Header header, mbuf_t payload, size_t *offset, size_t length)
{
  Ring &ring = rings[txQueue];
  do {
    if (!txFreeCount) return false;
    size_t chunk = length - *offset > maxPayload ? maxPayload : length - *offset;
    uint16_t slot = txFree[--txFreeCount];
    uint8_t *buffer = txBuffers[slot];
    header.length = static_cast<uint32_t>(chunk);
    memcpy(buffer, &header, headerSize);
    if (chunk && mbuf_copydata(payload, *offset, chunk, buffer + headerSize)) {
      // A chain shorter than it said: not sendable. Drop the rest; the domain's accounting is off, so the peer will reset.
      txFree[txFreeCount++] = slot;
      *offset = length;
      __atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED);
      return true;
    }
    ring.descriptors()[slot].length = static_cast<uint32_t>(headerSize + chunk);
    ring.available()[2 + ring.availableIndex % ring.size] = slot;
    ++ring.availableIndex;
    ++txUnpublished;
    txBusy[slot] = true;
    *offset += chunk;
    __atomic_fetch_add(&txPackets, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&txBytes, chunk, __ATOMIC_RELAXED);
    record(recentTx, &recentTxCount, header);
    logPacket("tx", header, &txLogged, &txControlLogged);
  } while (*offset < length);
  return true;
}

void AVFVsock::publishTx()
{
  if (!txUnpublished) return;
  Ring &ring = rings[txQueue];
  dmaBarrier();
  ring.available()[1] = ring.availableIndex;
  dmaBarrier();   // the index store before the flags load (vhost re-checks the ring after it re-enables notifications)
  if (!(ring.used()[0] & usedNoNotify)) {
    transport.notify(txQueue);
    __atomic_fetch_add(&txKicks, 1, __ATOMIC_RELAXED);
  }
  txUnpublished = 0;
}

bool AVFVsock::drainBacklog()
{
  bool any = false;
  while (Pending *pending = backlogHead) {
    if (!post(pending->header, pending->payload, &pending->offset, pending->length)) break;
    backlogHead = pending->next;
    if (!backlogHead) backlogTail = nullptr;
    if (pending->payload) mbuf_freem_list(pending->payload);
    pending->payload = nullptr;
    pending->next = poolFree;
    poolFree = pending;
    __atomic_store_n(&backlogCount, backlogCount - 1, __ATOMIC_RELAXED);
    any = true;
  }
  return any;
}

// From the domain, with its socket lock held (or none, for a reset of an unknown address). Never waits for the device. The mbuf
// is this function's in every case.
int AVFVsock::putMessage(vsock_address src, vsock_address dst, vsock_operation op, uint32_t bufAlloc, uint32_t fwdCnt, mbuf_t m)
{
  Header header = {};
  header.srcCid = src.cid;
  header.dstCid = dst.cid;
  header.srcPort = src.port;
  header.dstPort = dst.port;
  header.type = typeStream;
  header.bufAlloc = bufAlloc;
  header.fwdCnt = fwdCnt;
  switch (op) {
  case VSOCK_REQUEST: header.op = opRequest; break;
  case VSOCK_RESPONSE: header.op = opResponse; break;
  case VSOCK_PAYLOAD: header.op = opRw; break;
  case VSOCK_SHUTDOWN: header.op = opShutdown; header.flags = shutdownReceive | shutdownSend; break;
  case VSOCK_SHUTDOWN_RECEIVE: header.op = opShutdown; header.flags = shutdownReceive; break;
  case VSOCK_SHUTDOWN_SEND: header.op = opShutdown; header.flags = shutdownSend; break;
  case VSOCK_RESET: header.op = opReset; break;
  case VSOCK_CREDIT_UPDATE: header.op = opCreditUpdate; break;
  case VSOCK_CREDIT_REQUEST: header.op = opCreditRequest; break;
  default:
    if (m) mbuf_freem_list(m);
    return EINVAL;
  }
  size_t length = 0;
  if (header.op == opRw && m) {
    length = chainLength(m);
  } else if (m) {
    mbuf_freem_list(m);
    m = nullptr;
  }
  if (header.op == opRw && !length) {
    if (m) mbuf_freem_list(m);
    return 0;
  }
  if (!online) {
    if (m) mbuf_freem_list(m);
    return ENODEV;
  }
  int error = 0;
  const size_t packets = length ? (length + maxPayload - 1) / maxPayload : 1;
  IOLockLock(txLock);
  if (redundantUpdate(header)) {   // success: the domain sets its last_buf_alloc/last_fwd_cnt to what the host has already
    IOLockUnlock(txLock);
    return 0;
  }
  reclaimTx();
  drainBacklog();
  if (!poolFree && (backlogHead || packets > txFreeCount)) {
    error = ENOBUFS;   // nothing of it posted: the domain sees the send fail as a whole
  } else {
    noteTx(header);
    size_t offset = 0;
    if (backlogHead || !post(header, m, &offset, length)) {
      Pending *pending = poolFree;   // not null: without a free entry the check above let through only what fits the free slots
      poolFree = pending->next;
      *pending = {nullptr, header, m, offset, length};
      if (backlogTail) backlogTail->next = pending;
      else backlogHead = pending;
      backlogTail = pending;
      m = nullptr;
      unsigned count = backlogCount + 1;
      __atomic_store_n(&backlogCount, count, __ATOMIC_RELAXED);
      __atomic_fetch_add(&backlogged, 1, __ATOMIC_RELAXED);
      if (count > backlogPeak) __atomic_store_n(&backlogPeak, count, __ATOMIC_RELAXED);
    }
  }
  publishTx();
  IOLockUnlock(txLock);
  if (m) mbuf_freem_list(m);
  noteActivity();
  return error;
}

// A reset for the sender of a packet that cannot be delivered (from the poll thread, holding none of this driver's locks).
void AVFVsock::sendReset(const Header &to)
{
  putMessage({guestCid, to.dstPort}, {static_cast<uint32_t>(to.srcCid), to.srcPort}, VSOCK_RESET, 0, 0, nullptr);
}

// From the poll thread: completions, and the backlog when no sender is around to drain it.
bool AVFVsock::serviceTx()
{
  if (rings[txQueue].used()[1] == __atomic_load_n(&txUsedSeen, __ATOMIC_RELAXED) && !__atomic_load_n(&backlogCount, __ATOMIC_RELAXED))
    return false;
  IOLockLock(txLock);
  bool any = reclaimTx();
  any |= drainBacklog();
  publishTx();
  IOLockUnlock(txLock);
  return any;
}

// ---- polling ----

// A send: the reply is likely soon, so the poll thread spins from now (and is woken if it sleeps).
void AVFVsock::noteActivity()
{
  __atomic_store_n(&lastActivity, mach_absolute_time(), __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&pollSleeping, __ATOMIC_SEQ_CST)) {
    IOLockLock(pollLock);
    IOLockWakeup(pollLock, &pollSleeping, true);
    IOLockUnlock(pollLock);
  }
}

void AVFVsock::pollLoop()
{
  uint64_t second, nextTick = mach_absolute_time(), seen = 0;
  nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
  uint32_t idleUs = minIdleUs;
  while (running) {
    bool busy = serviceRx();
    busy |= serviceTx();
    serviceEvents();
    uint64_t now = mach_absolute_time();
    busy |= serviceCredit(now);
    flushFlowLog();
    if (busy) __atomic_store_n(&lastActivity, now, __ATOMIC_SEQ_CST);
    if (now >= nextTick) {
      nextTick = now + second;
      transport.acknowledgeInterrupt();   // an MMIO read (a VM exit): once a second, for a level INTx nobody handles
      publishStatistics(false);
    }
    uint64_t last = __atomic_load_n(&lastActivity, __ATOMIC_SEQ_CST);
    if (last != seen) {
      seen = last;
      idleUs = minIdleUs;
    }
    if (now < last + spinTicks) continue;   // traffic: spin
    uint64_t deadline;
    clock_interval_to_deadline(idleUs, kMicrosecondScale, &deadline);
    IOLockLock(pollLock);
    __atomic_store_n(&pollSleeping, true, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&lastActivity, __ATOMIC_SEQ_CST) == last && running)
      IOLockSleepDeadline(pollLock, &pollSleeping, deadline, THREAD_UNINT);
    __atomic_store_n(&pollSleeping, false, __ATOMIC_SEQ_CST);
    IOLockUnlock(pollLock);
    const uint32_t most = gStandby.active() && standbyIdleUs > idleMaxUs ? standbyIdleUs : idleMaxUs;   // gp56
    idleUs = idleUs * 2 < most ? idleUs * 2 : most;
  }
}

void AVFVsock::publishStatistics(bool force)
{
  const uint64_t values[] = {
    __atomic_load_n(&rxPackets, __ATOMIC_RELAXED), __atomic_load_n(&rxBytes, __ATOMIC_RELAXED),
    __atomic_load_n(&txPackets, __ATOMIC_RELAXED), __atomic_load_n(&txBytes, __ATOMIC_RELAXED),
    __atomic_load_n(&txKicks, __ATOMIC_RELAXED), __atomic_load_n(&rxKicks, __ATOMIC_RELAXED),
    __atomic_load_n(&dropped, __ATOMIC_RELAXED), __atomic_load_n(&backlogged, __ATOMIC_RELAXED),
    __atomic_load_n(&backlogPeak, __ATOMIC_RELAXED), __atomic_load_n(&sockets, __ATOMIC_RELAXED),
    __atomic_load_n(&creditRequested, __ATOMIC_RELAXED), __atomic_load_n(&creditUpdated, __ATOMIC_RELAXED),
    __atomic_load_n(&creditSuppressed, __ATOMIC_RELAXED), __atomic_load_n(&activeFlows, __ATOMIC_RELAXED),
  };
  static const char *const keys[] = {"RxPackets", "RxBytes", "TxPackets", "TxBytes", "TxKicks", "RxKicks", "Dropped", "Backlogged",
                                     "BacklogPeak", "Sockets", "CreditRequests", "CreditUpdates", "CreditNothingNew", "Connections"};
  static_assert(sizeof(values) / sizeof(values[0]) == sizeof(keys) / sizeof(keys[0]), "one key per value");
  uint64_t sum = __atomic_load_n(&flowChanges, __ATOMIC_RELAXED);
  for (uint64_t value : values) sum = sum * 31 + value;
  if (!force && sum == publishedSum) return;
  publishDiagnostics();
  publishedSum = sum;
  OSDictionary *statistics = OSDictionary::withCapacity(sizeof(keys) / sizeof(keys[0]));
  if (!statistics) return;
  for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
    if (OSNumber *number = OSNumber::withNumber(values[i], 64)) {
      statistics->setObject(keys[i], number);
      number->release();
    }
  }
  setProperty("Statistics", statistics);
  statistics->release();
}

// RecentRx / RecentTx: the last packets each way, oldest first ("seconds since boot, op, source -> destination, ..."), and Connections:
// the watched connections' counters. From the poll thread, with Statistics: a stalled connection shows what was last sent each way.
void AVFVsock::publishDiagnostics()
{
  char line[224];
  Recent tx[recentPackets];
  IOLockLock(txLock);
  uint32_t txRecorded = recentTxCount;
  memcpy(tx, recentTx, sizeof tx);
  IOLockUnlock(txLock);
  const struct { const char *key; const Recent *ring; uint32_t count; } recent[] = {{"RecentRx", recentRx, recentRxCount},
                                                                                      {"RecentTx", tx, txRecorded}};
  for (const auto &ring : recent) {
    OSArray *array = OSArray::withCapacity(recentPackets);
    if (!array) return;
    for (uint32_t i = ring.count > recentPackets ? ring.count - recentPackets : 0; i < ring.count; ++i) {
      const Recent &entry = ring.ring[i % recentPackets];
      const Header &h = entry.header;
      uint64_t ns = 0;
      absolutetime_to_nanoseconds(entry.time, &ns);
      snprintf(line, sizeof line, "%llu.%06llu %s %llu:%u -> %llu:%u len %u flags %u buf_alloc %u fwd_cnt %u", ns / NSEC_PER_SEC,
               ns % NSEC_PER_SEC / NSEC_PER_USEC, opName(h.op), static_cast<unsigned long long>(h.srcCid), h.srcPort,
               static_cast<unsigned long long>(h.dstCid), h.dstPort, h.length, h.flags, h.bufAlloc, h.fwdCnt);
      if (OSString *string = OSString::withCString(line)) {
        array->setObject(string);
        string->release();
      }
    }
    setProperty(ring.key, array);
    array->release();
  }
  OSArray *connections = OSArray::withCapacity(4);
  if (!connections) return;
  IOLockLock(flowLock);
  for (const Flow &flow : flows) {
    if (!flow.hostCid) continue;
    snprintf(line, sizeof line, "%u:%u <-> %u:%u%s: received %u, guest fwd_cnt %u buf_alloc %u, host fwd_cnt %u buf_alloc %u, "
             "outstanding %u of %u (peak %u), credit requests %u, updates %u", flow.hostCid, flow.hostPort, guestCid, flow.guestPort,
             flow.connected ? "" : " (connecting)", flow.received, flow.guestFwdCnt, flow.guestBufAlloc, flow.hostFwdCnt,
             flow.hostBufAlloc, flow.received - flow.guestFwdCnt, windowOf(flow), flow.peakOutstanding, flow.requests, flow.updates);
    if (OSString *string = OSString::withCString(line)) {   // a small allocation under a leaf lock, once a second
      connections->setObject(string);
      string->release();
    }
  }
  IOLockUnlock(flowLock);
  setProperty("Connections", connections);
  connections->release();
}

// ---- the domain's entry points ----

int AVFVsock::getCidEntry(void *provider, uint32_t *cid)
{
  auto *self = static_cast<AVFVsock *>(provider);
  if (!self->online) return ENODEV;
  *cid = self->guestCid;
  return 0;
}

int AVFVsock::attachEntry(void *provider)
{
  auto *self = static_cast<AVFVsock *>(provider);
  if (!self->online) return ENODEV;
  __atomic_fetch_add(&self->sockets, 1, __ATOMIC_RELAXED);
  return 0;
}

int AVFVsock::detachEntry(void *provider)
{
  __atomic_fetch_sub(&static_cast<AVFVsock *>(provider)->sockets, 1, __ATOMIC_RELAXED);
  return 0;
}

int AVFVsock::putMessageEntry(void *provider, vsock_address src, vsock_address dst, vsock_operation op, uint32_t bufAlloc,
                              uint32_t fwdCnt, mbuf_t m)
{
  return static_cast<AVFVsock *>(provider)->putMessage(src, dst, op, bufAlloc, fwdCnt, m);
}

// ---- teardown ----

void AVFVsock::stop(IOService *provider)
{
  if (gStandbyRegistered) {   // gp56
    sysctl_unregister_oid(&standbyOid);
    gStandbyRegistered = false;
  }
  if (registered) vsock_reset_transport(&vsockTransport);   // connected sockets get a reset; bound ones stay, with sends failing
  online = false;
  running = false;
  if (pollLock) {
    IOLockLock(pollLock);
    IOLockWakeup(pollLock, &pollSleeping, false);
    IOLockUnlock(pollLock);
  }
  for (unsigned i = 0; i < 400 && !finished; ++i) IOSleep(5);
  if (!transport.reset()) panic("AVFVsock: device did not acknowledge the DMA reset");
  if (txLock) {
    IOLockLock(txLock);
    for (Pending *pending = backlogHead; pending; pending = pending->next)
      if (pending->payload) mbuf_freem_list(pending->payload);
    backlogHead = backlogTail = nullptr;
    __atomic_store_n(&backlogCount, 0u, __ATOMIC_RELAXED);
    IOLockUnlock(txLock);
  }
  IOService::stop(provider);
}

void AVFVsock::free()
{
  // Not reached while registered (registerTransport keeps a reference for the domain's sockets).
  if (transport.isOpen() && !transport.reset()) panic("AVFVsock: refusing to free active DMA buffers");
  for (auto &memory : rxMemory) OSSafeReleaseNULL(memory);
  for (auto &memory : txMemory) OSSafeReleaseNULL(memory);
  OSSafeReleaseNULL(queueMemory);
  if (pool) { IOFree(pool, backlogEntries * sizeof(Pending)); pool = nullptr; }
  transport.close();
  OSSafeReleaseNULL(bus);
  if (txLock) { IOLockFree(txLock); txLock = nullptr; }
  if (pollLock) { IOLockFree(pollLock); pollLock = nullptr; }
  if (flowLock) { IOLockFree(flowLock); flowLock = nullptr; }
  IOService::free();
}
