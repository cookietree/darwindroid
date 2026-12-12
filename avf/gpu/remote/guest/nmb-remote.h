/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The guest's remote NativeMetal bridge (nmb-remote.c): a subset of AdrenoMetal's bridge C ABI (bridge/NativeMetalObjects.h, the
 * licensed pin) whose calls run in the DarwinDroid app's libnmb.so over AF_VSOCK (../ddgpu-wire.h), plus the few calls below that only a
 * remote bridge has. Everything not listed in nmb-remote.c's table of contents is absent: a caller links against this stub alone. */
#ifndef NMB_REMOTE_H
#define NMB_REMOTE_H
#include "NativeMetalObjects.h"
#include "ddgpu-wire.h"
#ifdef __cplusplus
extern "C" {
#endif

/* What the caller says of an IOSurface the frontend imports (nmb_buffer_set_surface_seed_source, whose context is the surface): its
 * name for the accounting by name (nmb_remote_surface_groups; "" counts as unnamed), its IOSurface id and shape, and whether what the
 * GPU writes into it stays in the app (UG_OBJECT_KEEP: no write-back; the guest's copy keeps what the CPU last put there). */
struct nmb_remote_surface_info {
    char name[48];
    uint32_t id, width, height, format;
    const void *base;           /* the hand-off (gp46): IOSurfaceGetBaseAddress and IOSurfaceGetAllocSize; an import of alloc_size */
    uint64_t alloc_size;        /* bytes at base is of all of the surface's pages */
    bool keep;
    /* WS2 part 1: one of the display's framebuffers, which the app shows itself (UG_OBJECT_DISPLAY; kept in the app too), and its
     * rows' length, which the app needs for that */
    bool display;
    uint32_t bytes_per_row;
};
/* The surface hand-off (gp46; nmb-remote.c, "surface hand-off"): what an app's process leaves on an IOSurface after a write-back into
 * it (its value "DarwinDroidGpuHandoff"): magic NMB_REMOTE_STAMP_MAGIC (0: no stamp), the session in the app and the app's token
 * (UG_HANDOFF_QUERY), the surface's seed (IOSurfaceGetSeed) right after the write-back, the buffer it came into (its id), and that
 * buffer's write-backs so far (each stamp differs from the one before). gp50 (task 13): stamped_us, the low 32 bits of the
 * producer's CLOCK_MONOTONIC in µs when it stamped (one clock for the guest's processes; 0 from a producer before gp50), which
 * WindowServer holds against its own at the hand-off: how long the frame waited to be composited. */
#define NMB_REMOTE_STAMP_MAGIC 0x55584831u   /* 'UXH1' */
struct nmb_remote_stamp { uint32_t magic, session; uint64_t token; uint32_t seed, buffer, generation, stamped_us; };
struct nmb_remote_config {
    uint32_t port;              /* the vsock port to listen on; 0: $AVF_GPU_PORT (PORT, or FIRST-LAST for a pool), else UG_DEFAULT_PORT */
    uint32_t port_last;         /* with port, a pool: the first of port..port_last that no other process holds (its listening
                                 * socket or its connection); 0 (or not above port): port alone */
    uint32_t window, chunk;     /* app-to-guest flow control to ask for, bytes; window 0 turns it off, UINT32_MAX means the default */
    uint32_t accept_timeout_ms; /* how long nmb_device_open waits for the app; 0 waits without a bound */
    uint32_t reply_timeout_ms;  /* how long a call waits for its answer; 0: 120 s */
    bool sync_creations;        /* every creation waits for the app's answer (its failure is then the creating call's) */
    bool verbose;               /* log every record */
    bool present_after_write_back;  /* nmb_command_buffer_wait_scheduled of a command buffer that wrote an IOSurface waits until it is
                                     * done, its write-back in the surface (WindowServer: SkyLight swaps after it; nmb-remote.c,
                                     * "presentation") */
    void (*describe_surface)(const void *surface_context, struct nmb_remote_surface_info *out);   /* NULL: every import unnamed */
    /* The surface hand-off (gp46), both with an app that answers UG_HANDOFF_QUERY and with describe_surface: handoff_produce (an
     * app's process) names its imports of whole IOSurfaces to the app (UG_OBJECT_SURFACE) and stamps such a surface after each
     * command buffer whose write-back went into it; handoff_consume (WindowServer) sends UG_BUFFER_HANDOFF in place of the changed
     * pages of such an import when its stamp is another session's of this app and the surface's seed is still the stamp's. The
     * stamp's storage: stamp_surface and read_stamp, given the surface context nmb_buffer_set_surface_seed_source had. */
    bool handoff_produce, handoff_consume;
    void (*stamp_surface)(const void *surface_context, const struct nmb_remote_stamp *);
    bool (*read_stamp)(const void *surface_context, struct nmb_remote_stamp *out);
    /* gp47, video frames (nmb-remote.c, "video frames"): the app is not asked (UG_FEATURES), and YCbCr textures over a surface are
     * refused here as before gp47; textures over a plane in R8, RG8, R16 or RG16 still go */
    bool no_video;
    /* gp48, frames in flight (nmb-remote.c, "frames in flight"): with present_after_write_back, a presentation whose command buffer
     * writes the display's framebuffers (WS2) and no other surface does not wait for that command buffer to be done when the app
     * offers it (UG_FEATURE_DISPLAY_FLIGHT): the app waits for it before it shows the frame. At most `flight` such command buffers
     * are left not done when nmb_command_buffer_wait_scheduled returns (the next presentation waits for the older ones). 0: every
     * presentation waits as before gp48. The app is asked whenever present_after_write_back is set; nmb_remote_set_flight changes
     * the number later. */
    uint32_t flight;
    /* gp49 (task 10, nmb-remote.c "video frames"): at the first YCbCr texture over an import, marks the surface (the context
     * nmb_buffer_set_surface_seed_source had) as imported by this process and answers whether it was so marked already: its import
     * went while the surface lived on, and this is another (the mark lives and dies with the surface, as an IOSurface id does not:
     * a new surface may get a freed one's id at once). NULL: no import is counted as such. */
    bool (*mark_imported)(const void *surface_context);
};
/* Before nmb_device_open; NULL restores the defaults. */
void nmb_remote_configure(const struct nmb_remote_config *);
/* gp48: config flight from now on (0: the presentations wait as before gp48). */
void nmb_remote_set_flight(uint32_t);
/* Task 16 (nmb-remote.c, "the send buffer"): write the records in batches of this many bytes from now on (0: a write per record, as
 * before; UINT32_MAX: the default), whatever AVF_GPU_COALESCE says; and the size now. */
void nmb_remote_set_coalesce(uint32_t bytes);
uint32_t nmb_remote_coalesce(void);
/* gp52 (nmb-remote.c, "the display's framebuffers at a commit"): the commits compare the display's framebuffers as any buffer (true),
 * or skip them (false, the default). */
void nmb_remote_set_display_compare(bool compare);
/* gp56 (nmb-remote.c, "an app's drawables at a commit"): the commits compare an app's CAMetalLayer drawables at every commit (true),
 * or only when their IOSurface's seed has moved since the last compare (false, the default). */
void nmb_remote_set_drawable_compare(bool compare);
/* The port the app connected to (a pool's: the one this process got), 0 without a connection. */
uint32_t nmb_remote_port(void);
/* What the app said when the connection began, or NULL. A NULL device is the process's one (for a Metal frontend's client). */
const struct ug_hello_reply *nmb_remote_hello(const NmbDevice *);
/* A round trip carrying length bytes each way; the app's share of the time in *app_us. */
bool nmb_remote_ping(NmbDevice *, const void *payload, size_t length, uint64_t *app_us);
/* FNV-1a 64 of what nmb_texture_get_bytes would give, computed in the app (no bulk transfer). */
bool nmb_remote_texture_hash(const NmbTexture *, const uint64_t region[6], uint64_t level, uint64_t slice, uint64_t bytes_per_row,
                             uint64_t bytes_per_image, uint64_t length, uint64_t *hash);
/* Shows the texture (BGRA8Unorm, 2D) in the app's debug overlay once the work committed before it completed. */
bool nmb_remote_present(NmbTexture *, uint32_t frame, struct ug_presented *out);
/* The app's copy of a buffer's bytes. */
bool nmb_remote_buffer_read(NmbBuffer *, uint64_t offset, uint64_t length, void *out);

struct nmb_remote_counts {
    uint64_t sent_bytes, sent_records, received_bytes, received_records;
    uint64_t acks, buffer_writes, buffer_write_bytes, buffer_data, buffer_data_bytes, object_failures;
    uint64_t idle_acks;             /* of acks, those sent after the reads paused (nmb-remote.c, UG_ACK_IDLE_MS) */
    uint64_t send_waits;            /* writes the transport refused for a moment (ENOBUFS) and that were tried again */
    uint64_t room_cuts;             /* writes made shorter than the record's next 64 KiB to fit the transport's room (nmb-remote.c,
                                       write_all: the peer's vsock credit), so that each still goes as one send */
    uint64_t round_trips, round_trip_us;    /* calls that waited for the app's reply, and how long they waited */
    uint64_t pipelines, pipeline_us;        /* of those, render and compute pipelines */
    uint64_t commits, gpu_us, cb_app_us;    /* command buffers committed; of those completed, the GPU's time and the app's (commit to done) */
    /* Where the app's time went (struct ug_cb_split, from an app that sends it: splits counts those completions): waiting for its
     * executor, the bridge's commit call, the run, the write-back; what the write-back compared and sent; buffers kept in the app. */
    uint64_t splits, queued_us, commit_call_us, run_us, write_back_us, compared_bytes, written_back_bytes, kept_buffers;
    /* And from an app of WS1 part 9: of write_back_us the time sending and the thread's CPU time; the shared buffers held (not kept),
     * which an app before part 9 compared whole; the bytes a whole compare found changed outside the ranges tracked. */
    uint64_t send_us, write_back_cpu_us, held_bytes, missed_bytes;
    /* Apple's extended-range formats, which the app holds as RGBA16Float (nmb-remote.c, "extended range"; WS1 part 8): textures and
     * views made so, render pipelines with such a colour attachment, CPU copies converted (replace, get_bytes, hash), GPU copies
     * refused (between such a texture and a buffer or a texture of another kind), and views passed on whose meaning may differ (in
     * another format of such a texture, in one of these formats of a texture that is not one, or between a format and its sRGB twin).
     * xr_over (gp42): textures over a buffer's bytes in one of them (a CAMetalLayer's drawables, WindowServer's imports of them), which
     * the app holds as a stand-in it converts from and to the buffer's bytes. */
    uint64_t xr_textures, xr_pipelines, xr_cpu_copies, xr_refused, xr_other_views, xr_over;
    /* Render and compute pipelines made with linked functions (gp45, nmb-remote.c "linked functions": VFX's custom shaders). */
    uint64_t linked_pipelines;
    /* The surface hand-off (gp46): handoff 0 off here, 1 on (the app answered UG_HANDOFF_QUERY), 2 the app refused it. Producing:
     * surfaces named to the app, stamps left. Consuming: the changed pages handed over in the app (records, bytes) and those uploaded
     * although the import is a whole surface's because no stamp fitted (declined: a stamp of another app process, of this session,
     * or the surface's seed moved since, which a CPU write does). */
    uint32_t handoff;
    uint64_t handoff_surfaces, handoff_stamps, handoffs, handoff_bytes, handoff_declined, handoff_declined_bytes;
    /* Hand-offs the app refused (the producer's buffer gone, or its bytes not the guest's: the hash differed); each sends the whole
     * surface's bytes at the import's next commit. */
    uint64_t handoff_missed;
    /* gp50 (task 13), consuming: the frames handed over here (the first hand-off of each stamp: an app's frame that WindowServer
     * composites), the sum and the worst of their ages then (from the producer's stamp, written just before its completed handlers
     * present the frame, to this process's commit of the command buffer that reads it), those older than a second (not in the sum:
     * a window shown again, or a producer before gp50), and the frames of a surface that were never handed over here (its
     * generation moved by more than one between two hand-offs: drawn and presented, and replaced before WindowServer took them). */
    uint64_t handoff_frames, handoff_age_us, handoff_age_worst_us, handoff_stale, handoff_skipped;
    /* Video frames (gp47, nmb-remote.c "video frames"): ycbcr 0 not asked, 1 the app converts YCbCr surfaces (it answered
     * UG_FEATURES so), 2 it does not (an app before gp47, or ycbcr=0 in its ddgpu-trace.txt), 3 off here (no_video, not asked).
     * Textures over a two-plane surface:
     * YCbCr ones the app converts, and of those the app refused; plane textures (R8, RG8, R16 or RG16 over a plane's rows); refused
     * here (other formats and layouts, or YCbCr when the app converts none). ycbcr_syncs: binds before which the surface's pages went
     * again because its seed moved since the texture was made. */
    uint32_t ycbcr;
    uint64_t ycbcr_textures, ycbcr_failed, plane_textures, surface_refused, ycbcr_syncs;
    /* gp49 (task 10, "video frames"): of the YCbCr textures, those made with no page sent before them (the app had the surface's
     * bytes: the same frame drawn again, as a paused video's, or the first over an import, whose bytes went with it), those that
     * were the first over their import (a surface new to the frontend, or one imported again after its import went), and of these
     * the imports of a surface this process had imported before (the configuration's mark_imported). */
    uint64_t ycbcr_same, ycbcr_first, ycbcr_reimported;
    /* gp48: the time the records' writes took (write_all, from the record's start to its last byte on the socket), all records; the
     * commits' look for the CPU's changes in the buffers their commands name (sync_buffer_locked, every page compared with the
     * guest's copy, under the bridge's lock): bytes compared and the time, with the writes of what changed */
    uint64_t write_us, commit_compared_bytes, commit_sync_us;
    /* Task 16 (nmb-remote.c, "the send buffer"): the writes on the socket (each one send; a write per record before), the writes of
     * the send buffer, and of those the ones the flusher made (its timer, AVF_GPU_COALESCE_US) */
    uint64_t send_writes, send_flushes, timer_flushes;
    /* gp52 (nmb-remote.c, "the display's framebuffers at a commit"): the bytes of display framebuffers the commits did not compare,
     * and the slowest compare of one buffer so far (its time and bytes) */
    uint64_t display_skipped_bytes, compare_slowest_us, compare_slowest_bytes;
    /* gp56 (nmb-remote.c, "an app's drawables at a commit"): the commits that did not compare a CAMetalLayer drawable (its seed had
     * not moved since its last compare here), and its bytes */
    uint64_t drawable_skips, drawable_skipped_bytes;
    char last_failure[256];
};
void nmb_remote_counts(struct nmb_remote_counts *);

/* What the app's write-back compares (WS1 part 9): UG_WB_HELD, UG_WB_WRITTEN or UG_WB_RANGES (ddgpu-wire.h), and every how many
 * command buffers one compares all it holds (0: the app's default, 30). False if it could not be sent. */
bool nmb_remote_set_write_back(uint32_t mode, uint32_t every);

/* What a watchdog needs (WindowServer on the remote device, WS1 step 2): whether the connection is open or has ended, the command
 * buffers committed and not finished and how long the oldest of them has waited, how long ago the app last sent anything (0: nothing
 * yet), the command buffers finished since the process started (and of them those that failed), and the no-copy buffers alive (the
 * frontend's IOSurface imports among them). And for the display (WS1 part 6): the IOSurface imports alive and the write-backs into
 * them (nmb_remote_surface_groups says whose); write-backs skipped because the caller's pages were not writable (nmb-remote.c,
 * "write-backs into the caller's pages"); and the presentations that waited for their write-back (count, total and worst wait, those
 * that gave up). */
struct nmb_remote_health {
    bool open, dead;
    uint32_t in_flight;
    uint64_t oldest_in_flight_us, since_received_us;
    uint64_t completed, failed;
    uint64_t no_copy_buffers, no_copy_bytes;
    uint64_t surfaces, surface_write_backs;
    uint64_t skips, skipped_bytes;
    uint64_t presents, present_us, present_worst_us, present_timeouts;
};
void nmb_remote_health(struct nmb_remote_health *);

/* The IOSurface imports by name (WS1 part 7), since the process started: the latest import's shape, the imports and those alive,
 * the write-backs into them and their bytes, how long ago the last one landed (written false: never), and the imports kept in the app.
 * At most NMB_REMOTE_SURFACE_GROUPS names; later names count under the last one, "(other names)". */
enum { NMB_REMOTE_SURFACE_GROUPS = 32 };
struct nmb_remote_surface_group {
    char name[48];
    uint32_t width, height, format;
    uint64_t imports, alive, alive_bytes;
    uint64_t write_backs, written_bytes, last_written_us;
    bool written;
    uint64_t kept;
    uint64_t displayed;             /* of the imports, those the app shows as the display's framebuffers (WS2 part 1) */
};
/* Fills out with at most `most` names, those with the most bytes written back first; returns how many names there are. */
size_t nmb_remote_surface_groups(struct nmb_remote_surface_group *out, size_t most);

/* The display shown by the app (WS2 part 1; nmb-remote.c, "the display"): the framebuffers marked, the presentations sent
 * (UG_DISPLAY_PRESENT) and the app's answers by outcome (UG_DISPLAY_*: shown, no surface, the surface refused, nothing new, held
 * (WS2 part 4: the app waits to see whether CoreAnimation's frame goes on in the same framebuffer); other: an answer with another
 * status), with the copies' total and worst time and the posts' total; behind: the answers flagged
 * UG_DISPLAY_BYTES_BEHIND (WS2 part 2: the framebuffer's bytes differed from the GPU's copy the app showed); refused: the app does
 * not know the display (an app before WS2), so its framebuffers are written back as before and no presentation is sent. */
struct nmb_remote_display {
    uint64_t framebuffers, presents, answers[UG_DISPLAY_OUTCOMES], other, copy_us, copy_worst_us, post_us, behind;
    bool refused;
    /* gp48, frames in flight: flight 0 off here (config flight 0: not asked), 1 on, 2 the app does not offer it (flight=0 in its
     * ddgpu-trace.txt, or an app before gp48), 3 on until the app answered late too often (then off for the process). in_flight:
     * presentations sent before their command buffer was done; flight_waits: of the later presentations, those that waited for older
     * ones (the time, the worst); flight_other_surface, flight_no_display: presentations that waited as before because their command
     * buffer may write another surface, or no display framebuffer; flight_late: the app's UG_DISPLAY_FLIGHT_LATE answers. */
    uint32_t flight;
    uint64_t in_flight, flight_waits, flight_wait_us, flight_wait_worst_us, flight_other_surface, flight_no_display, flight_late;
};
void nmb_remote_display(struct nmb_remote_display *);

/* The bridge calls a Metal frontend made that are stubs here (metal/gen-stubs.py): the first call of each is logged; the report lists
 * them as "name xCALLS, ..." and returns its length. */
void nmb_remote_unimplemented(const char *name, unsigned index);
void nmb_remote_refused(const char *name, unsigned index);
size_t nmb_remote_unimplemented_report(char *out, size_t size);
uint64_t nmb_remote_unimplemented_calls(void);
/* Ends the session as nmb_device_release does, for a caller that does not hold the NmbDevice (a Metal frontend's client). */
void nmb_remote_disconnect(void);

#ifdef __cplusplus
}
#endif
#endif
