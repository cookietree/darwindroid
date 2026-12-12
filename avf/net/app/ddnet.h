/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddnet: the app half of the guest's network link (../ddnet-wire.h, avf/docs/reports/network-bridge.md). A user-space NAT: it
 * terminates the guest's TCP, UDP and ICMP echo and makes ordinary sockets for them, so the guest's traffic leaves through whatever
 * network the tablet has. Portable C (Linux/Android with epoll, macOS with kqueue) so that the same code runs in the app
 * (ddnet-android.c) and on a desktop against a test guest (../test). */
#ifndef DDNET_H
#define DDNET_H

#include <stddef.h>
#include <stdint.h>

struct ddnet_config {
    uint32_t guest_ip, gateway_ip, dns_ip;   /* network order; 0: the defaults of ddnet-wire.h */
    uint32_t mtu;                            /* 0: UN_DEFAULT_MTU */
    int host_loopback;                       /* TCP/UDP to gateway_ip goes to this host's 127.0.0.1 (off in the app by default) */
    uint32_t dns_upstream;                   /* without dns_send: queries to dns_ip go to this server's port 53 (network order) */
    const char *link_name;                   /* the HELLO's network name ("wifi", ...) */
    int link_up;
    const char *info;                        /* the HELLO's free text */
    int debug;                               /* log every TCP segment both ways (for tests: a lot of lines) */
    int test_service;                        /* serve the gateway's TCP port 8080 (UN_TEST_PORT): ddnet.c's test service */
    /* The shared folder (ddfs.h): served at the gateway's TCP port 2049 (UN_FILES_PORT) when files_root is set. files_shadow keeps
     * macOS's ._* and .DS_Store files; while files_allowed is 0 (Android: no All files access) mounts are refused with files_denied
     * as the logged reason. The first session's values start the server; later ones only change files_allowed. */
    const char *files_root, *files_shadow, *files_denied;
    int files_allowed;
    /* POST /share on the test port: paths are absolute, checked to be files under files_root. Writes a one-line answer for the
     * guest into reply; returns 0 or -1. Called on the test service's thread. */
    int (*share)(void *ctx, const char *const *paths, int count, char *reply, size_t reply_size);
    /* DNS through the platform resolver (Android: android_res_nsend). send returns a descriptor that becomes readable when the
     * answer is there, or -1; result reads it (and closes it) and returns the answer's length or -1; cancel gives one up. */
    int (*dns_send)(void *ctx, const uint8_t *query, size_t length);
    int (*dns_result)(void *ctx, int fd, uint8_t *answer, size_t capacity);
    void (*dns_cancel)(void *ctx, int fd);
    void (*log)(void *ctx, const char *line);
    void *ctx;
};

/* Runs one session on the connected stream fd (made non-blocking here; the caller closes it): sends HELLO, then serves until the
 * guest closes the stream, an error, or a 'Q' on control_fd. control_fd (-1: none) is the read end of a pipe that other threads
 * write commands to: ddnet_control_link and ddnet_control_stop format them. Writes a one-line summary. Returns 0 when the guest
 * closed the stream, -1 on an error or a stop. */
int ddnet_serve(int fd, const struct ddnet_config *config, int control_fd, char *summary, size_t summary_size);

/* Commands for control_fd (write them with write(2) to the pipe's write end; each is one write of at most PIPE_BUF bytes). */
int ddnet_control_link(int control_write_fd, int up, const char *name);
int ddnet_control_stop(int control_write_fd);

#endif
