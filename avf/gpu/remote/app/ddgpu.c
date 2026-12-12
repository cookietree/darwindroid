/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* libddgpu.so: the app half of the remote GPU (phase 1a, avf/docs/reports/gpu-app-renderer.md). The DarwinDroid app (RemoteGpu.java,
 * intent extra gpuserver=PORT) connects to the guest's AF_VSOCK port and hands the socket to serve(); this library reads the records
 * of ../ddgpu-wire.h that the guest's nmb-remote.c writes and runs each on the real bridge, libnmb.so, in stream order.
 *
 * - Three kinds of thread per session: a reader that takes every record off the socket at once (so the guest never stalls on a
 *   full socket) and handles UG_ACK itself; the executor, the one thread that calls the bridge for records and owns the session's
 *   object table; and the bridge's own threads, which run command buffer completions (write-back, UG_CB_DONE).
 * - Every write to the socket goes through send_rec: one record at a time, at most `chunk` bytes per write and at most `window`
 *   bytes the guest has not acknowledged (UG_ACK), as the guest asked in UG_HELLO.
 * - Each session opens a device of its own at its HELLO and releases it at its end, after its command buffers complete and its
 *   objects are released (WS2 part 5: gp38's app died in the Mali driver about 90 ms into the session after a WindowServer restart,
 *   ending a command buffer of the runtime's own on the device the first session had used; see "a device a session"). A session
 *   whose command buffers never complete keeps its objects and its device.
 * - Sessions may run at once (the apps' Metal device, gpu-app-renderer.md "The apps' Metal device": WindowServer's on port 5100 and an app
 *   process's on each port of the pool, 5101-5104, RemoteGpu.java), each with its threads, objects and device. The display and the
 *   overlay belong to the session that marks a framebuffer first (WindowServer's) until it ends: another session's framebuffers are
 *   refused as the display and its UG_PRESENT draws nothing (status 3). Log lines of sessions at once interleave; each session's
 *   first and last lines name its process.
 * - No shared memory: the bytes of a shared buffer are copied both ways (UG_BUFFER_WRITE in, UG_BUFFER_DATA out); a buffer keeps a
 *   shadow of what the guest has, so only changed pages travel. A buffer the guest keeps in the app (UG_OBJECT_KEEP) is not written
 *   back: what the GPU writes into it stays here for the GPU's next reads.
 * - UG_CB_DONE says where the command buffer's time went (struct ug_cb_split: waiting for the executor, the bridge's commit, the run,
 *   the write-back) and what the write-back compared and sent.
 * - A command buffer's write-back compares only what its commands may write (WS1 part 9, see "what a command buffer writes"): gp19's
 *   write-back took 33-130 ms a command buffer comparing about 11 MiB, most of it buffers the GPU only read (the window surfaces the
 *   compositor samples, the framebuffer it does not render into). UG_OBJECT_WRITE_BACK chooses otherwise.
 * - UG_PRESENT reads the texture back and copies it into the overlay's ANativeWindow (setSurface), swapping B and R, unless another
 *   session shows the display there.
 * - WS2 part 1, the display shown by the app ("the display"): the guest marks the display's framebuffers (UG_OBJECT_DISPLAY); they
 *   are not written back, and at each of the guest's presentations (UG_DISPLAY_PRESENT) the one the GPU wrote last is copied from
 *   its bytes into the same overlay surface, which RemoteGpu.java then lays over the VM's screen (displaySize).
 * - WS2 part 2, "the GPU's copy": the command buffer that renders into a framebuffer copies its render target's texels into a
 *   buffer of the app's as its last command (added at its commit), and the presentation copies that into the surface; the
 *   framebuffer's own bytes, read on the CPU as part 1 did, are compared with it and any difference counted and logged (gp35's drag
 *   showed every other frame without the layers drawn last).
 * - WS2 part 3, "the trace": a file ddgpu-trace.txt next to the log (the app's files directory) has the command buffers of a burst
 *   of presentations logged encoder by encoder, their render targets dumped after each pass, and the runtime's switches set; a
 *   texture over a display framebuffer's bytes other than its render target is always logged (gp36's flicker).
 * - WS2 part 4, "the held presentation": CoreAnimation commits and waits in the middle of a frame at every 64th render target
 *   (gp37's 63 + 20 render passes into one framebuffer), and the guest presents at every such wait; a presentation after that many
 *   render passes is held until the next framebuffer pass says whether the frame went on in the same framebuffer (dropped) or not
 *   (shown then, or after a quiet while). See "the held presentation".
 * - WS2 part 5, the screen off and on: the overlay's surface goes when the activity stops (setSurface(NULL)) and the guest's
 *   presentations go on, answered without a surface, while the framebuffer each would have shown is remembered; a new surface shows
 *   the last of them at once. Both are logged, and snapDisplay writes that frame to a file (the screen may be off).
 * - The bridge's Turnip hook setters are never called. */
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <jni.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include "NativeMetalObjects.h"
#include "ddgpu-wire.h"
#include "ddgpu-xr.h"

/* WS1 part 10: licensed-bridge-0005's calls, weak so the app still runs on a libnmb without them, with the uncached Shared memory
 * as before ("shared buffers in host-cached memory"). */
#pragma weak nmb_buffer_new_cached
#pragma weak nmb_buffer_host_cached
#pragma weak nmb_buffer_flush
#pragma weak nmb_buffer_invalidate
#pragma weak nmb_device_memory_report
#pragma weak nmb_device_runtime_metrics   /* the trace's (WS2 part 3): runtime v2's counters, with SHENG_DIAG=1 */
#pragma weak nmb_device_runtime_metrics_v3   /* and the phase-1 observations, with SHENG_PHASE1_OBS=1 */

_Static_assert(sizeof(struct NmbTextureDescriptor) == sizeof(((struct ug_texture_on_buffer *)0)->desc), "the wire's texture descriptor");

#define TAG "DarwinDroidGpu"

/* ---- log ---- */

static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE *log_file;

static void logf_(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *format, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, TAG, "gpuserver: %s", line);
    pthread_mutex_lock(&log_mu);
    if (log_file) {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        fprintf(log_file, "%02d:%02d:%02d %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, line);
        fflush(log_file);
    }
    pthread_mutex_unlock(&log_mu);
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
/* How long the tablet has been suspended since it booted: CLOCK_BOOTTIME runs through a suspend and CLOCK_MONOTONIC does not. With
 * its screen off and no wake lock Android suspends the whole SoC between wakeups, which freezes the app, crosvm and the VM, while
 * the guest's clock (the always-on system counter) keeps going: the guest then sees a call that spans a suspend take that long.
 * The two clocks are read one after the other, so their difference also carries the time between the reads, which a preemption
 * can make large; BOOTTIME is read between two MONOTONIC reads and compared with their middle, which leaves only the error of the
 * rounding. Signed: two values a session apart can still differ by a few microseconds either way (one M3 session's unsigned
 * difference wrapped to 18446744073709.6 s), and asleep_since clamps that at 0. 0 where there is no CLOCK_BOOTTIME (the Mac host
 * test). */
static int64_t asleep_us(void) {
#ifdef CLOCK_BOOTTIME
#define ts_us(t) ((int64_t)(t)->tv_sec * 1000000 + (t)->tv_nsec / 1000)
    struct timespec m0, b, m1;
    clock_gettime(CLOCK_MONOTONIC, &m0);
    clock_gettime(CLOCK_BOOTTIME, &b);
    clock_gettime(CLOCK_MONOTONIC, &m1);
    return ts_us(&b) - (ts_us(&m0) + ts_us(&m1)) / 2;
#undef ts_us
#else
    return 0;
#endif
}
/* Suspended time since a earlier asleep_us(), never negative. */
static uint64_t asleep_since(int64_t then) {
    const int64_t us = asleep_us() - then;
    return us > 0 ? (uint64_t)us : 0;
}
static void deadline_after(struct timespec *ts, uint32_t ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    uint64_t ns = (uint64_t)ts->tv_nsec + (uint64_t)(ms % 1000u) * 1000000u;
    ts->tv_sec += ms / 1000u + (time_t)(ns / 1000000000u);
    ts->tv_nsec = (long)(ns % 1000000000u);
}

/* ---- the devices (one a session) and the overlay ---- */

/* A device a session (WS2 part 5). Until gp38 the first HELLO opened the process's one device and every later session used it: a
 * restarted WindowServer's session ran on the runtime state the killed one left (its idle command pools, staging region, upload
 * recording, queues' FIFOs), and gp38's second session died about 90 ms in, on the runtime's submit thread, in vkEndCommandBuffer of
 * the command buffer of the runtime's upload recording (the Mali driver read a null pointer). gp37 had made the same restart without
 * it. Whatever the runtime kept, a device opened for the session has none of it; the open takes about 80 ms on the tablet (gp38: 77.8
 * ms) and its shaders and pipelines come from the cache directory, which outlives it. Sessions at once (an app's next to
 * WindowServer's, phase 1c) then share no runtime state either. device_mu: the HELLO's open, the environment set before it, and the
 * session count. */
static pthread_mutex_t device_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t sessions, devices_open;
/* device=shared in ddgpu-trace.txt: the way before WS2 part 5, one device for the process, opened by the first such session and kept
 * (in case a device's release misbehaves on a driver: then no rebuild is needed to go back). */
static NmbDevice *shared_device;

static pthread_mutex_t surface_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t surface_cv = PTHREAD_COND_INITIALIZER;
static ANativeWindow *window;
static int window_width, window_height, window_format;
/* The display (WS2 part 1): the framebuffer the surface shows or would show (the last presented, also while there was no surface),
 * referenced, and whether that was from the GPU's copy of it (WS2 part 2), under surface_mu, so a new surface (the screen on again)
 * shows it at once; and its size for RemoteGpu.java (width << 16 | height, 0 while no session shows the display). */
struct obj;
struct display_check;
static struct obj *display_last;
static bool display_last_copied;
static _Atomic uint32_t display_size;
/* WS2 part 5 (the screen off and on), under surface_mu: the presentation that showed display_last (or would have, with no surface);
 * when the surface went away (0 while there is one, or before any went) and the presentations answered without one since then. */
static uint64_t display_last_presentation, surface_gone_us, surface_gone_presentations;
/* The session that shows the display (apps' sessions, gpu-app-renderer.md "The apps' Metal device"): the first to mark a framebuffer
 * (WindowServer's), until it ends, under surface_mu. The overlay and the display are its alone: another session's framebuffers are
 * refused as the display (written back as before) and its UG_PRESENT draws nothing while there is one; NULL while none shows it. */
struct conn;
static const struct conn *display_owner;
static int32_t display_show_locked(struct obj *b, bool from_copy, struct ug_presented *out, struct display_check *check);
static void display_surface_back_locked(void);

JNIEXPORT void JNICALL Java_dev_darwindroid_app_RemoteGpu_setSurface(JNIEnv *env, jclass cls, jobject surface) {
    (void)cls;
    ANativeWindow *next = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    pthread_mutex_lock(&surface_mu);   /* waits for a post in progress */
    const bool had = window != NULL;
    if (window) ANativeWindow_release(window);
    window = next;
    window_width = window_height = window_format = 0;
    if (window) {   /* the display's last frame on the new surface, before the guest's next presentation */
        display_surface_back_locked();
    } else if (had) {
        surface_gone_us = now_us(), surface_gone_presentations = 0;
        if (atomic_load(&display_size))
            logf_("display: the overlay's surface went away (the screen off, or the activity stopped) after presentation %" PRIu64 "; "
                  "the guest's presentations are answered without a surface until one comes back", display_last_presentation);
    }
    pthread_cond_broadcast(&surface_cv);
    pthread_mutex_unlock(&surface_mu);
}

/* The display's size while a session shows it (width << 16 | height), else 0: RemoteGpu.java lays the overlay over the VM's screen
 * while it is not 0. */
JNIEXPORT jint JNICALL Java_dev_darwindroid_app_RemoteGpu_displaySize(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return (jint)atomic_load(&display_size);
}

/* ---- libnmb's cache ---- */

/* Regular files and their bytes under a directory, at most 8 levels down; fd is the directory's, which this closes. */
static void dir_usage(int fd, int depth, uint64_t *files, uint64_t *bytes) {
    DIR *d = fdopendir(fd);
    if (!d) {
        close(fd);
        return;
    }
    for (struct dirent *e; (e = readdir(d));) {
        struct stat st;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
        if (S_ISREG(st.st_mode)) {
            (*files)++;
            *bytes += (uint64_t)st.st_size;
        } else if (S_ISDIR(st.st_mode) && depth < 8) {
            int sub = openat(dirfd(d), e->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (sub >= 0) dir_usage(sub, depth + 1, files, bytes);
        }
    }
    closedir(d);
}
/* The cache directory's files and bytes: the device's lowered functions and pipeline cache (metal2vulkan's cache directory). */
static void cache_usage(const char *cache_path, uint64_t *files, uint64_t *bytes) {
    *files = *bytes = 0;
    int fd = cache_path[0] ? open(cache_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    if (fd >= 0) dir_usage(fd, 0, files, bytes);
}

/* At a session's end: libnmb's cache, from the session's device (its counters since it opened). nmb_device_shader_cache_stats is the runtime-v1 query, which this libnmb
 * (runtime v2) always answers false ("runtime-v1 statistics schema is unavailable"): that is why WS1 part 3's tablet log had no such
 * line. Runtime v2 counts the same things all the time (translations, those read from the cache directory, pipelines made and their
 * time, cache bytes written and writes dropped), but nmb_device_runtime_metrics gives them only where the app's environment has
 * SHENG_DIAG=1, which also turns on the runtime's stage ring and allocation sites. So the line has those counters where libnmb gives
 * any, and always the cache directory's size now and when the device opened: a directory that was full at the open and did not grow
 * served the session from the cache. (The census's own per-frame line is the other witness: its pipelines' round trips, a few ms each
 * from the cache against seconds for a compile.) */
static void log_shader_cache(NmbDevice *device, const char *cache_path, uint64_t files_at_open, uint64_t bytes_at_open) {
    struct NmbShaderCacheStats stats;
    uint64_t m[32] = {0}, files, bytes;
    char counters[320];
    cache_usage(cache_path, &files, &bytes);
    if (nmb_device_shader_cache_stats(device, &stats)) {
        snprintf(counters, sizeof counters, "%" PRIu64 " hits, %" PRIu64 " misses, %" PRIu64 " writes; driver pipelines %" PRIu64 " hits, %"
                 PRIu64 " misses, %" PRIu64 " saves", stats.hits, stats.misses, stats.writes, stats.driver_hits, stats.driver_misses,
                 stats.driver_saves);
    } else if (nmb_device_runtime_metrics(device, m) && m[0] >= 2) {
        /* runtime-v2 words: 10 pipelines, 11 their ns, 12 translations, 13 those loaded from the cache, 14 cache bytes written, 15 dropped */
        snprintf(counters, sizeof counters, "%" PRIu64 " functions lowered, %" PRIu64 " of them read from the cache directory; %" PRIu64
                 " pipelines made in %.1f ms; %.1f KiB written to the cache, %" PRIu64 " writes dropped", m[12], m[13], m[10], m[11] / 1e6,
                 m[14] / 1024.0, m[15]);
    } else {
        snprintf(counters, sizeof counters, "no counters from libnmb (runtime v2 gives them with SHENG_DIAG=1 only)");
    }
    logf_("shader cache (the session's device): %s; cache directory %" PRIu64 " files, %.1f MiB (%" PRIu64 " files, %.1f MiB when the "
          "device opened)", counters, files, bytes / 1048576.0, files_at_open, bytes_at_open / 1048576.0);
}

/* ---- objects ---- */

enum kind {
    K_BUFFER = 1, K_TEXTURE, K_LIBRARY, K_FUNCTION, K_RENDER_PIPELINE, K_COMPUTE_PIPELINE, K_QUEUE, K_COMMAND_BUFFER, K_ENCODER,
    K_DEPTH_STENCIL, K_SAMPLER, K_FENCE
};

struct conn;
struct obj {
    _Atomic int refs;
    uint8_t kind;
    uint32_t id;
    void *handle;                   /* the bridge's; NULL for an ended encoder */
    /* buffer */
    uint64_t length;
    uint8_t *contents, *shadow;     /* shared and managed buffers: the bridge's bytes and what the guest has */
    pthread_mutex_t mu;
    _Atomic bool keep;              /* the guest keeps what the GPU writes here in the app: no write-back (UG_OBJECT_KEEP) */
    uint8_t cached;                 /* its host memory (nmb_buffer_host_cached, WS1 part 10): 2 cached and not coherent, so the app
                                     * flushes what it writes and invalidates what it reads; 1 cached and coherent; 0 uncached */
    _Atomic bool display;           /* one of the display's framebuffers (UG_OBJECT_DISPLAY, WS2 part 1), kept too: its picture, set
                                     * once before display is: pixel format (UG_FOURCC_*), width, height, bytes per row */
    uint32_t display_format, display_width, display_height, display_row;
    NmbBuffer *display_copy;        /* the GPU's copy of its picture (WS2 part 2), rows of display_row bytes: the command buffers that
                                     * render into it write it last, the presentations read it; made at the first, released with it */
    uint8_t display_copy_cached;    /* its host memory, as cached */
    uint32_t display_copy_texture;  /* the texture the last copy was made from (0: the bytes), for the log */
    uint64_t guest_write_us;        /* the trace (WS2 part 3): its last UG_BUFFER_WRITE (now_us), and how many there were */
    uint32_t guest_writes;
    uint32_t surface_id;            /* the surface hand-off (gp46): the IOSurface whose pages it is all of (UG_OBJECT_SURFACE), for */
    bool surface_named;             /* another session to take what the guest has of them from its shadow (handoff_mu) */
    _Atomic uint64_t xr_generation; /* "extended range over a buffer" (gp42): bumped by each change of its bytes that an extended-range
                                     * stand-in over them has not taken in (the guest's writes, a CPU copy into such a texture, another
                                     * stand-in's write-back); and the seed of a YCbCr texture over them ("video frames", gp47) */
    bool born_bytes;                /* "video frames" (gp49, task 10; the executor's): made with the guest's bytes (UG_BUFFER_NEW), the */
    uint32_t ycbcr_count;           /* YCbCr textures made over it, and its xr_generation at the last of them */
    uint64_t ycbcr_generation;
    /* texture */
    uint32_t parent;                /* a view: the texture it is a view of (the trace) */
    uint64_t replaced_us;           /* its last UG_TEXTURE_REPLACE (the trace) */
    struct obj *backing;            /* a texture over a buffer's bytes (UG_TEXTURE_BUFFER_NEW) and its views: that buffer, referenced;
                                     * a command buffer that holds the texture holds it too, so it gets the write-back */
    bool on_buffer;                 /* made over the buffer itself (UG_TEXTURE_BUFFER_NEW), not a view: a replace writes the buffer's
                                     * bytes on the CPU (WS1 part 10) */
    uint64_t usage;                 /* MTLTextureUsage: a texture without ShaderWrite (2) is written by no shader */
    uint64_t over_offset, over_row, over_height;   /* over a buffer, level 0 slice 0: row y is bytes [offset + y * row, + row) of
                                                    * the buffer, y < height; over_row 0: not known (any write is all of it) */
    /* "extended range over a buffer" (gp42): a texture over a buffer's bytes in BGRA10_XR, BGR10_XR or an sRGB twin, which the bridge
     * has none of, is an RGBA16Float stand-in over a buffer of the app's (handle is the stand-in's texture); a view of one views the
     * stand-in. xr: that texture's format (552-555), in a view too; 0 for any other texture. */
    uint16_t xr;
    struct obj *xr_owner;           /* a view: the texture over the buffer whose stand-in it views (referenced); NULL for that texture */
    NmbBuffer *xr_stand;            /* that texture: the stand-in's buffer, RGBA16Float rows of xr_stand_row bytes, as cached says */
    uint8_t xr_stand_cached;
    uint64_t xr_stand_row, xr_width;
    _Atomic uint64_t xr_seen;       /* that texture: the backing's xr_generation its stand-in holds (UINT64_MAX: none yet) */
    /* command buffer */
    struct conn *conn;
    struct obj **held;              /* references to every object its commands name, until it completes; its shared buffers get
                                     * the write-back */
    struct range { uint64_t lo, hi; } *written;   /* per held object: the bytes of a buffer its commands may write (lo >= hi: none) */
    size_t held_count, held_capacity;
    bool committed, notify;
    _Atomic bool finished;          /* the completion, or a refused commit, has run its course (whichever came first) */
    _Atomic bool answered;          /* gp48, "frames in flight": that one has answered the guest (display_next set), under qmu */
    uint64_t commit_us;             /* when the commit record arrived */
    uint64_t queued_us, submitted_us;   /* struct ug_cb_split: the executor's wait; when the commit call began */
    /* what its commands were, in short, for the "changed outside" line (WS1 part 10) */
    struct { uint16_t render, loads, draws, compute, dispatches, blit, copies, fills, texture_copies, to_texture, to_buffer, mipmaps,
             bound, uses_written; } did;
    _Atomic uint64_t commit_call_us;    /* how long it took, at least 1 once it returned (the completion may run inside it) */
    struct obj *display_target;     /* its last render pass's colour attachment over a display framebuffer (WS2 part 2): a texture
                                     * it holds (no reference of its own), NULL where none; the executor sets it, the completion reads */
    uint8_t display_copied;         /* the GPU's copy of that framebuffer its commit added as its last command (the framebuffer's
                                     * display_copy): DISPLAY_COPY_TEXTURE, _BYTES, or 0 none */
    struct cb_trace *trace;         /* WS2 part 3: its commands in short and its dumps, while the trace runs; else NULL */
    struct obj *retired_next;
    /* encoder */
    struct obj *cb;
    /* a render encoder: the attachments its pass loads (not cleared), written where its draws reach, which is known at its end: the
     * rows of the scissor of every draw, or all of them after a draw with no scissor (WS1 part 9) */
    bool render, scissored, unbounded, drew;
    struct obj *loads[8];
    uint64_t scissor[4];            /* x, y, width, height */
    uint64_t rows[2];               /* the union of the rows its draws reach */
    struct enc_trace *etrace;       /* WS2 part 3: an encoder of a traced command buffer, what it did so far */
};

/* WS2 part 3 ("the trace", below): an encoder of a traced command buffer, until its end writes it into the command buffer's text. */
struct enc_trace {
    char kind;                      /* 'R' render, 'B' blit, 'C' compute */
    uint32_t ordinal;               /* its place among its command buffer's encoders, from 1 */
    uint32_t draws, dispatches, barriers, scissors;
    uint64_t box[4];                /* the union of its scissors: x0, y0, x1, y1 */
    uint32_t textures[16];          /* the textures it binds or copies, each once, in the order first named */
    uint32_t texture_count, textures_more;
    uint32_t targets[8];            /* a render pass's colour attachments at level 0, slice 0 (the dumps) */
    char head[320];                 /* a render pass's attachments */
    char ops[384];                  /* a blit's commands */
    size_t ops_length;
    uint32_t ops_more;
};
/* A render target's texels copied into a buffer of the app's after a pass, written to a file once the command buffer is done. */
struct cb_dump {
    NmbBuffer *buffer;
    uint64_t length;
    char name[112];
};
/* A traced command buffer: its encoders in short ("; " between them) and its dumps. */
struct cb_trace {
    char *text;
    size_t length, capacity;
    uint32_t encoders;
    uint64_t began_us;
    bool dump, dumped_before;       /* it dumps its render targets; a framebuffer it loads was dumped before its first pass */
    struct cb_dump *dumps;
    size_t dump_count, dump_capacity;
};
static void trace_free(struct cb_trace *t);
static void trace_write_dumps(struct conn *c, struct obj *cb, bool done);

static void obj_put(struct obj *o);
static void handoff_forget(struct obj *o);
static struct obj *obj_ref(struct obj *o) {
    if (o) atomic_fetch_add(&o->refs, 1);
    return o;
}

static void obj_destroy(struct obj *o) {
    switch (o->kind) {
    case K_BUFFER:
        if (o->surface_named) handoff_forget(o);   /* before its shadow goes: a hand-off copies from it under handoff_mu */
        nmb_buffer_release(o->handle);
        if (o->display_copy) nmb_buffer_release(o->display_copy);
        free(o->shadow);
        pthread_mutex_destroy(&o->mu);
        break;
    case K_TEXTURE:
        nmb_texture_release(o->handle);
        if (o->xr_stand) nmb_buffer_release(o->xr_stand);   /* after the texture over it */
        obj_put(o->xr_owner);
        if (o->backing) obj_put(o->backing);
        break;
    case K_LIBRARY: nmb_library_release(o->handle); break;
    case K_FUNCTION: nmb_function_release(o->handle); break;
    case K_RENDER_PIPELINE: nmb_render_pipeline_release(o->handle); break;
    case K_COMPUTE_PIPELINE: nmb_compute_pipeline_release(o->handle); break;
    case K_QUEUE: nmb_queue_release(o->handle); break;
    case K_DEPTH_STENCIL: nmb_depth_stencil_release(o->handle); break;
    case K_SAMPLER: nmb_sampler_release(o->handle); break;
    case K_FENCE: nmb_fence_release(o->handle); break;
    case K_COMMAND_BUFFER:
        nmb_command_buffer_release(o->handle);
        for (size_t i = 0; i < o->held_count; i++) obj_put(o->held[i]);
        free(o->held);
        free(o->written);
        trace_free(o->trace);
        break;
    case K_ENCODER:
        if (o->handle) nmb_encoder_discard(o->handle);
        for (int i = 0; i < 8; i++) obj_put(o->loads[i]);
        obj_put(o->cb);
        free(o->etrace);
        break;
    }
    free(o);
}
static void obj_put(struct obj *o) {
    if (o && atomic_fetch_sub(&o->refs, 1) == 1) obj_destroy(o);
}

/* ---- the session ---- */

struct item {
    struct item *next;
    struct ug_rec h;
    uint64_t arrived_us;
    uint32_t length;                /* of body */
    _Alignas(16) uint8_t body[];    /* the wire structs hold u64s and doubles */
};

/* The session's trace (WS2 part 3, "the trace"), from ddgpu-trace.txt; the executor's, but for dir and the dump counts the
 * completions write. */
struct trace_state {
    uint32_t left;                  /* command buffers into a display framebuffer still to trace in this burst (0: off or done) */
    uint32_t per_burst, bursts_left;   /* trace= and the bursts after this one (bursts=) */
    uint64_t rearm_us;              /* the next burst begins no sooner */
    uint32_t dumps_left;            /* of those, still to dump (the first burst's) */
    uint32_t rate, after_s;         /* begin at 8 presentations at this rate a second or more (0: at the start), after this long */
    bool on;                        /* tracing the command buffers begun now */
    uint32_t presents_after;        /* presentations still to name once the trace is done */
    uint64_t began_us;              /* the session's start */
    uint64_t presented[8];          /* the last 8 presentations' times (a ring) */
    uint64_t presented_count;
    uint32_t traced, traced_display;
    uint64_t dump_max, dump_bytes;  /* the dumps' bound and what they took */
    uint32_t dump_files, dump_refused;
    _Atomic uint32_t dumps_written;
    uint8_t *seen;                  /* the textures described (a bit each) */
    uint32_t seen_bytes;
    char *pending;                  /* texture descriptions for the next command buffer's lines */
    size_t pending_length, pending_capacity;
    uint64_t metrics[32];           /* runtime v2's counters at the last traced commit (with SHENG_DIAG=1) */
    bool metrics_ok;
    uint64_t observed[48];          /* and the phase-1 observations (with SHENG_PHASE1_OBS=1) */
    bool observed_ok;
    char dir[1024];                 /* the app's files directory, with ddgpu-dumps/ under it */
};

/* A record header and where it was in its stream, for the report of a stream that broke (ddgpu-wire.h, "Stamps"). */
struct seen { uint64_t number, offset, at_us; struct ug_rec h; };
enum { SEEN_RING = 16 };

struct conn {
    int fd;
    _Atomic bool dead;
    /* The stream both ways. The reader's: records and bytes read, whether the guest stamps, the last SEEN_RING headers. Under wmu: the
     * records and bytes written, the last SEEN_RING of them, and whether a record was left half written (then nothing more can go). */
    uint64_t in_records, in_offset;
    bool in_stamped;
    struct seen in_seen[SEEN_RING];
    uint64_t out_records, out_offset;
    struct seen out_seen[SEEN_RING];
    bool out_broken;
    /* The session's device (a device a session), opened at its HELLO; the cache directory and what was in it then; the queue of
     * display_probe's copies, made on the first */
    NmbDevice *device;
    bool shared_device;             /* device=shared in ddgpu-trace.txt: device is the process's shared_device, kept at the end */
    char cache_path[1024];
    uint64_t cache_files_at_open, cache_bytes_at_open;
    NmbQueue *probe_queue;
    pthread_mutex_t wmu;            /* one record at a time */
    pthread_mutex_t amu;            /* sent, acked, window, chunk, peer_closed */
    pthread_cond_t acv;
    uint64_t sent, acked;
    uint32_t window, chunk;
    bool peer_closed;               /* the guest shut its side: no more acknowledgements come, it reads until the app's shutdown */
    pthread_mutex_t qmu;            /* the reader's queue and retired command buffers */
    pthread_cond_t qcv;
    struct item *head, *tail;
    bool eof;
    struct obj *retired;
    int inflight;                   /* committed command buffers not yet completed (qmu) */
    /* the executor's */
    struct obj **table;
    uint32_t table_capacity;
    struct obj *last_commit;
    uint8_t *scratch;
    size_t scratch_capacity;
    char client[48];
    uint64_t session;               /* its number (the HELLO's), 0 before */
    uint64_t records, bytes_in, presents;
    uint64_t pipelines, pipeline_us, pipeline_worst_us, pipelines_slow;   /* made this session; slow: 10 ms or more */
    _Atomic uint64_t failures;      /* refusals (executor) and failed command buffers (completions) */
    _Atomic uint64_t bytes_out;
    /* the write-back (WS1 part 9): what it compares (UG_WB_*) and every how many command buffers it compares all they hold; the
     * session's totals (completions may run on more than one bridge thread); when the read speeds were last measured */
    _Atomic uint32_t wb_mode, wb_every;
    _Atomic uint64_t wb_cbs, wb_held, wb_compared, wb_sent, wb_missed, wb_us, wb_cpu_us, wb_send_us;
    _Atomic uint64_t calibrated_us;
    _Atomic uint32_t wb_missed_logged;   /* the "changed outside" lines logged: the first 50 */
    _Atomic uint32_t wb_faults;          /* flushes and invalidates the bridge refused, logged: the first 10 */
    /* The display (WS2 part 1): the framebuffer a completed command buffer wrote last since the last presentation, as the
     * framebuffer's id in the low word and in the high one how its command buffer copied it (struct obj's display_copied, WS2 part 2;
     * the completions set it, the executor's UG_DISPLAY_PRESENT takes it and looks the framebuffer up: one the guest has released
     * since is not shown), and the session's framebuffers and presentations by outcome (UG_DISPLAY_*, without the flag), the copies'
     * time and the posts' (the executor's). */
    _Atomic uint64_t display_next;
    uint64_t display_framebuffers, display_presents, display_outcomes[UG_DISPLAY_OUTCOMES], display_copy_us, display_copy_worst_us,
        display_post_us;
    /* WS2 part 2 ("the GPU's copy", the executor's): the copies the commits added, from a render target's texture and from a
     * framebuffer's bytes, and those refused; the presentations shown from the GPU's copy and from the framebuffer's bytes (no copy);
     * those whose framebuffer bytes differed from the GPU's copy in the rows compared, and the rows compared and differing; by
     * framebuffer, the first four; the textures seen drawing into each framebuffer (logged once a pair, the first 16: more than one
     * for a framebuffer is aliasing), the differences logged (the first 8); the presentation count at the last summary line. */
    uint64_t display_copies_texture, display_copies_bytes, display_copies_refused, display_from_copy, display_from_bytes;
    uint64_t display_behind, display_rows_compared, display_rows_behind;
    struct { uint32_t id; uint64_t shown, behind; } display_fb[4];
    struct { uint32_t framebuffer, texture; } display_targets[16];
    uint32_t display_target_count, display_behind_logged;
    uint64_t display_summary_at;
    /* WS2 part 3: the command buffer whose completion set display_next (for the trace's presentation lines), the textures over a
     * framebuffer's bytes logged (the first 16), and the trace */
    _Atomic uint32_t display_next_cb;
    uint32_t display_aliases_logged;
    struct trace_state tr;
    /* WS2 part 4, "the held presentation" (the executor's): the render passes begun since the last presentation; a presentation
     * held (its framebuffer, referenced, how its command buffer copied it, that command buffer, the passes, the presentation's number,
     * when it was held and when it is shown at the latest, 4 x hold_ms after); when the last record ran; the settings (hold=, holdms= in ddgpu-trace.txt); what became of the
     * holds: dropped (the next framebuffer pass was into the same framebuffer), shown at the next pass into another framebuffer,
     * shown after a quiet while, given up for a later presentation's framebuffer, left at the session's end; the first ones logged. */
    uint32_t passes_since_present;
    struct obj *held;
    uint32_t held_copied, held_cb, held_passes;
    uint64_t held_presentation, held_us, held_until_us, last_record_us;
    uint32_t hold_passes, hold_ms;
    /* The surface hand-off (gp46; "surface hand-off", the executor's): off (handoff=0 in ddgpu-trace.txt: UG_HANDOFF_QUERY refused);
     * this session's buffers named as all of a surface's pages; the hand-offs into its buffers (bytes, time copying) and those
     * refused; the first few said. */
    bool handoff_off;
    uint64_t handoff_named, handoffs, handoff_bytes, handoff_us, handoff_refused;
    uint32_t handoff_said;
    /* gp46, the display's burst lines ("the display's bursts"): the guest's page uploads (UG_BUFFER_WRITE bytes); the burst's first
     * presentation (the count before it) and its time, the last presentation's time, and the counts at the burst's start and at the
     * last presentation: uploads, hand-offs and their bytes, refusals */
    uint64_t upload_bytes, burst_at, burst_us, burst_last_us;
    uint64_t burst_base[4], burst_last[4];
    char hold_setting[192];          /* the settings, said in the first presentation's line */
    uint64_t holds, holds_dropped, holds_shown_other, holds_shown_quiet, holds_superseded, holds_left, hold_wait_us;
    uint32_t holds_logged;
    /* "extended range over a buffer" (gp42): stand-ins made and refused (the executor's), and their conversions: from the buffer's
     * bytes at a commit (the executor's) and back at a completion (the bridge's threads), each with its texels and time */
    uint64_t xr_made, xr_refused;
    uint32_t xr_logged;
    /* "video frames" (gp47): off (ycbcr=0 in ddgpu-trace.txt: UG_FEATURES answers none); YCbCr textures over a surface's bytes made
     * and refused (the executor's), the first few said */
    bool ycbcr_off;
    uint64_t ycbcr_made, ycbcr_refused;
    uint32_t ycbcr_said;
    /* task 15: render passes with a colour attachment whose texture was made without RenderTarget usage (Metal's validation stops
     * them, Apple's driver renders; libnmb renders them where the image has the attachment usage, licensed-m2v-0007), the first
     * few said with the texture */
    uint64_t no_rt_passes;
    uint32_t no_rt_said;
    /* gp49 (task 10): of those made, the ones over the bytes the last one over that buffer had (nothing new since: a frame drawn
     * again, as a paused video's), the first over their buffer (a surface's new import), and those over a buffer that never got the
     * guest's bytes (neither with its creation nor written since: the conversion reads zeros, a green picture) */
    uint64_t ycbcr_same, ycbcr_first, ycbcr_empty;
    /* "frames in flight" (gp48; display_present_after, the executor's): off (flight=0 in ddgpu-trace.txt: UG_FEATURES does not
     * offer it), how long a presentation waits for its command buffer at most (flightms=); the presentations that came before their
     * command buffer was done, those of them that waited for it here and how long (all, the worst), those whose wait ran out or whose
     * command buffer was not known (UG_DISPLAY_FLIGHT_LATE), the first few said */
    bool flight_off;
    /* "fences" (task 12): off (fences=0 in ddgpu-trace.txt: UG_FEATURES does not offer them); fences made and refused, and the
     * encoders' updates and waits (the executor's) */
    bool fences_off;
    uint64_t fences_made, fences_refused, fence_updates, fence_waits;
    uint32_t flight_wait_ms;
    uint64_t flight_presents, flight_waited, flight_wait_us, flight_wait_worst_us, flight_late;
    uint32_t flight_said;
    _Atomic uint64_t xr_uploads, xr_upload_texels, xr_upload_us, xr_downloads, xr_download_texels, xr_download_us;
};

static bool write_iov(struct conn *c, struct iovec *iov, int count) {
    while (count > 0) {
        ssize_t n = writev(c->fd, iov, count);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        while (count > 0 && (size_t)n >= iov->iov_len) {
            n -= (ssize_t)iov->iov_len;
            iov++;
            count--;
        }
        if (count > 0) {
            iov->iov_base = (uint8_t *)iov->iov_base + n;
            iov->iov_len -= (size_t)n;
        }
    }
    return true;
}

/* Waits until n more bytes fit in the guest's window; false when the session dies or the guest stops acknowledging. */
static bool window_room(struct conn *c, uint64_t n) {
    pthread_mutex_lock(&c->amu);
    struct timespec deadline;
    deadline_after(&deadline, 30000);
    while (c->window && !c->dead && !c->peer_closed && c->sent - c->acked + n > c->window) {
        if (pthread_cond_timedwait(&c->acv, &c->amu, &deadline) == ETIMEDOUT) {
            logf_("the guest acknowledged nothing for 30 s (%" PRIu64 " bytes unacknowledged): ending the session", c->sent - c->acked);
            c->dead = true;
        }
    }
    bool ok = !c->dead;
    pthread_mutex_unlock(&c->amu);
    return ok;
}

static bool send_rec(struct conn *c, uint16_t op, uint32_t seq, uint32_t id, const void *a, size_t na, const void *b, size_t nb) {
    static const uint8_t zeros[8];
    uint64_t total = sizeof(struct ug_rec) + na + nb;
    if (total > UG_MAX_RECORD) {
        logf_("op %#x: a record of %" PRIu64 " bytes is over the limit", op, total);
        return false;
    }
    struct ug_rec h = {.op = op, .bytes = ug_padded(total), .seq = seq, .id = id};
    struct iovec all[4];
    int count = 0;
    all[count++] = (struct iovec){&h, sizeof h};
    if (na) all[count++] = (struct iovec){(void *)a, na};
    if (nb) all[count++] = (struct iovec){(void *)b, nb};
    if (h.bytes > total) all[count++] = (struct iovec){(void *)zeros, h.bytes - total};
    pthread_mutex_lock(&c->wmu);
    bool ok = !c->dead && !c->out_broken;
    const uint64_t number = c->out_records;   /* the stamp (ddgpu-wire.h, "Stamps"): the HELLO's reply is the first record */
    h.flags = number ? (uint16_t)number : UG_STAMPED;
    uint64_t left = h.bytes;
    int at = 0;
    while (ok && left) {
        pthread_mutex_lock(&c->amu);
        uint64_t n = c->window ? (left < c->chunk ? left : c->chunk) : left;
        pthread_mutex_unlock(&c->amu);
        if (!window_room(c, n)) {
            ok = false;
            break;
        }
        /* the next n bytes of the record as their own iovecs */
        struct iovec part[4];
        int parts = 0;
        uint64_t want = n;
        while (want && at < count) {
            size_t take = all[at].iov_len < want ? all[at].iov_len : (size_t)want;
            part[parts++] = (struct iovec){all[at].iov_base, take};
            all[at].iov_base = (uint8_t *)all[at].iov_base + take;
            all[at].iov_len -= take;
            want -= take;
            if (!all[at].iov_len) at++;
        }
        ok = write_iov(c, part, parts);
        if (ok) {
            pthread_mutex_lock(&c->amu);
            c->sent += n;
            pthread_mutex_unlock(&c->amu);
            left -= n;
        }
    }
    if (!ok && !c->dead) {
        logf_("write to the guest failed: %s", strerror(errno));
        c->dead = true;
    }
    if (ok) {
        c->out_seen[number % SEEN_RING] = (struct seen){number, c->out_offset, now_us(), h};
        c->out_records++;
        c->out_offset += h.bytes;
    } else if (left != h.bytes) {
        c->out_broken = true;   /* a record cut short: the guest would read the next one out of step */
    }
    pthread_mutex_unlock(&c->wmu);
    if (ok) c->bytes_out += h.bytes;
    return ok;
}

static void reply(struct conn *c, const struct item *it, int32_t status, const void *data, size_t length) {
    struct ug_reply r = {status, (uint32_t)length, now_us() - it->arrived_us};
    send_rec(c, UG_REPLY, it->h.seq, 0, &r, sizeof r, data, length);
}

/* A record the bridge refused: the caller's answer where it waits for one, else UG_OBJECT_FAILED. */
static void refuse(struct conn *c, const struct item *it, const char *format, ...) __attribute__((format(printf, 3, 4)));
static void refuse(struct conn *c, const struct item *it, const char *format, ...) {
    char text[512];
    va_list ap;
    va_start(ap, format);
    vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    if (c->failures++ < 50) logf_("op %u id %u: %s", it->h.op, it->h.id, text);
    if (it->h.seq) {
        reply(c, it, -1, text, strlen(text));
    } else {
        struct ug_failed f = {it->h.op, (uint32_t)strlen(text)};
        send_rec(c, UG_OBJECT_FAILED, 0, it->h.id, &f, sizeof f, text, f.length);
    }
}

static const char *bridge_error(void) {
    const char *e = nmb_last_error();
    return e && *e ? e : "the bridge gave no reason";
}

/* Metal's MTLTextureType by name, for refusal lines. */
static const char *texture_type_name(uint64_t type) {
    static const char *const names[] = {"1D", "1DArray", "2D", "2DArray", "2DMultisample", "Cube", "CubeArray", "3D",
                                        "2DMultisampleArray", "TextureBuffer"};
    return type < sizeof names / sizeof *names ? names[type] : "type ?";
}

/* ---- the object table (executor only) ---- */

static struct obj *lookup(struct conn *c, uint32_t id, int kind) {
    struct obj *o = id && id < c->table_capacity ? c->table[id] : NULL;
    return o && o->kind == kind ? o : NULL;
}

static bool insert(struct conn *c, struct obj *o) {
    if (!o->id || o->id > (1u << 24)) return false;
    if (o->id >= c->table_capacity) {
        uint32_t capacity = c->table_capacity ? c->table_capacity : 1024;
        while (capacity <= o->id) capacity *= 2;
        struct obj **table = realloc(c->table, capacity * sizeof *table);
        if (!table) return false;
        memset(table + c->table_capacity, 0, (capacity - c->table_capacity) * sizeof *table);
        c->table = table;
        c->table_capacity = capacity;
    }
    if (c->table[o->id]) obj_put(c->table[o->id]);   /* a reused id replaces the old object */
    c->table[o->id] = o;
    return true;
}

static struct obj *new_obj(struct conn *c, const struct item *it, int kind, void *handle) {
    struct obj *o = calloc(1, sizeof *o);
    if (!o) return NULL;
    atomic_init(&o->refs, 1);
    o->kind = (uint8_t)kind;
    o->id = it->h.id;
    o->handle = handle;
    o->conn = c;
    if (kind == K_TEXTURE && o->id / 8 < c->tr.seen_bytes) c->tr.seen[o->id / 8] &= (uint8_t)~(1u << o->id % 8);   /* a new one: described anew */
    if (!insert(c, o)) {
        free(o);
        return NULL;
    }
    return o;
}

static uint8_t *scratch(struct conn *c, size_t length) {
    if (length > c->scratch_capacity) {
        free(c->scratch);
        c->scratch = malloc(length);
        c->scratch_capacity = c->scratch ? length : 0;
    }
    return c->scratch;
}

/* ---- command buffers: tracking, completion, write-back ---- */

/* ---- what a command buffer writes (WS1 part 9) ----
 * The command buffer keeps every object its commands name until it completes, whatever the guest releases meanwhile, and for each
 * shared buffer the bytes its commands may write: the write-back compares those (UG_WB_RANGES; UG_WB_WRITTEN all of a buffer written
 * at all), not every buffer held as before. What may write:
 * - a render pass: an attachment it clears or does not care about (the pass writes all of it), a resolve, depth and stencil, the
 *   visibility buffer: all; an attachment it loads, the rows of the scissor of each draw (all after a draw with no scissor), at the
 *   encoder's end (nothing without a draw);
 * - a blit's destination: a texture's rows (all at another level, slice or depth), a buffer's range (from the offset to the end for a
 *   copy from a texture); mipmap generation: all;
 * - a buffer bound to any stage: all (a shader may write it); a texture bound to one only with ShaderWrite usage (or Unknown, 0, which
 *   allows any use); a resource declared with MTLResourceUsageWrite.
 * Everything else is read. A command buffer every wb_every compares all it holds and counts what changed outside these (missed), so a
 * write missed here comes back within that many command buffers, and the count says so. */
static void hold_range(struct obj *cb, struct obj *o, uint64_t lo, uint64_t hi) {
    if (!cb || !o) return;
    for (size_t i = cb->held_count; i-- > 0;) {
        if (cb->held[i] != o) continue;
        struct range *w = &cb->written[i];
        if (lo < hi) {
            if (w->lo >= w->hi) *w = (struct range){lo, hi};
            else w->lo = lo < w->lo ? lo : w->lo, w->hi = hi > w->hi ? hi : w->hi;
        }
        return;
    }
    if (cb->held_count == cb->held_capacity) {
        size_t capacity = cb->held_capacity ? cb->held_capacity * 2 : 16;
        struct obj **held = realloc(cb->held, capacity * sizeof *held);
        if (held) cb->held = held;
        struct range *written = held ? realloc(cb->written, capacity * sizeof *written) : NULL;
        if (!written) return;
        cb->written = written;
        cb->held_capacity = capacity;
    }
    cb->written[cb->held_count] = lo < hi ? (struct range){lo, hi} : (struct range){0, 0};
    cb->held[cb->held_count++] = obj_ref(o);
}
/* Read only. */
static void hold(struct obj *cb, struct obj *o) {
    if (!cb || !o) return;
    if (o->kind == K_TEXTURE) hold(cb, o->backing);
    hold_range(cb, o, 0, 0);
}
/* All of a buffer, or of a texture's buffer. */
static void hold_written(struct obj *cb, struct obj *o) {
    if (!cb || !o) return;
    if (o->kind == K_TEXTURE) {
        hold_written(cb, o->backing);
        hold_range(cb, o, 0, 0);
    } else {
        hold_range(cb, o, 0, o->length ? o->length : 1);
    }
}
/* A buffer's bytes [lo, hi). */
static void hold_bytes(struct obj *cb, struct obj *b, uint64_t lo, uint64_t hi) {
    if (!b) return;
    if (hi > b->length) hi = b->length;
    if (lo < hi) hold_range(cb, b, lo, hi);
    else hold(cb, b);
}
/* Rows [y0, y1) of a texture at level 0, slice 0: the bytes of its buffer they lie in. */
static void hold_rows(struct obj *cb, struct obj *t, uint64_t y0, uint64_t y1) {
    if (!cb || !t) return;
    if (!t->backing || !t->over_row) {
        hold_written(cb, t);
        return;
    }
    if (y1 > t->over_height) y1 = t->over_height;
    hold_range(cb, t, 0, 0);
    hold_bytes(cb, t->backing, t->over_offset + y0 * t->over_row, t->over_offset + y1 * t->over_row);
}
/* One more of what a command buffer did (struct obj's did), saturating. */
#define TALLY(cb, what) do { if ((cb) && (cb)->did.what < UINT16_MAX) (cb)->did.what++; } while (0)
/* A draw of a render encoder: the rows it may reach. */
static void note_draw(struct obj *e) {
    if (!e->render) return;
    TALLY(e->cb, draws);
    if (e->etrace) e->etrace->draws++;
    if (!e->scissored) {
        e->unbounded = true;
    } else if (e->scissor[2] && e->scissor[3]) {
        const uint64_t y0 = e->scissor[1], y1 = e->scissor[1] + e->scissor[3];
        if (!e->drew || y0 < e->rows[0]) e->rows[0] = y0;
        if (!e->drew || y1 > e->rows[1]) e->rows[1] = y1;
        e->drew = true;
    }
}
/* The end of a render encoder: what its loaded attachments got. */
static void render_end(struct obj *e) {
    for (int i = 0; i < 8; i++) {
        if (!e->loads[i]) continue;
        if (e->unbounded) hold_written(e->cb, e->loads[i]);
        else if (e->drew) hold_rows(e->cb, e->loads[i], e->rows[0], e->rows[1]);
        obj_put(e->loads[i]);
        e->loads[i] = NULL;
    }
}

/* ---- shared buffers in host-cached memory (WS1 part 10) ----
 * Mali-G925's host memory is coherent or cached, never both, and Shared storage took the coherent type, which the CPU reads uncached:
 * part 9's read speed compared a buffer with its shadow at about 100 MiB/s against 10 GiB/s for malloc, so the write-back's compare
 * cost about 13.5 ms per MiB. The app's shared and managed buffers now come from nmb_buffer_new_cached (licensed-bridge-0005): the
 * first memory type that is host-cached and coherent, else host-cached (not coherent on Mali), else the Shared type. In memory that is
 * cached and not coherent (b->cached 2) the app keeps the CPU's view and the GPU's in step itself, at each place it touches the bytes:
 * - a write (UG_BUFFER_WRITE) is flushed at once, under b->mu: an invalidate drops what the CPU wrote to its range and did not flush,
 *   and the completions invalidate on their own threads, under b->mu;
 * - a read of what the GPU may have written is preceded by an invalidate of what it reads, after the command buffer that wrote it
 *   completed: write_back's compare, the read-speed measurement, UG_BUFFER_READ;
 * - creation: the bridge flushes the zeros (or the initial bytes); the app invalidates before it copies them into the shadow;
 * - a texture over the buffer: the runtime writes a replace's rows on the CPU and flushes them (did_modify_range), under the buffer's
 *   lock here, and invalidates the rows before it reads them for UG_TEXTURE_GET_BYTES/HASH (licensed-m2v-0003);
 * - UG_BUFFER_DATA is sent from a malloc copy of the shadow, which the compare filled from the cached bytes.
 * A flush or invalidate reaches whole nonCoherentAtomSize units (64 bytes on Mali) inside the buffer's place, never a neighbour's
 * bytes. In cached and coherent memory (1) and uncached memory (0: a libnmb without the calls, or no cached type) they do nothing. */
static void wb_fault(struct obj *b, const char *what, uint64_t lo, uint64_t hi) {
    if (atomic_fetch_add(&b->conn->wb_faults, 1) < 10)
        logf_("buffer %u: %s of [%" PRIu64 ", %" PRIu64 ") refused: %s", b->id, what, lo, hi, bridge_error());
}
/* The CPU's writes to [lo, hi) of b reach the GPU. Under b->mu. */
static void wb_flush(struct obj *b, uint64_t lo, uint64_t hi) {
    if (b->cached != 2 || lo >= hi) return;
    if (!nmb_buffer_flush(b->handle, lo, hi - lo)) wb_fault(b, "flush", lo, hi);
}
/* The GPU's writes to [lo, hi) of b reach the CPU, which drops what it wrote there and did not flush. Under b->mu. */
static void wb_invalidate(struct obj *b, uint64_t lo, uint64_t hi) {
    if (hi > b->length) hi = b->length;
    if (b->cached != 2 || lo >= hi) return;
    if (!nmb_buffer_invalidate(b->handle, lo, hi - lo)) wb_fault(b, "invalidate", lo, hi);
}

/* ---- surface hand-off (gp46; nmb-remote.c "surface hand-off") ----
 * Every session of the guest runs in this process, so the bytes an app's write-back sent into an IOSurface are here, in the shadow of
 * the app session's buffer (what its guest has), when WindowServer's session would upload the same pages to composite them. An app's
 * guest names its buffers that are all of a surface's pages (UG_OBJECT_SURFACE: the surface's id) and stamps the surface with its
 * session and that buffer after a write-back; WindowServer's guest, finding the pages changed and the stamp good, sends
 * UG_BUFFER_HANDOFF (session, buffer, range, hash) in place of the bytes, and the hand-off copies that range of the named buffer's
 * shadow into its own buffer, as UG_BUFFER_WRITE would have put the bytes, once ug_handoff_hash of the range there is the guest's.
 * It is refused, and the guest sends the bytes at the next commit, when the buffer is gone (released, or its session ended), names
 * another surface or another length, or its bytes hash otherwise. The registry holds no reference: a buffer leaves it in its
 * destruction, before its shadow is freed, and a copy runs under the registry's lock, so neither side's device or memory is held
 * past its session. Lock order: handoff_mu, the named buffer's mu, the receiving buffer's mu (hand-offs are one at a time). The token
 * (UG_HANDOFF_QUERY) is drawn once, so a stamp left by an app process before this one names no buffer here. */
static pthread_mutex_t handoff_mu = PTHREAD_MUTEX_INITIALIZER;
static struct handoff_entry { struct obj *o; uint32_t surface, session, id; } *handoff_entries;
static size_t handoff_count;

#ifndef DDGPU_BEFORE_GP46
static uint64_t handoff_token;
static size_t handoff_capacity;
static uint64_t handoff_token_get(void) {
    pthread_mutex_lock(&handoff_mu);
    while (!handoff_token) handoff_token = (uint64_t)arc4random() << 32 | arc4random();
    const uint64_t token = handoff_token;
    pthread_mutex_unlock(&handoff_mu);
    return token;
}
#endif
static void handoff_forget(struct obj *o) {
    pthread_mutex_lock(&handoff_mu);
    for (size_t i = 0; i < handoff_count;) {
        if (handoff_entries[i].o == o) handoff_entries[i] = handoff_entries[--handoff_count];
        else i++;
    }
    o->surface_named = false;
    pthread_mutex_unlock(&handoff_mu);
}
#ifndef DDGPU_BEFORE_GP46
/* UG_OBJECT_SURFACE: b is all of IOSurface surface's pages, in this session (a buffer named again keeps one entry). */
static const char *handoff_name(struct conn *c, struct obj *b, uint32_t surface) {
    if (!b || !b->shadow) return "is no shared buffer";
    if (!surface) return "names no surface";
    const char *why = NULL;
    pthread_mutex_lock(&handoff_mu);
    for (size_t i = 0; i < handoff_count;) {   /* this session's earlier buffer of that id (released since) is not the guest's now */
        if (handoff_entries[i].session == (uint32_t)c->session && handoff_entries[i].id == b->id && handoff_entries[i].o != b)
            handoff_entries[i] = handoff_entries[--handoff_count];
        else i++;
    }
    if (!b->surface_named) {
        if (handoff_count == handoff_capacity) {
            const size_t capacity = handoff_capacity ? handoff_capacity * 2 : 64;
            struct handoff_entry *more = realloc(handoff_entries, capacity * sizeof *more);
            if (more) handoff_entries = more, handoff_capacity = capacity;
        }
        if (handoff_count < handoff_capacity) {
            handoff_entries[handoff_count++] = (struct handoff_entry){b, surface, (uint32_t)c->session, b->id};
            b->surface_named = true;
        } else {
            why = "no memory for the registry";
        }
    } else {
        for (size_t i = 0; i < handoff_count; i++)
            if (handoff_entries[i].o == b) handoff_entries[i].surface = surface;
    }
    if (!why) b->surface_id = surface;
    pthread_mutex_unlock(&handoff_mu);
    if (!why) c->handoff_named++;
    return why;
}
/* UG_BUFFER_HANDOFF into b; NULL, or why it was refused. */
static const char *handoff_take(struct conn *c, struct obj *b, const struct ug_handoff *p) {
    if (!b || !b->shadow) return "no such shared buffer";
    if (p->offset > b->length || p->length > b->length - p->offset) return "the range is outside the buffer";
    if (p->token != handoff_token_get()) return "another app process's stamp";
    const uint64_t t0 = now_us();
    const char *why = NULL;
    pthread_mutex_lock(&handoff_mu);
    struct obj *from = NULL;
    for (size_t i = 0; i < handoff_count && !from; i++)
        if (handoff_entries[i].session == p->session && handoff_entries[i].id == p->buffer) from = handoff_entries[i].o;
    if (!from) why = "that buffer is gone (released, or its session ended)";
    else if (from == b) why = "that is this buffer";
    else if (from->surface_id != p->surface) why = "that buffer is another surface's";
    else if (from->length != b->length) why = "that buffer's length differs";
    if (!why) {
        pthread_mutex_lock(&from->mu);
        if (ug_handoff_hash(from->shadow + p->offset, p->length) != p->hash) {
            why = "its bytes there are not the guest's (they hash otherwise)";
        } else {
            pthread_mutex_lock(&b->mu);
            memcpy(b->contents + p->offset, from->shadow + p->offset, p->length);
            memcpy(b->shadow + p->offset, from->shadow + p->offset, p->length);
            wb_flush(b, p->offset, p->offset + p->length);   /* at once: an invalidate would drop it */
            atomic_fetch_add(&b->xr_generation, 1);          /* gp42: a stand-in over these bytes takes them in */
            pthread_mutex_unlock(&b->mu);
        }
        pthread_mutex_unlock(&from->mu);
    }
    pthread_mutex_unlock(&handoff_mu);
    if (why) {
        c->handoff_refused++;
        return why;
    }
    const uint64_t us = now_us() - t0;
    c->handoffs++;
    c->handoff_bytes += p->length;
    c->handoff_us += us;
    b->guest_write_us = now_us();   /* the trace's (WS2 part 3), as for a UG_BUFFER_WRITE */
    b->guest_writes++;
    if (c->handoff_said < 3) {
        c->handoff_said++;
        logf_("hand-off: buffer %u took [%" PRIu64 ", +%" PRIu64 ") of surface %u from session %u's buffer %u in %.2f ms, in place of an "
              "upload%s", b->id, p->offset, p->length, p->surface, p->session, p->buffer, us / 1e3,
              c->handoff_said == 3 ? " (no more of these lines; the session's end counts them)" : "");
    }
    return NULL;
}
#endif

/* Sends the pages in [lo, hi) of a shared buffer that the GPU changed (they differ from what the guest has) and makes them the
 * guest's; the bytes sent. *outside: the bytes changed in pages wholly outside [in_lo, in_hi), and *first_outside (where given) the
 * lowest such page's offset; *send_us: the time sending. In cached memory that is not coherent it invalidates the pages first. */
static uint64_t write_back(struct conn *c, struct obj *b, uint64_t lo, uint64_t hi, uint64_t in_lo, uint64_t in_hi, uint64_t *outside,
                           uint64_t *first_outside, uint64_t *send_us) {
    const uint64_t page = 4096, most = 32u << 20;
    uint8_t *copy = NULL;
    uint64_t sent = 0;
    if (hi > b->length) hi = b->length;
    pthread_mutex_lock(&b->mu);
    uint64_t at = lo / page * page;
    wb_invalidate(b, at, hi);
    while (at < hi && !c->dead) {
        uint64_t n = hi - at < page ? hi - at : page;
        if (!memcmp(b->contents + at, b->shadow + at, n)) {
            at += n;
            continue;
        }
        uint64_t start = at;
        do {
            if (outside && (at + n <= in_lo || at >= in_hi)) {
                *outside += n;
                if (first_outside && at < *first_outside) *first_outside = at;
            }
            at += n;
            n = hi - at < page ? hi - at : page;
        } while (at < hi && at - start < most && memcmp(b->contents + at, b->shadow + at, n));
        uint64_t length = at - start;
        memcpy(b->shadow + start, b->contents + start, length);
        copy = copy ? copy : malloc(most);
        if (!copy) break;
        memcpy(copy, b->shadow + start, length);
        pthread_mutex_unlock(&b->mu);   /* not held across the socket */
        struct ug_buffer_write w = {start, length};
        const uint64_t t0 = now_us();
        send_rec(c, UG_BUFFER_DATA, 0, b->id, &w, sizeof w, copy, length);
        if (send_us) *send_us += now_us() - t0;
        sent += length;
        pthread_mutex_lock(&b->mu);
    }
    pthread_mutex_unlock(&b->mu);
    free(copy);
    return sent;
}
static uint64_t write_back_all(struct conn *c, struct obj *b) { return write_back(c, b, 0, b->length, 0, b->length, NULL, NULL, NULL); }

static uint64_t thread_cpu_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
/* How fast this thread reads a shared buffer's bytes (the bridge's mapping, which every compare reads) against two malloc copies of
 * them, page by page as the write-back does, with its CPU time against the wall's (gp19 compared about 90 MiB/s). In cached memory
 * that is not coherent the invalidate comes first, timed apart, as the write-back's does. Under b->mu. */
static void calibrate(struct obj *b) {
    const uint64_t page = 4096, n = b->length;
    uint8_t *copy = malloc(n);
    if (!copy) return;
    memcpy(copy, b->shadow, n);
    unsigned differ = 0;
    const uint64_t i0 = now_us();
    wb_invalidate(b, 0, n);
    const uint64_t invalidate_us = now_us() - i0;
    uint64_t t0 = now_us(), c0 = thread_cpu_us();
    for (uint64_t at = 0; at < n; at += page) differ += memcmp(b->contents + at, b->shadow + at, n - at < page ? n - at : page) != 0;
    const uint64_t mapped_us = now_us() - t0, mapped_cpu = thread_cpu_us() - c0;
    t0 = now_us(), c0 = thread_cpu_us();
    for (uint64_t at = 0; at < n; at += page) differ += memcmp(copy + at, b->shadow + at, n - at < page ? n - at : page) != 0;
    const uint64_t heap_us = now_us() - t0, heap_cpu = thread_cpu_us() - c0;
    free(copy);
    const double mib = n / 1048576.0;
    static const char *const kinds[] = {"uncached", "cached and coherent", "cached, not coherent: invalidated in"};
    char kind[96];
    if (b->cached == 2) snprintf(kind, sizeof kind, "%s %.2f ms", kinds[2], invalidate_us / 1e3);
    else snprintf(kind, sizeof kind, "%s", kinds[b->cached == 1]);
    logf_("read speed: buffer %u (%.1f MiB) compared with its shadow at %.0f MiB/s (CPU %.0f%% of the time), two malloc copies at %.0f "
          "MiB/s (CPU %.0f%%)%s; its memory %s", b->id, mib, mapped_us ? mib / (mapped_us / 1e6) : 0,
          mapped_us ? 100.0 * mapped_cpu / mapped_us : 0, heap_us ? mib / (heap_us / 1e6) : 0, heap_us ? 100.0 * heap_cpu / heap_us : 0,
          differ ? " (some pages differed)" : "", kind);
}

/* ---- extended range over a buffer (gp42) ----
 * A CAMetalLayer whose pixel format is BGR10_XR_sRGB (555) or BGRA10_XR_sRGB (553), which an app's device takes now that it answers
 * supportsExtendedXR10Formats YES (AVFRemoteMetal.mm; WeatherUI's quad views, gp41), gives drawables that are textures over an
 * IOSurface's bytes in that format ('w30r', 4 bytes a texel; 'w40a', 8), and WindowServer's renderer imports such a surface as
 * BGR10_XR (554) or BGRA10_XR (552). The bridge has none of these formats, and the guest holds textures it makes in them as
 * RGBA16Float (nmb-remote.c, "extended range"); a texture over a buffer's bytes comes here as it is, and here it is:
 * - an RGBA16Float stand-in over a buffer of the app's (host-cached where libnmb has it), rows of linear_bytes_per_row(115, width),
 *   made with the same kind of call; its views in one of these formats view the stand-in (as RGBA16Float), so render passes,
 *   samplers and copies between such textures use it, and the guest's pipelines already take RGBA16Float for these formats;
 * - before a commit that names it (or a view of it), the stand-in takes in the buffer's bytes, converted, when they changed since it
 *   last did: the guest's writes into the buffer, a CPU copy into it, another stand-in's conversion back (the buffer's
 *   xr_generation against the stand-in's xr_seen; the first commit always). The runtime copies a texture over a buffer in from the
 *   buffer at the submission, so the CPU's bytes are what the GPU starts from;
 * - at the completion of a command buffer that may have written its rows (the buffer's written range, "what a command buffer
 *   writes"), before the write-back, the stand-in's values go back into the buffer's bytes, converted, so the write-back sends Metal's
 *   bytes to the guest and the surface holds them, as on a Mac;
 * - a CPU copy into or out of it (replace, get bytes, hash) copies the buffer's bytes in the texture's rows as they are: they are
 *   Metal's.
 * The conversions run on the CPU through tables (a code's half, a half's code), under the buffer's lock, so a completion's conversion
 * back and the next commit's conversion in never cross. Limits: a 2D texture of one level, over a shared buffer, not in a two-plane
 * format (refused, as before); GPU writes into the buffer's bytes in those rows through something else (a blit into the buffer, a
 * texture over it in another format) are overwritten by the stand-in's values at the completion, and the stand-in does not see them
 * until the guest writes the buffer again. A view that switches between a format and its sRGB twin reads the stand-in's values as
 * they are (as the guest's own extended-range textures do). */
static uint16_t xr_half_of_code[2][1024];      /* [sRGB][q]: the value code q stands for, decoded for an sRGB format, as a half */
static uint16_t xr_code_of_half[2][65536];     /* [sRGB][half]: the code a half's value takes, encoded for an sRGB format */
static pthread_once_t xr_tables_once = PTHREAD_ONCE_INIT;
static void xr_tables(void) {
    for (uint32_t q = 0; q < 1024; q++) {
        const float v = ug_xr_value(q);
        xr_half_of_code[0][q] = ug_half_of(v);
        xr_half_of_code[1][q] = ug_half_of(ug_srgb_to_linear(v));
    }
    for (uint32_t h = 0; h < 65536; h++) {
        const float v = ug_float_of_half((uint16_t)h);
        xr_code_of_half[0][h] = (uint16_t)ug_xr_code(v);
        xr_code_of_half[1][h] = (uint16_t)ug_xr_code(ug_linear_to_srgb(v));
    }
}
/* Texels [x0, x0 + n) of rows: format f's bytes into RGBA16Float, and back (the same as ug_xr_to_half and ug_half_to_xr). */
static void xr_row_in(uint16_t f, const uint8_t *in, uint16_t *out, uint64_t n) {
    const uint16_t *rgb = xr_half_of_code[ug_xr_srgb(f)], *a = xr_half_of_code[0];
    if (ug_xr_opaque(f)) {
        for (uint64_t x = 0; x < n; x++, in += 4, out += 4) {
            uint32_t w;
            memcpy(&w, in, sizeof w);
            out[0] = rgb[w >> 20 & 1023], out[1] = rgb[w >> 10 & 1023], out[2] = rgb[w & 1023], out[3] = 0x3c00;   /* alpha 1 */
        }
    } else {
        for (uint64_t x = 0; x < n; x++, in += 8, out += 4) {
            uint16_t w[4];
            memcpy(w, in, sizeof w);
            out[0] = rgb[w[2] >> 6], out[1] = rgb[w[1] >> 6], out[2] = rgb[w[0] >> 6], out[3] = a[w[3] >> 6];
        }
    }
}
static void xr_row_out(uint16_t f, const uint16_t *in, uint8_t *out, uint64_t n) {
    const uint16_t *rgb = xr_code_of_half[ug_xr_srgb(f)], *a = xr_code_of_half[0];
    if (ug_xr_opaque(f)) {
        for (uint64_t x = 0; x < n; x++, in += 4, out += 4) {
            const uint32_t w = (uint32_t)rgb[in[2]] | (uint32_t)rgb[in[1]] << 10 | (uint32_t)rgb[in[0]] << 20 | 3u << 30;
            memcpy(out, &w, sizeof w);
        }
    } else {
        for (uint64_t x = 0; x < n; x++, in += 4, out += 8) {
            const uint16_t w[4] = {(uint16_t)(rgb[in[2]] << 6), (uint16_t)(rgb[in[1]] << 6), (uint16_t)(rgb[in[0]] << 6),
                                   (uint16_t)(a[in[3]] << 6)};
            memcpy(out, w, sizeof w);
        }
    }
}
/* The texture over the buffer whose stand-in t is or views; NULL for any other texture. */
static struct obj *xr_owner_of(struct obj *t) {
    if (!t || t->kind != K_TEXTURE || !t->xr) return NULL;
    struct obj *o = t->xr_owner ? t->xr_owner : t;
    return o->xr_stand && o->backing && o->backing->contents ? o : NULL;
}
/* The executor, before a commit that names t: the stand-in takes in the buffer's bytes if they changed since it last did. */
static void xr_in(struct conn *c, struct obj *t) {
    struct obj *o = xr_owner_of(t), *b = o ? o->backing : NULL;
    if (!o) return;
    pthread_mutex_lock(&b->mu);
    const uint64_t generation = atomic_load(&b->xr_generation);
    if (atomic_load(&o->xr_seen) != generation) {
        pthread_once(&xr_tables_once, xr_tables);
        const uint64_t t0 = now_us(), h = o->over_height, w = o->xr_width;
        uint8_t *stand = nmb_buffer_contents(o->xr_stand);
        wb_invalidate(b, o->over_offset, o->over_offset + h * o->over_row);
        for (uint64_t y = 0; y < h; y++)
            xr_row_in(o->xr, b->contents + o->over_offset + y * o->over_row, (uint16_t *)(void *)(stand + y * o->xr_stand_row), w);
        if (o->xr_stand_cached == 2 && !nmb_buffer_flush(o->xr_stand, 0, h * o->xr_stand_row))
            logf_("extended range: texture %u: its stand-in's flush refused: %s", o->id, bridge_error());
        atomic_store(&o->xr_seen, generation);
        atomic_fetch_add(&c->xr_uploads, 1);
        atomic_fetch_add(&c->xr_upload_texels, w * h);
        atomic_fetch_add(&c->xr_upload_us, now_us() - t0);
    }
    pthread_mutex_unlock(&b->mu);
}
/* The completion of cb (a bridge thread), before its write-back: each stand-in it held whose buffer's rows it may have written gives
 * its values back to those rows. */
static void xr_out(struct conn *c, struct obj *cb) {
    for (size_t i = 0; i < cb->held_count; i++) {
        struct obj *o = xr_owner_of(cb->held[i]), *b = o ? o->backing : NULL;
        if (!o) continue;
        bool before = false;   /* a view of it, or it, came earlier */
        for (size_t j = 0; j < i && !before; j++) before = xr_owner_of(cb->held[j]) == o;
        uint64_t lo = 0, hi = 0;
        for (size_t j = 0; j < cb->held_count && !before; j++)
            if (cb->held[j] == b) lo = cb->written[j].lo, hi = cb->written[j].hi;
        const uint64_t top = o->over_offset, row = o->over_row, h = o->over_height, w = o->xr_width;
        if (before || lo >= hi || hi <= top || lo >= top + h * row) continue;
        const uint64_t y0 = lo > top ? (lo - top) / row : 0, y1 = (hi - top + row - 1) / row < h ? (hi - top + row - 1) / row : h;
        pthread_once(&xr_tables_once, xr_tables);
        const uint64_t t0 = now_us();
        const uint8_t *stand = nmb_buffer_contents(o->xr_stand);
        pthread_mutex_lock(&b->mu);
        if (o->xr_stand_cached == 2 &&
            !nmb_buffer_invalidate(o->xr_stand, y0 * o->xr_stand_row, (y1 - y0) * o->xr_stand_row))
            logf_("extended range: texture %u: its stand-in's invalidate refused: %s", o->id, bridge_error());
        for (uint64_t y = y0; y < y1; y++)
            xr_row_out(o->xr, (const uint16_t *)(const void *)(stand + y * o->xr_stand_row), b->contents + top + y * row, w);
        wb_flush(b, top + y0 * row, top + y1 * row);
        atomic_store(&o->xr_seen, atomic_fetch_add(&b->xr_generation, 1) + 1);   /* another stand-in over these bytes takes them in */
        pthread_mutex_unlock(&b->mu);
        atomic_fetch_add(&c->xr_downloads, 1);
        atomic_fetch_add(&c->xr_download_texels, w * (y1 - y0));
        atomic_fetch_add(&c->xr_download_us, now_us() - t0);
    }
}
static void display_alias(struct conn *c, struct obj *t, const char *how);
/* UG_TEXTURE_BUFFER_NEW in one of the formats: the stand-in, or the refusal. */
static void xr_texture_on_buffer(struct conn *c, const struct item *it, const struct ug_texture_on_buffer *p, struct obj *b) {
    const struct NmbTextureDescriptor *d = (const void *)p->desc;
    const uint64_t texel = ug_xr_texel(d->format);
    const char *why = NULL;
    uint64_t row = 0;
    uint8_t cached = 0;
    NmbBuffer *stand = NULL;
    NmbTexture *t = NULL;
    if (ug_xr_planes(d->format)) why = "a two-plane format";
    else if (d->type != 2 || d->depth > 1 || d->array_length > 1 || d->levels > 1 || d->samples > 1 || !d->width || !d->height)
        why = "not a 2D texture of one level";
    else if (!b->contents) why = "its buffer's bytes are not the app's to convert (not shared)";
    else if (p->bytes_per_row < d->width * texel || p->offset > b->length ||
             (d->height - 1) * p->bytes_per_row + d->width * texel > b->length - p->offset)
        why = "rows outside its buffer";
    else if (!(row = nmb_device_linear_bytes_per_row(c->device, UG_FMT_RGBA16F, d->width))) why = bridge_error();
    else {
        struct NmbTextureDescriptor s = *d;
        s.format = UG_FMT_RGBA16F;
        const bool host_cached = nmb_buffer_new_cached && nmb_buffer_host_cached;
        stand = (host_cached ? nmb_buffer_new_cached : nmb_buffer_new)(c->device, row * d->height, 0, NULL);
        cached = stand && host_cached ? (uint8_t)nmb_buffer_host_cached(stand) : 0;
        t = !stand ? NULL
            : p->kind == UG_ON_BUFFER_LINEAR ? nmb_texture_new_linear(stand, &s, 0, row, row * d->height)
                                             : nmb_texture_new_on_buffer(stand, &s, 0, row, p->kind == UG_ON_BUFFER_SURFACE);
        if (!t) why = bridge_error();
    }
    if (why) {
        if (stand) nmb_buffer_release(stand);
        c->xr_refused++;
        refuse(c, it, "texture over buffer %u in extended-range format %" PRIu64 " (%" PRIu64 "x%" PRIu64 ", offset %" PRIu64 ", rows %"
               PRIu64 "): %s", p->buffer, d->format, d->width, d->height, p->offset, p->bytes_per_row, why);
        return;
    }
    struct obj *o = new_obj(c, it, K_TEXTURE, t);
    if (!o) {
        nmb_texture_release(t);
        nmb_buffer_release(stand);
        return;
    }
    o->backing = obj_ref(b);
    o->on_buffer = true;
    o->usage = d->usage;
    o->over_offset = p->offset, o->over_row = p->bytes_per_row, o->over_height = d->height;
    o->xr = (uint16_t)d->format;
    o->xr_stand = stand;
    o->xr_stand_cached = cached;
    o->xr_stand_row = row;
    o->xr_width = d->width;
    atomic_store(&o->xr_seen, UINT64_MAX);   /* the first commit takes the bytes in */
    c->xr_made++;
    if (c->xr_logged++ < 8)
        logf_("extended range: texture %u over buffer %u (offset %" PRIu64 ", rows %" PRIu64 ") in format %" PRIu64 ", %" PRIu64 "x%" PRIu64
              ", usage %#" PRIx64 ": an RGBA16Float stand-in, rows %" PRIu64 ", its memory %s", o->id, b->id, p->offset,
              p->bytes_per_row, d->format, d->width, d->height, d->usage, row,
              cached == 2 ? "cached, not coherent" : cached ? "cached and coherent" : "uncached");
    if (atomic_load(&b->display)) display_alias(c, o, "lies over");   /* WS2 part 3 */
}
/* A CPU copy of t's texels in the region (level 0, slice 0) to or from bytes laid out in rows of bytes_per_row: the buffer's bytes
 * as they are. The buffer's lock is held. false: a region it cannot copy. */
static bool xr_cpu_copy(struct obj *t, const struct ug_texture_region *p, uint8_t *bytes, bool into_texture) {
    struct obj *o = xr_owner_of(t), *b = o ? o->backing : NULL;
    const uint64_t texel = ug_xr_texel(t->xr), x = p->region[0], y = p->region[1], w = p->region[3], h = p->region[4];
    if (!o || p->level || p->slice || p->region[2] || p->region[5] > 1 || x > o->xr_width || w > o->xr_width - x ||
        y > o->over_height || h > o->over_height - y || ug_xr_texel(o->xr) != texel || (h && w && (p->bytes_per_row < w * texel ||
        p->length < (h - 1) * p->bytes_per_row + w * texel)))
        return false;
    const uint64_t first = o->over_offset + y * o->over_row, last = first + (h ? h - 1 : 0) * o->over_row + (x + w) * texel;
    if (!into_texture) wb_invalidate(b, first, last);
    for (uint64_t r = 0; r < h && w; r++) {
        uint8_t *at = b->contents + first + r * o->over_row + x * texel, *in = bytes + r * p->bytes_per_row;
        if (into_texture) memcpy(at, in, w * texel);
        else memcpy(in, at, w * texel);
    }
    if (into_texture) {
        wb_flush(b, first, last);
        atomic_fetch_add(&b->xr_generation, 1);   /* the stand-in takes them in at the next commit */
    }
    return true;
}

/* On a bridge thread, once per committed command buffer. The executor drops the commit's reference (retired list): a command
 * buffer is never released inside its own completion. */
static void completed(void *context) {
    struct obj *cb = context;
    if (atomic_exchange(&cb->finished, true)) return;   /* the commit was refused and the executor answered for it */
    struct conn *c = cb->conn;
    const uint64_t t_done = now_us();
    uint64_t status = nmb_command_buffer_status(cb->handle);
    char error[256 + sizeof(struct ug_cb_split)] = "";   /* the text, then the split right after it */
    size_t n = nmb_command_buffer_error(cb->handle, error, 256);
    if (n >= 256) n = 255;
    n = strnlen(error, n);
    /* A completion inside the commit call (an empty command buffer, a fast GPU) counts all of it as the call's. */
    const uint64_t since_call = cb->submitted_us && t_done > cb->submitted_us ? t_done - cb->submitted_us : 0;
    uint64_t call = atomic_load(&cb->commit_call_us);
    if (!call || call > since_call) call = since_call;
    struct ug_cb_split split = {cb->queued_us, call, since_call - call, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    /* What to compare ("what a command buffer writes"): every wb_every-th command buffer compares all it holds. */
    const uint32_t mode = atomic_load(&c->wb_mode), every = atomic_load(&c->wb_every) ? atomic_load(&c->wb_every) : 30;
    const bool whole = mode == UG_WB_HELD || (atomic_fetch_add(&c->wb_cbs, 1) + 1) % every == 0;
    const uint64_t cpu0 = thread_cpu_us();
    struct obj *large = NULL;
    /* The buffers a whole compare found changed outside their tracked ranges, for the "changed outside" line (WS1 part 10). */
    struct { uint32_t id; uint64_t length, lo, hi, bytes, first; } missed[4];
    unsigned missed_count = 0, missed_buffers = 0;
    uint32_t shown = 0;   /* a display framebuffer its commands may write (WS2 part 1): the next presentation shows it */
    if (status == 4) xr_out(c, cb);   /* gp42: the stand-ins' values into their buffers' bytes, which the compare then sends */
    for (size_t i = 0; i < cb->held_count; i++) {
        struct obj *b = cb->held[i];
        if (b->kind != K_BUFFER || !b->shadow) continue;
        split.buffers++;
        if (atomic_load(&b->display) && cb->written[i].lo < cb->written[i].hi) shown = b->id;
        if (atomic_load(&b->keep)) {
            split.kept++;
            continue;
        }
        split.held_bytes += b->length;
        if (!large || b->length > large->length) large = b;
        uint64_t lo = cb->written[i].lo, hi = cb->written[i].hi;
        if (mode == UG_WB_WRITTEN && lo < hi) lo = 0, hi = b->length;
        if (whole) {
            const uint64_t before = split.missed_bytes;
            uint64_t first = UINT64_MAX;
            split.compared_bytes += b->length;
            split.written_bytes += write_back(c, b, 0, b->length, mode == UG_WB_HELD ? 0 : lo, mode == UG_WB_HELD ? b->length : hi,
                                              &split.missed_bytes, &first, &split.send_us);
            if (split.missed_bytes > before) {
                missed_buffers++;
                if (missed_count < 4)
                    missed[missed_count++] = (typeof(missed[0])){b->id, b->length, lo, hi, split.missed_bytes - before, first};
            }
        } else if (lo < hi) {
            const uint64_t from = lo / 4096 * 4096, to = (hi + 4095) / 4096 * 4096;
            split.compared_bytes += (to < b->length ? to : b->length) - from;
            split.written_bytes += write_back(c, b, from, to, from, to, NULL, NULL, &split.send_us);
        }
    }
    split.write_back_us = now_us() - t_done;
    split.cpu_us = thread_cpu_us() - cpu0;
    /* Before UG_CB_DONE, after which the guest presents. A render pass that drew into a framebuffer names it, and the texture it drew
     * through (WS2 part 2); else the last framebuffer the commands may write (a blit), its bytes. */
    if (cb->display_target || shown) atomic_store(&c->display_next_cb, cb->id);
    if (cb->display_target) atomic_store(&c->display_next, (uint64_t)cb->display_copied << 32 | cb->display_target->backing->id);
    else if (shown) atomic_store(&c->display_next, shown);
    atomic_fetch_add(&c->wb_held, split.held_bytes);
    atomic_fetch_add(&c->wb_compared, split.compared_bytes);
    atomic_fetch_add(&c->wb_sent, split.written_bytes);
    atomic_fetch_add(&c->wb_missed, split.missed_bytes);
    atomic_fetch_add(&c->wb_us, split.write_back_us);
    atomic_fetch_add(&c->wb_cpu_us, split.cpu_us);
    atomic_fetch_add(&c->wb_send_us, split.send_us);
    if (split.missed_bytes && atomic_fetch_add(&c->wb_missed_logged, 1) < 50) {
        /* Which buffers, where, and what the command buffer did (WS1 part 10). The wire carries no labels. */
        char where[768] = "";
        size_t at = 0;
        for (unsigned k = 0; k < missed_count && at < sizeof where; k++) {
            char range[64];
            if (missed[k].lo < missed[k].hi) snprintf(range, sizeof range, "tracked [%" PRIu64 ", %" PRIu64 ")", missed[k].lo, missed[k].hi);
            else snprintf(range, sizeof range, "read only");
            at += (size_t)snprintf(where + at, sizeof where - at, "%sbuffer %u (%" PRIu64 " bytes, %s): %" PRIu64 " bytes, the first "
                                   "page at %" PRIu64, k ? "; " : "", missed[k].id, missed[k].length, range, missed[k].bytes,
                                   missed[k].first);
        }
        if (missed_buffers > missed_count && at < sizeof where)
            snprintf(where + at, sizeof where - at, "; and %u more buffers", missed_buffers - missed_count);
        logf_("command buffer %u: a whole compare found %" PRIu64 " bytes changed outside the ranges its commands were tracked to write: "
              "%s; its commands: %u render passes (%u loaded colour attachments, %u draws), %u compute encoders (%u dispatches), %u "
              "blit encoders (%u buffer copies, %u fills, %u texture copies, %u buffer-to-texture, %u texture-to-buffer, %u mipmaps), "
              "%u buffers bound, %u resources used for writing", cb->id, split.missed_bytes, where, cb->did.render, cb->did.loads,
              cb->did.draws, cb->did.compute, cb->did.dispatches, cb->did.blit, cb->did.copies, cb->did.fills, cb->did.texture_copies,
              cb->did.to_texture, cb->did.to_buffer, cb->did.mipmaps, cb->did.bound, cb->did.uses_written);
    }
    /* The read speeds, at the first large buffer and then once a minute: after UG_CB_DONE, outside the split. */
    uint64_t last = atomic_load(&c->calibrated_us);
    const bool measure = large && large->length >= (1u << 20) && (!last || t_done - last >= 60000000u) &&
                         atomic_compare_exchange_strong(&c->calibrated_us, &last, t_done);
    if (cb->notify) {
        struct ug_cb_done d = {(uint32_t)status, (uint32_t)n, nmb_command_buffer_gpu_time(cb->handle, false),
                               nmb_command_buffer_gpu_time(cb->handle, true), now_us() - cb->commit_us};
        memcpy(error + n, &split, sizeof split);
        send_rec(c, UG_CB_DONE, 0, cb->id, &d, sizeof d, error, n + sizeof split);
    }
    if (status != 4 && c->failures++ < 50) logf_("command buffer %u: status %" PRIu64 " %.*s", cb->id, status, (int)n, error);
    if (cb->trace) trace_write_dumps(c, cb, status == 4);   /* WS2 part 3: after the answer the guest waits for */
    if (measure) {
        pthread_mutex_lock(&large->mu);
        calibrate(large);
        pthread_mutex_unlock(&large->mu);
    }
    pthread_mutex_lock(&c->qmu);
    cb->retired_next = c->retired;
    c->retired = cb;
    c->inflight--;
    atomic_store(&cb->answered, true);   /* gp48: a presentation waiting for it goes on (display_present_after) */
    pthread_cond_broadcast(&c->qcv);
    pthread_mutex_unlock(&c->qmu);
}

/* A pipeline made on the executor (its time; the session's line at the end sums them). */
static void count_pipeline(struct conn *c, uint64_t us) {
    c->pipelines++;
    c->pipeline_us += us;
    if (us > c->pipeline_worst_us) c->pipeline_worst_us = us;
    if (us >= 10000) c->pipelines_slow++;
}

static void drain_retired(struct conn *c) {
    pthread_mutex_lock(&c->qmu);
    struct obj *list = c->retired;
    c->retired = NULL;
    pthread_mutex_unlock(&c->qmu);
    while (list) {
        struct obj *next = list->retired_next;
        obj_put(list);
        list = next;
    }
}

/* What a command buffer's commit added as the GPU's copy of its framebuffer (struct obj's display_copied, WS2 part 2). */
enum { DISPLAY_COPY_TEXTURE = 1, DISPLAY_COPY_BYTES = 2 };

/* ---- the trace (WS2 part 3) ----
 * gp36: with the GPU's copy the framebuffer's bytes and its render target agree at every presentation (none behind in 49500 rows),
 * one texture renders into each framebuffer (load Clear, store Store), and still every other frame (one of the two framebuffers)
 * shows the dragged window as a white rectangle without its contents, nor the layers drawn after it; closing, minimizing and opening
 * a window flicker the same way. So the command buffers that render into one framebuffer leave another picture than those into the
 * other, and nothing logged said what they do. A file ddgpu-trace.txt in the app's files directory (next to gpuserver.txt; adb
 * shell run-as dev.darwindroid.app) asks for it, for the sessions that begin while it is there:
 * - trace=N: once 8 presentations in a row come at rate=R a second or more (default 12; 0: from the first) and the session is at
 *   least after=S seconds old, every command buffer begun is logged at its commit, encoder by encoder, until N of them rendered into
 *   a display framebuffer; then bursts=K more such bursts (default 0), each at least 3 s after the last:
 *     trace: command buffer C: framebuffer F through texture T ... | no framebuffer; E encoders, ...
 *     trace: cb C: e1 R t56(fb55):cs 1280x800 d12 sc3[0,0 1280x800] {t812* t845 t56}; e2 B ct56>t901 (...) {t56 t901}; e3 C d2 {t901}
 *   R a render pass: its attachments (z depth, st stencil; the framebuffer whose bytes it lies over; load c clear l load d don't
 *   care, store s store d don't care r resolve; @level/slice), the pass's size, draws, the scissors set and their union, memory
 *   barriers, the textures it binds in the order first bound (* its buffer written by the guest, + replaced, since the command
 *   buffer began; +N binds past 16); B a blit's commands; C a compute pass's dispatches and textures. Each texture is described once
 *   ("trace: textures:"), and each presentation names the framebuffer it showed and the command buffer that drew it, also for 8
 *   presentations after a burst.
 * - dump=M: the first burst's first M command buffers into a framebuffer, and every other command buffer begun meanwhile, copy each
 *   colour attachment at level 0 after every render pass (and a framebuffer a pass loads, before the first such pass) into a buffer
 *   of the app's, written once the command buffer is done to ddgpu-dumps/cbC-eE-WHAT-tT-WxH-fF.raw (rows packed, F the
 *   MTLPixelFormat; WHAT a0..a7 or before); dumpmax=MiB bounds them (256). The copies are commands the guest did not send: a fault
 *   that the copies hide is a finding too.
 * - device=shared (WS2 part 5): the session uses the process's one device, opened by the first session that says so and never
 *   released, as before part 5; device=own (the default) a device of its own (a device a session).
 * - NAME=VALUE, NAME METAL2VULKAN_* or SHENG_*: set in the environment before the session's device opens (a device a session), and
 *   left set for later sessions' devices until the app restarts
 *   (the runtime's switches: METAL2VULKAN_FE_DEDUP=0, _OVER_DIRECTIONAL=0, _OVER_SEED_SKIP=0, _DYN_FEEDBACK_LOOP=0; SHENG_DIAG=1 adds
 *   the runtime's counters since the last traced commit to each command buffer's line, SHENG_PHASE1_OBS=1 its attachment reads and
 *   its draws that fetch the framebuffer).
 * Without the file nothing changes. Always, without it: a texture over a display framebuffer's bytes is logged once (the first 16),
 * its render target and any other (aliasing, which the runtime's copies of textures over a buffer must keep in step). */

static void text_add(char **text, size_t *length, size_t *capacity, const char *format, ...) __attribute__((format(printf, 4, 5)));
static void text_add(char **text, size_t *length, size_t *capacity, const char *format, ...) {
    char piece[1024];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(piece, sizeof piece, format, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof piece) n = (int)sizeof piece - 1;
    if (*length + (size_t)n + 1 > *capacity) {
        size_t grown = *capacity ? *capacity * 2 : 4096;
        while (grown < *length + (size_t)n + 1) grown *= 2;
        char *more = realloc(*text, grown);
        if (!more) return;
        *text = more, *capacity = grown;
    }
    memcpy(*text + *length, piece, (size_t)n + 1);
    *length += (size_t)n;
}

/* Logs text, pieces with "; " between them, in lines of at most 900 bytes after lead, cut between pieces where it can. */
static void trace_lines(const char *lead, const char *text, size_t length) {
    size_t at = 0;
    while (at < length) {
        size_t take = length - at;
        if (take > 900) {
            take = 900;
            for (size_t k = 900; k > 300; k--)
                if (text[at + k] == ';') {
                    take = k;
                    break;
                }
        }
        logf_("%s%.*s", lead, (int)take, text + at);
        at += take;
        while (at < length && (text[at] == ';' || text[at] == ' ')) at++;
    }
}

/* The bytes of a texel of an MTLPixelFormat a dump can copy (uncompressed colour), else 0. */
static uint32_t texel_bytes(uint64_t format) {
    switch (format) {
    case 1: case 10: case 11: case 12: case 13: case 14: return 1;
    case 20: case 22: case 23: case 24: case 25: case 30: case 31: case 32: case 33: case 34: case 40: case 41: case 42: case 43: return 2;
    case 53: case 54: case 55: case 60: case 62: case 63: case 64: case 65: case 70: case 71: case 72: case 73: case 74: case 80:
    case 81: case 90: case 91: case 92: case 93: case 94: return 4;
    case 103: case 104: case 105: case 110: case 112: case 113: case 114: case 115: return 8;
    case 123: case 124: case 125: return 16;
    default: return 0;
    }
}

/* Whether the trace described texture id already; marks it described. */
static bool trace_seen(struct trace_state *tr, uint32_t id) {
    const uint32_t byte = id / 8;
    if (byte >= tr->seen_bytes) {
        uint32_t bytes = tr->seen_bytes ? tr->seen_bytes : 4096;
        while (bytes <= byte) bytes *= 2;
        uint8_t *grown = realloc(tr->seen, bytes);
        if (!grown) return true;
        memset(grown + tr->seen_bytes, 0, bytes - tr->seen_bytes);
        tr->seen = grown, tr->seen_bytes = bytes;
    }
    const bool seen = tr->seen[byte] >> (id % 8) & 1;
    tr->seen[byte] |= (uint8_t)(1u << (id % 8));
    return seen;
}

/* What texture t is, once a session, for the next command buffer's "textures" line. */
static void trace_describe(struct conn *c, struct obj *t) {
    struct trace_state *tr = &c->tr;
    if (!t || t->kind != K_TEXTURE || trace_seen(tr, t->id)) return;
    struct NmbTextureDescriptor d;
    nmb_texture_describe(t->handle, &d);
    char more[96] = "", over[192] = "";
    int n = 0;
    if (d.type != 2) n += snprintf(more + n, sizeof more - (size_t)n, " type %" PRIu64, d.type);
    if (d.levels > 1 && n >= 0 && (size_t)n < sizeof more) n += snprintf(more + n, sizeof more - (size_t)n, " %" PRIu64 " levels", d.levels);
    if (d.array_length > 1 && n >= 0 && (size_t)n < sizeof more)
        n += snprintf(more + n, sizeof more - (size_t)n, " %" PRIu64 " slices", d.array_length);
    if (d.samples > 1 && n >= 0 && (size_t)n < sizeof more) snprintf(more + n, sizeof more - (size_t)n, " %" PRIu64 " samples", d.samples);
    struct obj *b = t->backing;
    char view[32] = "";
    if (t->parent) snprintf(view, sizeof view, ", a view of t%u", t->parent);
    if (b)
        snprintf(over, sizeof over, "%s over b%u (%.2f MiB%s%s, rows of %" PRIu64 " at %" PRIu64 ", %u guest writes)", view, b->id,
                 b->length / 1048576.0, atomic_load(&b->display) ? ", a framebuffer" : "",
                 atomic_load(&b->keep) && !atomic_load(&b->display) ? ", kept" : "", t->over_row, t->over_offset, b->guest_writes);
    else
        snprintf(over, sizeof over, "%s, its own memory", view);
    text_add(&tr->pending, &tr->pending_length, &tr->pending_capacity, "%st%u %" PRIu64 "x%" PRIu64 " f%" PRIu64 " u%#" PRIx64 "%s%s",
             tr->pending_length ? "; " : "", t->id, d.width, d.height, d.format, d.usage, more, over);
}

/* A texture over a display framebuffer's bytes, logged once (WS2 part 3, always): how names how it came to lie there. */
static void display_alias(struct conn *c, struct obj *t, const char *how) {
    if (!t || !t->backing || c->display_aliases_logged >= 16) return;
    c->display_aliases_logged++;
    struct NmbTextureDescriptor d;
    nmb_texture_describe(t->handle, &d);
    char view[48] = "";
    if (t->parent) snprintf(view, sizeof view, ", a view of texture %u", t->parent);
    logf_("display: texture %u %s framebuffer %u's bytes: %" PRIu64 "x%" PRIu64 " format %" PRIu64 " type %" PRIu64 " usage %#" PRIx64
          ", rows of %" PRIu64 " at %" PRIu64 "%s", t->id, how, t->backing->id, d.width, d.height, d.format, d.type, d.usage, t->over_row,
          t->over_offset, view);
}

static struct enc_trace *trace_encoder(struct obj *cb, char kind) {
    struct enc_trace *t = cb && cb->trace ? calloc(1, sizeof *t) : NULL;
    if (t) t->kind = kind, t->ordinal = ++cb->trace->encoders;
    return t;
}

static void trace_bind(struct enc_trace *t, uint32_t id) {
    if (!t || !id) return;
    for (uint32_t i = 0; i < t->texture_count; i++)
        if (t->textures[i] == id) return;
    if (t->texture_count < 16) t->textures[t->texture_count++] = id;
    else t->textures_more++;
}

static void trace_scissor(struct enc_trace *t, const uint64_t a[4]) {
    if (!t) return;
    const uint64_t box[4] = {a[0], a[1], a[0] + a[2], a[1] + a[3]};
    if (!t->scissors++) {
        memcpy(t->box, box, sizeof box);
        return;
    }
    for (int i = 0; i < 2; i++) {
        if (box[i] < t->box[i]) t->box[i] = box[i];
        if (box[i + 2] > t->box[i + 2]) t->box[i + 2] = box[i + 2];
    }
}

static void trace_op(struct enc_trace *t, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void trace_op(struct enc_trace *t, const char *format, ...) {
    if (!t) return;
    char piece[160];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(piece, sizeof piece, format, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof piece) n = (int)sizeof piece - 1;
    if (t->ops_length + (size_t)n + 2 > sizeof t->ops) {
        t->ops_more++;
        return;
    }
    if (t->ops_length) t->ops[t->ops_length++] = ' ';
    memcpy(t->ops + t->ops_length, piece, (size_t)n + 1);
    t->ops_length += (size_t)n;
}

/* At an encoder's end: its piece of its command buffer's text; the encoder's trace is done. */
static void trace_encoder_end(struct conn *c, struct obj *e) {
    struct enc_trace *t = e->etrace;
    struct cb_trace *ct = e->cb ? e->cb->trace : NULL;
    e->etrace = NULL;
    if (!t || !ct) {
        free(t);
        return;
    }
    char list[16 * 14 + 32] = "";
    size_t at = 0;
    for (uint32_t i = 0; i < t->texture_count && at < sizeof list; i++) {
        struct obj *x = lookup(c, t->textures[i], K_TEXTURE);
        trace_describe(c, x);
        const bool written = x && x->backing && x->backing->guest_writes && x->backing->guest_write_us >= ct->began_us;
        const bool replaced = x && x->replaced_us && x->replaced_us >= ct->began_us;
        at += (size_t)snprintf(list + at, sizeof list - at, "%st%u%s%s", i ? " " : " {", t->textures[i], written ? "*" : "", replaced ? "+" : "");
    }
    if (t->texture_count && at < sizeof list) {
        if (t->textures_more) at += (size_t)snprintf(list + at, sizeof list - at, " +%u binds", t->textures_more);
        if (at < sizeof list) snprintf(list + at, sizeof list - at, "}");
    }
    char box[96] = "";
    if (t->scissors)
        snprintf(box, sizeof box, " sc%u[%" PRIu64 ",%" PRIu64 " %" PRIu64 "x%" PRIu64 "]", t->scissors, t->box[0], t->box[1],
                 t->box[2] - t->box[0], t->box[3] - t->box[1]);
    char barriers[24] = "";
    if (t->barriers) snprintf(barriers, sizeof barriers, " mb%u", t->barriers);
    char more[24] = "";
    if (t->ops_more) snprintf(more, sizeof more, " +%u more", t->ops_more);
    const char *gap = ct->length ? "; " : "";
    if (t->kind == 'R')
        text_add(&ct->text, &ct->length, &ct->capacity, "%se%u R %s d%u%s%s%s", gap, t->ordinal, t->head, t->draws, box, barriers, list);
    else if (t->kind == 'C')
        text_add(&ct->text, &ct->length, &ct->capacity, "%se%u C d%u%s%s", gap, t->ordinal, t->dispatches, barriers, list);
    else
        text_add(&ct->text, &ct->length, &ct->capacity, "%se%u B %s%s%s", gap, t->ordinal, t->ops_length ? t->ops : "(nothing)", more, list);
    free(t);
}

/* A dump: texture t's level 0, slice 0 copied into a buffer of the app's by a blit at this point of cb, for the completion to
 * write. what: the attachment (a0..a7), or "before" (a framebuffer before the first pass that loads it). */
static void trace_dump(struct conn *c, struct obj *cb, struct obj *t, uint32_t ordinal, const char *what) {
    struct trace_state *tr = &c->tr;
    struct cb_trace *ct = cb->trace;
    struct NmbTextureDescriptor d;
    nmb_texture_describe(t->handle, &d);
    const uint32_t bytes = texel_bytes(d.format);
    if (!bytes || d.type != 2 || d.samples > 1 || !d.width || !d.height || d.width > 16384 || d.height > 16384) return;
    const uint64_t row = d.width * bytes, length = row * d.height;
    if (tr->dump_bytes + length > tr->dump_max || tr->dump_files >= 4000) {
        if (!tr->dump_refused++)
            logf_("trace: dumps stop at %u files, %.1f MiB (dumpmax %.0f MiB)", tr->dump_files, tr->dump_bytes / 1048576.0,
                  tr->dump_max / 1048576.0);
        return;
    }
    if (ct->dump_count == ct->dump_capacity) {
        const size_t capacity = ct->dump_capacity ? ct->dump_capacity * 2 : 16;
        struct cb_dump *grown = realloc(ct->dumps, capacity * sizeof *grown);
        if (!grown) return;
        ct->dumps = grown, ct->dump_capacity = capacity;
    }
    NmbBuffer *b = nmb_buffer_new(c->device, length, 0, NULL);
    NmbEncoder *e = b ? nmb_blit_encoder_new(cb->handle) : NULL;
    const uint64_t origin[3] = {0, 0, 0}, size[3] = {d.width, d.height, 1};
    bool ok = e && nmb_blit_texture_to_buffer(e, t->handle, 0, 0, origin, size, b, 0, row, length);
    if (e) ok = nmb_encoder_end(e) && ok;
    if (!ok) {
        if (tr->dump_refused++ < 4) logf_("trace: command buffer %u: no dump of texture %u: %s", cb->id, t->id, bridge_error());
        if (b) nmb_buffer_release(b);
        return;
    }
    struct cb_dump *out = &ct->dumps[ct->dump_count++];
    out->buffer = b, out->length = length;
    snprintf(out->name, sizeof out->name, "cb%06u-e%03u-%s-t%u-%" PRIu64 "x%" PRIu64 "-f%" PRIu64 ".raw", cb->id, ordinal, what, t->id,
             d.width, d.height, d.format);
    tr->dump_bytes += length;
    tr->dump_files++;
}

/* On the completion's thread, after UG_CB_DONE: the dumps into their files (done: the command buffer completed), their buffers
 * released. */
static void trace_write_dumps(struct conn *c, struct obj *cb, bool done) {
    struct cb_trace *ct = cb->trace;
    if (!ct->dump_count) return;
    uint64_t bytes = 0;
    unsigned written = 0;
    for (size_t i = 0; i < ct->dump_count; i++) {
        struct cb_dump *d = &ct->dumps[i];
        const void *texels = done ? nmb_buffer_contents(d->buffer) : NULL;
        char path[sizeof c->tr.dir + 160];
        snprintf(path, sizeof path, "%s/ddgpu-dumps/%s", c->tr.dir, d->name);
        FILE *f = texels ? fopen(path, "wb") : NULL;
        if (f) {
            if (fwrite(texels, 1, d->length, f) == d->length) written++, bytes += d->length;
            fclose(f);
        }
        nmb_buffer_release(d->buffer);
        d->buffer = NULL;
    }
    atomic_fetch_add(&c->tr.dumps_written, written);
    logf_("trace: command buffer %u: %u of %zu dumps written to ddgpu-dumps/ (%.1f MiB)%s", cb->id, written, ct->dump_count,
          bytes / 1048576.0, done ? "" : " (it failed: none)");
    ct->dump_count = 0;
}

static void trace_free(struct cb_trace *t) {
    if (!t) return;
    for (size_t i = 0; i < t->dump_count; i++)
        if (t->dumps[i].buffer) nmb_buffer_release(t->dumps[i].buffer);
    free(t->dumps);
    free(t->text);
    free(t);
}

/* UG_CB_NEW: a command buffer begun while the trace runs is traced (and dumps while dumps are left). */
static void trace_begin(struct conn *c, struct obj *cb) {
    if (!cb || !c->tr.on || !(cb->trace = calloc(1, sizeof *cb->trace))) return;
    cb->trace->began_us = now_us();
    cb->trace->dump = c->tr.dumps_left > 0;
}

/* UG_CB_COMMIT, after the commit call: the command buffer's lines, and the burst's count. */
static void trace_commit(struct conn *c, struct obj *cb) {
    struct cb_trace *ct = cb->trace;
    struct trace_state *tr = &c->tr;
    if (!ct) return;
    char runtime[320] = "";
    uint64_t m[32];
    if (nmb_device_runtime_metrics && nmb_device_runtime_metrics(c->device, m)) {
        if (tr->metrics_ok)
            snprintf(runtime, sizeof runtime, "; the runtime since the last traced commit: %" PRIu64 " submissions, %" PRIu64 " passes, %"
                     PRIu64 " barriers, %.1f KiB copied, %.1f KiB zeroed, %" PRIu64 " first-use waits", m[1] - tr->metrics[1],
                     m[6] - tr->metrics[6], m[7] - tr->metrics[7], (m[8] - tr->metrics[8]) / 1024.0, (m[9] - tr->metrics[9]) / 1024.0,
                     m[28] - tr->metrics[28]);
        memcpy(tr->metrics, m, sizeof m);
        tr->metrics_ok = true;
    }
    /* the phase-1 words (NativeMetalObjects.h): 11..14 attachment reads in a loop, unslotted, read copies and their bytes; 15..19
     * draws known plain, declaring a framebuffer fetch, observed in a loop, observed through a shadow, unresolved */
    char observed[320] = "";
    uint64_t w[48];
    uint32_t words = 0;
    if (nmb_device_runtime_metrics_v3 && nmb_device_runtime_metrics_v3(c->device, w, 48, &words) && words >= 20) {
        if (tr->observed_ok)
            snprintf(observed, sizeof observed, "; attachments read since the last traced commit: %" PRIu64 " in a loop, %" PRIu64
                     " unslotted, %" PRIu64 " copies (%.1f KiB); draws %" PRIu64 " plain, %" PRIu64 " fetching the framebuffer, %" PRIu64
                     " seen in a loop, %" PRIu64 " through a shadow, %" PRIu64 " unresolved", w[11] - tr->observed[11],
                     w[12] - tr->observed[12], w[13] - tr->observed[13], (w[14] - tr->observed[14]) / 1024.0, w[15] - tr->observed[15],
                     w[16] - tr->observed[16], w[17] - tr->observed[17], w[18] - tr->observed[18], w[19] - tr->observed[19]);
        memcpy(tr->observed, w, sizeof w);
        tr->observed_ok = true;
    }
    const struct obj *t = cb->display_target;
    char head[160];
    if (t)
        snprintf(head, sizeof head, "framebuffer %u through texture %u (its last pass into one), %s", t->backing->id, t->id,
                 cb->display_copied == DISPLAY_COPY_TEXTURE ? "copied at its end" : cb->display_copied ? "its bytes copied at its end"
                                                                                                      : "not copied");
    else
        snprintf(head, sizeof head, "no framebuffer");
    if (tr->pending_length) {
        trace_lines("trace: textures: ", tr->pending, tr->pending_length);
        tr->pending_length = 0;
    }
    char dumps[64] = "";
    if (ct->dump_count) snprintf(dumps, sizeof dumps, "; %zu dumps", ct->dump_count);
    logf_("trace: command buffer %u: %s; %u encoders, %u render passes, %u draws; begun %.1f ms before its commit%s%s%s", cb->id, head,
          ct->encoders, cb->did.render, cb->did.draws, (now_us() - ct->began_us) / 1e3, dumps, runtime, observed);
    char lead[40];
    snprintf(lead, sizeof lead, "trace: cb %u: ", cb->id);
    trace_lines(lead, ct->text ? ct->text : "", ct->length);
    tr->traced++;
    if (!t) return;
    tr->traced_display++;
    if (ct->dump && tr->dumps_left) tr->dumps_left--;
    if (tr->left && !--tr->left) {
        tr->on = false;
        tr->presents_after = 8;
        logf_("trace: burst done: %u command buffers traced, %u of them into a framebuffer; %u dumps (%.1f MiB)%s", tr->traced,
              tr->traced_display, tr->dump_files, tr->dump_bytes / 1048576.0, tr->bursts_left ? "; the next burst is armed" : "");
        if (tr->bursts_left) {
            tr->bursts_left--;
            tr->left = tr->per_burst;
            tr->rearm_us = now_us() + 3000000u;
            tr->presented_count = 0;
        }
    }
}

/* UG_DISPLAY_PRESENT: names what it shows while the trace runs (and for 8 after), and starts a burst at the rate asked. */
#ifndef DDGPU_BEFORE_WS2
static void trace_presented(struct conn *c, struct obj *b, uint32_t copied) {
    struct trace_state *tr = &c->tr;
    if (tr->on || tr->presents_after) {
        if (b)
            logf_("trace: presentation %" PRIu64 ": framebuffer %u, drawn by command buffer %u, from %s", c->display_presents + 1, b->id,
                  atomic_load(&c->display_next_cb), copied == DISPLAY_COPY_TEXTURE ? "the GPU's copy of its render target"
                                                    : copied ? "the GPU's copy of its bytes" : "its bytes");
        else
            logf_("trace: presentation %" PRIu64 ": nothing new", c->display_presents + 1);
        if (!tr->on) tr->presents_after--;
    }
    if (!tr->left || tr->on) return;
    const uint64_t now = now_us();
    tr->presented[tr->presented_count++ % 8] = now;
    if (now < tr->rearm_us || now - tr->began_us < (uint64_t)tr->after_s * 1000000u) return;
    if (tr->rate) {
        if (tr->presented_count < 8) return;
        const uint64_t span = now - tr->presented[tr->presented_count % 8];   /* the oldest of the last 8 */
        if (span * tr->rate > 7000000u) return;
        logf_("trace: burst begins at presentation %" PRIu64 ": the last 8 came in %.0f ms", c->display_presents + 1, span / 1e3);
    } else {
        logf_("trace: burst begins at presentation %" PRIu64 ", %.1f s into the session", c->display_presents + 1,
              (now - tr->began_us) / 1e6);
    }
    tr->on = true;
}
#endif

/* serve(), before the session's reader starts: ddgpu-trace.txt next to the log, if there is one. */
static void trace_settings(struct conn *c, const char *log_path) {
    struct trace_state *tr = &c->tr;
    tr->began_us = now_us();
    const char *slash = log_path ? strrchr(log_path, '/') : NULL;
    if (!slash) return;
    snprintf(tr->dir, sizeof tr->dir, "%.*s", (int)(slash - log_path), log_path);
    char path[sizeof tr->dir + 32];
    snprintf(path, sizeof path, "%s/ddgpu-trace.txt", tr->dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char text[4096];
    const size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = 0;
    for (char *hash = strchr(text, '#'); hash; hash = strchr(hash, '#'))   /* comments to the line's end */
        while (*hash && *hash != '\n') *hash++ = ' ';
    uint32_t cbs = 0, dumps = 0, bursts = 0;
    tr->rate = 12;
    tr->dump_max = 256u << 20;
    char env[768] = "", ignored[256] = "";
    size_t env_at = 0, ignored_at = 0;
    char *save = NULL;
    for (char *token = strtok_r(text, " \t\r\n", &save); token; token = strtok_r(NULL, " \t\r\n", &save)) {
        char *eq = strchr(token, '=');
        const unsigned long value = eq ? strtoul(eq + 1, NULL, 10) : 0;
        const uint32_t v = value > 1000000 ? 1000000 : (uint32_t)value;
        if (eq && eq - token == 5 && !strncmp(token, "trace", 5)) cbs = v;
        else if (eq && eq - token == 4 && !strncmp(token, "rate", 4)) tr->rate = v;
        else if (eq && eq - token == 5 && !strncmp(token, "after", 5)) tr->after_s = v;
        else if (eq && eq - token == 4 && !strncmp(token, "dump", 4)) dumps = v;
        else if (eq && eq - token == 7 && !strncmp(token, "dumpmax", 7)) tr->dump_max = (uint64_t)v << 20;
        else if (eq && eq - token == 6 && !strncmp(token, "bursts", 6)) bursts = v;
        else if (eq && eq - token == 4 && !strncmp(token, "hold", 4)) c->hold_passes = v;   /* WS2 part 4 */
        else if (eq && eq - token == 6 && !strncmp(token, "holdms", 6)) c->hold_ms = v > 10000 ? 10000 : v;
        else if (eq && eq - token == 7 && !strncmp(token, "handoff", 7)) c->handoff_off = v == 0;   /* gp46, "surface hand-off" */
        else if (eq && eq - token == 5 && !strncmp(token, "ycbcr", 5)) c->ycbcr_off = v == 0;       /* gp47, "video frames" */
        else if (eq && eq - token == 6 && !strncmp(token, "flight", 6)) c->flight_off = v == 0;     /* gp48, "frames in flight" */
        else if (eq && eq - token == 6 && !strncmp(token, "fences", 6)) c->fences_off = v == 0;     /* task 12, "fences" */
        else if (eq && eq - token == 8 && !strncmp(token, "flightms", 8)) c->flight_wait_ms = v < 1 ? 1 : v > 30000 ? 30000 : v;
        else if (eq && eq - token == 6 && !strncmp(token, "device", 6) && !strcmp(eq + 1, "shared")) c->shared_device = true;
        else if (eq && eq - token == 6 && !strncmp(token, "device", 6) && !strcmp(eq + 1, "own")) c->shared_device = false;
        else if (eq && eq > token && (!strncmp(token, "METAL2VULKAN_", 13) || !strncmp(token, "SHENG_", 6))) {
            *eq = 0;
            pthread_mutex_lock(&device_mu);   /* the session's device opens after this (a device a session) */
            setenv(token, eq + 1, 1);
            pthread_mutex_unlock(&device_mu);
            if (env_at < sizeof env)
                env_at += (size_t)snprintf(env + env_at, sizeof env - env_at, "%s%s=%s", env_at ? ", " : "", token, eq + 1);
        } else if (ignored_at < sizeof ignored) {
            ignored_at += (size_t)snprintf(ignored + ignored_at, sizeof ignored - ignored_at, "%s'%s'", ignored_at ? ", " : "", token);
        }
    }
    tr->per_burst = tr->left = cbs;
    tr->bursts_left = cbs ? bursts : 0;
    tr->dumps_left = dumps < cbs ? dumps : cbs;
    tr->on = cbs && !tr->rate && !tr->after_s;
    if (tr->dumps_left) {
        snprintf(path, sizeof path, "%s/ddgpu-dumps", tr->dir);
        if (mkdir(path, 0755) && errno != EEXIST) {
            logf_("trace: no directory %s for the dumps: %s", "ddgpu-dumps", strerror(errno));
            tr->dumps_left = 0;
        }
    }
    char what[320] = "no trace", when[80];
    if (tr->rate) snprintf(when, sizeof when, "once 8 presentations in a row come at %u a second or more", tr->rate);
    else snprintf(when, sizeof when, "from the start");
    if (cbs)
        snprintf(what, sizeof what, "trace %u command buffers into a framebuffer %s, %u s into the session or later, then %u more bursts; "
                 "dump %u of them (at most %" PRIu64 " MiB)%s", cbs, when, tr->after_s, tr->bursts_left, tr->dumps_left,
                 tr->dump_max >> 20, tr->on ? "; on now" : "");
    logf_("trace: ddgpu-trace.txt: %s; environment: %s%s%s; held presentations (WS2 part 4): after %u render passes, %u ms%s; "
          "device: %s; surface hand-off: %s; video frames: %s; frames in flight: %s (a presentation waits for its command buffer at "
          "most %u ms); fences: %s", what, env_at ? env : "nothing set", ignored_at ? "; ignored: " : "", ignored,
          c->hold_passes, c->hold_ms, c->hold_passes ? "" : " (off)",
          c->shared_device ? "the process's one, kept (device=shared)" : "the session's own", c->handoff_off ? "off (handoff=0)" : "on",
          c->ycbcr_off ? "not converted (ycbcr=0)" : "converted", c->flight_off ? "off (flight=0)" : "offered", c->flight_wait_ms,
          c->fences_off ? "off (fences=0)" : "made");
}

/* ---- presenting ---- */

static int32_t present(struct conn *c, struct obj *t, struct ug_presented *out) {
    struct NmbTextureDescriptor d;
    nmb_texture_describe(t->handle, &d);
    if (d.type != 2 || (d.format != 80 && d.format != 70) || !d.width || !d.height || d.width > 8192 || d.height > 8192) {
        logf_("present: texture %u is not a 2D BGRA8Unorm or RGBA8Unorm texture (type %" PRIu64 ", format %" PRIu64 ")", t->id, d.type,
              d.format);
        return -1;
    }
    if (c->last_commit) nmb_command_buffer_wait(c->last_commit->handle, 2000);   /* what was committed before it is drawn */
    uint64_t t0 = now_us();
    const uint64_t row = d.width * 4, bytes = row * d.height;
    uint8_t *pixels = scratch(c, bytes);
    const uint64_t region[6] = {0, 0, 0, d.width, d.height, 1};
    if (!pixels || !nmb_texture_get_bytes(t->handle, pixels, row, bytes, bytes, region, 0, 0)) {
        logf_("present: readback of texture %u failed: %s", t->id, bridge_error());
        return -1;
    }
    out->readback_us = now_us() - t0;
    t0 = now_us();
    pthread_mutex_lock(&surface_mu);
    /* The app shows the overlay when the session begins: the first present waits up to 2 s for its surface, later ones not at all
     * (the overlay may be gone). */
    if (!c->presents++) {
        struct timespec deadline;
        deadline_after(&deadline, 2000);
        while (!window && pthread_cond_timedwait(&surface_cv, &surface_mu, &deadline) != ETIMEDOUT) {}
    }
    int32_t status = 1;   /* no surface: the overlay is hidden or not made yet */
    if (display_owner && display_owner != c) {
        status = 3;   /* the overlay shows another session's display (an app's session next to WindowServer's) */
    } else if (window) {
        if (window_width != (int)d.width || window_height != (int)d.height || window_format != WINDOW_FORMAT_RGBA_8888) {
            ANativeWindow_setBuffersGeometry(window, (int32_t)d.width, (int32_t)d.height, WINDOW_FORMAT_RGBA_8888);
            window_width = (int)d.width;
            window_height = (int)d.height;
            window_format = WINDOW_FORMAT_RGBA_8888;
        }
        ANativeWindow_Buffer buffer;
        status = 2;
        if (ANativeWindow_lock(window, &buffer, NULL) == 0) {
            int w = buffer.width < (int)d.width ? buffer.width : (int)d.width;
            int h = buffer.height < (int)d.height ? buffer.height : (int)d.height;
            bool swap = d.format == 80;   /* BGRA to the window's RGBA */
            for (int y = 0; y < h; y++) {
                const uint32_t *src = (const uint32_t *)(pixels + (uint64_t)y * row);
                uint32_t *dst = (uint32_t *)buffer.bits + (size_t)y * (size_t)buffer.stride;
                if (!swap) {
                    memcpy(dst, src, (size_t)w * 4);
                    continue;
                }
                for (int x = 0; x < w; x++) {
                    uint32_t p = src[x];
                    dst[x] = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
                }
            }
            ANativeWindow_unlockAndPost(window);
            status = 0;
        }
    }
    pthread_mutex_unlock(&surface_mu);
    out->post_us = now_us() - t0;
    return status;
}

/* ---- the display (WS2 part 1) ----
 * The guest's WindowServer composites into the display's framebuffers (IOSurfaces it names 'CA Framebuffer') on this GPU, and until
 * now every frame went back over vsock (the write-back) for the guest's display driver to copy and its display stream to bring here
 * again as tiles: gp27's 'CA Framebuffer' was 279 of the 290 MiB sent down, at 70-80 MiB/s, 12-26 ms per command buffer. Now the
 * guest marks those imports (UG_OBJECT_DISPLAY): they stay here like UG_OBJECT_KEEP's buffers, and at each of its presentations
 * (SkyLight's commitAndWaitUntilSubmitted, followed by its swap; UG_DISPLAY_PRESENT, which the guest sends once that command buffer is
 * done) the framebuffer the GPU wrote last is copied into the overlay surface, which RemoteGpu.java lays over the VM's screen while
 * displaySize says a session shows the display.
 * - Which framebuffer: the completions note the framebuffer the command buffer's last render pass drew into (or, without one, the
 *   last display framebuffer it may write: its written range, as for the write-back) before its UG_CB_DONE, so the presentation the
 *   guest sends after it finds that one. None since the last presentation (a presentation that wrote only another surface, a
 *   capture): nothing to copy, the surface shows it already.
 * - The copy is the whole picture: a damage rectangle would miss what the range tracking misses (gp27's E: 12 KiB in 180 s).
 * - The surface's buffers are the framebuffer's size in RGBX (alpha ignored), BGRA swapped to RGBA; SurfaceFlinger scales them to the
 *   view. No surface (the activity stopped, the screen off): nothing is copied, and the framebuffer is remembered (display_last) so a
 *   new surface shows it at once (setSurface), without waiting for the guest's next frame.
 * - The executor does the copy, after the framebuffer's command buffer is done (the guest waits for that before it presents), and
 *   any later record waits for it: a command buffer that draws into the same framebuffer again cannot run during the copy.
 *
 * WS2 part 2, "the GPU's copy". Part 1 copied the framebuffer's bytes on the CPU (invalidated first, under the buffer's lock), and
 * gp35's drag showed every other frame (one of the two framebuffers) wrong inside the damage: the dragged window a white rectangle
 * without its contents, and none of the layers drawn after it (the menu bar's items, the Dock), with no refused command and no
 * failed command buffer. The bytes the CPU read were not what the render passes left in the render target. That can be the GPU's
 * writes not yet visible to the CPU when the completion is seen (cached memory, a barrier), the runtime holding the texture in an
 * image of its own (metal2vulkan's copy form, for a texture over a buffer it cannot hold in place) whose copy back to the bytes is
 * missing, or the rendering itself. So the picture now comes from the GPU:
 * - The commit of a command buffer whose render pass drew into a framebuffer (display_target) adds one blit as its last command: the
 *   target's texels (level 0, slice 0, the framebuffer's size) into the framebuffer's display_copy, rows at its pitch. Being in the
 *   same command buffer after the passes, it reads what they left in the texture, in whichever form the runtime holds it, and a
 *   buffer's copy reaches the host at the command buffer's end as the write-back's reads do. A target that is no whole 4-byte picture
 *   of the framebuffer (another size, a place off its start, another pitch), or whose blit is refused, copies the framebuffer's bytes
 *   instead (the runtime copies a texture's image back before a command that reaches its buffer).
 * - The presentation copies display_copy into the surface (invalidated first where cached and not coherent) and compares every 8th
 *   row of the framebuffer's bytes, read as part 1 read them, with it. A presentation where they differ is answered with
 *   UG_DISPLAY_BYTES_BEHIND and counted (the summary every 256 presentations, the session line), and the first 8 are logged with what
 *   the GPU reads in the framebuffer's bytes then (a copy on the app's own queue) and what the CPU reads again after that, which tell
 *   the causes apart: the GPU finds the picture there (its writes reached the memory; the CPU read them late, or reads stale lines),
 *   or it does not (the bytes never got them: the runtime's copy back).
 * - A command buffer that wrote a framebuffer with no render pass (a blit) has no copy: its presentation copies the bytes as part 1.
 * The cost: one blit of the framebuffer a frame on the GPU (the guest's wait includes it) and a buffer of its size per framebuffer. */

enum { DISPLAY_ROW_STEP = 8 };   /* the presentation compares every 8th row of the framebuffer's bytes with the GPU's copy */

/* The commit's part (see above): cb's GPU copy of its render target's framebuffer as its last command, on the executor, before
 * nmb_command_buffer_commit; cb->display_copied says what it added. */
static void display_copy_encode(struct conn *c, struct obj *cb) {
    struct obj *t = cb->display_target, *b = t ? t->backing : NULL;
    if (!b || !atomic_load(&b->display)) return;
    const uint64_t length = (uint64_t)b->display_row * b->display_height;
    const char *why = NULL;
    if (!b->display_copy) {
        const bool cached = nmb_buffer_new_cached && nmb_buffer_host_cached;
        b->display_copy = (cached ? nmb_buffer_new_cached : nmb_buffer_new)(c->device, length, 0, NULL);
        b->display_copy_cached = b->display_copy && cached ? (uint8_t)nmb_buffer_host_cached(b->display_copy) : 0;
        if (!b->display_copy) why = "no buffer for it";
    }
    struct NmbTextureDescriptor d;
    nmb_texture_describe(t->handle, &d);
    const bool whole = d.type == 2 && (d.format == 70 || d.format == 71 || d.format == 80 || d.format == 81) &&
                       d.width == b->display_width && d.height == b->display_height && !t->over_offset && t->over_row == b->display_row;
    NmbEncoder *e = b->display_copy ? nmb_blit_encoder_new(cb->handle) : NULL;
    uint8_t copied = 0;
    if (e && whole) {
        const uint64_t origin[3] = {0, 0, 0}, size[3] = {b->display_width, b->display_height, 1};
        if (nmb_blit_texture_to_buffer(e, t->handle, 0, 0, origin, size, b->display_copy, 0, b->display_row, length)) copied = DISPLAY_COPY_TEXTURE;
    }
    if (e && !copied && nmb_blit_copy_buffer(e, b->handle, 0, b->display_copy, 0, length)) copied = DISPLAY_COPY_BYTES;
    if (e && !copied) why = bridge_error();
    if (e && !nmb_encoder_end(e)) copied = 0, why = bridge_error();
    if (b->display_copy && !e) why = bridge_error();
    cb->display_copied = copied;
    if (copied == DISPLAY_COPY_TEXTURE) c->display_copies_texture++;
    else if (copied == DISPLAY_COPY_BYTES) c->display_copies_bytes++;
    else if (c->display_copies_refused++ < 4)
        logf_("display: framebuffer %u: the GPU's copy at command buffer %u's end was refused: %s; its presentation copies its bytes",
              b->id, cb->id, why ? why : "the bridge gave no reason");
    if (copied) b->display_copy_texture = copied == DISPLAY_COPY_TEXTURE ? t->id : 0;
}

/* What a presentation's compare found: the rows compared and those differing; the first such row, its first differing pixel's
 * column, and that pixel in the framebuffer's bytes and in the GPU's copy. */
struct display_check {
    uint32_t rows, behind, first_row, first_column, bytes_pixel, copy_pixel;
};

/* Every DISPLAY_ROW_STEP-th row of the framebuffer's bytes (from: NULL, as the CPU reads them, invalidated first; else those bytes)
 * against the GPU's copy; the rows that differ. */
static uint32_t display_compare(struct obj *b, const uint8_t *from, const uint8_t *copy, struct display_check *k) {
    const uint64_t row = b->display_row, bytes = (uint64_t)b->display_width * 4;
    uint32_t behind = 0;
    if (!from) pthread_mutex_lock(&b->mu);
    for (uint32_t y = 0; y < b->display_height; y += DISPLAY_ROW_STEP) {
        const uint64_t at = (uint64_t)y * row;
        if (!from) wb_invalidate(b, at, at + bytes);
        const uint8_t *mine = (from ? from : b->contents) + at;
        if (k) k->rows++;
        if (!memcmp(mine, copy + at, bytes)) continue;
        if (!behind++ && k) {
            uint32_t x = 0;
            while (x + 1 < b->display_width && !memcmp(mine + x * 4, copy + at + x * 4, 4)) x++;
            k->first_row = y, k->first_column = x;
            memcpy(&k->bytes_pixel, mine + x * 4, 4);
            memcpy(&k->copy_pixel, copy + at + x * 4, 4);
        }
    }
    if (!from) pthread_mutex_unlock(&b->mu);
    if (k) k->behind += behind;
    return behind;
}

#ifndef DDGPU_BEFORE_WS2
/* For a difference logged: what the GPU reads in the framebuffer's bytes now (a copy into a buffer of its own on the app's queue,
 * waited for) and then the CPU again, each against the GPU's copy in the rows compared: 1 the same, 0 not, -1 not known. Under
 * surface_mu, on the executor. A copy not done in 2 s is left to the GPU with its buffer (not released). */
static void display_probe(struct conn *c, struct obj *b, const uint8_t *copy, int *gpu_same, int *cpu_same) {
    *gpu_same = *cpu_same = -1;
    if (!c->probe_queue) c->probe_queue = nmb_queue_new(c->device);
    NmbQueue *queue = c->probe_queue;
    const uint64_t length = (uint64_t)b->display_row * b->display_height;
    const bool cached = nmb_buffer_new_cached && nmb_buffer_host_cached;
    NmbBuffer *probe = queue ? (cached ? nmb_buffer_new_cached : nmb_buffer_new)(c->device, length, 0, NULL) : NULL;
    NmbCommandBuffer *cb = probe ? nmb_command_buffer_new(queue) : NULL;
    NmbEncoder *e = cb ? nmb_blit_encoder_new(cb) : NULL;
    bool ok = e && nmb_blit_copy_buffer(e, b->handle, 0, probe, 0, length);
    if (e) ok = nmb_encoder_end(e) && ok;
    const bool committed = ok && nmb_command_buffer_commit(cb);
    if (committed && nmb_command_buffer_wait(cb, 2000) != 0) {
        logf_("display: framebuffer %u: the app's copy of its bytes was not done in 2 s", b->id);
        return;
    }
    if (committed && nmb_command_buffer_status(cb) == 4) {
        if (!(cached && nmb_buffer_host_cached(probe) == 2) || nmb_buffer_invalidate(probe, 0, length)) {
            *gpu_same = !display_compare(b, nmb_buffer_contents(probe), copy, NULL);
            *cpu_same = !display_compare(b, NULL, copy, NULL);
        }
    }
    if (cb) nmb_command_buffer_release(cb);
    if (probe) nmb_buffer_release(probe);
}
#endif

/* Copies the display framebuffer b into the surface, from the GPU's copy (from_copy) or its bytes, and with a copy compares the two
 * (check): UG_DISPLAY_SHOWN, _NO_SURFACE or _SURFACE_FAILED. Under surface_mu. */
static int32_t display_show_locked(struct obj *b, bool from_copy, struct ug_presented *out, struct display_check *check) {
    if (!window) return UG_DISPLAY_NO_SURFACE;
    const int w = (int)b->display_width, h = (int)b->display_height;
    if (window_width != w || window_height != h || window_format != WINDOW_FORMAT_RGBX_8888) {
        ANativeWindow_setBuffersGeometry(window, w, h, WINDOW_FORMAT_RGBX_8888);
        window_width = w, window_height = h, window_format = WINDOW_FORMAT_RGBX_8888;
    }
    const uint64_t t0 = now_us(), length = (uint64_t)b->display_row * b->display_height;
    const uint8_t *copy = NULL;
    if (from_copy && b->display_copy && (b->display_copy_cached != 2 || nmb_buffer_invalidate(b->display_copy, 0, length)))
        copy = nmb_buffer_contents(b->display_copy);
    if (copy && check) display_compare(b, NULL, copy, check);
    ANativeWindow_Buffer buffer;
    if (ANativeWindow_lock(window, &buffer, NULL) != 0) return UG_DISPLAY_SURFACE_FAILED;
    const int cw = buffer.width < w ? buffer.width : w, ch = buffer.height < h ? buffer.height : h;
    const bool swap = b->display_format == UG_FOURCC_BGRA;
    if (!copy) {
        pthread_mutex_lock(&b->mu);
        wb_invalidate(b, 0, (uint64_t)b->display_row * (uint64_t)ch);
    }
    const uint8_t *from = copy ? copy : b->contents;
    for (int y = 0; y < ch; y++) {
        const uint32_t *src = (const uint32_t *)(from + (uint64_t)y * b->display_row);
        uint32_t *dst = (uint32_t *)buffer.bits + (size_t)y * (size_t)buffer.stride;
        if (!swap) {
            memcpy(dst, src, (size_t)cw * 4);
            continue;
        }
        for (int x = 0; x < cw; x++) {
            const uint32_t p = src[x];
            dst[x] = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
        }
    }
    if (!copy) pthread_mutex_unlock(&b->mu);
    const uint64_t t1 = now_us();
    ANativeWindow_unlockAndPost(window);
    out->readback_us = t1 - t0;
    out->post_us = now_us() - t1;
    return UG_DISPLAY_SHOWN;
}

/* WS2 part 5 (the screen off and on): a new surface, under surface_mu (setSurface). It shows the display's last frame at once, before
 * the guest's next presentation, from where that presentation took it (the GPU's copy, or the bytes): the frame the guest presented
 * last, also when it came while there was no surface. After presentations without a surface, a line says how long the surface was
 * away and what it shows now. */
static void display_surface_back_locked(void) {
    struct obj *b = display_last;
    int32_t status = -1;
    struct ug_presented shown = {0};
    if (b) status = display_show_locked(b, display_last_copied, &shown, NULL);
    if (surface_gone_us || surface_gone_presentations) {
        char head[96];
        if (surface_gone_us) snprintf(head, sizeof head, "is back after %.1f s", (now_us() - surface_gone_us) / 1e6);
        else snprintf(head, sizeof head, "came for the first time");
        if (b)
            logf_("display: the overlay's surface %s: %" PRIu64 " presentations came without it; it shows the last one, presentation "
                  "%" PRIu64 " (framebuffer %u), at once from %s: %s", head, surface_gone_presentations, display_last_presentation, b->id,
                  display_last_copied ? "the GPU's copy" : "its bytes", status == UG_DISPLAY_SHOWN ? "shown" : "the surface refused it");
        else if (atomic_load(&display_size))
            logf_("display: the overlay's surface %s: nothing to show yet", head);
    }
    surface_gone_us = 0, surface_gone_presentations = 0;
}

/* WS2 part 5: the display's last frame (display_last, from where its presentation took it) into a BMP file (24 bits, top-down rows),
 * with or without a surface: RemoteGpu.snapDisplay, ShellControl's displaysnap, for a look at what the overlay shows or would show
 * while the screen is off. The rows are copied under surface_mu and written after it. The answer is a line saying what was written
 * (also logged); with no path, only which presentation and framebuffer it would write (not logged: the host test polls it). */
JNIEXPORT jstring JNICALL Java_dev_darwindroid_app_RemoteGpu_snapDisplay(JNIEnv *env, jclass cls, jstring path_string) {
    (void)cls;
    const char *path = path_string ? (*env)->GetStringUTFChars(env, path_string, NULL) : NULL;
    char line[600];
    uint8_t *rows = NULL;
    uint32_t w = 0, h = 0, id = 0, stride = 0;
    uint64_t presentation = 0, away_us = 0, without = 0;
    bool copied = false, there = false;
    pthread_mutex_lock(&surface_mu);
    struct obj *b = display_last;
    there = window != NULL;
    away_us = surface_gone_us ? now_us() - surface_gone_us : 0;
    without = surface_gone_presentations;
    if (b && b->display_width && b->display_height) {
        w = b->display_width, h = b->display_height, id = b->id, presentation = display_last_presentation;
        stride = (w * 3 + 3) & ~3u;
        rows = path ? calloc(h, stride) : NULL;
        const uint64_t length = (uint64_t)b->display_row * h;
        const uint8_t *from = NULL;
        if (rows && display_last_copied && b->display_copy &&
            (b->display_copy_cached != 2 || nmb_buffer_invalidate(b->display_copy, 0, length))) {
            from = nmb_buffer_contents(b->display_copy);
            copied = from != NULL;
        }
        if (rows && !from) {
            pthread_mutex_lock(&b->mu);
            wb_invalidate(b, 0, length);
            from = b->contents;
        }
        const bool bgra = b->display_format == UG_FOURCC_BGRA;
        for (uint32_t y = 0; rows && from && y < h; y++) {
            const uint8_t *src = from + (uint64_t)y * b->display_row;
            uint8_t *dst = rows + (size_t)y * stride;
            for (uint32_t x = 0; x < w; x++, src += 4, dst += 3) {
                dst[0] = bgra ? src[0] : src[2], dst[1] = src[1], dst[2] = bgra ? src[2] : src[0];   /* BMP: B, G, R */
            }
        }
        if (rows && !copied) pthread_mutex_unlock(&b->mu);
    }
    pthread_mutex_unlock(&surface_mu);
    char surface[128];
    if (there) snprintf(surface, sizeof surface, "the overlay has its surface");
    else if (away_us) snprintf(surface, sizeof surface, "no surface for %.1f s, %" PRIu64 " presentations since", away_us / 1e6, without);
    else snprintf(surface, sizeof surface, "no surface yet, %" PRIu64 " presentations without one", without);
    if (!path && w) {   /* no file: only what it would write */
        snprintf(line, sizeof line, "display snapshot (no file): presentation %" PRIu64 " (framebuffer %u), %ux%u; %s", presentation, id, w,
                 h, surface);
    } else if (!path) {
        snprintf(line, sizeof line, "display snapshot (no file): no session has presented the display; %s", surface);
    } else if (!rows) {
        snprintf(line, sizeof line, "display snapshot: nothing written to %s: %s; %s", path,
                 b ? "no memory for the copy" : "no session has presented the display", surface);
    } else {
        FILE *f = fopen(path, "wb");
        const uint32_t image = stride * h, size = 54 + image;
        uint8_t header[54] = {'B', 'M'};
        const uint32_t fields[] = {size, 0, 54, 40, w, (uint32_t)-(int32_t)h};
        memcpy(header + 2, &fields[0], 4), memcpy(header + 6, &fields[1], 4), memcpy(header + 10, &fields[2], 4);
        memcpy(header + 14, &fields[3], 4), memcpy(header + 18, &fields[4], 4), memcpy(header + 22, &fields[5], 4);
        header[26] = 1, header[28] = 24;   /* one plane, 24 bits a pixel, no compression */
        memcpy(header + 34, &image, 4);
        bool written = f && fwrite(header, 1, sizeof header, f) == sizeof header && fwrite(rows, 1, image, f) == image;
        if (f && fclose(f) != 0) written = false;
        if (written)
            snprintf(line, sizeof line, "display snapshot: %s: presentation %" PRIu64 " (framebuffer %u), %ux%u, from %s; %s", path,
                     presentation, id, w, h, copied ? "the GPU's copy" : "its bytes", surface);
        else
            snprintf(line, sizeof line, "display snapshot: %s could not be written: %s", path, strerror(errno));
    }
    free(rows);
    if (path) logf_("%s", line);
    jstring answer = (*env)->NewStringUTF(env, line);
    if (path) (*env)->ReleaseStringUTFChars(env, path_string, path);
    return answer;
}

#ifndef DDGPU_BEFORE_WS2
static const char *display_same(int same) { return same > 0 ? "the picture" : same == 0 ? "not the picture" : "not known"; }

/* Framebuffer b on the overlay, on the executor, as presentation `presentation` (a held one's own number when it is shown later, WS2
 * part 4): from the GPU's copy when its command buffer made one (copied), with WS2 part 2's compare. UG_DISPLAY_* with
 * UG_DISPLAY_BYTES_BEHIND or'd in. */
static int32_t display_show(struct conn *c, struct obj *b, uint32_t copied, uint64_t presentation, struct ug_presented *out) {
    const bool from_copy = copied && b->display_copy;
    pthread_mutex_lock(&surface_mu);
    const bool first = !atomic_load(&display_size);
    struct obj *old = NULL;
    if (display_last != b) {
        old = display_last;
        display_last = obj_ref(b);
    }
    display_last_copied = from_copy;
    atomic_store(&display_size, b->display_width << 16 | b->display_height);
    struct display_check check = {0};
    int32_t status = display_show_locked(b, from_copy, out, from_copy ? &check : NULL);
    display_last_presentation = presentation;   /* WS2 part 5 */
    if (status == UG_DISPLAY_NO_SURFACE) surface_gone_presentations++;
    int gpu_same = -1, cpu_same = -1;
    if (check.behind && c->display_behind_logged < 8) display_probe(c, b, nmb_buffer_contents(b->display_copy), &gpu_same, &cpu_same);
    pthread_mutex_unlock(&surface_mu);
    obj_put(old);
    if (status == UG_DISPLAY_SHOWN) {
        if (from_copy) c->display_from_copy++;
        else c->display_from_bytes++;
    }
    c->display_rows_compared += check.rows;
    c->display_rows_behind += check.behind;
    for (int i = 0; i < 4; i++) {
        if (c->display_fb[i].id && c->display_fb[i].id != b->id) continue;
        c->display_fb[i].id = b->id;
        c->display_fb[i].shown += status == UG_DISPLAY_SHOWN;
        c->display_fb[i].behind += check.behind != 0;
        break;
    }
    if (check.behind) {
        c->display_behind++;
        status |= UG_DISPLAY_BYTES_BEHIND;
        if (c->display_behind_logged++ < 8)
            logf_("display: presentation %" PRIu64 ", framebuffer %u: its bytes are behind the GPU's copy (made from %s %u) in %u of %u "
                  "rows compared (first row %u, column %u: bytes %08x, copy %08x); the GPU reads in its bytes now %s, the CPU again %s: "
                  "%s", presentation, b->id, b->display_copy_texture ? "texture" : "its bytes, buffer",
                  b->display_copy_texture ? b->display_copy_texture : b->id, check.behind, check.rows, check.first_row,
                  check.first_column, check.bytes_pixel, check.copy_pixel, display_same(gpu_same), display_same(cpu_same),
                  gpu_same > 0 ? (cpu_same > 0 ? "the GPU's writes reached the memory, the CPU read it before they did"
                                               : "the GPU's writes reached the memory, the CPU's view of it is stale")
                  : gpu_same == 0 ? "the bytes never got the render target's writes (the runtime's copy back)"
                                  : "the app's own copy of the bytes failed");
    }
    if (first)
        logf_("display: the guest's presentations are shown here: framebuffer %u, %ux%u %.4s (row %u bytes) on the overlay surface: %s, "
              "copy %.2f ms, from %s; %s", b->id, b->display_width, b->display_height, b->display_format == UG_FOURCC_BGRA ? "BGRA" : "RGBA",
              b->display_row, (status & 0xff) == UG_DISPLAY_SHOWN ? "shown" : (status & 0xff) == UG_DISPLAY_NO_SURFACE ? "no surface yet"
              : "the surface refused it", out->readback_us / 1e3, from_copy ? "the GPU's copy at its command buffer's end" : "its bytes",
              c->hold_setting);
    return status;
}

/* ---- the display's bursts (gp46) ----
 * How fast WindowServer's presentations come while something draws (probe -t w's window: each of its frames is a WindowServer frame),
 * and what the guest's commits sent up meanwhile as pages and had handed over in the app instead (the surface hand-off): a burst ends
 * at a pause of a second or more (a still screen) or after 256 presentations, and a burst of 32 or more gives a line, at its end (a
 * burst ended by a pause: at the next presentation). The rate counts the intervals: (presentations - 1) over the time from the first
 * to the last. */
static void display_burst_counts(const struct conn *c, uint64_t out[4]) {
    out[0] = c->upload_bytes, out[1] = c->handoff_bytes, out[2] = c->handoffs, out[3] = c->handoff_refused;
}

static void display_burst_line(const struct conn *c, uint64_t last, uint64_t last_us, const uint64_t counts[4]) {
    const uint64_t n = last - c->burst_at;
    if (n < 32) return;
    const double span = (last_us - c->burst_us) / 1e6, mib = 1048576.0;
    logf_("display: presentations %" PRIu64 "-%" PRIu64 " in %.1f s (%.1f a second); pages uploaded %.2f MiB, handed over in the app "
          "%.2f MiB (%" PRIu64 " hand-offs, %" PRIu64 " refused)", c->burst_at + 1, last, span, span > 0 ? (n - 1) / span : 0.0,
          (counts[0] - c->burst_base[0]) / mib, (counts[1] - c->burst_base[1]) / mib, counts[2] - c->burst_base[2],
          counts[3] - c->burst_base[3]);
}

/* At each presentation (c->display_presents counts it already). */
static void display_burst(struct conn *c) {
    const uint64_t now = now_us(), p = c->display_presents;
    if (p > 1 && now - c->burst_last_us >= 1000000u) {   /* a pause: the burst ended at the presentation before this one */
        display_burst_line(c, p - 1, c->burst_last_us, c->burst_last);
        c->burst_at = p - 1, c->burst_us = now;
        memcpy(c->burst_base, c->burst_last, sizeof c->burst_base);   /* this frame's uploads came after the last presentation */
    } else if (p == c->burst_at + 1) {
        c->burst_us = now;
    }
    c->burst_last_us = now;
    display_burst_counts(c, c->burst_last);
    if (p - c->burst_at >= 256) {
        display_burst_line(c, p, now, c->burst_last);
        c->burst_at = p;
        memcpy(c->burst_base, c->burst_last, sizeof c->burst_base);
    }
}

/* ---- the held presentation (WS2 part 4) ----
 * gp37 (Safari's animated page behind a Finder window, nothing moving) flickered every other frame without the Finder window, and
 * the trace showed why: each frame was two command buffers into the same framebuffer, 63 render passes (the page redrawn where it
 * changed, the window's layers into their own textures, the toolbar's glass) and then 20 (the window composited from those
 * textures), and the guest presented after each. CoreAnimation does that itself: CA::OGL::MetalContext::set_surface flushes, with a
 * wait (commit, waitUntilScheduled), whenever the frame's count of render targets reaches a multiple of the context's interval, 64
 * (CA::OGL::Context's constructor; the count starts again with each frame), so a frame of more than 63 render targets is committed in
 * pieces of 63 and then 64. The swap comes only after the last piece, but the guest cannot tell a piece's wait from the frame's
 * (both are SkyLight's MetalContext waiting at waitUntilScheduled), so it presents each, and the app showed the first piece: the
 * frame before the layers drawn last (gp35's drag: 63 + 3).
 * So a presentation that comes after hold_passes render passes or more since the one before (48 by default: CoreAnimation's pieces
 * have 63 or 64, a render target being a render pass here, with some room) is answered UG_DISPLAY_HELD and kept, and the next render
 * pass into a display framebuffer decides, on the executor in stream order:
 * - into the same framebuffer: the frame went on there (or the next frame came back to it); the held one is dropped unseen, and the
 *   presentation after that piece shows the framebuffer then;
 * - into another framebuffer: the next frame has begun, so the held one was a whole frame: shown now;
 * - no record to run for hold_ms (50 by default) since the hold or the last record: shown then (the guest is idle, so the frame is
 *   done); with records coming but none of them a framebuffer pass, shown 4 x hold_ms after the hold at the latest;
 * - a later presentation with a framebuffer written by no render pass (a blit): the held one is given up for that one.
 * The held framebuffer's GPU copy stays as its command buffer left it: a command buffer that renders into that framebuffer again
 * drops the hold when its first pass is encoded, before its commit. A frame of 48 or more render passes in one piece is shown at the
 * next frame's first framebuffer pass or after hold_ms: that much later, never wrong. hold=0 in ddgpu-trace.txt turns it off. */

enum { HOLD_PASSES = 48, HOLD_MS = 50 };
enum held_end { HELD_DROPPED, HELD_SHOWN_OTHER, HELD_SHOWN_QUIET, HELD_SUPERSEDED, HELD_LEFT };

/* The first 8 holds are logged with what became of them, and every one while the trace runs. */
static bool display_hold_logged(const struct conn *c) { return c->holds <= 8 || c->tr.on || c->tr.presents_after; }

static void display_hold(struct conn *c, struct obj *b, uint32_t copied, uint32_t passes) {
    c->held = obj_ref(b);
    c->held_copied = copied;
    c->held_cb = atomic_load(&c->display_next_cb);
    c->held_passes = passes;
    c->held_presentation = c->display_presents + 1;
    c->held_us = now_us();
    c->held_until_us = c->held_us + 4ull * c->hold_ms * 1000u;
    c->holds++;
    if (display_hold_logged(c))
        logf_("display: presentation %" PRIu64 ", framebuffer %u (command buffer %u): held, %u render passes since the last presentation "
              "(CoreAnimation's frame may go on in this framebuffer)", c->held_presentation, b->id, c->held_cb, passes);
}

/* What became of the held presentation (see above); cb and framebuffer: the render pass that decided, if one did. */
static void display_held_end(struct conn *c, enum held_end how, const struct obj *cb, const struct obj *framebuffer) {
    struct obj *b = c->held;
    c->held = NULL;
    const uint64_t waited = now_us() - c->held_us;
    c->hold_wait_us += waited;
    int32_t status = -1;
    struct ug_presented out = {0};
    if (how == HELD_SHOWN_OTHER || how == HELD_SHOWN_QUIET) status = display_show(c, b, c->held_copied, c->held_presentation, &out);
    c->holds_dropped += how == HELD_DROPPED;
    c->holds_shown_other += how == HELD_SHOWN_OTHER;
    c->holds_shown_quiet += how == HELD_SHOWN_QUIET;
    c->holds_superseded += how == HELD_SUPERSEDED;
    c->holds_left += how == HELD_LEFT;
    if (display_hold_logged(c)) {
        char what[160];
        if (how == HELD_DROPPED)
            snprintf(what, sizeof what, "dropped: command buffer %u renders into framebuffer %u again (the frame went on)", cb ? cb->id : 0,
                     b->id);
        else if (how == HELD_SHOWN_OTHER)
            snprintf(what, sizeof what, "shown: command buffer %u renders into framebuffer %u (the next frame began)", cb ? cb->id : 0,
                     framebuffer ? framebuffer->id : 0);
        else if (how == HELD_SHOWN_QUIET)
            snprintf(what, sizeof what, "shown: no pass into a framebuffer came");
        else if (how == HELD_SUPERSEDED)
            snprintf(what, sizeof what, "given up: a later presentation has framebuffer %u written", framebuffer ? framebuffer->id : 0);
        else
            snprintf(what, sizeof what, "left: the session ended");
        logf_("display: held presentation %" PRIu64 ", framebuffer %u: %s, after %.1f ms%s", c->held_presentation, b->id, what, waited / 1e3,
              status < 0 ? "" : (status & 0xff) == UG_DISPLAY_SHOWN ? "" : (status & 0xff) == UG_DISPLAY_NO_SURFACE ? " (no surface)"
              : " (the surface refused it)");
    }
    obj_put(b);
}

/* A render pass of cb into display framebuffer fb, encoded while a presentation is held: it decides (see above). */
static void display_held_pass(struct conn *c, const struct obj *cb, const struct obj *fb) {
    display_held_end(c, fb == c->held ? HELD_DROPPED : HELD_SHOWN_OTHER, cb, fb);
}

/* UG_DISPLAY_PRESENT, on the executor: UG_DISPLAY_* with UG_DISPLAY_BYTES_BEHIND or'd in. */
static int32_t display_present(struct conn *c, struct ug_presented *out) {
    const uint64_t next = atomic_exchange(&c->display_next, 0);
    const uint32_t id = (uint32_t)next, copied = (uint32_t)(next >> 32), passes = c->passes_since_present;
    c->passes_since_present = 0;
    struct obj *b = id ? lookup(c, id, K_BUFFER) : NULL;
    if (b && !atomic_load(&b->display)) b = NULL;
    trace_presented(c, b, copied);
    if (!b) return UG_DISPLAY_NOTHING_NEW;   /* a held presentation stays held */
    if (c->held) display_held_end(c, HELD_SUPERSEDED, NULL, b);
    if (c->hold_passes && passes >= c->hold_passes) {
        display_hold(c, b, copied, passes);
        return UG_DISPLAY_HELD;
    }
    return display_show(c, b, copied, c->display_presents + 1, out);
}

/* ---- frames in flight (gp48) ----
 * WindowServer's composite loop ran at about 11 frames a second in gp46 whatever the frame held (Weather's 8 fps, the probe's 23 fps
 * drawn, the idle desktop): its frame is the guest's encode and commit, then nmb_command_buffer_wait_scheduled waiting for the
 * command buffer to be done (the round trip: the commit's records to the app, the run, the write-back, UG_CB_DONE back), then the
 * swap, then the next frame at the next VBL slot SkyLight picks, so the two add up and the sum is rounded up to whole VBL periods.
 * The wait was there for DroidVMDisplay, which reads the framebuffer's pages as it takes the swap. With WS2 the app shows the display
 * framebuffers itself (UG_OBJECT_DISPLAY: no write-back into those pages at all), so for a command buffer that writes them and no
 * other surface the guest need not wait: it sends UG_DISPLAY_PRESENT with UG_PRESENT_AFTER and the command buffer's id right away
 * and goes on with the next frame (nmb-remote.c, "frames in flight", which bounds how many may be not done). Here the presentation
 * then waits for that command buffer's completion, which sets display_next as it did before UG_CB_DONE: the executor runs
 * nothing after the presentation until then (so the next frame's commit, whose GPU copy goes into the same display_copy, comes
 * after the copy to the surface, the order the old path had), and the frame shown is the one it showed. A wait that runs out
 * (flightms=, 1 s by default) shows nothing then (no copy of a frame the GPU may still be writing; display_next is left for a later
 * presentation) and answers UG_DISPLAY_NOTHING_NEW with UG_DISPLAY_FLIGHT_LATE; the guest turns frames in flight off after a few.
 * flight=0 in ddgpu-trace.txt does not offer it (UG_FEATURES): the guest then waits as before. */
enum { FLIGHT_WAIT_MS = 1000 };
#ifndef DDGPU_BEFORE_GP48
static bool display_present_after(struct conn *c, uint32_t id, uint32_t frame) {
    c->flight_presents++;
    struct obj *cb = lookup(c, id, K_COMMAND_BUFFER);
    if (!cb || !cb->committed) {
        c->flight_late++;
        if (c->flight_said++ < 4)
            logf_("display: presentation %u came for command buffer %u, which is %s: not shown", frame, id,
                  cb ? "not committed" : "not known");
        return false;
    }
    const uint64_t t0 = now_us();
    struct timespec deadline;
    deadline_after(&deadline, c->flight_wait_ms);
    bool late = false;
    pthread_mutex_lock(&c->qmu);
    while (!atomic_load(&cb->answered) && !late) late = pthread_cond_timedwait(&c->qcv, &c->qmu, &deadline) == ETIMEDOUT;
    late = !atomic_load(&cb->answered);
    pthread_mutex_unlock(&c->qmu);
    const uint64_t waited = now_us() - t0;
    if (waited >= 50) {   /* below that it was done already */
        c->flight_waited++;
        c->flight_wait_us += waited;
        if (waited > c->flight_wait_worst_us) c->flight_wait_worst_us = waited;
    }
    if (late) {
        c->flight_late++;
        if (c->flight_said++ < 4)
            logf_("display: presentation %u waited %.0f ms for command buffer %u, which is not done: not shown (flightms=%u)", frame,
                  waited / 1e3, id, c->flight_wait_ms);
    }
    return !late;
}
#endif
#endif

/* WS2 part 2's counts, for the summary every 256 presentations and the session line. */
static void display_counts(const struct conn *c, char *out, size_t size) {
    int n = snprintf(out, size, "%" PRIu64 " shown from the GPU's copy, %" PRIu64 " from the framebuffer's bytes; %" PRIu64 " with the "
                     "framebuffer's bytes behind the copy (%" PRIu64 " of %" PRIu64 " rows compared)", c->display_from_copy,
                     c->display_from_bytes, c->display_behind, c->display_rows_behind, c->display_rows_compared);
    for (int i = 0; i < 4 && c->display_fb[i].id && n > 0 && (size_t)n < size; i++)
        n += snprintf(out + n, size - (size_t)n, "%s framebuffer %u: %" PRIu64 " of %" PRIu64, i ? "," : ";", c->display_fb[i].id,
                      c->display_fb[i].behind, c->display_fb[i].shown);
    if (n > 0 && (size_t)n < size)
        n += snprintf(out + n, size - (size_t)n, "; copies added %" PRIu64 " from a render target, %" PRIu64 " from the bytes, %" PRIu64
                      " refused", c->display_copies_texture, c->display_copies_bytes, c->display_copies_refused);
    if (n > 0 && (size_t)n < size && c->holds)   /* WS2 part 4 */
        n += snprintf(out + n, size - (size_t)n, "; held %" PRIu64 ": %" PRIu64 " dropped (the frame went on), %" PRIu64 " shown at the "
                      "next frame's pass, %" PRIu64 " shown with no pass, %" PRIu64 " given up, %" PRIu64 " left; held %.1f ms each",
                      c->holds, c->holds_dropped, c->holds_shown_other, c->holds_shown_quiet, c->holds_superseded, c->holds_left,
                      c->hold_wait_us / 1e3 / (double)c->holds);
    if (n > 0 && (size_t)n < size && c->flight_presents)   /* gp48 */
        snprintf(out + n, size - (size_t)n, "; in flight %" PRIu64 " (sent before their command buffer was done): %" PRIu64 " waited "
                 "for it here, %.2f ms each (worst %.1f ms), %" PRIu64 " late", c->flight_presents, c->flight_waited,
                 c->flight_waited ? c->flight_wait_us / 1e3 / (double)c->flight_waited : 0.0, c->flight_wait_worst_us / 1e3,
                 c->flight_late);
}

#ifndef DDGPU_BEFORE_WS2
/* Whether session c shows the display: it does already, or none does and now c will. Else who does, in who. */
static bool display_take(struct conn *c, char *who, size_t size) {
    pthread_mutex_lock(&surface_mu);
    if (!display_owner) display_owner = c;
    const bool mine = display_owner == c;
    if (!mine) snprintf(who, size, "session %" PRIu64 " (%s)", display_owner->session, display_owner->client);
    pthread_mutex_unlock(&surface_mu);
    return mine;
}
#endif

/* The end of a session: what its display did, and the surface lets go of its framebuffer (the overlay hides). */
static void display_end(struct conn *c) {
    pthread_mutex_lock(&surface_mu);
    struct obj *last = NULL;
    if (!display_owner || display_owner == c) {   /* not while another session shows the display (WindowServer's, for an app's) */
        last = display_last;
        display_last = NULL;
        display_last_copied = false;
        display_last_presentation = surface_gone_presentations = 0;
        atomic_store(&display_size, 0);
        display_owner = NULL;
    }
    pthread_mutex_unlock(&surface_mu);
    obj_put(last);
    if (!c->display_framebuffers && !c->display_presents) return;
    const uint64_t shown = c->display_outcomes[UG_DISPLAY_SHOWN];
    char counts[1024];
    display_counts(c, counts, sizeof counts);
    logf_("display this session: %" PRIu64 " framebuffers, %" PRIu64 " presentations: %" PRIu64 " shown, %" PRIu64 " without a surface, "
          "%" PRIu64 " refused by the surface, %" PRIu64 " with nothing new, %" PRIu64 " held; copy %.2f ms each (worst %.2f ms), post "
          "%.2f ms each; %s", c->display_framebuffers, c->display_presents, shown, c->display_outcomes[UG_DISPLAY_NO_SURFACE],
          c->display_outcomes[UG_DISPLAY_SURFACE_FAILED], c->display_outcomes[UG_DISPLAY_NOTHING_NEW], c->display_outcomes[UG_DISPLAY_HELD],
          shown ? c->display_copy_us / 1e3 / shown : 0.0, c->display_copy_worst_us / 1e3, shown ? c->display_post_us / 1e3 / shown : 0.0,
          counts);
}

/* "Video frames" (gp47; nmb-remote.c has the whole story): a YCbCr texture over a surface's bytes (UG_TEXTURE_SURFACE_NEW) is the
 * bridge's, which converts the bytes into an RGBA image of its own when it is made and again at a use (a bind, a CPU read) after its
 * seed moved. Its seed here is the count of changes of the buffer's bytes (xr_generation: the guest's writes and hand-offs), read on
 * the executor at those uses; the guest sends a frame's pages before the record that makes or binds the texture. */
#ifndef DDGPU_BEFORE_GP47
static uint32_t buffer_seed(const void *context) {
    return (uint32_t)atomic_load(&((struct obj *)context)->xr_generation);
}
#endif

/* ---- the executor ---- */

#define NEED(type) \
    if (it->length < sizeof(type)) { \
        refuse(c, it, "record too short"); \
        return; \
    } \
    const type *p = (const type *)it->body
#define TAIL (it->body + sizeof *p)
#define TAIL_LENGTH (it->length - sizeof *p)

static void hello(struct conn *c, const struct item *it) {
    NEED(struct ug_hello);
    struct ug_hello_reply r = {.magic = UG_MAGIC, .version = UG_VERSION};
    if (p->magic != UG_MAGIC || p->version != UG_VERSION) {
        refuse(c, it, "protocol %#x version %u; this app speaks %#x version %u", p->magic, p->version, UG_MAGIC, UG_VERSION);
        return;
    }
    memcpy(c->client, p->client, sizeof c->client - 1);
    pthread_mutex_lock(&c->amu);
    c->window = p->window;
    c->chunk = p->chunk ? p->chunk : UG_DEFAULT_CHUNK;
    if (c->window && c->chunk > c->window / 2) c->chunk = c->window / 2 ? c->window / 2 : 1;
    r.window = c->window;
    r.chunk = c->chunk;
    pthread_mutex_unlock(&c->amu);
    pthread_mutex_lock(&device_mu);
    r.session = c->session = ++sessions;
    uint64_t others = devices_open;   /* other sessions' devices, open now or kept (a session whose work never completed) */
    if (!c->device && c->shared_device && shared_device) {   /* device=shared: the process's, opened by an earlier session */
        c->device = shared_device;
    } else if (!c->device) {   /* a device a session: the session's own, released at its end */
        uint64_t t0 = now_us();
        cache_usage(c->cache_path, &c->cache_files_at_open, &c->cache_bytes_at_open);
        c->device = nmb_device_open("libvulkan.so", c->cache_path);
        r.open_us = now_us() - t0;
        if (c->device && c->shared_device) shared_device = c->device;
        else if (c->device) devices_open++;
        if (!c->device) {
            char why[512];
            snprintf(why, sizeof why, "nmb_device_open: %s", bridge_error());
            pthread_mutex_unlock(&device_mu);
            refuse(c, it, "%s", why);
            return;
        }
        /* Once (WS1 part 10): every memory type with its flags and heap, and the type Private, Shared, SharedCached (the app's shared
         * and managed buffers) and the ring take. */
        static bool memory_logged;
        char memory[1024];
        if (memory_logged) {
        } else if (nmb_device_memory_report && nmb_buffer_new_cached && nmb_device_memory_report(c->device, memory, sizeof memory)) {
            logf_("%s; the app's shared and managed buffers take SharedCached", memory);
        } else {
            logf_("memory types: this libnmb has no nmb_buffer_new_cached (licensed-bridge-0005): the app's shared and managed buffers "
                  "take Shared memory, uncached on Mali");
        }
        memory_logged = true;
    }
    pthread_mutex_unlock(&device_mu);
    nmb_device_name(c->device, r.name, sizeof r.name);
    nmb_device_vendor_name(c->device, r.vendor, sizeof r.vendor);
    snprintf(r.runtime, sizeof r.runtime, "%s", nmb_runtime_build());
    r.max_buffer_length = nmb_device_max_buffer_length(c->device);
    nmb_device_max_threads_per_threadgroup(c->device, r.max_threads);
    char how[96];
    if (c->shared_device && !r.open_us) snprintf(how, sizeof how, "the process's one (device=shared), open already");
    else snprintf(how, sizeof how, "%s, opened in %.1f ms", c->shared_device ? "the process's one (device=shared)" : "the session's own",
                  r.open_us / 1e3);
    /* in_stamped: the reader set it before it queued this HELLO (ddgpu-wire.h, "Stamps") */
    logf_("session %" PRIu64 ": %s; device %s (%s), runtime %s, %s (%" PRIu64 " other sessions' devices open); window %u KiB, chunk %u "
          "KiB; %s", r.session, c->client, r.name, r.vendor, r.runtime, how, others, r.window >> 10, r.chunk >> 10,
          c->in_stamped ? "records stamped" : "the guest does not stamp its records (an older nmb-remote)");
    reply(c, it, 0, &r, sizeof r);
}

static float f32(uint64_t bits) {
    uint32_t low = (uint32_t)bits;
    float f;
    memcpy(&f, &low, sizeof f);
    return f;
}

/* UG_ENC_CALL: the encoder command on the bridge; NULL, or why not. Every object it names is held by the command buffer until it
 * completes; a buffer the GPU writes (texture to buffer) gets the write-back with the others. */
static const char *enc_call(struct conn *c, struct obj *e, const struct ug_enc_call *p) {
    static _Thread_local char why[96];
    static const int kinds[][3] = {
        [UG_CALL_SET_SAMPLER] = {K_SAMPLER},           [UG_CALL_SET_DEPTH_STENCIL] = {K_DEPTH_STENCIL},
        [UG_CALL_DRAW_INDEXED] = {K_BUFFER},           [UG_CALL_COPY_TEXTURE] = {K_TEXTURE, K_TEXTURE},
        [UG_CALL_BUFFER_TO_TEXTURE] = {K_BUFFER, K_TEXTURE}, [UG_CALL_TEXTURE_TO_BUFFER] = {K_TEXTURE, K_BUFFER},
        [UG_CALL_GENERATE_MIPMAPS] = {K_TEXTURE},       [UG_CALL_USE_RESOURCE] = {K_BUFFER, K_TEXTURE},
        [UG_CALL_UPDATE_FENCE] = {K_FENCE},            [UG_CALL_WAIT_FENCE] = {K_FENCE},
    };
    if (p->call == 0 || p->call > UG_CALL_WAIT_FENCE) {
        snprintf(why, sizeof why, "encoder call %u: unknown", p->call);
        return why;
    }
    struct obj *o[3] = {NULL, NULL, NULL};
    void *h[3] = {NULL, NULL, NULL};
    for (int i = 0; i < 3; i++) {
        if (!p->objects[i]) continue;
        if (!kinds[p->call][i] || !(o[i] = lookup(c, p->objects[i], kinds[p->call][i]))) {
            snprintf(why, sizeof why, "encoder call %u: no such object %u", p->call, p->objects[i]);
            return why;
        }
        h[i] = o[i]->handle;
    }
    const uint64_t *a = p->args;
    void *x = e->handle;
    bool ok = false;
    switch (p->call) {
    case UG_CALL_SET_SAMPLER: ok = nmb_encoder_set_sampler(x, (uint32_t)a[0], h[0], (uint32_t)a[1]); break;
    case UG_CALL_SET_DEPTH_STENCIL: ok = nmb_render_set_depth_stencil(x, h[0]); break;
    case UG_CALL_SET_SCISSOR:
        ok = nmb_render_set_scissor(x, a);
        if (ok) e->scissored = true, memcpy(e->scissor, a, sizeof e->scissor);
        break;
    case UG_CALL_SET_RASTER: ok = nmb_render_set_raster(x, a[0], a[1], a[2]); break;
    case UG_CALL_SET_STENCIL_REFERENCE: ok = nmb_render_set_stencil_reference(x, (uint32_t)a[0], (uint32_t)a[1]); break;
    case UG_CALL_SET_BLEND_COLOR: {
        const float color[4] = {f32(a[0]), f32(a[1]), f32(a[2]), f32(a[3])};
        ok = nmb_render_set_blend_color(x, color);
        break;
    }
    case UG_CALL_SET_DEPTH_BIAS: ok = nmb_render_set_depth_bias(x, f32(a[0]), f32(a[1]), f32(a[2])); break;
    case UG_CALL_DRAW_INDEXED:
        ok = h[0] && nmb_render_draw_indexed(x, a[0], (uint32_t)a[1], a[2], h[0], a[3], (uint32_t)a[4], (int32_t)a[5], (uint32_t)a[6]);
        break;
    case UG_CALL_SET_BUFFER_OFFSET: ok = nmb_encoder_set_buffer_offset(x, (uint32_t)a[0], a[1], (uint32_t)a[2]); break;
    case UG_CALL_COPY_TEXTURE: ok = h[0] && h[1] && nmb_blit_copy_texture(x, h[0], a[0], a[1], a + 2, a + 5, h[1], a[8], a[9], a + 10); break;
    case UG_CALL_BUFFER_TO_TEXTURE:
        ok = h[0] && h[1] && nmb_blit_buffer_to_texture_options(x, h[0], a[0], a[1], a[2], a + 3, h[1], a[6], a[7], a + 8, a[11]);
        break;
    case UG_CALL_TEXTURE_TO_BUFFER:
        ok = h[0] && h[1] && nmb_blit_texture_to_buffer_options(x, h[0], a[0], a[1], a + 2, a + 5, h[1], a[8], a[9], a[10], a[11]);
        break;
    case UG_CALL_SET_DEPTH_CLIP_MODE: ok = nmb_render_set_depth_clip_mode(x, a[0]); break;
    case UG_CALL_MEMORY_BARRIER: ok = nmb_encoder_memory_barrier(x, a[0], a[1]); break;
    case UG_CALL_GENERATE_MIPMAPS: ok = h[0] && nmb_blit_generate_mipmaps(x, h[0]); break;
    case UG_CALL_USE_RESOURCE: ok = nmb_encoder_use_resource(x, h[0], h[1], a[0], a[1]); break;
    case UG_CALL_UPDATE_FENCE:   /* task 12: "fences"; held by the command buffer below, as every object an encoder call names */
        if (!h[0]) return "encoder call 17: no fence";
        if ((ok = nmb_encoder_update_fence(x, h[0], a[0]))) c->fence_updates++;
        break;
    case UG_CALL_WAIT_FENCE:
        if (!h[0]) return "encoder call 18: no fence";
        if ((ok = nmb_encoder_wait_fence(x, h[0], a[0]))) c->fence_waits++;
        break;
    }
    if (!ok) return bridge_error();
    if (e->etrace) {   /* WS2 part 3, the trace */
        struct enc_trace *t = e->etrace;
        switch (p->call) {
        case UG_CALL_SET_SCISSOR: trace_scissor(t, a); break;
        case UG_CALL_MEMORY_BARRIER: t->barriers++; break;
        case UG_CALL_COPY_TEXTURE:
            trace_op(t, "ct t%u>t%u (%" PRIu64 ",%" PRIu64 " %" PRIu64 "x%" PRIu64 " to %" PRIu64 ",%" PRIu64 "%s)", o[0]->id, o[1]->id,
                     a[2], a[3], a[5], a[6], a[10], a[11], a[0] || a[1] || a[8] || a[9] ? ", not level 0 slice 0" : "");
            trace_bind(t, o[0]->id);
            trace_bind(t, o[1]->id);
            break;
        case UG_CALL_BUFFER_TO_TEXTURE:
            trace_op(t, "bt b%u>t%u (%" PRIu64 "x%" PRIu64 " to %" PRIu64 ",%" PRIu64 ")", o[0]->id, o[1]->id, a[3], a[4], a[8], a[9]);
            trace_bind(t, o[1]->id);
            break;
        case UG_CALL_TEXTURE_TO_BUFFER:
            trace_op(t, "tb t%u>b%u", o[0]->id, o[1]->id);
            trace_bind(t, o[0]->id);
            break;
        case UG_CALL_GENERATE_MIPMAPS:
            trace_op(t, "mm t%u", o[0]->id);
            trace_bind(t, o[0]->id);
            break;
        case UG_CALL_USE_RESOURCE:
            if (o[1]) trace_bind(t, o[1]->id);
            break;
        default: break;
        }
    }
    /* What it writes ("what a command buffer writes"); the rest is read. */
    struct obj *cb = e->cb;
    switch (p->call) {
    case UG_CALL_DRAW_INDEXED:
        hold(cb, o[0]);
        note_draw(e);
        break;
    case UG_CALL_COPY_TEXTURE:   /* destination slice a[8], level a[9], origin a[10..12]; size a[5..7] */
        TALLY(cb, texture_copies);
        hold(cb, o[0]);
        if (!a[8] && !a[9] && !a[12] && a[7] <= 1) hold_rows(cb, o[1], a[11], a[11] + a[6]);
        else hold_written(cb, o[1]);
        break;
    case UG_CALL_BUFFER_TO_TEXTURE:   /* size a[3..5], slice a[6], level a[7], origin a[8..10] */
        TALLY(cb, to_texture);
        hold(cb, o[0]);
        if (!a[6] && !a[7] && !a[10] && a[5] <= 1) hold_rows(cb, o[1], a[9], a[9] + a[4]);
        else hold_written(cb, o[1]);
        break;
    case UG_CALL_TEXTURE_TO_BUFFER:   /* the buffer from offset a[8] */
        TALLY(cb, to_buffer);
        hold(cb, o[0]);
        if (o[1]) hold_bytes(cb, o[1], a[8], o[1]->length);
        break;
    case UG_CALL_GENERATE_MIPMAPS:
        TALLY(cb, mipmaps);
        hold_written(cb, o[0]);
        break;
    case UG_CALL_USE_RESOURCE:   /* usage a[0]: MTLResourceUsageWrite 2 */
        if (a[0] & 2) TALLY(cb, uses_written);
        for (int i = 0; i < 2; i++) {
            if (a[0] & 2) hold_written(cb, o[i]);
            else hold(cb, o[i]);
        }
        break;
    default:
        for (int i = 0; i < 3; i++) hold(cb, o[i]);
        break;
    }
    return NULL;
}

/* UG_*_PIPELINE_LINKED (gp45): the function lists after struct ug_linked as this session's function handles, in one array the caller
 * frees, with the lists' sizes in counts; NULL with the reason in why. */
static NmbFunction **linked_functions(struct conn *c, const uint8_t *at, size_t length, uint32_t counts[4], char *why, size_t why_size) {
    struct ug_linked l;
    if (length < sizeof l) {
        snprintf(why, why_size, "no linked function lists");
        return NULL;
    }
    memcpy(&l, at, sizeof l);
    uint64_t total = 0;
    for (int i = 0; i < 4; i++) total += l.counts[i];
    if (total > UG_MAX_LINKED || (length - sizeof l) / sizeof(uint32_t) < total) {
        snprintf(why, why_size, "%" PRIu64 " linked functions in %zu bytes", total, length - sizeof l);
        return NULL;
    }
    NmbFunction **handles = calloc(total ? total : 1, sizeof *handles);
    if (!handles) {
        snprintf(why, why_size, "no memory");
        return NULL;
    }
    for (uint64_t k = 0; k < total; k++) {
        uint32_t fid;
        memcpy(&fid, at + sizeof l + k * sizeof fid, sizeof fid);
        struct obj *f = lookup(c, fid, K_FUNCTION);
        if (!f) {
            snprintf(why, why_size, "linked function %u: no such function", fid);
            free(handles);
            return NULL;
        }
        handles[k] = f->handle;
    }
    memcpy(counts, l.counts, sizeof l.counts);
    return handles;
}

static void execute(struct conn *c, const struct item *it) {
    const uint32_t id = it->h.id;
    if (!c->device && it->h.op != UG_HELLO && it->h.op != UG_PING) {
        refuse(c, it, "no device: HELLO first");
        return;
    }
    switch (it->h.op) {
    case UG_HELLO: hello(c, it); break;
    case UG_PING: reply(c, it, 0, it->body, it->length); break;
    case UG_RELEASE: {
        struct obj *o = id < c->table_capacity ? c->table[id] : NULL;
        if (o) {
            c->table[id] = NULL;
            obj_put(o);
        }
        break;
    }
    case UG_BUFFER_NEW: {
        NEED(struct ug_buffer_new);
        if (p->has_bytes && TAIL_LENGTH < p->length) {
            refuse(c, it, "buffer: %" PRIu64 " bytes announced, %u sent", p->length, (unsigned)TAIL_LENGTH);
            break;
        }
        /* Shared (0) and managed (1) buffers, which the write-back reads, in host-cached memory where the bridge has it (WS1 part
         * 10, "shared buffers in host-cached memory"). */
        const uint64_t storage = (p->options >> 4) & 0xf;
        const bool cached = storage <= 1 && nmb_buffer_new_cached && nmb_buffer_host_cached;
        NmbBuffer *b = (cached ? nmb_buffer_new_cached : nmb_buffer_new)(c->device, p->length, p->options, p->has_bytes ? TAIL : NULL);
        if (!b) {
            refuse(c, it, "%s(%" PRIu64 ", %#" PRIx64 "): %s", cached ? "nmb_buffer_new_cached" : "nmb_buffer_new", p->length, p->options,
                   bridge_error());
            break;
        }
        struct obj *o = new_obj(c, it, K_BUFFER, b);
        if (!o) {
            nmb_buffer_release(b);
            refuse(c, it, "bad id");
            break;
        }
        o->length = p->length;
        o->born_bytes = p->has_bytes;   /* gp49: "video frames" */
        pthread_mutex_init(&o->mu, NULL);
        o->cached = cached ? (uint8_t)nmb_buffer_host_cached(b) : 0;
        if (storage <= 1 && (o->contents = nmb_buffer_contents(b)) && (o->shadow = malloc(p->length))) {
            wb_invalidate(o, 0, o->length);   /* the bridge flushed what it wrote; the CPU reads the memory itself */
            memcpy(o->shadow, o->contents, p->length);
        }
        break;
    }
    case UG_BUFFER_WRITE: {
        NEED(struct ug_buffer_write);
        struct obj *b = lookup(c, id, K_BUFFER);
        if (!b || !b->shadow || p->offset > b->length || p->length > b->length - p->offset || p->length > TAIL_LENGTH) {
            refuse(c, it, "buffer write: no such shared buffer or range");
            break;
        }
        pthread_mutex_lock(&b->mu);
        memcpy(b->contents + p->offset, TAIL, p->length);
        memcpy(b->shadow + p->offset, TAIL, p->length);
        wb_flush(b, p->offset, p->offset + p->length);   /* at once: an invalidate would drop it */
        atomic_fetch_add(&b->xr_generation, 1);          /* gp42: a stand-in over these bytes takes them in */
        pthread_mutex_unlock(&b->mu);
        c->upload_bytes += p->length;   /* gp46, the display's periodic line */
        b->guest_write_us = now_us();   /* the trace's (WS2 part 3) */
        b->guest_writes++;
        break;
    }
#ifndef DDGPU_BEFORE_GP46   /* the host test's app before gp46 (run-metal-host-test.sh, handoff oldapp) refuses these */
    case UG_HANDOFF_QUERY: {
        if (c->handoff_off) {
            refuse(c, it, "the surface hand-off is off (handoff=0 in ddgpu-trace.txt)");
            break;
        }
        const struct ug_handoff_token t = {handoff_token_get()};
        reply(c, it, 0, &t, sizeof t);
        break;
    }
    case UG_BUFFER_HANDOFF: {
        NEED(struct ug_handoff);
        const char *why = handoff_take(c, lookup(c, id, K_BUFFER), p);
        if (why)
            refuse(c, it, "hand-off of surface %u [%" PRIu64 ", +%" PRIu64 ") from session %u's buffer %u: %s; the guest sends the bytes",
                   p->surface, p->offset, p->length, p->session, p->buffer, why);
        break;
    }
#endif
    case UG_BUFFER_READ: {
        NEED(struct ug_range);
        struct obj *b = lookup(c, id, K_BUFFER);
        if (!b || !b->contents || p->offset > b->length || p->length > b->length - p->offset || p->length > UG_MAX_RECORD - 64) {
            refuse(c, it, "buffer read: no such shared buffer or range");
            break;
        }
        pthread_mutex_lock(&b->mu);
        wb_invalidate(b, p->offset, p->offset + p->length);
        pthread_mutex_unlock(&b->mu);
        reply(c, it, 0, b->contents + p->offset, p->length);   /* only this thread writes the bytes */
        break;
    }
    case UG_TEXTURE_NEW: {
        NEED(struct NmbTextureDescriptor);
        NmbTexture *t = nmb_texture_new(c->device, p);
        struct obj *o = NULL;
        if (!t) refuse(c, it, "nmb_texture_new(%" PRIu64 "x%" PRIu64 " format %" PRIu64 "): %s", p->width, p->height, p->format, bridge_error());
        else if (!(o = new_obj(c, it, K_TEXTURE, t))) nmb_texture_release(t);
        else o->usage = p->usage;
        break;
    }
    case UG_TEXTURE_REPLACE: {
        NEED(struct ug_texture_region);
        struct obj *t = lookup(c, id, K_TEXTURE);
        if (t && t->xr) {   /* gp42: Metal's bytes into the buffer's, which the stand-in takes in at the next commit */
            struct obj *b = xr_owner_of(t) ? xr_owner_of(t)->backing : NULL;
            if (b) pthread_mutex_lock(&b->mu);
            const bool copied = b && p->length <= TAIL_LENGTH && xr_cpu_copy(t, p, (uint8_t *)TAIL, true);
            if (b) pthread_mutex_unlock(&b->mu);
            if (!copied) {
                refuse(c, it, "texture replace: extended-range texture %u: a region (%" PRIu64 ",%" PRIu64 " %" PRIu64 "x%" PRIu64 " level %"
                       PRIu64 " slice %" PRIu64 ") or bytes it cannot copy", id, p->region[0], p->region[1], p->region[3], p->region[4],
                       p->level, p->slice);
                break;
            }
            t->replaced_us = now_us();
            if (b->shadow) write_back_all(c, b);
            if (it->h.seq) reply(c, it, 0, NULL, 0);
            break;
        }
        /* Over a buffer in cached memory that is not coherent, the runtime writes the rows on the CPU and flushes them: under the
         * buffer's lock, so no completion's invalidate falls between (WS1 part 10). That path waits for nothing. */
        struct obj *locked = t && t->on_buffer && t->backing && t->backing->cached == 2 ? t->backing : NULL;
        if (locked) pthread_mutex_lock(&locked->mu);
        const bool replaced = t && p->length <= TAIL_LENGTH &&
                              nmb_texture_replace(t->handle, p->region, p->level, p->slice, TAIL, p->bytes_per_row, p->bytes_per_image,
                                                  p->length);
        if (locked) pthread_mutex_unlock(&locked->mu);
        if (!t || p->length > TAIL_LENGTH) refuse(c, it, "texture replace: no such texture or short data");
        else if (!replaced) refuse(c, it, "nmb_texture_replace: %s", bridge_error());
        else {
            t->replaced_us = now_us();   /* the trace's (WS2 part 3) */
            /* Over a buffer: the pages the replace changed go back before the answer the guest waits for. */
            if (t->backing && t->backing->shadow) write_back_all(c, t->backing);
            if (it->h.seq) reply(c, it, 0, NULL, 0);
        }
        break;
    }
    case UG_TEXTURE_BUFFER_NEW: {
        NEED(struct ug_texture_on_buffer);
        struct obj *b = lookup(c, p->buffer, K_BUFFER);
        const struct NmbTextureDescriptor *d = (const void *)p->desc;
        if (b && ug_xr_format(d->format)) {   /* gp42: "extended range over a buffer" */
            xr_texture_on_buffer(c, it, p, b);
            break;
        }
        NmbTexture *t = !b ? NULL
                        : p->kind == UG_ON_BUFFER_LINEAR
                            ? nmb_texture_new_linear(b->handle, d, p->offset, p->bytes_per_row, p->bytes_per_image)
                            : nmb_texture_new_on_buffer(b->handle, d, p->offset, p->bytes_per_row, p->kind == UG_ON_BUFFER_SURFACE);
        struct obj *o = NULL;
        if (!t)
            refuse(c, it, "texture over buffer %u (kind %u, %" PRIu64 "x%" PRIu64 " format %" PRIu64 ", offset %" PRIu64 ", rows %" PRIu64
                   "): %s", p->buffer, p->kind, d->width, d->height, d->format, p->offset, p->bytes_per_row, b ? bridge_error() : "no such buffer");
        else if (!(o = new_obj(c, it, K_TEXTURE, t)))
            nmb_texture_release(t);
        else {
            o->backing = obj_ref(b);
            o->on_buffer = true;
            o->usage = d->usage;
            if (d->type == 2 && d->depth <= 1 && d->array_length <= 1 && p->bytes_per_row)   /* 2D: rows of the buffer */
                o->over_offset = p->offset, o->over_row = p->bytes_per_row, o->over_height = d->height;
            if (atomic_load(&b->display)) display_alias(c, o, "lies over");   /* WS2 part 3 */
        }
        break;
    }
#ifndef DDGPU_BEFORE_GP47   /* the host test's app before gp47 (run-metal-host-test.sh, video oldapp) refuses these */
    case UG_FEATURES: {
        struct ug_features f = {c->ycbcr_off ? 0 : UG_FEATURE_YCBCR_SURFACE};
#ifndef DDGPU_BEFORE_GP48   /* the host test's app before gp48 (run-metal-host-test.sh, flight oldapp) offers no frames in flight */
        if (!c->flight_off) f.bits |= UG_FEATURE_DISPLAY_FLIGHT;
#endif
        if (!c->fences_off) f.bits |= UG_FEATURE_FENCES;   /* task 12, "fences" */
        reply(c, it, 0, &f, sizeof f);
        break;
    }
    case UG_TEXTURE_SURFACE_NEW: {   /* gp47: "video frames" */
        NEED(struct ug_texture_on_surface);
        struct obj *b = lookup(c, p->buffer, K_BUFFER);
        const struct NmbTextureDescriptor *d = (const void *)p->desc;
        const uint32_t f = p->pixel_format;
        NmbTexture *t = !b || !b->shadow || c->ycbcr_off
                            ? NULL
                            : nmb_texture_new_on_surface(c->device, b->handle, d, p->offset, p->bytes_per_row, f, p->plane, p->width,
                                                         p->height, p->chroma_offset, p->chroma_bytes_per_row, p->ycbcr_matrix,
                                                         buffer_seed, b);
        struct obj *o = NULL;
        if (!t) {
            c->ycbcr_refused++;
            refuse(c, it, "YCbCr texture over buffer %u ('%c%c%c%c' %" PRIu64 "x%" PRIu64 ", format %" PRIu64 ", plane %" PRIu64 "): %s",
                   p->buffer, (char)(f >> 24), (char)(f >> 16), (char)(f >> 8), (char)f, p->width, p->height, d->format, p->plane,
                   !b || !b->shadow ? "no such shared buffer" : c->ycbcr_off ? "off (ycbcr=0)" : bridge_error());
        } else if (!(o = new_obj(c, it, K_TEXTURE, t))) {
            nmb_texture_release(t);
        } else {
            o->backing = obj_ref(b);   /* the bridge's seed reads it (buffer_seed): it outlives the texture */
            o->usage = d->usage;
            c->ycbcr_made++;
            /* gp49 (task 10): what the conversion read: the bytes the last texture over this buffer had, the guest's first bytes for
             * it, or none ever (a buffer made empty and never written) */
            const uint64_t generation = atomic_load(&b->xr_generation);
            const bool same = b->ycbcr_count && generation == b->ycbcr_generation, empty = !b->born_bytes && !generation;
            c->ycbcr_same += same;
            c->ycbcr_first += !b->ycbcr_count;
            c->ycbcr_empty += empty;
            b->ycbcr_count++;
            b->ycbcr_generation = generation;
            if (c->ycbcr_said < 3 || (empty && c->ycbcr_said < 6)) {
                c->ycbcr_said++;
                logf_("video frame: texture %u in format %" PRIu64 " over buffer %u ('%c%c%c%c' %" PRIu64 "x%" PRIu64 ", luma at %" PRIu64
                      " rows %" PRIu64 ", chroma at %" PRIu64 " rows %" PRIu64 ", matrix %u), converted by the bridge; %s%s", id, d->format,
                      p->buffer, (char)(f >> 24), (char)(f >> 16), (char)(f >> 8), (char)f, p->width, p->height, p->offset,
                      p->bytes_per_row, p->chroma_offset, p->chroma_bytes_per_row, p->ycbcr_matrix,
                      empty ? "the buffer NEVER GOT the guest's bytes (zeros converted)"
                      : same ? "over the bytes the last texture over it had"
                      : b->ycbcr_count == 1 ? "the first over this buffer" : "over bytes new since the last texture over it",
                      c->ycbcr_said == 3 ? "; no more of these lines this session (but for 3 over a buffer that never got bytes)" : "");
            }
        }
        break;
    }
#endif
    case UG_TEXTURE_GET_BYTES:
    case UG_TEXTURE_HASH: {
        NEED(struct ug_texture_region);
        struct obj *t = lookup(c, id, K_TEXTURE);
        uint8_t *bytes = t && p->length <= UG_MAX_RECORD - 64 ? scratch(c, p->length ? p->length : 1) : NULL;
        bool xr_read = false;   /* gp42: the buffer's bytes as they are */
        if (bytes && t->xr) {
            struct obj *b = xr_owner_of(t) ? xr_owner_of(t)->backing : NULL;
            memset(bytes, 0, p->length);
            if (b) pthread_mutex_lock(&b->mu);
            xr_read = b && xr_cpu_copy(t, p, bytes, false);
            if (b) pthread_mutex_unlock(&b->mu);
        }
        if (!bytes) {
            refuse(c, it, "texture read: no such texture or too long");
        } else if (t->xr && !xr_read) {
            refuse(c, it, "texture read: extended-range texture %u: a region (%" PRIu64 ",%" PRIu64 " %" PRIu64 "x%" PRIu64 " level %" PRIu64
                   " slice %" PRIu64 ") it cannot copy", id, p->region[0], p->region[1], p->region[3], p->region[4], p->level, p->slice);
        } else if (!xr_read && !nmb_texture_get_bytes(t->handle, bytes, p->bytes_per_row, p->bytes_per_image, p->length, p->region, p->level,
                                          p->slice)) {
            refuse(c, it, "nmb_texture_get_bytes: %s", bridge_error());
        } else if (it->h.op == UG_TEXTURE_GET_BYTES) {
            reply(c, it, 0, bytes, p->length);
        } else {
            struct ug_hash h = {ug_fnv1a64(UG_FNV_BASIS, bytes, p->length), p->length};
            reply(c, it, 0, &h, sizeof h);
        }
        break;
    }
    case UG_LIBRARY_NEW: {
        NEED(struct ug_library_new);
        if (p->length > TAIL_LENGTH) {
            refuse(c, it, "library: short data");
            break;
        }
        uint64_t t0 = now_us();
        NmbLibrary *lib = nmb_library_new(c->device, TAIL, p->length, p->air != 0);
        if (!lib) {
            refuse(c, it, "nmb_library_new: %s", bridge_error());
            break;
        }
        uint32_t count = nmb_library_function_count(lib);
        size_t at = 4, capacity = 4 + (size_t)count * 64;
        char *names = malloc(capacity);
        for (uint32_t i = 0; names && i < count; i++) {
            size_t n = nmb_library_function_name(lib, i, NULL, 0);
            if (at + n + 1 > capacity) {
                capacity = (at + n + 1) * 2;
                char *more = realloc(names, capacity);
                if (!more) break;
                names = more;
            }
            nmb_library_function_name(lib, i, names + at, n + 1);
            at += n + 1;
        }
        if (names) memcpy(names, &count, 4);
        logf_("library %u: %" PRIu64 " bytes (%s), %u functions, %.1f ms", id, p->length, p->air ? "AIR" : "metallib", count,
              (now_us() - t0) / 1e3);
        if (names && count && count <= 32) {   /* gp42: a small library's functions by name (gp41: Weather's VFX found no function for
                                                * its scripts in a library of 26 just loaded) */
            char text[1024];
            size_t used = 0;
            const char *name = names + 4;
            for (uint32_t i = 0; i < count && name < names + at && used < sizeof text; i++, name += strlen(name) + 1)
                used += (size_t)snprintf(text + used, sizeof text - used, "%s%s", i ? " " : "", name);
            logf_("library %u: its functions: %s%s", id, text, used >= sizeof text ? " ..." : "");
        }
        if (!names || !new_obj(c, it, K_LIBRARY, lib)) {
            nmb_library_release(lib);
            refuse(c, it, "library: no memory or bad id");
        } else {
            reply(c, it, 0, names, at);
        }
        free(names);
        break;
    }
    case UG_FUNCTION_NEW: {
        NEED(struct ug_function_new);
        struct obj *lib = lookup(c, p->library, K_LIBRARY);
        if (!lib || !TAIL_LENGTH || !memchr(TAIL, 0, TAIL_LENGTH)) {
            refuse(c, it, "function: no such library or no name");
            break;
        }
        NmbFunction *fn = nmb_function_new(lib->handle, (const char *)TAIL);
        if (!fn) {
            refuse(c, it, "nmb_function_new(%s): %s", (const char *)TAIL, bridge_error());
            break;
        }
        uint64_t type = nmb_function_type(fn);
        if (!new_obj(c, it, K_FUNCTION, fn)) {
            nmb_function_release(fn);
            refuse(c, it, "bad id");
        } else {
            reply(c, it, 0, &type, sizeof type);
        }
        break;
    }
    case UG_RENDER_PIPELINE_NEW:
    case UG_RENDER_PIPELINE_LINKED: {   /* gp45: with linked functions (ddgpu-wire.h) */
        NEED(struct ug_render_pipeline);
        struct obj *vertex = lookup(c, p->vertex, K_FUNCTION), *fragment = lookup(c, p->fragment, K_FUNCTION);
        if (!vertex || (p->fragment && !fragment)) {
            refuse(c, it, "render pipeline: no such function");
            break;
        }
        struct NmbRenderPipelineDescriptor d;
        memset(&d, 0, sizeof d);
        const bool linked = it->h.op == UG_RENDER_PIPELINE_LINKED;
        NmbFunction **handles = NULL;
        uint32_t counts[4] = {0};
        if (linked) {
            char why[160] = "no vertex descriptor";
            const size_t vd = sizeof(struct ug_vertex_descriptor);
            handles = TAIL_LENGTH >= vd ? linked_functions(c, TAIL + vd, TAIL_LENGTH - vd, counts, why, sizeof why) : NULL;
            if (!handles) {
                refuse(c, it, "render pipeline: %s", why);
                break;
            }
            d.vertex_linked = handles, d.vertex_linked_count = counts[0];
            d.vertex_private_linked = handles + counts[0], d.vertex_private_linked_count = counts[1];
            d.fragment_linked = handles + counts[0] + counts[1], d.fragment_linked_count = counts[2];
            d.fragment_private_linked = handles + counts[0] + counts[1] + counts[2], d.fragment_private_linked_count = counts[3];
        }
        d.vertex = vertex->handle;
        d.fragment = fragment ? fragment->handle : NULL;
        memcpy(d.colors, p->colors, sizeof d.colors);
        d.depth_format = p->depth_format;
        d.stencil_format = p->stencil_format;
        d.samples = p->samples;
        d.topology = p->topology;
        d.rasterization = p->rasterization;
        if (TAIL_LENGTH >= sizeof(struct ug_vertex_descriptor)) {
            const struct ug_vertex_descriptor *v = (const struct ug_vertex_descriptor *)TAIL;
            d.vertex_inputs = v->inputs;
            for (int i = 0; i < 31; i++) {
                d.attributes[i] = (struct NmbVertexAttribute){v->attributes[i][0], v->attributes[i][1], v->attributes[i][2]};
                d.layouts[i] = (struct NmbVertexLayout){v->layouts[i][0], v->layouts[i][1], v->layouts[i][2]};
            }
        }
        uint64_t t0 = now_us();
        NmbRenderPipeline *pipeline = nmb_render_pipeline_new(c->device, &d);
        free(handles);
        count_pipeline(c, now_us() - t0);
        char with[96] = "";
        if (linked)
            snprintf(with, sizeof with, " (linked functions: vertex %u + %u private, fragment %u + %u private)", counts[0], counts[1],
                     counts[2], counts[3]);
        logf_("render pipeline %u: %s, %.1f ms%s", id, pipeline ? "made" : "refused", (now_us() - t0) / 1e3, with);
        if (!pipeline) refuse(c, it, "nmb_render_pipeline_new: %s", bridge_error());
        else if (!new_obj(c, it, K_RENDER_PIPELINE, pipeline)) {
            nmb_render_pipeline_release(pipeline);
            refuse(c, it, "bad id");
        } else reply(c, it, 0, NULL, 0);
        break;
    }
    case UG_COMPUTE_PIPELINE_NEW: {
        NEED(struct ug_compute_pipeline);
        struct obj *fn = lookup(c, p->function, K_FUNCTION);
        if (!fn) {
            refuse(c, it, "compute pipeline: no such function");
            break;
        }
        uint64_t t0 = now_us();
        NmbComputePipeline *pipeline = nmb_compute_pipeline_new(c->device, fn->handle);
        count_pipeline(c, now_us() - t0);
        logf_("compute pipeline %u: %s, %.1f ms", id, pipeline ? "made" : "refused", (now_us() - t0) / 1e3);
        if (!pipeline) {
            refuse(c, it, "nmb_compute_pipeline_new: %s", bridge_error());
            break;
        }
        uint64_t facts[2] = {nmb_compute_pipeline_max_threads(pipeline), nmb_compute_pipeline_execution_width(pipeline)};
        if (!new_obj(c, it, K_COMPUTE_PIPELINE, pipeline)) {
            nmb_compute_pipeline_release(pipeline);
            refuse(c, it, "bad id");
        } else reply(c, it, 0, facts, sizeof facts);
        break;
    }
    case UG_COMPUTE_PIPELINE_LINKED: {   /* gp45 (ddgpu-wire.h) */
        NEED(struct ug_compute_linked);
        struct obj *fn = lookup(c, p->function, K_FUNCTION);
        if (!fn) {
            refuse(c, it, "compute pipeline: no such function");
            break;
        }
        char why[160];
        uint32_t counts[4] = {0};
        NmbFunction **handles = linked_functions(c, TAIL, TAIL_LENGTH, counts, why, sizeof why);
        if (!handles || counts[2] || counts[3]) {
            refuse(c, it, "compute pipeline: %s", handles ? "linked functions for a third or fourth list" : why);
            free(handles);
            break;
        }
        struct NmbComputePipelineDescriptor d;
        memset(&d, 0, sizeof d);
        d.function = fn->handle;
        d.max_threads = p->max_threads;
        d.multiple_of_execution_width = p->multiple_of_execution_width;
        d.max_call_stack_depth = p->max_call_stack_depth;
        d.linked = handles, d.linked_count = counts[0];
        d.private_linked = handles + counts[0], d.private_linked_count = counts[1];
        uint64_t t0 = now_us();
        NmbComputePipeline *pipeline = nmb_compute_pipeline_new_with_descriptor(c->device, &d, NULL);
        free(handles);
        count_pipeline(c, now_us() - t0);
        logf_("compute pipeline %u: %s, %.1f ms (linked functions: %u + %u private)", id, pipeline ? "made" : "refused",
              (now_us() - t0) / 1e3, counts[0], counts[1]);
        if (!pipeline) {
            refuse(c, it, "nmb_compute_pipeline_new_with_descriptor: %s", bridge_error());
            break;
        }
        uint64_t facts[2] = {nmb_compute_pipeline_max_threads(pipeline), nmb_compute_pipeline_execution_width(pipeline)};
        if (!new_obj(c, it, K_COMPUTE_PIPELINE, pipeline)) {
            nmb_compute_pipeline_release(pipeline);
            refuse(c, it, "bad id");
        } else reply(c, it, 0, facts, sizeof facts);
        break;
    }
    case UG_DEVICE_ANSWERS: {
        size_t at = 4, capacity = 8192;
        uint8_t *list = malloc(capacity);
        uint32_t count = 0, kind = 0;
        for (const char *name; list && (name = nmb_device_answer_selector(count, &kind)); count++) {
            size_t n = strlen(name) + 1;
            if (at + sizeof(struct ug_answer) + n > capacity) {
                capacity = (at + sizeof(struct ug_answer) + n) * 2;
                uint8_t *more = realloc(list, capacity);
                if (!more) {
                    free(list);
                    list = NULL;
                    break;
                }
                list = more;
            }
            struct ug_answer a = {kind, 0, 0};
            if (kind == NMB_ANSWER_COUNT || kind == NMB_ANSWER_FLAG) a.answered = nmb_device_answer(c->device, name, 0, &a.value) ? 1u : 0u;
            memcpy(list + at, &a, sizeof a);
            memcpy(list + at + sizeof a, name, n);
            at += sizeof a + n;
        }
        if (!list) {
            refuse(c, it, "device answers: no memory");
            break;
        }
        memcpy(list, &count, 4);
        logf_("device answers: %u selectors", count);
        reply(c, it, 0, list, at);
        free(list);
        break;
    }
    case UG_DEVICE_ANSWER: {
        NEED(uint64_t);
        uint64_t value = 0;
        if (!TAIL_LENGTH || !memchr(TAIL, 0, TAIL_LENGTH))
            refuse(c, it, "device answer: no selector");
        else if (!nmb_device_answer(c->device, (const char *)TAIL, *p, &value))
            refuse(c, it, "nmb_device_answer(%s, %" PRIu64 "): %s", (const char *)TAIL, *p, bridge_error());
        else
            reply(c, it, 0, &value, sizeof value);
        break;
    }
    case UG_OBJECT_CALL: {
        NEED(struct ug_object_call);
        if (p->call == UG_OBJECT_WRITE_BACK && !id) {
            if (p->args[0] > UG_WB_RANGES) {
                refuse(c, it, "write-back mode %" PRIu64 ": unknown", p->args[0]);
                break;
            }
            atomic_store(&c->wb_mode, (uint32_t)p->args[0]);
            atomic_store(&c->wb_every, (uint32_t)(p->args[1] > 1000000 ? 1000000 : p->args[1]));
            static const char *const names[] = {"every buffer held", "the buffers written", "the ranges written"};
            logf_("write-back: compares %s, all held every %u command buffers", names[p->args[0]],
                  atomic_load(&c->wb_every) ? atomic_load(&c->wb_every) : 30);
            break;
        }
        if (p->call == UG_OBJECT_KEEP) {
            struct obj *b = lookup(c, id, K_BUFFER);
            if (!b || !b->shadow) refuse(c, it, "keep: %u is no shared buffer", id);
            else atomic_store(&b->keep, p->args[0] != 0);
            break;
        }
#ifndef DDGPU_BEFORE_GP46
        if (p->call == UG_OBJECT_SURFACE) {   /* gp46, "surface hand-off" */
            const char *why = handoff_name(c, lookup(c, id, K_BUFFER), (uint32_t)p->args[0]);
            if (why) refuse(c, it, "surface %" PRIu64 ": buffer %u %s", p->args[0], id, why);
            break;
        }
#endif
#ifndef DDGPU_BEFORE_WS2   /* the host test's app before WS2 part 1 (run-metal-host-test.sh, ws2 oldapp) refuses the display */
        if (p->call == UG_OBJECT_DISPLAY) {   /* WS2 part 1, "the display" */
            struct obj *b = lookup(c, id, K_BUFFER);
            char who[96];
            const uint32_t format = (uint32_t)(p->args[0] >> 32), width = (uint32_t)(p->args[1] & 0xffff),
                           height = (uint32_t)((p->args[1] >> 16) & 0xffff), row = (uint32_t)(p->args[1] >> 32);
            if (!b || !b->shadow) {
                refuse(c, it, "display: %u is no shared buffer", id);
            } else if (!(p->args[0] & 1)) {
                atomic_store(&b->display, false);
                atomic_store(&b->keep, false);
            } else if ((format != UG_FOURCC_BGRA && format != UG_FOURCC_RGBA) || !width || !height || width > 8192 || height > 8192 ||
                       row < width * 4 || row % 4 || (uint64_t)row * height > b->length) {
                refuse(c, it, "display: buffer %u (%" PRIu64 " bytes) is no %ux%u BGRA or RGBA picture with rows of %u bytes (format %#x): "
                       "written back as before", id, b->length, width, height, row, format);
            } else if (!atomic_load(&b->display) && !display_take(c, who, sizeof who)) {
                refuse(c, it, "display: buffer %u: %s shows the display; this session's framebuffers are written back as before", id,
                       who);
            } else if (!atomic_load(&b->display)) {
                b->display_format = format, b->display_width = width, b->display_height = height, b->display_row = row;
                atomic_store(&b->keep, true);
                atomic_store(&b->display, true);   /* after the picture: the completions read it once they see this */
                if (!c->display_framebuffers++)
                    logf_("display: buffer %u is one of the guest's display framebuffers (%ux%u %.4s): kept here, shown at its "
                          "presentations", id, width, height, format == UG_FOURCC_BGRA ? "BGRA" : "RGBA");
                for (uint32_t i = 0; i < c->table_capacity; i++)   /* WS2 part 3: the textures already over its bytes */
                    if (c->table[i] && c->table[i]->kind == K_TEXTURE && c->table[i]->backing == b)
                        display_alias(c, c->table[i], "(made before it was marked) lies over");
            }
            break;
        }
#endif
        const char *text = TAIL_LENGTH && memchr(TAIL, 0, TAIL_LENGTH) ? (const char *)TAIL : NULL;
        struct obj *fn = p->call == UG_OBJECT_FUNCTION_NAME ? lookup(c, id, K_FUNCTION) : NULL;
        if (!fn || !text) refuse(c, it, "object call %u on %u: no such function or no name", p->call, id);
        else if (!nmb_function_set_specialized_name(fn->handle, *text ? text : NULL)) refuse(c, it, "nmb_function_set_specialized_name: %s", bridge_error());
        break;
    }
    case UG_FUNCTION_SPECIALIZED: {
        NEED(struct ug_function_specialized);
        struct obj *lib = lookup(c, p->library, K_LIBRARY);
        const uint8_t *at = TAIL, *end = TAIL + TAIL_LENGTH;
        const char *name = (const char *)at;
        const uint8_t *nul = memchr(at, 0, TAIL_LENGTH);
        if (!lib || !nul || p->count > 4096) {
            refuse(c, it, "specialized function: no such library, no name or too many constants");
            break;
        }
        at = nul + 1;
        struct NmbConstant *constants = p->count ? calloc(p->count, sizeof *constants) : NULL;
        bool bad = p->count && !constants;
        for (uint32_t i = 0; !bad && i < p->count; i++) {
            struct ug_constant k;
            if ((size_t)(end - at) < sizeof k) { bad = true; break; }
            memcpy(&k, at, sizeof k);
            at += sizeof k;
            if ((size_t)(end - at) < (uint64_t)k.name_length + k.value_length || (k.name_length && at[k.name_length - 1])) { bad = true; break; }
            constants[i] = (struct NmbConstant){k.type, k.index, k.name_length ? (const char *)at : NULL, at + k.name_length, k.value_length};
            at += k.name_length + k.value_length;
        }
        NmbFunction *fn = NULL;
        if (bad) {
            refuse(c, it, "specialized function %s: bad constants", name);
            free(constants);
            break;
        }
        switch (p->mode) {
        case UG_SPECIALIZE: fn = nmb_function_new_specialized(lib->handle, name, constants, p->count); break;
        case UG_SPECIALIZE_ZERO_REST: fn = nmb_function_new_specialized_zero_rest(lib->handle, name, constants, p->count); break;
        case UG_SPECIALIZE_ZERO: fn = nmb_function_new_zero_constants(lib->handle, name); break;
        case UG_SPECIALIZE_REQUIRED: fn = nmb_function_new_required_constants(lib->handle, name, p->one_index); break;
        }
        free(constants);
        if (!fn) {
            refuse(c, it, "specialized function %s (%u constants): %s", name, p->count, p->mode > UG_SPECIALIZE_REQUIRED ? "bad mode" : bridge_error());
            break;
        }
        uint64_t type = nmb_function_type(fn);
        if (!new_obj(c, it, K_FUNCTION, fn)) {
            nmb_function_release(fn);
            refuse(c, it, "bad id");
        } else {
            reply(c, it, 0, &type, sizeof type);
        }
        break;
    }
    case UG_DEPTH_STENCIL_NEW: {
        NEED(struct NmbDepthStencilDescriptor);
        NmbDepthStencil *s = nmb_depth_stencil_new(c->device, p);
        if (!s) refuse(c, it, "nmb_depth_stencil_new: %s", bridge_error());
        else if (!new_obj(c, it, K_DEPTH_STENCIL, s)) nmb_depth_stencil_release(s);
        break;
    }
    case UG_SAMPLER_NEW: {
        NEED(struct NmbSamplerDescriptor);
        NmbSampler *s = nmb_sampler_new(c->device, p);
        if (!s) refuse(c, it, "nmb_sampler_new: %s", bridge_error());
        else if (!new_obj(c, it, K_SAMPLER, s)) nmb_sampler_release(s);
        break;
    }
    case UG_FENCE_NEW: {   /* task 12: "fences" */
        NmbFence *f = c->fences_off ? NULL : nmb_fence_new(c->device);
        if (!f) {
            c->fences_refused++;
            refuse(c, it, "nmb_fence_new: %s", c->fences_off ? "off (fences=0)" : bridge_error());
        } else if (!new_obj(c, it, K_FENCE, f)) {
            nmb_fence_release(f);
        } else if (!c->fences_made++) {   /* said once: WindowServer's session never ends, so it has no session line */
            logf_("fences: the first of this session made (fence %u)", it->h.id);
        }
        break;
    }
    case UG_TEXTURE_VIEW_NEW: {
        NEED(struct ug_texture_view);
        struct obj *parent = lookup(c, p->parent, K_TEXTURE);
        /* gp42: a view in an extended-range format of a texture held as a stand-in views the stand-in */
        const bool xr = parent && parent->xr && ug_xr_format(p->format);
        const uint64_t format = xr ? UG_FMT_RGBA16F : p->format;
        NmbTexture *v = !parent ? NULL
                        : p->flags & 2 ? nmb_texture_new_view_swizzle(parent->handle, format, p->kind, p->levels, p->slices, p->swizzle)
                                       : nmb_texture_new_view(parent->handle, format, p->kind, p->levels, p->slices, p->flags & 1);
        struct obj *o = NULL;
        if (!v && parent) {   /* gp40: Weather's VFX had one refused, a type change; the line names both textures' shapes */
            struct NmbTextureDescriptor d;
            nmb_texture_describe(parent->handle, &d);
            char asked[96];
            if (p->flags & 1) snprintf(asked, sizeof asked, "the whole texture");
            else
                snprintf(asked, sizeof asked, "%s, levels %" PRIu64 "+%" PRIu64 ", slices %" PRIu64 "+%" PRIu64, texture_type_name(p->kind),
                         p->levels[0], p->levels[1], p->slices[0], p->slices[1]);
            refuse(c, it, "texture view of %u (format %" PRIu64 ": %s%s) of a %s %" PRIu64 "x%" PRIu64 "x%" PRIu64 " in format %" PRIu64
                   ", %" PRIu64 " levels, %" PRIu64 " slices, %" PRIu64 " samples, usage %#" PRIx64 ": %s", p->parent, p->format, asked,
                   p->flags & 2 ? ", a swizzle" : "", texture_type_name(d.type), d.width, d.height, d.depth, d.format, d.levels,
                   d.array_length, d.samples, d.usage, bridge_error());
        } else if (!v) refuse(c, it, "texture view of %u (format %" PRIu64 "): no such texture", p->parent, p->format);
        else if (!(o = new_obj(c, it, K_TEXTURE, v))) nmb_texture_release(v);
        else {
            o->backing = obj_ref(parent->backing);   /* a view of a texture over a buffer shares its bytes */
            o->usage = parent->usage;
            o->parent = parent->id;
            if (xr) o->xr = (uint16_t)p->format, o->xr_owner = obj_ref(parent->xr_owner ? parent->xr_owner : parent);
            if ((p->flags & 1) || (p->levels[0] == 0 && p->slices[0] == 0))   /* its level 0 is the parent's: the same rows */
                o->over_offset = parent->over_offset, o->over_row = parent->over_row, o->over_height = parent->over_height;
            if (o->backing && atomic_load(&o->backing->display)) display_alias(c, o, "(a view) lies over");   /* WS2 part 3 */
        }
        break;
    }
    case UG_DEVICE_CALL: {
        NEED(struct ug_device_call);
        uint64_t value = 0;
        if (p->call == UG_DEVICE_LINEAR_BYTES_PER_ROW && (value = nmb_device_linear_bytes_per_row(c->device, p->args[0], p->args[1])))
            reply(c, it, 0, &value, sizeof value);
        else
            refuse(c, it, "device call %u: %s", p->call, p->call == UG_DEVICE_LINEAR_BYTES_PER_ROW ? bridge_error() : "unknown");
        break;
    }
    case UG_QUEUE_NEW: {
        NmbQueue *q = nmb_queue_new(c->device);
        if (!q) refuse(c, it, "nmb_queue_new: %s", bridge_error());
        else if (!new_obj(c, it, K_QUEUE, q)) nmb_queue_release(q);
        break;
    }
    case UG_CB_NEW: {
        NEED(struct ug_cb_new);
        struct obj *q = lookup(c, p->queue, K_QUEUE);
        NmbCommandBuffer *cb = q ? nmb_command_buffer_new(q->handle) : NULL;
        struct obj *o = NULL;
        if (!cb) refuse(c, it, "nmb_command_buffer_new: %s", q ? bridge_error() : "no such queue");
        else if (!(o = new_obj(c, it, K_COMMAND_BUFFER, cb))) nmb_command_buffer_release(cb);
        else trace_begin(c, o);   /* WS2 part 3 */
        break;
    }
    case UG_CB_COMMIT: {
        NEED(struct ug_cb_commit);
        struct obj *cb = lookup(c, id, K_COMMAND_BUFFER);
        if (!cb || cb->committed) {
            refuse(c, it, "commit: no such command buffer, or committed already");
            break;
        }
        cb->committed = true;
        cb->notify = p->notify != 0;
        cb->commit_us = it->arrived_us;
        const uint64_t t_commit = now_us();
        cb->queued_us = t_commit - it->arrived_us;
        obj_ref(cb);   /* the completion's, dropped by the executor once retired */
        pthread_mutex_lock(&c->qmu);
        c->inflight++;
        pthread_mutex_unlock(&c->qmu);
        for (size_t i = 0; i < cb->held_count; i++) xr_in(c, cb->held[i]);   /* gp42: the stand-ins take in their buffers' bytes */
        display_copy_encode(c, cb);   /* WS2 part 2: the GPU's copy of the framebuffer it rendered, as its last command */
        trace_commit(c, cb);          /* WS2 part 3: before the commit call, after which its completion owns its dumps */
        cb->submitted_us = t_commit;
        const bool accepted = nmb_command_buffer_on_completed(cb->handle, completed, cb) && nmb_command_buffer_commit(cb->handle);
        const uint64_t call = now_us() - t_commit;
        atomic_store(&cb->commit_call_us, call ? call : 1);
        if (!accepted) {
            char why[512];
            snprintf(why, sizeof why, "commit: %s", bridge_error());
            logf_("command buffer %u: %s", id, why);
            /* Whether the runtime still runs the handler after a refused commit is not promised: whichever of the two comes first
             * answers the guest. The completion's reference is kept (a refused commit leaks its command buffer) so a late handler
             * never touches freed memory. */
            if (!atomic_exchange(&cb->finished, true)) {
                pthread_mutex_lock(&c->qmu);
                c->inflight--;
                atomic_store(&cb->answered, true);   /* gp48 */
                pthread_cond_broadcast(&c->qcv);
                pthread_mutex_unlock(&c->qmu);
                struct ug_cb_done d = {5, (uint32_t)strlen(why), 0, 0, 0};
                if (cb->notify) send_rec(c, UG_CB_DONE, 0, id, &d, sizeof d, why, d.error_length);
            }
            break;
        }
        obj_put(c->last_commit);
        c->last_commit = obj_ref(cb);
        break;
    }
    case UG_RENDER_ENCODER_NEW: {
        NEED(struct ug_render_pass);
        struct obj *cb = lookup(c, p->command_buffer, K_COMMAND_BUFFER);
        if (!cb) {
            refuse(c, it, "render encoder: no such command buffer");
            break;
        }
        struct NmbRenderPassDescriptor d;
        memset(&d, 0, sizeof d);
        const struct ug_pass_attachment *in[10];
        struct NmbPassAttachment *out[10];
        for (int i = 0; i < 8; i++) {
            in[i] = &p->colors[i];
            out[i] = &d.colors[i];
        }
        in[8] = &p->depth, out[8] = &d.depth;
        in[9] = &p->stencil, out[9] = &d.stencil;
        bool ok = true;
        for (int i = 0; i < 10; i++) {
            struct obj *t = lookup(c, in[i]->texture, K_TEXTURE), *r = lookup(c, in[i]->resolve_texture, K_TEXTURE);
            if ((in[i]->texture && !t) || (in[i]->resolve_texture && !r)) ok = false;
            *out[i] = (struct NmbPassAttachment){
                .texture = t ? t->handle : NULL, .level = in[i]->level, .slice = in[i]->slice, .depth_plane = in[i]->depth_plane,
                .load = in[i]->load, .store = in[i]->store, .resolve_texture = r ? r->handle : NULL, .resolve_level = in[i]->resolve_level,
                .resolve_slice = in[i]->resolve_slice, .resolve_depth_plane = in[i]->resolve_depth_plane,
                .resolve_filter = in[i]->resolve_filter,
            };
            memcpy(out[i]->clear, in[i]->clear, sizeof out[i]->clear);
        }
        struct obj *visibility = lookup(c, p->visibility, K_BUFFER);
        d.width = p->width;
        d.height = p->height;
        d.array_length = p->array_length;
        d.samples = p->samples;
        d.visibility = visibility ? visibility->handle : NULL;
        /* WS2 part 3: a dumping command buffer's framebuffer as the first pass that loads it finds it */
        for (int i = 0; ok && i < 8 && cb->trace && cb->trace->dump && !cb->trace->dumped_before; i++) {
            struct obj *t = lookup(c, in[i]->texture, K_TEXTURE);
            if (!t || in[i]->load != 1 || in[i]->level || in[i]->slice || !t->backing || !atomic_load(&t->backing->display)) continue;
            trace_dump(c, cb, t, cb->trace->encoders + 1, "before");
            cb->trace->dumped_before = true;
        }
        /* task 15: which texture a pass renders into without RenderTarget usage (gp50: Maps, BGRA8Unorm_sRGB) */
        for (int i = 0, counted = 0; ok && i < 8; i++) {
            struct obj *t = lookup(c, in[i]->texture, K_TEXTURE);
            if (!t || !t->usage || (t->usage & 4)) continue;
            if (!counted++) c->no_rt_passes++;
            if (c->no_rt_said >= 6) continue;
            c->no_rt_said++;
            struct NmbTextureDescriptor td, pd;
            nmb_texture_describe(t->handle, &td);
            struct obj *parent = t->parent ? lookup(c, t->parent, K_TEXTURE) : NULL;
            char of[160] = "";
            if (parent) {
                nmb_texture_describe(parent->handle, &pd);
                snprintf(of, sizeof of, ", a view of texture %u (format %" PRIu64 ", %s, usage %#" PRIx64 ")", parent->id, pd.format,
                         texture_type_name(pd.type), parent->usage);
            }
            char over[96] = "";
            if (t->backing)
                snprintf(over, sizeof over, ", over buffer %u%s%.0u", t->backing->id, t->backing->surface_id ? " of IOSurface " : "",
                         t->backing->surface_id);
            logf_("pass %u: colour attachment %d is texture %u (%" PRIu64 "x%" PRIu64 " format %" PRIu64 ", %s, %" PRIu64 " levels, usage %#"
                  PRIx64 "%s%s), made without RenderTarget usage; Metal's validation stops this, Apple's driver renders%s", it->h.id, i,
                  t->id, td.width, td.height, td.format, texture_type_name(td.type), td.levels, t->usage, of, over,
                  c->no_rt_said == 6 ? "; no more of these lines this session (its end counts them)" : "");
        }
        NmbEncoder *e = ok ? nmb_render_encoder_new(cb->handle, &d) : NULL;
        if (!e) {
            refuse(c, it, "nmb_render_encoder_new: %s", ok ? bridge_error() : "no such texture");
            break;
        }
        /* What the pass writes ("what a command buffer writes"): a colour attachment it loads, at level 0 slice 0, only where its draws
         * reach (render_end); the rest all. */
        struct obj *o = new_obj(c, it, K_ENCODER, e);
        TALLY(cb, render);
        c->passes_since_present++;   /* WS2 part 4 */
        hold_written(cb, visibility);
        for (int i = 0; i < 10; i++) {
            struct obj *t = lookup(c, in[i]->texture, K_TEXTURE);
            hold_written(cb, lookup(c, in[i]->resolve_texture, K_TEXTURE));
            if (t && i < 8 && in[i]->load == 1) TALLY(cb, loads);
            if (o && t && i < 8 && in[i]->load == 1 && !in[i]->level && !in[i]->slice && !in[i]->depth_plane) {
                hold(cb, t);
                o->loads[i] = obj_ref(t);
            } else {
                hold_written(cb, t);
            }
        }
        if (o) {
            o->cb = obj_ref(cb);
            o->render = true;
            o->etrace = trace_encoder(cb, 'R');
        } else {
            nmb_encoder_discard(e);
        }
        if (o && o->etrace) {   /* WS2 part 3: the pass's attachments, as "t56(fb55):cs" */
            static const char loads[] = "dlc", stores[] = "dsrRuC";   /* MTLLoadAction; MTLStoreAction */
            struct enc_trace *et = o->etrace;
            size_t at = 0;
            for (int i = 0; i < 10 && at + 64 < sizeof et->head; i++) {
                struct obj *t = lookup(c, in[i]->texture, K_TEXTURE), *r = lookup(c, in[i]->resolve_texture, K_TEXTURE);
                if (!t) continue;
                trace_describe(c, t);
                trace_describe(c, r);
                char fb[24] = "", sub[48] = "", resolve[24] = "";
                if (t->backing && atomic_load(&t->backing->display)) snprintf(fb, sizeof fb, "(fb%u)", t->backing->id);
                if (in[i]->level || in[i]->slice || in[i]->depth_plane)
                    snprintf(sub, sizeof sub, "@%" PRIu64 "/%" PRIu64, in[i]->level, in[i]->slice + in[i]->depth_plane);
                if (r) snprintf(resolve, sizeof resolve, ">t%u", r->id);
                at += (size_t)snprintf(et->head + at, sizeof et->head - at, "%s%st%u%s:%c%c%s%s", at ? " " : "", i == 8 ? "z" : i == 9 ? "st" : "",
                                       t->id, fb, in[i]->load < 3 ? loads[in[i]->load] : '?', in[i]->store < 6 ? stores[in[i]->store] : '?',
                                       sub, resolve);
                if (i < 8 && !in[i]->level && !in[i]->slice && !in[i]->depth_plane) et->targets[i] = t->id;
            }
            if (p->width && at + 32 < sizeof et->head)
                snprintf(et->head + at, sizeof et->head - at, " %" PRIu64 "x%" PRIu64, p->width, p->height);
        }
        /* WS2 part 2: a colour attachment over a display framebuffer (level 0, slice 0) is the one its commit copies, held above. */
        for (int i = 0; o && i < 8; i++) {
            struct obj *t = lookup(c, in[i]->texture, K_TEXTURE);
            if (!t || !t->backing || !atomic_load(&t->backing->display) || in[i]->level || in[i]->slice) continue;
            cb->display_target = t;
#ifndef DDGPU_BEFORE_WS2
            if (c->held) display_held_pass(c, cb, t->backing);   /* WS2 part 4: the frame went on here, or the next one began */
#endif
            uint32_t seen = 0;
            while (seen < c->display_target_count && (c->display_targets[seen].framebuffer != t->backing->id ||
                                                      c->display_targets[seen].texture != t->id))
                seen++;
            if (seen == c->display_target_count && seen < 16) {   /* a new pair: logged */
                c->display_targets[c->display_target_count++] = (typeof(c->display_targets[0])){t->backing->id, t->id};
                struct NmbTextureDescriptor td;
                nmb_texture_describe(t->handle, &td);
                logf_("display: command buffer %u renders into framebuffer %u through texture %u (attachment %d, %" PRIu64 "x%" PRIu64
                      " format %" PRIu64 " type %" PRIu64 " usage %#" PRIx64 ", rows of %" PRIu64 " bytes at %" PRIu64 "%s, load %" PRIu64 " "
                      "store %" PRIu64 ")", cb->id, t->backing->id, t->id, i, td.width, td.height, td.format, td.type, td.usage, t->over_row,
                      t->over_offset, t->on_buffer ? "" : ", a view", in[i]->load, in[i]->store);
            }
            break;
        }
        break;
    }
    case UG_COMPUTE_ENCODER_NEW:
    case UG_BLIT_ENCODER_NEW: {
        NEED(struct ug_encoder_new);
        struct obj *cb = lookup(c, p->command_buffer, K_COMMAND_BUFFER);
        NmbEncoder *e = !cb ? NULL : it->h.op == UG_COMPUTE_ENCODER_NEW ? nmb_compute_encoder_new(cb->handle) : nmb_blit_encoder_new(cb->handle);
        if (!e) {
            refuse(c, it, "encoder: %s", cb ? bridge_error() : "no such command buffer");
            break;
        }
        struct obj *o = new_obj(c, it, K_ENCODER, e);
        if (it->h.op == UG_COMPUTE_ENCODER_NEW) TALLY(cb, compute);
        else TALLY(cb, blit);
        if (o) o->cb = obj_ref(cb), o->etrace = trace_encoder(cb, it->h.op == UG_COMPUTE_ENCODER_NEW ? 'C' : 'B');
        else nmb_encoder_discard(e);
        break;
    }
    case UG_ENC_END: {
        struct obj *e = lookup(c, id, K_ENCODER);
        if (!e || !e->handle) {
            refuse(c, it, "end: no such encoder");
            break;
        }
        if (e->render) render_end(e);
        /* WS2 part 3: its piece of the trace, and in a dumping command buffer its render targets after it */
        struct obj *dumping = e->etrace && e->cb && e->cb->trace && e->cb->trace->dump && e->render ? obj_ref(e->cb) : NULL;
        uint32_t targets[8] = {0}, ordinal = e->etrace ? e->etrace->ordinal : 0;
        if (dumping) memcpy(targets, e->etrace->targets, sizeof targets);
        trace_encoder_end(c, e);
        bool ok = nmb_encoder_end(e->handle);
        e->handle = NULL;   /* the end released it */
        c->table[id] = NULL;
        obj_put(e);
        if (!ok) refuse(c, it, "nmb_encoder_end: %s", bridge_error());
        for (int i = 0; ok && dumping && i < 8; i++) {
            struct obj *t = targets[i] ? lookup(c, targets[i], K_TEXTURE) : NULL;
            char what[4] = {'a', (char)('0' + i), 0, 0};
            if (t) trace_dump(c, dumping, t, ordinal, what);
        }
        obj_put(dumping);
        break;
    }
    default: {
        /* the encoder's commands */
        if (it->h.op < UG_ENC_SET_BUFFER || it->h.op > UG_ENC_CALL) {
            refuse(c, it, "unknown op %u", it->h.op);
            break;
        }
        struct obj *e = lookup(c, id, K_ENCODER);
        if (!e || !e->handle) {
            refuse(c, it, "op %u: no such encoder", it->h.op);
            break;
        }
        bool ok = false;
        switch (it->h.op) {
        case UG_ENC_SET_BUFFER: {
            NEED(struct ug_set_buffer);
            struct obj *b = lookup(c, p->buffer, K_BUFFER);
            ok = (!p->buffer || b) && nmb_encoder_set_buffer(e->handle, p->stage, b ? b->handle : NULL, p->offset, p->index);
            if (ok && b) TALLY(e->cb, bound);
            if (ok) hold_written(e->cb, b);   /* a shader may write it */
            break;
        }
        case UG_ENC_SET_BYTES: {
            NEED(struct ug_set_bytes);
            ok = p->length <= TAIL_LENGTH && nmb_encoder_set_bytes(e->handle, p->stage, TAIL, p->length, p->index);
            break;
        }
        case UG_ENC_SET_TEXTURE: {
            NEED(struct ug_set_texture);
            struct obj *t = lookup(c, p->texture, K_TEXTURE);
            ok = (!p->texture || t) && nmb_encoder_set_texture(e->handle, p->stage, t ? t->handle : NULL, p->index);
            if (ok && t && (!t->usage || (t->usage & 2))) hold_written(e->cb, t);   /* ShaderWrite, or Unknown (0: any use) */
            else if (ok) hold(e->cb, t);
            if (ok && t) trace_bind(e->etrace, t->id);   /* WS2 part 3 */
            break;
        }
        case UG_RENDER_SET_PIPELINE: {
            NEED(struct ug_object);
            struct obj *pipeline = lookup(c, p->object, K_RENDER_PIPELINE);
            ok = pipeline && nmb_render_set_pipeline(e->handle, pipeline->handle);
            if (ok) hold(e->cb, pipeline);
            break;
        }
        case UG_RENDER_SET_VIEWPORT: {
            NEED(struct ug_viewport);
            ok = nmb_render_set_viewport(e->handle, p->values);
            break;
        }
        case UG_RENDER_DRAW: {
            NEED(struct ug_draw);
            ok = nmb_render_draw(e->handle, p->primitive, p->start, p->count, p->instances, p->base_instance);
            if (ok) note_draw(e);
            break;
        }
        case UG_COMPUTE_SET_PIPELINE: {
            NEED(struct ug_object);
            struct obj *pipeline = lookup(c, p->object, K_COMPUTE_PIPELINE);
            ok = pipeline && nmb_compute_set_pipeline(e->handle, pipeline->handle);
            if (ok) hold(e->cb, pipeline);
            break;
        }
        case UG_COMPUTE_DISPATCH: {
            NEED(struct ug_dispatch);
            ok = nmb_compute_dispatch(e->handle, p->size, p->per_group, p->threads != 0);
            if (ok) TALLY(e->cb, dispatches);
            if (ok && e->etrace) e->etrace->dispatches++;   /* WS2 part 3 */
            break;
        }
        case UG_BLIT_COPY_BUFFER: {
            NEED(struct ug_copy_buffer);
            struct obj *s = lookup(c, p->source, K_BUFFER), *d = lookup(c, p->destination, K_BUFFER);
            ok = s && d && nmb_blit_copy_buffer(e->handle, s->handle, p->source_offset, d->handle, p->destination_offset, p->size);
            if (ok) TALLY(e->cb, copies);
            if (ok) trace_op(e->etrace, "cb b%u>b%u (%" PRIu64 " bytes)", s->id, d->id, p->size);   /* WS2 part 3 */
            hold(e->cb, s);
            hold_bytes(e->cb, d, p->destination_offset, p->destination_offset + p->size);
            break;
        }
        case UG_BLIT_FILL_BUFFER: {
            NEED(struct ug_fill_buffer);
            struct obj *b = lookup(c, p->buffer, K_BUFFER);
            ok = b && nmb_blit_fill_buffer(e->handle, b->handle, p->start, p->end, (uint8_t)p->value);
            if (ok) TALLY(e->cb, fills);
            if (ok) trace_op(e->etrace, "fb b%u", b->id);   /* WS2 part 3 */
            hold_bytes(e->cb, b, p->start, p->end);
            break;
        }
        case UG_ENC_CALL: {
            NEED(struct ug_enc_call);
            const char *why = enc_call(c, e, p);
            if (why) {
                refuse(c, it, "%s", why);
                return;
            }
            ok = true;
            break;
        }
        default:
            refuse(c, it, "unknown op %u", it->h.op);
            return;
        }
        if (!ok) refuse(c, it, "%s", bridge_error());
        break;
    }
    case UG_PRESENT: {
        NEED(struct ug_present);
        struct obj *t = lookup(c, id, K_TEXTURE);
        struct ug_presented out = {.frame = p->frame};
        out.status = t ? present(c, t, &out) : -1;
        if (it->h.seq) reply(c, it, 0, &out, sizeof out);
        else send_rec(c, UG_PRESENTED, 0, id, &out, sizeof out, NULL, 0);
        if (p->frame == 0 || out.status) logf_("present texture %u frame %u: status %d, readback %.2f ms, post %.2f ms", id, p->frame, out.status,
                                              out.readback_us / 1e3, out.post_us / 1e3);
        break;
    }
#ifndef DDGPU_BEFORE_WS2
    case UG_DISPLAY_PRESENT: {   /* WS2 part 1, "the display" */
        NEED(struct ug_present);
        struct ug_presented out = {.frame = p->frame};
#ifndef DDGPU_BEFORE_GP48
        const bool late = (p->reserved & UG_PRESENT_AFTER) && !display_present_after(c, id, p->frame);   /* gp48 */
#else
        const bool late = false;
#endif
        /* A late one shows nothing now: its frame, once done, shows at a later presentation (gp48) */
        out.status = late ? UG_DISPLAY_NOTHING_NEW | UG_DISPLAY_FLIGHT_LATE : display_present(c, &out);
        c->display_presents++;
        c->display_outcomes[out.status & 0xff]++;
        if ((out.status & 0xff) == UG_DISPLAY_SHOWN) {
            c->display_copy_us += out.readback_us;
            c->display_post_us += out.post_us;
            if (out.readback_us > c->display_copy_worst_us) c->display_copy_worst_us = out.readback_us;
        }
        send_rec(c, UG_PRESENTED, 0, 0, &out, sizeof out, NULL, 0);
        display_burst(c);   /* gp46 */
        if (c->display_presents - c->display_summary_at >= 256) {   /* WS2 part 2's counts, now and then */
            char counts[1024];
            display_counts(c, counts, sizeof counts);
            logf_("display: %" PRIu64 " presentations: %s", c->display_presents, counts);
            c->display_summary_at = c->display_presents;
        }
        break;
    }
#endif
    }
}

/* ---- the reader ---- */

static bool read_full(int fd, void *buffer, size_t length) {
    uint8_t *p = buffer;
    while (length) {
        ssize_t n = read(fd, p, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        length -= (size_t)n;
    }
    return true;
}

/* ---- stamps (ddgpu-wire.h, "Stamps") ---- */

/* The session is over: writers waiting for the guest's window stop waiting (and give wmu back). */
static void end_session(struct conn *c) {
    pthread_mutex_lock(&c->amu);
    c->dead = true;
    pthread_cond_broadcast(&c->acv);
    pthread_mutex_unlock(&c->amu);
}

/* The records this side wrote around number, for the report of a stream the guest lost: the record before the one it could not read
 * is the one whose bytes on the wire were not what its header said. */
static void log_written_around(struct conn *c, uint64_t number) {
    pthread_mutex_lock(&c->wmu);
    const uint64_t now = now_us(), out = c->out_records, bytes = c->out_offset;
    struct seen lines[5];
    int count = 0;
    for (uint64_t n = number > 3 ? number - 3 : 0; n <= number + 1 && n < out; n++) {
        const struct seen *e = &c->out_seen[n % SEEN_RING];
        if (e->number == n && e->at_us) lines[count++] = *e;
    }
    pthread_mutex_unlock(&c->wmu);
    for (int i = 0; i < count; i++)
        logf_("  record %" PRIu64 " written here: op %#x id %u seq %u, %u bytes at byte %" PRIu64 ", stamp %#x; %.3f s ago", lines[i].number,
              lines[i].h.op, lines[i].h.id, lines[i].h.seq, lines[i].h.bytes, lines[i].offset, lines[i].h.flags,
              (now - lines[i].at_us) / 1e6);
    if (!count) logf_("  no record of those numbers is left here (%" PRIu64 " written)", out);
    logf_("  this session: %" PRIu64 " records, %" PRIu64 " bytes written", out, bytes);
}

/* A header from the guest that cannot be right (an impossible size, or the wrong stamp): what was read, the records before it, and a
 * UG_STREAM_LOST_APP to the guest, which says which records it wrote there (its stderr and unified log). */
static void lost_guest_stream(struct conn *c, const struct ug_rec *h, uint32_t expected) {
    const bool sized = h->bytes >= sizeof *h && h->bytes % 8 == 0 && h->bytes <= UG_MAX_RECORD;
    const uint8_t *b = (const uint8_t *)h;
    char text[17];
    for (int i = 0; i < 16; i++) text[i] = b[i] >= 0x20 && b[i] < 0x7f ? (char)b[i] : '.';
    text[16] = 0;
    const uint64_t number = c->in_records;
    logf_("the guest's stream broke at record %" PRIu64 " (byte %" PRIu64 " of the session): op %u flags %#x, %u bytes, seq %u, id %u "
          "(\"%s\"): %s; ending the session", number, c->in_offset, h->op, h->flags, h->bytes, h->seq, h->id, text,
          !sized ? "an impossible size" : "the wrong stamp");
    const uint64_t now = now_us();
    for (uint64_t n = number > 4 ? number - 4 : 0; n < number; n++) {
        const struct seen *e = &c->in_seen[n % SEEN_RING];
        if (e->number != n || !e->at_us) continue;
        logf_("  record %" PRIu64 " read%s: op %u id %u seq %u, %u bytes at byte %" PRIu64 ", stamp %#x; %.3f s ago", n,
              n + 1 == number ? " (taken as good; its bytes on the wire were likely more or fewer than this)" : "", e->h.op, e->h.id,
              e->h.seq, e->h.bytes, e->offset, e->h.flags, (now - e->at_us) / 1e6);
    }
    const struct ug_stream_lost l = {.record = number, .offset = c->in_offset, .got = *h,
                                     .last = number ? c->in_seen[(number - 1) % SEEN_RING].h : (struct ug_rec){0},
                                     .expected = expected};
    end_session(c);
    pthread_mutex_lock(&c->wmu);   /* the session is dead: send_rec sends nothing more, so this goes directly */
    if (!c->out_broken) {
        struct ug_rec r = {.op = UG_STREAM_LOST_APP, .flags = c->out_records ? (uint16_t)c->out_records : UG_STAMPED,
                           .bytes = (uint32_t)(sizeof r + sizeof l)};
        struct iovec iov[2] = {{&r, sizeof r}, {(void *)&l, sizeof l}};
        if (write_iov(c, iov, 2)) {
            c->out_records++;
            c->out_offset += r.bytes;
            logf_("  the guest was told (record %" PRIu64 " of this side's stream)", c->out_records - 1);
        }
    }
    pthread_mutex_unlock(&c->wmu);
}

/* The guest could not read this side's stream (UG_STREAM_LOST). It ends its connection. */
static void guest_lost_stream(struct conn *c, const struct ug_stream_lost *l) {
    char why[64];
    if (l->expected == UINT32_MAX) snprintf(why, sizeof why, "no stamps");
    else snprintf(why, sizeof why, "stamp %#x expected", l->expected);
    logf_("the guest lost this side's stream at record %" PRIu64 " (byte %" PRIu64 "): it read op %#x flags %#x, %u bytes, seq %u, id %u "
          "there (%s); before it op %#x id %u seq %u, %u bytes, which it took as good; ending the session", l->record, l->offset,
          l->got.op, l->got.flags, l->got.bytes, l->got.seq, l->got.id, why, l->last.op, l->last.id, l->last.seq, l->last.bytes);
    log_written_around(c, l->record);
    end_session(c);
}

static void *reader_main(void *context) {
    struct conn *c = context;
    for (;;) {
        struct ug_rec h;
        if (!read_full(c->fd, &h, sizeof h)) break;
        /* the stamps: the guest's first record (its HELLO) says whether it stamps */
        const uint64_t number = c->in_records;
        if (!number) c->in_stamped = h.flags == UG_STAMPED;
        const uint32_t expected = c->in_stamped ? (uint16_t)number : UINT32_MAX;
        if (h.bytes < sizeof h || h.bytes % 8 || h.bytes > UG_MAX_RECORD || (number && c->in_stamped && h.flags != expected)) {
            lost_guest_stream(c, &h, expected);
            break;
        }
        c->in_seen[number % SEEN_RING] = (struct seen){number, c->in_offset, now_us(), h};
        c->in_records++;
        c->in_offset += h.bytes;
        uint32_t length = h.bytes - (uint32_t)sizeof h;
        if (h.op == UG_STREAM_LOST) {
            struct ug_stream_lost l = {0};
            if (length >= sizeof l && read_full(c->fd, &l, sizeof l)) guest_lost_stream(c, &l);
            else end_session(c);
            break;
        }
        if (h.op == UG_ACK) {
            struct ug_ack ack = {0};
            if (length < sizeof ack || !read_full(c->fd, &ack, sizeof ack)) break;
            uint8_t rest[64];
            if (length - sizeof ack > sizeof rest || !read_full(c->fd, rest, length - sizeof ack)) break;
            pthread_mutex_lock(&c->amu);
            if (ack.consumed > c->acked && ack.consumed <= c->sent) c->acked = ack.consumed;
            pthread_cond_broadcast(&c->acv);
            pthread_mutex_unlock(&c->amu);
            continue;
        }
        struct item *it = malloc(sizeof *it + length);
        if (!it) {
            logf_("no memory for a %u-byte record: ending the session", h.bytes);
            c->dead = true;
            break;
        }
        it->next = NULL;
        it->h = h;
        it->length = length;
        if (!read_full(c->fd, it->body, length)) {
            free(it);
            break;
        }
        it->arrived_us = now_us();
        pthread_mutex_lock(&c->qmu);
        if (c->tail) c->tail->next = it;
        else c->head = it;
        c->tail = it;
        c->bytes_in += h.bytes;
        pthread_cond_broadcast(&c->qcv);
        pthread_mutex_unlock(&c->qmu);
    }
    pthread_mutex_lock(&c->qmu);
    c->eof = true;
    pthread_cond_broadcast(&c->qcv);
    pthread_mutex_unlock(&c->qmu);
    pthread_mutex_lock(&c->amu);   /* a writer waiting for room stops waiting */
    c->peer_closed = true;
    pthread_cond_broadcast(&c->acv);
    pthread_mutex_unlock(&c->amu);
    return NULL;
}

/* ---- serve: one session ---- */

JNIEXPORT jstring JNICALL Java_dev_darwindroid_app_RemoteGpu_serve(JNIEnv *env, jclass cls, jint fd, jstring cache_dir, jstring log_path) {
    (void)cls;
    const char *cache = cache_dir ? (*env)->GetStringUTFChars(env, cache_dir, NULL) : NULL;
    const char *path = log_path ? (*env)->GetStringUTFChars(env, log_path, NULL) : NULL;
    pthread_mutex_lock(&log_mu);
    if (!log_file && path) log_file = fopen(path, "a");
    pthread_mutex_unlock(&log_mu);
    struct conn *c = calloc(1, sizeof *c);
    char summary[512];
    if (!c) {
        snprintf(summary, sizeof summary, "no memory");
        goto out;
    }
    c->fd = fd;
    snprintf(c->cache_path, sizeof c->cache_path, "%s", cache ? cache : "");
    atomic_init(&c->wb_mode, UG_WB_RANGES);   /* WS1 part 9: a guest may ask for another (UG_OBJECT_WRITE_BACK) */
    pthread_mutex_init(&c->wmu, NULL);
    pthread_mutex_init(&c->amu, NULL);
    pthread_cond_init(&c->acv, NULL);
    pthread_mutex_init(&c->qmu, NULL);
    pthread_cond_init(&c->qcv, NULL);
    snprintf(c->client, sizeof c->client, "(no HELLO)");
#ifndef DDGPU_BEFORE_WS2
    c->hold_passes = HOLD_PASSES, c->hold_ms = HOLD_MS;   /* WS2 part 4; ddgpu-trace.txt may change them */
    c->flight_wait_ms = FLIGHT_WAIT_MS;   /* gp48 */
#endif
    trace_settings(c, path);   /* WS2 part 3: before the reader, so before the HELLO that may open the device */
#ifndef DDGPU_BEFORE_WS2
    if (c->hold_passes)
        snprintf(c->hold_setting, sizeof c->hold_setting, "a presentation after %u render passes or more is held until the next pass "
                 "into a framebuffer, or %u ms with nothing to run", c->hold_passes, c->hold_ms);
    else
        snprintf(c->hold_setting, sizeof c->hold_setting, "no presentation is held (hold=0)");
#endif
    uint64_t t0 = now_us();
    const int64_t asleep0 = asleep_us();
    pthread_t reader;
    if (pthread_create(&reader, NULL, reader_main, c)) {
        snprintf(summary, sizeof summary, "no reader thread: %s", strerror(errno));
        free(c);
        goto out;
    }
    for (;;) {
        pthread_mutex_lock(&c->qmu);
        bool quiet = false;   /* WS2 part 4: a presentation is held and no record came to run for hold_ms */
        while (!c->head && !c->eof && !c->retired && !quiet) {
#ifndef DDGPU_BEFORE_WS2
            if (c->held) {
                const uint64_t now = now_us(), from = c->held_us > c->last_record_us ? c->held_us : c->last_record_us,
                               until = from + (uint64_t)c->hold_ms * 1000u;
                if (now >= until) {
                    quiet = true;
                    break;
                }
                struct timespec deadline;
                deadline_after(&deadline, (uint32_t)((until - now + 999) / 1000));
                pthread_cond_timedwait(&c->qcv, &c->qmu, &deadline);
                continue;
            }
#endif
            pthread_cond_wait(&c->qcv, &c->qmu);
        }
        struct item *it = quiet ? NULL : c->head;
        if (it) {
            c->head = it->next;
            if (!c->head) c->tail = NULL;
        }
        bool done = !it && !quiet && c->eof;
        pthread_mutex_unlock(&c->qmu);
        drain_retired(c);
        if (it) {
            c->records++;
            if (!c->dead) execute(c, it);
            free(it);
            c->last_record_us = now_us();
        }
#ifndef DDGPU_BEFORE_WS2
        /* nothing to run for hold_ms, or records still coming but no framebuffer pass among them for 4 x hold_ms since the hold */
        if (c->held && (quiet || now_us() >= c->held_until_us)) display_held_end(c, HELD_SHOWN_QUIET, NULL, NULL);
#endif
        if (done) break;
    }
    /* The guest has closed its side: let its command buffers finish, then release the session's objects. */
    pthread_mutex_lock(&c->qmu);
    struct timespec deadline;
    deadline_after(&deadline, 10000);
    while (c->inflight > 0 && pthread_cond_timedwait(&c->qcv, &c->qmu, &deadline) != ETIMEDOUT) {}
    int stuck = c->inflight;
    pthread_mutex_unlock(&c->qmu);
    drain_retired(c);
#ifndef DDGPU_BEFORE_WS2
    if (c->held) display_held_end(c, HELD_LEFT, NULL, NULL);
#endif
    display_end(c);
    obj_put(c->last_commit);
    c->last_commit = NULL;
    if (!stuck) {
        for (uint32_t i = 0; i < c->table_capacity; i++) obj_put(c->table[i]);
    } else {
        logf_("%d command buffers never completed: the session's objects are kept, and its device", stuck);
    }
    shutdown(fd, SHUT_RDWR);   /* the guest's reader sees the end; the app closes the descriptor */
    pthread_join(reader, NULL);
    for (struct item *it = c->head, *next; it; it = next) {
        next = it->next;
        free(it);
    }
    /* The length counts the time the tablet was suspended (as the guest's clock does), and says how much of it that was. */
    const uint64_t asleep = asleep_since(asleep0);
    snprintf(summary, sizeof summary, "session with %s ended after %.1f s (suspended %.1f s of it): %" PRIu64 " records, %.1f MiB in, "
             "%.1f MiB out, %" PRIu64 " refusals%s", c->client, (now_us() - t0 + asleep) / 1e6, asleep / 1e6, c->records,
             c->bytes_in / 1048576.0, c->bytes_out / 1048576.0, (uint64_t)c->failures, c->dead ? " (connection lost)" : "");
    logf_("%s", summary);
    /* The session's pipelines: the second boot's against the first's says whether the cache directory served them. */
    logf_("pipelines this session: %" PRIu64 " made in %.1f s, %" PRIu64 " of them 10 ms or more, the slowest %.1f ms", c->pipelines,
          c->pipeline_us / 1e6, c->pipelines_slow, c->pipeline_worst_us / 1e3);
    /* The write-backs (WS1 part 9): what was compared against what a part 7 app compared (every buffer held), and their time. */
    const double mib = 1048576.0;
    logf_("write-backs this session: %" PRIu64 " command buffers; compared %.1f MiB of %.1f MiB held, sent %.1f MiB, missed %" PRIu64
          " bytes; %.1f s (thread CPU %.1f s, sending %.1f s)", (uint64_t)c->wb_cbs, c->wb_compared / mib, c->wb_held / mib,
          c->wb_sent / mib, (uint64_t)c->wb_missed, c->wb_us / 1e6, c->wb_cpu_us / 1e6, c->wb_send_us / 1e6);
    /* libnmb's cache, since the app started: a pipeline made in seconds once (the census's shadow shader, 3.2-3.7 s on the Mali)
     * should come from the cache in a later session and after a restart. */
    if (c->handoff_named || c->handoffs || c->handoff_refused)   /* gp46: "surface hand-off" */
        logf_("surface hand-off this session: %" PRIu64 " buffers named as all of a surface's pages; %" PRIu64 " hand-offs into this "
              "session's buffers (%.1f MiB not uploaded, %.1f ms copying), %" PRIu64 " refused", c->handoff_named, c->handoffs,
              c->handoff_bytes / 1048576.0, c->handoff_us / 1e3, c->handoff_refused);
    if (c->ycbcr_made || c->ycbcr_refused)   /* gp47: "video frames"; gp49 (task 10): what they were over */
        logf_("video frames this session: %" PRIu64 " YCbCr textures over surfaces converted by the bridge, %" PRIu64 " refused; %" PRIu64
              " over the bytes the last one over that buffer had, %" PRIu64 " the first over their buffer, %" PRIu64 " over a buffer that "
              "never got the guest's bytes", c->ycbcr_made, c->ycbcr_refused, c->ycbcr_same, c->ycbcr_first, c->ycbcr_empty);
    if (c->no_rt_passes)   /* task 15 */
        logf_("render passes into a texture made without RenderTarget usage this session: %" PRIu64, c->no_rt_passes);
    if (c->fences_made || c->fences_refused)   /* task 12: "fences" */
        logf_("fences this session: %" PRIu64 " made, %" PRIu64 " refused; %" PRIu64 " updates and %" PRIu64 " waits encoded",
              c->fences_made, c->fences_refused, c->fence_updates, c->fence_waits);
    if (c->xr_made || c->xr_refused)   /* gp42: "extended range over a buffer" */
        logf_("extended range this session: %" PRIu64 " textures over buffers as RGBA16Float stand-ins, %" PRIu64 " refused; %" PRIu64
              " conversions in (%.1f Mtexels, %.1f ms), %" PRIu64 " back (%.1f Mtexels, %.1f ms)", c->xr_made, c->xr_refused,
              (uint64_t)c->xr_uploads, c->xr_upload_texels / 1e6, c->xr_upload_us / 1e3, (uint64_t)c->xr_downloads,
              c->xr_download_texels / 1e6, c->xr_download_us / 1e3);
    if (c->device) log_shader_cache(c->device, c->cache_path, c->cache_files_at_open, c->cache_bytes_at_open);
    /* A device a session: released once its objects are (the runtime frees it when the last of its objects goes, which their
     * release just was), so the next session opens one with none of this one's runtime state. */
    if (c->probe_queue && !stuck) nmb_queue_release(c->probe_queue);
    if (c->device && c->shared_device) {
        logf_("the process's device kept for the next session (device=shared in ddgpu-trace.txt)");
    } else if (c->device && !stuck) {
        const uint64_t r0 = now_us();
        nmb_device_release(c->device);
        pthread_mutex_lock(&device_mu);
        devices_open--;
        pthread_mutex_unlock(&device_mu);
        logf_("the session's device released in %.1f ms; the next session opens its own", (now_us() - r0) / 1e3);
    }
    if (c->tr.per_burst)
        logf_("trace this session: %u command buffers traced, %u of them into a framebuffer; %u dumps scheduled (%.1f MiB), %u written",
              c->tr.traced, c->tr.traced_display, c->tr.dump_files, c->tr.dump_bytes / 1048576.0, atomic_load(&c->tr.dumps_written));
    free(c->table);
    free(c->scratch);
    free(c->tr.seen);
    free(c->tr.pending);
    if (!stuck) free(c);   /* else a late completion may still reach it */
out:
    if (cache) (*env)->ReleaseStringUTFChars(env, cache_dir, cache);
    if (path) (*env)->ReleaseStringUTFChars(env, log_path, path);
    return (*env)->NewStringUTF(env, summary);
}
