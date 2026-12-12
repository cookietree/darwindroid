/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddnet: the app half of the guest's network link. See ddnet.h and avf/docs/reports/network-bridge.md.
 *
 * Why a small stack of our own and not lwIP or libslirp: the link to the guest is a vsock stream, so nothing between the guest's
 * utun and this code loses, reorders or duplicates packets except when a queue overflows (the guest's TCP then retransmits). But
 * the link can be slow (the vsock's credit, a busy guest), so segments may wait long in queues on the way. That leaves the parts of
 * TCP a terminating proxy needs: the handshake, data with windows, a retransmission timer from measured round trips (RFC 6298)
 * that runs only once a segment has left our queue, fast retransmission, a congestion window that matters only after a loss, a
 * persist probe and the close; toward us an out-of-order queue with SACK. No timestamps. Each guest connection becomes one ordinary
 * non-blocking socket; backpressure is the windows on both sides. libslirp needs glib, lwIP needs a patch to accept every
 * destination and a second set of buffers; both would be more code to carry than this.
 *
 * One thread, one event loop (epoll on Linux and Android, kqueue on macOS for the desktop test):
 * - the guest stream: records of ddnet-wire.h; PACKETs are IPv4 packets from the guest's utun;
 * - TCP: a guest SYN to A:P starts a non-blocking connect to A:P; the SYN-ACK goes back only once that connect succeeded (a refused
 *   or failed connect is a RST), so the guest sees the real outcome;
 * - UDP: one socket per guest source port, any destination (full cone); queries to the link's DNS address go to the platform
 *   resolver (dns_send) or to a configured server;
 * - ICMP echo through datagram ICMP ("ping") sockets where the system allows them; the gateway and DNS addresses answer themselves;
 * - the test service: TCP to the gateway's port 8080 (UN_TEST_PORT) reaches a small HTTP server of this library on 127.0.0.1, so
 *   the guest can measure the link alone (NAT, vsock, guest) without the internet: GET /down?bytes=N, POST /up; and POST /share,
 *   the guest's "Send with tablet (Quick Share)": files of the shared storage to the platform's share sheet (cfg->share);
 * - the file server: TCP to the gateway's port 2049 (UN_FILES_PORT) reaches ddfs.c's NFSv3 server, which runs for the process's
 *   life (started by the first session that names files_root), so the guest's mount of the tablet's storage outlives sessions.
 */
#define _GNU_SOURCE
#include "ddnet.h"
#include "ddfs.h"
#include "../ddnet-wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/epoll.h>
#define UN_EPOLL 1
#elif defined(__APPLE__)
#include <sys/event.h>
#define UN_KQUEUE 1
#else
#error "ddnet needs epoll or kqueue"
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0   /* macOS: SO_NOSIGPIPE on each socket instead */
#endif

/* ---- limits ---- */

#define IN_CAP (1u << 20)        /* guest stream input buffer */
#define OUT_CAP (2u << 20)       /* guest stream output buffer */
#define OUT_RESERVE (192u << 10) /* input is processed only while this much output space is free */
#define OUT_DATA_LIMIT (256u << 10) /* TCP data waits (in turn, in the pending list) while this much is queued to the guest: the
                                       queue is delay for every flow, and the vsock and the guest have buffers of their own */
#define TCP_QUANTUM (64u << 10)  /* data one flow sends before the next waiting one gets its turn */
#define UP_CAP (256u << 10)      /* per connection, guest -> remote not yet written: our window to the guest */
#define DOWN_CAP (256u << 10)    /* per connection, remote -> guest not yet acknowledged */
#define RING_MIN (16u << 10)
#define MAX_TCP 4096
#define MAX_UDP 1024
#define MAX_DNS 256
#define MAX_ICMP 64
#define MAX_OOO 256              /* out-of-order segments kept per connection (within the window) */
#define SACK_ROOM 36             /* NOP NOP and four SACK blocks */
#define HASH_SIZE 4096
#define RTO_INIT_MS 300          /* before a round trip was measured: the SYN-ACK crosses only the local link (RFC 6298 says 1 s) */
#define RTO_MIN_MS 150           /* macOS holds an ACK up to 100 ms; a spurious timeout costs one segment (cwnd) */
#define RTO_MAX_MS 4000
#define RTO_RETRIES 12
#define TIMER_GRAIN_MS 50        /* the sweep runs the timers this often */
#define REXMIT_AGAIN_MIN_MS 20   /* in recovery, duplicate ACKs a round trip after a retransmission: it was lost too */
#define CWND_MAX DOWN_CAP        /* (no more can be in flight: unacknowledged bytes stay in the ring) */
#define LOG_BUDGET 30            /* per-connection lines in one statistics period */
#define TEST_CONNECTIONS 16      /* the test service's connections at once */
#define SHARE_MAX 65536u         /* POST /share: the list's bytes */
#define SHARE_FILES 64           /* POST /share: files at once */
#define CONNECT_TIMEOUT_MS 60000
#define UDP_IDLE_MS 120000
#define UDP_DNS_IDLE_MS 15000    /* a flow that only ever sent to port 53 */
#define ICMP_IDLE_MS 15000
#define DNS_TIMEOUT_MS 10000
#define STATS_EVERY_MS 30000

enum { EV_R = 1, EV_W = 2 };
enum ev_kind { K_GUEST, K_CONTROL, K_TCP, K_UDP, K_ICMP, K_DNS };

/* The first member of every object the event loop sees. A freed object goes to the graveyard and is released at the end of the
 * loop iteration, so that events already returned for it in the same batch find it marked dead instead of reused memory. */
struct ev {
    int fd;
    unsigned char kind;
    unsigned char want, have;   /* EV_R|EV_W wanted now, registered now */
    bool added, dead;
    struct ev *grave;
};

struct ring {
    uint8_t *p;
    uint32_t cap, head, len;
};

enum { TS_CONNECTING, TS_SYN_RCVD, TS_ESTABLISHED };

/* A segment from the guest that arrived after a gap, kept until the gap is filled (sorted by seq; overlaps are trimmed when they
 * are delivered). The guest's sender counts every duplicate ACK as a segment that arrived, so dropping these would make it see
 * reordering where there is loss; with SACK it also learns exactly what is missing. */
struct seg {
    struct seg *next;
    uint32_t seq, len;
    bool fin;
    uint8_t data[];
};

struct tcp_flow {
    struct ev ev;                /* first: the event's owner pointer is the flow */
    struct tcp_flow *hnext, *pnext;
    bool pending;                /* on the list of flows waiting for guest output space */
    uint32_t raddr, conn_addr;   /* the guest's destination; where the socket connects (the host loopback mapping) */
    uint16_t gport, rport;       /* network order */
    int state;
    /* toward the guest */
    uint32_t iss, snd_una, snd_nxt, snd_max, fin_seq, snd_wnd;
    uint16_t mss;
    uint8_t snd_scale, rcv_scale;
    bool fin_valid, fin_acked, remote_eof, guest_fin, shut_wr, need_ack, in_recovery, sack_ok;
    uint8_t dupacks;
    uint32_t recover;            /* snd_max when a fast retransmission started: recovery ends once that is acknowledged */
    /* from the guest */
    uint32_t irs, rcv_nxt, adv_wnd;
    struct seg *ooo;
    uint32_t ooo_bytes, ooo_last;
    uint16_t ooo_count;
    struct ring up, down;
    uint64_t rto_at, persist_at, deadline, rexmit_at;
    uint32_t rto_ms, persist_ms;
    uint8_t retries;
    uint32_t cwnd, ssthresh;     /* the congestion window: the whole ring until a loss, then slow start (RFC 5681) */
    uint32_t srtt8, rttvar4;     /* smoothed round trip x8 and its variation x4, in ms (as BSD keeps them); 0: none measured */
    uint32_t rtt_seq;            /* the first byte of the segment being timed */
    uint64_t rtt_at;             /* when it was sent; 0: none timed (Karn: never a retransmitted one) */
    uint64_t sent_mark;          /* S.out_total after this flow's latest segment: until S.out_flushed passes it, that segment is
                                    still in our queue to the guest, and no retransmission timeout counts */
    uint64_t started, bytes_rexmit;
    uint32_t n_rto, n_fast, rtt_min, rtt_max;
    uint64_t bytes_up, bytes_down;
};

struct udp_flow {
    struct ev ev;
    struct udp_flow *hnext;
    uint16_t gport;
    bool only_dns, df;            /* df: the socket refuses to fragment (as the guest's last datagram asked) */
    uint64_t last;
};

struct icmp_flow {
    struct ev ev;
    struct icmp_flow *hnext;
    uint16_t gid;
    uint64_t last;
};

struct dns_query {
    struct ev ev;
    struct dns_query *next;
    uint16_t gport, id;
    uint64_t deadline;
};

/* pkts_in/bytes_in: IP packets from the guest; pkts_out/bytes_out: IP packets to the guest (rexmit_bytes of them TCP payload sent
 * again); sock_in/sock_out: payload read from and written to the sockets (TCP and UDP), what the internet side sees. */
struct stats {
    uint64_t pkts_in, pkts_out, bytes_in, bytes_out, rexmit_bytes, sock_in, sock_out;
    uint64_t tcp_opened, tcp_refused, tcp_reset_out, tcp_rto, tcp_fast_rexmit, tcp_probes, tcp_ooo;
    uint64_t udp_sent, udp_recv, dns_queries, dns_answers, dns_failed, icmp_echo;
    uint64_t drop_icmp, drop_ipv6, drop_proto, drop_bad, drop_addr, drop_frag, drop_nospace, drop_limit, udp_too_big;
    uint64_t rtt_sum, rtt_count;   /* this statistics period's round-trip samples */
    uint32_t rtt_max;
};

struct buf {
    uint8_t *p;
    size_t cap, start, end;
};

static struct state {
    const struct ddnet_config *cfg;
    uint32_t guest, gateway, dns, mtu;
    int evfd;
    struct ev guest_ev, control_ev;
    struct buf in, out;
    struct tcp_flow *tcp[HASH_SIZE];
    struct udp_flow *udp[HASH_SIZE];
    struct icmp_flow *icmp[MAX_ICMP];
    struct dns_query *dns_list;
    struct tcp_flow *pending, *pending_tail;   /* flows with output to make, in turn */
    uint64_t out_total, out_flushed;           /* bytes put in the output buffer, and written to the guest stream, so far */
    struct ev *graveyard;
    unsigned tcp_count, udp_count, icmp_count, dns_count;
    uint16_t ip_id;
    uint64_t now, next_sweep, next_stats, last_stats_bytes;
    bool stop, guest_closed, error, ping_warned, hello_seen, guest_not_socket;
    struct stats st;
    unsigned log_budget, log_suppressed;
    uint32_t icmp_logged, proto_logged[8];   /* the dropped kinds already logged once */
    int test_fd, test_stop[2];               /* the test service: its listening socket, and the pipe that ends its thread */
    uint16_t test_port;                      /* network order; 0: not running */
    pthread_t test_thread;
    char guest_name[32], guest_info[64];
} S;

/* ---- small helpers ---- */

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...) {
    char line[1100];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (S.cfg && S.cfg->log) S.cfg->log(S.cfg->ctx, line);
    else fprintf(stderr, "ddnet: %s\n", line);
}

static const char *ip_str(uint32_t a, char *b) {   /* b: 16 bytes */
    const uint8_t *p = (const uint8_t *)&a;
    snprintf(b, 16, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
    return b;
}

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static inline bool seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static inline bool seq_leq(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }
static inline bool seq_gt(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }
static inline uint32_t min32(uint32_t a, uint32_t b) { return a < b ? a : b; }
static inline uint32_t max32(uint32_t a, uint32_t b) { return a > b ? a : b; }

/* A per-connection line, while this period's budget lasts (the statistics line counts the rest). */
static bool flow_log(void) {
    if (S.log_budget) {
        S.log_budget--;
        return true;
    }
    S.log_suppressed++;
    return false;
}

static const char *flag_str(uint8_t flags, char *b) {   /* b: 8 bytes */
    char *p = b;
    if (flags & 0x02) *p++ = 'S';
    if (flags & 0x01) *p++ = 'F';
    if (flags & 0x04) *p++ = 'R';
    if (flags & 0x08) *p++ = 'P';
    if (flags & 0x10) *p++ = '.';
    *p = 0;
    return b;
}

/* The Internet checksum: sum in host order, store the folded result in host order (it is byte-order independent). */
static uint64_t csum_add(uint64_t sum, const void *data, size_t n) {
    const uint8_t *p = data;
    while (n >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        sum += (w & 0xffffffffu) + (w >> 32);
        p += 8;
        n -= 8;
    }
    if (n >= 4) {
        uint32_t w;
        memcpy(&w, p, 4);
        sum += w;
        p += 4;
        n -= 4;
    }
    if (n >= 2) {
        uint16_t w;
        memcpy(&w, p, 2);
        sum += w;
        p += 2;
        n -= 2;
    }
    if (n) {
        uint16_t w = 0;
        memcpy(&w, p, 1);
        sum += w;
    }
    return sum;
}

static uint16_t csum_fold(uint64_t sum) {
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static void set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void no_sigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)fd;
#endif
}

/* ---- events ---- */

static int ev_apply(struct ev *e) {
#if UN_EPOLL
    struct epoll_event ee = {.events = (e->want & EV_R ? EPOLLIN : 0u) | (e->want & EV_W ? EPOLLOUT : 0u), .data.ptr = e};
    if (epoll_ctl(S.evfd, e->added ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, e->fd, &ee)) return -1;
    e->added = true;
#else
    struct kevent ch[2];
    int n = 0;
    if ((e->want ^ e->have) & EV_R) EV_SET(&ch[n++], e->fd, EVFILT_READ, e->want & EV_R ? EV_ADD : EV_DELETE, 0, 0, e);
    if ((e->want ^ e->have) & EV_W) EV_SET(&ch[n++], e->fd, EVFILT_WRITE, e->want & EV_W ? EV_ADD : EV_DELETE, 0, 0, e);
    if (n && kevent(S.evfd, ch, n, NULL, 0, NULL)) return -1;
    e->added = true;
#endif
    e->have = e->want;
    return 0;
}

static void ev_want(struct ev *e, unsigned want) {
    if (e->fd < 0) return;
    e->want = (unsigned char)want;
    if (e->want != e->have || !e->added) ev_apply(e);
}

static void ev_del(struct ev *e) {
    if (e->fd < 0 || !e->added) return;
#if UN_EPOLL
    epoll_ctl(S.evfd, EPOLL_CTL_DEL, e->fd, NULL);
#else
    e->want = 0;
    ev_apply(e);
#endif
    e->added = false;
    e->have = 0;
}

static void ev_close(struct ev *e) {
    ev_del(e);
    if (e->fd >= 0) close(e->fd);
    e->fd = -1;
}

static void bury(struct ev *e) {
    e->dead = true;
    e->grave = S.graveyard;
    S.graveyard = e;
}

static void empty_graveyard(void) {
    while (S.graveyard) {
        struct ev *e = S.graveyard;
        S.graveyard = e->grave;
        free(e);   /* the ev is the object's first member */
    }
}

/* ---- rings ---- */

static bool ring_grow(struct ring *r, uint32_t need, uint32_t max) {
    if (r->cap - r->len >= need) return true;
    uint32_t cap = r->cap ? r->cap : RING_MIN;
    while (cap - r->len < need && cap < max) cap *= 2;
    if (cap > max) cap = max;
    if (cap == r->cap) return r->cap - r->len >= need;
    uint8_t *p = malloc(cap);
    if (!p) return false;
    uint32_t first = r->len < r->cap - r->head ? r->len : r->cap - r->head;
    if (r->len) {
        memcpy(p, r->p + r->head, first);
        memcpy(p + first, r->p, r->len - first);
    }
    free(r->p);
    r->p = p;
    r->cap = cap;
    r->head = 0;
    return r->cap - r->len >= need;
}

/* Up to two pieces of [off, off+n) of the ring's data. */
static int ring_peek(const struct ring *r, uint32_t off, uint32_t n, struct iovec v[2]) {
    if (!n) return 0;
    uint32_t start = (r->head + off) % r->cap;
    uint32_t first = n < r->cap - start ? n : r->cap - start;
    v[0].iov_base = r->p + start;
    v[0].iov_len = first;
    if (first == n) return 1;
    v[1].iov_base = r->p;
    v[1].iov_len = n - first;
    return 2;
}

/* The free space after the data, in up to two pieces. */
static int ring_space(const struct ring *r, struct iovec v[2]) {
    uint32_t free_ = r->cap - r->len;
    if (!free_) return 0;
    uint32_t tail = (r->head + r->len) % r->cap;
    uint32_t first = free_ < r->cap - tail ? free_ : r->cap - tail;
    v[0].iov_base = r->p + tail;
    v[0].iov_len = first;
    if (first == free_) return 1;
    v[1].iov_base = r->p;
    v[1].iov_len = free_ - first;
    return 2;
}

static void ring_put(struct ring *r, const uint8_t *data, uint32_t n) {   /* the space must be there */
    uint32_t tail = (r->head + r->len) % r->cap;
    uint32_t first = n < r->cap - tail ? n : r->cap - tail;
    memcpy(r->p + tail, data, first);
    memcpy(r->p, data + first, n - first);
    r->len += n;
}

static void ring_consume(struct ring *r, uint32_t n) {
    if (n > r->len) n = r->len;
    r->len -= n;
    r->head = r->len ? (r->head + n) % r->cap : 0;
}

static void ring_free(struct ring *r) {
    free(r->p);
    memset(r, 0, sizeof *r);
}

/* ---- guest output ---- */

static size_t out_free(void) { return S.out.cap - (S.out.end - S.out.start); }
static size_t out_queued(void) { return S.out.end - S.out.start; }

/* Room for one record of `payload` bytes at the end of the output buffer, or NULL; out_commit makes it part of the stream. */
static uint8_t *out_record(uint16_t type, size_t payload) {
    size_t need = sizeof(struct un_record) + payload;
    if (S.out.cap - S.out.end < need) {
        if (S.out.start) {
            memmove(S.out.p, S.out.p + S.out.start, S.out.end - S.out.start);
            S.out.end -= S.out.start;
            S.out.start = 0;
        }
        if (S.out.cap - S.out.end < need) return NULL;
    }
    struct un_record h = {.type = type, .flags = 0, .length = (uint32_t)payload};
    memcpy(S.out.p + S.out.end, &h, sizeof h);
    return S.out.p + S.out.end + sizeof h;
}

static void out_commit(size_t payload) {
    S.out.end += sizeof(struct un_record) + payload;
    S.out_total += sizeof(struct un_record) + payload;
}

static void flush_guest(void) {
    while (S.out.end > S.out.start) {
        ssize_t n = S.guest_not_socket ? write(S.guest_ev.fd, S.out.p + S.out.start, S.out.end - S.out.start)
                                       : send(S.guest_ev.fd, S.out.p + S.out.start, S.out.end - S.out.start, MSG_NOSIGNAL);
        if (n > 0) {
            S.out.start += (size_t)n;
            S.out_flushed += (uint64_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)) break;
        logf_("guest stream write: %s", n < 0 ? strerror(errno) : "closed");
        S.error = true;
        return;
    }
    if (S.out.start == S.out.end) S.out.start = S.out.end = 0;
}

/* An IPv4 header at p for a packet of total bytes from src to dst. */
static void ip_header(uint8_t *p, uint32_t src, uint32_t dst, uint8_t proto, size_t total) {
    p[0] = 0x45;
    p[1] = 0;
    wr16(p + 2, (uint16_t)total);
    wr16(p + 4, S.ip_id++);
    wr16(p + 6, 0x4000);   /* DF */
    p[8] = 64;
    p[9] = proto;
    p[10] = p[11] = 0;
    memcpy(p + 12, &src, 4);
    memcpy(p + 16, &dst, 4);
    uint16_t c = csum_fold(csum_add(0, p, 20));
    memcpy(p + 10, &c, 2);
}

static uint64_t pseudo_sum(uint32_t src, uint32_t dst, uint8_t proto, size_t len) {
    uint8_t ph[12];
    memcpy(ph, &src, 4);
    memcpy(ph + 4, &dst, 4);
    ph[8] = 0;
    ph[9] = proto;
    wr16(ph + 10, (uint16_t)len);
    return csum_add(0, ph, sizeof ph);
}

static void packet_out(size_t total) {
    out_commit(total);
    S.st.pkts_out++;
    S.st.bytes_out += total;
}

/* ---- TCP ---- */

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10

static unsigned hash_tcp(uint32_t raddr, uint16_t rport, uint16_t gport) {
    uint32_t h = raddr * 2654435761u ^ (uint32_t)rport * 40503u ^ (uint32_t)gport * 2246822519u;
    return (h ^ h >> 16) % HASH_SIZE;
}

static struct tcp_flow *tcp_find(uint32_t raddr, uint16_t rport, uint16_t gport) {
    for (struct tcp_flow *f = S.tcp[hash_tcp(raddr, rport, gport)]; f; f = f->hnext)
        if (f->raddr == raddr && f->rport == rport && f->gport == gport) return f;
    return NULL;
}

static uint32_t up_window(const struct tcp_flow *f) {
    return UP_CAP - f->up.len;
}

/* The SACK blocks for the out-of-order queue: the one with the latest segment first (RFC 2018), then the others in order. */
static int sack_blocks(const struct tcp_flow *f, uint32_t out[][2], int max) {
    uint32_t r[16][2];
    int k = 0;
    for (const struct seg *g = f->ooo; g && k < 16; g = g->next) {
        if (!g->len) continue;
        uint32_t l = g->seq, e = g->seq + g->len;
        if (k && seq_leq(l, r[k - 1][1])) {
            if (seq_gt(e, r[k - 1][1])) r[k - 1][1] = e;
        } else {
            r[k][0] = l;
            r[k][1] = e;
            k++;
        }
    }
    int first = 0;
    for (int i = 0; i < k; i++)
        if (seq_leq(r[i][0], f->ooo_last) && seq_lt(f->ooo_last, r[i][1])) first = i;
    int n = 0;
    if (k && max) {
        out[n][0] = r[first][0];
        out[n++][1] = r[first][1];
    }
    for (int i = 0; i < k && n < max; i++) {
        if (i == first) continue;
        out[n][0] = r[i][0];
        out[n++][1] = r[i][1];
    }
    return n;
}

/* Option bytes a data segment to the guest must leave room for. */
static uint32_t opt_room(const struct tcp_flow *f) { return f->sack_ok && f->ooo ? SACK_ROOM : 0; }

/* A segment to the guest from the flow's remote end: flags, sequence seq, the ring's bytes [off, off+n) as payload. False when
 * the output buffer has no room (nothing is sent). */
static bool tcp_emit(struct tcp_flow *f, uint8_t flags, uint32_t seq, uint32_t off, uint32_t n) {
    bool syn = flags & TH_SYN;
    uint8_t opt[40];
    size_t optlen = 0;
    uint32_t blocks[4][2];
    int nb = 0;
    if (syn) {
        opt[optlen++] = 2;   /* MSS */
        opt[optlen++] = 4;
        wr16(opt + optlen, (uint16_t)(S.mtu - 40));
        optlen += 2;
        if (f->sack_ok) {
            opt[optlen++] = 1;   /* NOP NOP SACK-permitted */
            opt[optlen++] = 1;
            opt[optlen++] = 4;
            opt[optlen++] = 2;
        }
        if (f->rcv_scale != 0xff) {
            opt[optlen++] = 1;   /* NOP, window scale */
            opt[optlen++] = 3;
            opt[optlen++] = 3;
            opt[optlen++] = f->rcv_scale;
        }
    } else if ((flags & TH_ACK) && f->sack_ok && f->ooo) {
        int room = (int)((S.mtu - 40 - n - 4) / 8);
        nb = sack_blocks(f, blocks, room < 4 ? room : 4);
        if (nb) {
            opt[optlen++] = 1;
            opt[optlen++] = 1;
            opt[optlen++] = 5;
            opt[optlen++] = (uint8_t)(2 + 8 * nb);
            for (int i = 0; i < nb; i++) {
                wr32(opt + optlen, blocks[i][0]);
                wr32(opt + optlen + 4, blocks[i][1]);
                optlen += 8;
            }
        }
    }
    size_t hl = 20 + optlen, total = 20 + hl + n;
    uint8_t *p = out_record(UN_PACKET, total);
    if (!p) return false;
    uint8_t *t = p + 20;
    memcpy(t, &f->rport, 2);
    memcpy(t + 2, &f->gport, 2);
    wr32(t + 4, seq);
    wr32(t + 8, flags & TH_ACK ? f->rcv_nxt : 0);
    t[12] = (uint8_t)(hl / 4) << 4;
    t[13] = flags;
    uint32_t wnd = up_window(f);
    uint32_t field = syn ? min32(wnd, 65535) : min32(wnd >> (f->rcv_scale == 0xff ? 0 : f->rcv_scale), 65535);
    wr16(t + 14, (uint16_t)field);
    f->adv_wnd = syn ? field : field << (f->rcv_scale == 0xff ? 0 : f->rcv_scale);
    t[16] = t[17] = 0;
    t[18] = t[19] = 0;
    memcpy(t + 20, opt, optlen);
    if (n) {
        struct iovec v[2];
        int k = ring_peek(&f->down, off, n, v);
        memcpy(t + hl, v[0].iov_base, v[0].iov_len);
        if (k == 2) memcpy(t + hl + v[0].iov_len, v[1].iov_base, v[1].iov_len);
    }
    ip_header(p, f->raddr, S.guest, IPPROTO_TCP, total);
    uint16_t c = csum_fold(csum_add(pseudo_sum(f->raddr, S.guest, IPPROTO_TCP, hl + n), t, hl + n));
    memcpy(t + 16, &c, 2);
    packet_out(total);
    f->sent_mark = S.out_total;
    if (n && seq_lt(seq, f->snd_max)) {   /* sent before */
        S.st.rexmit_bytes += n;
        f->bytes_rexmit += n;
    }
    if (flags & TH_ACK) f->need_ack = false;
    if (S.cfg->debug) {
        char fl[8], sack[64] = "";
        for (int i = 0, at = 0; i < nb && at < (int)sizeof sack; i++)
            at += snprintf(sack + at, sizeof sack - (size_t)at, " sack %u-%u", blocks[i][0] - f->irs, blocks[i][1] - f->irs);
        logf_("tcp %u< %s seq %u ack %u len %u wnd %u%s", ntohs(f->gport), flag_str(flags, fl), seq - f->iss, f->rcv_nxt - f->irs, n,
              f->adv_wnd, sack);
    }
    return true;
}

/* A RST for a segment that has no flow (or a refused one); why (NULL: logged already) goes to the log while the budget lasts. */
static void tcp_reset_reply(uint32_t raddr, uint16_t rport, uint16_t gport, uint32_t seq, uint32_t ack, bool with_ack, const char *why) {
    if (why && flow_log()) {
        char a[16];
        logf_("tcp %s:%u (guest port %u): RST to the guest: %s", ip_str(raddr, a), ntohs(rport), ntohs(gport), why);
    }
    uint8_t *p = out_record(UN_PACKET, 40);
    if (!p) {
        S.st.drop_nospace++;
        return;
    }
    uint8_t *t = p + 20;
    memset(t, 0, 20);
    memcpy(t, &rport, 2);
    memcpy(t + 2, &gport, 2);
    wr32(t + 4, seq);
    wr32(t + 8, with_ack ? ack : 0);
    t[12] = 5 << 4;
    t[13] = TH_RST | (with_ack ? TH_ACK : 0);
    ip_header(p, raddr, S.guest, IPPROTO_TCP, 40);
    uint16_t c = csum_fold(csum_add(pseudo_sum(raddr, S.guest, IPPROTO_TCP, 20), t, 20));
    memcpy(t + 16, &c, 2);
    packet_out(40);
    S.st.tcp_reset_out++;
}

/* The flow's output (data, FIN, an owed ACK) runs from run_pending, after the current batch of guest records, so that one ACK
 * answers several segments; flows also wait there, in turn (first in, first out), while the guest stream has no room for their
 * data or they have used their quantum. */
static void pending_add(struct tcp_flow *f) {
    if (f->pending || f->ev.dead) return;
    f->pending = true;
    f->pnext = NULL;
    if (S.pending_tail) S.pending_tail->pnext = f;
    else S.pending = f;
    S.pending_tail = f;
}

static uint32_t rtt_of(const struct tcp_flow *f) { return f->srtt8 >> 3; }

static void tcp_free(struct tcp_flow *f, bool rst_remote) {
    struct tcp_flow **pp = &S.tcp[hash_tcp(f->raddr, f->rport, f->gport)];
    while (*pp && *pp != f) pp = &(*pp)->hnext;
    if (*pp) *pp = f->hnext;
    if (f->pending) {
        struct tcp_flow *prev = NULL;
        for (pp = &S.pending; *pp; prev = *pp, pp = &(*pp)->pnext)
            if (*pp == f) {
                *pp = f->pnext;
                if (S.pending_tail == f) S.pending_tail = prev;
                break;
            }
    }
    if ((f->n_rto || f->n_fast || f->bytes_down >= (1u << 20) || f->bytes_up >= (1u << 20)) && flow_log()) {
        char a[16];
        logf_("tcp %s:%u (guest port %u) closed after %.1f s: %.2f MB down, %.2f MB up, %.2f MB sent again (%u timeouts, %u fast), "
              "rtt %u ms (%u to %u)", ip_str(f->raddr, a), ntohs(f->rport), ntohs(f->gport), (S.now - f->started) / 1000.0,
              f->bytes_down / 1e6, f->bytes_up / 1e6, f->bytes_rexmit / 1e6, f->n_rto, f->n_fast, rtt_of(f), f->rtt_min, f->rtt_max);
    }
    if (rst_remote && f->ev.fd >= 0) {
        struct linger l = {1, 0};
        setsockopt(f->ev.fd, SOL_SOCKET, SO_LINGER, &l, sizeof l);
    }
    ev_close(&f->ev);
    ring_free(&f->up);
    ring_free(&f->down);
    while (f->ooo) {
        struct seg *g = f->ooo;
        f->ooo = g->next;
        free(g);
    }
    bury(&f->ev);
    S.tcp_count--;
}

/* The flow ends with a RST to the guest (the remote end failed or reset). */
static void tcp_abort(struct tcp_flow *f, const char *why) {
    if (f->state == TS_CONNECTING) tcp_reset_reply(f->raddr, f->rport, f->gport, 0, f->rcv_nxt, true, why);
    else tcp_reset_reply(f->raddr, f->rport, f->gport, f->snd_nxt, f->rcv_nxt, true, why);
    tcp_free(f, true);
}

static void tcp_update_events(struct tcp_flow *f) {
    if (f->state == TS_CONNECTING) return;
    unsigned want = 0;
    if (!f->remote_eof && f->down.len < DOWN_CAP) want |= EV_R;
    if (f->up.len) want |= EV_W;
    ev_want(&f->ev, want);
}

static bool tcp_done(struct tcp_flow *f) {
    return f->state == TS_ESTABLISHED && f->guest_fin && f->shut_wr && f->remote_eof && f->fin_acked;
}

/* Sends what the guest's window and the congestion window allow, a FIN after the last byte once the remote end closed, and an ACK
 * if one is owed. Data stops at TCP_QUANTUM per call and while OUT_DATA_LIMIT is queued to the guest; the flow then waits its turn
 * in the pending list (an owed ACK still goes). */
static void tcp_output(struct tcp_flow *f) {
    if (f->state != TS_ESTABLISHED) {
        if (f->need_ack && f->state == TS_SYN_RCVD && !tcp_emit(f, TH_SYN | TH_ACK, f->iss, 0, 0)) pending_add(f);
        return;
    }
    bool blocked = false;
    uint32_t sent = 0;
    for (;;) {
        uint32_t data_end = f->fin_valid ? f->fin_seq : f->snd_una + f->down.len;
        uint32_t off = f->snd_nxt - f->snd_una;
        uint32_t avail = seq_lt(f->snd_nxt, data_end) ? data_end - f->snd_nxt : 0;
        uint32_t inflight = f->snd_nxt - f->snd_una;
        uint32_t limit = min32(f->snd_wnd, f->cwnd);
        uint32_t wnd = limit > inflight ? limit - inflight : 0;
        if (avail && wnd) {
            if (sent >= TCP_QUANTUM || out_queued() >= OUT_DATA_LIMIT) {
                blocked = true;
                break;
            }
            uint32_t n = min32(min32(avail, wnd), f->mss - opt_room(f));
            bool fresh = f->snd_nxt == f->snd_max;
            if (!tcp_emit(f, TH_ACK | (n == avail ? TH_PSH : 0), f->snd_nxt, off, n)) {
                blocked = true;
                break;
            }
            if (fresh && !f->rtt_at) {
                f->rtt_at = S.now;
                f->rtt_seq = f->snd_nxt;
            }
            f->snd_nxt += n;
            sent += n;
            if (seq_gt(f->snd_nxt, f->snd_max)) f->snd_max = f->snd_nxt;
            if (!f->rto_at) f->rto_at = S.now + f->rto_ms;
            continue;
        }
        if (avail && !f->snd_wnd) {
            if (!f->persist_at && f->snd_nxt == f->snd_una) {
                /* A probe is one byte: start at a round trip or two, not at the RTO's floor (an opening window's ACK is seldom
                 * lost here, but a stall of RTO_MIN_MS each time would add up). */
                f->persist_ms = f->srtt8 ? max32(TIMER_GRAIN_MS, rtt_of(f) + max32(TIMER_GRAIN_MS, f->rttvar4)) : RTO_MIN_MS;
                f->persist_at = S.now + f->persist_ms;
            }
        } else if (f->remote_eof && !avail && !f->fin_acked) {
            if (!f->fin_valid) {
                f->fin_valid = true;
                f->fin_seq = f->snd_una + f->down.len;
            }
            if (f->snd_nxt == f->fin_seq) {
                if (!tcp_emit(f, TH_FIN | TH_ACK, f->fin_seq, 0, 0)) {
                    blocked = true;
                    break;
                }
                f->snd_nxt = f->fin_seq + 1;
                if (seq_gt(f->snd_nxt, f->snd_max)) f->snd_max = f->snd_nxt;
                if (!f->rto_at) f->rto_at = S.now + f->rto_ms;
            }
        }
        break;
    }
    if (f->need_ack && !tcp_emit(f, TH_ACK, f->snd_nxt, 0, 0)) blocked = true;
    if (blocked) pending_add(f);
}

/* Bytes from the guest to the remote socket: directly while nothing is queued, the rest into the ring. Returns false when the
 * remote socket failed (the flow is then gone). */
static bool tcp_to_remote(struct tcp_flow *f, const uint8_t *data, uint32_t n) {
    uint32_t sent = 0;
    if (!f->up.len && f->state == TS_ESTABLISHED) {
        while (sent < n) {
            ssize_t k = send(f->ev.fd, data + sent, n - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (k > 0) {
                sent += (uint32_t)k;
                continue;
            }
            if (k < 0 && errno == EINTR) continue;
            if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            tcp_abort(f, k < 0 ? strerror(errno) : "send: nothing sent");
            return false;
        }
    }
    if (sent < n) {
        if (!ring_grow(&f->up, n - sent, UP_CAP)) {   /* cannot happen: the window kept n within UP_CAP */
            tcp_abort(f, "no memory for the data");
            return false;
        }
        ring_put(&f->up, data + sent, n - sent);
    }
    f->bytes_up += n;
    S.st.sock_out += n;
    return true;
}

static void tcp_shutdown_if_drained(struct tcp_flow *f) {
    if (f->guest_fin && !f->up.len && !f->shut_wr && f->state == TS_ESTABLISHED) {
        shutdown(f->ev.fd, SHUT_WR);
        f->shut_wr = true;
    }
}

static int parse_tcp_options(const uint8_t *o, size_t n, uint16_t *mss, uint8_t *wscale, bool *sack_ok) {
    *mss = 536;
    *wscale = 0xff;
    *sack_ok = false;
    size_t i = 0;
    while (i < n) {
        uint8_t kind = o[i];
        if (kind == 0) break;
        if (kind == 1) {
            i++;
            continue;
        }
        if (i + 1 >= n || o[i + 1] < 2 || i + o[i + 1] > n) return -1;
        uint8_t len = o[i + 1];
        if (kind == 2 && len == 4) *mss = rd16(o + i + 2);
        if (kind == 3 && len == 3) *wscale = o[i + 2] > 14 ? 14 : o[i + 2];
        if (kind == 4 && len == 2) *sack_ok = true;
        i += len;
    }
    return 0;
}

static uint8_t our_scale(void) {
    uint8_t s = 0;
    while ((UP_CAP >> s) > 65535) s++;
    return s;
}

static void tcp_syn(uint32_t raddr, uint16_t rport, uint16_t gport, uint32_t seq, const uint8_t *opts, size_t optlen) {
    char a[16];
    if (S.tcp_count >= MAX_TCP) {
        S.st.drop_limit++;
        tcp_reset_reply(raddr, rport, gport, 0, seq + 1, true, "too many connections");
        return;
    }
    uint32_t conn = raddr;
    uint16_t cport = rport;
    if (raddr == S.gateway) {
        uint16_t files = rport == htons(UN_FILES_PORT) ? ddfs_port() : 0;
        if (rport == htons(UN_TEST_PORT) && S.test_port) {
            conn = htonl(INADDR_LOOPBACK);
            cport = S.test_port;
        } else if (files) {
            conn = htonl(INADDR_LOOPBACK);
            cport = files;
        } else if (!S.cfg->host_loopback) {
            tcp_reset_reply(raddr, rport, gport, 0, seq + 1, true, rport == htons(UN_FILES_PORT) ?
                            "the file server is off (no files_root)" : "nothing listens on the gateway (only ports 8080 and 2049)");
            return;
        } else {
            conn = htonl(INADDR_LOOPBACK);
        }
    } else if (raddr == S.dns) {   /* DNS over TCP is not offered: the resolver retries over UDP */
        tcp_reset_reply(raddr, rport, gport, 0, seq + 1, true, "DNS over TCP is not offered");
        return;
    }
    struct tcp_flow *f = calloc(1, sizeof *f);
    if (!f) return;
    f->ev.fd = socket(AF_INET, SOCK_STREAM, 0);
    f->ev.kind = K_TCP;
    if (f->ev.fd < 0) {
        logf_("tcp: socket: %s", strerror(errno));
        free(f);
        tcp_reset_reply(raddr, rport, gport, 0, seq + 1, true, NULL);
        return;
    }
    set_nonblock(f->ev.fd);
    no_sigpipe(f->ev.fd);
    int one = 1;
    setsockopt(f->ev.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    f->raddr = raddr;
    f->conn_addr = conn;
    f->rport = rport;
    f->gport = gport;
    f->irs = seq;
    f->rcv_nxt = seq + 1;
    uint8_t guest_scale;
    uint16_t guest_mss;
    parse_tcp_options(opts, optlen, &guest_mss, &guest_scale, &f->sack_ok);
    f->mss = (uint16_t)min32(guest_mss ? guest_mss : 536, S.mtu - 40);
    if (guest_scale != 0xff) {
        f->snd_scale = guest_scale;
        f->rcv_scale = our_scale();
    } else {
        f->snd_scale = 0;
        f->rcv_scale = 0xff;   /* no scaling either way */
    }
    f->iss = (uint32_t)random() ^ (uint32_t)(S.now * 2654435761u);
    f->snd_una = f->snd_nxt = f->snd_max = f->iss;
    f->rto_ms = RTO_INIT_MS;
    f->cwnd = f->ssthresh = CWND_MAX;
    f->started = S.now;
    f->deadline = S.now + CONNECT_TIMEOUT_MS;
    f->state = TS_CONNECTING;
    unsigned h = hash_tcp(raddr, rport, gport);
    f->hnext = S.tcp[h];
    S.tcp[h] = f;
    S.tcp_count++;
    S.st.tcp_opened++;
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = cport, .sin_addr.s_addr = conn};
#ifdef __APPLE__
    sa.sin_len = sizeof sa;
#endif
    if (connect(f->ev.fd, (struct sockaddr *)&sa, sizeof sa) == 0 || errno == EINPROGRESS) {
        ev_want(&f->ev, EV_W);
        return;
    }
    logf_("tcp: connect %s:%u: %s", ip_str(conn, a), ntohs(rport), strerror(errno));
    S.st.tcp_refused++;
    tcp_abort(f, NULL);
}

static void tcp_connected(struct tcp_flow *f) {
    int err = 0;
    socklen_t len = sizeof err;
    if (getsockopt(f->ev.fd, SOL_SOCKET, SO_ERROR, &err, &len) || err) {
        S.st.tcp_refused++;
        char why[96];
        snprintf(why, sizeof why, "connect: %s", strerror(err ? err : errno));
        tcp_abort(f, why);
        return;
    }
    f->state = TS_SYN_RCVD;
    f->deadline = 0;
    if (tcp_emit(f, TH_SYN | TH_ACK, f->iss, 0, 0)) {
        f->snd_nxt = f->snd_max = f->iss + 1;
        f->rtt_at = S.now;   /* the handshake's round trip is the first sample */
        f->rtt_seq = f->iss;
    } else {
        f->snd_nxt = f->snd_max = f->iss + 1;
        f->need_ack = true;
        pending_add(f);
    }
    f->rto_at = S.now + f->rto_ms;
    ev_want(&f->ev, EV_R);   /* a server that speaks first (SSH, SMTP) fills the ring until the handshake completes */
}

static void tcp_remote_readable(struct tcp_flow *f) {
    for (;;) {
        if (f->down.len >= DOWN_CAP || f->remote_eof) break;
        if (!ring_grow(&f->down, min32(64u << 10, DOWN_CAP - f->down.len), DOWN_CAP) && f->down.len == f->down.cap) break;
        struct iovec v[2];
        int k = ring_space(&f->down, v);
        if (!k) break;
        ssize_t n = readv(f->ev.fd, v, k);
        if (n > 0) {
            f->down.len += (uint32_t)n;
            f->bytes_down += (uint64_t)n;
            S.st.sock_in += (uint64_t)n;
            continue;
        }
        if (n == 0) {
            f->remote_eof = true;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        char why[96];
        snprintf(why, sizeof why, "the remote end: %s", strerror(errno));
        tcp_abort(f, why);
        return;
    }
    tcp_output(f);
    tcp_update_events(f);
    if (tcp_done(f)) tcp_free(f, false);
}

static void tcp_remote_writable(struct tcp_flow *f) {
    uint32_t before = up_window(f);
    while (f->up.len) {
        struct iovec v[2];
        int k = ring_peek(&f->up, 0, f->up.len, v);
        struct msghdr m = {.msg_iov = v, .msg_iovlen = k};
        ssize_t n = sendmsg(f->ev.fd, &m, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            ring_consume(&f->up, (uint32_t)n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        char why[96];
        snprintf(why, sizeof why, "the remote end: %s", n < 0 ? strerror(errno) : "send: nothing sent");
        tcp_abort(f, why);
        return;
    }
    tcp_shutdown_if_drained(f);
    /* A window update once the guest may send at least a segment more than it was last told. */
    uint32_t now_wnd = up_window(f);
    if (now_wnd > before && now_wnd >= f->adv_wnd + f->mss) f->need_ack = true;
    tcp_output(f);
    tcp_update_events(f);
    if (tcp_done(f)) tcp_free(f, false);
}

/* In-order bytes (and a FIN) from the guest, as far as the window goes. False when the flow is gone. */
static bool tcp_accept(struct tcp_flow *f, const uint8_t *data, uint32_t n, bool fin) {
    uint32_t take = min32(n, up_window(f));
    if (take && !tcp_to_remote(f, data, take)) return false;
    f->rcv_nxt += take;
    if (fin && take == n) {
        f->rcv_nxt++;
        f->guest_fin = true;
        tcp_shutdown_if_drained(f);
    }
    return true;
}

static void tcp_queue_ooo(struct tcp_flow *f, uint32_t seq, const uint8_t *data, uint32_t n, bool fin) {
    uint32_t right = f->rcv_nxt + up_window(f);
    if (!seq_lt(seq, right)) return;
    if (seq_gt(seq + n, right)) {
        n = right - seq;
        fin = false;
    }
    if (f->ooo_count >= MAX_OOO || f->ooo_bytes + n > UP_CAP) return;
    struct seg **pp = &f->ooo;
    while (*pp && seq_lt((*pp)->seq, seq)) pp = &(*pp)->next;
    f->ooo_last = seq;
    if (*pp && (*pp)->seq == seq && (*pp)->len >= n && ((*pp)->fin || !fin)) return;   /* a copy of one that is there */
    struct seg *g = malloc(sizeof *g + n);
    if (!g) return;
    g->seq = seq;
    g->len = n;
    g->fin = fin;
    memcpy(g->data, data, n);
    g->next = *pp;
    *pp = g;
    f->ooo_bytes += n;
    f->ooo_count++;
    S.st.tcp_ooo++;
}

/* Delivers the queued segments the new rcv_nxt reaches. False when the flow is gone. */
static bool tcp_drain_ooo(struct tcp_flow *f) {
    while (f->ooo && !f->guest_fin && seq_leq(f->ooo->seq, f->rcv_nxt)) {
        struct seg *g = f->ooo;
        f->ooo = g->next;
        f->ooo_bytes -= g->len;
        f->ooo_count--;
        uint32_t end = g->seq + g->len;
        bool ok = true;
        if (seq_gt(end, f->rcv_nxt) || (g->fin && end == f->rcv_nxt)) {
            uint32_t skip = f->rcv_nxt - g->seq;
            ok = tcp_accept(f, g->data + skip, g->len - skip, g->fin);
        }
        free(g);
        if (!ok) return false;
    }
    if (f->guest_fin) {
        while (f->ooo) {
            struct seg *g = f->ooo;
            f->ooo = g->next;
            free(g);
        }
        f->ooo_bytes = 0;
        f->ooo_count = 0;
    }
    return true;
}

/* The first unacknowledged segment again (a fast retransmission: the guest reported a hole with duplicate ACKs, or a partial ACK
 * during recovery showed the next one). The guest keeps out-of-order segments, so one segment usually closes the hole. */
static void tcp_retransmit_one(struct tcp_flow *f) {
    uint32_t data_end = f->fin_valid ? f->fin_seq : f->snd_una + f->down.len;
    uint32_t n = seq_lt(f->snd_una, data_end) ? min32(data_end - f->snd_una, f->mss - opt_room(f)) : 0;
    bool ok = false;
    if (n) ok = tcp_emit(f, TH_ACK, f->snd_una, 0, n);
    else if (f->fin_valid && f->snd_una == f->fin_seq) ok = tcp_emit(f, TH_FIN | TH_ACK, f->fin_seq, 0, 0);
    if (ok) {
        S.st.tcp_fast_rexmit++;
        f->rto_at = S.now + f->rto_ms;
        f->rexmit_at = S.now;
        f->rtt_at = 0;   /* Karn: an ACK now may answer either copy */
    }
}

/* A round-trip sample (RFC 6298); the timeout follows from it. */
static void rtt_sample(struct tcp_flow *f, uint32_t r) {
    if (!r) r = 1;
    if (!f->srtt8) {
        f->srtt8 = r << 3;
        f->rttvar4 = r << 1;
        f->rtt_min = f->rtt_max = r;
    } else {
        int32_t d = (int32_t)r - (int32_t)(f->srtt8 >> 3);
        f->srtt8 = (uint32_t)((int32_t)f->srtt8 + d);   /* srtt += d / 8 */
        if (d < 0) d = -d;
        f->rttvar4 = (uint32_t)((int32_t)f->rttvar4 + d - (int32_t)(f->rttvar4 >> 2));   /* rttvar += (|d| - rttvar) / 4 */
        if (r < f->rtt_min) f->rtt_min = r;
        if (r > f->rtt_max) f->rtt_max = r;
    }
    S.st.rtt_sum += r;
    S.st.rtt_count++;
    if (r > S.st.rtt_max) S.st.rtt_max = r;
}

/* RTO = SRTT + max(G, 4 RTTVAR), within RTO_MIN_MS..RTO_MAX_MS. */
static uint32_t rto_of(const struct tcp_flow *f) {
    if (!f->srtt8) return RTO_INIT_MS;
    uint32_t rto = rtt_of(f) + max32(TIMER_GRAIN_MS, f->rttvar4);
    return rto < RTO_MIN_MS ? RTO_MIN_MS : rto > RTO_MAX_MS ? RTO_MAX_MS : rto;
}

/* In recovery, how long duplicate ACKs may go on after a retransmission before it counts as lost too: about a round trip. */
static uint32_t rexmit_again_ms(const struct tcp_flow *f) {
    uint32_t t = f->srtt8 ? rtt_of(f) + (f->rttvar4 >> 1) : RTO_MIN_MS;
    return max32(t, REXMIT_AGAIN_MIN_MS);
}

static void tcp_from_guest(const uint8_t *ip, size_t iphl, const uint8_t *t, size_t len) {
    if (len < 20) {
        S.st.drop_bad++;
        return;
    }
    size_t thl = (size_t)(t[12] >> 4) * 4;
    if (thl < 20 || thl > len) {
        S.st.drop_bad++;
        return;
    }
    uint32_t raddr;
    memcpy(&raddr, ip + 16, 4);
    uint16_t gport, rport;
    memcpy(&gport, t, 2);
    memcpy(&rport, t + 2, 2);
    uint32_t seq = rd32(t + 4), ack = rd32(t + 8);
    uint8_t flags = t[13];
    uint32_t wnd = rd16(t + 14);
    const uint8_t *data = t + thl;
    uint32_t n = (uint32_t)(len - thl);
    (void)iphl;
    struct tcp_flow *f = tcp_find(raddr, rport, gport);
    if (S.cfg->debug) {
        char fl[8];
        logf_("tcp %u> %s seq %u ack %u len %u wnd %u%s", ntohs(gport), flag_str(flags, fl), f ? seq - f->irs : seq,
              f ? ack - f->iss : ack, n, wnd, f ? "" : " (no flow)");
    }
    if (!f) {
        if (flags & TH_RST) return;
        if ((flags & (TH_SYN | TH_ACK)) == TH_SYN) {
            tcp_syn(raddr, rport, gport, seq, t + 20, thl - 20);
            return;
        }
        char why[64], fl[8];
        snprintf(why, sizeof why, "no such connection (a late segment: %s, %u bytes)", flag_str(flags, fl), n);
        if (flags & TH_ACK) tcp_reset_reply(raddr, rport, gport, ack, 0, false, why);
        else tcp_reset_reply(raddr, rport, gport, 0, seq + n + ((flags & (TH_SYN | TH_FIN)) ? 1 : 0), true, why);
        return;
    }
    if (flags & TH_RST) {
        tcp_free(f, true);
        return;
    }
    if (flags & TH_SYN) {
        /* A retransmitted SYN: still connecting, keep waiting; otherwise the SYN-ACK went missing. */
        if (f->state == TS_SYN_RCVD) {
            f->need_ack = true;
            f->rtt_at = 0;   /* Karn: the SYN-ACK goes again */
            tcp_output(f);
        } else if (f->state == TS_ESTABLISHED) {
            f->need_ack = true;
            tcp_output(f);
        }
        return;
    }
    if (f->state == TS_CONNECTING) return;
    if (!(flags & TH_ACK)) return;
    if (f->state == TS_SYN_RCVD) {
        if (ack != f->iss + 1) {
            tcp_reset_reply(raddr, rport, gport, ack, 0, false, "an ACK the handshake did not expect");
            return;
        }
        f->state = TS_ESTABLISHED;
        f->snd_una = f->snd_nxt = f->snd_max = f->iss + 1;
        if (f->rtt_at) rtt_sample(f, (uint32_t)(S.now - f->rtt_at));
        f->rtt_at = 0;
        f->rto_ms = rto_of(f);
        f->rto_at = 0;
        f->retries = 0;
        f->snd_wnd = wnd << f->snd_scale;
        if (f->rcv_scale == 0xff) f->snd_wnd = wnd;
    } else {
        uint32_t new_wnd = f->rcv_scale == 0xff ? wnd : wnd << f->snd_scale;
        bool rexmit = false;
        if (seq_gt(ack, f->snd_una) && seq_leq(ack, f->snd_max)) {
            uint32_t acked = ack - f->snd_una;
            if (f->fin_valid && seq_gt(ack, f->fin_seq)) {
                if (!f->fin_acked) acked--;
                f->fin_acked = true;
            }
            ring_consume(&f->down, acked);
            if (f->rtt_at && seq_gt(ack, f->rtt_seq)) {
                rtt_sample(f, (uint32_t)(S.now - f->rtt_at));
                f->rtt_at = 0;
            }
            f->snd_una = ack;
            if (seq_lt(f->snd_nxt, f->snd_una)) f->snd_nxt = f->snd_una;
            f->retries = 0;
            f->rto_ms = rto_of(f);
            f->rto_at = f->snd_una != f->snd_max ? S.now + f->rto_ms : 0;
            f->dupacks = 0;
            if (f->in_recovery) {
                if (seq_lt(ack, f->recover)) {
                    rexmit = true;   /* a partial ACK: the next hole */
                } else {
                    f->in_recovery = false;
                    f->cwnd = f->ssthresh;
                }
            } else if (f->cwnd < CWND_MAX) {
                /* Slow start by bytes acknowledged: after a spurious timeout the late ACK of everything restores the window at
                 * once. Above ssthresh, a segment per round trip. */
                if (f->cwnd < f->ssthresh) f->cwnd += acked;
                else f->cwnd += max32(1, (uint32_t)((uint64_t)f->mss * acked / f->cwnd));
                if (f->cwnd > CWND_MAX) f->cwnd = CWND_MAX;
            }
        } else if (ack == f->snd_una && !n && !(flags & TH_FIN) && f->snd_una != f->snd_max && new_wnd == f->snd_wnd && new_wnd) {
            /* (with a closed window, the same ACK again is the answer to a probe, not a sign of loss) */
            if (++f->dupacks == 3 && !f->in_recovery) {
                f->in_recovery = true;
                f->recover = f->snd_max;
                f->ssthresh = max32((f->snd_max - f->snd_una) / 2, 2u * f->mss);
                f->cwnd = f->ssthresh;
                f->n_fast++;
                rexmit = true;
            } else if (f->in_recovery && S.now - f->rexmit_at >= rexmit_again_ms(f)) {
                rexmit = true;
            }
        }
        f->snd_wnd = new_wnd;
        if (f->snd_wnd) {
            f->persist_at = 0;
        } else if (ack == f->snd_una && f->snd_nxt != f->snd_una) {
            /* A closed window that took nothing (the answer to a probe, or segments sent into it): the guest is there, so
             * no retransmission timeout; the persist timer keeps asking until it opens. */
            f->snd_nxt = f->snd_una;
            f->rto_at = 0;
            f->retries = 0;
            f->in_recovery = false;
        }
        if (rexmit && f->snd_wnd) tcp_retransmit_one(f);
    }
    /* payload and FIN */
    bool fin = flags & TH_FIN;
    if (n || fin) {
        if (seq_lt(seq, f->rcv_nxt)) {
            /* Some or all of it came before: the guest missed our ACK, so it gets one whatever is left. */
            uint32_t skip = f->rcv_nxt - seq;
            f->need_ack = true;
            if (skip >= n) {   /* every byte seen; a FIN is new only if it sits at rcv_nxt */
                fin = fin && skip == n;
                n = 0;
            } else {
                data += skip;
                n -= skip;
            }
            seq = f->rcv_nxt;
        }
        if (n || fin) {
            if (f->guest_fin) {
                f->need_ack = true;
            } else if (seq != f->rcv_nxt) {
                /* After a gap (a segment lost between the guest's TCP and here): kept, and a duplicate ACK (with SACK) at once
                 * for each such segment, so that the guest's fast retransmission starts. */
                tcp_queue_ooo(f, seq, data, n, fin);
                f->need_ack = true;
                tcp_output(f);
            } else {
                if (!tcp_accept(f, data, n, fin) || !tcp_drain_ooo(f)) return;
                f->need_ack = true;
            }
        }
    }
    pending_add(f);   /* output, events and the end of the flow after this batch of guest records */
}

static void tcp_timers(struct tcp_flow *f) {
    char a[16];
    if (f->state == TS_CONNECTING) {
        if (f->deadline && S.now >= f->deadline) {
            logf_("tcp: connect %s:%u timed out", ip_str(f->conn_addr, a), ntohs(f->rport));
            S.st.tcp_refused++;
            tcp_abort(f, NULL);
        }
        return;
    }
    if (f->rto_at && S.now >= f->rto_at && S.out_flushed < f->sent_mark) {
        f->rto_at = S.now + f->rto_ms;   /* the segment is still in our queue to the guest: nothing went missing yet */
    } else if (f->rto_at && S.now >= f->rto_at) {
        f->dupacks = 0;
        f->in_recovery = false;
        if (++f->retries > RTO_RETRIES) {
            logf_("tcp %s:%u (guest port %u): the guest stopped acknowledging", ip_str(f->raddr, a), ntohs(f->rport), ntohs(f->gport));
            tcp_abort(f, NULL);
            return;
        }
        S.st.tcp_rto++;
        f->n_rto++;
        uint32_t flight = f->snd_max - f->snd_una;
        if ((f->n_rto == 1 || f->retries >= 3) && flow_log())
            logf_("tcp %s:%u (guest port %u): timeout %u after %u ms, %u bytes in flight, guest window %u, rtt %u ms (var %u), "
                  "%zu KB queued to the guest", ip_str(f->raddr, a), ntohs(f->rport), ntohs(f->gport), f->retries, f->rto_ms, flight,
                  f->snd_wnd, rtt_of(f), f->rttvar4 >> 2, out_queued() >> 10);
        if (f->retries == 1) f->ssthresh = max32(flight / 2, 2u * f->mss);
        f->cwnd = f->mss;   /* go back N, but a segment at a time again (slow start) */
        f->rtt_at = 0;
        f->rto_ms = f->rto_ms * 2 > RTO_MAX_MS ? RTO_MAX_MS : f->rto_ms * 2;
        f->rto_at = S.now + f->rto_ms;
        if (f->state == TS_SYN_RCVD) {
            f->need_ack = true;
        } else {
            f->snd_nxt = f->snd_una;   /* go back N */
        }
        tcp_output(f);
    }
    if (f->persist_at && S.now >= f->persist_at && f->state == TS_ESTABLISHED) {
        uint32_t data_end = f->fin_valid ? f->fin_seq : f->snd_una + f->down.len;
        if (!f->snd_wnd && f->snd_nxt == f->snd_una && seq_lt(f->snd_nxt, data_end)) {
            /* One byte past the closed window: the guest answers with an ACK that carries its window. */
            if (tcp_emit(f, TH_ACK, f->snd_nxt, 0, 1)) {
                f->snd_nxt++;
                if (seq_gt(f->snd_nxt, f->snd_max)) f->snd_max = f->snd_nxt;
                if (!f->rto_at) f->rto_at = S.now + f->rto_ms;
                S.st.tcp_probes++;
            }
            f->persist_ms = f->persist_ms * 2 > RTO_MAX_MS ? RTO_MAX_MS : f->persist_ms * 2;
            f->persist_at = S.now + f->persist_ms;
        } else {
            f->persist_at = 0;
        }
    }
}

/* ---- UDP ---- */

static void udp_emit(uint32_t src, uint16_t sport, uint16_t dport, const uint8_t *data, size_t n) {
    size_t total = 28 + n;
    if (total > S.mtu) {
        S.st.udp_too_big++;
        return;
    }
    uint8_t *p = out_record(UN_PACKET, total);
    if (!p) {
        S.st.drop_nospace++;
        return;
    }
    uint8_t *u = p + 20;
    memcpy(u, &sport, 2);
    memcpy(u + 2, &dport, 2);
    wr16(u + 4, (uint16_t)(8 + n));
    u[6] = u[7] = 0;
    memcpy(u + 8, data, n);
    ip_header(p, src, S.guest, IPPROTO_UDP, total);
    uint16_t c = csum_fold(csum_add(pseudo_sum(src, S.guest, IPPROTO_UDP, 8 + n), u, 8 + n));
    if (!c) c = 0xffff;
    memcpy(u + 6, &c, 2);
    packet_out(total);
}

/* ICMP destination unreachable (type 3) about the guest's packet ip (its header and 8 bytes), from the gateway. */
static void icmp_unreachable(const uint8_t *ip, size_t iplen, uint8_t code, uint16_t mtu) {
    size_t quote = (size_t)(ip[0] & 15) * 4 + 8;
    if (quote > iplen) quote = iplen;
    size_t total = 20 + 8 + quote;
    uint8_t *p = out_record(UN_PACKET, total);
    if (!p) return;
    uint8_t *c = p + 20;
    c[0] = 3;
    c[1] = code;
    c[2] = c[3] = 0;
    wr16(c + 4, 0);
    wr16(c + 6, mtu);
    memcpy(c + 8, ip, quote);
    uint16_t s = csum_fold(csum_add(0, c, 8 + quote));
    memcpy(c + 2, &s, 2);
    ip_header(p, S.gateway, S.guest, IPPROTO_ICMP, total);
    packet_out(total);
}

static unsigned hash16(uint16_t v) { return ((uint32_t)v * 40503u >> 4) % HASH_SIZE; }

static void udp_free(struct udp_flow *u) {
    struct udp_flow **pp = &S.udp[hash16(u->gport)];
    while (*pp && *pp != u) pp = &(*pp)->hnext;
    if (*pp) *pp = u->hnext;
    ev_close(&u->ev);
    bury(&u->ev);
    S.udp_count--;
}

/* Like a router: a datagram the guest sent with DF that is larger than the path fails at sendto (EMSGSIZE) and becomes an ICMP
 * "fragmentation needed" to the guest; one without DF may be fragmented on the way out. */
static void udp_set_df(struct udp_flow *u, bool df) {
#if defined(IP_MTU_DISCOVER) && defined(IP_PMTUDISC_DO)
    int v = df ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT;
    setsockopt(u->ev.fd, IPPROTO_IP, IP_MTU_DISCOVER, &v, sizeof v);
#elif defined(IP_DONTFRAG)
    int v = df;
    setsockopt(u->ev.fd, IPPROTO_IP, IP_DONTFRAG, &v, sizeof v);
#endif
    u->df = df;
}

/* The path MTU toward dst as this host knows it (a connected socket's IP_MTU), or 1280 when it cannot tell. */
static int path_mtu(const struct sockaddr_in *dst) {
    int mtu = 0;
#ifdef IP_MTU
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    socklen_t ml = sizeof mtu;
    if (fd < 0 || connect(fd, (const struct sockaddr *)dst, sizeof *dst) || getsockopt(fd, IPPROTO_IP, IP_MTU, &mtu, &ml)) mtu = 0;
    if (fd >= 0) close(fd);
#else
    (void)dst;
#endif
    return mtu >= 576 && mtu <= 65535 ? mtu : 1280;
}

static struct udp_flow *udp_get(uint16_t gport) {
    for (struct udp_flow *u = S.udp[hash16(gport)]; u; u = u->hnext)
        if (u->gport == gport) return u;
    if (S.udp_count >= MAX_UDP) {   /* the least recently used one goes */
        struct udp_flow *old = NULL;
        for (unsigned i = 0; i < HASH_SIZE; i++)
            for (struct udp_flow *u = S.udp[i]; u; u = u->hnext)
                if (!old || u->last < old->last) old = u;
        if (old) udp_free(old);
    }
    struct udp_flow *u = calloc(1, sizeof *u);
    if (!u) return NULL;
    u->ev.fd = socket(AF_INET, SOCK_DGRAM, 0);
    u->ev.kind = K_UDP;
    if (u->ev.fd < 0) {
        logf_("udp: socket: %s", strerror(errno));
        free(u);
        return NULL;
    }
    set_nonblock(u->ev.fd);
    int size = 1 << 20;
    setsockopt(u->ev.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    u->gport = gport;
    u->only_dns = true;
    udp_set_df(u, true);
    unsigned h = hash16(gport);
    u->hnext = S.udp[h];
    S.udp[h] = u;
    S.udp_count++;
    ev_want(&u->ev, EV_R);
    return u;
}

static void udp_readable(struct udp_flow *u) {
    uint8_t buf[65536];
    for (int i = 0; i < 256; i++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(u->ev.fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;   /* EAGAIN, or an ICMP error reported on the socket */
        }
        uint32_t src = from.sin_addr.s_addr;
        if (src == htonl(INADDR_LOOPBACK)) src = S.gateway;
        S.st.udp_recv++;
        S.st.sock_in += (uint64_t)n;
        udp_emit(src, from.sin_port, u->gport, buf, (size_t)n);
        u->last = S.now;
    }
}

static void dns_query(uint16_t gport, const uint8_t *q, size_t n);

static void udp_from_guest(const uint8_t *ip, size_t iplen, const uint8_t *u, size_t len) {
    if (len < 8 || rd16(u + 4) < 8 || rd16(u + 4) > len) {
        S.st.drop_bad++;
        return;
    }
    size_t n = rd16(u + 4) - 8;
    uint32_t dst;
    memcpy(&dst, ip + 16, 4);
    uint16_t gport, dport;
    memcpy(&gport, u, 2);
    memcpy(&dport, u + 2, 2);
    if (dst == S.dns) {
        if (dport == htons(53)) dns_query(gport, u + 8, n);
        else icmp_unreachable(ip, iplen, 3, 0);   /* port unreachable */
        return;
    }
    uint32_t to = dst;
    if (dst == S.gateway) {
        if (!S.cfg->host_loopback) {
            icmp_unreachable(ip, iplen, 3, 0);
            return;
        }
        to = htonl(INADDR_LOOPBACK);
    }
    struct udp_flow *f = udp_get(gport);
    if (!f) return;
    f->last = S.now;
    if (dport != htons(53)) f->only_dns = false;
    bool df = (rd16(ip + 6) & 0x4000) != 0;
    if (df != f->df) udp_set_df(f, df);
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = dport, .sin_addr.s_addr = to};
#ifdef __APPLE__
    sa.sin_len = sizeof sa;
#endif
    if (sendto(f->ev.fd, u + 8, n, 0, (struct sockaddr *)&sa, sizeof sa) < 0) {
        if (errno == EMSGSIZE) {
            icmp_unreachable(ip, iplen, 4, (uint16_t)path_mtu(&sa));   /* fragmentation needed */
            S.st.udp_too_big++;
        }
        return;
    }
    S.st.udp_sent++;
    S.st.sock_out += n;
}

/* ---- DNS ---- */

static int dns_send_udp(uint32_t server, const uint8_t *q, size_t n) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    set_nonblock(fd);
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = server};
#ifdef __APPLE__
    sa.sin_len = sizeof sa;
#endif
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) || send(fd, q, n, 0) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void dns_unlink(struct dns_query *d) {
    for (struct dns_query **pp = &S.dns_list; *pp; pp = &(*pp)->next)
        if (*pp == d) {
            *pp = d->next;
            break;
        }
    S.dns_count--;
}

/* A SERVFAIL for query q (the guest's resolver then tries again or reports the failure at once). */
static void dns_servfail(uint16_t gport, const uint8_t *q, size_t n) {
    if (n < 12 || n > 512) return;
    uint8_t a[512];
    memcpy(a, q, n);
    a[2] = (uint8_t)(0x80 | (q[2] & 0x79));   /* QR, the opcode and RD of the query */
    a[3] = 0x82;                              /* RA, SERVFAIL */
    memset(a + 6, 0, 6);                      /* no answers, authority or additional records (the question stays) */
    /* Cut after the question section. */
    size_t at = 12;
    unsigned qd = rd16(q + 4);
    for (unsigned i = 0; i < qd && at < n; i++) {
        while (at < n && q[at] && (q[at] & 0xc0) != 0xc0) at += (size_t)q[at] + 1;
        at += at < n && (q[at] & 0xc0) == 0xc0 ? 2 : 1;
        at += 4;
    }
    if (at > n) return;
    udp_emit(S.dns, htons(53), gport, a, at);
}

static void dns_query(uint16_t gport, const uint8_t *q, size_t n) {
    if (n < 12) {
        S.st.drop_bad++;
        return;
    }
    S.st.dns_queries++;
    if (S.dns_count >= MAX_DNS) {
        S.st.drop_limit++;
        return;
    }
    int fd = S.cfg->dns_send ? S.cfg->dns_send(S.cfg->ctx, q, n)
           : S.cfg->dns_upstream ? dns_send_udp(S.cfg->dns_upstream, q, n) : -1;
    if (fd < 0) {
        S.st.dns_failed++;
        dns_servfail(gport, q, n);
        return;
    }
    struct dns_query *d = calloc(1, sizeof *d);
    if (!d) {
        if (S.cfg->dns_send && S.cfg->dns_cancel) S.cfg->dns_cancel(S.cfg->ctx, fd);
        else close(fd);
        return;
    }
    d->ev.fd = fd;
    d->ev.kind = K_DNS;
    d->gport = gport;
    d->id = rd16(q);
    d->deadline = S.now + DNS_TIMEOUT_MS;
    d->next = S.dns_list;
    S.dns_list = d;
    S.dns_count++;
    ev_want(&d->ev, EV_R);
}

static void dns_readable(struct dns_query *d) {
    uint8_t a[65536];
    int n;
    ev_del(&d->ev);
    if (S.cfg->dns_send) {
        n = S.cfg->dns_result(S.cfg->ctx, d->ev.fd, a, sizeof a);   /* closes the descriptor */
    } else {
        n = (int)recv(d->ev.fd, a, sizeof a, 0);
        close(d->ev.fd);
    }
    d->ev.fd = -1;
    dns_unlink(d);
    if (n >= 12) {
        wr16(a, d->id);
        if ((size_t)n + 28 > S.mtu) {   /* too large for one packet: say so (TC) with the header and question only */
            a[2] |= 0x02;
            n = 12;
            memset(a + 6, 0, 6);
            wr16(a + 4, 0);
        }
        udp_emit(S.dns, htons(53), d->gport, a, (size_t)n);
        S.st.dns_answers++;
    } else {
        S.st.dns_failed++;
    }
    bury(&d->ev);
}

static void dns_drop(struct dns_query *d) {
    ev_del(&d->ev);
    if (S.cfg->dns_send && S.cfg->dns_cancel) S.cfg->dns_cancel(S.cfg->ctx, d->ev.fd);
    else close(d->ev.fd);
    d->ev.fd = -1;
    dns_unlink(d);
    bury(&d->ev);
}

/* ---- ICMP echo ---- */

static void icmp_reply(uint32_t src, const uint8_t *icmp, size_t n, uint16_t id) {
    size_t total = 20 + n;
    if (total > S.mtu) return;
    uint8_t *p = out_record(UN_PACKET, total);
    if (!p) return;
    uint8_t *c = p + 20;
    memcpy(c, icmp, n);
    c[0] = 0;   /* echo reply */
    c[1] = 0;
    wr16(c + 4, id);
    c[2] = c[3] = 0;
    uint16_t s = csum_fold(csum_add(0, c, n));
    memcpy(c + 2, &s, 2);
    ip_header(p, src, S.guest, IPPROTO_ICMP, total);
    packet_out(total);
}

static void icmp_readable(struct icmp_flow *f) {
    uint8_t buf[65536];
    for (int i = 0; i < 64; i++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(f->ev.fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        const uint8_t *c = buf;
        size_t len = (size_t)n;
        if (len >= 20 && (buf[0] >> 4) == 4 && (size_t)(buf[0] & 15) * 4 + 8 <= len) {   /* macOS includes the IP header */
            len -= (size_t)(buf[0] & 15) * 4;
            c = buf + (buf[0] & 15) * 4;
        }
        if (len < 8 || c[0] != 0) continue;
#ifdef __APPLE__
        if (rd16(c + 4) != f->gid) continue;   /* every ICMP socket here sees every echo reply */
#endif
        icmp_reply(from.sin_addr.s_addr, c, len, f->gid);
        f->last = S.now;
    }
}

static void icmp_from_guest(const uint8_t *ip, const uint8_t *c, size_t len) {
    if (len < 8 || c[0] != 8) {   /* only echo requests */
        S.st.drop_icmp++;
        if (len >= 2 && c[0] < 32 && !(S.icmp_logged & 1u << c[0])) {
            S.icmp_logged |= 1u << c[0];
            uint32_t to;
            memcpy(&to, ip + 16, 4);
            char a[16];
            logf_("guest ICMP type %u code %u to %s dropped (only echo requests go out; later ones are counted: dropped icmp)", c[0],
                  c[1], ip_str(to, a));
        }
        return;
    }
    S.st.icmp_echo++;
    uint32_t dst;
    memcpy(&dst, ip + 16, 4);
    uint16_t id = rd16(c + 4);
    if (dst == S.gateway || dst == S.dns) {
        icmp_reply(dst, c, len, id);
        return;
    }
    struct icmp_flow *f = NULL;
    unsigned slot = MAX_ICMP;
    for (unsigned i = 0; i < MAX_ICMP; i++) {
        if (S.icmp[i] && S.icmp[i]->gid == id) {
            f = S.icmp[i];
            break;
        }
        if (!S.icmp[i] && slot == MAX_ICMP) slot = i;
    }
    if (!f) {
        if (slot == MAX_ICMP) {
            S.st.drop_limit++;
            return;
        }
        int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
        if (fd < 0) {
            if (!S.ping_warned) logf_("icmp: no ping socket (%s): echo requests are dropped", strerror(errno));
            S.ping_warned = true;
            return;
        }
        set_nonblock(fd);
        f = calloc(1, sizeof *f);
        if (!f) {
            close(fd);
            return;
        }
        f->ev.fd = fd;
        f->ev.kind = K_ICMP;
        f->gid = id;
        S.icmp[slot] = f;
        S.icmp_count++;
        ev_want(&f->ev, EV_R);
    }
    f->last = S.now;
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = dst};
#ifdef __APPLE__
    sa.sin_len = sizeof sa;
#endif
    sendto(f->ev.fd, c, len, 0, (struct sockaddr *)&sa, sizeof sa);   /* the kernel sets the identifier and checksum on Linux */
}

static void icmp_free(unsigned i) {
    ev_close(&S.icmp[i]->ev);
    bury(&S.icmp[i]->ev);
    S.icmp[i] = NULL;
    S.icmp_count--;
}

/* ---- the guest's records ---- */

static void guest_packet(const uint8_t *p, size_t n) {
    S.st.pkts_in++;
    S.st.bytes_in += n;
    if (n < 20 || (p[0] >> 4) != 4) {
        S.st.drop_ipv6++;   /* IPv6: the guest has no IPv6 address on this link (ddnetd drops it already) */
        return;
    }
    size_t hl = (size_t)(p[0] & 15) * 4, total = rd16(p + 2);
    if (hl < 20 || total < hl || total > n) {
        S.st.drop_bad++;
        return;
    }
    if (rd16(p + 6) & 0x3fff) {   /* a fragment */
        S.st.drop_frag++;
        return;
    }
    uint32_t src, dst;
    memcpy(&src, p + 12, 4);
    memcpy(&dst, p + 16, 4);
    const uint8_t *d = (const uint8_t *)&dst;
    if (src != S.guest || d[0] == 0 || d[0] == 127 || d[0] >= 224 || dst == 0xffffffffu) {
        S.st.drop_addr++;
        return;
    }
    switch (p[9]) {
    case IPPROTO_TCP: tcp_from_guest(p, hl, p + hl, total - hl); break;
    case IPPROTO_UDP: udp_from_guest(p, total, p + hl, total - hl); break;
    case IPPROTO_ICMP: icmp_from_guest(p, p + hl, total - hl); break;
    default:
        S.st.drop_proto++;
        if (!(S.proto_logged[p[9] >> 5] & 1u << (p[9] & 31))) {
            S.proto_logged[p[9] >> 5] |= 1u << (p[9] & 31);
            char a[16];
            logf_("guest IP protocol %u to %s dropped (later ones are counted: dropped proto)", p[9], ip_str(dst, a));
        }
        break;
    }
}

static void answer_stats(void);

static void guest_record(const struct un_record *h, const uint8_t *body) {
    switch (h->type) {
    case UN_PACKET:
        guest_packet(body, h->length);
        break;
    case UN_HELLO: {
        struct un_hello hello = {0};
        memcpy(&hello, body, h->length < sizeof hello ? h->length : sizeof hello);
        if (hello.magic != UN_MAGIC) {
            logf_("guest HELLO with a bad magic %#x", hello.magic);
            S.error = true;
            break;
        }
        memcpy(S.guest_name, hello.name, sizeof S.guest_name - 1);
        memcpy(S.guest_info, hello.info, sizeof S.guest_info - 1);
        S.hello_seen = true;
        logf_("guest: %s, mtu %u, %s%s", S.guest_name, hello.mtu, S.guest_info,
              hello.flags & UN_HELLO_REGISTERED ? ", registered with configd" : "");
        if (hello.mtu >= UN_MIN_MTU && hello.mtu < S.mtu) S.mtu = hello.mtu;
        break;
    }
    case UN_LOG: {
        char line[256];
        size_t n = h->length < sizeof line - 1 ? h->length : sizeof line - 1;
        memcpy(line, body, n);
        line[n] = 0;
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        logf_("guest: %s", line);
        break;
    }
    case UN_STATS:
        answer_stats();
        break;
    default:
        break;
    }
}

/* Reads what the guest sent and handles whole records while there is room for their answers. */
static void guest_input(bool readable) {
    if (readable && !S.guest_closed) {
        for (;;) {
            if (S.in.start && S.in.cap - S.in.end < (64u << 10)) {
                memmove(S.in.p, S.in.p + S.in.start, S.in.end - S.in.start);
                S.in.end -= S.in.start;
                S.in.start = 0;
            }
            if (S.in.cap == S.in.end) break;
            ssize_t n = read(S.guest_ev.fd, S.in.p + S.in.end, S.in.cap - S.in.end);
            if (n > 0) {
                S.in.end += (size_t)n;
                continue;
            }
            if (n == 0) {
                S.guest_closed = true;
                break;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            logf_("guest stream read: %s", strerror(errno));
            S.error = true;
            return;
        }
    }
    while (S.in.end - S.in.start >= sizeof(struct un_record) && out_free() >= OUT_RESERVE && !S.error) {
        struct un_record h;
        memcpy(&h, S.in.p + S.in.start, sizeof h);
        if (h.length > UN_MAX_RECORD) {
            logf_("guest record of %u bytes (type %u): the stream is out of step", h.length, h.type);
            S.error = true;
            return;
        }
        if (S.in.end - S.in.start < sizeof h + h.length) break;
        const uint8_t *body = S.in.p + S.in.start + sizeof h;
        S.in.start += sizeof h + h.length;
        guest_record(&h, body);
    }
    if (S.in.start == S.in.end) S.in.start = S.in.end = 0;
}

static void send_hello(void) {
    uint8_t *p = out_record(UN_HELLO, sizeof(struct un_hello));
    struct un_hello h = {
        .magic = UN_MAGIC, .version = UN_VERSION, .mtu = S.mtu, .guest_ip = S.guest, .gateway_ip = S.gateway, .dns_ip = S.dns,
        .flags = (S.cfg->link_up ? UN_HELLO_LINK_UP : 0u) | (S.cfg->host_loopback ? UN_HELLO_HOST_LOOPBACK : 0u),
    };
    snprintf(h.name, sizeof h.name, "%s", S.cfg->link_name ? S.cfg->link_name : "");
    snprintf(h.info, sizeof h.info, "%s", S.cfg->info ? S.cfg->info : "ddnet 1");
    memcpy(p, &h, sizeof h);
    out_commit(sizeof h);
}

static void send_link(int up, const char *name) {
    uint8_t *p = out_record(UN_LINK, sizeof(struct un_link));
    if (!p) return;
    struct un_link l = {.up = (uint32_t)up};
    snprintf(l.name, sizeof l.name, "%s", name);
    memcpy(p, &l, sizeof l);
    out_commit(sizeof l);
    logf_("link %s (%s) sent to the guest", up ? "up" : "down", name);
}

/* ---- control ---- */

int ddnet_control_link(int fd, int up, const char *name) {
    char m[40] = {'L', (char)(up ? 1 : 0)};
    snprintf(m + 2, sizeof m - 2, "%s", name ? name : "");
    return write(fd, m, sizeof m) == (ssize_t)sizeof m ? 0 : -1;
}

int ddnet_control_stop(int fd) {
    char m[40] = {'Q'};
    return write(fd, m, sizeof m) == (ssize_t)sizeof m ? 0 : -1;
}

static void control_readable(void) {
    char m[40];
    for (;;) {
        ssize_t n = read(S.control_ev.fd, m, sizeof m);
        if (n == (ssize_t)sizeof m) {
            if (m[0] == 'Q') S.stop = true;
            if (m[0] == 'L') {
                m[sizeof m - 1] = 0;
                send_link(m[1], m + 2);
            }
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) ev_del(&S.control_ev);   /* the write end is gone */
        break;
    }
}

/* ---- timers and the loop ---- */

static void sweep(void) {
    for (unsigned i = 0; i < HASH_SIZE; i++) {
        for (struct tcp_flow *f = S.tcp[i], *next; f; f = next) {
            next = f->hnext;
            tcp_timers(f);   /* may free f */
        }
        for (struct udp_flow *u = S.udp[i], *next; u; u = next) {
            next = u->hnext;
            if (S.now - u->last > (u->only_dns ? UDP_DNS_IDLE_MS : UDP_IDLE_MS)) udp_free(u);
        }
    }
    for (unsigned i = 0; i < MAX_ICMP; i++)
        if (S.icmp[i] && S.now - S.icmp[i]->last > ICMP_IDLE_MS) icmp_free(i);
    for (struct dns_query *d = S.dns_list, *next; d; d = next) {
        next = d->next;
        if (S.now >= d->deadline) {
            S.st.dns_failed++;
            dns_drop(d);
        }
    }
}

/* "to guest": IP packets the guest received from us (downloads, our ACKs); "from guest": what it sent (uploads, its ACKs). "sockets":
 * payload through the app's own sockets. rtt: this period's samples (the time from sending a segment to its ACK, queues included). */
static void stats_line(char *b, size_t n) {
    char extra[48] = "";
    if (S.log_suppressed) snprintf(extra, sizeof extra, "; %u connection lines not logged", S.log_suppressed);
    snprintf(b, n,
             "tcp %u open (%llu opened, %llu refused, %llu resets sent; %llu timeouts, %llu fast retransmits, %llu window probes, "
             "%llu out of order from the guest; rtt %llu ms on average, %u at most), "
             "udp %u (%llu out, %llu in), dns %llu queries (%llu answers, %llu failed), icmp %llu, "
             "to guest %.1f MB in %llu packets (%.1f MB of it sent again), from guest %.1f MB in %llu packets, "
             "sockets %.1f MB in / %.1f MB out, "
             "dropped: icmp %llu, ipv6 %llu, proto %llu, bad %llu, addr %llu, frag %llu, no space %llu, limit %llu, too big %llu%s",
             S.tcp_count, (unsigned long long)S.st.tcp_opened, (unsigned long long)S.st.tcp_refused,
             (unsigned long long)S.st.tcp_reset_out, (unsigned long long)S.st.tcp_rto, (unsigned long long)S.st.tcp_fast_rexmit,
             (unsigned long long)S.st.tcp_probes, (unsigned long long)S.st.tcp_ooo,
             (unsigned long long)(S.st.rtt_count ? S.st.rtt_sum / S.st.rtt_count : 0), S.st.rtt_max,
             S.udp_count, (unsigned long long)S.st.udp_sent, (unsigned long long)S.st.udp_recv,
             (unsigned long long)S.st.dns_queries, (unsigned long long)S.st.dns_answers, (unsigned long long)S.st.dns_failed,
             (unsigned long long)S.st.icmp_echo, S.st.bytes_out / 1e6, (unsigned long long)S.st.pkts_out, S.st.rexmit_bytes / 1e6,
             S.st.bytes_in / 1e6, (unsigned long long)S.st.pkts_in, S.st.sock_in / 1e6, S.st.sock_out / 1e6,
             (unsigned long long)S.st.drop_icmp, (unsigned long long)S.st.drop_ipv6, (unsigned long long)S.st.drop_proto,
             (unsigned long long)S.st.drop_bad, (unsigned long long)S.st.drop_addr, (unsigned long long)S.st.drop_frag,
             (unsigned long long)S.st.drop_nospace, (unsigned long long)S.st.drop_limit, (unsigned long long)S.st.udp_too_big, extra);
}

/* A LOG record to the guest (ddnetd logs it as "app: ..."). */
static void guest_log(const char *text) {
    size_t n = strlen(text);
    if (n > 1000) n = 1000;
    uint8_t *p = out_record(UN_LOG, n);
    if (!p) return;
    memcpy(p, text, n);
    out_commit(n);
}

/* The guest asked (ddnetd got SIGUSR1): the statistics, and the open connections that brought the guest the most, to the guest and
 * to our log. */
static void answer_stats(void) {
    char line[1100];
    stats_line(line, sizeof line);
    logf_("%s (asked by the guest)", line);
    guest_log(line);
    ddfs_stats(line, sizeof line);
    logf_("%s", line);
    guest_log(line);
    enum { TOP = 8 };
    struct tcp_flow *top[TOP] = {0};
    for (unsigned i = 0; i < HASH_SIZE; i++)
        for (struct tcp_flow *f = S.tcp[i]; f; f = f->hnext) {
            if (f->ev.dead) continue;
            int k = TOP;
            while (k > 0 && (!top[k - 1] || top[k - 1]->bytes_down < f->bytes_down)) k--;
            if (k == TOP) continue;
            memmove(top + k + 1, top + k, (TOP - 1 - (size_t)k) * sizeof top[0]);
            top[k] = f;
        }
    for (int k = 0; k < TOP && top[k]; k++) {
        struct tcp_flow *f = top[k];
        char a[16];
        snprintf(line, sizeof line,
                 "open: %s:%u (guest port %u) for %.0f s: %.2f MB down, %.2f MB up, %.2f MB sent again, rtt %u ms, %u in flight, "
                 "guest window %u, cwnd %u%s", ip_str(f->raddr, a), ntohs(f->rport), ntohs(f->gport), (S.now - f->started) / 1000.0,
                 f->bytes_down / 1e6, f->bytes_up / 1e6, f->bytes_rexmit / 1e6, rtt_of(f), f->snd_nxt - f->snd_una, f->snd_wnd,
                 f->cwnd, f->state == TS_ESTABLISHED ? "" : " (connecting)");
        logf_("%s", line);
        guest_log(line);
    }
}

/* Gives the waiting flows their turns. Once the guest queue is full, the ones not yet served go first next time (round robin);
 * a flow that used its quantum is back at the end. */
static void run_pending(void) {
    struct tcp_flow *list = S.pending;
    S.pending = S.pending_tail = NULL;
    while (list) {
        if (out_free() < OUT_RESERVE || out_queued() >= OUT_DATA_LIMIT) {
            struct tcp_flow *last = list;
            while (last->pnext) last = last->pnext;
            last->pnext = S.pending;
            if (!S.pending) S.pending_tail = last;
            S.pending = list;
            return;
        }
        struct tcp_flow *f = list;
        list = f->pnext;
        f->pending = false;
        if (f->ev.dead) continue;
        tcp_output(f);   /* frees nothing; may put f back at the end */
        if (f->ev.dead || f->pending) continue;
        tcp_update_events(f);
        if (tcp_done(f)) tcp_free(f, false);
    }
}

/* Whole guest records that wait in the input buffer. */
static bool input_ready(void) {
    if (S.in.end - S.in.start < sizeof(struct un_record)) return false;
    struct un_record h;
    memcpy(&h, S.in.p + S.in.start, sizeof h);
    return S.in.end - S.in.start >= sizeof h + h.length;
}

static void dispatch(struct ev *e, bool r, bool w) {
    switch (e->kind) {
    case K_GUEST:
        if (w) flush_guest();
        if (r) guest_input(true);
        break;
    case K_CONTROL: control_readable(); break;
    case K_TCP: {
        struct tcp_flow *f = (struct tcp_flow *)e;
        if (f->state == TS_CONNECTING) {
            if (w || r) tcp_connected(f);
            break;
        }
        if (w) {
            tcp_remote_writable(f);   /* may free f */
            if (r && !f->ev.dead) tcp_remote_readable(f);
        } else if (r) {
            tcp_remote_readable(f);
        }
        break;
    }
    case K_UDP: udp_readable((struct udp_flow *)e); break;
    case K_ICMP: icmp_readable((struct icmp_flow *)e); break;
    case K_DNS: dns_readable((struct dns_query *)e); break;
    }
}

/* ---- the test service ----
 * TCP from the guest to the gateway's port UN_TEST_PORT comes here (tcp_syn connects it to this listener on 127.0.0.1), so the
 * guest can time the link alone: the NAT, the vsock and its own stack, no internet. One request per connection, HTTP/1.1 enough for
 * curl: GET /down?bytes=N sends N zero bytes; POST or PUT /up reads Content-Length bytes and says how long that took; anything
 * else gets one line. Blocking I/O on threads of its own (an accept thread, one per connection), apart from the event loop. */

static int test_active;   /* connections being served (atomic) */

static bool send_all(int fd, const void *data, size_t n) {
    const char *p = data;
    while (n) {
        ssize_t k = send(fd, p, n, MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        p += k;
        n -= (size_t)k;
    }
    return true;
}

/* The value of header `name` in the request (NULL: none). */
static const char *header_value(const char *req, const char *name) {
    size_t nl = strlen(name);
    for (const char *p = strstr(req, "\r\n"); p; p = strstr(p + 2, "\r\n")) {
        const char *h = p + 2;
        if (!strncasecmp(h, name, nl) && h[nl] == ':') {
            h += nl + 1;
            while (*h == ' ' || *h == '\t') h++;
            return h;
        }
    }
    return NULL;
}

/* POST /share: list is the paths, relative to the shared folder's root, one per line (the guest's tablet-share). Each must be a
 * file there; then the platform shows them in its share sheet (Android: Quick Share first). The answer is one line. */
static void share_request(char *list, char *text, size_t size) {
    char *paths[SHARE_FILES];
    int n = 0;
    const char *problem = NULL;
    char what[300] = "";
    for (char *save = NULL, *line = strtok_r(list, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = 0;
        if (!l) continue;
        char abs[4096];
        int e = ddfs_path(line, abs, sizeof abs);
        if (e) {
            problem = strerror(-e);
            snprintf(what, sizeof what, "%s", line);
            break;
        }
        if (n == SHARE_FILES) {
            problem = "too many files at once";
            snprintf(what, sizeof what, "%d", SHARE_FILES);
            break;
        }
        if (!(paths[n] = strdup(abs))) break;
        n++;
    }
    if (problem) snprintf(text, size, "error: %s: %s\n", what, problem);
    else if (!n) snprintf(text, size, "error: no paths\n");
    else if (!S.cfg->share) snprintf(text, size, "error: nothing here can share (%d files named)\n", n);
    else if (S.cfg->share(S.cfg->ctx, (const char *const *)paths, n, text, size) < 0 && !text[0]) snprintf(text, size, "error\n");
    size_t tl = strlen(text);
    if (tl && text[tl - 1] != '\n' && tl + 1 < size) strcat(text, "\n");
    logf_("share: %d file%s%s%s: %.*s", n, n == 1 ? "" : "s", n ? ", first " : "", n ? paths[0] : "", (int)strcspn(text, "\n"), text);
    for (int i = 0; i < n; i++) free(paths[i]);
}

static void test_reply(int fd, const char *text) {
    char head[256];
    int hl = snprintf(head, sizeof head,
                      "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", strlen(text));
    if (send_all(fd, head, (size_t)hl)) send_all(fd, text, strlen(text));
}

static void *test_connection(void *arg) {
    int fd = (int)(intptr_t)arg;
    char req[4096];
    size_t len = 0;
    const char *body = NULL;
    while (!body && len < sizeof req - 1) {
        ssize_t k = recv(fd, req + len, sizeof req - 1 - len, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        len += (size_t)k;
        req[len] = 0;
        body = strstr(req, "\r\n\r\n");
    }
    if (body) {
        body += 4;
        char method[8] = "", path[256] = "";
        sscanf(req, "%7s %255s", method, path);
        uint64_t t0 = now_ms();
        if (!strcmp(method, "GET") && !strncmp(path, "/down", 5)) {
            const char *q = strstr(path, "bytes=");
            unsigned long long n = q ? strtoull(q + 6, NULL, 10) : 0;
            if (n > 1ull << 32) n = 1ull << 32;
            char head[256];
            int hl = snprintf(head, sizeof head, "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %llu\r\n"
                                                 "Connection: close\r\n\r\n", n);
            static const uint8_t zeros[64 << 10];
            bool ok = send_all(fd, head, (size_t)hl);
            while (ok && n) {
                size_t k = n < sizeof zeros ? (size_t)n : sizeof zeros;
                ok = send_all(fd, zeros, k);
                n -= k;
            }
        } else if ((!strcmp(method, "POST") || !strcmp(method, "PUT")) && !strncmp(path, "/up", 3)) {
            const char *cl = header_value(req, "content-length"), *ex = header_value(req, "expect");
            unsigned long long want = cl ? strtoull(cl, NULL, 10) : 0, got = len - (size_t)(body - req);
            if (ex && !strncasecmp(ex, "100-continue", 12)) send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);
            static uint8_t sink[64 << 10];   /* (shared by the connections: the bytes are thrown away) */
            while (got < want) {
                ssize_t k = recv(fd, sink, sizeof sink, 0);
                if (k < 0 && errno == EINTR) continue;
                if (k <= 0) break;
                got += (unsigned long long)k;
            }
            uint64_t ms = now_ms() - t0;
            char text[160];
            snprintf(text, sizeof text, "received %llu of %llu bytes in %llu ms (%.1f MB/s)\n", got, want, (unsigned long long)ms,
                     ms ? got / 1e3 / ms : 0.0);
            test_reply(fd, text);
        } else if (!strcmp(method, "POST") && !strcmp(path, "/share")) {
            const char *cl = header_value(req, "content-length");
            size_t want = cl ? strtoul(cl, NULL, 10) : 0, have = len - (size_t)(body - req);
            char text[512];
            char *list = want && want <= SHARE_MAX ? malloc(want + 1) : NULL;
            if (!list) {
                snprintf(text, sizeof text, "error: send the paths in the shared folder, one per line (at most %u bytes)\n", SHARE_MAX);
            } else {
                if (have > want) have = want;
                memcpy(list, body, have);
                while (have < want) {
                    ssize_t k = recv(fd, list + have, want - have, 0);
                    if (k < 0 && errno == EINTR) continue;
                    if (k <= 0) break;
                    have += (size_t)k;
                }
                list[have] = 0;
                share_request(list, text, sizeof text);
                free(list);
            }
            test_reply(fd, text);
        } else {
            test_reply(fd, "ddnet test service: GET /down?bytes=N, POST /up, POST /share (paths in the shared folder, one per line)\n");
        }
    }
    shutdown(fd, SHUT_WR);
    close(fd);
    __atomic_fetch_sub(&test_active, 1, __ATOMIC_RELAXED);
    return NULL;
}

static void *test_accept(void *arg) {
    (void)arg;
    struct pollfd p[2] = {{.fd = S.test_fd, .events = POLLIN}, {.fd = S.test_stop[0], .events = POLLIN}};
    for (;;) {
        if (poll(p, 2, -1) < 0 && errno != EINTR) break;
        if (p[1].revents) break;   /* the session ends */
        if (!(p[0].revents & POLLIN)) continue;
        int fd = accept(S.test_fd, NULL, NULL);
        if (fd < 0) continue;
        if (__atomic_fetch_add(&test_active, 1, __ATOMIC_RELAXED) >= TEST_CONNECTIONS) {
            __atomic_fetch_sub(&test_active, 1, __ATOMIC_RELAXED);
            close(fd);
            continue;
        }
        no_sigpipe(fd);
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_t t;
        if (pthread_create(&t, &at, test_connection, (void *)(intptr_t)fd)) {
            __atomic_fetch_sub(&test_active, 1, __ATOMIC_RELAXED);
            close(fd);
        }
        pthread_attr_destroy(&at);
    }
    return NULL;
}

static void test_start(void) {
    S.test_fd = S.test_stop[0] = S.test_stop[1] = -1;
    if (!S.cfg->test_service) return;
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
#ifdef __APPLE__
    sa.sin_len = sizeof sa;
#endif
    socklen_t sl = sizeof sa;
    S.test_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (S.test_fd < 0 || bind(S.test_fd, (struct sockaddr *)&sa, sizeof sa) || listen(S.test_fd, 16) ||
        getsockname(S.test_fd, (struct sockaddr *)&sa, &sl) || pipe(S.test_stop)) {
        logf_("test service: %s", strerror(errno));
    } else if (pthread_create(&S.test_thread, NULL, test_accept, NULL) == 0) {
        S.test_port = sa.sin_port;
        return;
    }
    if (S.test_fd >= 0) close(S.test_fd);
    if (S.test_stop[0] >= 0) close(S.test_stop[0]);
    if (S.test_stop[1] >= 0) close(S.test_stop[1]);
    S.test_fd = S.test_stop[0] = S.test_stop[1] = -1;
}

/* Ends the accept thread; connections still being served end when the NAT closes their sockets. */
static void test_stop(void) {
    if (!S.test_port) return;
    if (write(S.test_stop[1], "q", 1) == 1) pthread_join(S.test_thread, NULL);
    close(S.test_fd);
    close(S.test_stop[0]);
    close(S.test_stop[1]);
    S.test_port = 0;
}

static void cleanup(void) {
    for (unsigned i = 0; i < HASH_SIZE; i++) {
        while (S.tcp[i]) tcp_free(S.tcp[i], true);
        while (S.udp[i]) udp_free(S.udp[i]);
    }
    for (unsigned i = 0; i < MAX_ICMP; i++)
        if (S.icmp[i]) icmp_free(i);
    while (S.dns_list) dns_drop(S.dns_list);
    test_stop();
    ev_del(&S.guest_ev);
    ev_del(&S.control_ev);
    empty_graveyard();
    if (S.evfd >= 0) close(S.evfd);
    free(S.in.p);
    free(S.out.p);
}

int ddnet_serve(int fd, const struct ddnet_config *cfg, int control_fd, char *summary, size_t summary_size) {
    memset(&S, 0, sizeof S);
    S.cfg = cfg;
    S.guest = cfg->guest_ip ? cfg->guest_ip : UN_DEFAULT_GUEST;
    S.gateway = cfg->gateway_ip ? cfg->gateway_ip : UN_DEFAULT_GATEWAY;
    S.dns = cfg->dns_ip ? cfg->dns_ip : UN_DEFAULT_DNS;
    S.mtu = cfg->mtu >= UN_MIN_MTU && cfg->mtu <= UN_MAX_MTU ? cfg->mtu : UN_DEFAULT_MTU;
    S.now = now_ms();
    S.ip_id = (uint16_t)S.now;
    S.log_budget = LOG_BUDGET;
    S.test_fd = S.test_stop[0] = S.test_stop[1] = -1;
    srandom((unsigned)S.now ^ (unsigned)getpid());
    if (cfg->files_root) {
        struct ddfs_config fc = {.root = cfg->files_root, .shadow = cfg->files_shadow, .log = cfg->log, .ctx = cfg->ctx};
        ddfs_start(&fc);
        ddfs_allow(cfg->files_allowed, cfg->files_denied);
    }
#if UN_EPOLL
    S.evfd = epoll_create1(EPOLL_CLOEXEC);
#else
    S.evfd = kqueue();
#endif
    S.in.cap = IN_CAP;
    S.out.cap = OUT_CAP;
    S.in.p = malloc(S.in.cap);
    S.out.p = malloc(S.out.cap);
    if (S.evfd < 0 || !S.in.p || !S.out.p) {
        snprintf(summary, summary_size, "setup failed: %s", strerror(errno));
        cleanup();
        return -1;
    }
    set_nonblock(fd);
    no_sigpipe(fd);
    int type;
    socklen_t tl = sizeof type;
    S.guest_not_socket = getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) != 0;
    S.guest_ev = (struct ev){.fd = fd, .kind = K_GUEST};
    S.control_ev = (struct ev){.fd = control_fd, .kind = K_CONTROL};
    ev_want(&S.guest_ev, EV_R);
    if (control_fd >= 0) {
        set_nonblock(control_fd);
        ev_want(&S.control_ev, EV_R);
    }
    test_start();
    send_hello();
    flush_guest();
    char a[16], b[16], c[16];
    logf_("session: guest %s, gateway %s, dns %s, mtu %u, dns via %s%s%s", ip_str(S.guest, a), ip_str(S.gateway, b),
          ip_str(S.dns, c), S.mtu, cfg->dns_send ? "the system resolver" : cfg->dns_upstream ? "a UDP server" : "nothing",
          cfg->host_loopback ? ", gateway = host loopback" : "", S.test_port ? ", test service on the gateway's port 8080" : "");
    uint64_t started = S.now;
    S.next_sweep = S.now + 50;
    S.next_stats = S.now + STATS_EVERY_MS;
    while (!S.stop && !S.error && !S.guest_closed) {
        /* TCP timers run from the sweep; flows waiting their turn with room in the guest queue go on at once. */
        int timeout = S.pending && out_queued() < OUT_DATA_LIMIT && out_free() >= OUT_RESERVE ? 0 : S.tcp_count ? TIMER_GRAIN_MS : 1000;
#if UN_EPOLL
        struct epoll_event evs[256];
        int n = epoll_wait(S.evfd, evs, 256, timeout);
#else
        struct kevent evs[256];
        struct timespec ts = {timeout / 1000, (long)(timeout % 1000) * 1000000L};
        int n = kevent(S.evfd, NULL, 0, evs, 256, &ts);
#endif
        if (n < 0 && errno != EINTR) {
            logf_("event wait: %s", strerror(errno));
            S.error = true;
            break;
        }
        S.now = now_ms();
        for (int i = 0; i < n && !S.error; i++) {
#if UN_EPOLL
            struct ev *e = evs[i].data.ptr;
            bool r = evs[i].events & (EPOLLIN | EPOLLERR | EPOLLHUP), w = evs[i].events & (EPOLLOUT | EPOLLERR | EPOLLHUP);
#else
            struct ev *e = evs[i].udata;
            bool r = evs[i].filter == EVFILT_READ, w = evs[i].filter == EVFILT_WRITE;
#endif
            if (!e->dead) dispatch(e, r, w);
        }
        if (S.now >= S.next_sweep) {
            sweep();
            S.next_sweep = S.now + 50;
        }
        /* Records left for want of output space, deferred TCP output, and the stream out, until nothing moves. */
        for (int k = 0; k < 8 && !S.error; k++) {
            guest_input(false);
            run_pending();
            size_t before = S.out.end - S.out.start;
            flush_guest();
            bool moved = S.out.end - S.out.start < before;
            if (!moved || ((!input_ready() || out_free() < OUT_RESERVE) && !S.pending)) break;
        }
        empty_graveyard();
        ev_want(&S.guest_ev, (S.in.end < S.in.cap || S.in.start ? EV_R : 0u) | (S.out.end > S.out.start ? EV_W : 0u));
        if (S.now >= S.next_stats) {
            S.next_stats = S.now + STATS_EVERY_MS;
            if (S.st.bytes_in + S.st.bytes_out != S.last_stats_bytes) {
                char line[1100];
                stats_line(line, sizeof line);
                logf_("%s", line);
                S.last_stats_bytes = S.st.bytes_in + S.st.bytes_out;
            }
            S.st.rtt_sum = S.st.rtt_count = 0;
            S.st.rtt_max = 0;
            S.log_budget = LOG_BUDGET;
            S.log_suppressed = 0;
        }
    }
    char line[1100];
    stats_line(line, sizeof line);
    snprintf(summary, summary_size, "session ended after %.0f s (%s): %s", (now_ms() - started) / 1000.0,
             S.stop ? "stopped" : S.error ? "error" : "the guest closed the stream", line);
    int rc = S.guest_closed && !S.error && !S.stop ? 0 : -1;
    cleanup();
    return rc;
}
