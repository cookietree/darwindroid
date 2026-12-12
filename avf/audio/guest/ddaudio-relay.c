/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddaudio-relay: the vsock end of the guest's sound for a sandboxed DarwinDroidAudio plug-in (avf/docs/reports/audio-bluetooth.md).
 *
 * The plug-in runs inside coreaudiod's driver host. Where that host's sandbox refuses AF_VSOCK (EPERM: the sandbox's system-socket
 * operation; kernel patch 0005 exempts only _windowserver), the plug-in connects here over TCP on 127.0.0.1 instead (its Info.plist
 * asks for network access), and this root daemon, which no sandbox holds, does the vsock part:
 *
 *   1. accept the plug-in on 127.0.0.1:PORT (only then listen on vsock, so a plug-in that has vsock itself is never in the way);
 *   2. keep what the plug-in sends first (its HELLO) and listen on vsock PORT for the app (the app connects every second or so);
 *   3. pipe both ways until either side closes, then close both: the plug-in reconnects and the app connects again, a new session.
 *
 * It parses nothing: the bytes are the plug-in's records (../ddaudio-wire.h). Lines go to stderr (the console's "fd2:" lines).
 * launchd starts it from /Library/LaunchDaemons/dev.darwindroid.audio-relay.plist (avf/audio/stage-guest.py).
 *
 *   ddaudio-relay [-p PORT]          PORT for both sides, default 5200
 *
 * Built with -DDDAUDIO_TCP for the Mac's host test: the "vsock" side is TCP on 127.0.0.1, port -v. */
#include <arpa/inet.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifndef DDAUDIO_TCP
#include <sys/vsock.h>
#endif
#include "../ddaudio-wire.h"

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    fprintf(stderr, "ddaudio-relay: ");
    vfprintf(stderr, format, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static void realtime(void) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double per_ms = 1e6 * tb.denom / tb.numer;
    thread_time_constraint_policy_data_t policy = {
        .period = (uint32_t)(10 * per_ms), .computation = (uint32_t)(1 * per_ms), .constraint = (uint32_t)(5 * per_ms),
        .preemptible = 1,
    };
    thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&policy,
                      THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

static int listen_loopback(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_len = sizeof a, .sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 1) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

static int listen_app(int port) {
#ifdef DDAUDIO_TCP
    return listen_loopback(port);
#else
    int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_vm a = {.svm_len = sizeof a, .svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_ANY, .svm_port = (unsigned)port};
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 1) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
#endif
}

static bool send_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        ssize_t w = send(fd, p, n, 0);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}

/* Waits for the app while holding what the plug-in sends; -1 when the plug-in goes first. */
static int wait_for_app(int plugin, int listener, uint8_t *held, size_t capacity, size_t *have) {
    for (;;) {
        struct pollfd p[2] = {{listener, POLLIN, 0}, {plugin, POLLIN, 0}};
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (p[1].revents) {
            ssize_t n = recv(plugin, held + *have, capacity - *have, 0);
            if (n <= 0) return -1;   /* closed (or more than a HELLO before any app: not the plug-in's protocol) */
            *have += (size_t)n;
            if (*have == capacity) return -1;
        }
        if (p[0].revents) {
            int app = accept(listener, NULL, NULL);
            if (app >= 0) return app;
            if (errno != EINTR && errno != ECONNABORTED) return -1;
        }
    }
}

/* Both directions until one side closes; returns the bytes sent to the app. */
static uint64_t pipe_both(int plugin, int app) {
    static uint8_t buffer[64 * 1024];
    uint64_t to_app = 0;
    for (;;) {
        struct pollfd p[2] = {{plugin, POLLIN, 0}, {app, POLLIN, 0}};
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR) continue;
            return to_app;
        }
        for (int i = 0; i < 2; i++) {
            if (!p[i].revents) continue;
            ssize_t n = recv(p[i].fd, buffer, sizeof buffer, 0);
            if (n <= 0 || !send_all(p[1 - i].fd, buffer, (size_t)n)) return to_app;
            if (i == 0) to_app += (uint64_t)n;
        }
    }
}

int main(int argc, char **argv) {
    int port = UXA_PORT, app_port = 0, c;
    while ((c = getopt(argc, argv, "p:v:")) != -1) {
        if (c == 'p') port = atoi(optarg);
        else if (c == 'v') app_port = atoi(optarg);
        else {
            fprintf(stderr, "usage: ddaudio-relay [-p PORT]\n");
            return 2;
        }
    }
    if (!app_port) app_port = port;
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stderr, NULL, _IOLBF, 0);
    realtime();
    int local = listen_loopback(port);
    if (local < 0) {
        say("cannot listen on 127.0.0.1:%d: %s", port, strerror(errno));
        return 1;
    }
#ifdef DDAUDIO_TCP
    say("waiting for the plug-in on 127.0.0.1:%d (the app's side: TCP port %d, host test)", port, app_port);
#else
    say("waiting for the plug-in on 127.0.0.1:%d (the app's side: vsock port %d)", port, app_port);
#endif
    for (unsigned long sessions = 1;; sessions++) {
        int plugin = accept(local, NULL, NULL);
        if (plugin < 0) {
            if (errno != EINTR && errno != ECONNABORTED) sleep(1);
            continue;
        }
        int one = 1;
        setsockopt(plugin, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        setsockopt(plugin, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        int listener = listen_app(app_port);
        if (listener < 0) {
            say("cannot listen on the app's port %d: %s", app_port, strerror(errno));
            close(plugin);
            sleep(1);
            continue;
        }
        uint8_t held[4096];
        size_t have = 0;
        say("session %lu: plug-in connected, waiting for the app", sessions);
        int app = wait_for_app(plugin, listener, held, sizeof held, &have);
        close(listener);
        if (app < 0) {
            say("session %lu: the plug-in left before the app came", sessions);
            close(plugin);
            continue;
        }
        setsockopt(app, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        time_t t0 = time(NULL);
        say("session %lu: app connected", sessions);
        uint64_t bytes = send_all(app, held, have) ? have + pipe_both(plugin, app) : 0;
        say("session %lu: ended after %ld s, %llu bytes to the app", sessions, (long)(time(NULL) - t0), (unsigned long long)bytes);
        close(app);
        close(plugin);
    }
}
