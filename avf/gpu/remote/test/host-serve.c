/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The app's side of the host test (run-host-test.sh): stands in for RemoteGpu.java. It connects to the guest stub's TCP loopback port
 * (nmb-remote.c built with -DDDGPU_TCP) as the app connects to the guest's vsock port, gives libddgpu.so's serve() the socket and a
 * pretend overlay surface, and prints the session summary. Usage: host-serve PORT [SESSIONS=1]
 * HOST_SERVE_RESURFACE=N (WS2 part 1, run-metal-host-test.sh's ws2): once the display has been shown N times, the surface goes and a
 * new one comes (the screen off and on again), with its pixels cleared, and the new one must show the display's last frame at once.
 * HOST_SERVE_SURFACE_LATE=1: there is no surface until the display's first presentation has come (the app's screen off when the guest
 * begins to show): the surface given then must show the display's last frame at once.
 * HOST_SERVE_FILES=DIR (WS2 part 3, run-metal-host-test.sh's ws2 trace): the app's files directory as RemoteGpu.java gives it: the
 * log goes to DIR/gpuserver.txt too, and DIR/ddgpu-trace.txt is read.
 * At the end it prints the centre pixel of each frame posted (the first 32), in order (WS2 part 4's ws2 split).
 * HOST_SERVE_DARK=N (WS2 part 5, the screen off from the start): no surface until the display has been presented N times (read off
 * snapDisplay's line); then the display's last frame is written to HOST_SERVE_SNAP (a BMP, snapDisplay) while there is still no
 * surface, and the surface given then must show the same frame at once: the last presented, not an earlier one.
 * HOST_SERVE_POOL=FIRST-LAST (the apps' Metal device, gpu-app-renderer.md "The apps' Metal device"): as RemoteGpu.java's pool, a thread per
 * port of the pool connects to it (every 100 ms until something listens) and serves a session there, next to PORT's sessions and at
 * the same time, until HOST_SERVE_POOL_SESSIONS sessions (default 1) have ended on the pool's ports together, or 60 s; each prints
 * "host-serve: pool port P: ", the session's summary and displaySize() then (PORT's session's display, which a pool session's end
 * must leave as it was). The pool's sessions get no surface of their own: the overlay is PORT's. */
#include <arpa/inet.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <android/native_window_jni.h>

/* ---- what the JVM would give ---- */

static const char *get_chars(JNIEnv *env, jstring s, jboolean *copy) {
    (void)env;
    if (copy) *copy = 0;
    return s;
}
static void release_chars(JNIEnv *env, jstring s, const char *chars) { (void)env, (void)s, (void)chars; }
static jstring new_string(JNIEnv *env, const char *text) {
    (void)env;
    return strdup(text);
}
static const struct JNINativeInterface_ functions = {get_chars, release_chars, new_string};

JNIEXPORT jstring JNICALL Java_dev_darwindroid_app_RemoteGpu_serve(JNIEnv *, jclass, jint, jstring, jstring);
JNIEXPORT void JNICALL Java_dev_darwindroid_app_RemoteGpu_setSurface(JNIEnv *, jclass, jobject);
JNIEXPORT jint JNICALL Java_dev_darwindroid_app_RemoteGpu_displaySize(JNIEnv *, jclass);
JNIEXPORT jstring JNICALL Java_dev_darwindroid_app_RemoteGpu_snapDisplay(JNIEnv *, jclass, jstring);

/* ---- a pretend overlay ----
 * Its buffer belongs to the app from ANativeWindow_lock to ANativeWindow_unlockAndPost, as a real window's dequeued buffer does: mu is
 * held in between, and the test's threads read the pixels under it. posted counts the posts made on the calling thread (setSurface
 * shows the display's last frame on the caller's thread). */

struct ANativeWindow {
    pthread_mutex_t mu;
    int32_t width, height, format;
    uint32_t *pixels;
    _Atomic unsigned posts;
    uint32_t centres[32];   /* each post's centre pixel, the first 32 (under mu) */
};
static struct ANativeWindow overlay = {.mu = PTHREAD_MUTEX_INITIALIZER};
static _Thread_local unsigned posted;
static JNIEnv env = &functions;

ANativeWindow *ANativeWindow_fromSurface(JNIEnv *env, jobject surface) {
    (void)env, (void)surface;
    return &overlay;
}
void ANativeWindow_release(ANativeWindow *w) { (void)w; }
int32_t ANativeWindow_setBuffersGeometry(ANativeWindow *w, int32_t width, int32_t height, int32_t format) {
    pthread_mutex_lock(&w->mu);
    free(w->pixels);
    w->width = width, w->height = height, w->format = format;
    w->pixels = calloc((size_t)width * (size_t)height, 4);
    pthread_mutex_unlock(&w->mu);
    return 0;
}
int32_t ANativeWindow_lock(ANativeWindow *w, ANativeWindow_Buffer *out, ARect *dirty) {
    (void)dirty;
    pthread_mutex_lock(&w->mu);
    if (!w->pixels) {
        pthread_mutex_unlock(&w->mu);
        return -1;
    }
    *out = (ANativeWindow_Buffer){.width = w->width, .height = w->height, .stride = w->width, .format = WINDOW_FORMAT_RGBA_8888, .bits = w->pixels};
    return 0;
}
int32_t ANativeWindow_unlockAndPost(ANativeWindow *w) {
    if (w->posts < 32) w->centres[w->posts] = w->pixels[(w->height / 2) * w->width + w->width / 2];
    w->posts++;
    posted++;
    pthread_mutex_unlock(&w->mu);
    return 0;
}

static uint32_t centre(void) {
    pthread_mutex_lock(&overlay.mu);
    const uint32_t p = overlay.pixels ? overlay.pixels[(overlay.height / 2) * overlay.width + overlay.width / 2] : 0;
    pthread_mutex_unlock(&overlay.mu);
    return p;
}

/* HOST_SERVE_RESURFACE: the screen off and on again, once the display was shown that many times (see the top). */
static void *resurface(void *arg) {
    const unsigned after = (unsigned)(uintptr_t)arg;
    for (int i = 0; i < 6000; i++) {   /* 60 s */
        if (Java_dev_darwindroid_app_RemoteGpu_displaySize(&env, NULL) && overlay.posts >= after) {
            const jint size = Java_dev_darwindroid_app_RemoteGpu_displaySize(&env, NULL);
            const uint32_t before = centre();
            Java_dev_darwindroid_app_RemoteGpu_setSurface(&env, NULL, NULL);
            pthread_mutex_lock(&overlay.mu);
            if (overlay.pixels) memset(overlay.pixels, 0, (size_t)overlay.width * (size_t)overlay.height * 4);
            pthread_mutex_unlock(&overlay.mu);
            const unsigned posts = posted;
            Java_dev_darwindroid_app_RemoteGpu_setSurface(&env, NULL, (jobject)&overlay);
            const uint32_t now = centre();
            printf("host-serve: resurface: the display %dx%d, the new surface %s (centre pixel RGBA %08x, before %08x)\n", size >> 16,
                   size & 0xffff, posted == posts + 1 && now == before && now ? "showed the last frame at once" : "showed NOTHING",
                   __builtin_bswap32(now), __builtin_bswap32(before));
            fflush(stdout);
            return NULL;
        }
        nanosleep(&(struct timespec){0, 10000000}, NULL);
    }
    printf("host-serve: resurface: the display was not shown %u times\n", after);
    return NULL;
}

/* HOST_SERVE_SURFACE_LATE: the surface once the display has been presented without one (see the top). */
static void *late_surface(void *arg) {
    (void)arg;
    for (int i = 0; i < 6000; i++) {   /* 60 s */
        if (Java_dev_darwindroid_app_RemoteGpu_displaySize(&env, NULL)) {
            Java_dev_darwindroid_app_RemoteGpu_setSurface(&env, NULL, (jobject)&overlay);
            const uint32_t now = centre();
            printf("host-serve: late surface: given after the display's first presentation, it %s (centre pixel RGBA %08x)\n",
                   posted == 1 && now ? "showed the last frame at once" : "showed NOTHING", __builtin_bswap32(now));
            fflush(stdout);
            return NULL;
        }
        nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    printf("host-serve: late surface: the display was never presented\n");
    return NULL;
}

/* The centre pixel of a BMP snapDisplay wrote (24 bits, top-down), as RGBX in memory (as the overlay's), or 0. */
static uint32_t bmp_centre(const char *path) {
    FILE *f = fopen(path, "rb");
    uint8_t header[54];
    uint32_t pixel = 0;
    if (f && fread(header, 1, sizeof header, f) == sizeof header && header[0] == 'B' && header[1] == 'M') {
        int32_t w, h;
        memcpy(&w, header + 18, 4), memcpy(&h, header + 22, 4);
        if (h < 0) h = -h;
        const long stride = (w * 3 + 3) & ~3, at = 54 + (long)(h / 2) * stride + (long)(w / 2) * 3;
        uint8_t bgr[3];
        if (w > 0 && !fseek(f, at, SEEK_SET) && fread(bgr, 1, 3, f) == 3)
            pixel = (uint32_t)bgr[2] | (uint32_t)bgr[1] << 8 | (uint32_t)bgr[0] << 16 | 0xffu << 24;
    }
    if (f) fclose(f);
    return pixel;
}

/* HOST_SERVE_DARK: the surface once the display has been presented N times, after a snapshot without one (see the top). */
static void *dark(void *arg) {
    const unsigned want = (unsigned)(uintptr_t)arg;
    const char *snap = getenv("HOST_SERVE_SNAP");
    for (int i = 0; i < 6000; i++) {   /* 60 s */
        jstring line = Java_dev_darwindroid_app_RemoteGpu_snapDisplay(&env, NULL, NULL);
        const char *at = strstr((const char *)line, ": presentation ");
        const unsigned presented = at ? (unsigned)strtoul(at + 15, NULL, 10) : 0;
        free(line);
        if (presented >= want) {
            line = Java_dev_darwindroid_app_RemoteGpu_snapDisplay(&env, NULL, (jstring)snap);
            printf("host-serve: dark: %s\n", (const char *)line);
            free(line);
            const uint32_t snapped = bmp_centre(snap);
            Java_dev_darwindroid_app_RemoteGpu_setSurface(&env, NULL, (jobject)&overlay);
            const uint32_t now = centre();
            printf("host-serve: dark: the surface given after presentation %u %s (centre pixel RGBA %08x, the snapshot's %08x)\n", presented,
                   posted == 1 && now && (now | 0xff000000u) == snapped ? "showed the snapshot's frame at once" : "showed ANOTHER frame",
                   __builtin_bswap32(now), __builtin_bswap32(snapped));
            fflush(stdout);
            return NULL;
        }
        nanosleep(&(struct timespec){0, 2000000}, NULL);
    }
    printf("host-serve: dark: the display was not presented %u times\n", want);
    return NULL;
}

/* ---- the pool (HOST_SERVE_POOL) ---- */

static _Atomic int pool_served, pool_wanted;

/* A connection to the guest's loopback port, trying every 100 ms up to `tries` times (and, for the pool, while fewer than `wanted`
 * sessions have ended on its ports); -1 without one. */
static int connect_port(int port, int tries, _Atomic int *served, int wanted) {
    for (int i = 0; i < tries && (!served || *served < wanted); i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        if (connect(fd, (struct sockaddr *)&address, sizeof address) == 0) {
            int yes = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
            return fd;
        }
        close(fd);
        nanosleep(&(struct timespec){0, 100000000}, NULL);
    }
    return -1;
}

struct pool_port { pthread_t thread; int port; const char *log; };

static void *pool_main(void *arg) {
    const struct pool_port *p = arg;
    while (pool_served < pool_wanted) {
        const int fd = connect_port(p->port, 600, &pool_served, pool_wanted);
        if (fd < 0) break;
        jstring summary = Java_dev_darwindroid_app_RemoteGpu_serve(&env, NULL, fd, NULL, (jstring)p->log);
        close(fd);
        printf("host-serve: pool port %d: %s; the display then %#x\n", p->port, (const char *)summary,
               (unsigned)Java_dev_darwindroid_app_RemoteGpu_displaySize(&env, NULL));
        fflush(stdout);
        free(summary);
        pool_served++;
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: host-serve PORT [SESSIONS]\n");
        return 2;
    }
    int port = atoi(argv[1]), sessions = argc > 2 ? atoi(argv[2]) : 1;
    const char *late = getenv("HOST_SERVE_SURFACE_LATE"), *darkness = getenv("HOST_SERVE_DARK");
    pthread_t later;
    const bool lately = late && *late == '1' && !pthread_create(&later, NULL, late_surface, NULL);
    const bool darkly = !lately && darkness && atoi(darkness) > 0 && getenv("HOST_SERVE_SNAP") &&
                        !pthread_create(&later, NULL, dark, (void *)(uintptr_t)atoi(darkness));
    if (!lately && !darkly) Java_dev_darwindroid_app_RemoteGpu_setSurface(&env, NULL, (jobject)&overlay);
    const char *again = getenv("HOST_SERVE_RESURFACE");
    pthread_t resurfacer;
    const bool resurfacing = again && atoi(again) > 0 && !pthread_create(&resurfacer, NULL, resurface, (void *)(uintptr_t)atoi(again));
    const char *files = getenv("HOST_SERVE_FILES");
    char log_path[1024];
    if (files) snprintf(log_path, sizeof log_path, "%s/gpuserver.txt", files);
    const char *pool = getenv("HOST_SERVE_POOL"), *pool_sessions = getenv("HOST_SERVE_POOL_SESSIONS");
    struct pool_port ports[16];
    int pooled = 0;
    if (pool && *pool) {
        char *end = NULL;
        const int first = (int)strtol(pool, &end, 10), last = end && *end == '-' ? (int)strtol(end + 1, NULL, 10) : first;
        pool_wanted = pool_sessions && atoi(pool_sessions) > 0 ? atoi(pool_sessions) : 1;
        for (int p = first; p <= last && pooled < 16; p++) {
            ports[pooled] = (struct pool_port){.port = p, .log = files ? log_path : NULL};
            if (!pthread_create(&ports[pooled].thread, NULL, pool_main, &ports[pooled])) pooled++;
        }
    }
    for (int s = 0; s < sessions; s++) {
        const int fd = connect_port(port, 600, NULL, 0);   /* the guest listens; retry as RemoteGpu.java does */
        if (fd < 0) {
            fprintf(stderr, "host-serve: nothing listens on port %d\n", port);
            return 1;
        }
        jstring summary = Java_dev_darwindroid_app_RemoteGpu_serve(&env, NULL, fd, NULL, files ? (jstring)log_path : NULL);
        close(fd);
        printf("host-serve: %s\n", (const char *)summary);
        free(summary);
    }
    for (int i = 0; i < pooled; i++) pthread_join(ports[i].thread, NULL);
    if (pooled) printf("host-serve: pool: %d sessions on ports %s\n", (int)pool_served, pool);
    if (resurfacing) pthread_join(resurfacer, NULL);
    if (lately || darkly) pthread_join(later, NULL);
    /* the last frame the overlay showed: its centre pixel, RGBA; and its format (1 RGBA, 2 RGBX: the display) */
    if (overlay.pixels) {
        uint32_t p = centre();
        printf("host-serve: %u frames posted, %dx%d format %d, centre pixel RGBA %02x %02x %02x %02x\n", overlay.posts, overlay.width,
               overlay.height, overlay.format, p & 0xff, (p >> 8) & 0xff, (p >> 16) & 0xff, p >> 24);
        printf("host-serve: centre pixels posted, RGBA:");
        for (unsigned i = 0; i < overlay.posts && i < 32; i++) printf(" %08x", __builtin_bswap32(overlay.centres[i]));
        printf("\n");
    }
    printf("host-serve: display size after the sessions %#x\n", (unsigned)Java_dev_darwindroid_app_RemoteGpu_displaySize(&env, NULL));
    return 0;
}
