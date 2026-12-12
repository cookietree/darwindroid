/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The remote GPU wire protocol, version 1 (avf/docs/reports/gpu-app-renderer.md, "Phase 1"): the guest's remote nmb_* stub
 * (guest/nmb-remote.c) serializes NativeMetal bridge calls into records on one AF_VSOCK stream; the app's server (app/ddgpu.c)
 * executes them in order on the real bridge (libnmb.so) and answers on the same socket.
 *
 * - The guest listens (AVF lets an app connect only); the app connects with IVirtualMachine.connectVsock(port).
 * - Every record starts with struct ug_rec. bytes counts the whole record with its header and is a multiple of 8; the payload is
 *   padded with zeros. Both ends are little-endian LP64 arm64, so the payload structs below are sent as they are in memory.
 * - Objects have guest-chosen 32-bit ids (0 is none). A creation record carries the new id and needs no answer: later records name
 *   the id, and the app has made the object by then because it executes in stream order. A creation that fails on the app side is
 *   reported with UG_OBJECT_FAILED; uses of a failed id are skipped.
 * - A record with seq != 0 wants a UG_REPLY with the same seq. Only creations whose result the caller must see at once (library,
 *   function, pipelines), readbacks and pings ask for one.
 * - Flow control from the app to the guest is the application's (UG_ACK): the app keeps at most `window` bytes it has sent and the
 *   guest has not acknowledged, writing at most `chunk` bytes at a time. The guest acknowledges what it has read once that is half a
 *   window, and once its reads pause with UG_ACK_EVERY or more unacknowledged; every acknowledgement also carries the guest's fresh
 *   vsock credit (fwd_cnt) to the host. window 0 turns this off. The guest-to-app direction relies on vsock's own credit.
 * - The window is not what bounds the transport: the host sends at most its buf_alloc (256 KiB) beyond the guest's last fwd_cnt.
 *   The guest kernel's vsock domain sends a CREDIT_UPDATE late (after nearly its own, larger buffer), which the AVFVsock kext makes
 *   up for by asking for one at half the host's window. The acknowledgement after a pause does the same from the application where
 *   the kext does not (a 33rd connection, avf-vsock-credit=0, an older kext), so a window above 256 KiB stays safe without the cost
 *   of frequent acknowledgements. Measured on the tablet (readback of 4 MiB, best of 3): phase 1b M3, window 128 KiB 268 MiB/s,
 *   1 MiB acknowledged every 512 KiB 526 MiB/s, 0 (no acknowledgements, the kext's credit only) 494 MiB/s; the gp5 build, 1 MiB
 *   acknowledged every 64 KiB, 273-276 MiB/s: each acknowledgement is a guest write through the vsock domain and the kext.
 * - Stamps (gp44): a sender that marks its first record (the HELLO, the HELLO's reply) with flags UG_STAMPED puts in the flags of every
 *   later record its number on that stream (1, 2, ..., modulo 65536). The receiver, seeing the mark, checks each header's stamp, so a
 *   stream that lost its record boundaries (bytes sent twice or not at all) is caught at the first header after the damage, not some
 *   records later or never. Either side then tells the other with UG_STREAM_LOST / UG_STREAM_LOST_APP (the record and its byte in the
 *   stream, the header read there) and ends the session; the sender of the damaged stream logs the records it wrote around that one.
 *   A side that does not stamp sends flags 0, which a side that checks takes as no stamps. */
#ifndef DDGPU_WIRE_H
#define DDGPU_WIRE_H
#include <stddef.h>
#include <stdint.h>

#define UG_MAGIC 0x31504755u            /* "UGP1" */
#define UG_VERSION 1u
#define UG_DEFAULT_PORT 5100u
#define UG_MAX_RECORD (512u << 20)      /* the largest record either side accepts (QuartzCore's fat default.metallib is 154 MiB; nmb-remote sends its AIR slice) */
#define UG_DEFAULT_WINDOW (1u << 20)      /* 128 KiB, the first default, halved readback speed by waiting for acknowledgements */
#define UG_ACK_EVERY (64u << 10)          /* with this much unacknowledged, the guest acknowledges when its reads pause (the host's credit) */
#define UG_DEFAULT_CHUNK (32u << 10)
#define UG_STAMPED 0x5354u                /* "ST" in the flags of a sender's first record: its later records carry their numbers */

struct ug_rec {
    uint16_t op;
    uint16_t flags;     /* the record's stamp (see "Stamps"), or 0 */
    uint32_t bytes;     /* the whole record, header included, a multiple of 8 */
    uint32_t seq;       /* nonzero: answer with UG_REPLY carrying this seq */
    uint32_t id;        /* the object the record is about, or 0 */
};

static inline uint32_t ug_padded(uint64_t n) { return (uint32_t)((n + 7u) & ~(uint64_t)7u); }

/* ---- guest to app ---- */
enum {
    UG_HELLO = 1,               /* seq; struct ug_hello -> reply struct ug_hello_reply (+ error text when status != 0) */
    UG_PING = 2,                /* seq; any payload -> the reply echoes it */
    UG_ACK = 3,                 /* struct ug_ack */
    UG_RELEASE = 4,             /* id: release the object (an unended encoder is discarded) */
    UG_OBJECT_CALL = 5,         /* id; struct ug_object_call + its text: a call on one object that answers nothing (UG_OBJECT_*) */
    UG_STREAM_LOST = 6,         /* struct ug_stream_lost: the guest lost the app's stream there; the guest's last record */

    UG_BUFFER_NEW = 10,         /* id; struct ug_buffer_new + length bytes when has_bytes */
    UG_BUFFER_WRITE = 11,       /* id; struct ug_buffer_write + bytes: into the app's copy of a shared buffer */
    UG_BUFFER_READ = 12,        /* seq, id; struct ug_range -> reply the bytes */
    UG_TEXTURE_NEW = 13,        /* id; struct NmbTextureDescriptor (15 x u64) */
    UG_TEXTURE_REPLACE = 14,    /* id; struct ug_texture_region + length bytes [seq: a texture over a buffer's bytes, answered once the
                                 pages of the buffer the replace changed are written back (UG_BUFFER_DATA)] */
    UG_TEXTURE_GET_BYTES = 15,  /* seq, id; struct ug_texture_region -> reply length bytes */
    UG_TEXTURE_HASH = 16,       /* seq, id; struct ug_texture_region -> reply struct ug_hash (FNV-1a 64 of the bytes get_bytes gives) */
    UG_TEXTURE_VIEW_NEW = 17,   /* id; struct ug_texture_view: nmb_texture_new_view (_swizzle with has_swizzle) of another texture */
    UG_TEXTURE_BUFFER_NEW = 18, /* id; struct ug_texture_on_buffer: a texture over a buffer's bytes (nmb_texture_new_linear,
                                 nmb_texture_new_on_buffer); a command buffer that names it names the buffer too */
    UG_DEVICE_CALL = 19,        /* seq; struct ug_device_call -> reply u64 (UG_DEVICE_LINEAR_BYTES_PER_ROW: nmb_device_linear_bytes_per_row) */

    UG_LIBRARY_NEW = 20,        /* seq, id; struct ug_library_new + bytes -> reply u32 count, then count NUL-terminated names */
    UG_FUNCTION_NEW = 21,       /* seq, id; struct ug_function_new + NUL-terminated name -> reply u64 MTLFunctionType */
    UG_RENDER_PIPELINE_NEW = 22,/* seq, id; struct ug_render_pipeline [+ struct ug_vertex_descriptor, when it has one] -> reply empty */
    UG_COMPUTE_PIPELINE_NEW = 23,/* seq, id; struct ug_compute_pipeline -> reply u64 max threads, u64 execution width */
    UG_QUEUE_NEW = 24,          /* id */
    UG_DEVICE_ANSWERS = 25,     /* seq -> reply u32 count, then count x (struct ug_answer + NUL-terminated selector): the device queries
                                 nmb_device_answer_selector lists, each answered where it takes no argument */
    UG_DEVICE_ANSWER = 26,      /* seq; u64 argument + NUL-terminated selector -> reply u64 (nmb_device_answer) */
    UG_FUNCTION_SPECIALIZED = 27,/* seq, id; struct ug_function_specialized + NUL-terminated name, then count x (struct ug_constant + its
                                 name, NUL-terminated, unless name_length is 0 + its value bytes) -> reply u64 MTLFunctionType */
    UG_DEPTH_STENCIL_NEW = 28,  /* id; struct NmbDepthStencilDescriptor (14 x u64) */
    UG_SAMPLER_NEW = 29,        /* id; struct NmbSamplerDescriptor (11 x u64, 2 x float) */

    UG_CB_NEW = 30,             /* id; struct ug_cb_new */
    UG_CB_COMMIT = 31,          /* id; struct ug_cb_commit -> later UG_CB_DONE (after the UG_BUFFER_DATA of its writebacks) */
    UG_RENDER_ENCODER_NEW = 32, /* id; struct ug_render_pass */
    UG_COMPUTE_ENCODER_NEW = 33,/* id; struct ug_encoder_new */
    UG_BLIT_ENCODER_NEW = 34,   /* id; struct ug_encoder_new */
    UG_ENC_END = 35,            /* id */
    UG_ENC_SET_BUFFER = 36,     /* id; struct ug_set_buffer */
    UG_ENC_SET_BYTES = 37,      /* id; struct ug_set_bytes + length bytes */
    UG_ENC_SET_TEXTURE = 38,    /* id; struct ug_set_texture */
    UG_RENDER_SET_PIPELINE = 40,/* id; struct ug_object */
    UG_RENDER_SET_VIEWPORT = 41,/* id; struct ug_viewport */
    UG_RENDER_DRAW = 42,        /* id; struct ug_draw */
    UG_COMPUTE_SET_PIPELINE = 43,/* id; struct ug_object */
    UG_COMPUTE_DISPATCH = 44,   /* id; struct ug_dispatch */
    UG_BLIT_COPY_BUFFER = 45,   /* id; struct ug_copy_buffer */
    UG_BLIT_FILL_BUFFER = 46,   /* id; struct ug_fill_buffer */
    UG_ENC_CALL = 47,           /* id; struct ug_enc_call: the encoder commands without a record of their own (UG_CALL_*) */

    UG_PRESENT = 50,            /* id (a texture); struct ug_present -> later UG_PRESENTED */
    UG_DISPLAY_PRESENT = 51,    /* struct ug_present (frame, flags): WS2 part 1, a presentation of the guest's display (SkyLight's
                                 * commitAndWaitUntilSubmitted before its swap, sent once that command buffer is done): the app shows the
                                 * display framebuffer (UG_OBJECT_DISPLAY) the GPU wrote last on its own surface, if one was written since
                                 * the last presentation -> UG_PRESENTED with id 0 (UG_DISPLAY_*). An app before WS2 refuses it. With
                                 * UG_PRESENT_AFTER (gp48, "frames in flight"; only to an app that answers UG_FEATURE_DISPLAY_FLIGHT) the
                                 * record's id is the command buffer it presents, sent before that one is done: the app waits for its
                                 * completion first */
    /* Pipelines whose functions call functions of other libraries (gp45: Weather's VFX scene, whose custom shaders call vfx::api's
     * functions, MTLRenderPipelineDescriptor vertexLinkedFunctions / fragmentLinkedFunctions with privateFunctions). A pipeline
     * without linked functions still goes as UG_RENDER_PIPELINE_NEW / UG_COMPUTE_PIPELINE_NEW. An app before gp45 refuses these
     * ("unknown op"), and the pipeline is refused as it was before. */
    UG_RENDER_PIPELINE_LINKED = 52,/* seq, id; struct ug_render_pipeline + struct ug_vertex_descriptor (inputs 0: none) + struct
                                 * ug_linked + its function ids (u32) -> reply empty */
    UG_COMPUTE_PIPELINE_LINKED = 53,/* seq, id; struct ug_compute_linked + struct ug_linked + its function ids (u32) -> reply u64 max
                                 * threads, u64 execution width */
    /* The surface hand-off (gp46; nmb-remote.c and ddgpu.c, "surface hand-off"): the sessions of the guest's processes all run in
     * the one app process, so the bytes an app's write-back put into an IOSurface (a CAMetalLayer's drawable) are in the app already
     * when WindowServer's session would upload them again to composite them. An app before gp46 refuses UG_HANDOFF_QUERY ("unknown
     * op"), and then nothing is handed over. */
    UG_HANDOFF_QUERY = 54,      /* seq -> reply struct ug_handoff_token; refused by an app that hands nothing over (handoff=0 in its
                                 * ddgpu-trace.txt, or an app before gp46) */
    UG_BUFFER_HANDOFF = 55,     /* id (a shared buffer over all of an IOSurface's pages); struct ug_handoff: bytes [offset, offset +
                                 * length) of it become what this app process's session `session` holds of the same bytes in its
                                 * buffer `buffer` (named with UG_OBJECT_SURFACE for IOSurface `surface`: what the guest has of it), in
                                 * place of a UG_BUFFER_WRITE of them, when ug_handoff_hash of those bytes there is `hash`; else (no
                                 * such buffer any more, other bytes) refused (UG_OBJECT_FAILED), and the guest sends the bytes */
    /* Video frames (gp47; nmb-remote.c "video frames"): QuartzCore samples a decoder's two-plane IOSurface ('420v', 'x420' and the
     * like) through one texture over plane 0 in a YCbCr pixel format (500, 505), which the bridge converts to RGBA on the GPU from the
     * surface's bytes (nmb_texture_new_on_surface). An app before gp47 refuses UG_FEATURES ("unknown op"), and the guest then refuses
     * those textures as it did before (a white video). */
    UG_FEATURES = 56,           /* seq -> reply struct ug_features: what this app does beyond its version */
    UG_TEXTURE_SURFACE_NEW = 57,/* id; struct ug_texture_on_surface: a texture over a two-plane surface's bytes in a shared buffer
                                 * (an import of all its pages), made with nmb_texture_new_on_surface; the app converts again when
                                 * the guest's writes changed the buffer since. Refused with UG_OBJECT_FAILED */
    /* Fences (task 12; nmb-remote.c and ddgpu.c, "fences"): MTLFence orders one encoder's work after another's on the GPU (Maps
     * updates one in a blit or compute encoder and waits for it in the next). Without them newFence was nil, and the frontend refused
     * every command buffer that named it ("foreign fence"). Only to an app that answers UG_FEATURE_FENCES; an older one has none, and
     * the guest's nmb_fence_new returns NULL as before. */
    UG_FENCE_NEW = 58,          /* id; no payload: nmb_fence_new. Refused with UG_OBJECT_FAILED */
};

/* ---- app to guest ---- */
enum {
    UG_REPLY = 0x8001,          /* seq; struct ug_reply + data */
    UG_CB_DONE = 0x8002,        /* id; struct ug_cb_done + error text [+ struct ug_cb_split] */
    UG_OBJECT_FAILED = 0x8003,  /* id; struct ug_failed + reason text */
    UG_PRESENTED = 0x8004,      /* id (the texture); struct ug_presented */
    UG_BUFFER_DATA = 0x8005,    /* id; struct ug_buffer_write + bytes: what the GPU wrote to a shared buffer (before its UG_CB_DONE) */
    UG_STREAM_LOST_APP = 0x8006,/* struct ug_stream_lost: the app lost the guest's stream there; the app's last record */
};

struct ug_hello {
    uint32_t magic, version;
    uint32_t window, chunk;     /* app-to-guest flow control the guest asks for (0: none) */
    char client[48];            /* the guest program, for the app's log */
};
struct ug_hello_reply {
    uint32_t magic, version;
    uint32_t window, chunk;     /* what the app will use */
    uint64_t max_buffer_length;
    uint64_t max_threads[3];
    uint64_t open_us;           /* how long nmb_device_open took (0 when the device was open already) */
    uint64_t session;           /* sessions served since the app started, this one included */
    char name[64], vendor[64], runtime[96];
};
struct ug_ack { uint64_t consumed; };   /* app-to-guest bytes the guest has read since the connection began */
/* UG_STREAM_LOST(_APP): where the receiver lost the other side's stream. record is the number of the record whose header broke it
 * (the first record of a stream is 0), offset that header's first byte in the stream; got is the header read there, expected the stamp
 * it should have had (UINT32_MAX: its size alone was impossible); last the header of the record before it, which the receiver took
 * as good: its bytes on the wire were most likely more or fewer than its header said. */
struct ug_stream_lost {
    uint64_t record, offset;
    struct ug_rec got, last;
    uint32_t expected, reserved;
};

struct ug_reply {
    int32_t status;             /* 0 done; otherwise failed and the data is the reason (text) */
    uint32_t length;            /* bytes of data after this struct */
    uint64_t app_us;            /* the app's time on the request (from its last byte to the reply) */
};

struct ug_buffer_new { uint64_t length, options; uint32_t has_bytes, reserved; };
struct ug_buffer_write { uint64_t offset, length; };
struct ug_range { uint64_t offset, length; };
struct ug_texture_region {
    uint64_t region[6];         /* x, y, z, width, height, depth */
    uint64_t level, slice, bytes_per_row, bytes_per_image, length;
};
struct ug_hash { uint64_t fnv1a64, bytes; };

struct ug_library_new { uint32_t air, reserved; uint64_t length; };
struct ug_function_new { uint32_t library, reserved; };
struct ug_color_attachment {
    uint64_t format, write_mask, blending, source_rgb, destination_rgb, rgb_operation, source_alpha, destination_alpha, alpha_operation;
};
struct ug_render_pipeline {
    uint32_t vertex, fragment;
    struct ug_color_attachment colors[8];
    uint64_t depth_format, stencil_format, samples, topology, rasterization;
};
struct ug_compute_pipeline { uint32_t function, reserved; };
struct ug_vertex_descriptor {
    uint64_t inputs;            /* nonzero: the pipeline has a vertex descriptor (NmbRenderPipelineDescriptor.vertex_inputs) */
    uint64_t attributes[31][3]; /* format, offset, buffer */
    uint64_t layouts[31][3];    /* stride, step function, step rate */
};
/* UG_*_PIPELINE_LINKED: how many function ids follow, by list. A render pipeline's: the vertex stage's functions and private
 * functions, then the fragment stage's (NmbRenderPipelineDescriptor vertex_linked, vertex_private_linked, fragment_linked,
 * fragment_private_linked); a compute pipeline's: its functions and private functions, then 0, 0. At most UG_MAX_LINKED in all. */
struct ug_linked { uint32_t counts[4]; };
#define UG_MAX_LINKED 4096u
/* UG_COMPUTE_PIPELINE_LINKED: the kernel and what NmbComputePipelineDescriptor says besides the linked functions (the call stack depth
 * matters to a kernel that calls them). */
struct ug_compute_linked {
    uint32_t function, reserved;
    uint64_t max_threads, multiple_of_execution_width, max_call_stack_depth;
};
struct ug_answer { uint32_t kind, answered; uint64_t value; };    /* kind: NMB_ANSWER_*; answered 0: no answer without an argument */
enum { UG_SPECIALIZE = 0, UG_SPECIALIZE_ZERO_REST = 1, UG_SPECIALIZE_ZERO = 2, UG_SPECIALIZE_REQUIRED = 3 };
struct ug_function_specialized {
    uint32_t library, mode;     /* mode: UG_SPECIALIZE* (nmb_function_new_specialized, _specialized_zero_rest, _zero_constants, _required_constants) */
    uint32_t count, one_index;  /* constants that follow; one_index for UG_SPECIALIZE_REQUIRED */
};
struct ug_constant { uint64_t type, index; uint32_t name_length, value_length; };   /* name_length counts the NUL; 0: an indexed value */
struct ug_texture_view {
    uint32_t parent, flags;     /* flags: 1 whole (nmb_texture_new_view's `whole`), 2 has_swizzle */
    uint64_t format, kind, levels[2], slices[2], swizzle;
};
enum { UG_ON_BUFFER = 0, UG_ON_BUFFER_SURFACE = 1, UG_ON_BUFFER_LINEAR = 2 };
struct ug_texture_on_buffer {
    uint32_t buffer, kind;      /* kind: UG_ON_BUFFER (nmb_texture_new_on_buffer), _SURFACE (the same with iosurface), _LINEAR
                                   (nmb_texture_new_linear, the only one with bytes_per_image) */
    uint64_t offset, bytes_per_row, bytes_per_image;
    uint64_t desc[15];          /* struct NmbTextureDescriptor */
};
/* UG_TEXTURE_SURFACE_NEW (gp47): nmb_texture_new_on_surface's arguments. offset and bytes_per_row: the plane's; chroma_*: plane 1's;
 * width and height: the surface's; ycbcr_matrix 0 BT.601, 1 BT.709, 2 BT.2020. */
struct ug_texture_on_surface {
    uint32_t buffer, pixel_format;  /* the shared buffer; the surface's pixel format (IOSurfaceGetPixelFormat) */
    uint64_t offset, bytes_per_row, plane, width, height, chroma_offset, chroma_bytes_per_row;
    uint32_t ycbcr_matrix, reserved;
    uint64_t desc[15];              /* struct NmbTextureDescriptor */
};
enum {
    UG_FEATURE_YCBCR_SURFACE = 1,       /* UG_TEXTURE_SURFACE_NEW (gp47) */
    UG_FEATURE_DISPLAY_FLIGHT = 2,      /* UG_DISPLAY_PRESENT with UG_PRESENT_AFTER (gp48, "frames in flight") */
    UG_FEATURE_FENCES = 4,              /* UG_FENCE_NEW, UG_CALL_UPDATE_FENCE and UG_CALL_WAIT_FENCE (task 12, "fences") */
};
struct ug_features { uint64_t bits; };
enum { UG_DEVICE_LINEAR_BYTES_PER_ROW = 1 };
enum {
    UG_OBJECT_FUNCTION_NAME = 1,    /* a function: nmb_function_set_specialized_name with the text (empty: none) */
    UG_OBJECT_KEEP = 2,             /* a shared buffer: args[0] 1, what the GPU writes into it stays in the app (no UG_BUFFER_DATA;
                                     * the guest's own writes still come in), 0 written back again. An app without it refuses it
                                     * (UG_OBJECT_FAILED) and writes back as before (WS1 part 7) */
    UG_OBJECT_WRITE_BACK = 3,       /* the session (id 0): args[0] what a command buffer's write-back compares (UG_WB_*), args[1] every
                                     * how many command buffers one compares all it holds (0: the app's default, 30). An app before
                                     * WS1 part 9 refuses it and compares all it holds */
    UG_OBJECT_DISPLAY = 4,          /* a shared buffer, an IOSurface import that is one of the display's framebuffers (WS2 part 1):
                                     * args[0] 1 | the surface's pixel format << 32 ('BGRA' or 'RGBA'), args[1] width | height << 16 |
                                     * bytes per row << 32. The app keeps it as UG_OBJECT_KEEP does (no UG_BUFFER_DATA) and shows it on
                                     * its own surface at UG_DISPLAY_PRESENT. An app before WS2 refuses it (UG_OBJECT_FAILED) and writes
                                     * back as before */
    UG_OBJECT_SURFACE = 5,          /* a shared buffer over all of an IOSurface's pages (gp46, the surface hand-off): args[0] the
                                     * IOSurface's id (IOSurfaceGetID, the same in every guest process). Sent only to an app that
                                     * answered UG_HANDOFF_QUERY */
};
/* The surface hand-off (gp46). token: a number the app process drew when it started, so that a stamp left on an IOSurface by an app
 * process before this one is not taken for this one's. */
struct ug_handoff_token { uint64_t token; };
struct ug_handoff { uint64_t offset, length, token, hash; uint32_t surface, session, buffer, reserved; };
_Static_assert(sizeof(struct ug_handoff) == 48, "ug_handoff");
/* The hand-off's check of the bytes, the same on both sides: four lanes of 8-byte words, each mixed by a multiply (about as fast as
 * a copy on the tablet's cores), the lanes and the length folded at the end. Not a guard against anyone's choice of bytes: it tells
 * the app that what it would hand over is what the guest has. */
static inline uint64_t ug_handoff_mix(uint64_t lane, uint64_t word) {
    lane ^= word * 0xc2b2ae3d27d4eb4fULL;
    lane = (lane << 31) | (lane >> 33);
    return lane * 0x9e3779b97f4a7c15ULL;
}
static inline uint64_t ug_handoff_hash(const void *bytes, uint64_t length) {
    const unsigned char *p = (const unsigned char *)bytes;
    uint64_t lane[4] = {0x243f6a8885a308d3ULL, 0x13198a2e03707344ULL, 0xa4093822299f31d0ULL, 0x082efa98ec4e6c89ULL}, at = 0;
    for (; at + 32 <= length; at += 32)
        for (int i = 0; i < 4; i++) {
            uint64_t w;
            __builtin_memcpy(&w, p + at + 8 * i, 8);
            lane[i] = ug_handoff_mix(lane[i], w);
        }
    for (; at + 8 <= length; at += 8) {
        uint64_t w;
        __builtin_memcpy(&w, p + at, 8);
        lane[0] = ug_handoff_mix(lane[0], w);
    }
    uint64_t last = 0;
    for (uint64_t k = 0; at + k < length; k++) last |= (uint64_t)p[at + k] << (8 * k);
    lane[1] = ug_handoff_mix(lane[1], last);
    uint64_t h = length * 0x9e3779b97f4a7c15ULL;
    for (int i = 0; i < 4; i++) h = ug_handoff_mix(h ^ (lane[i] >> 29), lane[i]);
    h ^= h >> 32;
    return h;
}
/* UG_PRESENTED's status for a UG_DISPLAY_PRESENT (WS2 part 1). */
enum {
    UG_DISPLAY_SHOWN = 0,           /* copied to the app's surface and posted */
    UG_DISPLAY_NO_SURFACE = 1,      /* the app has no surface (its overlay hidden, the screen off): shown once the surface comes back */
    UG_DISPLAY_SURFACE_FAILED = 2,  /* the surface refused the copy (ANativeWindow_lock) */
    UG_DISPLAY_NOTHING_NEW = 3,     /* no display framebuffer written since the last presentation: the surface shows it already */
    UG_DISPLAY_HELD = 4,            /* (WS2 part 4) held, not shown yet: as many render passes came since the last presentation as
                                     * CoreAnimation draws before it commits and waits in the middle of a frame (its flush every 64
                                     * render targets), so the frame may go on in the same framebuffer. The app shows it once the next
                                     * framebuffer pass is into another framebuffer or none comes soon, and drops it if that pass is into
                                     * the same one. A guest before part 4 counts it as another status */
    UG_DISPLAY_OUTCOMES = 5,
    /* A flag on the status (WS2 part 2, "the GPU's copy"): the app showed the GPU's copy of the frame, made at its command buffer's
     * end, and the framebuffer's own bytes, as the CPU reads them, differed from it in the rows compared: what an app before part 2
     * showed (those bytes) was not the frame. A guest before part 2 counts such an answer as another status. */
    UG_DISPLAY_BYTES_BEHIND = 0x100,
    /* Another (gp48, "frames in flight"), with UG_DISPLAY_NOTHING_NEW: a UG_PRESENT_AFTER presentation whose command buffer was not
     * done when the app's wait for it ran out (ddgpu.c, FLIGHT_WAIT_MS), or that the app did not know: nothing shown then (the frame
     * shows at a later presentation). Only a guest that sent UG_PRESENT_AFTER gets it. */
    UG_DISPLAY_FLIGHT_LATE = 0x200,
};
#define UG_FOURCC_BGRA 0x42475241u
#define UG_FOURCC_RGBA 0x52474241u
/* What a command buffer's write-back compares (WS1 part 9): every shared buffer it holds (before part 9); those its commands may
 * write, whole; or of those only the ranges they may write (the rows a render pass's scissored draws reach, a blit's rows), the
 * app's default. Every args[1]-th command buffer compares all it holds and counts what changed outside the ranges (missed). */
enum { UG_WB_HELD = 0, UG_WB_WRITTEN = 1, UG_WB_RANGES = 2 };
struct ug_object_call { uint32_t call, reserved; uint64_t args[2]; };
struct ug_device_call { uint32_t call, reserved; uint64_t args[4]; };

struct ug_cb_new { uint32_t queue, reserved; };
struct ug_cb_commit { uint32_t notify, reserved; };
struct ug_encoder_new { uint32_t command_buffer, reserved; };
struct ug_pass_attachment {
    uint32_t texture, resolve_texture;
    uint64_t level, slice, depth_plane, load, store;
    double clear[4];
    uint64_t resolve_level, resolve_slice, resolve_depth_plane, resolve_filter;
};
struct ug_render_pass {
    uint32_t command_buffer, visibility;
    struct ug_pass_attachment colors[8], depth, stencil;
    uint64_t width, height, array_length, samples;
};
struct ug_set_buffer { uint32_t stage, buffer, index, reserved; uint64_t offset; };
struct ug_set_bytes { uint32_t stage, index; uint64_t length; };
struct ug_set_texture { uint32_t stage, texture, index, reserved; };
struct ug_object { uint32_t object, reserved; };
struct ug_viewport { double values[6]; };
struct ug_draw { uint64_t primitive; uint32_t start, count, instances, base_instance; };
struct ug_dispatch { uint64_t size[3], per_group[3]; uint32_t threads, reserved; };
struct ug_copy_buffer { uint32_t source, destination; uint64_t source_offset, destination_offset, size; };
struct ug_fill_buffer { uint32_t buffer, value; uint64_t start, end; };
struct ug_present { uint32_t frame, reserved; };   /* reserved: UG_PRESENT_* for a UG_DISPLAY_PRESENT, else 0 */
enum { UG_PRESENT_AFTER = 1 };   /* gp48: the record's id is the command buffer this presentation shows; the app waits for it */
/* UG_ENC_CALL: one encoder command, the bridge call of the same name. objects are ids (0: none); args are the call's numbers in order
 * (a float as its bits in the low word, a signed value as its two's complement). */
enum {
    UG_CALL_SET_SAMPLER = 1,            /* objects[0] sampler; args stage, index */
    UG_CALL_SET_DEPTH_STENCIL = 2,      /* objects[0] state (0: none) */
    UG_CALL_SET_SCISSOR = 3,            /* args x, y, width, height */
    UG_CALL_SET_RASTER = 4,             /* args cull mode, winding, fill mode */
    UG_CALL_SET_STENCIL_REFERENCE = 5,  /* args front, back */
    UG_CALL_SET_BLEND_COLOR = 6,        /* args r, g, b, a (floats) */
    UG_CALL_SET_DEPTH_BIAS = 7,         /* args bias, slope scale, clamp (floats) */
    UG_CALL_DRAW_INDEXED = 8,           /* objects[0] index buffer; args primitive, count, index type, offset, instances, base vertex, base instance */
    UG_CALL_SET_BUFFER_OFFSET = 9,      /* args stage, offset, index */
    UG_CALL_COPY_TEXTURE = 10,          /* objects source, destination; args source slice, level, origin x y z, size w h d, destination slice,
                                           level, origin x y z */
    UG_CALL_BUFFER_TO_TEXTURE = 11,     /* objects buffer, texture; args offset, bytes per row, per image, size w h d, slice, level, origin x y z,
                                           options */
    UG_CALL_TEXTURE_TO_BUFFER = 12,     /* objects texture, buffer; args slice, level, origin x y z, size w h d, offset, bytes per row, per
                                           image, options */
    UG_CALL_SET_DEPTH_CLIP_MODE = 13,   /* args mode */
    UG_CALL_MEMORY_BARRIER = 14,        /* args after stages, before stages */
    UG_CALL_GENERATE_MIPMAPS = 15,      /* objects[0] texture */
    UG_CALL_USE_RESOURCE = 16,          /* objects buffer, texture (one of them); args usage, stages */
    UG_CALL_UPDATE_FENCE = 17,          /* objects[0] fence; args stages (a render encoder's MTLRenderStages after which; else 0). Task 12 */
    UG_CALL_WAIT_FENCE = 18,            /* objects[0] fence; args stages (a render encoder's MTLRenderStages before which; else 0). Task 12 */
};
struct ug_enc_call { uint32_t call; uint32_t objects[3]; uint64_t args[14]; };

struct ug_cb_done {
    uint32_t status;            /* Metal's MTLCommandBufferStatus: 4 completed, 5 error */
    uint32_t error_length;
    double gpu_start, gpu_end;  /* seconds, the bridge's clock */
    uint64_t app_us;            /* from the commit record to the completion on the app */
};
/* After UG_CB_DONE's error text, from an app that has it (WS1 part 7; an older app ends the record with the text, and an older guest
 * skips what follows it): where app_us went, and what the write-back compared and sent. A part 7 app sends UG_CB_SPLIT_V1 bytes, the
 * fields before send_us; a guest takes either. */
struct ug_cb_split {
    uint64_t queued_us;         /* the commit record waited for the executor (the records before it, pipelines made among them) */
    uint64_t commit_us;         /* nmb_command_buffer_commit itself (the bridge's encoding and submission on the executor) */
    uint64_t run_us;            /* from the commit's return to the completion handler (the GPU and the bridge's own waits) */
    uint64_t write_back_us;     /* comparing the held shared buffers with their shadows and sending the pages that differ */
    uint64_t compared_bytes;    /* the held shared buffers' bytes compared */
    uint64_t written_bytes;     /* the bytes sent back (UG_BUFFER_DATA) */
    uint32_t buffers, kept;     /* held shared buffers, and those of them the guest keeps in the app (UG_OBJECT_KEEP), not compared */
    /* WS1 part 9 */
    uint64_t send_us;           /* of write_back_us, the time sending (flow control included); the rest is comparing and copying */
    uint64_t cpu_us;            /* the thread's CPU time in the write-back: well under write_back_us, the thread waited for a CPU */
    uint64_t held_bytes;        /* the held shared buffers not kept: what a write-back before part 9 compared */
    uint64_t missed_bytes;      /* in a command buffer that compared all it holds (UG_OBJECT_WRITE_BACK), the bytes changed outside
                                 * the ranges tracked: a write the app did not see coming */
};
enum { UG_CB_SPLIT_V1 = 56 };
struct ug_failed { uint32_t op, length; };
/* For UG_DISPLAY_PRESENT: readback_us is the copy of the frame into the surface's buffer (since WS2 part 2 from the GPU's copy,
 * with its invalidate and the compare with the framebuffer's bytes), post_us ANativeWindow_unlockAndPost; status UG_DISPLAY_*, with
 * UG_DISPLAY_BYTES_BEHIND or'd in. */
struct ug_presented { uint32_t frame; int32_t status; uint64_t readback_us, post_us; };

_Static_assert(sizeof(struct ug_rec) == 16, "ug_rec");
_Static_assert(sizeof(struct ug_hello) == 64, "ug_hello");
_Static_assert(sizeof(struct ug_hello_reply) == 288, "ug_hello_reply");
_Static_assert(sizeof(struct ug_stream_lost) == 56, "ug_stream_lost");
_Static_assert(sizeof(struct ug_reply) == 16, "ug_reply");
_Static_assert(sizeof(struct ug_texture_region) == 88, "ug_texture_region");
_Static_assert(sizeof(struct ug_render_pipeline) == 8 + 8 * 72 + 40, "ug_render_pipeline");
_Static_assert(sizeof(struct ug_pass_attachment) == 112, "ug_pass_attachment");
_Static_assert(sizeof(struct ug_render_pass) == 8 + 10 * 112 + 32, "ug_render_pass");
_Static_assert(sizeof(struct ug_cb_done) == 32, "ug_cb_done");
_Static_assert(sizeof(struct ug_cb_split) == UG_CB_SPLIT_V1 + 32, "ug_cb_split");
_Static_assert(sizeof(struct ug_answer) == 16, "ug_answer");
_Static_assert(sizeof(struct ug_enc_call) == 128, "ug_enc_call");
_Static_assert(sizeof(struct ug_vertex_descriptor) == 8 + 2 * 31 * 24, "ug_vertex_descriptor");
_Static_assert(sizeof(struct ug_texture_view) == 64, "ug_texture_view");
_Static_assert(sizeof(struct ug_texture_on_buffer) == 32 + 15 * 8, "ug_texture_on_buffer");
_Static_assert(sizeof(struct ug_texture_on_surface) == 72 + 15 * 8, "ug_texture_on_surface");
_Static_assert(sizeof(struct ug_linked) == 16, "ug_linked");
_Static_assert(sizeof(struct ug_compute_linked) == 32, "ug_compute_linked");

/* FNV-1a, 64 bits: the probe's and the app's hash of texture bytes. */
static inline uint64_t ug_fnv1a64(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}
#define UG_FNV_BASIS 0xcbf29ce484222325ull

#endif
