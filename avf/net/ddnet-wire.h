/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The guest's network link over one AF_VSOCK stream (avf/docs/reports/network-bridge.md).
 *
 * The guest daemon (guest/ddnetd.c) listens on the port; the DarwinDroid app connects with IVirtualMachine.connectVsock (AVF lets an app
 * only connect) and runs a user-space NAT (app/ddnet.c) behind it. The stream carries records: an 8-byte header, then `length`
 * bytes. Every field is little endian, except addresses, which are in network byte order as in the IP header.
 *
 *   app   -> guest  HELLO (the link's configuration), then PACKET, LINK, LOG (answers to STATS)
 *   guest -> app    HELLO (what it applied), then PACKET, LOG, STATS
 *
 * A PACKET is one IPv4 packet, as it leaves or enters the guest's utun interface (no utun family header). The guest drops what it
 * cannot take; TCP recovers, as on any link. A side that sees a record it does not know skips it. */
#ifndef DDNET_WIRE_H
#define DDNET_WIRE_H

#include <stdint.h>

#define UN_MAGIC 0x314e5855u   /* "UXN1" */
#define UN_VERSION 1
#define UN_DEFAULT_PORT 5300   /* the remote GPU uses 5100 and up */
#define UN_DEFAULT_MTU 16384   /* as lo0: a quarter of the packets a 1500-byte link needs for the same bytes */
#define UN_MIN_MTU 1280
#define UN_MAX_MTU 65535
#define UN_MAX_RECORD 65536    /* the largest payload of one record */
#define UN_TEST_PORT 8080      /* TCP to the gateway's port 8080: the app's test service (ddnet.c), whatever host_loopback says */
#define UN_FILES_PORT 2049     /* TCP to the gateway's port 2049: the app's NFSv3 server (ddfs.c), the guest's /Volumes/Tablet */

/* The link's addresses, as slirp uses them: the guest, its gateway (the app), and the gateway's DNS service. UN_IP gives the
 * network-order value on a little-endian host (both ends are arm64). */
#define UN_IP(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define UN_DEFAULT_GUEST UN_IP(10, 0, 2, 15)
#define UN_DEFAULT_GATEWAY UN_IP(10, 0, 2, 2)
#define UN_DEFAULT_DNS UN_IP(10, 0, 2, 3)

enum un_type {
    UN_HELLO = 1,
    UN_PACKET = 2,
    UN_LINK = 3,
    UN_LOG = 4,     /* one line of text for the other side's log */
    UN_STATS = 5,   /* guest: log your statistics and send them back as LOG records (no payload) */
};

struct un_record {
    uint16_t type;
    uint16_t flags;    /* 0 */
    uint32_t length;   /* payload bytes after this header, at most UN_MAX_RECORD */
};

/* HELLO flags */
#define UN_HELLO_LINK_UP 1u        /* app: the tablet has a default network now */
#define UN_HELLO_HOST_LOOPBACK 2u  /* app: TCP/UDP to the gateway goes to the tablet's 127.0.0.1 */
#define UN_HELLO_REGISTERED 4u     /* guest: the service is in configd */

struct un_hello {
    uint32_t magic;      /* UN_MAGIC */
    uint32_t version;    /* UN_VERSION */
    uint32_t mtu;        /* app: the MTU to use; guest: the utun's MTU */
    uint32_t guest_ip;   /* network order */
    uint32_t gateway_ip;
    uint32_t dns_ip;
    uint32_t flags;      /* UN_HELLO_* */
    uint32_t reserved;
    char name[32];       /* app: the tablet's network ("wifi", "cellular", "none", ...); guest: the interface ("utun4") */
    char info[64];       /* free text for logs: app and guest versions */
};

/* LINK: the tablet's default network changed. The guest registers the service while up and withdraws it while down, so macOS
 * reports "offline" at once instead of letting connections hang. */
struct un_link {
    uint32_t up;
    uint32_t reserved;
    char name[32];
};

#endif
