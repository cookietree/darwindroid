/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddnetd: the guest half of the network link (../ddnet-wire.h, avf/docs/reports/network-bridge.md).
 *
 * A root launchd daemon (dev.darwindroid.ddnetd). It opens a utun interface, listens on an AF_VSOCK port for the DarwinDroid app, and moves
 * IPv4 packets between the two: one record per packet. The app sends the link's configuration first (HELLO); this side gives the
 * utun its address and MTU and publishes a service in configd (State:/Network/Service/<id>/IPv4, DNS, Proxies with
 * OverridePrimary) while the tablet has a network, so macOS treats the utun as its primary network: default route, DNS through
 * mDNSResponder, reachability for apps. The keys are session keys: they go away if this process dies.
 *
 *   ddnetd [-p PORT] [-m MTU] [-n] [-v] [-D N] [-R MBPS] [-L MS] [--dry-run]
 *     -p  vsock port (default 5300)          -m  cap the MTU the app asks for
 *     -n  no configd service (packets only)  -v  log every session event and a statistics line every 10 s
 *     -D  drop every Nth packet each way (a test of the NAT's retransmissions; the counts are in the statistics)
 *     -R  read the app's stream at most this fast (MB/s): a slow link toward the guest, for tests
 *     -L  hold what goes to the app this long (ms): a slow guest (late ACKs), for tests
 *     --dry-run  print the configd dictionaries and routes for the default HELLO, then exit (no root needed)
 *
 * SIGUSR1 logs the statistics now and asks the app for its own (they come back as "app: ..." lines); ddnet-test does that.
 *
 * The Linux build (the desktop test in ../test) is the same program over /dev/net/tun and a virtio-serial port:
 *   ddnetd --serial NAME [-m MTU] [-v]      (NAME: the port's name, as /sys/class/virtio-ports/<port>/name says)
 *
 * Writes to the vsock go in pieces of at most 64 KiB: AVFVsock refuses a send it cannot queue (ENOBUFS) and XNU then fails the
 * whole write, so a piece goes whole or not at all and a refused one is tried again after a short wait (50 us doubling to 5 ms).
 * A piece is also at most the socket's room. XNU's vsock keeps so_snd's high-water mark at the peer's credit (min(send space,
 * buf_alloc - (tx_cnt - fwd_cnt))) and holds no data there, so SO_SNDBUF reads that room back; a write bigger than the room goes as
 * two sends, and when the second is refused XNU reports the whole write as failed although the first went: writing it again would
 * send the first part twice (the GPU stream's gp43 "dren" desync, gpu-app-renderer.md). With less room than the low-water mark a
 * piece is at most that mark: XNU then takes it whole or reports EWOULDBLOCK, and select waits for that much room. */
#define _GNU_SOURCE
#include "../ddnet-wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <pthread.h>
#include <pthread/qos.h>
#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <net/if_utun.h>
#include <net/route.h>
#include <netinet/in_var.h>
#include <sys/kern_control.h>
#include <sys/sys_domain.h>
#include <sys/sysctl.h>
#include <sys/vsock.h>
#else
#include <dirent.h>
#include <linux/if_tun.h>
#include <net/route.h>
#endif

#define VERSION "ddnetd 2"
#define OUT_CAP (1u << 20)   /* records to the app */
#define IN_CAP (1u << 20)    /* records from the app */
#define WRITE_PIECE (64u << 10)
#define TUN_BATCH 64
#define HELLO_TIMEOUT_MS 15000
#define VERIFY_DELAY_MS 1500
#define DELAY_RING 65536u   /* -L: records waiting for their time */
/* The service's id in configd: a fixed UUID, so that a restarted daemon replaces its own keys. */
#define SERVICE_ID "6F3C1C2A-7E1B-4F5A-9C2D-554E584E4554"

struct link {
    uint32_t guest, gateway, dns, mtu;   /* addresses in network order */
    bool up, host_loopback;
    char net[32];
};

static struct {
    unsigned port, mtu_cap, drop_every, drop_count_in, drop_count_out;
    bool no_configd, verbose, dry_run;
    const char *serial;
    int tun, conn;
    char ifname[IFNAMSIZ];
    uint32_t tun_mtu;                    /* what the interface has */
    uint32_t addr_guest, addr_gateway;   /* what the interface has (0: nothing yet) */
    struct link link;
    bool registered, own_default_route;
    uint64_t verify_at;
    uint8_t *out, *in;
    size_t out_start, out_end, in_start, in_end;
    uint32_t wait_us;                    /* ENOBUFS backoff */
    size_t lowat;                        /* the vsock's SO_SNDLOWAT */
    uint64_t room_cuts;                  /* pieces cut to the vsock's room */
    uint64_t retry_at_us;
    uint64_t pkts_to_app, pkts_from_app, bytes_to_app, bytes_from_app, tun_write_drops, non_ipv4, out_full_waits, enobufs, dropped;
    uint64_t tun_enobufs, vsock_reads, tun_write_us, tun_write_max_us;
    bool tun_error_logged;
    uint64_t last_stats_ms, last_stats_bytes;
    /* -R: a token bucket on reads from the app */
    uint64_t rate;                       /* bytes per second; 0: no limit */
    double tokens;
    uint64_t token_at_us;
    /* -L: each record queued to the app waits delay_us; the stream offsets are counted from the session's start */
    uint64_t delay_us;
    struct delayed { uint64_t end, at; } *delay;
    uint32_t delay_head, delay_tail;
    uint64_t out_appended, out_written, released;
} G = {.port = UN_DEFAULT_PORT, .tun = -1, .conn = -1};

static volatile sig_atomic_t stopping, stats_wanted;

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t now_ms(void) { return now_us() / 1000u; }

static const char *ip_str(uint32_t a, char *b) {   /* b: 16 bytes */
    const uint8_t *p = (const uint8_t *)&a;
    snprintf(b, 16, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
    return b;
}

/* ---- logging: stderr (launchd's StandardErrorPath) and, while connected, a LOG record to the app ---- */

static void queue_record(uint16_t type, const void *body, size_t n);

static void logm(bool to_app, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void logm(bool to_app, const char *fmt, ...) {
    char line[1100];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(stderr, "%s ddnetd: %s\n", stamp, line);
    if (to_app && G.conn >= 0) queue_record(UN_LOG, line, strlen(line));
}

/* ---- records to the app ---- */

static size_t out_room(void) {
    if (G.out_start && G.out_start == G.out_end) G.out_start = G.out_end = 0;
    if (OUT_CAP - G.out_end < 2 * WRITE_PIECE && G.out_start) {
        memmove(G.out, G.out + G.out_start, G.out_end - G.out_start);
        G.out_end -= G.out_start;
        G.out_start = 0;
    }
    return OUT_CAP - G.out_end;
}

/* A record of n bytes was added at the end of the output buffer. */
static void appended(size_t n) {
    G.out_end += n;
    G.out_appended += n;
    if (!G.delay_us) return;
    if (G.delay_tail - G.delay_head == DELAY_RING) {   /* full: the newest entry covers this one too */
        G.delay[(G.delay_tail - 1) % DELAY_RING].end = G.out_appended;
        return;
    }
    G.delay[G.delay_tail % DELAY_RING] = (struct delayed){G.out_appended, now_us() + G.delay_us};
    G.delay_tail++;
}

/* Bytes at the start of the output buffer that may go now (-L holds the rest); *next_us: when more may, 0 if never sooner. */
static size_t releasable(uint64_t now, uint64_t *next_us) {
    *next_us = 0;
    size_t queued = G.out_end - G.out_start;
    if (!G.delay_us) return queued;
    while (G.delay_head != G.delay_tail && G.delay[G.delay_head % DELAY_RING].at <= now) {
        G.released = G.delay[G.delay_head % DELAY_RING].end;
        G.delay_head++;
    }
    if (G.delay_head != G.delay_tail) *next_us = G.delay[G.delay_head % DELAY_RING].at;
    uint64_t r = G.released - G.out_written;
    return r < queued ? (size_t)r : queued;
}

static void queue_record(uint16_t type, const void *body, size_t n) {
    if (n > UN_MAX_RECORD || out_room() < sizeof(struct un_record) + n) return;
    struct un_record h = {.type = type, .length = (uint32_t)n};
    memcpy(G.out + G.out_end, &h, sizeof h);
    if (n) memcpy(G.out + G.out_end + sizeof h, body, n);
    appended(sizeof h + n);
}

#ifdef __APPLE__
/* What the next write surely takes as one send (the header comment). 0 when the socket does not say: low-water-mark pieces. */
static size_t send_room(void) {
    int space = 0;
    socklen_t length = sizeof space;
    if (getsockopt(G.conn, SOL_SOCKET, SO_SNDBUF, &space, &length) || space < 0) return 0;
    return (size_t)space;
}
#endif

/* Sends what is queued, in pieces of at most 64 KiB and at most the socket's room. Returns -1 when the connection failed. */
static int flush_out(void) {
    while (G.out_end > G.out_start) {
        if (G.retry_at_us && now_us() < G.retry_at_us) return 0;
        uint64_t next;
        size_t n = releasable(now_us(), &next);
        if (!n) return 0;   /* -L: not yet */
        if (n > WRITE_PIECE) n = WRITE_PIECE;
#ifdef __APPLE__
        size_t room = send_room();
        if (n > room) {
            n = room > G.lowat ? room : G.lowat < n ? G.lowat : n;
            G.room_cuts++;
        }
#endif
        ssize_t k = write(G.conn, G.out + G.out_start, n);
        if (k > 0) {
            G.out_start += (size_t)k;
            G.out_written += (uint64_t)k;
            G.wait_us = 0;
            G.retry_at_us = 0;
            continue;
        }
        if (k < 0 && errno == EINTR) continue;
        if (k < 0 && errno == EAGAIN) return 0;   /* select reports when there is room */
        if (k < 0 && errno == ENOBUFS) {          /* nothing of the piece went: again after a short wait */
            G.wait_us = !G.wait_us ? 50 : G.wait_us * 2 > 5000 ? 5000 : G.wait_us * 2;
            G.retry_at_us = now_us() + G.wait_us;
            G.enobufs++;
            return 0;
        }
        logm(false, "write to the app: %s", k < 0 ? strerror(errno) : "nothing written");
        return -1;
    }
    G.out_start = G.out_end = 0;
    return 0;
}

/* ---- the tun interface ---- */

#ifdef __APPLE__

static int tun_open(void) {
    int fd = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
    if (fd < 0) {
        logm(false, "socket(PF_SYSTEM): %s", strerror(errno));
        return -1;
    }
    struct ctl_info info = {0};
    snprintf(info.ctl_name, sizeof info.ctl_name, "%s", UTUN_CONTROL_NAME);
    if (ioctl(fd, CTLIOCGINFO, &info)) {
        logm(false, "CTLIOCGINFO %s: %s", UTUN_CONTROL_NAME, strerror(errno));
        close(fd);
        return -1;
    }
    int zero = 0;   /* the plain (non-netif) utun: any MTU, packets through the control socket */
    setsockopt(fd, SYSPROTO_CONTROL, UTUN_OPT_ENABLE_NETIF, &zero, sizeof zero);
    struct sockaddr_ctl sc = {.sc_len = sizeof sc, .sc_family = AF_SYSTEM, .ss_sysaddr = AF_SYS_CONTROL, .sc_id = info.ctl_id,
                              .sc_unit = 0};   /* 0: the next free utunN */
    if (connect(fd, (struct sockaddr *)&sc, sizeof sc)) {
        logm(false, "connect(utun): %s (root is needed)", strerror(errno));
        close(fd);
        return -1;
    }
    socklen_t len = sizeof G.ifname;
    if (getsockopt(fd, SYSPROTO_CONTROL, UTUN_OPT_IFNAME, G.ifname, &len)) {
        logm(false, "UTUN_OPT_IFNAME: %s", strerror(errno));
        close(fd);
        return -1;
    }
    int size = 2 << 20;   /* packets the stack sends while the app is slow wait here instead of failing with ENOBUFS */
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

static void fill_sin(struct sockaddr_in *s, uint32_t a) {
    memset(s, 0, sizeof *s);
    s->sin_len = sizeof *s;
    s->sin_family = AF_INET;
    s->sin_addr.s_addr = a;
}

/* RTM_ADD / RTM_DELETE / RTM_GET of dst/mask through gw. For RTM_GET, *ifindex gets the route's interface (0: none). */
static int route_msg(int type, uint32_t dst, uint32_t mask, uint32_t gw, unsigned short *ifindex) {
    int s = socket(PF_ROUTE, SOCK_RAW, AF_INET);
    if (s < 0) return -1;
    struct {
        struct rt_msghdr h;
        struct sockaddr_in a[3];
        uint8_t room[512];
    } m;
    memset(&m, 0, sizeof m);
    static int seq;
    m.h.rtm_version = RTM_VERSION;
    m.h.rtm_type = (u_char)type;
    m.h.rtm_seq = ++seq;
    m.h.rtm_pid = getpid();
    m.h.rtm_flags = RTF_UP | RTF_STATIC | (gw ? RTF_GATEWAY : 0);
    m.h.rtm_addrs = RTA_DST | RTA_NETMASK | (gw ? RTA_GATEWAY : 0);
    fill_sin(&m.a[0], dst);
    int n = 1;
    if (gw) fill_sin(&m.a[n++], gw);
    fill_sin(&m.a[n++], mask);
    if (type == RTM_GET) m.h.rtm_addrs |= RTA_IFP;
    m.h.rtm_msglen = (u_short)(sizeof m.h + (size_t)n * sizeof m.a[0]);
    int rc = -1;
    if (write(s, &m, m.h.rtm_msglen) == m.h.rtm_msglen) {
        rc = 0;
        if (type == RTM_GET) {
            *ifindex = 0;
            for (int i = 0; i < 20; i++) {
                ssize_t k = read(s, &m, sizeof m);
                if (k < (ssize_t)sizeof m.h) break;
                if (m.h.rtm_seq == seq && m.h.rtm_pid == getpid()) {
                    *ifindex = m.h.rtm_index;
                    break;
                }
            }
        }
    }
    int e = errno;
    close(s);
    errno = e;
    return rc;
}

static int tun_configure(const struct link *l) {
    char a[16], b[16];
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    if (G.addr_guest && (G.addr_guest != l->guest || G.addr_gateway != l->gateway)) {
        struct ifreq del = {0};
        snprintf(del.ifr_name, sizeof del.ifr_name, "%s", G.ifname);
        fill_sin((struct sockaddr_in *)&del.ifr_addr, G.addr_guest);
        ioctl(s, SIOCDIFADDR, &del);
        G.addr_guest = 0;
    }
    if (!G.addr_guest) {
        struct in_aliasreq req;
        memset(&req, 0, sizeof req);
        snprintf(req.ifra_name, sizeof req.ifra_name, "%s", G.ifname);
        fill_sin(&req.ifra_addr, l->guest);
        fill_sin(&req.ifra_dstaddr, l->gateway);
        fill_sin(&req.ifra_mask, htonl(0xffffff00u));
        if (ioctl(s, SIOCAIFADDR, &req)) {
            logm(true, "%s: address %s -> %s: %s", G.ifname, ip_str(l->guest, a), ip_str(l->gateway, b), strerror(errno));
            close(s);
            return -1;
        }
        G.addr_guest = l->guest;
        G.addr_gateway = l->gateway;
    }
    struct ifreq r = {0};
    snprintf(r.ifr_name, sizeof r.ifr_name, "%s", G.ifname);
    r.ifr_mtu = (int)l->mtu;
    if (ioctl(s, SIOCSIFMTU, &r)) logm(true, "%s: MTU %u: %s", G.ifname, l->mtu, strerror(errno));
    memset(&r, 0, sizeof r);
    snprintf(r.ifr_name, sizeof r.ifr_name, "%s", G.ifname);
    G.tun_mtu = ioctl(s, SIOCGIFMTU, &r) == 0 ? (uint32_t)r.ifr_mtu : 1500;
    close(s);
    /* The link's /24 (the DNS address is not the peer) through the peer; the default route comes from configd. */
    uint32_t net = l->gateway & htonl(0xffffff00u);
    if (route_msg(RTM_ADD, net, htonl(0xffffff00u), l->gateway, NULL) && errno != EEXIST)
        logm(true, "route %s/24: %s", ip_str(net, a), strerror(errno));
    return 0;
}

static ssize_t tun_read(uint8_t *buf, size_t cap) {   /* buf has 4 bytes of room before it for the family header */
    ssize_t n = read(G.tun, buf - 4, cap + 4);
    if (n < 0) return -1;
    if (n < 4) return 0;
    uint32_t family;
    memcpy(&family, buf - 4, 4);
    if (ntohl(family) != AF_INET) {
        G.non_ipv4++;
        return 0;
    }
    return n - 4;
}

static int tun_write(uint8_t *packet, size_t n) {   /* 4 bytes before packet may be overwritten */
    uint32_t family = htonl(AF_INET);
    memcpy(packet - 4, &family, 4);
    return write(G.tun, packet - 4, n + 4) == (ssize_t)(n + 4) ? 0 : -1;
}

/* ---- configd ---- */

static SCDynamicStoreRef store;

static CFStringRef cfstr(const char *s) { return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8); }

static CFArrayRef cfarray1(const char *s) {
    CFStringRef v = cfstr(s);
    CFArrayRef a = CFArrayCreate(NULL, (const void **)&v, 1, &kCFTypeArrayCallBacks);
    CFRelease(v);
    return a;
}

static CFStringRef service_key(CFStringRef entity) {
    return SCDynamicStoreKeyCreateNetworkServiceEntity(NULL, kSCDynamicStoreDomainState, CFSTR(SERVICE_ID), entity);
}

/* The three entities of the service, as one dictionary of key -> value. */
static CFDictionaryRef service_dictionaries(const struct link *l) {
    char guest[16], gw[16], dns[16];
    ip_str(l->guest, guest);
    ip_str(l->gateway, gw);
    ip_str(l->dns, dns);
    CFStringRef ifname = cfstr(G.ifname[0] ? G.ifname : "utun?");
    CFMutableDictionaryRef ipv4 = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef v = cfarray1(guest);
    CFDictionarySetValue(ipv4, kSCPropNetIPv4Addresses, v);
    CFRelease(v);
    v = cfarray1(gw);
    CFDictionarySetValue(ipv4, kSCPropNetIPv4DestAddresses, v);
    CFRelease(v);
    v = cfarray1("255.255.255.0");
    CFDictionarySetValue(ipv4, kSCPropNetIPv4SubnetMasks, v);
    CFRelease(v);
    CFStringRef router = cfstr(gw);
    CFDictionarySetValue(ipv4, kSCPropNetIPv4Router, router);
    CFRelease(router);
    CFDictionarySetValue(ipv4, kSCPropInterfaceName, ifname);
    int one = 1;
    CFNumberRef cf_one = CFNumberCreate(NULL, kCFNumberIntType, &one);
    CFDictionarySetValue(ipv4, kSCPropNetOverridePrimary, cf_one);   /* "OverridePrimary": first in line for the primary service */

    CFMutableDictionaryRef dnsd = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    v = cfarray1(dns);
    CFDictionarySetValue(dnsd, kSCPropNetDNSServerAddresses, v);
    CFRelease(v);

    CFMutableDictionaryRef proxies =
        CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *exceptions[] = {CFSTR("*.local"), CFSTR("169.254/16")};
    CFArrayRef ex = CFArrayCreate(NULL, exceptions, 2, &kCFTypeArrayCallBacks);
    CFDictionarySetValue(proxies, kSCPropNetProxiesExceptionsList, ex);
    CFDictionarySetValue(proxies, kSCPropNetProxiesFTPPassive, cf_one);
    CFRelease(ex);
    CFRelease(cf_one);

    CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFStringRef k = service_key(kSCEntNetIPv4);
    CFDictionarySetValue(all, k, ipv4);
    CFRelease(k);
    k = service_key(kSCEntNetDNS);
    CFDictionarySetValue(all, k, dnsd);
    CFRelease(k);
    k = service_key(kSCEntNetProxies);
    CFDictionarySetValue(all, k, proxies);
    CFRelease(k);
    CFRelease(ipv4);
    CFRelease(dnsd);
    CFRelease(proxies);
    CFRelease(ifname);
    return all;
}

static CFArrayRef service_keys(void) {
    CFStringRef keys[3] = {service_key(kSCEntNetIPv4), service_key(kSCEntNetDNS), service_key(kSCEntNetProxies)};
    CFArrayRef a = CFArrayCreate(NULL, (const void **)keys, 3, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 3; i++) CFRelease(keys[i]);
    return a;
}

static bool store_open(void) {
    if (store) return true;
    const void *k[] = {kSCDynamicStoreUseSessionKeys};
    const void *v[] = {kCFBooleanTrue};
    CFDictionaryRef options = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    store = SCDynamicStoreCreateWithOptions(NULL, CFSTR("ddnetd"), options, NULL, NULL);
    CFRelease(options);
    if (!store) logm(true, "configd: %s", SCErrorString(SCError()));
    return store != NULL;
}

static void unregister_service(const char *why) {
    if (!G.registered) return;
    if (store_open()) {
        CFArrayRef keys = service_keys();
        if (!SCDynamicStoreSetMultiple(store, NULL, keys, NULL)) logm(true, "configd: remove: %s", SCErrorString(SCError()));
        CFRelease(keys);
    }
    if (G.own_default_route) {
        route_msg(RTM_DELETE, 0, 0, G.link.gateway, NULL);
        G.own_default_route = false;
    }
    G.registered = false;
    G.verify_at = 0;
    logm(true, "service withdrawn from configd (%s): macOS sees no network", why);
}

static void register_service(void) {
    if (G.no_configd || G.registered || !store_open()) return;
    CFDictionaryRef all = service_dictionaries(&G.link);
    if (!SCDynamicStoreSetMultiple(store, all, NULL, NULL)) {
        logm(true, "configd: set: %s", SCErrorString(SCError()));
    } else {
        G.registered = true;
        G.verify_at = now_ms() + VERIFY_DELAY_MS;
        logm(true, "service %s published in configd for %s (tablet network: %s)", SERVICE_ID, G.ifname, G.link.net);
    }
    CFRelease(all);
}

/* A moment after publishing: is the service primary, and is there a default route through the utun? */
static void verify_service(void) {
    G.verify_at = 0;
    if (!G.registered) return;
    char primary[64] = "none";
    CFStringRef gk = SCDynamicStoreKeyCreateNetworkGlobalEntity(NULL, kSCDynamicStoreDomainState, kSCEntNetIPv4);
    CFPropertyListRef g = SCDynamicStoreCopyValue(store, gk);
    CFRelease(gk);
    if (g && CFGetTypeID(g) == CFDictionaryGetTypeID()) {
        CFStringRef p = CFDictionaryGetValue(g, kSCDynamicStorePropNetPrimaryService);
        if (p && CFGetTypeID(p) == CFStringGetTypeID()) CFStringGetCString(p, primary, sizeof primary, kCFStringEncodingUTF8);
    }
    if (g) CFRelease(g);
    unsigned short ifindex = 0;
    route_msg(RTM_GET, 0, 0, 0, &ifindex);
    unsigned ours = if_nametoindex(G.ifname);
    logm(true, "primary service: %s (%s); default route: %s", primary, strcmp(primary, SERVICE_ID) ? "NOT this one" : "this one",
         ifindex == ours ? G.ifname : ifindex ? "another interface" : "none");
    if (!ifindex) {   /* configd did not install one: do it here, and take it away with the service */
        if (route_msg(RTM_ADD, 0, 0, G.link.gateway, NULL) == 0) {
            G.own_default_route = true;
            logm(true, "default route added through %s", G.ifname);
        } else {
            logm(true, "default route: %s", strerror(errno));
        }
    }
}

static void print_dry_run(void) {
    G.link = (struct link){.guest = UN_DEFAULT_GUEST, .gateway = UN_DEFAULT_GATEWAY, .dns = UN_DEFAULT_DNS, .mtu = UN_DEFAULT_MTU};
    snprintf(G.ifname, sizeof G.ifname, "utun9");
    CFDictionaryRef all = service_dictionaries(&G.link);
    CFIndex n = CFDictionaryGetCount(all);
    const void **keys = calloc((size_t)n, sizeof *keys), **values = calloc((size_t)n, sizeof *values);
    CFDictionaryGetKeysAndValues(all, keys, values);
    for (CFIndex i = 0; i < n; i++) {
        CFStringRef d = CFCopyDescription(values[i]);
        char key[256], text[2048];
        CFStringGetCString(keys[i], key, sizeof key, kCFStringEncodingUTF8);
        CFStringGetCString(d, text, sizeof text, kCFStringEncodingUTF8);
        printf("%s = %s\n", key, text);
        CFRelease(d);
    }
    free(keys);
    free(values);
    CFRelease(all);
    char a[16], b[16];
    printf("utun9: inet %s --> %s netmask 0xffffff00 mtu %u; route add -net 10.0.2.0/24 %s\n", ip_str(G.link.guest, a),
           ip_str(G.link.gateway, b), G.link.mtu, b);
}

static int transport_listen(void) {
    int s = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (s < 0) return -1;   /* ENODEV/EAFNOSUPPORT until AVFVsock has registered */
    int size = 1 << 20;     /* inherited by the connection; its buffer is the credit the app may send ahead */
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
    struct sockaddr_vm a = {.svm_len = sizeof a, .svm_family = AF_VSOCK, .svm_port = G.port, .svm_cid = VMADDR_CID_ANY};
    if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 2)) {
        int e = errno;
        close(s);
        errno = e;
        return -1;
    }
    fcntl(s, F_SETFD, FD_CLOEXEC);
    return s;
}

static const char *os_version(void) {
    static char v[32];
    size_t n = sizeof v;
    if (sysctlbyname("kern.osproductversion", v, &n, NULL, 0)) snprintf(v, sizeof v, "?");
    return v;
}

#else /* Linux: the desktop test */

static int tun_open(void) {
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        logm(false, "/dev/net/tun: %s", strerror(errno));
        return -1;
    }
    struct ifreq r = {0};
    r.ifr_flags = IFF_TUN | IFF_NO_PI;
    snprintf(r.ifr_name, sizeof r.ifr_name, "ddnet0");
    if (ioctl(fd, TUNSETIFF, &r)) {
        logm(false, "TUNSETIFF: %s", strerror(errno));
        close(fd);
        return -1;
    }
    snprintf(G.ifname, sizeof G.ifname, "%s", r.ifr_name);
    return fd;
}

static void fill_sa(struct sockaddr *sa, uint32_t a) {
    struct sockaddr_in s = {.sin_family = AF_INET, .sin_addr.s_addr = a};
    memcpy(sa, &s, sizeof s);
}

static int add_route(int s, uint32_t dst, uint32_t mask) {
    struct rtentry rt;
    memset(&rt, 0, sizeof rt);
    fill_sa(&rt.rt_dst, dst);
    fill_sa(&rt.rt_genmask, mask);
    rt.rt_flags = RTF_UP;
    rt.rt_dev = G.ifname;
    return ioctl(s, SIOCADDRT, &rt) && errno != EEXIST ? -1 : 0;
}

static int tun_configure(const struct link *l) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct ifreq r = {0};
    snprintf(r.ifr_name, sizeof r.ifr_name, "%s", G.ifname);
    fill_sa(&r.ifr_addr, l->guest);
    int rc = ioctl(s, SIOCSIFADDR, &r);
    fill_sa(&r.ifr_dstaddr, l->gateway);
    rc |= ioctl(s, SIOCSIFDSTADDR, &r);
    fill_sa(&r.ifr_netmask, htonl(0xffffffffu));
    rc |= ioctl(s, SIOCSIFNETMASK, &r);
    r.ifr_mtu = (int)l->mtu;
    if (ioctl(s, SIOCSIFMTU, &r)) logm(true, "%s: MTU %u: %s", G.ifname, l->mtu, strerror(errno));
    rc |= ioctl(s, SIOCGIFFLAGS, &r);
    r.ifr_flags |= IFF_UP | IFF_RUNNING;
    rc |= ioctl(s, SIOCSIFFLAGS, &r);
    G.tun_mtu = ioctl(s, SIOCGIFMTU, &r) == 0 ? (uint32_t)r.ifr_mtu : 1500;
    if (rc) logm(true, "%s: configuration: %s", G.ifname, strerror(errno));
    G.addr_guest = l->guest;
    G.addr_gateway = l->gateway;
    close(s);
    return rc ? -1 : 0;
}

static ssize_t tun_read(uint8_t *buf, size_t cap) {
    ssize_t n = read(G.tun, buf, cap);
    if (n > 0 && (buf[0] >> 4) != 4) {
        G.non_ipv4++;
        return 0;
    }
    return n;
}

static int tun_write(uint8_t *packet, size_t n) { return write(G.tun, packet, n) == (ssize_t)n ? 0 : -1; }

/* "Registration" here is the default route and resolv.conf. */
static void register_service(void) {
    if (G.no_configd || G.registered) return;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    char a[16];
    if (add_route(s, 0, 0) || add_route(s, G.link.gateway & htonl(0xffffff00u), htonl(0xffffff00u)))
        logm(true, "routes: %s", strerror(errno));
    close(s);
    FILE *f = fopen("/etc/resolv.conf", "w");
    if (f) {
        fprintf(f, "nameserver %s\n", ip_str(G.link.dns, a));
        fclose(f);
    }
    G.registered = true;
    logm(true, "default route and resolver set for %s (tablet network: %s)", G.ifname, G.link.net);
}

static void unregister_service(const char *why) {
    if (!G.registered) return;
    struct rtentry rt;
    memset(&rt, 0, sizeof rt);
    fill_sa(&rt.rt_dst, 0);
    fill_sa(&rt.rt_genmask, 0);
    rt.rt_dev = G.ifname;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    ioctl(s, SIOCDELRT, &rt);
    close(s);
    G.registered = false;
    logm(true, "default route removed (%s)", why);
}

static void verify_service(void) { G.verify_at = 0; }

static int transport_listen(void) { return -2; }   /* the virtio-serial port needs no listening socket */

/* /dev/vportNpM of the port named G.serial. */
static int serial_open(void) {
    DIR *d = opendir("/sys/class/virtio-ports");
    if (!d) return -1;
    struct dirent *e;
    int fd = -1;
    while ((e = readdir(d)) && fd < 0) {
        if (e->d_name[0] == '.') continue;
        char path[300], name[64] = "";
        snprintf(path, sizeof path, "/sys/class/virtio-ports/%s/name", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(name, sizeof name, f)) name[strcspn(name, "\n")] = 0;
        fclose(f);
        if (strcmp(name, G.serial)) continue;
        snprintf(path, sizeof path, "/dev/%s", e->d_name);
        fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    }
    closedir(d);
    return fd;
}

static const char *os_version(void) { return "linux test"; }

#endif

/* ---- a session with the app ---- */

static void stats(bool force) {
    uint64_t now = now_ms();
    uint64_t bytes = G.bytes_to_app + G.bytes_from_app;
    if (!force && (now - G.last_stats_ms < (G.verbose ? 10000u : 60000u) || bytes == G.last_stats_bytes)) return;
    G.last_stats_ms = now;
    G.last_stats_bytes = bytes;
    logm(G.verbose || force, "to app %llu packets / %.1f MB, from app %llu / %.1f MB in %llu reads; utun writes %.1f ms in all, "
         "longest %llu us; dropped: utun full %llu (ENOBUFS %llu), not IPv4 %llu, on purpose %llu; app slow %llu, vsock refusals %llu, "
         "writes cut to the vsock's room %llu",
         (unsigned long long)G.pkts_to_app, G.bytes_to_app / 1e6, (unsigned long long)G.pkts_from_app, G.bytes_from_app / 1e6,
         (unsigned long long)G.vsock_reads, G.tun_write_us / 1e3, (unsigned long long)G.tun_write_max_us,
         (unsigned long long)G.tun_write_drops, (unsigned long long)G.tun_enobufs, (unsigned long long)G.non_ipv4,
         (unsigned long long)G.dropped, (unsigned long long)G.out_full_waits, (unsigned long long)G.enobufs,
         (unsigned long long)G.room_cuts);
    G.tun_write_max_us = 0;   /* the longest since the last line */
}

static void apply_link(bool up, const char *net) {
    snprintf(G.link.net, sizeof G.link.net, "%s", net && net[0] ? net : "?");
    G.link.up = up;
    if (up) register_service();
    else unregister_service("the tablet has no network");
}

static void send_hello(void) {
    struct un_hello h = {.magic = UN_MAGIC, .version = UN_VERSION, .mtu = G.tun_mtu, .guest_ip = G.link.guest,
                         .gateway_ip = G.link.gateway, .dns_ip = G.link.dns, .flags = G.registered ? UN_HELLO_REGISTERED : 0u};
    snprintf(h.name, sizeof h.name, "%s", G.ifname);
    snprintf(h.info, sizeof h.info, "%s, %s", VERSION, os_version());
    queue_record(UN_HELLO, &h, sizeof h);
}

static int handle_hello(const uint8_t *body, uint32_t n) {
    struct un_hello h = {0};
    memcpy(&h, body, n < sizeof h ? n : sizeof h);
    if (h.magic != UN_MAGIC || h.version != UN_VERSION) {
        logm(false, "app HELLO: magic %#x version %u, expected %#x %u", h.magic, h.version, UN_MAGIC, UN_VERSION);
        return -1;
    }
    struct link l = {.guest = h.guest_ip ? h.guest_ip : UN_DEFAULT_GUEST,
                     .gateway = h.gateway_ip ? h.gateway_ip : UN_DEFAULT_GATEWAY,
                     .dns = h.dns_ip ? h.dns_ip : UN_DEFAULT_DNS,
                     .mtu = h.mtu >= UN_MIN_MTU && h.mtu <= UN_MAX_MTU ? h.mtu : UN_DEFAULT_MTU,
                     .host_loopback = h.flags & UN_HELLO_HOST_LOOPBACK};
    if (G.mtu_cap && l.mtu > G.mtu_cap) l.mtu = G.mtu_cap;
    bool changed = l.guest != G.link.guest || l.gateway != G.link.gateway || l.dns != G.link.dns;
    if (changed) unregister_service("new addresses");
    G.link.guest = l.guest;
    G.link.gateway = l.gateway;
    G.link.dns = l.dns;
    G.link.mtu = l.mtu;
    G.link.host_loopback = l.host_loopback;
    if (tun_configure(&G.link)) return -1;
    char a[16], b[16], c[16], name[33] = {0};
    memcpy(name, h.name, sizeof h.name);
    logm(true, "%s: %s -> %s, dns %s, mtu %u (asked %u); app: %.64s", G.ifname, ip_str(l.guest, a), ip_str(l.gateway, b),
         ip_str(l.dns, c), G.tun_mtu, h.mtu, h.info);
    apply_link(h.flags & UN_HELLO_LINK_UP, name);
    send_hello();
    return 0;
}

/* Handles the whole records in the input buffer. -1: the stream is broken. */
static int handle_input(bool *hello_seen) {
    while (G.in_end - G.in_start >= sizeof(struct un_record)) {
        struct un_record h;
        memcpy(&h, G.in + G.in_start, sizeof h);
        if (h.length > UN_MAX_RECORD) {
            logm(false, "record of %u bytes from the app: the stream is out of step", h.length);
            return -1;
        }
        if (G.in_end - G.in_start < sizeof h + h.length) break;
        uint8_t *body = G.in + G.in_start + sizeof h;
        G.in_start += sizeof h + h.length;
        if (!*hello_seen && h.type != UN_HELLO) continue;
        switch (h.type) {
        case UN_HELLO:
            if (handle_hello(body, h.length)) return -1;
            *hello_seen = true;
            break;
        case UN_PACKET: {
            G.pkts_from_app++;
            G.bytes_from_app += h.length;
            if (G.drop_every && ++G.drop_count_in % G.drop_every == 0) {
                G.dropped++;
                break;
            }
            if (h.length < 20) {
                G.tun_write_drops++;
                break;
            }
            uint64_t t0 = now_us();
            int rc = tun_write(body, h.length);
            int e = errno;
            uint64_t dt = now_us() - t0;
            G.tun_write_us += dt;
            if (dt > G.tun_write_max_us) G.tun_write_max_us = dt;
            if (rc) {   /* the app's TCP sends it again */
                G.tun_write_drops++;
                if (e == ENOBUFS) G.tun_enobufs++;
                if (!G.tun_error_logged) logm(true, "%s: write: %s (later failures only counted: utun full)", G.ifname, strerror(e));
                G.tun_error_logged = true;
            }
            break;
        }
        case UN_LOG: {
            char line[1024];
            size_t k = h.length < sizeof line - 1 ? h.length : sizeof line - 1;
            memcpy(line, body, k);
            line[k] = 0;
            logm(false, "app: %s", line);
            break;
        }
        case UN_LINK: {
            struct un_link l = {0};
            memcpy(&l, body, h.length < sizeof l ? h.length : sizeof l);
            char name[33] = {0};
            memcpy(name, l.name, sizeof l.name);
            logm(true, "tablet network %s (%s)", l.up ? "up" : "down", name);
            apply_link(l.up != 0, name);
            break;
        }
        default:
            break;
        }
    }
    if (G.in_start == G.in_end) G.in_start = G.in_end = 0;
    else if (G.in_start > IN_CAP / 2) {
        memmove(G.in, G.in + G.in_start, G.in_end - G.in_start);
        G.in_end -= G.in_start;
        G.in_start = 0;
    }
    return 0;
}

/* Packets from the utun into records for the app, while there is room. */
static void read_tun(void) {
    size_t need = sizeof(struct un_record) + 4 + (G.tun_mtu > 1500 ? G.tun_mtu : 1500);
    for (int i = 0; i < TUN_BATCH; i++) {
        if (out_room() < need) {
            G.out_full_waits++;
            return;
        }
        uint8_t *rec = G.out + G.out_end;
        ssize_t n = tun_read(rec + sizeof(struct un_record), OUT_CAP - G.out_end - sizeof(struct un_record) - 4);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ENOBUFS) return;
            logm(true, "%s: read: %s; exiting (launchd starts a new one)", G.ifname, strerror(errno));
            exit(1);   /* the interface is gone: a fresh process opens a new one */
        }
        if (n == 0) continue;
        if (G.conn < 0) continue;   /* no app: the packet is dropped */
        if (G.drop_every && ++G.drop_count_out % G.drop_every == 0) {
            G.dropped++;
            continue;
        }
        struct un_record h = {.type = UN_PACKET, .length = (uint32_t)n};
        memcpy(rec, &h, sizeof h);
        appended(sizeof h + (size_t)n);
        G.pkts_to_app++;
        G.bytes_to_app += (uint64_t)n;
    }
}

/* -R: bytes that may be read from the app now (SIZE_MAX: no limit); *wait_us: how long until 16 KiB may, when none may now. */
static size_t read_budget(uint64_t now, uint64_t *wait_us) {
    *wait_us = 0;
    if (!G.rate) return SIZE_MAX;
    G.tokens += (double)(now - G.token_at_us) * (double)G.rate / 1e6;
    G.token_at_us = now;
    double cap = (double)G.rate / 50 > 65536 ? (double)G.rate / 50 : 65536;   /* a burst of 20 ms at most */
    if (G.tokens > cap) G.tokens = cap;
    if (G.tokens >= 16384) return (size_t)G.tokens;   /* not a read per byte: 16 KiB at least */
    *wait_us = (uint64_t)((16384 - G.tokens) * 1e6 / (double)G.rate) + 1;
    return 0;
}

static void session(int fd) {
    G.conn = fd;
    G.out_start = G.out_end = G.in_start = G.in_end = 0;
    G.out_appended = G.out_written = G.released = 0;
    G.delay_head = G.delay_tail = 0;
    G.tokens = 0;
    G.token_at_us = now_us();
    G.wait_us = 0;
    G.retry_at_us = 0;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int lowat = 0;
    socklen_t lowat_length = sizeof lowat;
    G.lowat = !getsockopt(fd, SOL_SOCKET, SO_SNDLOWAT, &lowat, &lowat_length) && lowat > 0 ? (size_t)lowat : 512;
    if (G.lowat > WRITE_PIECE) G.lowat = WRITE_PIECE;
    bool hello_seen = false;
    uint64_t started = now_ms();
    const char *why = "the app closed the connection";
    while (!stopping) {
        fd_set r, w;
        FD_ZERO(&r);
        FD_ZERO(&w);
        int top = fd > G.tun ? fd : G.tun;
        uint64_t now = now_us(), budget_wait, release_at;
        size_t budget = read_budget(now, &budget_wait);
        if (G.in_end < IN_CAP && budget) FD_SET(fd, &r);
        if (hello_seen && out_room() >= sizeof(struct un_record) + 4 + G.tun_mtu) FD_SET(G.tun, &r);
        bool waiting = G.retry_at_us != 0;
        size_t ready = releasable(now, &release_at);
        if (ready && !waiting) FD_SET(fd, &w);
        uint64_t wake = 1000000;   /* microseconds to wait at most */
        if (waiting) wake = G.retry_at_us > now ? G.retry_at_us - now : 0;
        else if (G.verify_at) wake = 200000;
        if (budget_wait && budget_wait < wake) wake = budget_wait;
        if (!ready && release_at && release_at - now < wake) wake = release_at > now ? release_at - now : 0;
        struct timeval tv = {(time_t)(wake / 1000000u), (suseconds_t)(wake % 1000000u)};
        int n = select(top + 1, &r, &w, NULL, &tv);
        if (n < 0 && errno != EINTR) {
            why = strerror(errno);
            break;
        }
        if (n > 0 && FD_ISSET(fd, &r)) {
            size_t want = IN_CAP - G.in_end;
            if (want > budget) want = budget;
            ssize_t k = read(fd, G.in + G.in_end, want);
            if (k == 0) break;
            if (k < 0 && errno != EAGAIN && errno != EINTR) {
                why = strerror(errno);
                break;
            }
            if (k > 0) {
                G.vsock_reads++;
                if (G.rate) G.tokens -= (double)k;
                G.in_end += (size_t)k;
                if (handle_input(&hello_seen)) {
                    why = "a bad record";
                    break;
                }
            }
        }
        if (!hello_seen && now_ms() - started > HELLO_TIMEOUT_MS) {
            why = "no HELLO from the app";
            break;
        }
        if (n > 0 && FD_ISSET(G.tun, &r)) read_tun();
        if (G.retry_at_us && now_us() >= G.retry_at_us) G.retry_at_us = 0;
        if (stats_wanted) {
            stats_wanted = 0;
            stats(true);
            if (hello_seen) queue_record(UN_STATS, NULL, 0);
        }
        if (flush_out()) {
            why = "the connection failed";
            break;
        }
        if (G.verify_at && now_ms() >= G.verify_at) verify_service();
        stats(false);
    }
    if (stopping) why = "stopping";
    unregister_service(why);
    if (hello_seen || !G.serial) {   /* (the test's serial port reads as closed while the host side is away: no log for that) */
        stats(true);
        logm(false, "session ended after %llu s: %s", (unsigned long long)((now_ms() - started) / 1000u), why);
    }
    G.conn = -1;
}

static void on_signal(int sig) {
    if (sig == SIGUSR1) stats_wanted = 1;
    else stopping = 1;
}

static void usage(void) {
    fprintf(stderr, "usage: ddnetd [-p PORT] [-m MTU] [-n] [-v] [-D N] [-R MBPS] [-L MS] [--dry-run]%s\n",
#ifdef __APPLE__
            ""
#else
            " --serial NAME"
#endif
    );
    exit(2);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-p") && i + 1 < argc) G.port = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "-m") && i + 1 < argc) G.mtu_cap = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "-n")) G.no_configd = true;
        else if (!strcmp(a, "-v")) G.verbose = true;
        else if (!strcmp(a, "-D") && i + 1 < argc) G.drop_every = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "-R") && i + 1 < argc) G.rate = (uint64_t)(strtod(argv[++i], NULL) * 1e6);
        else if (!strcmp(a, "-L") && i + 1 < argc) G.delay_us = (uint64_t)(strtod(argv[++i], NULL) * 1e3);
        else if (!strcmp(a, "--dry-run")) G.dry_run = true;
        else if (!strcmp(a, "--serial") && i + 1 < argc) G.serial = argv[++i];
        else usage();
    }
    if (G.port < 1024 || (G.mtu_cap && G.mtu_cap < UN_MIN_MTU)) usage();
#ifdef __APPLE__
    if (G.dry_run) {
        print_dry_run();
        return 0;
    }
#else
    if (!G.serial) usage();
#endif
    setvbuf(stderr, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);   /* no SA_RESTART: select returns at once */
#ifdef __APPLE__
    /* Every packet of the guest passes this thread: run it before the background work (and the UI's helpers) that a busy guest
     * has plenty of. */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    G.out = malloc(OUT_CAP);
    G.in = malloc(IN_CAP);
    if (G.delay_us) G.delay = malloc(DELAY_RING * sizeof *G.delay);
    if (!G.out || !G.in || (G.delay_us && !G.delay)) return 1;
    G.link = (struct link){.guest = UN_DEFAULT_GUEST, .gateway = UN_DEFAULT_GATEWAY, .dns = UN_DEFAULT_DNS, .mtu = UN_DEFAULT_MTU};
    logm(false, "%s starting (%s), port %u%s", VERSION, os_version(), G.port, G.no_configd ? ", no configd service" : "");
    if (G.rate || G.delay_us)
        logm(false, "test conditions: reading the app's stream at %.1f MB/s at most, holding what goes to the app %.1f ms",
             G.rate / 1e6, G.delay_us / 1e3);
    while (!stopping && (G.tun = tun_open()) < 0) sleep(10);
    if (stopping) return 0;
    G.tun_mtu = 1500;
    logm(false, "interface %s", G.ifname);
    int listener = -1;
    unsigned listen_failures = 0;
    while (!stopping) {
        int fd = -1;
#ifdef __APPLE__
        if (listener < 0) {
            listener = transport_listen();
            if (listener < 0) {
                if (listen_failures++ % 30 == 0) logm(false, "vsock port %u: %s (trying again)", G.port, strerror(errno));
                sleep(2);
                continue;
            }
            logm(false, "listening on vsock port %u", G.port);
        }
        fd_set r;
        FD_ZERO(&r);
        FD_SET(listener, &r);
        FD_SET(G.tun, &r);
        struct timeval tv = {1, 0};
        int top = listener > G.tun ? listener : G.tun;
        int ready = select(top + 1, &r, NULL, NULL, &tv);
        if (stats_wanted) {
            stats_wanted = 0;
            stats(true);
        }
        if (ready <= 0) continue;
        if (FD_ISSET(G.tun, &r)) read_tun();   /* no app: drained and dropped */
        if (!FD_ISSET(listener, &r)) continue;
        fd = accept(listener, NULL, NULL);
        if (fd < 0) continue;
        int size = 1 << 20;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
#else
        (void)transport_listen;
        (void)listen_failures;
        fd = serial_open();
        if (fd < 0) {
            sleep(1);
            continue;
        }
#endif
        if (!G.serial) logm(false, "app connected");
        session(fd);
        close(fd);
#ifndef __APPLE__
        if (!stopping) usleep(300000);   /* the host side may still be gone: reopen in a moment */
#endif
    }
    if (listener >= 0) close(listener);
    unregister_service("stopping");
    logm(false, "stopped");
    return 0;
}
