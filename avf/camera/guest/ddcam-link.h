/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddcam-link.h: the guest's end of the camera's stream (../ddcam-wire.h), for DarwinDroidCamera.m: it listens, takes the app's
 * connection, asks for the camera while the extension streams and hands over the frames.
 *
 * One thread runs uxcam_link_run for good. uxcam_link_want may be called from any thread (the extension's start and stop). The
 * events come on the link's thread; a frame's bytes are the link's and are valid only during the call.
 *
 * Built with -DDDCAM_TCP for the Mac's host test: the listener is TCP on 127.0.0.1 instead of vsock.
 */
#ifndef DDCAM_LINK_H
#define DDCAM_LINK_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef DDCAM_TCP
#include <arpa/inet.h>
#include <netinet/in.h>
#else
#include <sys/vsock.h>
#endif
#include "../ddcam-wire.h"

#define UXCAM_STALL_MS 5000         /* a record that stops arriving for this long ends the session */

struct uxcam_link {
    /* Set by the owner before uxcam_link_run. */
    void *context;
    void (*session)(void *context, const struct uxcam_hello *app, const char *ended);   /* app: began; ended: why it is over */
    void (*format)(void *context, const struct uxcam_format *format);
    void (*frame)(void *context, const struct uxcam_frame *frame, const uint8_t *picture, size_t bytes);
    int port;

    pthread_mutex_t lock;           /* conn's writes, wanted and asked */
    int conn;                       /* -1 between sessions */
    bool wanted;                    /* the extension streams */
    struct uxcam_open asked;        /* what it streams */
    uint8_t *body;
    size_t body_room;
};

static inline void uxcam_link_init(struct uxcam_link *link, int port, void *context) {
    memset(link, 0, sizeof *link);
    link->port = port;
    link->context = context;
    link->conn = -1;
    pthread_mutex_init(&link->lock, NULL);
}

static inline int uxcam_listen(int port) {
#ifdef DDCAM_TCP
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_len = sizeof a, .sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#else
    int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_vm a = {.svm_len = sizeof a, .svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_ANY, .svm_port = (unsigned)port};
#endif
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 2) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

/* A whole record or nothing. The records the guest sends are a few bytes, so they always fit the socket's room; ENOBUFS (XNU's
 * vsock when the peer's credit is used up) and EAGAIN are tried again for a quarter of a second. Call with the lock held. */
static inline bool uxcam_send(int conn, uint32_t type, const void *payload, uint32_t length) {
    uint8_t record[sizeof(struct uxcam_header) + 64];
    struct uxcam_header header = {.type = type, .length = length};
    if (length > 64) return false;
    memcpy(record, &header, sizeof header);
    if (length) memcpy(record + sizeof header, payload, length);
    size_t done = 0, all = sizeof header + length;
    for (int tries = 0; done < all;) {
        ssize_t n = write(conn, record + done, all - done);
        if (n > 0) {
            done += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
        } else if (n < 0 && (errno == ENOBUFS || errno == EAGAIN) && tries++ < 250) {
            usleep(1000);
        } else {
            return false;
        }
    }
    return true;
}

/* The extension started (open) or stopped (NULL) streaming: the app hears at once, or at its next HELLO. */
static inline void uxcam_link_want(struct uxcam_link *link, const struct uxcam_open *open) {
    pthread_mutex_lock(&link->lock);
    link->wanted = open != NULL;
    if (open) link->asked = *open;
    if (link->conn >= 0) {
        bool sent = open ? uxcam_send(link->conn, UXCAM_OPEN, open, sizeof *open) : uxcam_send(link->conn, UXCAM_CLOSE, NULL, 0);
        if (!sent) shutdown(link->conn, SHUT_RDWR);   /* the link's thread sees the end and takes the next connection */
    }
    pthread_mutex_unlock(&link->lock);
}

/* LENGTH bytes, or false when the peer closed, stalled or a newer connection waits (the listener became readable). */
static inline bool uxcam_read(int listener, int conn, void *into, size_t length, const char **why) {
    uint8_t *at = into;
    while (length) {
        struct pollfd fds[2] = {{.fd = conn, .events = POLLIN}, {.fd = listener, .events = POLLIN}};
        int ready = poll(fds, 2, UXCAM_STALL_MS);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return *why = "poll failed", false;
        if (fds[1].revents) return *why = "replaced by a new connection", false;
        if (ready == 0) {
            if (at == (uint8_t *)into && *why == NULL) continue;   /* between records the app may stay quiet for as long as it likes */
            return *why = "a record stalled", false;
        }
        ssize_t n = read(conn, at, length);
        if (n == 0) return *why = "closed by the app", false;
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n < 0) return *why = strerror(errno), false;
        at += n;
        length -= (size_t)n;
        *why = "";   /* inside a record now: a stall is an error */
    }
    return true;
}

/* A record's struct from its bytes: the fields that came, the rest zero. */
#define UXCAM_TAKE(target, bytes, length) \
    (memset(&(target), 0, sizeof(target)), memcpy(&(target), (bytes), (length) < sizeof(target) ? (length) : sizeof(target)))

static inline const char *uxcam_session(struct uxcam_link *link, int listener, int conn) {
    const char *why = NULL;
    bool greeted = false;
    for (;;) {
        struct uxcam_header header;
        why = greeted ? NULL : "";   /* the HELLO must come within the stall time; later records whenever */
        if (!uxcam_read(listener, conn, &header, sizeof header, &why)) return why;
        if (header.length > UXCAM_MAX_RECORD) return "a record is too long";
        if (header.length > link->body_room) {
            free(link->body);
            link->body_room = header.length < 4096 ? 4096 : header.length;
            link->body = malloc(link->body_room);
            if (!link->body) return link->body_room = 0, "out of memory";
        }
        why = "";
        if (header.length && !uxcam_read(listener, conn, link->body, header.length, &why)) return why;
        if (!greeted) {
            struct uxcam_hello app;
            UXCAM_TAKE(app, link->body, header.length);
            if (header.type != UXCAM_HELLO || app.magic != UXCAM_MAGIC) return "not the app's hello";
            struct uxcam_hello mine = {.magic = UXCAM_MAGIC, .version = UXCAM_VERSION, .codecs = UXCAM_NV12};
            pthread_mutex_lock(&link->lock);
            bool sent = uxcam_send(conn, UXCAM_HELLO, &mine, sizeof mine);
            if (sent && link->wanted) sent = uxcam_send(conn, UXCAM_OPEN, &link->asked, sizeof link->asked);
            if (sent) link->conn = conn;   /* from here uxcam_link_want writes too */
            pthread_mutex_unlock(&link->lock);
            if (!sent) return "the hello did not go";
            greeted = true;
            if (link->session) link->session(link->context, &app, NULL);
        } else if (header.type == UXCAM_FORMAT) {
            struct uxcam_format format;
            UXCAM_TAKE(format, link->body, header.length);
            if (link->format) link->format(link->context, &format);
        } else if (header.type == UXCAM_FRAME) {
            struct uxcam_frame frame;
            if (header.length < sizeof frame) return "a frame is too short";
            memcpy(&frame, link->body, sizeof frame);
            if (link->frame) link->frame(link->context, &frame, link->body + sizeof frame, header.length - sizeof frame);
        }   /* anything else: a newer app's record, skipped */
    }
}

/* Listens and serves one session after another. Returns only when it cannot listen (errno says why). */
static inline void uxcam_link_run(struct uxcam_link *link) {
    int listener = uxcam_listen(link->port);
    if (listener < 0) return;
    for (;;) {
        int conn = accept(listener, NULL, NULL);
        if (conn < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            usleep(100000);
            continue;
        }
        int one = 1;
        setsockopt(conn, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        fcntl(conn, F_SETFD, FD_CLOEXEC);
        const char *why = uxcam_session(link, listener, conn);
        pthread_mutex_lock(&link->lock);
        bool began = link->conn == conn;
        link->conn = -1;
        pthread_mutex_unlock(&link->lock);
        close(conn);
        if (link->session && (began || *why)) link->session(link->context, NULL, why);
    }
}

#endif
