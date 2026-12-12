/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* nmb-remote: the guest half of the remote GPU (phase 1a, avf/docs/reports/gpu-app-renderer.md). It implements part of AdrenoMetal's
 * bridge C ABI (bridge/NativeMetalObjects.h) by sending each call to the DarwinDroid app over one AF_VSOCK stream (../ddgpu-wire.h); the
 * app's libddgpu.so runs it on the real bridge, libnmb.so, on the tablet's Vulkan driver.
 *
 * - nmb_device_open listens on the port (the app connects: AVF lets an app connect only) and says HELLO. One device per process.
 * - Creations name a guest-chosen id and do not wait, except where the caller needs the answer at once (libraries, functions,
 *   pipelines). A creation that fails on the app comes back as UG_OBJECT_FAILED, logged and counted (nmb_remote_counts).
 * - There is no shared memory: every byte is copied. A shared or managed buffer keeps its bytes here and a second copy of what the app
 *   has (the shadow). A commit sends the pages of the command buffer's buffers that differ from their shadows; after the work the app
 *   sends back the pages the GPU changed (UG_BUFFER_DATA, before UG_CB_DONE), so contents are current when a wait returns.
 * - A reader thread takes everything the app sends: replies go straight into the waiting caller's memory, completions mark command
 *   buffers and queue their handlers for a callback thread. The reader acknowledges what it has read every half window (UG_ACK;
 *   AVF_GPU_ACK=<bytes> acknowledges more often), so the app stays within its window, and also once the reads pause for
 *   UG_ACK_IDLE_MS with UG_ACK_EVERY or more unacknowledged, so the host gets the guest's vsock credit (fwd_cnt) within its own
 *   256 KiB however the transport handles credit updates.
 * - The three Turnip hook setters and the no-copy calls are not here and never will be: they have no meaning across a socket.
 *
 * Implemented: nmb_last_error; nmb_device_open, _open_with_worker_start, _release, _name, _vendor_name, _max_buffer_length,
 * _max_threads_per_threadgroup, nmb_device_answer_selector, nmb_device_answer; nmb_runtime_build; nmb_buffer_new, _release, _contents, _length; nmb_texture_new, _release, _describe,
 * _replace, _get_bytes; nmb_library_new, _release, _function_count, _function_name; nmb_function_new, _release, _type;
 * nmb_render_pipeline_new (linked functions since gp45, see "linked functions"; no tessellation), _release; nmb_compute_pipeline_new, _release,
 * _max_threads, _execution_width; nmb_queue_new, _release; nmb_command_buffer_new, _release, _on_completed, _commit, _wait, _status,
 * _error, _gpu_time; nmb_render_encoder_new, nmb_compute_encoder_new, nmb_blit_encoder_new, nmb_encoder_end, nmb_encoder_discard;
 * nmb_encoder_set_buffer, _set_bytes, _set_texture; nmb_render_set_pipeline, _set_viewport, nmb_render_draw;
 * nmb_compute_set_pipeline, nmb_compute_dispatch; nmb_blit_copy_buffer, nmb_blit_fill_buffer; and nmb-remote.h.
 * For a Metal frontend (phase 1b) also, without records of their own: nmb_queue_new_with_max_command_buffer_count,
 * nmb_render_pipeline_new_with_options, nmb_compute_pipeline_new_with_options, _with_descriptor; nmb_command_buffer_on_scheduled,
 * _enqueue, _wait_scheduled, _metal_error_code, _keep, _uses_buffer, _uses_texture.
 * For QuartzCore's Metal renderer (WS1): nmb_function_new_specialized, _specialized_zero_rest, _zero_constants, _required_constants,
 * nmb_function_set_specialized_name; nmb_depth_stencil_new, _release; nmb_sampler_new, _release; nmb_texture_new_view,
 * _new_view_swizzle; nmb_device_linear_bytes_per_row; nmb_encoder_set_sampler, _set_buffer_offset, _memory_barrier, _use_resource;
 * nmb_render_set_depth_stencil, _set_scissor, _set_raster, _set_stencil_reference, _set_blend_color, _set_depth_bias,
 * _set_depth_clip_mode, nmb_render_draw_indexed; nmb_blit_copy_texture, _buffer_to_texture(_options), _texture_to_buffer(_options),
 * _generate_mipmaps. For WindowServer (WS1 step 2), answered here: nmb_command_buffer_native_presentation (see "presentation");
 * nmb_buffer_set_purgeable_state, nmb_texture_set_purgeable_state, nmb_device_purge, _purge_pending, nmb_buffer_hold, _unhold,
 * nmb_texture_hold, _unhold (see "purgeable memory"); nmb_buffer_set_surface_seed_source, nmb_texture_set_surface_seed,
 * nmb_heap_new (a refusal), nmb_function_patch_type, nmb_texture_allocated_size, nmb_device_heap_texture_size_and_align (estimates;
 * see "surfaces, heaps, patches"), nmb_compute_encoder_with_dispatch (WS1 part 7). Apple's extended-range formats (BGR10_XR and the
 * like) are held as RGBA16Float in the app (see "extended range", WS1 part 8). A write-back into a no-copy buffer goes only into
 * pages the process may write (see "write-backs into the caller's pages"). The display's framebuffers can be shown by the app itself
 * instead of written back (see "the display", WS2 part 1). metal/gen-stubs.py stubs the rest of the header for
 * AVFRemoteMetal.bundle; those stubs report to nmb_remote_unimplemented (or nmb_remote_refused). */
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/log.h>
#include <sys/sysctl.h>
#endif
#include <sys/time.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#ifdef DDGPU_TCP
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#else
#include <sys/vsock.h>
#endif
#include "nmb-remote.h"
#include "ddgpu-xr.h"

_Static_assert(sizeof(struct NmbTextureDescriptor) == 15 * 8, "NmbTextureDescriptor");
_Static_assert(sizeof(struct ug_color_attachment) == sizeof(struct NmbColorAttachment), "NmbColorAttachment");

/* ---- errors, time ---- */

static __thread char last_error[512];
static void set_error(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void set_error(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    vsnprintf(last_error, sizeof last_error, format, ap);
    va_end(ap);
}
const char *nmb_last_error(void) { return last_error; }

/* A line on stderr and in the unified log (log show --predicate 'eventMessage CONTAINS "nmb-remote"'): an app's stderr goes nowhere.
 * For the rare lines about the connection itself. */
static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    fprintf(stderr, "nmb-remote: %s\n", line);
#ifdef __APPLE__
    os_log(OS_LOG_DEFAULT, "nmb-remote: %{public}s: %{public}s", getprogname(), line);
#endif
}

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void deadline_after(struct timespec *ts, uint32_t ms) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t ns = (uint64_t)tv.tv_usec * 1000u + (uint64_t)(ms % 1000u) * 1000000u;
    ts->tv_sec = tv.tv_sec + ms / 1000u + (time_t)(ns / 1000000000u);
    ts->tv_nsec = (long)(ns % 1000000000u);
}

/* ---- objects ---- */

enum kind {
    K_BUFFER = 1, K_TEXTURE, K_LIBRARY, K_FUNCTION, K_RENDER_PIPELINE, K_COMPUTE_PIPELINE, K_QUEUE, K_COMMAND_BUFFER, K_ENCODER,
    K_DEPTH_STENCIL, K_SAMPLER, K_FENCE
};
struct obj {
    uint32_t id;
    uint8_t kind;
    int refs;           /* under g.mu; only command buffers take more than one */
};
struct NmbDevice { int open; };
struct NmbBuffer {
    struct obj o;
    uint64_t length, options;
    uint8_t *contents, *shadow;     /* NULL for private and memoryless buffers */
    /* A no-copy buffer: contents are the caller's pages. holds (under g.mu) counts the caller's reference, each committed command
     * buffer that names the buffer until its write-backs are in, and (any buffer) each texture over its bytes; at 0 the release runs
     * once (on the callback thread or the releasing one) and the buffer is freed. */
    bool wrapped;
    uint8_t purgeable;              /* the state setPurgeableState: last set (0: never, which is NonVolatile); see "purgeable memory" */
    int holds;
    void (*release)(void *context, void *pointer, uint64_t length);
    void *context;
    /* An IOSurface import (the frontend names the surface's seed reader: nmb_buffer_set_surface_seed_source), and for nmb_remote_health
     * the write-backs into it; group: its name's entry in g.groups (nmb_remote_surface_groups), -1 before it is named; keep: the app
     * keeps what the GPU writes into it (UG_OBJECT_KEEP); display: it is one of the display's framebuffers, which the app shows
     * itself (UG_OBJECT_DISPLAY, kept too; see "the display"). */
    bool surface, keep, display;
    int group;
    uint64_t surface_write_backs;
    /* The surface hand-off (see "surface hand-off"): the surface's context and seed reader as the frontend named them (the surface is
     * retained until the buffer's release), its id, whether the import is of all of its pages (whole) and was named to the app
     * (named). Under g.mu: a write-back came into it and its stamp is to be seen to (written: it is on g.stamps, held); some of a
     * write-back could not go into the caller's pages, so the app's bytes are not the surface's until the next commit sends them
     * (bad); stamped by this process (to be taken off at the release). Consuming: the app refused a hand-off (resend: the next
     * commit sends all of its bytes), and the stamp it was made from, which is not used again (refused_*). */
    const void *surface_context;
    NmbSurfaceSeedFn surface_seed;
    uint32_t surface_id;
    bool handoff_whole, handoff_named, handoff_written, handoff_bad, handoff_stamped, handoff_resend, handoff_refused;
    uint32_t handoff_generation;    /* producing: the stamps left (the next one's generation) */
    struct nmb_remote_stamp handed, refused;   /* consuming: the stamp of the last hand-off, and of the last one refused */
    /* The last texture made over its bytes (for the line that says a write-back was skipped): format, size, rows, kind. */
    uint32_t texture_format, texture_kind, texture_width, texture_height;
    uint64_t texture_row;
    uint64_t ycbcr_made;            /* under g.mu: the YCbCr textures made over it (gp49, "video frames") */
    /* gp56 (see "an app's drawables at a commit"): a CAMetalLayer drawable (its surface's name), and under g.mu the seed its surface had
     * before its last compare, when that compare left the guest's copy equal to its pages (seeded) */
    bool drawable, seeded;
    uint32_t seed_compared;
};
/* backing: a texture over a buffer's bytes (nmb_texture_new_linear, _on_buffer) and its views hold that buffer (a hold, as below) */
/* xr: the app holds it as RGBA16Float, desc.format being one of Apple's extended-range formats (see "extended range"); xr_over: a
 * texture over a buffer's bytes in one of them (and its views in one of them), which the app holds as an RGBA16Float stand-in that it
 * converts from and to the buffer's bytes (gp42), so its CPU copies move Metal's bytes as any texture over a buffer's do */
/* ycbcr (gp47, "video frames"): a texture in a YCbCr format over a two-plane surface's bytes, which the app converts to RGBA; the
 * surface's seed reader the frontend gave and the seed when the guest last sent the buffer's pages for it (seed_sent: once sent) */
struct NmbTexture {
    struct obj o;
    struct NmbTextureDescriptor desc;
    NmbBuffer *backing;
    uint8_t purgeable;
    bool xr, xr_over, ycbcr, seed_sent;
    NmbSurfaceSeedFn seed_fn;
    const void *seed_context;
    uint32_t sent_seed;
};
_Static_assert(sizeof(struct NmbTextureDescriptor) == sizeof(((struct ug_texture_on_buffer *)0)->desc), "the wire's texture descriptor");
struct NmbLibrary { struct obj o; uint32_t count; char **names; };
struct NmbFunction { struct obj o; uint64_t type; };
struct NmbRenderPipeline { struct obj o; };
struct NmbComputePipeline { struct obj o; uint64_t max_threads, execution_width; };
struct NmbQueue { struct obj o; };
struct NmbDepthStencil { struct obj o; };
struct NmbSampler { struct obj o; };
struct NmbFence { struct obj o; };
struct handler { void (*fn)(void *); void *context; };
struct NmbCommandBuffer {
    struct obj o;
    uint32_t queue;
    bool committed, done;
    bool sending;                   /* the commit record is on its way: completion handlers wait for the scheduled ones */
    bool scheduled_queued, done_deferred;
    uint64_t status;
    double gpu_start, gpu_end;
    uint64_t app_us;
    char error[256];
    struct handler *handlers, *scheduled;
    size_t handler_count, scheduled_count;
    uint32_t *buffers;              /* ids of the buffers the commands name, for the commit's upload */
    size_t buffer_count, buffer_capacity;
    bool holds_taken;               /* the commit took a hold on each no-copy buffer above; the finish gives them back */
    uint64_t commit_us;             /* when the commit went (mono_us), for nmb_remote_health */
    bool native;                    /* it writes an IOSurface (nmb_command_buffer_native_presentation): see "presentation" */
    /* gp48, "frames in flight" (under g.mu): its commands may write a display framebuffer, or another surface (an IOSurface import or
     * another no-copy buffer: the caller's pages); its presentation went before it was done (g.flight_pending counts it until then) */
    bool writes_display, writes_other, in_flight;
};
/* op: the record that made it (UG_RENDER_ENCODER_NEW, UG_COMPUTE_ENCODER_NEW, UG_BLIT_ENCODER_NEW), for what its binds may write */
struct NmbEncoder { struct obj o; NmbCommandBuffer *cb; uint16_t op; };

struct pending {
    struct pending *next;
    uint32_t seq;
    bool done, busy;
    int32_t status;
    void *dst;                      /* the caller's memory for the data, or NULL: owned is malloc'd */
    size_t capacity, length;
    void *owned;
    uint64_t app_us;
    char error[512];
};

struct callback { struct callback *next; void (*fn)(void *); void *context; };

/* The records last written, for the report of a stream the app lost (see "stamps"). */
enum { SENT_RING = 64 };
struct sent { uint64_t number, offset, at_us; uint32_t id, seq, bytes; uint16_t op, flags, writes, cuts, waits; };

static struct {
    pthread_mutex_t mu;             /* table, pending, command buffer state, callbacks */
    pthread_cond_t cv;              /* replies and completions */
    pthread_cond_t callback_cv;
    pthread_mutex_t wmu;            /* one record at a time on the socket; out_*, sent, room, the send buffer */
    struct nmb_remote_config cfg;
    bool configured;
    int fd;
    uint32_t port;                  /* the port the connection came on (a pool's: the first free one), 0 before */
#ifdef DDGPU_TCP
    int listener;                   /* see accept_app */
#endif
    bool open, dead, stopping;
    uint32_t window, chunk;
    uint64_t consumed, acked;       /* the reader's */
    uint32_t ack_every;             /* the reader's: half the window, or AVF_GPU_ACK */
    bool idle_armed;                /* the reader's: the socket's receive timeout is UG_ACK_IDLE_MS (else none) */
    struct ug_hello_reply hello;
    uint64_t handoff_token;         /* the app's (UG_HANDOFF_QUERY), 0: no hand-off (counts.handoff says why) */
    uint64_t features;              /* the app's (UG_FEATURES, gp47): UG_FEATURE_*; 0 from an app before gp47 */
    NmbBuffer *stamps[64];          /* under mu: the surfaces a write-back came into since the last UG_CB_DONE (held) */
    uint32_t stamp_count;
    struct pending *pending;
    struct obj **table;
    uint32_t table_capacity;
    struct callback *callbacks, *callbacks_tail;
    pthread_t reader, callback_thread;
    void (*worker_start)(void);
    _Atomic uint32_t next_id, next_seq;
    struct nmb_remote_counts counts;
    /* The stream both ways (see "stamps"). Under wmu: the records written and their bytes, the last SENT_RING of them, and what the
     * socket's next write surely takes as one transport send (see write_all) with its low-water mark. The reader's: the records and
     * bytes read, whether the app stamps its records, the last header read. */
    uint64_t out_records, out_offset;
    struct sent sent[SENT_RING];
    size_t room, lowat;
    /* The send buffer (task 16, see "the send buffer"), under wmu: the records not written yet (out_len bytes of out_buf), when the
     * first of them came, the records written whole (the rest are in the buffer), and the error of a write that failed (the
     * connection is gone: every later record fails). The flusher thread writes what has waited coalesce_us. */
    uint8_t *out_buf;
    size_t out_len;
    uint64_t out_first_us, out_flushed;
    int out_error;
    uint32_t coalesce, coalesce_us; /* flush at this many bytes (0: a write per record, as before task 16); the flusher's delay */
    pthread_cond_t flush_cv;        /* with wmu: the flusher's wait */
    pthread_t flusher;
    bool flusher_stop, flusher_idle;
    uint64_t in_records, in_offset;
    bool in_stamped;
    struct ug_rec in_last;
    /* nmb_remote_health: the reader's time of the last record, command buffers finished (under mu), no-copy buffers alive */
    _Atomic uint64_t last_received_us;
    uint64_t cb_completed, cb_failed;
    _Atomic uint64_t no_copy_buffers, no_copy_bytes;
    /* Under mu: write-backs the reader could not put into the caller's pages (see "write-backs into the caller's pages"), and the
     * waits of nmb_command_buffer_wait_scheduled for a presentation's write-back (see "presentation"). */
    uint64_t skips, skipped_bytes, skip_lines;
    uint64_t presents, present_us, present_worst_us, present_timeouts;
    /* Under mu: the display shown by the app (see "the display"; nmb_remote_display), and the presentations' frame numbers. */
    struct nmb_remote_display display;
    uint32_t display_frame;
    uint32_t flight_pending;        /* under mu: presentations sent before their command buffer was done, not done yet (gp48) */
    /* Under mu (gp52, see "the display's framebuffers at a commit"): the commits compare the display's framebuffers as any buffer
     * (true; false, the default, skips them), and the lines said about a slow compare */
    bool display_compare;
    bool drawable_compare;          /* gp56: compare the drawables at every commit (nmb_remote_set_drawable_compare) */
    uint32_t slow_compare_lines;
    /* Under mu: the surface imports by name (see "surfaces, heaps, patches"); last_written in mono_us. */
    struct group { struct nmb_remote_surface_group s; uint64_t last_written; } groups[NMB_REMOTE_SURFACE_GROUPS];
    uint32_t group_count;
    struct NmbDevice device;
} g = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
    .callback_cv = PTHREAD_COND_INITIALIZER,
    .wmu = PTHREAD_MUTEX_INITIALIZER,
    .flush_cv = PTHREAD_COND_INITIALIZER,
    .fd = -1,
#ifdef DDGPU_TCP
    .listener = -1,
#endif
    .next_id = 1,
    .next_seq = 1,
};

static uint32_t new_id(void) { return atomic_fetch_add(&g.next_id, 1); }

static void table_put(struct obj *o) {
    pthread_mutex_lock(&g.mu);
    if (o->id >= g.table_capacity) {
        uint32_t capacity = g.table_capacity ? g.table_capacity : 256;
        while (capacity <= o->id) capacity *= 2;
        struct obj **table = realloc(g.table, capacity * sizeof *table);
        if (table) {
            memset(table + g.table_capacity, 0, (capacity - g.table_capacity) * sizeof *table);
            g.table = table;
            g.table_capacity = capacity;
        }
    }
    if (o->id < g.table_capacity) g.table[o->id] = o;
    pthread_mutex_unlock(&g.mu);
}
static struct obj *table_get_locked(uint32_t id, uint8_t kind) {
    struct obj *o = id < g.table_capacity ? g.table[id] : NULL;
    return o && o->kind == kind ? o : NULL;
}
static void table_drop_locked(uint32_t id) {
    if (id < g.table_capacity) g.table[id] = NULL;
}

/* ---- the socket ---- */

/* At most one transport send per write. The kext (AVFVsock) refuses a send it cannot queue (ENOBUFS: its 32 transmit slots and 128
 * backlog entries all taken, a burst of small records faster than the host takes them); a refused send is not queued at all. But
 * XNU cuts a write into sends itself, and it reports the whole write as failed when a later send of it is refused although the earlier
 * ones went (dofilewrite clears only ERESTART, EINTR and EWOULDBLOCK): trying that write again sends its first part twice, and the app
 * reads the rest of the stream out of step (gp43: Weather, "bad record from the guest (op 18229, 1852139876 bytes)", "dren" of some
 * text read as a size, after 1070 records). So every write here must be one send:
 * - sosend makes a send of at most sosendmaxchain (64 KiB): a write is at most WRITE_PIECE.
 * - And at most the socket's room: sosend sends what so_snd has room for and waits for the rest, and XNU's vsock domain keeps so_snd's
 *   high-water mark at the peer's credit (vsock_update_send_buffer_space, min(send space, buf_alloc - (tx_cnt - fwd_cnt))). The host
 *   (Linux virtio-vsock) reports its fwd_cnt only after its reader has taken 192 of its 256 KiB, so the credit runs short on every
 *   burst, and a 64 KiB write went as two sends (gp7's fix of 64 KiB pieces assumed one). vsock holds no data in so_snd, so
 *   getsockopt(SO_SNDBUF) reads that room back; it only grows until this side writes (one writer: wmu), so room counts down from the
 *   last reading and the socket is asked again only when a piece is bigger than what is left.
 * - With less room than the low-water mark (2048), a write waits until there is at least that much or as much as it has: a write of at
 *   most so_snd.sb_lowat is one send whatever the room then (sosendcheck), so that is the size of a write when the room is short.
 * A refused write is tried again after 50 us, doubling up to 5 ms, for at most 10 s. */
#define WRITE_PIECE (64u << 10)
#ifdef DDGPU_TCP
/* The loopback test build's transport faults: AVF_GPU_FAKE_ENOBUFS=N refuses every Nth write whole. AVF_GPU_FAKE_CREDIT=N plays XNU's
 * vsock with a peer of N bytes of credit: the room is what is left of N; a write bigger than the room sends the room's bytes and is
 * refused (ENOBUFS) as if the send after the wait for credit was, and the credit comes back (N) when a write waits; a write of at most
 * the low-water mark waits for credit instead. AVF_GPU_FAKE_CREDIT_UNCAPPED=1 writes 64 KiB pieces whatever the room, as before gp44,
 * to see the test catch it. */
static unsigned fake_enobufs, fake_enobufs_count;
static size_t fake_credit, fake_credit_left;
static bool fake_uncapped;
#endif

/* What the next write surely takes as one send (wmu held). */
static size_t transport_room(void) {
#ifdef DDGPU_TCP
    if (fake_credit) return fake_credit_left;
    return SIZE_MAX;   /* TCP queues a write whole or reports what went */
#else
    int space = 0;
    socklen_t length = sizeof space;
    if (getsockopt(g.fd, SOL_SOCKET, SO_SNDBUF, &space, &length) || space < 0) return 0;   /* unknown: low-water-mark writes */
    return (size_t)space;
#endif
}

static void transport_setup(void) {   /* a new connection (wmu not needed: no writer yet) */
    int lowat = 0;
    socklen_t length = sizeof lowat;
    g.lowat = !getsockopt(g.fd, SOL_SOCKET, SO_SNDLOWAT, &lowat, &length) && lowat > 0 ? (size_t)lowat : 512;
    if (g.lowat > WRITE_PIECE) g.lowat = WRITE_PIECE;
    g.room = 0;
#ifdef DDGPU_TCP
    fake_credit_left = fake_credit;
#endif
}

#ifdef DDGPU_TCP
static ssize_t fake_writev(struct iovec *piece, int pieces, size_t total) {
    if (fake_enobufs && ++fake_enobufs_count % fake_enobufs == 0) {
        errno = ENOBUFS;
        return -1;
    }
    if (!fake_credit) return writev(g.fd, piece, pieces);
    if (total > fake_credit_left && fake_credit_left < g.lowat) fake_credit_left = fake_credit;   /* sosend waits for credit */
    if (total <= fake_credit_left) {
        const ssize_t n = writev(g.fd, piece, pieces);
        if (n > 0) fake_credit_left -= (size_t)n;
        return n;
    }
    /* sosend sends the room's bytes, waits for credit, and the kext refuses the next send: the first part went, the write failed */
    size_t want = fake_credit_left;
    struct iovec part[8];
    int parts = 0;
    for (int i = 0; i < pieces && want; i++) {
        const size_t take = piece[i].iov_len < want ? piece[i].iov_len : want;
        part[parts++] = (struct iovec){piece[i].iov_base, take};
        want -= take;
    }
    const ssize_t n = writev(g.fd, part, parts);
    if (n < 0) return n;
    fake_credit_left = fake_credit;
    errno = ENOBUFS;
    return -1;
}
#endif

/* note (may be NULL) gets the writes the record took, those cut to the room and the refusals waited out. */
static int write_all(struct iovec *iov, int count, struct sent *note) {
    uint32_t wait_us = 0;
    uint64_t waited_us = 0;
    while (count > 0) {
        size_t left = 0;
        for (int i = 0; i < count && left < WRITE_PIECE; i++) left += iov[i].iov_len;
        size_t limit = left < WRITE_PIECE ? left : WRITE_PIECE;
        bool capped = true;
#ifdef DDGPU_TCP
        capped = !fake_uncapped;
#endif
        if (capped && limit > g.room) {
            g.room = transport_room();
            if (limit > g.room) {
                limit = g.room > g.lowat ? g.room : g.lowat < limit ? g.lowat : limit;
                g.counts.room_cuts++;
                if (note) note->cuts++;
            }
        }
        struct iovec piece[8];
        int pieces = 0;
        size_t total = 0;
        for (int i = 0; i < count && pieces < 8 && total < limit; i++) {
            const size_t take = iov[i].iov_len < limit - total ? iov[i].iov_len : limit - total;
            piece[pieces++] = (struct iovec){iov[i].iov_base, take};
            total += take;
        }
        ssize_t n;
#ifdef DDGPU_TCP
        n = fake_writev(piece, pieces, total);
#else
        n = writev(g.fd, piece, pieces);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            if ((errno == ENOBUFS || errno == EAGAIN) && waited_us < 10000000u) {   // nothing of this piece went: try it again
                wait_us = !wait_us ? 50 : wait_us * 2 > 5000 ? 5000 : wait_us * 2;
                usleep(wait_us);
                waited_us += wait_us;
                g.counts.send_waits++;
                if (note) note->waits++;
                continue;
            }
            return -1;
        }
        wait_us = 0;
        g.counts.send_writes++;   // task 16: the writes themselves (a write per record before; the activity line)
        if (note) note->writes++;
        g.room = g.room > (size_t)n ? g.room - (size_t)n : 0;
        while (count > 0 && (size_t)n >= iov->iov_len) {
            n -= (ssize_t)iov->iov_len;
            iov++;
            count--;
        }
        if (count > 0) {
            iov->iov_base = (char *)iov->iov_base + n;
            iov->iov_len -= (size_t)n;
        }
    }
    return 0;
}

/* AVF_GPU_TRACE=1: a line on stderr for each record that says what a renderer drew and with what (a census on the tablet shows CA's
 * passes this way): textures with size, format, usage and storage, views, functions by name, pipelines by their functions and first
 * attachment, render passes by their attachments (texture, load and store action), texture binds, draws, copies, commits. State
 * that is set often and says little (buffers, samplers, scissors, offsets) is left out. */
static bool trace_on;
static pthread_mutex_t trace_mu = PTHREAD_MUTEX_INITIALIZER;
static char **trace_names;          /* function id -> its name */
static uint32_t trace_name_capacity;
static void trace_name(uint32_t id, const char *name, size_t room) {
    pthread_mutex_lock(&trace_mu);
    if (id >= trace_name_capacity) {
        uint32_t capacity = trace_name_capacity ? trace_name_capacity : 256;
        while (capacity <= id) capacity *= 2;
        char **names = realloc(trace_names, capacity * sizeof *names);
        if (names) {
            memset(names + trace_name_capacity, 0, (capacity - trace_name_capacity) * sizeof *names);
            trace_names = names;
            trace_name_capacity = capacity;
        }
    }
    if (id < trace_name_capacity) {
        free(trace_names[id]);
        trace_names[id] = strndup(name, strnlen(name, room));
    }
    pthread_mutex_unlock(&trace_mu);
}
static const char *trace_function(uint32_t id) {   /* the names are never freed while tracing: the pointer stays good */
    pthread_mutex_lock(&trace_mu);
    const char *name = id && id < trace_name_capacity && trace_names[id] ? trace_names[id] : NULL;
    pthread_mutex_unlock(&trace_mu);
    return name ? name : id ? "?" : "-";
}
static void trace_attachment(char *out, size_t size, const char *what, const struct ug_pass_attachment *a) {
    static const char *const load[] = {"dontcare", "load", "clear"};
    static const char *const store[] = {"dontcare", "store", "resolve", "store+resolve", "unknown"};
    snprintf(out, size, " %s tex %u load %s store %s", what, a->texture, a->load < 3 ? load[a->load] : "?", a->store < 5 ? store[a->store] : "?");
}
static void trace_record(uint16_t op, uint32_t id, const void *a, size_t na, const void *b, size_t nb) {
    char line[512];
    line[0] = 0;
    switch (op) {
    case UG_TEXTURE_NEW:
        if (na >= sizeof(struct NmbTextureDescriptor)) {
            const struct NmbTextureDescriptor *d = a;
            snprintf(line, sizeof line, "tex %u: %" PRIu64 "x%" PRIu64 " format %" PRIu64 " type %" PRIu64 " levels %" PRIu64 " samples %" PRIu64
                     " usage 0x%" PRIx64 " storage %" PRIu64, id, d->width, d->height, d->format, d->type, d->levels, d->samples, d->usage,
                     (d->options >> 4) & 0xf);
        }
        break;
    case UG_TEXTURE_VIEW_NEW:
        if (na >= sizeof(struct ug_texture_view)) {
            const struct ug_texture_view *v = a;
            snprintf(line, sizeof line, "tex %u: view of tex %u, format %" PRIu64 " type %" PRIu64 " levels %" PRIu64 "+%" PRIu64 " slices %" PRIu64
                     "+%" PRIu64 "%s", id, v->parent, v->format, v->kind, v->levels[0], v->levels[1], v->slices[0], v->slices[1],
                     v->flags & 2 ? " swizzled" : "");
        }
        break;
    case UG_TEXTURE_BUFFER_NEW:
        if (na >= sizeof(struct ug_texture_on_buffer)) {
            const struct ug_texture_on_buffer *w = a;
            const struct NmbTextureDescriptor *d = (const void *)w->desc;
            static const char *const kinds[] = {"on buffer", "on surface buffer", "linear"};
            snprintf(line, sizeof line, "tex %u: %s over buf %u at %" PRIu64 ", rows %" PRIu64 " images %" PRIu64 ": %" PRIu64 "x%" PRIu64
                     "x%" PRIu64 " format %" PRIu64 " type %" PRIu64 " usage 0x%" PRIx64, id, w->kind < 3 ? kinds[w->kind] : "?", w->buffer,
                     w->offset, w->bytes_per_row, w->bytes_per_image, d->width, d->height, d->depth, d->format, d->type, d->usage);
        }
        break;
    case UG_TEXTURE_REPLACE:
        if (na >= sizeof(struct ug_texture_region)) {
            const struct ug_texture_region *r = a;
            snprintf(line, sizeof line, "tex %u: replace %" PRIu64 "x%" PRIu64 " at %" PRIu64 ",%" PRIu64, id, r->region[3], r->region[4], r->region[0],
                     r->region[1]);
        }
        break;
    case UG_BUFFER_NEW:
        if (na >= sizeof(struct ug_buffer_new)) {
            const struct ug_buffer_new *n = a;
            snprintf(line, sizeof line, "buf %u: %" PRIu64 " bytes, storage %" PRIu64, id, n->length, (n->options >> 4) & 0xf);
        }
        break;
    case UG_FUNCTION_NEW:
    case UG_FUNCTION_SPECIALIZED:
        if (b && nb) {
            trace_name(id, b, nb);
            snprintf(line, sizeof line, "fn %u: %s%s", id, trace_function(id), op == UG_FUNCTION_SPECIALIZED ? " (specialized)" : "");
        }
        break;
    case UG_RENDER_PIPELINE_NEW:
    case UG_RENDER_PIPELINE_LINKED:
        if (na >= sizeof(struct ug_render_pipeline)) {
            const struct ug_render_pipeline *r = a;
            snprintf(line, sizeof line, "pipe %u: %s / %s, color0 format %" PRIu64 " blend %" PRIu64 " %" PRIu64 "/%" PRIu64 ", samples %" PRIu64 "%s",
                     id, trace_function(r->vertex), trace_function(r->fragment), r->colors[0].format, r->colors[0].blending,
                     r->colors[0].source_rgb, r->colors[0].destination_rgb, r->samples, op == UG_RENDER_PIPELINE_LINKED ? ", linked functions" : "");
        }
        break;
    case UG_CB_COMMIT: snprintf(line, sizeof line, "cb %u: commit", id); break;
    case UG_RENDER_ENCODER_NEW:
        if (na >= sizeof(struct ug_render_pass)) {
            const struct ug_render_pass *r = a;
            int at = snprintf(line, sizeof line, "enc %u (cb %u): render %" PRIu64 "x%" PRIu64 ",", id, r->command_buffer, r->width, r->height);
            for (int i = 0; i < 8 && at < (int)sizeof line - 80; i++) {
                if (!r->colors[i].texture) continue;
                char what[16];
                snprintf(what, sizeof what, "color%d", i);
                trace_attachment(line + at, sizeof line - (size_t)at, what, &r->colors[i]);
                at += (int)strlen(line + at);
            }
            if (r->depth.texture && at < (int)sizeof line - 80) trace_attachment(line + at, sizeof line - (size_t)at, "depth", &r->depth);
        }
        break;
    case UG_BLIT_ENCODER_NEW:
    case UG_COMPUTE_ENCODER_NEW:
        if (na >= sizeof(struct ug_encoder_new))
            snprintf(line, sizeof line, "enc %u (cb %u): %s", id, ((const struct ug_encoder_new *)a)->command_buffer,
                     op == UG_BLIT_ENCODER_NEW ? "blit" : "compute");
        break;
    case UG_ENC_END: snprintf(line, sizeof line, "enc %u: end", id); break;
    case UG_ENC_SET_TEXTURE:
        if (na >= sizeof(struct ug_set_texture)) {
            const struct ug_set_texture *t = a;
            snprintf(line, sizeof line, "enc %u: %s texture %u = tex %u", id, t->stage == 0 ? "kernel" : t->stage == 1 ? "vertex" : "fragment",
                     t->index, t->texture);
        }
        break;
    case UG_RENDER_SET_PIPELINE:
        if (na >= sizeof(struct ug_object)) snprintf(line, sizeof line, "enc %u: pipe %u", id, ((const struct ug_object *)a)->object);
        break;
    case UG_RENDER_DRAW:
        if (na >= sizeof(struct ug_draw)) snprintf(line, sizeof line, "enc %u: draw %u", id, ((const struct ug_draw *)a)->count);
        break;
    case UG_BLIT_COPY_BUFFER:
        if (na >= sizeof(struct ug_copy_buffer)) {
            const struct ug_copy_buffer *c = a;
            snprintf(line, sizeof line, "enc %u: copy buf %u -> buf %u, %" PRIu64 " bytes", id, c->source, c->destination, c->size);
        }
        break;
    case UG_COMPUTE_DISPATCH: snprintf(line, sizeof line, "enc %u: dispatch", id); break;
    case UG_ENC_CALL:
        if (na >= sizeof(struct ug_enc_call)) {
            const struct ug_enc_call *c = a;
            const uint64_t *v = c->args;
            switch (c->call) {
            case UG_CALL_DRAW_INDEXED: snprintf(line, sizeof line, "enc %u: draw indexed %" PRIu64, id, v[1]); break;
            case UG_CALL_COPY_TEXTURE:
                snprintf(line, sizeof line, "enc %u: copy tex %u (%" PRIu64 ",%" PRIu64 " %" PRIu64 "x%" PRIu64 ") -> tex %u (%" PRIu64 ",%" PRIu64 ")", id,
                         c->objects[0], v[2], v[3], v[5], v[6], c->objects[1], v[10], v[11]);
                break;
            case UG_CALL_BUFFER_TO_TEXTURE:
                snprintf(line, sizeof line, "enc %u: copy buf %u -> tex %u (%" PRIu64 "x%" PRIu64 ")", id, c->objects[0], c->objects[1], v[3], v[4]);
                break;
            case UG_CALL_TEXTURE_TO_BUFFER:
                snprintf(line, sizeof line, "enc %u: copy tex %u (%" PRIu64 "x%" PRIu64 ") -> buf %u", id, c->objects[0], v[5], v[6], c->objects[1]);
                break;
            case UG_CALL_GENERATE_MIPMAPS: snprintf(line, sizeof line, "enc %u: mipmaps of tex %u", id, c->objects[0]); break;
            case UG_CALL_MEMORY_BARRIER: snprintf(line, sizeof line, "enc %u: barrier", id); break;
            case UG_CALL_SET_DEPTH_STENCIL: snprintf(line, sizeof line, "enc %u: depth-stencil %u", id, c->objects[0]); break;
            default: break;
            }
        }
        break;
    default: break;
    }
    if (line[0]) fprintf(stderr, "nmb-remote: trace: %s\n", line);
}

/* ---- the send buffer (task 16) ----
 * Each record used to be a write of its own: gp50's WindowServer wrote 1062 records for an idle desktop frame in 30.8 ms, a writev
 * into the guest's vsock (AVFVsock, a virtqueue kick each) of ~29 us apiece, most of a 33 ms frame. Now a record of at most
 * COALESCE_COPY bytes is copied into the send buffer under wmu, in stream order, stamped and noted in the ring as before (its record
 * number, offset and bytes are what they were: the stream's bytes do not change, only how many writes carry them), and the buffer is
 * written whole (by write_all, so the room, low-water and ENOBUFS handling are unchanged, and one write is still one send):
 * - once it holds coalesce bytes (AVF_GPU_COALESCE, default COALESCE_DEFAULT; at most COALESCE_MOST, so a flush is one 64 KiB piece);
 * - before a record that does not fit, and with a bigger record (texture and buffer bytes), whose iovecs follow the buffer's in the
 *   same write_all (no copy of the big bytes);
 * - at once with a record whose answer or effect is awaited (send_record_now): every call() (its reply wait), a commit, a
 *   presentation (UG_DISPLAY_PRESENT), an acknowledgement (the app's credit), the report of a lost stream;
 * - before every wait for the app that is not one of those (send_flush): nmb_command_buffer_wait and _wait_scheduled (and so the
 *   frames-in-flight wait), and before the connection closes;
 * - and by the flusher thread, coalesce_us (AVF_GPU_COALESCE_US, default COALESCE_US) after the first byte the buffer took, so no
 *   record sits unsent while the process does something else (a release followed by no GPU work, a creation before a long pause).
 *   The flusher sleeps on flush_cv with no timeout while the buffer is empty; a writer wakes it only when the buffer was empty and the
 *   flusher idle (one signal per batch), and it takes wmu like any writer, so it writes nothing out of order. The bound is also what
 *   lets the app work on a long frame's records while the guest still encodes them (a timer flush every coalesce_us at most).
 * A failed write of the buffer fails the connection as a failed record write did: the error is kept (out_error) and every later
 * record fails; the reader sees the end. AVF_GPU_COALESCE=0 (or off) writes each record at once, as before. */
#define COALESCE_DEFAULT (32u << 10)
#define COALESCE_MOST (WRITE_PIECE - COALESCE_COPY)
#define COALESCE_COPY (8u << 10)    /* the biggest record copied; the buffer is WRITE_PIECE bytes, so one always fits after a flush */
#define COALESCE_US 2000u

static void deadline_after_us(struct timespec *ts, uint64_t us) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    const uint64_t ns = (uint64_t)tv.tv_usec * 1000u + (us % 1000000u) * 1000u;
    ts->tv_sec = tv.tv_sec + (time_t)(us / 1000000u) + (time_t)(ns / 1000000000u);
    ts->tv_nsec = (long)(ns % 1000000000u);
}

/* The buffer and then extra (may be none) in one write_all (wmu held); the writes go to note, else to the last buffered record's
 * entry in the ring. Returns nonzero when the connection failed. */
static int flush_locked(struct iovec *extra, int extra_count, struct sent *note) {
    if (g.out_error) {
        errno = g.out_error;
        return -1;
    }
    if (!g.out_len && !extra_count) return 0;
    struct iovec iov[8];
    int count = 0;
    if (g.out_len) iov[count++] = (struct iovec){g.out_buf, g.out_len};
    for (int i = 0; i < extra_count; i++) iov[count++] = extra[i];
    if (!note && g.out_records) note = &g.sent[(g.out_records - 1) % SENT_RING];
    const int failed = g.fd < 0 || write_all(iov, count, note);
    if (g.out_len) g.counts.send_flushes++;
    g.out_len = 0;
    if (failed) {
        g.out_error = errno ? errno : EPIPE;
        return -1;
    }
    g.out_flushed = g.out_records;
    return 0;
}

static void send_flush(void) {
    pthread_mutex_lock(&g.wmu);
    if (g.out_len) {
        const uint64_t t0 = mono_us();
        flush_locked(NULL, 0, NULL);
        g.counts.write_us += mono_us() - t0;
    }
    pthread_mutex_unlock(&g.wmu);
}

static void *flusher_main(void *unused) {
    (void)unused;
#ifdef __APPLE__
    pthread_setname_np("nmb-remote flusher");
#endif
    pthread_mutex_lock(&g.wmu);
    while (!g.flusher_stop) {
        if (!g.out_len) {
            g.flusher_idle = true;
            pthread_cond_wait(&g.flush_cv, &g.wmu);
            g.flusher_idle = false;
            continue;
        }
        const uint64_t due = g.out_first_us + g.coalesce_us, now = mono_us();
        if (now < due) {
            struct timespec deadline;
            deadline_after_us(&deadline, due - now);
            pthread_cond_timedwait(&g.flush_cv, &g.wmu, &deadline);
            continue;   // flushed and refilled meanwhile: the new first byte's time
        }
        g.counts.timer_flushes++;
        flush_locked(NULL, 0, NULL);
        g.counts.write_us += mono_us() - now;
    }
    pthread_mutex_unlock(&g.wmu);
    return NULL;
}

static bool send_record_ex(uint16_t op, uint32_t seq, uint32_t id, const void *a, size_t na, const void *b, size_t nb, bool now) {
    static const uint8_t zeros[8];
    if (trace_on) trace_record(op, id, a, na, b, nb);
    uint64_t total = sizeof(struct ug_rec) + na + nb;
    if (total > UG_MAX_RECORD) {
        set_error("nmb-remote: record of %" PRIu64 " bytes is over the limit", total);
        return false;
    }
    struct ug_rec h = {.op = op, .bytes = ug_padded(total), .seq = seq, .id = id};
    struct iovec iov[4];
    int count = 0;
    iov[count++] = (struct iovec){&h, sizeof h};
    if (na) iov[count++] = (struct iovec){(void *)a, na};
    if (nb) iov[count++] = (struct iovec){(void *)b, nb};
    if (h.bytes > total) iov[count++] = (struct iovec){(void *)zeros, h.bytes - total};
    pthread_mutex_lock(&g.wmu);
    /* the stamp (ddgpu-wire.h, "Stamps"): the HELLO is the first record of a connection */
    const uint64_t number = g.out_records;
    h.flags = number ? (uint16_t)number : UG_STAMPED;
    struct sent note = {.number = number, .offset = g.out_offset, .at_us = mono_us(), .id = id, .seq = seq, .bytes = h.bytes, .op = op,
                        .flags = h.flags};
    int failed = g.fd < 0 || g.out_error;
    if (failed && g.out_error) errno = g.out_error;
    const bool copy = g.coalesce && g.out_buf && h.bytes <= COALESCE_COPY;
    if (!failed && copy) {
        if (g.out_len + h.bytes > WRITE_PIECE) failed = flush_locked(NULL, 0, NULL);
        if (!failed) {
            if (!g.out_len) g.out_first_us = note.at_us;
            for (int i = 0; i < count; i++) {
                memcpy(g.out_buf + g.out_len, iov[i].iov_base, iov[i].iov_len);
                g.out_len += iov[i].iov_len;
            }
        }
    } else if (!failed) {
        failed = flush_locked(iov, count, &note);   // the buffer first, then this record, in one write_all
    }
    if (!failed) {
        g.counts.sent_bytes += h.bytes;
        g.counts.sent_records++;
        g.sent[number % SENT_RING] = note;
        g.out_records++;
        g.out_offset += h.bytes;
        if (!copy) g.out_flushed = g.out_records;
        else if (now || g.out_len >= g.coalesce) failed = flush_locked(NULL, 0, &g.sent[number % SENT_RING]);
        if (g.out_len && g.flusher_idle) {   // the buffer's first bytes since the flusher went idle: wake it for its timer
            g.flusher_idle = false;
            pthread_cond_signal(&g.flush_cv);
        }
    }
    g.counts.write_us += mono_us() - note.at_us;   // gp48: what the guest's sending costs a frame (the activity line), copies and writes
    pthread_mutex_unlock(&g.wmu);
    if (failed) {
        set_error("nmb-remote: the connection to the app is gone (%s)", strerror(errno));
        return false;
    }
    if (g.cfg.verbose) fprintf(stderr, "nmb-remote: -> op %u id %u seq %u, %u bytes%s\n", op, id, seq, h.bytes, copy && !now ? " (buffered)" : "");
    return true;
}
/* A record nobody waits for: it may wait in the send buffer (see "the send buffer"). */
static bool send_record(uint16_t op, uint32_t seq, uint32_t id, const void *a, size_t na, const void *b, size_t nb) {
    return send_record_ex(op, seq, id, a, na, b, nb, false);
}
/* A record whose answer or effect is awaited: it and everything before it go now. */
static bool send_record_now(uint16_t op, uint32_t seq, uint32_t id, const void *a, size_t na, const void *b, size_t nb) {
    return send_record_ex(op, seq, id, a, na, b, nb, true);
}

static bool connected(void) {
    if (!g.open || g.dead) {
        set_error("nmb-remote: no connection to the app");
        return false;
    }
    return true;
}

/* A record that wants an answer: waits for UG_REPLY. The data goes to dst (capacity bytes) or, with dst NULL, to p->owned. */
static bool call(uint16_t op, uint32_t id, const void *a, size_t na, const void *b, size_t nb, void *dst, size_t capacity,
                 struct pending *p) {
    memset(p, 0, sizeof *p);
    if (!connected()) return false;
    p->seq = atomic_fetch_add(&g.next_seq, 1);
    if (!p->seq) p->seq = atomic_fetch_add(&g.next_seq, 1);
    p->dst = dst;
    p->capacity = capacity;
    pthread_mutex_lock(&g.mu);
    p->next = g.pending;
    g.pending = p;
    pthread_mutex_unlock(&g.mu);
    const uint64_t t0 = mono_us();
    bool sent = send_record_now(op, p->seq, id, a, na, b, nb);
    uint32_t timeout = g.cfg.reply_timeout_ms ? g.cfg.reply_timeout_ms : 120000;
    struct timespec deadline;
    deadline_after(&deadline, timeout);
    pthread_mutex_lock(&g.mu);
    while (sent && !p->done && !g.dead) {
        if (pthread_cond_timedwait(&g.cv, &g.mu, &deadline) != ETIMEDOUT || p->done) continue;
        if (!p->busy) break;
        deadline_after(&deadline, 1000);   // the answer is arriving: it ends, or the connection does
    }
    bool done = p->done;
    if (sent) {   // the census's breakdown of a frame: how long its calls waited for the app, and how much of it was pipelines
        const uint64_t us = mono_us() - t0;
        g.counts.round_trips++;
        g.counts.round_trip_us += us;
        if (op == UG_RENDER_PIPELINE_NEW || op == UG_COMPUTE_PIPELINE_NEW || op == UG_RENDER_PIPELINE_LINKED ||
            op == UG_COMPUTE_PIPELINE_LINKED) {
            g.counts.pipelines++;
            g.counts.pipeline_us += us;
        }
    }
    if (!done) {   // nobody may write into p once it is off the list (the reader finds pending records by seq)
        for (struct pending **at = &g.pending; *at; at = &(*at)->next) {
            if (*at == p) {
                *at = p->next;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g.mu);
    if (!sent) return false;
    if (!done) {
        set_error(g.dead ? "nmb-remote: the connection to the app ended during op %u" : "nmb-remote: no answer to op %u in %u ms",
                  op, timeout);
        return false;
    }
    if (p->status) {
        set_error("%s", p->error[0] ? p->error : "nmb-remote: the app refused the call");
        free(p->owned);
        p->owned = NULL;
        return false;
    }
    return true;
}

/* A creation: waits only with sync_creations. */
static bool create(uint16_t op, uint32_t id, const void *a, size_t na, const void *b, size_t nb) {
    if (!connected()) return false;
    if (!g.cfg.sync_creations) return send_record(op, 0, id, a, na, b, nb);
    struct pending p;
    bool ok = call(op, id, a, na, b, nb, NULL, 0, &p);
    free(p.owned);
    return ok;
}

/* ---- the reader ---- */

/* The acknowledgements. Each is a write, which on the guest takes the vsock domain's lock and a trip through the AVFVsock kext while
 * the reader takes data: one every 64 KiB halved readback (phase 1b M3's 128 KiB window, 268 MiB/s, and the gp5 build's 1 MiB window
 * with a 64 KiB cap, 273-276 MiB/s, against 526 MiB/s for M3's 1 MiB window acknowledged every 512 KiB). So the reader acknowledges
 * every half window. The host's credit must not wait on that where nothing else updates it (no kext credit requests: a 33rd
 * connection, avf-vsock-credit=0, an older kext): with UG_ACK_EVERY or more unacknowledged, the socket gets a receive timeout of
 * UG_ACK_IDLE_MS, and a read that times out acknowledges. The timeout is set and cleared only when that changes. */
#define UG_ACK_IDLE_MS 2

static void set_receive_timeout(unsigned ms) {
    struct timeval tv = {.tv_sec = 0, .tv_usec = (int)(ms * 1000)};
    setsockopt(g.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

static void send_ack(void) {
    struct ug_ack ack = {g.consumed};
    if (send_record_now(UG_ACK, 0, 0, &ack, sizeof ack, NULL, 0)) {
        g.acked = g.consumed;
        g.counts.acks++;
    } else {
        g.window = 0;   // the way to the app is shut (close_connection) or gone: nothing more to acknowledge
    }
}

static void maybe_ack(void) {
    if (g.window && g.consumed - g.acked >= g.ack_every) send_ack();
}

static int read_full(void *buffer, size_t length) {
    uint8_t *p = buffer;
    while (length) {
        const bool arm = g.window && g.consumed - g.acked >= UG_ACK_EVERY;
        if (arm != g.idle_armed) {
            set_receive_timeout(arm ? UG_ACK_IDLE_MS : 0);
            g.idle_armed = arm;
        }
        ssize_t n = read(g.fd, p, length);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && g.idle_armed) {   // the app paused: acknowledge what there is
            send_ack();
            g.counts.idle_acks++;
            continue;
        }
        if (n <= 0) return -1;
        p += n;
        length -= (size_t)n;
        g.consumed += (uint64_t)n;
        g.counts.received_bytes += (uint64_t)n;
        maybe_ack();
    }
    return 0;
}

static int skip(size_t length) {
    uint8_t scratch[4096];
    while (length) {
        size_t n = length < sizeof scratch ? length : sizeof scratch;
        if (read_full(scratch, n)) return -1;
        length -= n;
    }
    return 0;
}

static void queue_callback_locked(void (*fn)(void *), void *context) {
    struct callback *c = malloc(sizeof *c);
    if (!c) return;
    *c = (struct callback){NULL, fn, context};
    if (g.callbacks_tail) g.callbacks_tail->next = c;
    else g.callbacks = c;
    g.callbacks_tail = c;
    pthread_cond_broadcast(&g.callback_cv);
}

static void cb_free_locked(NmbCommandBuffer *cb) {
    table_drop_locked(cb->o.id);
    free(cb->handlers);
    free(cb->scheduled);
    free(cb->buffers);
    free(cb);
}
static void cb_put_locked(NmbCommandBuffer *cb) {
    if (--cb->o.refs == 0) cb_free_locked(cb);
}

/* The scheduled handlers (nmb_command_buffer_on_scheduled) run once the commit record has gone, always before the completion ones:
 * one callback thread runs both in queue order. */
static void cb_queue_scheduled_locked(NmbCommandBuffer *cb) {
    if (cb->scheduled_queued) return;
    cb->scheduled_queued = true;
    for (size_t i = 0; i < cb->scheduled_count; i++) queue_callback_locked(cb->scheduled[i].fn, cb->scheduled[i].context);
    cb->scheduled_count = 0;
}
static void cb_queue_completed_locked(NmbCommandBuffer *cb) {
    if (cb->committed) cb_queue_scheduled_locked(cb);
    for (size_t i = 0; i < cb->handler_count; i++) queue_callback_locked(cb->handlers[i].fn, cb->handlers[i].context);
    cb->handler_count = 0;
}

static void buffer_unhold_locked(NmbBuffer *b);
static void buffer_free(void *context);
static void cb_finish_locked(NmbCommandBuffer *cb, uint64_t status, const char *error) {
    if (cb->done) return;
    cb->done = true;
    if (cb->committed) {
        if (status == 4) g.cb_completed++;   // MTLCommandBufferStatusCompleted
        else g.cb_failed++;
    }
    if (cb->holds_taken) {   // the write-backs came before the completion: the no-copy buffers' pages are the caller's again
        cb->holds_taken = false;
        for (size_t i = 0; i < cb->buffer_count; i++) {
            NmbBuffer *b = (NmbBuffer *)table_get_locked(cb->buffers[i], K_BUFFER);
            if (b && b->wrapped) buffer_unhold_locked(b);
        }
    }
    cb->status = status;
    if (error && *error) snprintf(cb->error, sizeof cb->error, "%s", error);
    if (cb->sending) cb->done_deferred = true;   // the committing thread queues the handlers once its record went
    else cb_queue_completed_locked(cb);
    if (cb->in_flight) {   // gp48, "frames in flight"
        cb->in_flight = false;
        if (g.flight_pending) g.flight_pending--;
    }
    pthread_cond_broadcast(&g.cv);
}

static int on_reply(const struct ug_rec *h, size_t body) {
    struct ug_reply r;
    if (body < sizeof r || read_full(&r, sizeof r)) return -1;
    body -= sizeof r;
    if (r.length > body) return -1;
    pthread_mutex_lock(&g.mu);
    struct pending *p = g.pending;
    while (p && p->seq != h->seq) p = p->next;
    if (p) p->busy = true;
    pthread_mutex_unlock(&g.mu);
    if (!p) return skip(body);   // its caller gave up
    int failed = 0;
    size_t length = r.length;
    if (r.status) {
        size_t n = length < sizeof p->error - 1 ? length : sizeof p->error - 1;
        failed = read_full(p->error, n);
        p->error[n] = 0;
        length -= n;
    } else if (p->dst) {
        size_t n = length <= p->capacity ? length : p->capacity;
        failed = read_full(p->dst, n);
        p->length = n;
        if (n < length) {
            r.status = -1;
            snprintf(p->error, sizeof p->error, "nmb-remote: the answer (%zu bytes) is larger than the caller's %zu", length, p->capacity);
        }
        length -= n;
    } else if (length) {
        p->owned = malloc(length);
        failed = !p->owned || read_full(p->owned, length);
        p->length = length;
        length = 0;
    }
    if (!failed) failed = skip(length + (body - r.length));
    pthread_mutex_lock(&g.mu);
    for (struct pending **at = &g.pending; *at; at = &(*at)->next) {
        if (*at == p) {
            *at = p->next;
            break;
        }
    }
    p->status = failed ? -1 : r.status;
    if (failed && !p->error[0]) snprintf(p->error, sizeof p->error, "nmb-remote: the connection ended inside an answer");
    p->app_us = r.app_us;
    p->busy = false;
    p->done = true;
    pthread_cond_broadcast(&g.cv);
    pthread_mutex_unlock(&g.mu);
    return failed;
}

/* ---- surface hand-off (gp46) ----
 * The sessions of all the guest's processes run in the one app process (libddgpu), each with its own device. An app's CAMetalLayer
 * drawable is rendered by the app's session, its write-back carries the changed pages down into the IOSurface, and WindowServer's
 * session, compositing the surface, finds those pages changed against what it last sent and uploads them again (sync_buffer_locked):
 * the same bytes cross the transport twice a frame, 250 KB for probe -t w's window and 4 MB for a 1024x1024 one (gp27: 70-80 MiB/s
 * down, about 13 ms a MiB; gp44's WindowServer sent 0.30 MiB of write-back in 6.6 ms). The hand-off sends the second crossing's bytes
 * from the app's own copy instead:
 * - the app answers UG_HANDOFF_QUERY with a token it drew when it started (an app that hands nothing over, handoff=0 in its
 *   ddgpu-trace.txt or one before gp46, refuses it, and nothing below happens);
 * - a producer (an app's process, handoff_produce) names each import of all of an IOSurface's pages to the app (UG_OBJECT_SURFACE, the
 *   surface's id), and when a write-back has come into one it leaves a stamp on the surface (an IOSurface value, which every process
 *   sees, fresh, and which moves no seed; stamp_surface, about 5 us on a Mac): its session, the token, the buffer's id, the surface's
 *   seed then and a generation, one more at each stamp. It does so at the next UG_CB_DONE, before that command buffer's completed
 *   handlers (which present);
 * - a consumer (WindowServer, handoff_consume) committing an import of all of a surface's pages whose pages changed reads the stamp:
 *   when it is this app's (token), another session's, and the surface's seed is still the stamp's (a CPU write moves it: the CPU's
 *   bytes are then not in the app), each changed run goes as UG_BUFFER_HANDOFF (session, buffer, offset, length and ug_handoff_hash of
 *   the bytes) instead of a UG_BUFFER_WRITE, and the app copies them from the producer's copy of what its guest has (its buffer's
 *   shadow) after checking the hash. The guest's own copy of what the app has (the shadow) takes the pages as it would for an upload.
 * - The app refuses a hand-off whose buffer is gone (the producer released it, or its session ended) or whose bytes hash otherwise
 *   (the producer's next frame already in its copy, a writer the seed did not see); the import's next commit then sends all its bytes,
 *   and that stamp is not used again (the producer's next write-back stamps a new generation; a producer gone leaves its last one,
 *   which then stays refused). That frame shows what the app had of the surface before (counts.handoff_missed).
 * A write-back that could not go into all of the caller's pages (see "write-backs into the caller's pages") leaves the surface
 * unstamped (its stamp taken off) until the next commit has sent the caller's bytes; a release takes this process's stamp off. */
/* What the app does beyond its version (UG_FEATURES, gp47): an app before gp47 refuses the question, and has none of them. Asked at
 * every connection since task 12 (fences, which every process may want; before, only when video frames or frames in flight, gp48,
 * were wanted here). */
static void features_query(void) {
    const bool video = !g.cfg.no_video, flight = g.cfg.present_after_write_back;   // flight: asked for even at 0 (nmb_remote_set_flight)
    struct ug_features f = {0};
    struct pending p;
    char saved[sizeof last_error];
    snprintf(saved, sizeof saved, "%s", last_error);
    if (!call(UG_FEATURES, 0, NULL, 0, NULL, 0, &f, sizeof f, &p) || p.length != sizeof f) f.bits = 0;
    snprintf(last_error, sizeof last_error, "%s", saved);
    if (!video) f.bits &= ~(uint64_t)UG_FEATURE_YCBCR_SURFACE;
    if (!flight) f.bits &= ~(uint64_t)UG_FEATURE_DISPLAY_FLIGHT;
    pthread_mutex_lock(&g.mu);
    g.features = f.bits;
    g.counts.ycbcr = !video ? 3 : f.bits & UG_FEATURE_YCBCR_SURFACE ? 1 : 2;
    g.display.flight = !flight ? 0 : f.bits & UG_FEATURE_DISPLAY_FLIGHT ? 1 : 2;
    pthread_mutex_unlock(&g.mu);
    if (!video)
        fprintf(stderr, "nmb-remote: video frames off here (AVF_GPU_VIDEO or /var/db/AVFRemoteMetal.video): YCbCr surfaces are refused "
                "as before gp47\n");
    else if (!(f.bits & UG_FEATURE_YCBCR_SURFACE))
        fprintf(stderr, "nmb-remote: the app converts no YCbCr surface (an app before gp47, or ycbcr=0 in its ddgpu-trace.txt): video "
                "frames are refused as before\n");
    if (flight && g.cfg.flight && !(f.bits & UG_FEATURE_DISPLAY_FLIGHT))
        fprintf(stderr, "nmb-remote: the app offers no frames in flight (an app before gp48, or flight=0 in its ddgpu-trace.txt): each "
                "presentation waits for its command buffer as before\n");
    if (!(f.bits & UG_FEATURE_FENCES))
        fprintf(stderr, "nmb-remote: the app makes no fences (an app before task 12, or fences=0 in its ddgpu-trace.txt): newFence is "
                "nil, and a command buffer that updates or waits for one is refused as before\n");
}
void nmb_remote_set_flight(uint32_t depth) {
    pthread_mutex_lock(&g.mu);
    g.cfg.flight = depth;
    pthread_cond_broadcast(&g.cv);   // a presentation waiting for older ones goes by the new number
    pthread_mutex_unlock(&g.mu);
}
static void handoff_query(void) {
    g.handoff_token = 0;
    const bool wanted = g.cfg.describe_surface && ((g.cfg.handoff_produce && g.cfg.stamp_surface) ||
                                                   (g.cfg.handoff_consume && g.cfg.read_stamp));
    uint32_t state = 0;
    if (wanted) {
        struct ug_handoff_token t = {0};
        struct pending p;
        char saved[sizeof last_error];
        snprintf(saved, sizeof saved, "%s", last_error);
        if (call(UG_HANDOFF_QUERY, 0, NULL, 0, NULL, 0, &t, sizeof t, &p) && p.length == sizeof t && t.token) {
            g.handoff_token = t.token;
            state = 1;
        } else {
            fprintf(stderr, "nmb-remote: the app hands no surface over (%s); surfaces go both ways as bytes\n", last_error);
            snprintf(last_error, sizeof last_error, "%s", saved);
            state = 2;
        }
    }
    pthread_mutex_lock(&g.mu);
    g.counts.handoff = state;
    pthread_mutex_unlock(&g.mu);
}
/* The stamp this process leaves on b's surface now, of that generation (magic 0: none, when its bytes in the app are not the
 * surface's). */
static struct nmb_remote_stamp handoff_stamp_of(const NmbBuffer *b, bool bad, uint32_t generation) {
    struct nmb_remote_stamp st;
    memset(&st, 0, sizeof st);
    if (bad || !g.handoff_token) return st;
    st.magic = NMB_REMOTE_STAMP_MAGIC;
    st.session = (uint32_t)g.hello.session;
    st.token = g.handoff_token;
    st.seed = b->surface_seed(b->surface_context);
    st.buffer = b->o.id;
    st.generation = generation;
    st.stamped_us = (uint32_t)mono_us();   // gp50
    return st;
}
/* The surfaces a write-back came into since the last UG_CB_DONE: their stamps (the reader's, outside g.mu). */
static void handoff_stamp_pending(void) {
    NmbBuffer *list[sizeof g.stamps / sizeof *g.stamps];
    bool bad[sizeof g.stamps / sizeof *g.stamps];
    uint32_t generation[sizeof g.stamps / sizeof *g.stamps];
    pthread_mutex_lock(&g.mu);
    const uint32_t n = g.stamp_count;
    for (uint32_t i = 0; i < n; i++) {
        list[i] = g.stamps[i];
        bad[i] = list[i]->handoff_bad;
        generation[i] = bad[i] ? 0 : ++list[i]->handoff_generation;
        list[i]->handoff_written = false;
    }
    g.stamp_count = 0;
    pthread_mutex_unlock(&g.mu);
    if (!n) return;
    uint32_t set = 0;
    for (uint32_t i = 0; i < n; i++) {
        NmbBuffer *b = list[i];
        const struct nmb_remote_stamp want = handoff_stamp_of(b, bad[i], generation[i]);
        if (!want.magic) {   // taking a stamp off: only this process's for this buffer (another's may be good)
            struct nmb_remote_stamp have;
            if (!g.cfg.read_stamp || !g.cfg.read_stamp(b->surface_context, &have) || have.magic != NMB_REMOTE_STAMP_MAGIC ||
                have.token != g.handoff_token || have.session != (uint32_t)g.hello.session || have.buffer != b->o.id)
                continue;
        }
        g.cfg.stamp_surface(b->surface_context, &want);
        set += want.magic != 0;
    }
    pthread_mutex_lock(&g.mu);
    g.counts.handoff_stamps += set;
    for (uint32_t i = 0; i < n; i++) {
        if (!bad[i]) list[i]->handoff_stamped = true;
        buffer_unhold_locked(list[i]);
    }
    pthread_mutex_unlock(&g.mu);
}
/* Under g.mu: whether b's changed pages may be handed over, and the stamp they would be handed over from. */
static bool handoff_stamp_fits(NmbBuffer *b, struct nmb_remote_stamp *st) {
    memset(st, 0, sizeof *st);
    if (!g.cfg.read_stamp || !g.cfg.read_stamp(b->surface_context, st)) return false;
    if (st->magic != NMB_REMOTE_STAMP_MAGIC || st->token != g.handoff_token || st->session == (uint32_t)g.hello.session) return false;
    if (st->seed != b->surface_seed(b->surface_context)) return false;
    if (b->handoff_refused && !memcmp(st, &b->refused, sizeof *st)) return false;
    return true;
}

static int on_cb_done(const struct ug_rec *h, size_t body) {
    struct ug_cb_done d;
    struct ug_cb_split split;
    char error[256] = {0};
    if (body < sizeof d || read_full(&d, sizeof d)) return -1;
    body -= sizeof d;
    if (d.error_length > body) return -1;
    size_t n = d.error_length < sizeof error - 1 ? d.error_length : sizeof error - 1;
    if (read_full(error, n) || skip(d.error_length - n)) return -1;
    body -= d.error_length;
    // An app before WS1 part 7 ends the record with the text (and the padding); one before part 9 sends the first UG_CB_SPLIT_V1
    // bytes of the split (the rest stays 0).
    memset(&split, 0, sizeof split);
    const size_t split_bytes = body >= sizeof split ? sizeof split : body >= UG_CB_SPLIT_V1 ? UG_CB_SPLIT_V1 : 0;
    const bool has_split = split_bytes > 0;
    if (has_split && read_full(&split, split_bytes)) return -1;
    if (skip(body - split_bytes)) return -1;
    handoff_stamp_pending();   // before the completed handlers, which present
    pthread_mutex_lock(&g.mu);
    NmbCommandBuffer *cb = (NmbCommandBuffer *)table_get_locked(h->id, K_COMMAND_BUFFER);
    if (cb && cb->committed && !cb->done) {
        cb->gpu_start = d.gpu_start;
        cb->gpu_end = d.gpu_end;
        cb->app_us = d.app_us;
        if (d.gpu_end > d.gpu_start) g.counts.gpu_us += (uint64_t)((d.gpu_end - d.gpu_start) * 1e6);
        g.counts.cb_app_us += d.app_us;
        if (has_split) {
            g.counts.splits++;
            g.counts.queued_us += split.queued_us;
            g.counts.commit_call_us += split.commit_us;
            g.counts.run_us += split.run_us;
            g.counts.write_back_us += split.write_back_us;
            g.counts.compared_bytes += split.compared_bytes;
            g.counts.written_back_bytes += split.written_bytes;
            g.counts.kept_buffers += split.kept;
            g.counts.send_us += split.send_us;
            g.counts.write_back_cpu_us += split.cpu_us;
            g.counts.held_bytes += split.held_bytes;
            g.counts.missed_bytes += split.missed_bytes;
        }
        cb_finish_locked(cb, d.status, error);
        cb_put_locked(cb);   // the commit's reference
    }
    pthread_mutex_unlock(&g.mu);
    return 0;
}

/* ---- write-backs into the caller's pages ----
 * A no-copy buffer's contents are its caller's pages, and the caller may have mapped them read-only: QuartzCore vm_protects an
 * image's bytes once it has filled them (CA::Render's create_image_by_rendering, _by_copying, Image::copy_subimage,
 * Layer::display_if_needed) and makes a texture over them, and a client's shared memory arrives read-only. The app sends back every
 * page whose bytes changed on its side, which can happen to a buffer the GPU only reads (a runtime that keeps its own image for a
 * texture over a buffer and copies it back), so WindowServer's reader thread died in a memmove into a CoreAnimation page that was
 * r--/r-- (gp14, SIGBUS). So a write-back into a no-copy buffer goes only into pages this process may write (mach_vm_region says so,
 * region by region); the rest is skipped, counted and said in a line (the first 8), and the shadow still takes the app's bytes, so
 * that the next commit naming the buffer sends the caller's own bytes back (they are what the GPU should see). The check and the copy
 * are not one step: a page made read-only between them (microseconds) would still fault; QuartzCore protects its bytes before it
 * makes a buffer of them. A buffer of our own (not no-copy) is always ours to write. */
struct vm_note { int kr; uint32_t protection, max_protection, tag; bool unmapped; };   /* protections: 1 read, 2 write, 4 execute */
#ifdef __APPLE__
static void vm_note_of(uint64_t address, struct vm_note *note) {
    mach_vm_address_t start = address;
    mach_vm_size_t size = 0;
    vm_region_extended_info_data_t info;
    mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
    mach_port_t object = MACH_PORT_NULL;
    note->kr = mach_vm_region(mach_task_self(), &start, &size, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &count, &object);
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    note->unmapped = note->kr != KERN_SUCCESS || start > address;
    if (!note->unmapped) {
        note->protection = (uint32_t)info.protection;
        note->tag = info.user_tag;
        vm_region_basic_info_data_64_t basic;   // the maximum protection is in the basic flavor only
        start = address;
        count = VM_REGION_BASIC_INFO_COUNT_64;
        if (mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&basic, &count, &object) == KERN_SUCCESS)
            note->max_protection = (uint32_t)basic.max_protection;
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    }
}
#endif
/* Copies length bytes into the caller's pages at dst where this process may write them; the bytes skipped, and the first skipped
 * place in *first (its offset from dst in *first_at). */
static uint64_t copy_where_writable(uint8_t *dst, const uint8_t *src, uint64_t length, struct vm_note *first, uint64_t *first_at) {
#ifdef __APPLE__
    uint64_t done = 0, skipped = 0;
    while (done < length) {
        const uint64_t at = (uintptr_t)(dst + done);
        mach_vm_address_t start = at;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object);
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        uint64_t here = length - done;
        bool writable = false;
        if (kr == KERN_SUCCESS && start <= at) {   // the region that holds dst + done
            if (start + size - at < here) here = start + size - at;
            writable = (info.protection & VM_PROT_WRITE) != 0;
        } else if (kr == KERN_SUCCESS && start - at < here) {   // a hole up to the next region
            here = start - at;
        }
        if (writable) {
            memcpy(dst + done, src + done, here);
        } else {
            if (!skipped) {
                vm_note_of(at, first);
                *first_at = done;
            }
            skipped += here;
        }
        done += here;
    }
    return skipped;
#else
    (void)first;
    (void)first_at;
    memcpy(dst, src, length);
    return 0;
#endif
}
static const char *protection_text(uint32_t p, char out[4]) {
    out[0] = p & 1 ? 'r' : '-';
    out[1] = p & 2 ? 'w' : '-';
    out[2] = p & 4 ? 'x' : '-';
    out[3] = 0;
    return out;
}

static int on_buffer_data(const struct ug_rec *h, size_t body) {
    struct ug_buffer_write w;
    if (body < sizeof w || read_full(&w, sizeof w)) return -1;
    body -= sizeof w;
    if (w.length > body) return -1;
    uint8_t *data = malloc(w.length ? w.length : 1);
    if (!data) return skip(body);
    if (read_full(data, w.length) || skip(body - w.length)) {
        free(data);
        return -1;
    }
    pthread_mutex_lock(&g.mu);
    NmbBuffer *b = (NmbBuffer *)table_get_locked(h->id, K_BUFFER);
    if (b && b->contents && w.offset <= b->length && w.length <= b->length - w.offset) {
        struct vm_note note = {0};
        uint64_t first_at = 0, skipped = 0;
        if (b->wrapped) skipped = copy_where_writable(b->contents + w.offset, data, w.length, &note, &first_at);
        else memcpy(b->contents + w.offset, data, w.length);
        memcpy(b->shadow + w.offset, data, w.length);
        g.counts.buffer_data++;
        g.counts.buffer_data_bytes += w.length;
        if (b->handoff_named) {   // see "surface hand-off": the stamp is seen to at the next UG_CB_DONE
            if (skipped) b->handoff_bad = true;
            if (!b->handoff_written && g.stamp_count < sizeof g.stamps / sizeof *g.stamps) {
                b->handoff_written = true;
                b->holds++;
                g.stamps[g.stamp_count++] = b;
            }
        }
        if (b->surface && skipped < w.length) {
            b->surface_write_backs++;
            if (b->group >= 0) {
                struct group *gr = &g.groups[b->group];
                gr->s.write_backs++;
                gr->s.written_bytes += w.length - skipped;
                gr->last_written = mono_us();
            }
        }
        if (skipped) {
            b->seeded = false;   // gp56: the shadow has bytes the pages have not; the next commit compares
            g.skips++;
            g.skipped_bytes += skipped;
            if (g.skip_lines < 8) {
                g.skip_lines++;
                char p[4], m[4];
                fprintf(stderr, "nmb-remote: write-back into no-copy buffer %u skipped: %" PRIu64 " of %" PRIu64 " bytes at %" PRIu64 "+%" PRIu64
                        " are not writable here (%s/%s, VM tag %u%s)%s\n", h->id, skipped, w.length, w.offset, first_at,
                        note.unmapped ? "unmapped" : protection_text(note.protection, p), note.unmapped ? "" : protection_text(note.max_protection, m),
                        note.tag, note.tag == 51 ? ", CoreAnimation" : note.tag == 88 ? ", IOSurface" : "",
                        g.skip_lines == 8 ? "; no more of these lines (nmb_remote_health counts them)" : "");
                fprintf(stderr, "nmb-remote:   buffer %u: %" PRIu64 " bytes at %p%s; last texture over it %ux%u format %u, rows %" PRIu64
                        " (kind %u); its own bytes go to the app at the next commit that names it\n", h->id, b->length, (void *)b->contents,
                        b->surface ? ", an IOSurface" : "", b->texture_width, b->texture_height, b->texture_format, b->texture_row, b->texture_kind);
            }
        }
    }
    pthread_mutex_unlock(&g.mu);
    free(data);
    return 0;
}

static int on_failed(const struct ug_rec *h, size_t body) {
    struct ug_failed f;
    char reason[256] = {0};
    if (body < sizeof f || read_full(&f, sizeof f)) return -1;
    body -= sizeof f;
    size_t n = f.length < sizeof reason - 1 ? f.length : sizeof reason - 1;
    if (n > body || read_full(reason, n) || skip(body - n)) return -1;
    fprintf(stderr, "nmb-remote: op %u on object %u failed in the app: %s\n", f.op, h->id, reason);
    pthread_mutex_lock(&g.mu);
    g.counts.object_failures++;
    snprintf(g.counts.last_failure, sizeof g.counts.last_failure, "op %u object %u: %s", f.op, h->id, reason);
    /* A hand-off refused (see "surface hand-off"): the next commit naming the buffer sends all of its bytes, and that stamp is not
     * used again; a surface the app would not take (UG_OBJECT_SURFACE) is not stamped. */
    NmbBuffer *handed = f.op == UG_BUFFER_HANDOFF ? (NmbBuffer *)table_get_locked(h->id, K_BUFFER) : NULL;
    if (f.op == UG_BUFFER_HANDOFF) g.counts.handoff_missed++;
    if (f.op == UG_TEXTURE_SURFACE_NEW) g.counts.ycbcr_failed++;   // gp47: a video frame's texture the app did not make
    if (handed) {
        handed->handoff_resend = handed->handoff_refused = true;
        handed->refused = handed->handed;
    }
    /* The display refused (see "the display"): an app before WS2 refuses the mark and the presentation; it writes back as before. */
    NmbBuffer *b = f.op == UG_OBJECT_CALL ? (NmbBuffer *)table_get_locked(h->id, K_BUFFER) : NULL;
    if (b && b->handoff_named) b->handoff_named = false;
    const bool display = f.op == UG_DISPLAY_PRESENT || (b && b->display);
    const bool first = display && !g.display.refused;
    if (display) g.display.refused = true;
    pthread_mutex_unlock(&g.mu);
    if (first)
        fprintf(stderr, "nmb-remote: the app does not show the display itself (an app before WS2): the framebuffers are written back as "
                "before and no presentation is sent to it\n");
    return 0;
}

/* The app's answer to a presentation of the display (id 0; see "the display"); any other UG_PRESENTED is not asked for here. */
enum { FLIGHT_LATE_LIMIT = 4 };   /* see "frames in flight" */
static int on_presented(const struct ug_rec *h, size_t body) {
    struct ug_presented p;
    if (body < sizeof p || read_full(&p, sizeof p) || skip(body - sizeof p)) return -1;
    if (h->id) return 0;
    /* WS2 part 2: UG_DISPLAY_BYTES_BEHIND or'd into the outcome */
    const int32_t outcome =
        p.status >= 0 && !(p.status & ~(int32_t)(0xff | UG_DISPLAY_BYTES_BEHIND | UG_DISPLAY_FLIGHT_LATE)) ? p.status & 0xff : -1;
    pthread_mutex_lock(&g.mu);
    if (outcome >= 0 && outcome < UG_DISPLAY_OUTCOMES) g.display.answers[outcome]++;
    else g.display.other++;
    if (outcome >= 0 && (p.status & UG_DISPLAY_BYTES_BEHIND)) g.display.behind++;
    /* gp48: the app's wait for a presentation's command buffer ran out (or it did not know it): after FLIGHT_LATE_LIMIT of those,
     * frames in flight stop for this process (the presentations wait as before) */
    bool stop = false;
    if (outcome >= 0 && (p.status & UG_DISPLAY_FLIGHT_LATE) && ++g.display.flight_late >= FLIGHT_LATE_LIMIT && g.display.flight == 1) {
        g.display.flight = 3;
        stop = true;
    }
    if (outcome == UG_DISPLAY_SHOWN) {
        g.display.copy_us += p.readback_us;
        g.display.post_us += p.post_us;
        if (p.readback_us > g.display.copy_worst_us) g.display.copy_worst_us = p.readback_us;
    }
    pthread_mutex_unlock(&g.mu);
    if (stop)
        say("frames in flight: the app answered %u presentations late (their command buffer not done in its wait): off now, each "
            "presentation waits for its command buffer as before gp48", (unsigned)FLIGHT_LATE_LIMIT);
    return 0;
}

/* ---- stamps (ddgpu-wire.h, "Stamps") ---- */

/* The records this side wrote around number (wmu, unless a write holds it for 2 s: a writer waiting for credit the app no longer
 * gives until it closes). For the report of a stream the app lost: the record before the one it could not read is the one whose bytes
 * on the wire were not what its header said; writes cut to the room, refusals waited out and the time say how it went. */
static void say_sent_around(uint64_t number) {
    bool locked = false;
    for (int i = 0; i < 2000 && !(locked = !pthread_mutex_trylock(&g.wmu)); i++) usleep(1000);
    if (!locked) {
        say("  (the records written are not at hand: a write has waited 2 s)");
        return;
    }
    const uint64_t now = mono_us(), out = g.out_records, flushed = g.out_flushed;
    struct sent lines[5];
    int count = 0;
    for (uint64_t n = number > 3 ? number - 3 : 0; n <= number + 1 && n < out; n++) {
        const struct sent *e = &g.sent[n % SENT_RING];
        if (e->number == n && (n || e->at_us)) lines[count++] = *e;
    }
    const uint64_t sent_bytes = g.counts.sent_bytes, room_cuts = g.counts.room_cuts, send_waits = g.counts.send_waits;   /* wmu's */
    const uint64_t writes = g.counts.send_writes;
    pthread_mutex_unlock(&g.wmu);
    for (int i = 0; i < count; i++) {
        const struct sent *e = &lines[i];
        say("  record %" PRIu64 " %s: op %u id %u seq %u, %u bytes at byte %" PRIu64 ", stamp %#x; %u writes, %u cut to the "
            "room, %u refusals waited out; %.3f s ago", e->number, e->number < flushed ? "written here" : "still in the send buffer",
            e->op, e->id, e->seq, e->bytes, e->offset, e->flags, e->writes, e->cuts, e->waits, (now - e->at_us) / 1e6);
    }
    if (!count) say("  no record of those numbers is left here (%" PRIu64 " written)", out);
    say("  this connection: %" PRIu64 " records, %" PRIu64 " bytes written (%" PRIu64 " writes; a record's writes are those of the "
        "write its last byte went in, 0 when a later record's did); %" PRIu64 " writes cut to the room, %" PRIu64 " refusals waited out",
        out, sent_bytes, writes, room_cuts, send_waits);
}

/* The app could not read this side's stream (UG_STREAM_LOST_APP). It ends the session. */
static int on_stream_lost(size_t body) {
    struct ug_stream_lost l;
    if (body < sizeof l || read_full(&l, sizeof l) || skip(body - sizeof l)) return -1;
    char why[64];
    if (l.expected == UINT32_MAX) snprintf(why, sizeof why, "no stamps");
    else snprintf(why, sizeof why, "stamp %#x expected", l.expected);
    say("the app lost this side's stream at record %" PRIu64 " (byte %" PRIu64 "): it read op %u flags %#x, %u bytes, seq %u, id %u "
        "there (%s); before it op %u id %u seq %u, %u bytes, which it took as good",
        l.record, l.offset, l.got.op, l.got.flags, l.got.bytes, l.got.seq, l.got.id, why, l.last.op, l.last.id, l.last.seq,
        l.last.bytes);
    say_sent_around(l.record);
    return -1;
}

/* A header from the app that cannot be right (an impossible size, or the wrong stamp): say so, tell the app, end the connection. */
static void lost_app_stream(const struct ug_rec *h, uint64_t number, uint32_t expected) {
    const bool sized = h->bytes >= sizeof *h && h->bytes % 8 == 0 && h->bytes <= UG_MAX_RECORD;
    const uint8_t *b = (const uint8_t *)h;
    char text[17];
    for (int i = 0; i < 16; i++) text[i] = b[i] >= 0x20 && b[i] < 0x7f ? (char)b[i] : '.';
    text[16] = 0;
    say("the app's stream broke at record %" PRIu64 " (byte %" PRIu64 "): op %#x flags %#x, %u bytes, seq %u, id %u (\"%s\"): %s; "
        "the record before it: op %#x id %u seq %u, %u bytes; telling the app and ending the connection",
        number, g.in_offset, h->op, h->flags, h->bytes, h->seq, h->id, text,
        !sized ? "an impossible size" : "the wrong stamp", g.in_last.op, g.in_last.id, g.in_last.seq, g.in_last.bytes);
    struct ug_stream_lost l = {.record = number, .offset = g.in_offset, .got = *h, .last = g.in_last, .expected = expected};
    send_record_now(UG_STREAM_LOST, 0, 0, &l, sizeof l, NULL, 0);
}

#ifdef DDGPU_TCP
static uint64_t fake_lost_in;   /* AVF_GPU_FAKE_LOST_IN=N: the loopback test build takes the app's record N as one with a wrong stamp */
#endif

static void *reader_main(void *unused) {
    (void)unused;
    bool lost = false;
    for (;;) {
        struct ug_rec h;
        if (read_full(&h, sizeof h)) break;
        /* the stamps: the app's first record says whether it stamps */
        const uint64_t number = g.in_records;
        if (!number) g.in_stamped = h.flags == UG_STAMPED;
        const uint32_t expected = g.in_stamped ? (uint16_t)number : UINT32_MAX;
        bool bad = h.bytes < sizeof h || h.bytes % 8 || h.bytes > UG_MAX_RECORD || (number && g.in_stamped && h.flags != expected);
#ifdef DDGPU_TCP
        if (fake_lost_in && number == fake_lost_in) bad = true;
#endif
        if (bad) {
            lost_app_stream(&h, number, expected);
            lost = true;
            break;
        }
        g.in_records++;
        g.in_offset += h.bytes;
        g.in_last = h;
        g.counts.received_records++;
        atomic_store(&g.last_received_us, mono_us());
        if (g.cfg.verbose) fprintf(stderr, "nmb-remote: <- op %#x id %u seq %u, %u bytes\n", h.op, h.id, h.seq, h.bytes);
        size_t body = h.bytes - sizeof h;
        int failed;
        switch (h.op) {
        case UG_REPLY: failed = on_reply(&h, body); break;
        case UG_CB_DONE: failed = on_cb_done(&h, body); break;
        case UG_BUFFER_DATA: failed = on_buffer_data(&h, body); break;
        case UG_OBJECT_FAILED: failed = on_failed(&h, body); break;
        case UG_PRESENTED: failed = on_presented(&h, body); break;
        case UG_STREAM_LOST_APP: failed = on_stream_lost(body), lost = true; break;
        default: failed = skip(body); break;   // anything newer
        }
        if (failed) break;
    }
    pthread_mutex_lock(&g.mu);
    g.dead = true;
    for (uint32_t i = 0; i < g.table_capacity; i++) {
        NmbCommandBuffer *cb = (NmbCommandBuffer *)table_get_locked(i, K_COMMAND_BUFFER);
        if (cb && cb->committed && !cb->done) {
            cb_finish_locked(cb, 5, "nmb-remote: the connection to the app ended");
            cb_put_locked(cb);
        }
    }
    for (uint32_t i = 0; i < g.stamp_count; i++) {   // see "surface hand-off": no stamp now, the holds let go
        g.stamps[i]->handoff_written = false;
        buffer_unhold_locked(g.stamps[i]);
    }
    g.stamp_count = 0;
    pthread_cond_broadcast(&g.cv);
    const bool stopping = g.stopping;
    pthread_mutex_unlock(&g.mu);
    if (!stopping && !lost) {
        pthread_mutex_lock(&g.wmu);
        const uint64_t out = g.out_records, bytes = g.out_offset;
        const struct sent last = out ? g.sent[(out - 1) % SENT_RING] : (struct sent){0};
        pthread_mutex_unlock(&g.wmu);
        say("the app closed the connection: %" PRIu64 " records (%" PRIu64 " bytes) read, %" PRIu64 " (%" PRIu64 " bytes) written, "
            "the last op %u id %u, %u bytes", g.in_records, g.in_offset, out, bytes, last.op, last.id, last.bytes);
    }
    return NULL;
}

static void *callback_main(void *unused) {
    (void)unused;
    if (g.worker_start) g.worker_start();
    pthread_mutex_lock(&g.mu);
    for (;;) {
        while (!g.callbacks && !g.stopping) pthread_cond_wait(&g.callback_cv, &g.mu);
        struct callback *c = g.callbacks;
        if (!c) break;
        g.callbacks = c->next;
        if (!g.callbacks) g.callbacks_tail = NULL;
        pthread_mutex_unlock(&g.mu);
        c->fn(c->context);
        free(c);
        pthread_mutex_lock(&g.mu);
    }
    pthread_mutex_unlock(&g.mu);
    return NULL;
}

/* ---- the device ---- */

void nmb_remote_configure(const struct nmb_remote_config *cfg) {
    if (cfg) g.cfg = *cfg;
    else memset(&g.cfg, 0, sizeof g.cfg);
    g.configured = cfg != NULL;
}

static uint32_t env_u32(const char *name, uint32_t fallback) {
    const char *v = getenv(name);
    return v && *v ? (uint32_t)strtoul(v, NULL, 0) : fallback;
}

/* ", N.N s after the process started", or "" where that is not known: with the app's connection time, it splits a slow first device
 * (the WS1a census on the tablet: 15.3 s) into the guest's start and the wait for the app. */
static const char *since_start(void) {
    static char text[64];
    text[0] = 0;
#ifdef __APPLE__
    struct kinfo_proc kp;
    size_t size = sizeof kp;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct timeval now;
    if (!sysctl(mib, 4, &kp, &size, NULL, 0) && size == sizeof kp && !gettimeofday(&now, NULL)) {
        const struct timeval start = kp.kp_proc.p_starttime;
        snprintf(text, sizeof text, ", %.1f s after the process started",
                 (double)(now.tv_sec - start.tv_sec) + (now.tv_usec - start.tv_usec) / 1e6);
    }
#endif
    return text;
}

/* The first port of first..last nothing else holds (last <= first: first alone), as "PORT" and ", PORT-LAST: N taken" for the logs.
 * A vsock port is taken while a socket listens on it or a connection uses it (vsock_bind_address_if_free: EADDRINUSE), so the
 * processes of a pool (the app processes' ports, gpu-app-renderer.md "The apps' Metal device") each get one of their own, and a port comes
 * free when its process ends or disconnects. The TCP test build keeps its listening socket until the connection begins to close
 * (close_connection), since a TCP port with only a connection on it can be bound again (SO_REUSEADDR): so a second process there
 * moves on to the next port too. */
static int accept_app(uint32_t first, uint32_t last, uint32_t timeout_ms) {
    if (last < first) last = first;
#ifdef DDGPU_TCP
    const char *domain = "tcp (loopback test build)";
#else
    const char *domain = "vsock";
#endif
    uint32_t port = first;
    int server = -1;
    for (;; port++) {
#ifdef DDGPU_TCP
        server = socket(AF_INET, SOCK_STREAM, 0);
        int yes = 1;
        if (server >= 0) setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
#ifdef __APPLE__
        address.sin_len = sizeof address;
#endif
#else
        server = socket(AF_VSOCK, SOCK_STREAM, 0);
        struct sockaddr_vm address = {.svm_len = sizeof address, .svm_family = AF_VSOCK, .svm_port = port, .svm_cid = VMADDR_CID_ANY};
#endif
        if (server < 0) {
            // EPERM: a MAC policy refused the socket, as WindowServer's sandbox does without xnu patch 0005 and avf-gpu-ws, and an
            // app's without patch 0008 and avf-gpu-apps
            set_error("nmb-remote: socket: %s (%s)", strerror(errno),
                      errno == EPERM ? "the process's sandbox refused AF_VSOCK; WindowServer needs xnu patch 0005 and the boot argument "
                                       "avf-gpu-ws, an app xnu patch 0008 and avf-gpu-apps"
                                     : "no AF_VSOCK transport?");
            return -1;
        }
        if (!bind(server, (struct sockaddr *)&address, sizeof address)) break;
        const int error = errno;
        close(server);
        if (error != EADDRINUSE || port >= last) {
            // EPERM at bind: the sandbox allowed the socket but not this port (patch 0008 lets apps bind only the pool's ports)
            set_error("nmb-remote: bind port %u: %s%s", port, strerror(error),
                      port > first ? " (and every port before it in the pool is taken)" : "");
            return -1;
        }
    }
    if (listen(server, 1)) {
        set_error("nmb-remote: listen on port %u: %s", port, strerror(errno));
        close(server);
        return -1;
    }
    char pool[48] = "";
    if (last > first) snprintf(pool, sizeof pool, " (pool %u-%u: %u taken)", first, last, port - first);
    fprintf(stderr, "nmb-remote: waiting for the app on %s port %u%s%s\n", domain, port, pool, since_start());
    struct timespec listening;
    clock_gettime(CLOCK_MONOTONIC, &listening);
    struct pollfd pfd = {.fd = server, .events = POLLIN};
    int ready;
    do ready = poll(&pfd, 1, timeout_ms ? (int)timeout_ms : -1);
    while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
        if (ready) set_error("nmb-remote: poll: %s", strerror(errno));
        else set_error("nmb-remote: the app did not connect in time (port %u)", port);
        close(server);
        return -1;
    }
    int fd = accept(server, NULL, NULL);
    if (fd < 0) set_error("nmb-remote: accept: %s", strerror(errno));
#ifdef DDGPU_TCP
    if (fd >= 0) g.listener = server;   /* closed with the connection (see the top) */
    else close(server);
#else
    close(server);
#endif
    if (fd >= 0) {   // the app tries every 2 s (RemoteGpu.java): a long wait here is the guest's start, not the connection
        g.port = port;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        fprintf(stderr, "nmb-remote: the app connected after %.1f s of listening (port %u)\n",
                (double)(now.tv_sec - listening.tv_sec) + (now.tv_nsec - listening.tv_nsec) / 1e9, port);
    }
#ifdef DDGPU_TCP
    int yes = 1;
    if (fd >= 0) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
#endif
    return fd;
}

static void close_connection(void) {
    pthread_mutex_lock(&g.mu);
    g.stopping = true;   // under the lock: the reader and the callback thread read it (TSan, when the app went away first)
    pthread_mutex_unlock(&g.mu);
#ifdef DDGPU_TCP
    /* First, so that the app's next try on this port (as soon as its session has ended, below) is refused, not taken in. */
    if (g.listener >= 0) close(g.listener);
    g.listener = -1;
#endif
    if (g.flusher) {   // see "the send buffer": what is in it goes before the end
        pthread_mutex_lock(&g.wmu);
        g.flusher_stop = true;
        pthread_cond_signal(&g.flush_cv);
        pthread_mutex_unlock(&g.wmu);
        pthread_join(g.flusher, NULL);
        g.flusher = 0;
    }
    send_flush();
    if (g.fd >= 0) {
        shutdown(g.fd, SHUT_WR);   // the app finishes what it has and closes; then the reader sees the end
        struct timespec deadline;
        deadline_after(&deadline, 5000);
        pthread_mutex_lock(&g.mu);
        while (!g.dead) {
            if (pthread_cond_timedwait(&g.cv, &g.mu, &deadline) == ETIMEDOUT) break;
        }
        pthread_mutex_unlock(&g.mu);
        shutdown(g.fd, SHUT_RDWR);
    }
    if (g.reader) pthread_join(g.reader, NULL);
    pthread_mutex_lock(&g.mu);
    pthread_cond_broadcast(&g.callback_cv);
    pthread_mutex_unlock(&g.mu);
    if (g.callback_thread) pthread_join(g.callback_thread, NULL);
    if (g.fd >= 0) close(g.fd);
    g.fd = -1;
    g.reader = g.callback_thread = 0;
    g.open = false;
    g.dead = false;
    g.stopping = false;
}

/* See "the send buffer": AVF_GPU_COALESCE=BYTES (0 or off: a write per record), AVF_GPU_COALESCE_US=US (the flusher's delay), unless
 * nmb_remote_set_coalesce said otherwise. The buffer stays for the process (WRITE_PIECE bytes). */
static bool coalesce_set;
static void coalesce_setup(void) {
    if (!coalesce_set) {
        const char *v = getenv("AVF_GPU_COALESCE");
        g.coalesce = !v || !*v ? COALESCE_DEFAULT : !strcmp(v, "off") ? 0 : (uint32_t)strtoul(v, NULL, 0);
    }
    if (g.coalesce && g.coalesce < 512) g.coalesce = 512;
    if (g.coalesce > COALESCE_MOST) g.coalesce = COALESCE_MOST;
    g.coalesce_us = env_u32("AVF_GPU_COALESCE_US", COALESCE_US);
    if (g.coalesce_us < 100) g.coalesce_us = 100;
    if (!g.out_buf) g.out_buf = malloc(WRITE_PIECE);   // NULL: a write per record
}
void nmb_remote_set_coalesce(uint32_t bytes) {
    pthread_mutex_lock(&g.wmu);
    coalesce_set = true;
    g.coalesce = bytes == UINT32_MAX ? COALESCE_DEFAULT : bytes;
    if (g.coalesce && g.coalesce < 512) g.coalesce = 512;
    if (g.coalesce > COALESCE_MOST) g.coalesce = COALESCE_MOST;
    if (!g.coalesce && g.out_len) {   // off: what is buffered goes now
        const uint64_t t0 = mono_us();
        flush_locked(NULL, 0, NULL);
        g.counts.write_us += mono_us() - t0;
    }
    pthread_mutex_unlock(&g.wmu);
}
uint32_t nmb_remote_coalesce(void) {
    pthread_mutex_lock(&g.wmu);
    const uint32_t bytes = g.coalesce;
    pthread_mutex_unlock(&g.wmu);
    return bytes;
}

NmbDevice *nmb_device_open_with_worker_start(const char *loader, const char *cache, void (*worker_start)(void)) {
    (void)loader;   // the app opens its own driver and cache
    (void)cache;
    if (g.open) {
        set_error("nmb-remote: one device per process");
        return NULL;
    }
    if (!g.configured) memset(&g.cfg, 0, sizeof g.cfg);
    uint32_t port = g.cfg.port, last = g.cfg.port_last;
    if (!port) {   /* $AVF_GPU_PORT: PORT or FIRST-LAST */
        const char *v = getenv("AVF_GPU_PORT");
        char *end = NULL;
        port = v && *v ? (uint32_t)strtoul(v, &end, 0) : 0;
        last = port && end && *end == '-' ? (uint32_t)strtoul(end + 1, NULL, 0) : 0;
        if (!port) port = UG_DEFAULT_PORT;
    }
    uint32_t window = g.cfg.window == UINT32_MAX || !g.configured ? env_u32("AVF_GPU_WINDOW", UG_DEFAULT_WINDOW) : g.cfg.window;
    uint32_t chunk = g.cfg.chunk && g.cfg.chunk != UINT32_MAX ? g.cfg.chunk : UG_DEFAULT_CHUNK;
    if (window && chunk > window / 2) chunk = window / 2;
    if (getenv("AVF_GPU_VERBOSE")) g.cfg.verbose = true;
    trace_on = getenv("AVF_GPU_TRACE") != NULL;
#ifdef DDGPU_TCP
    fake_enobufs = env_u32("AVF_GPU_FAKE_ENOBUFS", 0);
    fake_credit = env_u32("AVF_GPU_FAKE_CREDIT", 0);
    fake_uncapped = env_u32("AVF_GPU_FAKE_CREDIT_UNCAPPED", 0) != 0;
    fake_lost_in = env_u32("AVF_GPU_FAKE_LOST_IN", 0);
#endif
    if (getenv("AVF_GPU_SYNC")) g.cfg.sync_creations = true;
    coalesce_setup();
    signal(SIGPIPE, SIG_IGN);
    int fd = accept_app(port, last, g.cfg.accept_timeout_ms);
    if (fd < 0) return NULL;
    memset(&g.counts, 0, sizeof g.counts);
    atomic_store(&g.last_received_us, 0);
    g.fd = fd;
    g.out_records = g.out_offset = g.in_records = g.in_offset = 0;   /* the HELLO below is record 0 */
    memset(g.sent, 0, sizeof g.sent);
    g.out_len = 0;   // see "the send buffer"
    g.out_flushed = 0;
    g.out_error = 0;
    g.flusher_stop = g.flusher_idle = false;
    g.in_stamped = false;
    memset(&g.in_last, 0, sizeof g.in_last);
    transport_setup();
    g.consumed = g.acked = 0;
    g.window = window;   // the reader acknowledges by what it asked for; the app may only use less
    g.ack_every = window / 2;
    const uint32_t ack_every = env_u32("AVF_GPU_ACK", 0);
    if (ack_every && ack_every < g.ack_every) g.ack_every = ack_every;
    g.idle_armed = false;   // a new socket: no receive timeout
    g.chunk = chunk;
    g.worker_start = worker_start;
    g.dead = g.stopping = false;
    g.open = true;
    if (pthread_create(&g.reader, NULL, reader_main, NULL) || pthread_create(&g.callback_thread, NULL, callback_main, NULL) ||
        (g.out_buf && pthread_create(&g.flusher, NULL, flusher_main, NULL))) {
        set_error("nmb-remote: threads: %s", strerror(errno));
        close_connection();
        return NULL;
    }
    struct ug_hello hello = {.magic = UG_MAGIC, .version = UG_VERSION, .window = window, .chunk = chunk};
    snprintf(hello.client, sizeof hello.client, "%s", getprogname());
    struct pending p;
    if (!call(UG_HELLO, 0, &hello, sizeof hello, NULL, 0, &g.hello, sizeof g.hello, &p)) {
        char reason[sizeof last_error];
        snprintf(reason, sizeof reason, "%s", last_error);
        close_connection();
        set_error("nmb-remote: the app did not open its GPU: %s", reason);
        return NULL;
    }
    if (p.length != sizeof g.hello || g.hello.magic != UG_MAGIC || g.hello.version != UG_VERSION) {
        close_connection();
        set_error("nmb-remote: the app speaks another protocol");
        return NULL;
    }
    g.hello.name[sizeof g.hello.name - 1] = g.hello.vendor[sizeof g.hello.vendor - 1] = g.hello.runtime[sizeof g.hello.runtime - 1] = 0;
    handoff_query();
    features_query();
    g.device.open = 1;
    return &g.device;
}

NmbDevice *nmb_device_open(const char *loader, const char *cache) { return nmb_device_open_with_worker_start(loader, cache, NULL); }

void nmb_device_release(NmbDevice *device) {
    if (device != &g.device || !g.open) return;
    close_connection();
    g.device.open = 0;
    pthread_mutex_lock(&g.mu);
    struct callback *left = g.callbacks;   // never run: their command buffers' connection is gone
    g.callbacks = g.callbacks_tail = NULL;
    pthread_mutex_unlock(&g.mu);
    for (struct callback *c = left, *next; c; c = next) {
        next = c->next;
        if (c->fn == buffer_free) buffer_free(c->context);   // but a no-copy buffer's pages go back to their owner, unlocked: its
        free(c);                                             // deallocator may call the bridge
    }
}

size_t nmb_device_name(const NmbDevice *device, char *out, size_t size) {
    (void)device;
    if (out && size) snprintf(out, size, "%s", g.hello.name);
    return strlen(g.hello.name);
}
size_t nmb_device_vendor_name(const NmbDevice *device, char *out, size_t size) {
    (void)device;
    if (out && size) snprintf(out, size, "%s", g.hello.vendor);
    return strlen(g.hello.vendor);
}
uint64_t nmb_device_max_buffer_length(const NmbDevice *device) {
    (void)device;
    return g.hello.max_buffer_length;
}
bool nmb_device_max_threads_per_threadgroup(const NmbDevice *device, uint64_t out[3]) {
    (void)device;
    memcpy(out, g.hello.max_threads, sizeof g.hello.max_threads);
    return g.open;
}
const char *nmb_runtime_build(void) { return g.hello.runtime[0] ? g.hello.runtime : "nmb-remote (not connected)"; }
uint32_t nmb_remote_port(void) { return g.open ? g.port : 0; }
const struct ug_hello_reply *nmb_remote_hello(const NmbDevice *device) {
    return (!device || device == &g.device) && g.open ? &g.hello : NULL;
}

/* ---- device answers ---- */

/* The device queries the runtime answers by selector (nmb_device_answer_selector, nmb_device_answer): the frontend installs them as
 * methods of its device class when it opens the device, supportsFamily: among them. Without them QuartzCore's Metal context reached the
 * base class's supportsFamily:, which reads Apple tables this device has not got (a crash in the Mac host test's census). The app sends
 * the list once, with the answer of every selector that takes no argument; one with an argument asks the app once per argument (the
 * frontend keeps each answer). An app without these records refuses them: no answers, as before. */
struct answer { char *selector; uint32_t kind, answered; uint64_t value; };
static struct {
    pthread_mutex_t mu;
    bool fetched;                   /* the list is final: read without the lock afterwards */
    uint32_t count;
    struct answer *list;
} answers = {PTHREAD_MUTEX_INITIALIZER, false, 0, NULL};

/* AVF_GPU_FRAMEBUFFER_FETCH=0 (or 1): the answer to isFramebufferReadSupported, here instead of the app's; -1 without it. The answer
 * is what sets QuartzCore's fc_framebuffer_fetch: with yes its fixed-function fragment shaders read the attachment and blend
 * themselves, with no the pipeline blends. The app's libnmb says yes (the Mali orders color input attachments in rasterization
 * order); this is the A/B of the two on the tablet (WS1 part 2, gpu-app-renderer.md). The frontend asks only what the list names,
 * so the list gets the selector where the app's lacks it. */
static const char *const FRAMEBUFFER_READ = "isFramebufferReadSupported";
static int framebuffer_fetch_override(void) {
    const char *v = getenv("AVF_GPU_FRAMEBUFFER_FETCH");
    return v && *v ? strtoul(v, NULL, 0) != 0 : -1;
}
static void add_framebuffer_read_locked(void) {
    const int fetch = framebuffer_fetch_override();
    if (fetch < 0) return;
    for (uint32_t i = 0; i < answers.count; i++)
        if (!strcmp(answers.list[i].selector, FRAMEBUFFER_READ)) return;
    struct answer *list = realloc(answers.list, (answers.count + 1) * sizeof *list);
    char *selector = strdup(FRAMEBUFFER_READ);
    if (!list || !selector) {
        free(selector);
        if (list) answers.list = list;
        return;
    }
    list[answers.count++] = (struct answer){selector, NMB_ANSWER_FLAG, 1, (uint64_t)fetch};
    answers.list = list;
}

static bool fetch_answers(void) {
    pthread_mutex_lock(&answers.mu);
    if (!answers.fetched) {
        struct pending p;
        if (call(UG_DEVICE_ANSWERS, 0, NULL, 0, NULL, 0, NULL, 0, &p)) {
            const char *data = p.owned;
            uint32_t count = 0, n = 0;
            if (data && p.length >= 4) memcpy(&count, data, 4);
            struct answer *list = count ? calloc(count, sizeof *list) : NULL;
            size_t at = 4;
            while (list && n < count && at + sizeof(struct ug_answer) < p.length) {
                struct ug_answer a;
                memcpy(&a, data + at, sizeof a);
                at += sizeof a;
                size_t length = strnlen(data + at, p.length - at);
                char *selector = strndup(data + at, length);
                if (!selector) break;
                list[n++] = (struct answer){selector, a.kind, a.answered, a.value};
                at += length + 1;
            }
            answers.list = list;
            answers.count = n;
            answers.fetched = true;
            free(p.owned);
        } else if (g.open && !g.dead) {
            answers.fetched = true;     // the app refused: an older app, no answers
        }
        if (answers.fetched) add_framebuffer_read_locked();
    }
    bool fetched = answers.fetched;
    pthread_mutex_unlock(&answers.mu);
    return fetched;
}

const char *nmb_device_answer_selector(size_t index, uint32_t *kind) {
    if (!fetch_answers() || index >= answers.count) return NULL;
    if (kind) *kind = answers.list[index].kind;
    return answers.list[index].selector;
}
bool nmb_device_answer(const NmbDevice *device, const char *selector, uint64_t arg, uint64_t *out) {
    (void)device;
    if (!selector || !out) {
        set_error("nmb-remote: no selector or answer");
        return false;
    }
    const int fetch = strcmp(selector, FRAMEBUFFER_READ) ? -1 : framebuffer_fetch_override();
    if (fetch >= 0) {
        *out = (uint64_t)fetch;
        return true;
    }
    if (fetch_answers()) {
        for (uint32_t i = 0; i < answers.count; i++) {
            const struct answer *a = &answers.list[i];
            if (a->answered && (a->kind == NMB_ANSWER_COUNT || a->kind == NMB_ANSWER_FLAG) && !strcmp(a->selector, selector)) {
                *out = a->value;
                return true;
            }
        }
    }
    uint64_t value = 0;
    struct pending p;
    if (!call(UG_DEVICE_ANSWER, 0, &arg, sizeof arg, selector, strlen(selector) + 1, &value, sizeof value, &p)) return false;
    *out = value;
    return true;
}

/* ---- buffers ---- */

static bool host_visible(uint64_t options) {
    uint64_t storage = (options >> 4) & 0xf;   // MTLStorageMode: 0 shared, 1 managed, 2 private, 3 memoryless
    return storage == 0 || storage == 1;
}

/* A buffer, with bytes or zeroed; wrap: its contents are those bytes (a no-copy buffer), else a copy of ours. */
static NmbBuffer *buffer_make(uint64_t length, uint64_t options, const void *bytes, bool wrap) {
    if (!connected()) return NULL;
    if (!length || length > g.hello.max_buffer_length) {
        set_error("nmb-remote: buffer length %" PRIu64 " (the device's limit is %" PRIu64 ")", length, g.hello.max_buffer_length);
        return NULL;
    }
    NmbBuffer *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->o = (struct obj){new_id(), K_BUFFER, 1};
    b->length = length;
    b->options = options;
    b->wrapped = wrap;
    b->holds = 1;
    b->group = -1;
    if (host_visible(options)) {
        if ((!wrap && posix_memalign((void **)&b->contents, 16384, length)) || posix_memalign((void **)&b->shadow, 16384, length)) {
            if (!wrap) free(b->contents);
            free(b);
            set_error("nmb-remote: no memory for a %" PRIu64 "-byte buffer", length);
            return NULL;
        }
        if (wrap) b->contents = (uint8_t *)bytes;
        else if (bytes) memcpy(b->contents, bytes, length);
        else memset(b->contents, 0, length);
        memcpy(b->shadow, b->contents, length);
    }
    /* The bytes go with the creation up to 64 MiB; a larger buffer is made empty and written in pieces. */
    const uint64_t piece = 64u << 20;
    struct ug_buffer_new w = {length, options, bytes && length <= piece, 0};
    bool ok = create(UG_BUFFER_NEW, b->o.id, &w, sizeof w, w.has_bytes ? bytes : NULL, w.has_bytes ? length : 0);
    for (uint64_t at = 0; ok && bytes && !w.has_bytes && at < length; at += piece) {
        struct ug_buffer_write part = {at, length - at < piece ? length - at : piece};
        ok = send_record(UG_BUFFER_WRITE, 0, b->o.id, &part, sizeof part, (const uint8_t *)bytes + at, part.length);
    }
    if (!ok) {
        if (!wrap) free(b->contents);
        free(b->shadow);
        free(b);
        return NULL;
    }
    table_put(&b->o);
    if (wrap) {
        atomic_fetch_add(&g.no_copy_buffers, 1);
        atomic_fetch_add(&g.no_copy_bytes, length);
    }
    return b;
}

NmbBuffer *nmb_buffer_new(NmbDevice *device, uint64_t length, uint64_t options, const void *bytes) {
    (void)device;
    return buffer_make(length, options, bytes, false);
}

/* No-copy buffers (newBufferWithBytesNoCopy:, and the frontend's IOSurface imports). There is no shared memory, so this is a shared
 * buffer whose contents are the caller's pages: the commit sends the pages that changed since the app last had them, and the app's
 * write-back lands in them, as for any shared buffer. The caller keeps the pages until release runs: after its own release and after
 * every committed command buffer that named the buffer has finished (its write-backs in). */
static void buffer_free(void *context) {
    NmbBuffer *b = context;
    if (b->wrapped) {
        atomic_fetch_sub(&g.no_copy_buffers, 1);
        atomic_fetch_sub(&g.no_copy_bytes, b->length);
    }
    if (b->surface && b->group >= 0) {
        pthread_mutex_lock(&g.mu);
        g.groups[b->group].s.alive--;
        g.groups[b->group].s.alive_bytes -= b->length;
        pthread_mutex_unlock(&g.mu);
    }
    if (b->handoff_stamped && g.cfg.read_stamp && g.cfg.stamp_surface) {   // see "surface hand-off": before the surface goes
        struct nmb_remote_stamp have, none;
        memset(&none, 0, sizeof none);
        if (g.cfg.read_stamp(b->surface_context, &have) && have.magic == NMB_REMOTE_STAMP_MAGIC && have.token == g.handoff_token &&
            have.session == (uint32_t)g.hello.session && have.buffer == b->o.id)
            g.cfg.stamp_surface(b->surface_context, &none);
    }
    if (b->release) b->release(b->context, b->contents, b->length);
    if (!b->wrapped) free(b->contents);
    free(b->shadow);
    free(b);
}
/* Under g.mu: one hold less; at none, out of the table, and freed on the callback thread (the release may be anyone's code). */
static void buffer_unhold_locked(NmbBuffer *b) {
    if (--b->holds > 0) return;
    table_drop_locked(b->o.id);
    queue_callback_locked(buffer_free, b);
}
NmbBuffer *nmb_buffer_new_no_copy_releasing(NmbDevice *device, void *pointer, uint64_t length, uint64_t options,
                                            void (*release)(void *context, void *pointer, uint64_t length), void *context) {
    (void)device;
    if (!pointer || !host_visible(options)) {
        set_error("nmb-remote: a no-copy buffer needs memory and shared or managed storage");
        return NULL;
    }
    NmbBuffer *b = buffer_make(length, options, pointer, true);
    if (!b) return NULL;
    b->release = release;
    b->context = context;
    return b;
}
NmbBuffer *nmb_buffer_new_no_copy(NmbDevice *device, void *pointer, uint64_t length, uint64_t options) {
    return nmb_buffer_new_no_copy_releasing(device, pointer, length, options, NULL, NULL);
}

void nmb_buffer_release(NmbBuffer *b) {
    if (!b) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, b->o.id, NULL, 0, NULL, 0);
    pthread_mutex_lock(&g.mu);
    if (b->holds > 1) {   // a command buffer or a texture still names it: the last one to finish frees it
        b->holds--;
        pthread_mutex_unlock(&g.mu);
        return;
    }
    table_drop_locked(b->o.id);
    pthread_mutex_unlock(&g.mu);
    buffer_free(b);
}
void *nmb_buffer_contents(const NmbBuffer *b) { return b ? b->contents : NULL; }
uint64_t nmb_buffer_length(const NmbBuffer *b) { return b ? b->length : 0; }

/* gp50 (task 13), under g.mu: a stamp about to be handed over (b->handed still the one before). Its first hand-off is a frame's: its
 * age now, and the frames of this surface handed over nowhere (in this process) since the last one it took. */
static void handoff_frame_locked(const NmbBuffer *b, const struct nmb_remote_stamp *st) {
    const struct nmb_remote_stamp *was = &b->handed;
    const bool same = was->magic == st->magic && was->session == st->session && was->token == st->token && was->buffer == st->buffer;
    if (same && was->generation == st->generation && was->stamped_us == st->stamped_us) return;   // the frame's again (more runs)
    if (same && st->generation > was->generation + 1) g.counts.handoff_skipped += st->generation - was->generation - 1;
    g.counts.handoff_frames++;
    const uint32_t age = (uint32_t)mono_us() - st->stamped_us;
    if (!st->stamped_us || age > 1000000u) {
        g.counts.handoff_stale++;
        return;
    }
    g.counts.handoff_age_us += age;
    if (age > g.counts.handoff_age_worst_us) g.counts.handoff_age_worst_us = age;
}
/* Sends the pages that differ from what the app has; under g.mu. An import of all of a surface's pages whose stamp fits hands them
 * over in the app instead (see "surface hand-off"); after a refused hand-off all of its pages go. */
static bool sync_buffer_locked(NmbBuffer *b) {
    if (!b->contents) return true;
    const uint64_t page = 4096, most = 32u << 20;
    const bool all = b->handoff_resend;
    b->handoff_resend = false;
    if (b->handoff_named) b->handoff_bad = false;   // the caller's bytes go below: the next write-back's stamp may stand again
    int handoff = b->handoff_whole && g.handoff_token && !all ? -1 : 0;   // -1: the stamp not read yet
    struct nmb_remote_stamp st;
    uint64_t at = 0;
    while (at < b->length) {
        uint64_t n = b->length - at < page ? b->length - at : page;
        if (!all && !memcmp(b->contents + at, b->shadow + at, n)) {
            at += n;
            continue;
        }
        uint64_t start = at;
        do {
            at += n;
            n = b->length - at < page ? b->length - at : page;
        } while (at < b->length && at - start < most && (all || memcmp(b->contents + at, b->shadow + at, n)));
        uint64_t length = at - start;
        memcpy(b->shadow + start, b->contents + start, length);
        if (handoff < 0 && (handoff = handoff_stamp_fits(b, &st)) > 0) handoff_frame_locked(b, &st);   // gp50
        if (handoff > 0) {
            struct ug_handoff ho = {start, length, g.handoff_token, ug_handoff_hash(b->shadow + start, length), b->surface_id,
                                    st.session, st.buffer, 0};
            if (!send_record(UG_BUFFER_HANDOFF, 0, b->o.id, &ho, sizeof ho, NULL, 0)) return false;
            b->handed = st;
            g.counts.handoffs++;
            g.counts.handoff_bytes += length;
            continue;
        }
        if (b->handoff_whole && g.handoff_token) {
            g.counts.handoff_declined++;
            g.counts.handoff_declined_bytes += length;
        }
        struct ug_buffer_write w = {start, length};
        if (!send_record(UG_BUFFER_WRITE, 0, b->o.id, &w, sizeof w, b->contents + start, length)) return false;
        g.counts.buffer_writes++;
        g.counts.buffer_write_bytes += length;
    }
    return true;
}

bool nmb_remote_buffer_read(NmbBuffer *b, uint64_t offset, uint64_t length, void *out) {
    if (!b || offset > b->length || length > b->length - offset) {
        set_error("nmb-remote: buffer range");
        return false;
    }
    struct ug_range r = {offset, length};
    struct pending p;
    if (!call(UG_BUFFER_READ, b->o.id, &r, sizeof r, NULL, 0, out, length, &p)) return false;
    if (p.length != length) {
        set_error("nmb-remote: %zu of %" PRIu64 " bytes came back", p.length, length);
        return false;
    }
    return true;
}

/* ---- extended range (WS1 part 8) ----
 * libnmb makes no texture in Apple's extended-range formats, BGRA10_XR (552), BGRA10_XR_sRGB (553), BGR10_XR (554) and BGR10_XR_sRGB
 * (555), and the two-plane RGB10A8_2P_XR10 (550) and RGB10A8_2P_XR10_sRGB (551) (WS1 part 10: gp23 boot F made a 1280x800 one after a
 * banner, then two pipelines into it were refused and QuartzCore aborted), and translates no pipeline that renders into one (its
 * runtime refuses the shader-side emulation its translator has for them). QuartzCore renders in-window glass into one (gp18: a 586x488 BGR10_XR target behind a restored TextEdit window), and a
 * pipeline refused there is a nil one, which QuartzCore aborts on. So a texture made in one of them (nmb_texture_new, and views of it
 * in one of them) is made in the app as RGBA16Float (115), which holds the whole range (-0.752941 to 1.250980) with more precision,
 * and a render pipeline's colour attachment in one of them goes as RGBA16Float too. Shaders see the same values: Metal gives a shader
 * an XR texel as the float it encodes, an sRGB twin's decoded, so the stand-in holds the decoded (linear) value, and a render target
 * blends those values in both. The guest keeps the format asked for (nmb_texture_describe answers it), and so does the frontend.
 *
 * What differs:
 * - The two-plane formats keep alpha in a plane of bytes of their own (unorm8, 0 to 1); the stand-in keeps it as a half, unclamped and
 *   not rounded to 8 bits. Metal's CPU copies and blits of them move only the colour plane (measured on a Mac's Metal: getBytes,
 *   replaceRegion and a blit to a buffer each move 4 bytes a texel, BGR10_XR's word with its top two bits 0 where the GPU wrote it), so
 *   a replace here leaves the stand-in's alpha as it was (it reads the region back first) and the top two bits come back 0 whatever a
 *   replace wrote there (Metal keeps them).
 * - BGR10_XR has no alpha: Metal samples it as 1, and blending reads the destination's as 1. Here a pipeline writes no alpha into such
 *   an attachment (its write mask loses alpha) and its destination-alpha blend factors become their values at 1; a render pass clears
 *   its alpha to 1, and one that does not care about its contents clears it (to 0, 0, 0, 1). So a shader samples alpha 1, except
 *   from a texture that a pass loads before anything cleared or wrote it (whose contents are undefined in Metal too).
 * - A pass stores its values unclamped to the range.
 * - The CPU sees Metal's bytes: nmb_texture_replace and nmb_texture_get_bytes convert between the format's layout and RGBA16Float, and
 *   nmb_remote_texture_hash hashes the converted bytes here. The layouts, as a Mac's Metal stores them (WS1 part 8 measured them):
 *   q = round(v * 510 + 384), clamped to 0-1023; BGRA10_XR four 16-bit words B, G, R, A with q in their top 10 bits (alpha extended
 *   too); BGR10_XR one 32-bit word, B in bits 0-9, G 10-19, R 20-29, the top two set; the sRGB twins encode R, G and B with sRGB's
 *   curve, extended to negative values by symmetry (alpha stays linear).
 * - A GPU copy between such a texture and a buffer (its bytes would need converting on the GPU) or a texture held otherwise is refused
 *   here, which fails the frontend's command buffer.
 * - A texture over a buffer's bytes in BGRA10_XR, BGR10_XR or their sRGB twins (gp42: a CAMetalLayer's drawables in an app, whose
 *   IOSurfaces are 'w40a' and 'w30r', and WindowServer's imports of them as BGRA10_XR and BGR10_XR) goes to the app as it is (xr_over):
 *   the app makes an RGBA16Float stand-in over a buffer of its own and converts the buffer's bytes into it before a command buffer that
 *   uses it runs and back after one that may have written it, before the write-back (ddgpu.c, "extended range over a buffer"). So
 *   the bytes are Metal's wherever the guest or the write-back sees them, and the CPU copies of such a texture are a texture over a
 *   buffer's (no conversion here). Here it counts as held as RGBA16Float for render passes, views and GPU copies. One in a two-plane
 *   format is refused by the app, as before.
 * - A view in another format of such a texture, or in one of these formats of a texture that is not one, goes on as it is; a view
 *   that switches between a format and its sRGB twin reads the values without the conversion between them.
 * nmb_remote_counts counts each case (xr_*). */
/* The formats, the layouts and the conversions are in ../ddgpu-xr.h (shared with the app, gp42). */
static void xr_count(uint64_t *counter) {
    pthread_mutex_lock(&g.mu);
    (*counter)++;
    pthread_mutex_unlock(&g.mu);
}
/* The app holds its texels as RGBA16Float: one made in such a format (xr) or one over a buffer's bytes in one (xr_over). */
static bool xr_held(const NmbTexture *t) { return t && (t->xr || t->xr_over); }
/* A CPU copy's region of an extended-range texture: its texel count in *n (0: nothing to copy), false (with the error) for a region
 * the caller's bytes do not hold or one too big for a record as RGBA16Float. */
static bool xr_region(const NmbTexture *t, const uint64_t region[6], uint64_t bytes_per_row, uint64_t bytes_per_image, uint64_t length,
                      uint64_t *n) {
    const uint64_t w = region[3], h = region[4], d = region[5], texel = ug_xr_texel(t->desc.format);
    *n = 0;
    if (!w || !h || !d) return true;
    if (w > 65536 || h > 65536 || d > 65536 || w * h * d > (UG_MAX_RECORD - 4096) / 8) {
        set_error("nmb-remote: an extended-range copy of %" PRIu64 "x%" PRIu64 "x%" PRIu64 " texels is too big", w, h, d);
        return false;
    }
    if (bytes_per_row < w * texel || (d > 1 && bytes_per_image < h * bytes_per_row) ||
        length < (d - 1) * bytes_per_image + (h - 1) * bytes_per_row + w * texel) {
        set_error("nmb-remote: an extended-range copy's bytes (rows %" PRIu64 ", images %" PRIu64 ", length %" PRIu64 ") do not hold "
                  "%" PRIu64 "x%" PRIu64 "x%" PRIu64 " texels of format %" PRIu64, bytes_per_row, bytes_per_image, length, w, h, d,
                  t->desc.format);
        return false;
    }
    *n = w * h * d;
    return true;
}

/* ---- textures ---- */

NmbTexture *nmb_texture_new(NmbDevice *device, const struct NmbTextureDescriptor *desc) {
    (void)device;
    if (!connected()) return NULL;
    NmbTexture *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->o = (struct obj){new_id(), K_TEXTURE, 1};
    t->desc = *desc;
    struct NmbTextureDescriptor wire = *desc;
    if (ug_xr_format(desc->format)) {   // see "extended range"
        wire.format = UG_FMT_RGBA16F;
        t->xr = true;
    }
    if (!create(UG_TEXTURE_NEW, t->o.id, &wire, sizeof wire, NULL, 0)) {
        free(t);
        return NULL;
    }
    if (t->xr) xr_count(&g.counts.xr_textures);
    return t;
}
void nmb_texture_release(NmbTexture *t) {
    if (!t) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, t->o.id, NULL, 0, NULL, 0);
    if (t->backing) {
        pthread_mutex_lock(&g.mu);
        buffer_unhold_locked(t->backing);
        pthread_mutex_unlock(&g.mu);
    }
    free(t);
}
void nmb_texture_describe(const NmbTexture *t, struct NmbTextureDescriptor *out) { *out = t->desc; }

/* Textures over a buffer's bytes: newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage: (QuartzCore's renderer asks for
 * one; WS1 part 3's census on the tablet) and newTextureWithDescriptor:offset:bytesPerRow:, which the frontend also uses for an
 * IOSurface without planes. The app makes the texture over its copy of the buffer, so its bytes travel as the buffer's pages do: a
 * command buffer that names the texture names the buffer (texture_track), whose commit sends the pages the guest changed and whose
 * write-back brings back what the GPU wrote; reading the texture sends them first, and nmb_texture_replace waits for the app to send
 * back the pages it changed, as Metal's CPU copy is done when it returns. The texture holds the buffer: one released before its
 * textures stays until the last of them goes. */
static NmbTexture *texture_on_buffer(NmbBuffer *b, const struct NmbTextureDescriptor *desc, uint32_t kind, uint64_t offset,
                                     uint64_t bytes_per_row, uint64_t bytes_per_image) {
    if (!connected()) return NULL;
    if (!b || !desc || offset >= b->length) {
        set_error("nmb-remote: a texture over %s", !b ? "no buffer" : !desc ? "no descriptor" : "an offset past its buffer");
        return NULL;
    }
    // The bridge's own refusal (NativeMetalObjects.rs), here so that the frontend sees it at the call, as it does with libnmb.
    if (kind == UG_ON_BUFFER_LINEAR && desc->depth > 1 && bytes_per_image != bytes_per_row * desc->height) {
        set_error("upstream runtime-v2 has no padded 3D texture-over-buffer layout");
        return NULL;
    }
    NmbTexture *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->o = (struct obj){new_id(), K_TEXTURE, 1};
    t->desc = *desc;
    t->xr_over = ug_xr_format(desc->format) && !ug_xr_planes(desc->format);   // see "extended range"
    struct ug_texture_on_buffer w = {b->o.id, kind, offset, bytes_per_row, bytes_per_image, {0}};
    memcpy(w.desc, desc, sizeof w.desc);
    if (!create(UG_TEXTURE_BUFFER_NEW, t->o.id, &w, sizeof w, NULL, 0)) {
        free(t);
        return NULL;
    }
    pthread_mutex_lock(&g.mu);
    b->holds++;
    b->texture_format = (uint32_t)desc->format;
    b->texture_kind = kind;
    b->texture_width = (uint32_t)desc->width;
    b->texture_height = (uint32_t)desc->height;
    b->texture_row = bytes_per_row;
    pthread_mutex_unlock(&g.mu);
    t->backing = b;
    if (t->xr_over) xr_count(&g.counts.xr_over);
    return t;
}
NmbTexture *nmb_texture_new_linear(NmbBuffer *b, const struct NmbTextureDescriptor *desc, uint64_t offset, uint64_t bytes_per_row,
                                   uint64_t bytes_per_image) {
    return texture_on_buffer(b, desc, UG_ON_BUFFER_LINEAR, offset, bytes_per_row, bytes_per_image);
}
NmbTexture *nmb_texture_new_on_buffer(NmbBuffer *b, const struct NmbTextureDescriptor *desc, uint64_t offset, uint64_t bytes_per_row,
                                      bool iosurface) {
    return texture_on_buffer(b, desc, iosurface ? UG_ON_BUFFER_SURFACE : UG_ON_BUFFER, offset, bytes_per_row, 0);
}
/* ---- video frames (gp47) ----
 * QuartzCore draws a video frame (a decoder's CVPixelBuffer: a two-plane IOSurface, '420v' or '420f' with 8-bit codes, 'x420' or
 * 'xf20' with 10-bit codes in 16-bit words) through one texture over plane 0 in a YCbCr pixel format, 500 (8-bit 4:2:0) or 505
 * (10-bit 4:2:0), ShaderRead, the surface's size, made anew for every frame (task 8's experiment on a Mac's GPU and on this device
 * alike); the decoder recycles a few surfaces, and the frontend's import of each, a shared buffer over all of its pages, stays. The
 * bridge (NativeMetalYCbCr.rs) converts such a texture on the GPU into an RGBA image of its own when it is made, and again at a use
 * after the surface's seed moved. Before gp47 the guest had no nmb_texture_new_on_surface (a stub): every frame was refused (gp45d:
 * 2656 "texture over surface refused" lines in WindowServer's console during a YouTube video) and the video stayed white. Now:
 * - YCbCr 500 and 505 over plane 0 go as UG_TEXTURE_SURFACE_NEW, the app making the bridge's texture over its copy of the buffer.
 *   The guest sends the import's changed pages (sync_buffer_locked) before that record, and before a bind of the texture (a
 *   shader's, use_resource, a blit from it) when the surface's seed moved since it last sent them, so the app's conversion reads this
 *   frame's bytes. In the app the texture's seed is the count of the guest's writes into that buffer (ddgpu.c, "video frames").
 * - A texture over one plane in R8Unorm or RG8Unorm (8-bit codes) or R16Unorm or RG16Unorm (16-bit words) is a texture over the
 *   buffer's rows, as nmb_texture_new_on_buffer's: its texels are the plane's codes.
 * - The rest is refused here, with a line that says what it was (the frontend logs it as "texture over surface refused"), and so is
 *   a YCbCr texture when the app converts none (an app before gp47, or ycbcr=0 in its ddgpu-trace.txt).
 * The cost: each frame's surface travels whole when the decoder rewrote it (a 1280x720 '420v' frame 1.3 MiB, 1920x1080 3 MiB). */
static bool ycbcr_surface_format(uint64_t format, uint32_t pixel_format) {
    switch (pixel_format) {
    case 0x34323076: case 0x34323066: return format == 500;   // '420v', '420f'
    case 0x78343230: case 0x78663230: return format == 505;   // 'x420', 'xf20'
    default: return false;
    }
}
static uint64_t plane_texel_bytes(uint64_t format) {
    switch (format) {
    case 10: return 1;   // R8Unorm
    case 30: case 20: return 2;   // RG8Unorm, R16Unorm
    case 60: return 4;   // RG16Unorm
    default: return 0;
    }
}
static bool plane_fits(const NmbBuffer *b, uint64_t offset, uint64_t row, uint64_t rows, uint64_t used) {
    return rows && used && row >= used && offset <= b->length && (rows - 1) <= (b->length - offset - used) / row &&
           used <= b->length - offset;
}
static NmbTexture *surface_refused(const char *format, ...) __attribute__((format(printf, 1, 2)));
static NmbTexture *surface_refused(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    char text[sizeof last_error];
    vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    set_error("%s", text);
    pthread_mutex_lock(&g.mu);
    g.counts.surface_refused++;
    pthread_mutex_unlock(&g.mu);
    return NULL;
}
#define FOURCC(f) (char)((f) >> 24), (char)((f) >> 16), (char)((f) >> 8), (char)(f)
NmbTexture *nmb_texture_new_on_surface(NmbDevice *device, NmbBuffer *b, const struct NmbTextureDescriptor *desc, uint64_t offset,
                                       uint64_t bytes_per_row, uint32_t pixel_format, uint64_t plane, uint64_t width, uint64_t height,
                                       uint64_t chroma_offset, uint64_t chroma_bytes_per_row, uint32_t ycbcr_matrix,
                                       NmbSurfaceSeedFn surface_seed, const void *surface_context) {
    (void)device;
    if (!connected()) return NULL;
    if (!b || !desc || !b->contents) return surface_refused("nmb-remote: a texture over a surface's plane without %s", !b ? "a buffer" :
                                                            !desc ? "a descriptor" : "the surface's bytes");
    const bool plain2d = desc->type == 2 && desc->width && desc->height && desc->depth <= 1 && desc->levels <= 1 &&
                         desc->array_length <= 1 && desc->samples <= 1;
    const uint64_t texel = plane_texel_bytes(desc->format);
    if (texel) {   // a plane's codes as they are
        if (!plain2d || !plane_fits(b, offset, bytes_per_row, desc->height, desc->width * texel))
            return surface_refused("nmb-remote: a texture in format %" PRIu64 " (%" PRIu64 "x%" PRIu64 ", type %" PRIu64 ") over plane %"
                                   PRIu64 " of a '%c%c%c%c' %" PRIu64 "x%" PRIu64 " surface (at %" PRIu64 ", rows %" PRIu64 ") does not fit "
                                   "its %" PRIu64 "-byte import", desc->format, desc->width, desc->height, desc->type, plane,
                                   FOURCC(pixel_format), width, height, offset, bytes_per_row, b->length);
        NmbTexture *t = texture_on_buffer(b, desc, UG_ON_BUFFER, offset, bytes_per_row, 0);
        if (t) {
            pthread_mutex_lock(&g.mu);
            g.counts.plane_textures++;
            pthread_mutex_unlock(&g.mu);
        }
        return t;
    }
    if (desc->format != 500 && desc->format != 505)
        return surface_refused("nmb-remote: a texture in format %" PRIu64 " over plane %" PRIu64 " of a '%c%c%c%c' surface is not forwarded "
                               "(gp47: YCbCr 500 and 505 over plane 0, and R8, RG8, R16 or RG16 over a plane)", desc->format, plane,
                               FOURCC(pixel_format));
    if (!(g.features & UG_FEATURE_YCBCR_SURFACE))
        return surface_refused(g.cfg.no_video ? "nmb-remote: video frames are off here (AVF_GPU_VIDEO or /var/db/AVFRemoteMetal.video): "
                                                "format %" PRIu64 " over '%c%c%c%c'"
                                              : "nmb-remote: the app converts no YCbCr surface (an app before gp47, or ycbcr=0 in its "
                                                "ddgpu-trace.txt): format %" PRIu64 " over '%c%c%c%c'",
                               desc->format, FOURCC(pixel_format));
    const uint64_t code = desc->format == 505 ? 2 : 1;   // bytes a code
    const uint64_t chroma_w = (desc->width + 1) / 2, chroma_h = (desc->height + 1) / 2;
    if (!ycbcr_surface_format(desc->format, pixel_format) || plane != 0 || !plain2d || !chroma_bytes_per_row ||
        !plane_fits(b, offset, bytes_per_row, desc->height, desc->width * code) ||
        !plane_fits(b, chroma_offset, chroma_bytes_per_row, chroma_h, chroma_w * 2 * code))
        return surface_refused("nmb-remote: a YCbCr texture in format %" PRIu64 " (%" PRIu64 "x%" PRIu64 ", type %" PRIu64 ", levels %"
                               PRIu64 ") over plane %" PRIu64 " of a '%c%c%c%c' %" PRIu64 "x%" PRIu64 " surface (luma at %" PRIu64 ", rows %"
                               PRIu64 "; chroma at %" PRIu64 ", rows %" PRIu64 "; import %" PRIu64 " bytes) is not converted (gp47: 500 "
                               "over '420v' or '420f', 505 over 'x420' or 'xf20', plane 0, 2D, one level, both planes in the import)",
                               desc->format, desc->width, desc->height, desc->type, desc->levels, plane, FOURCC(pixel_format), width,
                               height, offset, bytes_per_row, chroma_offset, chroma_bytes_per_row, b->length);
    NmbTexture *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->o = (struct obj){new_id(), K_TEXTURE, 1};
    t->desc = *desc;
    t->ycbcr = true;
    t->seed_fn = surface_context ? surface_seed : NULL;
    t->seed_context = surface_context;
    struct ug_texture_on_surface w = {b->o.id, pixel_format, offset, bytes_per_row, plane, width, height, chroma_offset,
                                      chroma_bytes_per_row, ycbcr_matrix, 0, {0}};
    memcpy(w.desc, desc, sizeof w.desc);
    // This frame's bytes before the record that converts them; the seed read before the pages, so a write after it moves it.
    const uint32_t seed = t->seed_fn ? t->seed_fn(t->seed_context) : 0;
    pthread_mutex_lock(&g.mu);
    const uint64_t records = g.counts.buffer_writes + g.counts.handoffs;
    bool ok = sync_buffer_locked(b);
    bool same = false, first = false, again = false;
    const void *surface = b->surface_context;   // under g.mu: set there once (nmb_buffer_set_surface_seed_source)
    if (ok) {
        b->holds++;   // before the record: the texture holds the buffer from here
        b->texture_format = (uint32_t)desc->format;
        b->texture_kind = 3;
        b->texture_width = (uint32_t)desc->width;
        b->texture_height = (uint32_t)desc->height;
        b->texture_row = bytes_per_row;
        g.counts.ycbcr_textures++;
        same = g.counts.buffer_writes + g.counts.handoffs == records;
        first = !b->ycbcr_made++;
        g.counts.ycbcr_same += same;
        g.counts.ycbcr_first += first;
    }
    pthread_mutex_unlock(&g.mu);
    /* gp49: an import of a surface this process imported before (its import went while it lived on: a paused video's frame after
     * memory pressure, or after only the import held it for a while), marked on the surface (the configuration's mark_imported) */
    if (ok && first && g.cfg.mark_imported && surface) {
        again = g.cfg.mark_imported(surface);
        if (again) {
            pthread_mutex_lock(&g.mu);
            g.counts.ycbcr_reimported++;
            pthread_mutex_unlock(&g.mu);
        }
    }
    if (!ok || !create(UG_TEXTURE_SURFACE_NEW, t->o.id, &w, sizeof w, NULL, 0)) {
        if (ok) {
            pthread_mutex_lock(&g.mu);
            buffer_unhold_locked(b);
            pthread_mutex_unlock(&g.mu);
        }
        free(t);
        return NULL;
    }
    t->backing = b;
    t->sent_seed = seed;
    t->seed_sent = true;
    static _Atomic unsigned said, said_again;
    if (atomic_fetch_add(&said, 1) < 4 || (again && atomic_fetch_add(&said_again, 1) < 4))
        fprintf(stderr, "nmb-remote: video frame: texture %u in format %" PRIu64 " over '%c%c%c%c' %" PRIu64 "x%" PRIu64 " (buffer %u, %"
                PRIu64 " bytes; luma at %" PRIu64 " rows %" PRIu64 ", chroma at %" PRIu64 " rows %" PRIu64 ", matrix %u, seed %u; surface %u, "
                "%s; %s), converted in the app\n", t->o.id, desc->format, FOURCC(pixel_format), width, height, b->o.id, b->length, offset,
                bytes_per_row, chroma_offset, chroma_bytes_per_row, ycbcr_matrix, seed, b->surface_id,
                again ? "imported again" : first ? "a new import" : "the import's next frame",
                same ? "no page sent: the app had these bytes" : "its changed pages sent first");
    return t;
}
/* Before a bind of a YCbCr texture (see "video frames"): the buffer's pages, when the surface's seed moved since they last went for
 * it (always, without a seed reader). Before the bind's record, so the app's conversion at the bind reads them. */
static bool ycbcr_sync(NmbTexture *t) {
    if (!t || !t->ycbcr || !t->backing) return true;
    const uint32_t seed = t->seed_fn ? t->seed_fn(t->seed_context) : 0;
    pthread_mutex_lock(&g.mu);
    bool ok = true;
    if (!t->seed_fn || !t->seed_sent || seed != t->sent_seed) {
        ok = sync_buffer_locked(t->backing);
        if (ok) {
            t->sent_seed = seed;
            t->seed_sent = true;
            g.counts.ycbcr_syncs++;
        }
    }
    pthread_mutex_unlock(&g.mu);
    return ok;
}
#undef FOURCC

/* Before the app reads or writes a texture over a buffer: the pages of the buffer the guest changed. */
static bool texture_sync(const NmbTexture *t) {
    if (!t || !t->backing || !t->backing->contents) return true;
    pthread_mutex_lock(&g.mu);
    bool ok = sync_buffer_locked(t->backing);
    pthread_mutex_unlock(&g.mu);
    return ok;
}

static struct ug_texture_region texture_region(const uint64_t region[6], uint64_t level, uint64_t slice, uint64_t bytes_per_row,
                                               uint64_t bytes_per_image, uint64_t length) {
    struct ug_texture_region r = {.level = level, .slice = slice, .bytes_per_row = bytes_per_row, .bytes_per_image = bytes_per_image,
                                  .length = length};
    memcpy(r.region, region, sizeof r.region);
    return r;
}

/* An extended-range texture's CPU copies, as RGBA16Float to and from the app (see "extended range"). */
static bool xr_replace(NmbTexture *t, const uint64_t region[6], uint64_t level, uint64_t slice, const uint8_t *bytes,
                       uint64_t bytes_per_row, uint64_t bytes_per_image, uint64_t length) {
    uint64_t n;
    if (!xr_region(t, region, bytes_per_row, bytes_per_image, length, &n)) return false;
    if (!n) return true;
    const uint64_t w = region[3], h = region[4], d = region[5], texel = ug_xr_texel(t->desc.format);
    uint16_t *halves = calloc(n, 8);
    if (!halves) {
        set_error("nmb-remote: no memory for an extended-range copy");
        return false;
    }
    struct ug_texture_region r = texture_region(region, level, slice, w * 8, w * h * 8, n * 8);
    if (ug_xr_planes(t->desc.format)) {   // the alpha plane is not the CPU's: the stand-in's alpha stays (read back first)
        struct pending p;
        bool read = call(UG_TEXTURE_GET_BYTES, t->o.id, &r, sizeof r, NULL, 0, halves, n * 8, &p);
        if (read && p.length != n * 8) {
            set_error("nmb-remote: %zu of %" PRIu64 " bytes came back", p.length, n * 8);
            read = false;
        }
        if (!read) {
            free(halves);
            return false;
        }
    }
    for (uint64_t z = 0; z < d; z++)
        for (uint64_t y = 0; y < h; y++)
            for (uint64_t x = 0; x < w; x++)
                ug_xr_to_half(t->desc.format, bytes + z * bytes_per_image + y * bytes_per_row + x * texel, halves + ((z * h + y) * w + x) * 4);
    const bool ok = send_record(UG_TEXTURE_REPLACE, 0, t->o.id, &r, sizeof r, halves, n * 8);
    free(halves);
    if (ok) xr_count(&g.counts.xr_cpu_copies);
    return ok;
}
static bool xr_get_bytes(const NmbTexture *t, uint8_t *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image, uint64_t length,
                         const uint64_t region[6], uint64_t level, uint64_t slice) {
    uint64_t n;
    if (!xr_region(t, region, bytes_per_row, bytes_per_image, length, &n)) return false;
    if (!n) return true;
    const uint64_t w = region[3], h = region[4], d = region[5], texel = ug_xr_texel(t->desc.format);
    uint16_t *halves = malloc(n * 8);
    if (!halves) {
        set_error("nmb-remote: no memory for an extended-range copy");
        return false;
    }
    struct ug_texture_region r = texture_region(region, level, slice, w * 8, w * h * 8, n * 8);
    struct pending p;
    bool ok = call(UG_TEXTURE_GET_BYTES, t->o.id, &r, sizeof r, NULL, 0, halves, n * 8, &p);
    if (ok && p.length != n * 8) {
        set_error("nmb-remote: %zu of %" PRIu64 " bytes came back", p.length, n * 8);
        ok = false;
    }
    for (uint64_t z = 0; ok && z < d; z++)
        for (uint64_t y = 0; y < h; y++)
            for (uint64_t x = 0; x < w; x++)
                ug_half_to_xr(t->desc.format, halves + ((z * h + y) * w + x) * 4, bytes + z * bytes_per_image + y * bytes_per_row + x * texel);
    free(halves);
    if (ok) xr_count(&g.counts.xr_cpu_copies);
    return ok;
}

bool nmb_texture_replace(NmbTexture *t, const uint64_t region[6], uint64_t level, uint64_t slice, const void *bytes,
                         uint64_t bytes_per_row, uint64_t bytes_per_image, uint64_t length) {
    if (!connected()) return false;
    if (t->xr) return xr_replace(t, region, level, slice, bytes, bytes_per_row, bytes_per_image, length);
    struct ug_texture_region r = texture_region(region, level, slice, bytes_per_row, bytes_per_image, length);
    if (!t->backing || !t->backing->contents) return send_record(UG_TEXTURE_REPLACE, 0, t->o.id, &r, sizeof r, bytes, length);
    // Over a buffer: the app gets the guest's pages first (it sends back whole pages), and its answer comes after the pages it changed.
    struct pending p;
    bool ok = texture_sync(t) && call(UG_TEXTURE_REPLACE, t->o.id, &r, sizeof r, bytes, length, NULL, 0, &p);
    if (ok) free(p.owned);
    return ok;
}

bool nmb_texture_get_bytes(const NmbTexture *t, void *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image, uint64_t length,
                           const uint64_t region[6], uint64_t level, uint64_t slice) {
    if (t->xr) return xr_get_bytes(t, bytes, bytes_per_row, bytes_per_image, length, region, level, slice);
    struct ug_texture_region r = texture_region(region, level, slice, bytes_per_row, bytes_per_image, length);
    struct pending p;
    if (!texture_sync(t) || !call(UG_TEXTURE_GET_BYTES, t->o.id, &r, sizeof r, NULL, 0, bytes, length, &p)) return false;
    if (p.length != length) {
        set_error("nmb-remote: %zu of %" PRIu64 " bytes came back", p.length, length);
        return false;
    }
    return true;
}

bool nmb_remote_texture_hash(const NmbTexture *t, const uint64_t region[6], uint64_t level, uint64_t slice, uint64_t bytes_per_row,
                             uint64_t bytes_per_image, uint64_t length, uint64_t *hash) {
    if (t->xr) {   // the app's hash would be of its RGBA16Float bytes: the converted ones are hashed here
        uint8_t *bytes = calloc(1, length ? length : 1);
        const bool ok = bytes && xr_get_bytes(t, bytes, bytes_per_row, bytes_per_image, length, region, level, slice);
        if (ok) *hash = ug_fnv1a64(UG_FNV_BASIS, bytes, length);
        else if (!bytes) set_error("nmb-remote: no memory for an extended-range hash");
        free(bytes);
        return ok;
    }
    struct ug_texture_region r = texture_region(region, level, slice, bytes_per_row, bytes_per_image, length);
    struct ug_hash h = {0};
    struct pending p;
    if (!texture_sync(t) || !call(UG_TEXTURE_HASH, t->o.id, &r, sizeof r, NULL, 0, &h, sizeof h, &p)) return false;
    *hash = h.fnv1a64;
    return p.length == sizeof h;
}

bool nmb_remote_present(NmbTexture *t, uint32_t frame, struct ug_presented *out) {
    struct ug_present present = {frame, 0};
    struct ug_presented answer = {0};
    struct pending p;
    if (!texture_sync(t) || !call(UG_PRESENT, t->o.id, &present, sizeof present, NULL, 0, &answer, sizeof answer, &p)) return false;
    if (out) *out = answer;
    return true;
}

/* ---- libraries, functions, pipelines ---- */

/* A system framework's metallib is a fat file (QuartzCore's default.metallib on macOS 26: 154 MiB, 19 slices): one generic AIR slice
 * (CPU_TYPE_AIR64 | ABI64, itself a metallib, 1.6 MiB there) and one compiled binary per Apple GPU, of no use to the app's runtime. Only
 * the AIR slice goes to the app; anything else goes as it is. The fat header is big endian: magic, count, then per slice cputype,
 * cpusubtype, offset, size, align (u32 each). */
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void air_slice(const void **bytes, size_t *length) {
    const uint8_t *b = *bytes;
    if (*length < 8 || be32(b) != 0xcafebabeu) return;
    const uint32_t count = be32(b + 4);
    for (uint32_t i = 0; i < count && 8 + 20 * (uint64_t)(i + 1) <= *length; i++) {
        const uint8_t *arch = b + 8 + 20 * (size_t)i;
        const uint64_t offset = be32(arch + 8), size = be32(arch + 12);
        if (be32(arch) == 0x01000017u && size >= 4 && offset <= *length && size <= *length - offset && !memcmp(b + offset, "MTLB", 4)) {
            *bytes = b + offset;
            *length = (size_t)size;
            return;
        }
    }
}

NmbLibrary *nmb_library_new(NmbDevice *device, const void *bytes, size_t length, bool air) {
    (void)device;
    if (!air) air_slice(&bytes, &length);
    struct ug_library_new l = {air ? 1u : 0u, 0, length};
    uint32_t id = new_id();
    struct pending p;
    if (!call(UG_LIBRARY_NEW, id, &l, sizeof l, bytes, length, NULL, 0, &p)) return NULL;
    NmbLibrary *lib = calloc(1, sizeof *lib);
    const char *data = p.owned;
    uint32_t count = 0;
    if (data && p.length >= 4) memcpy(&count, data, 4);
    if (lib && count) lib->names = calloc(count, sizeof *lib->names);
    if (!lib || (count && !lib->names)) {
        free(lib);
        free(p.owned);
        send_record(UG_RELEASE, 0, id, NULL, 0, NULL, 0);
        set_error("nmb-remote: no memory");
        return NULL;
    }
    lib->o = (struct obj){id, K_LIBRARY, 1};
    size_t at = 4;
    for (uint32_t i = 0; i < count && at < p.length; i++) {
        size_t n = strnlen(data + at, p.length - at);
        lib->names[i] = strndup(data + at, n);
        lib->count = i + 1;
        at += n + 1;
    }
    free(p.owned);
    return lib;
}
void nmb_library_release(NmbLibrary *lib) {
    if (!lib) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, lib->o.id, NULL, 0, NULL, 0);
    for (uint32_t i = 0; i < lib->count; i++) free(lib->names[i]);
    free(lib->names);
    free(lib);
}
uint32_t nmb_library_function_count(const NmbLibrary *lib) { return lib ? lib->count : 0; }
size_t nmb_library_function_name(const NmbLibrary *lib, uint32_t index, char *out, size_t size) {
    if (!lib || index >= lib->count || !lib->names[index]) return 0;
    if (out && size) snprintf(out, size, "%s", lib->names[index]);
    return strlen(lib->names[index]);
}

NmbFunction *nmb_function_new(NmbLibrary *lib, const char *name) {
    if (!lib || !name) {
        set_error("nmb-remote: no library or name");
        return NULL;
    }
    struct ug_function_new f = {lib->o.id, 0};
    uint32_t id = new_id();
    uint64_t type = 0;
    struct pending p;
    if (!call(UG_FUNCTION_NEW, id, &f, sizeof f, name, strlen(name) + 1, &type, sizeof type, &p)) return NULL;
    NmbFunction *fn = calloc(1, sizeof *fn);
    if (!fn) return NULL;
    fn->o = (struct obj){id, K_FUNCTION, 1};
    fn->type = type;
    return fn;
}
void nmb_function_release(NmbFunction *fn) {
    if (!fn) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, fn->o.id, NULL, 0, NULL, 0);
    free(fn);
}
uint64_t nmb_function_type(const NmbFunction *fn) { return fn ? fn->type : 0; }

/* Linked functions (gp45). A pipeline's functions may call functions of other libraries, which its descriptor names: Weather's VFX
 * scene's custom shaders (WeatherUI's default.metallib, vfx_custom_shader_..._shader_227::vfx_fragment and the particle shaders) call
 * vfx::api::applySystemTreatments and the like of VFX's own library, given as the stages' MTLLinkedFunctions privateFunctions (and
 * functions). Until gp44 every such pipeline was refused here, and VFX's scene never finished loading (gp43e: "Unable to compile
 * render pipeline state", the window's background empty). They go as UG_RENDER_PIPELINE_LINKED / UG_COMPUTE_PIPELINE_LINKED with the
 * functions' ids; libnmb takes the lists as they are (NmbRenderPipelineDescriptor, NmbComputePipelineDescriptor). A pipeline without
 * linked functions goes as before, record for record. */
static void *linked_tail(const struct ug_vertex_descriptor *v, const uint64_t counts[4], NmbFunction *const *const lists[4],
                         size_t *bytes) {
    uint64_t total = 0;
    for (int i = 0; i < 4; i++) {
        if (counts[i] && !lists[i]) {
            set_error("nmb-remote: a linked function list is missing");
            return NULL;
        }
        total += counts[i];
    }
    if (total > UG_MAX_LINKED) {
        set_error("nmb-remote: %" PRIu64 " linked functions (at most %u)", total, UG_MAX_LINKED);
        return NULL;
    }
    const size_t head = v ? sizeof *v : 0;
    struct ug_linked l = {{(uint32_t)counts[0], (uint32_t)counts[1], (uint32_t)counts[2], (uint32_t)counts[3]}};
    *bytes = head + sizeof l + (size_t)total * sizeof(uint32_t);
    uint8_t *tail = malloc(*bytes);
    if (!tail) {
        set_error("nmb-remote: no memory");
        return NULL;
    }
    if (v) memcpy(tail, v, head);
    memcpy(tail + head, &l, sizeof l);
    uint32_t *ids = (uint32_t *)(void *)(tail + head + sizeof l);
    for (int i = 0; i < 4; i++)
        for (uint64_t k = 0; k < counts[i]; k++) {
            const NmbFunction *f = lists[i][k];
            if (!f) {
                set_error("nmb-remote: a linked function is null");
                free(tail);
                return NULL;
            }
            *ids++ = f->o.id;
        }
    return tail;
}

/* The app's refusal of a pipeline with linked functions, with the lists' sizes: the frontend's own line ("... | frag F linked N
 * stitched ...") counts only the fragment stage's functions, not its private functions or the vertex stage's. */
static void refused_linked(const uint64_t counts[4], bool render) {
    char why[sizeof last_error];
    snprintf(why, sizeof why, "%s", last_error);
    if (render)
        set_error("%s (linked functions: vertex %" PRIu64 " + %" PRIu64 " private, fragment %" PRIu64 " + %" PRIu64 " private)", why,
                  counts[0], counts[1], counts[2], counts[3]);
    else
        set_error("%s (linked functions: %" PRIu64 " + %" PRIu64 " private)", why, counts[0], counts[1]);
}

NmbRenderPipeline *nmb_render_pipeline_new(NmbDevice *device, const struct NmbRenderPipelineDescriptor *desc) {
    (void)device;
    // nmb_function_patch_type answers none here, so the frontend never marks a descriptor as tessellating ("surfaces, heaps, patches")
    if (desc->tessellation.tessellates) {
        set_error("nmb-remote: tessellation is not forwarded yet");
        return NULL;
    }
    if (!desc->vertex) {
        set_error("nmb-remote: no vertex function");
        return NULL;
    }
    const uint64_t counts[4] = {desc->vertex_linked_count, desc->vertex_private_linked_count, desc->fragment_linked_count,
                                desc->fragment_private_linked_count};
    NmbFunction *const *const lists[4] = {desc->vertex_linked, desc->vertex_private_linked, desc->fragment_linked,
                                          desc->fragment_private_linked};
    const bool linked = counts[0] || counts[1] || counts[2] || counts[3];
    struct ug_render_pipeline r = {
        .vertex = desc->vertex->o.id,
        .fragment = desc->fragment ? desc->fragment->o.id : 0,
        .depth_format = desc->depth_format,
        .stencil_format = desc->stencil_format,
        .samples = desc->samples,
        .topology = desc->topology,
        .rasterization = desc->rasterization,
    };
    memcpy(r.colors, desc->colors, sizeof r.colors);
    bool xr = false;
    for (int i = 0; i < 8; i++) {   // see "extended range"
        struct ug_color_attachment *a = &r.colors[i];
        if (!ug_xr_format(a->format)) continue;
        xr = true;
        if (ug_xr_opaque(a->format)) {
            // MTLColorWriteMaskAlpha is 1; MTLBlendFactorDestinationAlpha 8 is 1 at alpha 1, OneMinusDestinationAlpha 9 and
            // SourceAlphaSaturated 10 (min(As, 1 - Ad)) are 0
            a->write_mask &= ~(uint64_t)1;
            uint64_t *factors[4] = {&a->source_rgb, &a->destination_rgb, &a->source_alpha, &a->destination_alpha};
            for (int k = 0; k < 4; k++) *factors[k] = *factors[k] == 8 ? 1 : *factors[k] == 9 || *factors[k] == 10 ? 0 : *factors[k];
        }
        a->format = UG_FMT_RGBA16F;
    }
    struct ug_vertex_descriptor v = {desc->vertex_inputs, {{0}}, {{0}}};
    for (int i = 0; desc->vertex_inputs && i < 31; i++) {
        v.attributes[i][0] = desc->attributes[i].format, v.attributes[i][1] = desc->attributes[i].offset;
        v.attributes[i][2] = desc->attributes[i].buffer;
        v.layouts[i][0] = desc->layouts[i].stride, v.layouts[i][1] = desc->layouts[i].step_function;
        v.layouts[i][2] = desc->layouts[i].step_rate;
    }
    uint32_t id = new_id();
    struct pending p;
    if (linked) {
        size_t bytes = 0;
        void *tail = linked_tail(&v, counts, lists, &bytes);
        if (!tail) return NULL;
        const bool ok = call(UG_RENDER_PIPELINE_LINKED, id, &r, sizeof r, tail, bytes, NULL, 0, &p);
        free(tail);
        if (!ok) {
            refused_linked(counts, true);
            return NULL;
        }
        xr_count(&g.counts.linked_pipelines);   // under g.mu, as the xr counts
    } else if (!call(UG_RENDER_PIPELINE_NEW, id, &r, sizeof r, desc->vertex_inputs ? &v : NULL, desc->vertex_inputs ? sizeof v : 0, NULL,
                     0, &p)) {
        return NULL;
    }
    free(p.owned);
    if (xr) xr_count(&g.counts.xr_pipelines);
    NmbRenderPipeline *pipeline = calloc(1, sizeof *pipeline);
    if (pipeline) pipeline->o = (struct obj){id, K_RENDER_PIPELINE, 1};
    return pipeline;
}
void nmb_render_pipeline_release(NmbRenderPipeline *pipeline) {
    if (!pipeline) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, pipeline->o.id, NULL, 0, NULL, 0);
    free(pipeline);
}

NmbComputePipeline *nmb_compute_pipeline_new(NmbDevice *device, NmbFunction *fn) {
    (void)device;
    if (!fn) {
        set_error("nmb-remote: no function");
        return NULL;
    }
    struct ug_compute_pipeline c = {fn->o.id, 0};
    uint32_t id = new_id();
    uint64_t facts[2] = {0};
    struct pending p;
    if (!call(UG_COMPUTE_PIPELINE_NEW, id, &c, sizeof c, NULL, 0, facts, sizeof facts, &p)) return NULL;
    NmbComputePipeline *pipeline = calloc(1, sizeof *pipeline);
    if (!pipeline) return NULL;
    pipeline->o = (struct obj){id, K_COMPUTE_PIPELINE, 1};
    pipeline->max_threads = facts[0];
    pipeline->execution_width = facts[1];
    return pipeline;
}
void nmb_compute_pipeline_release(NmbComputePipeline *pipeline) {
    if (!pipeline) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, pipeline->o.id, NULL, 0, NULL, 0);
    free(pipeline);
}
uint64_t nmb_compute_pipeline_max_threads(const NmbComputePipeline *pipeline) { return pipeline ? pipeline->max_threads : 0; }
uint64_t nmb_compute_pipeline_execution_width(const NmbComputePipeline *pipeline) { return pipeline ? pipeline->execution_width : 0; }

/* ---- queues and command buffers ---- */

NmbQueue *nmb_queue_new(NmbDevice *device) {
    (void)device;
    if (!connected()) return NULL;
    NmbQueue *q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->o = (struct obj){new_id(), K_QUEUE, 1};
    if (!create(UG_QUEUE_NEW, q->o.id, NULL, 0, NULL, 0)) {
        free(q);
        return NULL;
    }
    return q;
}
void nmb_queue_release(NmbQueue *q) {
    if (!q) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, q->o.id, NULL, 0, NULL, 0);
    free(q);
}

NmbCommandBuffer *nmb_command_buffer_new(NmbQueue *q) {
    if (!q || !connected()) return NULL;
    NmbCommandBuffer *cb = calloc(1, sizeof *cb);
    if (!cb) return NULL;
    cb->o = (struct obj){new_id(), K_COMMAND_BUFFER, 1};
    cb->queue = q->o.id;
    struct ug_cb_new c = {q->o.id, 0};
    if (!create(UG_CB_NEW, cb->o.id, &c, sizeof c, NULL, 0)) {
        free(cb);
        return NULL;
    }
    table_put(&cb->o);
    return cb;
}

void nmb_command_buffer_release(NmbCommandBuffer *cb) {
    if (!cb) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, cb->o.id, NULL, 0, NULL, 0);
    pthread_mutex_lock(&g.mu);
    cb_put_locked(cb);   // a committed one lives on until its completion
    pthread_mutex_unlock(&g.mu);
}

/* The buffers a command buffer's commands name, and of the surfaces what they may write (gp48, "frames in flight": a write counts
 * unless the call surely only reads, so a call this does not know of counts as one). */
static void cb_track_as(NmbCommandBuffer *cb, const NmbBuffer *b, bool write) {
    if (!cb || !b || !b->contents) return;
    pthread_mutex_lock(&g.mu);
    if (write && b->display) cb->writes_display = true;
    else if (write && (b->surface || b->wrapped)) cb->writes_other = true;
    bool known = false;
    for (size_t i = 0; i < cb->buffer_count && !known; i++) known = cb->buffers[i] == b->o.id;
    if (!known && cb->buffer_count == cb->buffer_capacity) {
        size_t capacity = cb->buffer_capacity ? cb->buffer_capacity * 2 : 8;
        uint32_t *buffers = realloc(cb->buffers, capacity * sizeof *buffers);
        if (buffers) {
            cb->buffers = buffers;
            cb->buffer_capacity = capacity;
        }
    }
    if (!known && cb->buffer_count < cb->buffer_capacity) cb->buffers[cb->buffer_count++] = b->o.id;
    pthread_mutex_unlock(&g.mu);
}
static void cb_track(NmbCommandBuffer *cb, const NmbBuffer *b) { cb_track_as(cb, b, true); }
static void cb_track_read(NmbCommandBuffer *cb, const NmbBuffer *b) { cb_track_as(cb, b, false); }
/* A texture over a buffer's bytes travels as its buffer: the commit's upload and the write-back. */
static void texture_track(NmbCommandBuffer *cb, const NmbTexture *t) {
    if (t && t->backing) cb_track(cb, t->backing);
}
static void texture_track_read(NmbCommandBuffer *cb, const NmbTexture *t) {
    if (t && t->backing) cb_track_read(cb, t->backing);
}

bool nmb_command_buffer_on_completed(NmbCommandBuffer *cb, void (*handler)(void *context), void *context) {
    if (!cb || !handler) return false;
    pthread_mutex_lock(&g.mu);
    bool ok = true;
    if (cb->done) {
        queue_callback_locked(handler, context);
    } else {
        struct handler *handlers = realloc(cb->handlers, (cb->handler_count + 1) * sizeof *handlers);
        if (handlers) {
            cb->handlers = handlers;
            cb->handlers[cb->handler_count++] = (struct handler){handler, context};
        } else {
            ok = false;
        }
    }
    pthread_mutex_unlock(&g.mu);
    return ok;
}

/* ---- the display's framebuffers at a commit (gp52) ----
 * A commit compares every page of each buffer its commands name with the guest's copy of what went (sync_buffer_locked), under g.mu,
 * to send what the CPU changed. gp51c sampled WindowServer during probe -t w (avf/out/gpu/app-metal-gp51): its main thread waited in
 * the frontend's waitUntilScheduled (474 of 601 samples, the frontend's encodeDrain), for its encode thread, which spent 530 of 601 in
 * the memcmp of this compare; a presentation compared 4.5 MiB in 55-60 ms (about 80 MiB/s, as uncached reads go), and the reader
 * thread waited for g.mu meanwhile (93 samples). 4.5 MiB is about one 1280x800 BGRA framebuffer and the rest.
 *   The display's framebuffers (b->display, see "the display") are the app's to show: it never writes them back, and nothing here
 * writes them on the CPU (CA renders into them on the GPU; DroidVMDisplay only reads them), so the guest's copy and the copy of what
 * went stay equal and the compare finds nothing. It is skipped (counted in display_skipped_bytes) unless the app refused the display
 * (then they are written back and compared as any buffer) or nmb_remote_set_display_compare(true) (AVFRemoteMetal: the file
 * /var/db/AVFRemoteMetal.fbskip saying off). gp52b: probe -t w 11.7 fps comparing them, 20.2 and 29.7 skipping them (the 20.2 while
 * WindowServer was sampled). A compare of one buffer that takes 10 ms or more is said (eight lines a process) with what the buffer
 * is, and the slowest one is counted (compare_slowest_*). */
void nmb_remote_set_display_compare(bool compare) {
    pthread_mutex_lock(&g.mu);
    g.display_compare = compare;
    pthread_mutex_unlock(&g.mu);
}
/* The pages of b's bytes in memory (mincore) before a compare, of how many; -1 when not asked (a buffer under 64 KiB, or the lines
 * said). gp52b's lines found an app's CAMetalLayer drawables (252 KiB) compared at 14-21 MiB/s, 60 us a page: either every page
 * comes back into memory as it is read, or the mapping is not cached. The line says both, and the time of a second compare at once:
 * fast again, the pages were away; as slow, the reads are uncached. */
static long resident_pages(const NmbBuffer *b, long *pages) {
    *pages = -1;
    if (!b->contents || b->length < (64u << 10) || g.slow_compare_lines >= 8) return -1;
    const uintptr_t page = 4096, start = (uintptr_t)b->contents & ~(page - 1), end = ((uintptr_t)b->contents + b->length + page - 1) & ~(page - 1);
    const size_t n = (end - start) / page;
    char vec[4096];
    if (n > sizeof vec) return -1;
    if (mincore((void *)start, end - start, vec)) return -1;
    long in = 0;
    for (size_t i = 0; i < n; i++) in += vec[i] & 1;
    *pages = (long)n;
    return in;
}
static void slow_compare_locked(const NmbBuffer *b, uint64_t us, long resident, long pages) {
    if (us > g.counts.compare_slowest_us) {
        g.counts.compare_slowest_us = us;
        g.counts.compare_slowest_bytes = b->length;
    }
    if (us < 10000 || g.slow_compare_lines >= 8) return;
    g.slow_compare_lines++;
    const uint64_t t0 = mono_us();
    volatile int differ = memcmp(b->contents, b->shadow, b->length);
    const uint64_t again = mono_us() - t0;
    (void)differ;
    char where[64] = "";
    if (pages > 0) snprintf(where, sizeof where, "; %ld of %ld pages in memory before it", resident, pages);
    const char *name = b->group >= 0 && (uint32_t)b->group < g.group_count ? g.groups[b->group].s.name : "";
    fprintf(stderr, "nmb-remote: a commit compared buffer %u's %" PRIu64 " bytes in %.1f ms (%.0f MiB/s; again at once %.1f ms%s): %s%s%s%s, "
            "last texture over it %ux%u format %u\n", b->o.id, b->length, us / 1e3, b->length / 1048576.0 / (us / 1e6), again / 1e3, where,
            b->surface ? "surface '" : "a buffer", b->surface ? name : "", b->surface ? "'" : "",
            b->display ? " (the display's framebuffer)" : b->keep ? " (kept)" : "", b->texture_width, b->texture_height, b->texture_format);
}

/* ---- an app's drawables at a commit (gp56) ----
 * gp52b's lines found an app's commits comparing its CAMetalLayer drawables, page by page against the guest's copy of what went
 * (sync_buffer_locked): 252 KiB in 11-18 ms (14-22 MiB/s; again at once 3-5 ms), the pages mapped uncached or write-combined as
 * QuartzCore makes the surfaces it hands the GPU. That is a frame's time for a 320x200 window and would be about 250 ms for a 1280x800
 * one: every frame, before anything goes to the app. Nothing in the app's process writes a drawable on the CPU in the normal course
 * (the app's GPU renders it; its write-backs go into the pages and the copy alike, so the two stay equal), and a CPU writer locks the
 * surface, which moves its seed (IOSurfaceGetSeed, the frontend's seed reader; the hand-off relies on the same). So a drawable is
 * compared only when its seed has moved since its last compare here, or that compare failed, or a write-back could not go into all of
 * its pages (seeded cleared), or the app refused a hand-off of it (resend). Only in the producing process: WindowServer's copy of an
 * app's drawable changes by the app's write-backs in another process, which move no seed (the hand-off's stamp tells it), so it keeps
 * comparing. nmb_remote_set_drawable_compare(true) (AVFRemoteMetal: /var/db/AVFRemoteMetal.drawskip saying off) compares as before. */
void nmb_remote_set_drawable_compare(bool compare) {
    pthread_mutex_lock(&g.mu);
    g.drawable_compare = compare;
    pthread_mutex_unlock(&g.mu);
}
/* Under g.mu: whether a commit may leave b uncompared; *seed: its surface's seed now (for the compare's record otherwise). */
static bool drawable_unchanged_locked(const NmbBuffer *b, uint32_t *seed) {
    if (!b->drawable || !b->contents || !b->surface_seed || !b->surface_context || g.cfg.handoff_consume) return false;
    *seed = b->surface_seed(b->surface_context);
    return b->seeded && !g.drawable_compare && !b->handoff_resend && *seed == b->seed_compared;
}

bool nmb_command_buffer_commit(NmbCommandBuffer *cb) {
    if (!cb || !connected()) return false;
    pthread_mutex_lock(&g.mu);
    if (cb->committed) {
        pthread_mutex_unlock(&g.mu);
        set_error("nmb-remote: committed twice");
        return false;
    }
    bool ok = true;
    const uint64_t sync0 = mono_us();
    for (size_t i = 0; i < cb->buffer_count && ok; i++) {
        NmbBuffer *b = (NmbBuffer *)table_get_locked(cb->buffers[i], K_BUFFER);
        if (b && b->display && b->contents && !g.display.refused && !g.display_compare) {   // gp52
            g.counts.display_skipped_bytes += b->length;
            continue;
        }
        uint32_t seed = 0;
        if (b && drawable_unchanged_locked(b, &seed)) {   // gp56
            g.counts.drawable_skips++;
            g.counts.drawable_skipped_bytes += b->length;
            continue;
        }
        long pages = -1;
        const long resident = b ? resident_pages(b, &pages) : -1;   // gp52
        const uint64_t t0 = mono_us();
        if (b) ok = sync_buffer_locked(b);
        if (b && b->drawable) {   // gp56: what went is the pages as of that seed (a CPU write during the compare moves it again)
            b->seeded = ok && b->surface_seed && b->surface_context && !g.cfg.handoff_consume;
            b->seed_compared = seed;
        }
        if (b && b->contents) {
            g.counts.commit_compared_bytes += b->length;            // gp48
            slow_compare_locked(b, mono_us() - t0, resident, pages);   // gp52
        }
    }
    g.counts.commit_sync_us += mono_us() - sync0;
    if (ok) {
        cb->committed = true;
        cb->sending = true;
        cb->commit_us = mono_us();
        cb->status = 2;   // MTLCommandBufferStatusCommitted
        g.counts.commits++;
        cb->o.refs++;     // until UG_CB_DONE
        for (size_t i = 0; i < cb->buffer_count; i++) {   // a no-copy buffer's pages stay the caller's until the work is done
            NmbBuffer *b = (NmbBuffer *)table_get_locked(cb->buffers[i], K_BUFFER);
            if (b && b->wrapped) b->holds++;
        }
        cb->holds_taken = true;
    }
    pthread_mutex_unlock(&g.mu);
    if (!ok) return false;
    struct ug_cb_commit c = {1, 0};
    bool sent = send_record_now(UG_CB_COMMIT, 0, cb->o.id, &c, sizeof c, NULL, 0);   // see "the send buffer"
    pthread_mutex_lock(&g.mu);
    cb->sending = false;
    pthread_cond_broadcast(&g.cv);   // nmb_command_buffer_wait_scheduled
    if (sent) {
        if (!cb->done) cb->status = 3;   // MTLCommandBufferStatusScheduled: the app has it
        cb_queue_scheduled_locked(cb);
        if (cb->done_deferred) cb_queue_completed_locked(cb);
    } else {
        cb->scheduled_count = 0;        // a refused commit runs no handler: the caller takes its contexts back
        cb->handler_count = 0;
        cb->done_deferred = false;
        cb->done = false;
        cb_finish_locked(cb, 5, last_error);
        cb_put_locked(cb);
    }
    pthread_mutex_unlock(&g.mu);
    return sent;
}

/* ---- presentation ----
 * The frontend asks nmb_command_buffer_native_presentation before it commits a command buffer that wrote an IOSurface (a display's
 * framebuffer, a window): on the tablet's own system the runtime then takes the display's fence after the driver's submission, not at
 * queue staging. Here the guest's display shows the surface's own pages, and the app's write-back fills them before the command
 * buffer's completion comes (on the same stream, UG_BUFFER_DATA before UG_CB_DONE). The stub's false made the frontend refuse every
 * such command buffer (WS1 step 2's gate found it: CA's census renders into a plain texture and never asked).
 *   What the display needs is the order: SkyLight's MetalContext::Flush ends a frame with commitAndWaitUntilSubmitted (the frontend's
 * commit and waitUntilScheduled) and then swaps, and DroidVMDisplay copies (or scans out) the swapped surface's pages as it takes the
 * swap, without waiting for the GPU (the IOSurfaceSharedEvent SkyLight signals is not one this display waits for). Scheduled here
 * means the commit record went, long before the write-back lands. So with present_after_write_back (WindowServer sets it),
 * nmb_command_buffer_wait_scheduled of a command buffer that wrote an IOSurface returns once it is done: its pages are in the surface
 * when SkyLight swaps. The wait needs only the reader thread (no handler runs in it, so it cannot wait on a completion handler that
 * waits on the caller), is bounded by reply_timeout_ms, and is counted (nmb_remote_health). The scheduled handlers still run when the
 * commit record has gone. */
bool nmb_command_buffer_native_presentation(const NmbCommandBuffer *cb) {
    if (!cb) {
        set_error("nmb-remote: no command buffer");
        return false;
    }
    pthread_mutex_lock(&g.mu);
    ((NmbCommandBuffer *)cb)->native = true;   // ours: the frontend holds it as const
    pthread_mutex_unlock(&g.mu);
    return true;
}

int nmb_command_buffer_wait(NmbCommandBuffer *cb, uint64_t timeout_ms) {
    if (!cb) return 1;
    send_flush();   // see "the send buffer"
    struct timespec deadline;
    deadline_after(&deadline, timeout_ms > 86400000u ? 86400000u : (uint32_t)timeout_ms);
    pthread_mutex_lock(&g.mu);
    while (!cb->done) {
        if (!cb->committed) break;
        if (!timeout_ms) pthread_cond_wait(&g.cv, &g.mu);
        else if (pthread_cond_timedwait(&g.cv, &g.mu, &deadline) == ETIMEDOUT) break;
    }
    int done = cb->done;
    pthread_mutex_unlock(&g.mu);
    if (!done) set_error(cb->committed ? "nmb-remote: wait timed out" : "nmb-remote: wait on an uncommitted command buffer");
    return done ? 0 : 1;
}

uint64_t nmb_command_buffer_status(const NmbCommandBuffer *cb) {
    pthread_mutex_lock(&g.mu);
    uint64_t status = cb ? cb->status : 0;
    pthread_mutex_unlock(&g.mu);
    return status;
}
size_t nmb_command_buffer_error(const NmbCommandBuffer *cb, char *out, size_t size) {
    pthread_mutex_lock(&g.mu);
    if (out && size) snprintf(out, size, "%s", cb ? cb->error : "");
    size_t n = cb ? strlen(cb->error) : 0;
    pthread_mutex_unlock(&g.mu);
    return n;
}
double nmb_command_buffer_gpu_time(const NmbCommandBuffer *cb, bool end) {
    if (!cb) return 0;
    pthread_mutex_lock(&g.mu);
    double t = end ? cb->gpu_end : cb->gpu_start;
    pthread_mutex_unlock(&g.mu);
    return t;
}

/* ---- encoders ---- */

static NmbEncoder *encoder_new(NmbCommandBuffer *cb, uint16_t op, const void *payload, size_t length) {
    if (!cb || !connected()) return NULL;
    NmbEncoder *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->o = (struct obj){new_id(), K_ENCODER, 1};
    e->cb = cb;
    e->op = op;
    if (!create(op, e->o.id, payload, length, NULL, 0)) {
        free(e);
        return NULL;
    }
    return e;
}

static void pass_attachment(struct ug_pass_attachment *out, const struct NmbPassAttachment *in) {
    *out = (struct ug_pass_attachment){
        .texture = in->texture ? in->texture->o.id : 0,
        .resolve_texture = in->resolve_texture ? in->resolve_texture->o.id : 0,
        .level = in->level, .slice = in->slice, .depth_plane = in->depth_plane, .load = in->load, .store = in->store,
        .resolve_level = in->resolve_level, .resolve_slice = in->resolve_slice, .resolve_depth_plane = in->resolve_depth_plane,
        .resolve_filter = in->resolve_filter,
    };
    memcpy(out->clear, in->clear, sizeof out->clear);
}
/* A colour attachment held as RGBA16Float for a format without alpha keeps alpha 1 (see "extended range"): its clear gives alpha 1,
 * and a load action of DontCare (0) becomes Clear (2) to 0, 0, 0, 1, as the pipelines write no alpha there. */
static void xr_pass_attachment(struct ug_pass_attachment *out, const struct NmbPassAttachment *in) {
    if (!in->texture || !xr_held(in->texture) || !ug_xr_opaque(in->texture->desc.format)) return;
    if (out->load == 0) {
        out->load = 2;
        out->clear[0] = out->clear[1] = out->clear[2] = 0.0;
    }
    if (out->load == 2) out->clear[3] = 1.0;
}

NmbEncoder *nmb_render_encoder_new(NmbCommandBuffer *cb, const struct NmbRenderPassDescriptor *desc) {
    if (!cb) return NULL;
    struct ug_render_pass pass = {
        .command_buffer = cb->o.id,
        .visibility = desc->visibility ? desc->visibility->o.id : 0,
        .width = desc->width, .height = desc->height, .array_length = desc->array_length, .samples = desc->samples,
    };
    for (int i = 0; i < 8; i++) {
        pass_attachment(&pass.colors[i], &desc->colors[i]);
        xr_pass_attachment(&pass.colors[i], &desc->colors[i]);
    }
    pass_attachment(&pass.depth, &desc->depth);
    pass_attachment(&pass.stencil, &desc->stencil);
    if (desc->visibility) cb_track(cb, desc->visibility);
    for (int i = 0; i < 10; i++) {
        const struct NmbPassAttachment *a = i < 8 ? &desc->colors[i] : i == 8 ? &desc->depth : &desc->stencil;
        texture_track(cb, a->texture);
        texture_track(cb, a->resolve_texture);
    }
    return encoder_new(cb, UG_RENDER_ENCODER_NEW, &pass, sizeof pass);
}
NmbEncoder *nmb_compute_encoder_new(NmbCommandBuffer *cb) {
    struct ug_encoder_new e = {cb ? cb->o.id : 0, 0};
    return encoder_new(cb, UG_COMPUTE_ENCODER_NEW, &e, sizeof e);
}
/* computeCommandEncoderWithDispatchType: (Metal Performance Shaders asks for it; gp16 refused three of WindowServer's command buffers
 * for want of it): the app's encoder is serial, and a serial run is one order a concurrent encoder's commands may run in. */
NmbEncoder *nmb_compute_encoder_with_dispatch(NmbCommandBuffer *cb, uint64_t dispatch_type) {
    if (dispatch_type > 1) {   // MTLDispatchType: 0 serial, 1 concurrent; the bridge refuses the rest too
        set_error("invalid compute dispatch type");
        return NULL;
    }
    return nmb_compute_encoder_new(cb);
}
NmbEncoder *nmb_blit_encoder_new(NmbCommandBuffer *cb) {
    struct ug_encoder_new e = {cb ? cb->o.id : 0, 0};
    return encoder_new(cb, UG_BLIT_ENCODER_NEW, &e, sizeof e);
}
bool nmb_encoder_end(NmbEncoder *e) {
    if (!e) return false;
    bool ok = connected() && send_record(UG_ENC_END, 0, e->o.id, NULL, 0, NULL, 0);
    free(e);
    return ok;
}
void nmb_encoder_discard(NmbEncoder *e) {
    if (!e) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, e->o.id, NULL, 0, NULL, 0);
    free(e);
}

static bool encode(NmbEncoder *e, uint16_t op, const void *a, size_t na, const void *b, size_t nb) {
    if (!e || !connected()) return false;
    return send_record(op, 0, e->o.id, a, na, b, nb);
}

bool nmb_encoder_set_buffer(NmbEncoder *e, uint32_t stage, NmbBuffer *b, uint64_t offset, uint32_t index) {
    if (!e) return false;
    cb_track(e->cb, b);
    struct ug_set_buffer s = {stage, b ? b->o.id : 0, index, 0, offset};
    return encode(e, UG_ENC_SET_BUFFER, &s, sizeof s, NULL, 0);
}
bool nmb_encoder_set_bytes(NmbEncoder *e, uint32_t stage, const void *bytes, size_t length, uint32_t index) {
    struct ug_set_bytes s = {stage, index, length};
    return encode(e, UG_ENC_SET_BYTES, &s, sizeof s, bytes, length);
}
bool nmb_encoder_set_texture(NmbEncoder *e, uint32_t stage, NmbTexture *t, uint32_t index) {
    /* A render stage writes a texture only through shader write access (MTLTextureUsageShaderWrite, 2; gp48) */
    if (e && e->op == UG_RENDER_ENCODER_NEW && t && !(t->desc.usage & 2)) texture_track_read(e->cb, t);
    else if (e) texture_track(e->cb, t);
    if (e && !ycbcr_sync(t)) return false;   // gp47, "video frames"
    struct ug_set_texture s = {stage, t ? t->o.id : 0, index, 0};
    return encode(e, UG_ENC_SET_TEXTURE, &s, sizeof s, NULL, 0);
}
bool nmb_render_set_pipeline(NmbEncoder *e, NmbRenderPipeline *p) {
    struct ug_object o = {p ? p->o.id : 0, 0};
    return encode(e, UG_RENDER_SET_PIPELINE, &o, sizeof o, NULL, 0);
}
bool nmb_render_set_viewport(NmbEncoder *e, const double viewport[6]) {
    struct ug_viewport v;
    memcpy(v.values, viewport, sizeof v.values);
    return encode(e, UG_RENDER_SET_VIEWPORT, &v, sizeof v, NULL, 0);
}
bool nmb_render_draw(NmbEncoder *e, uint64_t primitive, uint32_t start, uint32_t count, uint32_t instances, uint32_t base_instance) {
    struct ug_draw d = {primitive, start, count, instances, base_instance};
    return encode(e, UG_RENDER_DRAW, &d, sizeof d, NULL, 0);
}
bool nmb_compute_set_pipeline(NmbEncoder *e, NmbComputePipeline *p) {
    struct ug_object o = {p ? p->o.id : 0, 0};
    return encode(e, UG_COMPUTE_SET_PIPELINE, &o, sizeof o, NULL, 0);
}
bool nmb_compute_dispatch(NmbEncoder *e, const uint64_t size[3], const uint64_t per_group[3], bool threads) {
    struct ug_dispatch d = {{size[0], size[1], size[2]}, {per_group[0], per_group[1], per_group[2]}, threads ? 1u : 0u, 0};
    return encode(e, UG_COMPUTE_DISPATCH, &d, sizeof d, NULL, 0);
}
bool nmb_blit_copy_buffer(NmbEncoder *e, NmbBuffer *source, uint64_t source_offset, NmbBuffer *destination, uint64_t destination_offset,
                          uint64_t size) {
    if (!e || !source || !destination) return false;
    cb_track_read(e->cb, source);
    cb_track(e->cb, destination);
    struct ug_copy_buffer c = {source->o.id, destination->o.id, source_offset, destination_offset, size};
    return encode(e, UG_BLIT_COPY_BUFFER, &c, sizeof c, NULL, 0);
}
bool nmb_blit_fill_buffer(NmbEncoder *e, NmbBuffer *b, uint64_t start, uint64_t end, uint8_t value) {
    if (!e || !b) return false;
    cb_track(e->cb, b);
    struct ug_fill_buffer f = {b->o.id, value, start, end};
    return encode(e, UG_BLIT_FILL_BUFFER, &f, sizeof f, NULL, 0);
}

/* ---- WS1: what QuartzCore's Metal renderer needs (avf/docs/reports/gpu-app-renderer.md, WS1 part 2) ---- */

/* Function constants: the function's name, then each constant (MTLDataType, index, name or none, value bytes) in one record. */
static NmbFunction *specialize(NmbLibrary *lib, const char *name, uint32_t mode, const struct NmbConstant *constants, uint32_t count,
                               uint32_t one_index) {
    if (!lib || !name || (count && !constants)) {
        set_error("nmb-remote: no library, name or constants");
        return NULL;
    }
    size_t length = strlen(name) + 1;
    for (uint32_t i = 0; i < count; i++)
        length += sizeof(struct ug_constant) + (constants[i].name ? strlen(constants[i].name) + 1 : 0) + constants[i].length;
    uint8_t *tail = malloc(length), *at = tail;
    if (!tail) {
        set_error("nmb-remote: no memory");
        return NULL;
    }
    memcpy(at, name, strlen(name) + 1);
    at += strlen(name) + 1;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t name_length = constants[i].name ? (uint32_t)strlen(constants[i].name) + 1 : 0;
        struct ug_constant k = {constants[i].type, constants[i].index, name_length, (uint32_t)constants[i].length};
        memcpy(at, &k, sizeof k);
        at += sizeof k;
        if (name_length) memcpy(at, constants[i].name, name_length);
        at += name_length;
        if (constants[i].length) memcpy(at, constants[i].bytes, constants[i].length);
        at += constants[i].length;
    }
    struct ug_function_specialized s = {lib->o.id, mode, count, one_index};
    uint32_t id = new_id();
    uint64_t type = 0;
    struct pending p;
    const bool ok = call(UG_FUNCTION_SPECIALIZED, id, &s, sizeof s, tail, length, &type, sizeof type, &p);
    free(tail);
    if (!ok) return NULL;
    NmbFunction *fn = calloc(1, sizeof *fn);
    if (!fn) return NULL;
    fn->o = (struct obj){id, K_FUNCTION, 1};
    fn->type = type;
    return fn;
}
NmbFunction *nmb_function_new_specialized(NmbLibrary *lib, const char *name, const struct NmbConstant *constants, uint32_t count) {
    return specialize(lib, name, UG_SPECIALIZE, constants, count, 0);
}
NmbFunction *nmb_function_new_specialized_zero_rest(NmbLibrary *lib, const char *name, const struct NmbConstant *constants,
                                                    uint32_t count) {
    return specialize(lib, name, UG_SPECIALIZE_ZERO_REST, constants, count, 0);
}
NmbFunction *nmb_function_new_zero_constants(NmbLibrary *lib, const char *name) {
    return specialize(lib, name, UG_SPECIALIZE_ZERO, NULL, 0, 0);
}
NmbFunction *nmb_function_new_required_constants(NmbLibrary *lib, const char *name, uint32_t one_index) {
    return specialize(lib, name, UG_SPECIALIZE_REQUIRED, NULL, 0, one_index);
}

/* The alias Metal reports for a specialized function (MTLFunctionDescriptor.specializedName); the app's function takes it too. */
bool nmb_function_set_specialized_name(NmbFunction *fn, const char *name) {
    if (!fn || !connected()) {
        set_error("nmb-remote: no function");
        return false;
    }
    struct ug_object_call o = {UG_OBJECT_FUNCTION_NAME, 0, {0, 0}};
    return send_record(UG_OBJECT_CALL, 0, fn->o.id, &o, sizeof o, name ? name : "", name ? strlen(name) + 1 : 1);
}

NmbDepthStencil *nmb_depth_stencil_new(NmbDevice *device, const struct NmbDepthStencilDescriptor *desc) {
    (void)device;
    if (!desc || !connected()) return NULL;
    NmbDepthStencil *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->o = (struct obj){new_id(), K_DEPTH_STENCIL, 1};
    if (!create(UG_DEPTH_STENCIL_NEW, s->o.id, desc, sizeof *desc, NULL, 0)) {
        free(s);
        return NULL;
    }
    return s;
}
void nmb_depth_stencil_release(NmbDepthStencil *s) {
    if (!s) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, s->o.id, NULL, 0, NULL, 0);
    free(s);
}
NmbSampler *nmb_sampler_new(NmbDevice *device, const struct NmbSamplerDescriptor *desc) {
    (void)device;
    if (!desc || !connected()) return NULL;
    NmbSampler *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->o = (struct obj){new_id(), K_SAMPLER, 1};
    if (!create(UG_SAMPLER_NEW, s->o.id, desc, sizeof *desc, NULL, 0)) {
        free(s);
        return NULL;
    }
    return s;
}
void nmb_sampler_release(NmbSampler *s) {
    if (!s) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, s->o.id, NULL, 0, NULL, 0);
    free(s);
}

/* Fences (task 12; ddgpu-wire.h, "fences"): the app's own, made with nmb_fence_new and named in the encoders' UG_CALL_UPDATE_FENCE
 * and UG_CALL_WAIT_FENCE, which run on its GPU in stream order like every other encoder command. A command buffer holds the fences it
 * names in the app until it completes, so a release here (the frontend's NBFence dealloc) never takes one from work in flight. An app
 * without UG_FEATURE_FENCES makes none: NULL, and newFence is nil as before. */
NmbFence *nmb_fence_new(NmbDevice *device) {
    (void)device;
    if (!connected()) return NULL;
    if (!(g.features & UG_FEATURE_FENCES)) {
        set_error("nmb-remote: the app makes no fences (an app before task 12, or fences=0 in its ddgpu-trace.txt)");
        return NULL;
    }
    NmbFence *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->o = (struct obj){new_id(), K_FENCE, 1};
    if (!create(UG_FENCE_NEW, f->o.id, NULL, 0, NULL, 0)) {
        free(f);
        return NULL;
    }
    return f;
}
void nmb_fence_release(NmbFence *f) {
    if (!f) return;
    if (g.open && !g.dead) send_record(UG_RELEASE, 0, f->o.id, NULL, 0, NULL, 0);
    free(f);
}

/* A view keeps the app's view alive and is released like a texture; its descriptor is the parent's with the view's format and type. */
static NmbTexture *view(NmbTexture *parent, uint64_t format, uint64_t kind, const uint64_t levels[2], const uint64_t slices[2],
                        uint32_t flags, uint64_t swizzle) {
    if (!parent || !connected()) {
        set_error("nmb-remote: no texture");
        return NULL;
    }
    NmbTexture *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->o = (struct obj){new_id(), K_TEXTURE, 1};
    t->desc = parent->desc;
    t->desc.format = format;
    if (!(flags & 1)) {
        t->desc.type = kind;
        t->desc.levels = levels[1];
        t->desc.array_length = slices[1];
    }
    if (flags & 2) t->desc.swizzle = swizzle;
    // See "extended range": a view in one of those formats of a texture held as RGBA16Float is one too; other mixes go as they are.
    uint64_t wire = format;
    bool other = false;
    if (parent->xr && ug_xr_format(format)) {
        wire = UG_FMT_RGBA16F;
        t->xr = true;
        other = ug_xr_srgb(format) != ug_xr_srgb(parent->desc.format);
    } else if (parent->xr_over && ug_xr_format(format)) {   // the app views its stand-in as RGBA16Float
        t->xr_over = true;
        other = ug_xr_srgb(format) != ug_xr_srgb(parent->desc.format);
    } else {
        other = xr_held(parent) || ug_xr_format(format);
    }
    struct ug_texture_view v = {parent->o.id, flags, wire, kind, {levels[0], levels[1]}, {slices[0], slices[1]}, swizzle};
    if (!create(UG_TEXTURE_VIEW_NEW, t->o.id, &v, sizeof v, NULL, 0)) {
        free(t);
        return NULL;
    }
    if (t->xr) xr_count(&g.counts.xr_textures);
    if (other) xr_count(&g.counts.xr_other_views);
    if (parent->backing) {   // a view of a texture over a buffer shares the buffer's bytes too
        pthread_mutex_lock(&g.mu);
        parent->backing->holds++;
        pthread_mutex_unlock(&g.mu);
        t->backing = parent->backing;
        t->ycbcr = parent->ycbcr;   // gp47: a view of a video frame's texture is converted from the same bytes
        t->seed_fn = parent->seed_fn;
        t->seed_context = parent->seed_context;
    }
    return t;
}
NmbTexture *nmb_texture_new_view(NmbTexture *parent, uint64_t format, uint64_t kind, const uint64_t levels[2], const uint64_t slices[2],
                                 bool whole) {
    static const uint64_t none[2] = {0, 0};
    return view(parent, format, kind, levels ? levels : none, slices ? slices : none, whole ? 1u : 0u, 0);
}
NmbTexture *nmb_texture_new_view_swizzle(NmbTexture *parent, uint64_t format, uint64_t kind, const uint64_t levels[2],
                                         const uint64_t slices[2], uint64_t swizzle) {
    static const uint64_t none[2] = {0, 0};
    return view(parent, format, kind, levels ? levels : none, slices ? slices : none, 2u, swizzle);
}

/* requiredLinearTextureBytesPerRowForDescriptor: is asked per texture; the answers are kept per (format, width). */
uint64_t nmb_device_linear_bytes_per_row(const NmbDevice *device, uint64_t format, uint64_t width) {
    (void)device;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static struct { uint64_t format, width, value; } kept[64];
    static unsigned next;
    pthread_mutex_lock(&mu);
    for (unsigned i = 0; i < 64; i++) {
        if (kept[i].value && kept[i].format == format && kept[i].width == width) {
            const uint64_t value = kept[i].value;
            pthread_mutex_unlock(&mu);
            return value;
        }
    }
    pthread_mutex_unlock(&mu);
    struct ug_device_call d = {UG_DEVICE_LINEAR_BYTES_PER_ROW, 0, {format, width, 0, 0}};
    uint64_t value = 0;
    struct pending p;
    if (!call(UG_DEVICE_CALL, 0, &d, sizeof d, NULL, 0, &value, sizeof value, &p)) return 0;
    pthread_mutex_lock(&mu);
    kept[next++ % 64] = (typeof(kept[0])){format, width, value};
    pthread_mutex_unlock(&mu);
    return value;
}

/* A GPU copy that would need an extended-range texture's bytes converted (see "extended range"): refused, which fails the frontend's
 * command buffer. */
static bool xr_refuse(const char *what, const NmbTexture *t) {
    set_error("nmb-remote: %s: format %" PRIu64 " (extended range) is held as RGBA16Float in the app, and its bytes are not converted "
              "on the GPU", what, t->desc.format);
    xr_count(&g.counts.xr_refused);
    return false;
}

/* The encoder commands without records of their own: one UG_ENC_CALL each. */
static bool enc_call(NmbEncoder *e, uint32_t call_id, uint32_t o0, uint32_t o1, const uint64_t *args, size_t count) {
    struct ug_enc_call c = {call_id, {o0, o1, 0}, {0}};
    if (count > 14) return false;
    if (count) memcpy(c.args, args, count * sizeof *args);
    if (g.cfg.verbose) fprintf(stderr, "nmb-remote: encoder call %u (UG_CALL_*)\n", call_id);
    return encode(e, UG_ENC_CALL, &c, sizeof c, NULL, 0);
}
static uint64_t bits(float f) {
    uint32_t b;
    memcpy(&b, &f, sizeof b);
    return b;
}
bool nmb_encoder_set_sampler(NmbEncoder *e, uint32_t stage, NmbSampler *s, uint32_t index) {
    const uint64_t a[] = {stage, index};
    return enc_call(e, UG_CALL_SET_SAMPLER, s ? s->o.id : 0, 0, a, 2);
}
bool nmb_encoder_update_fence(NmbEncoder *e, NmbFence *f, uint64_t stages) {
    if (!f) {
        set_error("nmb-remote: no fence");
        return false;
    }
    return enc_call(e, UG_CALL_UPDATE_FENCE, f->o.id, 0, &stages, 1);
}
bool nmb_encoder_wait_fence(NmbEncoder *e, NmbFence *f, uint64_t stages) {
    if (!f) {
        set_error("nmb-remote: no fence");
        return false;
    }
    return enc_call(e, UG_CALL_WAIT_FENCE, f->o.id, 0, &stages, 1);
}
bool nmb_render_set_depth_stencil(NmbEncoder *e, NmbDepthStencil *s) { return enc_call(e, UG_CALL_SET_DEPTH_STENCIL, s ? s->o.id : 0, 0, NULL, 0); }
bool nmb_render_set_scissor(NmbEncoder *e, const uint64_t rect[4]) { return enc_call(e, UG_CALL_SET_SCISSOR, 0, 0, rect, 4); }
bool nmb_render_set_raster(NmbEncoder *e, uint64_t cull_mode, uint64_t winding, uint64_t fill_mode) {
    const uint64_t a[] = {cull_mode, winding, fill_mode};
    return enc_call(e, UG_CALL_SET_RASTER, 0, 0, a, 3);
}
bool nmb_render_set_stencil_reference(NmbEncoder *e, uint32_t front, uint32_t back) {
    const uint64_t a[] = {front, back};
    return enc_call(e, UG_CALL_SET_STENCIL_REFERENCE, 0, 0, a, 2);
}
bool nmb_render_set_blend_color(NmbEncoder *e, const float color[4]) {
    const uint64_t a[] = {bits(color[0]), bits(color[1]), bits(color[2]), bits(color[3])};
    return enc_call(e, UG_CALL_SET_BLEND_COLOR, 0, 0, a, 4);
}
bool nmb_render_set_depth_bias(NmbEncoder *e, float bias, float slope_scale, float clamp) {
    const uint64_t a[] = {bits(bias), bits(slope_scale), bits(clamp)};
    return enc_call(e, UG_CALL_SET_DEPTH_BIAS, 0, 0, a, 3);
}
bool nmb_render_draw_indexed(NmbEncoder *e, uint64_t primitive, uint32_t count, uint64_t index_type, NmbBuffer *indices, uint64_t offset,
                             uint32_t instances, int32_t base_vertex, uint32_t base_instance) {
    if (!e || !indices) return false;
    cb_track_read(e->cb, indices);
    const uint64_t a[] = {primitive, count, index_type, offset, instances, (uint64_t)(int64_t)base_vertex, base_instance};
    return enc_call(e, UG_CALL_DRAW_INDEXED, indices->o.id, 0, a, 7);
}
bool nmb_encoder_set_buffer_offset(NmbEncoder *e, uint32_t stage, uint64_t offset, uint32_t index) {
    const uint64_t a[] = {stage, offset, index};
    return enc_call(e, UG_CALL_SET_BUFFER_OFFSET, 0, 0, a, 3);
}
bool nmb_blit_copy_texture(NmbEncoder *e, NmbTexture *source, uint64_t source_slice, uint64_t source_level, const uint64_t source_origin[3],
                           const uint64_t size[3], NmbTexture *destination, uint64_t destination_slice, uint64_t destination_level,
                           const uint64_t destination_origin[3]) {
    if (!e || !source || !destination) return false;
    if (xr_held(source) != xr_held(destination)) return xr_refuse("a copy between textures", xr_held(source) ? source : destination);
    if (!ycbcr_sync(source)) return false;
    texture_track_read(e->cb, source);
    texture_track(e->cb, destination);
    const uint64_t a[] = {source_slice, source_level, source_origin[0], source_origin[1], source_origin[2], size[0], size[1], size[2],
                          destination_slice, destination_level, destination_origin[0], destination_origin[1], destination_origin[2]};
    return enc_call(e, UG_CALL_COPY_TEXTURE, source->o.id, destination->o.id, a, 13);
}
bool nmb_blit_buffer_to_texture_options(NmbEncoder *e, NmbBuffer *source, uint64_t offset, uint64_t bytes_per_row, uint64_t bytes_per_image,
                                        const uint64_t size[3], NmbTexture *destination, uint64_t slice, uint64_t level,
                                        const uint64_t origin[3], uint64_t options) {
    if (!e || !source || !destination) return false;
    if (xr_held(destination)) return xr_refuse("a copy from a buffer into a texture", destination);
    cb_track_read(e->cb, source);
    texture_track(e->cb, destination);
    const uint64_t a[] = {offset, bytes_per_row, bytes_per_image, size[0], size[1], size[2], slice, level, origin[0], origin[1], origin[2],
                          options};
    return enc_call(e, UG_CALL_BUFFER_TO_TEXTURE, source->o.id, destination->o.id, a, 12);
}
bool nmb_blit_buffer_to_texture(NmbEncoder *e, NmbBuffer *source, uint64_t offset, uint64_t bytes_per_row, uint64_t bytes_per_image,
                                const uint64_t size[3], NmbTexture *destination, uint64_t slice, uint64_t level, const uint64_t origin[3]) {
    return nmb_blit_buffer_to_texture_options(e, source, offset, bytes_per_row, bytes_per_image, size, destination, slice, level, origin, 0);
}
bool nmb_blit_texture_to_buffer_options(NmbEncoder *e, NmbTexture *source, uint64_t slice, uint64_t level, const uint64_t origin[3],
                                        const uint64_t size[3], NmbBuffer *destination, uint64_t offset, uint64_t bytes_per_row,
                                        uint64_t bytes_per_image, uint64_t options) {
    if (!e || !source || !destination) return false;
    if (xr_held(source)) return xr_refuse("a copy from a texture into a buffer", source);
    if (!ycbcr_sync(source)) return false;
    cb_track(e->cb, destination);
    texture_track_read(e->cb, source);
    const uint64_t a[] = {slice, level, origin[0], origin[1], origin[2], size[0], size[1], size[2], offset, bytes_per_row, bytes_per_image,
                          options};
    return enc_call(e, UG_CALL_TEXTURE_TO_BUFFER, source->o.id, destination->o.id, a, 12);
}
bool nmb_blit_texture_to_buffer(NmbEncoder *e, NmbTexture *source, uint64_t slice, uint64_t level, const uint64_t origin[3],
                                const uint64_t size[3], NmbBuffer *destination, uint64_t offset, uint64_t bytes_per_row,
                                uint64_t bytes_per_image) {
    return nmb_blit_texture_to_buffer_options(e, source, slice, level, origin, size, destination, offset, bytes_per_row, bytes_per_image, 0);
}
bool nmb_render_set_depth_clip_mode(NmbEncoder *e, uint64_t mode) { return enc_call(e, UG_CALL_SET_DEPTH_CLIP_MODE, 0, 0, &mode, 1); }
bool nmb_encoder_memory_barrier(NmbEncoder *e, uint64_t after_stages, uint64_t before_stages) {
    const uint64_t a[] = {after_stages, before_stages};
    return enc_call(e, UG_CALL_MEMORY_BARRIER, 0, 0, a, 2);
}
bool nmb_blit_generate_mipmaps(NmbEncoder *e, NmbTexture *t) {
    if (!e || !t) return false;
    texture_track(e->cb, t);
    return enc_call(e, UG_CALL_GENERATE_MIPMAPS, t->o.id, 0, NULL, 0);
}
bool nmb_encoder_use_resource(NmbEncoder *e, const NmbBuffer *b, const NmbTexture *t, uint64_t usage, uint64_t stages) {
    if (!e) return false;
    const bool write = usage & 2;   // MTLResourceUsageWrite (gp48)
    if (b) cb_track_as(e->cb, b, write);
    if (t && t->backing) cb_track_as(e->cb, t->backing, write);
    if (!ycbcr_sync((NmbTexture *)t)) return false;
    const uint64_t a[] = {usage, stages};
    return enc_call(e, UG_CALL_USE_RESOURCE, b ? b->o.id : 0, t ? t->o.id : 0, a, 2);
}

/* ---- calls a Metal frontend makes that need no record of their own (phase 1b, AVFRemoteMetal.bundle) ---- */

NmbQueue *nmb_queue_new_with_max_command_buffer_count(NmbDevice *device, size_t count) {
    (void)count;   // the app's queue takes as many as the guest sends
    return nmb_queue_new(device);
}
/* MTLPipelineOption bits only ask for reflection, which the guest does not get yet; binary archives are not forwarded. */
NmbRenderPipeline *nmb_render_pipeline_new_with_options(NmbDevice *device, const struct NmbRenderPipelineDescriptor *desc,
                                                        const struct NmbPipelineOptions *options) {
    if (options && options->archive_count) {
        set_error("nmb-remote: binary archives are not forwarded");
        return NULL;
    }
    return nmb_render_pipeline_new(device, desc);
}
NmbComputePipeline *nmb_compute_pipeline_new_with_options(NmbDevice *device, NmbFunction *fn, const struct NmbPipelineOptions *options) {
    if (options && options->archive_count) {
        set_error("nmb-remote: binary archives are not forwarded");
        return NULL;
    }
    return nmb_compute_pipeline_new(device, fn);
}
NmbComputePipeline *nmb_compute_pipeline_new_with_descriptor(NmbDevice *device, const struct NmbComputePipelineDescriptor *desc,
                                                             const struct NmbPipelineOptions *options) {
    if (!desc || desc->indirect || desc->adding_binary_functions) {
        set_error("nmb-remote: indirect and binary-function pipelines are not forwarded yet");
        return NULL;
    }
    if (!desc->linked_count && !desc->private_linked_count) return nmb_compute_pipeline_new_with_options(device, desc->function, options);
    // linked functions (gp45): see "linked functions"
    if (options && options->archive_count) {
        set_error("nmb-remote: binary archives are not forwarded");
        return NULL;
    }
    if (!desc->function) {
        set_error("nmb-remote: no function");
        return NULL;
    }
    const uint64_t counts[4] = {desc->linked_count, desc->private_linked_count, 0, 0};
    NmbFunction *const *const lists[4] = {desc->linked, desc->private_linked, NULL, NULL};
    size_t bytes = 0;
    void *tail = linked_tail(NULL, counts, lists, &bytes);
    if (!tail) return NULL;
    struct ug_compute_linked c = {.function = desc->function->o.id, .max_threads = desc->max_threads,
                                  .multiple_of_execution_width = desc->multiple_of_execution_width,
                                  .max_call_stack_depth = desc->max_call_stack_depth};
    uint32_t id = new_id();
    uint64_t facts[2] = {0};
    struct pending p;
    const bool ok = call(UG_COMPUTE_PIPELINE_LINKED, id, &c, sizeof c, tail, bytes, facts, sizeof facts, &p);
    free(tail);
    if (!ok) {
        refused_linked(counts, false);
        return NULL;
    }
    xr_count(&g.counts.linked_pipelines);   // under g.mu, as the xr counts
    NmbComputePipeline *pipeline = calloc(1, sizeof *pipeline);
    if (!pipeline) return NULL;
    pipeline->o = (struct obj){id, K_COMPUTE_PIPELINE, 1};
    pipeline->max_threads = facts[0];
    pipeline->execution_width = facts[1];
    return pipeline;
}
bool nmb_command_buffer_on_scheduled(NmbCommandBuffer *cb, void (*handler)(void *context), void *context) {
    if (!cb || !handler) return false;
    pthread_mutex_lock(&g.mu);
    bool ok = true;
    if (cb->scheduled_queued) {
        queue_callback_locked(handler, context);
    } else {
        struct handler *scheduled = realloc(cb->scheduled, (cb->scheduled_count + 1) * sizeof *scheduled);
        if (scheduled) {
            cb->scheduled = scheduled;
            cb->scheduled[cb->scheduled_count++] = (struct handler){handler, context};
        } else {
            ok = false;
        }
    }
    pthread_mutex_unlock(&g.mu);
    return ok;
}
bool nmb_command_buffer_enqueue(NmbCommandBuffer *cb) {
    if (!cb) return false;
    pthread_mutex_lock(&g.mu);
    if (cb->status == 0) cb->status = 1;   // MTLCommandBufferStatusEnqueued; the app orders by commit
    pthread_mutex_unlock(&g.mu);
    return true;
}
/* Scheduled means the commit record went to the app; the handlers themselves run on the callback thread. A command buffer that wrote
 * an IOSurface waits for its write-back when present_after_write_back is set (see "presentation"), unless it goes in flight.
 *
 * ---- frames in flight (gp48) ----
 * In WS2 the wait above bounded WindowServer's composite loop: gp46's frames were the guest's encode and commit, then this wait for
 * the round trip (the commit's records to the app, its executor, the run, the write-back, UG_CB_DONE back), then the swap, and
 * SkyLight starts the next frame at a VBL slot, so the two add up and round up to three VBL periods (11 a second at 30 Hz). The wait
 * is for DroidVMDisplay, which reads the swapped framebuffer's pages; but with WS2 the app shows the display's framebuffers itself
 * and never writes their pages back (UG_OBJECT_DISPLAY), and Metal's own contract (waitUntilScheduled is not waitUntilCompleted:
 * buffers are reused after the completion handlers, which still wait for UG_CB_DONE) needs nothing more. So with config flight and an
 * app that offers it (UG_FEATURE_DISPLAY_FLIGHT, asked in features_query), a presentation whose command buffer writes a display
 * framebuffer and nothing else of the caller's pages (no other surface, no other no-copy buffer: cb_track_as counts every call that
 * may write; a render stage's texture binds and the copies' sources read) is sent at once with UG_PRESENT_AFTER and the command
 * buffer's id, and the app waits for that completion before it shows the frame (ddgpu.c, "frames in flight"), so the guest encodes
 * the next frame while the app runs this one. At most cfg.flight of them stay not done when this returns: a later presentation first
 * waits for the older ones (bounded by reply_timeout_ms, counted). The rest wait as before and are counted by why. The app answers
 * UG_DISPLAY_FLIGHT_LATE when its wait ran out; after FLIGHT_LATE_LIMIT of those frames in flight are off for the process. */
static void flight_wait_locked(void) {
    if (g.flight_pending < g.cfg.flight) return;
    const uint64_t began = mono_us();
    struct timespec deadline;
    deadline_after(&deadline, g.cfg.reply_timeout_ms ? g.cfg.reply_timeout_ms : 120000);
    bool late = false;
    while (g.cfg.flight && g.flight_pending >= g.cfg.flight && !g.dead && !late)
        late = pthread_cond_timedwait(&g.cv, &g.mu, &deadline) == ETIMEDOUT;
    const uint64_t waited = mono_us() - began;
    g.display.flight_waits++;
    g.display.flight_wait_us += waited;
    if (waited > g.display.flight_wait_worst_us) g.display.flight_wait_worst_us = waited;
    if (late && g.cfg.flight && g.flight_pending >= g.cfg.flight && g.present_timeouts++ < 4)
        fprintf(stderr, "nmb-remote: an earlier presentation's command buffer was not done in %.1f s: this one goes on anyway\n",
                waited / 1e6);
}
bool nmb_command_buffer_wait_scheduled(NmbCommandBuffer *cb) {
    if (!cb) return false;
    send_flush();   // see "the send buffer"
    pthread_mutex_lock(&g.mu);
    while (cb->committed && cb->sending) pthread_cond_wait(&g.cv, &g.mu);
    bool ok = cb->committed;
    const bool waits = ok && cb->native && g.cfg.present_after_write_back && !cb->done;
    bool flight = false;   // see "frames in flight"
    if (waits && g.display.framebuffers && !g.display.refused && g.display.flight == 1 && g.cfg.flight) {
        if (cb->writes_other) g.display.flight_other_surface++;
        else if (!cb->writes_display) g.display.flight_no_display++;
        else flight = true;
    }
    if (flight) {
        flight_wait_locked();
        flight = g.cfg.flight && !cb->done && !g.dead;   // switched off meanwhile, or done: as below
        if (flight) {
            cb->in_flight = true;
            g.flight_pending++;
            g.display.in_flight++;
        }
    }
    if (waits && !flight) {
        const uint64_t began = mono_us();
        struct timespec deadline;
        deadline_after(&deadline, g.cfg.reply_timeout_ms ? g.cfg.reply_timeout_ms : 120000);
        bool late = false;
        while (!cb->done && !late) late = pthread_cond_timedwait(&g.cv, &g.mu, &deadline) == ETIMEDOUT;
        const uint64_t waited = mono_us() - began;
        g.presents++;
        g.present_us += waited;
        if (waited > g.present_worst_us) g.present_worst_us = waited;
        if (late && !cb->done && g.present_timeouts++ < 4)
            fprintf(stderr, "nmb-remote: a presentation's write-back did not come in %.1f s: it is called scheduled anyway\n", waited / 1e6);
    }
    /* The display shown by the app (see "the display"): each presentation, once its command buffer is done (or with UG_PRESENT_AFTER
     * naming it), tells the app to show it. */
    const bool show = ok && cb->native && g.display.framebuffers && !g.display.refused;
    const struct ug_present present = {show ? ++g.display_frame : 0, flight ? UG_PRESENT_AFTER : 0};
    const uint32_t id = flight ? cb->o.id : 0;
    if (show) g.display.presents++;
    pthread_mutex_unlock(&g.mu);
    if (show) send_record_now(UG_DISPLAY_PRESENT, 0, id, &present, sizeof present, NULL, 0);
    if (!ok) set_error("nmb-remote: wait for scheduling on an uncommitted command buffer");
    return ok;
}
/* MTLCommandBufferErrorInternal for a failed command buffer: the app sends the runtime's text, not its code. */
uint64_t nmb_command_buffer_metal_error_code(const NmbCommandBuffer *cb) {
    pthread_mutex_lock(&g.mu);
    uint64_t code = cb && cb->status == 5 ? 1 : 0;
    pthread_mutex_unlock(&g.mu);
    return code;
}
/* The app's command buffer already holds every object its records name until it completes. */
bool nmb_command_buffer_keep(const NmbCommandBuffer *cb, const void *object, uint32_t kind) {
    (void)object;
    (void)kind;
    return cb != NULL;
}
/* Whether the command buffer's work may touch the resource: -1, unknown (the caller waits), unless it is done. */
int nmb_command_buffer_uses_buffer(const NmbCommandBuffer *cb, const NmbBuffer *b) {
    (void)b;
    pthread_mutex_lock(&g.mu);
    int uses = !cb || cb->done || !cb->committed ? 0 : -1;
    pthread_mutex_unlock(&g.mu);
    return uses;
}
int nmb_command_buffer_uses_texture(const NmbCommandBuffer *cb, const NmbTexture *t) {
    (void)t;
    return nmb_command_buffer_uses_buffer(cb, NULL);
}

/* The stubs of the calls above all this (metal/gen-stubs.py) report here: the first call of each on stderr, and every call counted. */
enum { STUB_SLOTS = 512 };
static struct { const char *_Atomic name; _Atomic uint64_t calls; } stub_calls[STUB_SLOTS];
static _Atomic uint64_t stub_calls_total;
void nmb_remote_unimplemented(const char *name, unsigned index) {
    atomic_fetch_add(&stub_calls_total, 1);
    if (index >= STUB_SLOTS) return;
    const char *expected = NULL;
    if (atomic_compare_exchange_strong(&stub_calls[index].name, &expected, name))
        fprintf(stderr, "nmb-remote: %s is not forwarded to the app (stub, first call)\n", name);
    atomic_fetch_add(&stub_calls[index].calls, 1);
}
/* The same for a stub whose answer is a refusal (NULL or false): its name becomes the bridge's error, which the frontend quotes in what it
 * refuses (and the census, metal/avf-ca-census.m, reports). */
void nmb_remote_refused(const char *name, unsigned index) {
    nmb_remote_unimplemented(name, index);
    set_error("%s is not forwarded to the app (a stub)", name);
}
size_t nmb_remote_unimplemented_report(char *out, size_t size) {
    size_t at = 0;
    if (out && size) out[0] = 0;
    for (unsigned i = 0; i < STUB_SLOTS; i++) {
        const char *name = atomic_load(&stub_calls[i].name);
        if (!name) continue;
        int n = snprintf(out && at < size ? out + at : NULL, out && at < size ? size - at : 0, "%s%s x%" PRIu64, at ? ", " : "", name,
                         atomic_load(&stub_calls[i].calls));
        if (n > 0) at += (size_t)n;
    }
    return at;
}
uint64_t nmb_remote_unimplemented_calls(void) { return atomic_load(&stub_calls_total); }

/* For a caller that has only the frontend's device object: the end of the session, as nmb_device_release. */
void nmb_remote_disconnect(void) { nmb_device_release(&g.device); }

/* ---- the rest of nmb-remote.h ---- */

bool nmb_remote_ping(NmbDevice *device, const void *payload, size_t length, uint64_t *app_us) {
    (void)device;
    struct pending p;
    uint8_t echo[4096];
    void *dst = length <= sizeof echo ? echo : NULL;
    if (!call(UG_PING, 0, payload, length, NULL, 0, dst, dst ? sizeof echo : 0, &p)) return false;
    if (dst != echo) free(p.owned);
    if (app_us) *app_us = p.app_us;
    return true;
}

void nmb_remote_counts(struct nmb_remote_counts *out) {
    pthread_mutex_lock(&g.mu);
    *out = g.counts;
    pthread_mutex_unlock(&g.mu);
}

void nmb_remote_health(struct nmb_remote_health *out) {
    memset(out, 0, sizeof *out);
    const uint64_t last = atomic_load(&g.last_received_us);
    pthread_mutex_lock(&g.mu);
    const uint64_t now = mono_us();   // after the lock: a commit made while it waited is not in the future (gp19's "oldest 18446744073709.4 s")
    out->open = g.open;
    out->dead = g.dead;
    out->completed = g.cb_completed;
    out->failed = g.cb_failed;
    for (uint32_t i = 0; i < g.table_capacity; i++) {
        const NmbCommandBuffer *cb = (const NmbCommandBuffer *)table_get_locked(i, K_COMMAND_BUFFER);
        if (!cb || !cb->committed || cb->done) continue;
        out->in_flight++;
        const uint64_t waited = now > cb->commit_us ? now - cb->commit_us : 0;
        if (waited > out->oldest_in_flight_us) out->oldest_in_flight_us = waited;
    }
    /* The IOSurface imports alive and the write-backs into them (whose they are: nmb_remote_surface_groups). WS1 part 6 also had the
     * largest imports here, taken for the display's framebuffers; gp16's largest (6684 KiB) was not one, and never written back. */
    for (uint32_t i = 0; i < g.table_capacity; i++) {
        const NmbBuffer *b = (const NmbBuffer *)table_get_locked(i, K_BUFFER);
        if (!b || !b->surface) continue;
        out->surfaces++;
        out->surface_write_backs += b->surface_write_backs;
    }
    out->skips = g.skips;
    out->skipped_bytes = g.skipped_bytes;
    out->presents = g.presents;
    out->present_us = g.present_us;
    out->present_worst_us = g.present_worst_us;
    out->present_timeouts = g.present_timeouts;
    pthread_mutex_unlock(&g.mu);
    out->since_received_us = last && now > last ? now - last : 0;
    out->no_copy_buffers = atomic_load(&g.no_copy_buffers);
    out->no_copy_bytes = atomic_load(&g.no_copy_bytes);
}

/* ---- purgeable memory ----
 * Nothing the remote bridge holds is ever discarded. libnmb discards a buffer, texture or heap of its own memory that its caller made
 * Volatile or Empty, but the states set here are not forwarded to the app, so the app's objects stay NonVolatile there and the guest's
 * copies (the shadows, the contents of shared buffers) are never dropped. nmb_device_purge_pending is the frontend's question "may a
 * later pass discard something?": zero is the true answer, and the frontend's age timer, which runs only while it is not zero, never
 * starts (WS1 part 4's census met it once, after the frame, from an NBTexture over a buffer going away). nmb_device_purge, the pass
 * the timer and the memory pressure handler make, discards nothing and says so. What setPurgeableState: asks is kept per object so
 * the answer is Metal's: the state before the call (NonVolatile at first), KeepCurrent a query, and Volatile asked of an Empty object
 * leaves it Empty. An Empty answer tells the caller its contents may be gone; here they are not, which only costs it a redraw. */
static uint64_t purgeable_state(uint8_t *kept, uint64_t state) {
    if (state < 1 || state > 4) {   // MTLPurgeableState: KeepCurrent 1, NonVolatile 2, Volatile 3, Empty 4
        set_error("nmb-remote: purgeable state %" PRIu64 " is not one of Metal's", state);
        return 0;
    }
    pthread_mutex_lock(&g.mu);
    const uint64_t before = *kept ? *kept : 2;
    if (state != 1 && !(before == 4 && state == 3)) *kept = (uint8_t)state;
    pthread_mutex_unlock(&g.mu);
    return before;
}
uint64_t nmb_buffer_set_purgeable_state(const NmbBuffer *b, uint64_t state) {
    if (!b) return 0;
    return purgeable_state(&((NmbBuffer *)b)->purgeable, state);
}
uint64_t nmb_texture_set_purgeable_state(const NmbTexture *t, uint64_t state) {
    if (!t) return 0;
    return purgeable_state(&((NmbTexture *)t)->purgeable, state);
}
uint64_t nmb_device_purge(const NmbDevice *device, uint32_t cause, uint64_t idle_ms) {
    (void)device, (void)cause, (void)idle_ms;
    return 0;
}
uint64_t nmb_device_purge_pending(const NmbDevice *device) {
    (void)device;
    return 0;
}
/* A purge hold (the frontend's purgeHold:, around a use that must find the object's memory) answers whether the object was discarded
 * as the hold began: never here. */
bool nmb_buffer_hold(const NmbBuffer *b) {
    (void)b;
    return false;
}
void nmb_buffer_unhold(const NmbBuffer *b) { (void)b; }
bool nmb_texture_hold(const NmbTexture *t) {
    (void)t;
    return false;
}
void nmb_texture_unhold(const NmbTexture *t) { (void)t; }

/* ---- surfaces, heaps, patches ----
 * The frontend names an IOSurface import's seed reader (IOSurfaceGetSeed of the surface it retains until the buffer's release) and
 * tells a texture over a surface the seed it last saw: libnmb uses them to see the CPU's writes to the surface. Here the commit
 * compares the pages themselves (sync_buffer_locked), so only the hand-off reads the seed (see "surface hand-off"; it also names an
 * import of all of a surface's pages to the app, or takes note of one). The call marks the buffer as a surface, which
 * nmb_remote_health counts, and asks the caller about the surface (the configuration's describe_surface, with the context, which is
 * the IOSurface, retained by the frontend at that moment): its name puts the import's write-backs under that name for
 * nmb_remote_surface_groups (WindowServer labels its surfaces, so the names say which are the display's framebuffers), and a surface
 * the caller keeps in the app is told so at once (UG_OBJECT_KEEP: the app sends no write-back for it; what the GPU writes stays for
 * the GPU's later reads, and the CPU here keeps seeing what it last put there). Heaps are not forwarded: QuartzCore's MetalContext
 * asks for its transient and persistent surface heaps (update_surface_heap) and, refused, makes those textures on the device instead
 * (its "_heap-miss" path), as gp14's WindowServer did; the frontend says each refusal ("heap refused", 146 times in gp16's 180 s).
 * A function's patch type is MTLPatchTypeNone: tessellation is not forwarded, so no function here takes patches. */
bool nmb_buffer_set_surface_seed_source(NmbBuffer *b, NmbSurfaceSeedFn surface_seed, const void *surface_context) {
    if (!b) return false;
    struct nmb_remote_surface_info info;
    memset(&info, 0, sizeof info);
    if (g.cfg.describe_surface && surface_context) g.cfg.describe_surface(surface_context, &info);
    info.name[sizeof info.name - 1] = 0;
    const char *name = info.name[0] ? info.name : "(unnamed)";
    bool send_keep = false, send_display = false, send_surface = false;
    pthread_mutex_lock(&g.mu);
    if (!b->surface) {   // the frontend names a buffer's source once; a second call keeps the first name
        b->surface = true;
        b->surface_context = surface_context;
        b->surface_seed = surface_seed;
        b->surface_id = info.id;
        b->drawable = !strcmp(name, "CAMetalLayer Display Drawable");   // gp56: QuartzCore names its CAMetalLayer surfaces so
        int at = -1;
        for (uint32_t i = 0; i < g.group_count; i++)
            if (!strcmp(g.groups[i].s.name, name)) at = (int)i;
        if (at < 0 && g.group_count < NMB_REMOTE_SURFACE_GROUPS) {
            at = (int)g.group_count++;
            snprintf(g.groups[at].s.name, sizeof g.groups[at].s.name, "%s",
                     at == NMB_REMOTE_SURFACE_GROUPS - 1 ? "(other names)" : name);
        }
        if (at < 0) at = NMB_REMOTE_SURFACE_GROUPS - 1;
        struct nmb_remote_surface_group *gr = &g.groups[at].s;
        b->group = at;
        gr->width = info.width, gr->height = info.height, gr->format = info.format;
        gr->imports++;
        gr->alive++;
        gr->alive_bytes += b->length;
        if (info.display && b->contents && !g.display.refused && info.width && info.height && info.width <= 0xffff &&
            info.height <= 0xffff && (info.format == UG_FOURCC_BGRA || info.format == UG_FOURCC_RGBA) &&
            (uint64_t)info.bytes_per_row * info.height <= b->length) {
            b->keep = b->display = send_display = true;
            gr->kept++;
            gr->displayed++;
            g.display.framebuffers++;
        } else if (info.keep && b->contents) {
            b->keep = send_keep = true;
            gr->kept++;
        }
        /* The hand-off (see "surface hand-off"): an import of all of the surface's pages that the app writes back into */
        const bool whole = g.handoff_token && b->contents && !b->keep && surface_seed && surface_context && info.id &&
                           info.base == b->contents && info.alloc_size == b->length;
        if (whole && g.cfg.handoff_produce && g.cfg.stamp_surface) {
            b->handoff_named = send_surface = true;
            g.counts.handoff_surfaces++;
        }
        if (whole && g.cfg.handoff_consume && g.cfg.read_stamp) b->handoff_whole = true;
    }
    pthread_mutex_unlock(&g.mu);
    if (send_surface) {
        struct ug_object_call o = {UG_OBJECT_SURFACE, 0, {info.id, 0}};
        send_record(UG_OBJECT_CALL, 0, b->o.id, &o, sizeof o, NULL, 0);
    }
    if (send_display) {
        struct ug_object_call o = {UG_OBJECT_DISPLAY, 0, {1 | (uint64_t)info.format << 32,
                                                          info.width | info.height << 16 | (uint64_t)info.bytes_per_row << 32}};
        send_record(UG_OBJECT_CALL, 0, b->o.id, &o, sizeof o, NULL, 0);
    } else if (send_keep) {
        struct ug_object_call o = {UG_OBJECT_KEEP, 0, {1, 0}};
        send_record(UG_OBJECT_CALL, 0, b->o.id, &o, sizeof o, NULL, 0);
    }
    return true;
}

/* ---- the display (WS2 part 1) ----
 * WindowServer's caller (AVFRemoteMetal, avf-gpu-ws=2) says which surface imports are the display's framebuffers (describe_surface's
 * display: those WindowServer names 'CA Framebuffer'). The app shows them itself instead of writing them back (UG_OBJECT_DISPLAY):
 * gp27 sent 279 MiB of them down in 180 s, 12-26 ms a command buffer at 70-80 MiB/s, for the guest's display driver to copy and its
 * display stream to bring back to the app as tiles. Each presentation (a command buffer that wrote an IOSurface, waited for at
 * waitUntilScheduled: SkyLight's commitAndWaitUntilSubmitted before its swap; see "presentation") still waits until that command
 * buffer is done, which the other surfaces' write-backs need and which keeps CoreAnimation a frame at most ahead of the app; then it
 * sends UG_DISPLAY_PRESENT, and the app shows the framebuffer that command buffer (or one before it) wrote. The answer (UG_PRESENTED,
 * id 0) is counted, not waited for. The guest's own copy of a framebuffer keeps what the CPU last put there (nothing, for CA's), so
 * its display driver shows a still picture under the app's surface; the surfaces read on the CPU here (screenshots' capture surfaces,
 * snapshots) are written back as before. An app that refuses the mark (an app before WS2) writes back as before; the first refusal
 * stops the marks and the presentations (on_failed). */
void nmb_remote_display(struct nmb_remote_display *out) {
    pthread_mutex_lock(&g.mu);
    *out = g.display;
    pthread_mutex_unlock(&g.mu);
}

/* What the app's write-back compares (WS1 part 9; ddgpu-wire.h, UG_OBJECT_WRITE_BACK): mode UG_WB_HELD every shared buffer a command
 * buffer holds (as before), UG_WB_WRITTEN those its commands may write, UG_WB_RANGES (the app's default) only the bytes they may
 * write; every `every` command buffers (0: the app's 30) one compares all it holds and counts what changed outside the ranges. An
 * app before part 9 refuses the call (one UG_OBJECT_FAILED, logged and counted) and goes on comparing every buffer held. */
bool nmb_remote_set_write_back(uint32_t mode, uint32_t every) {
    if (mode > UG_WB_RANGES) return false;
    struct ug_object_call o = {UG_OBJECT_WRITE_BACK, 0, {mode, every}};
    return send_record(UG_OBJECT_CALL, 0, 0, &o, sizeof o, NULL, 0);
}

size_t nmb_remote_surface_groups(struct nmb_remote_surface_group *out, size_t most) {
    const uint64_t now = mono_us();
    pthread_mutex_lock(&g.mu);
    const size_t count = g.group_count;
    struct nmb_remote_surface_group all[NMB_REMOTE_SURFACE_GROUPS];
    for (size_t i = 0; i < count; i++) {
        all[i] = g.groups[i].s;
        all[i].written = g.groups[i].last_written != 0;
        all[i].last_written_us = all[i].written && now > g.groups[i].last_written ? now - g.groups[i].last_written : 0;
    }
    pthread_mutex_unlock(&g.mu);
    for (size_t i = 1; i < count; i++)   // most bytes written back first (insertion sort: at most 32)
        for (size_t j = i; j > 0 && all[j].written_bytes > all[j - 1].written_bytes; j--) {
            const struct nmb_remote_surface_group t = all[j];
            all[j] = all[j - 1];
            all[j - 1] = t;
        }
    for (size_t i = 0; i < count && i < most; i++) out[i] = all[i];
    return count;
}
void nmb_texture_set_surface_seed(const NmbTexture *t, uint32_t seed) { (void)t, (void)seed; }

/* The bytes a texture of this descriptor takes, as an estimate made here (no round trip): every level of every slice, at the format's
 * bytes per pixel (4 for a format not below, compressed ones among them), rounded up to 16 KiB. The frontend answers allocatedSize
 * with it and counts it for purgeable memory; heapTextureSizeAndAlignWithDescriptor: answers it too, although heaps are refused, so
 * that Metal Performance Shaders, which sizes its heaps from it, sees a size and not the zero gp16's stub gave. */
static uint64_t format_bytes(uint64_t format) {
    switch (format) {
    case 250: return 2;                         // Depth16Unorm
    case 252: case 255: case 262: return 4;     // Depth32Float, Depth24Unorm_Stencil8, X24_Stencil8
    case 253: return 1;                         // Stencil8
    case 260: case 261: return 8;               // Depth32Float_Stencil8, X32_Stencil8
    case 550: case 551: return 5;               // RGB10A8_2P_XR10 and its sRGB twin: a colour word and an alpha byte
    case 552: case 553: return 8;               // BGRA10_XR, BGRA10_XR_sRGB
    case 554: case 555: return 4;               // BGR10_XR, BGR10_XR_sRGB
    }
    if (format >= 1 && format < 20) return 1;   // A8, R8
    if (format >= 20 && format < 50) return 2;  // R16, RG8, the packed 16-bit formats
    if (format >= 50 && format < 100) return 4; // R32, RG16, RGBA8, BGRA8, RGB10A2, RG11B10, RGB9E5
    if (format >= 100 && format < 120) return 8;    // RG32, RGBA16
    if (format >= 120 && format < 130) return 16;   // RGBA32
    return 4;
}
static uint64_t texture_bytes_estimate(const struct NmbTextureDescriptor *d) {
    const uint64_t bpp = format_bytes(d->format), levels = d->levels ? d->levels : 1;
    const uint64_t faces = d->type == 5 || d->type == 6 ? 6 : 1;   // MTLTextureType: 5 cube, 6 cube array
    uint64_t total = 0;
    for (uint64_t l = 0; l < levels && l < 32; l++) {
        const uint64_t w = d->width >> l ? d->width >> l : 1, h = d->height >> l ? d->height >> l : 1, z = d->depth >> l ? d->depth >> l : 1;
        total += w * h * z * bpp;
    }
    total *= faces * (d->array_length ? d->array_length : 1) * (d->samples ? d->samples : 1);
    return (total + 16383) & ~(uint64_t)16383;
}
uint64_t nmb_texture_allocated_size(const NmbTexture *t) { return t ? texture_bytes_estimate(&t->desc) : 0; }
bool nmb_device_heap_texture_size_and_align(const NmbDevice *device, const struct NmbTextureDescriptor *desc, uint64_t out[2]) {
    (void)device;
    if (!desc || !out || !desc->width) {
        set_error("nmb-remote: no texture descriptor");
        return false;
    }
    out[0] = texture_bytes_estimate(desc);
    out[1] = 16384;
    return true;
}
NmbHeap *nmb_heap_new(NmbDevice *device, uint64_t type, uint64_t size, uint64_t options) {
    (void)device, (void)type, (void)size, (void)options;
    set_error("nmb-remote: heaps are not forwarded to the app (QuartzCore makes its surfaces' textures on the device instead)");
    return NULL;
}
uint64_t nmb_function_patch_type(const NmbFunction *f) {
    (void)f;
    return 0;
}
