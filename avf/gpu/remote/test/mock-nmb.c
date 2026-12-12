/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A CPU stand-in for libnmb.so, for the host test of the remote GPU's protocol (run-host-test.sh): just the bridge calls libddgpu.so
 * makes, enough to run avf-gpu-probe end to end without a GPU. It knows the probe's three functions by name (shaders/dd-probe.ll) and
 * runs them on the CPU: the triangle with its flat colour, and the fill kernel. Command buffers run on their own thread after commit, as
 * the real runtime's do, so the completion path (write-back, UG_CB_DONE from a runtime thread) is exercised.
 *
 * For the census (avf-ca-census against the remote device, WS1) it also takes what QuartzCore's renderer sends and runs none of it:
 * any function of a metallib, specialized or not; a pipeline of other functions, whose draws are counted and dropped; samplers,
 * depth-stencil states, texture views, indexed draws and the other state, kept or ignored (a scissor is kept: the probe's draws keep
 * to it); texture copies between and from buffers, and 2D textures over a buffer's rows (nmb_texture_new_linear, _on_buffer), run. So
 * the census goes as far as the calls go, and its pixel checks fail, which there is expected.
 *
 * Like libnmb it makes no texture in Apple's extended-range formats (550-555); nmb-remote sends them as RGBA16Float (115), which the
 * probe's pipeline may render into too: clears and the triangle write BGRA8 or RGBA16Float by the target's format, honouring the
 * pipeline's write mask (probe test x, WS1 parts 8 and 10).
 *
 * nmb_buffer_new_cached (licensed-bridge-0005, WS1 part 10) gives memory that is cached and not coherent, as Mali's: the CPU's view
 * (nmb_buffer_contents) is a copy of its own, which nmb_buffer_flush copies to the bytes the "GPU" (every command, texture and blit
 * here) reads and writes, and nmb_buffer_invalidate copies back, widened to 64-byte units as the hardware's invalidate drops whole
 * lines. So an app that misses a flush leaves the GPU reading stale bytes, one that misses an invalidate reads stale bytes itself,
 * and the probe's checks fail. Caches themselves (their speed, a line written back early) it cannot show.
 *
 * MOCK_NMB_COPY_FORM=WxH (WS2 part 2, run-metal-host-test.sh's ws2 copyform): a texture of that size over a cached buffer gets texels
 * of its own, copied from the buffer once at its making and never back, as if the runtime held it in an image of its own (metal2vulkan's
 * copy form) and its copy back were lost: what is drawn into it is in the texture (a blit from it finds it), never in the buffer's
 * bytes.
 *
 * Video frames (gp47, nmb_texture_new_on_surface): a YCbCr texture over a two-plane surface's bytes is converted on the CPU as the
 * bridge's kernel converts it, when made and again at a use after its seed moved (each conversion logged, "mock-nmb: YCbCr texture").
 * MOCK_NMB_YCBCR_WRONG (gp49, run-metal-host-test.sh's video wrong-*): a bridge that converts wrongly, for the probe to catch:
 * "matrix" takes BT.601 for every matrix (a BT.709 or BT.2020 picture off in its colours), "stale" never converts again after the
 * texture was made (the next frame by a blit shows the frame before). MOCK_NMB_YCBCR_NO_CPU=1 (gp49): a YCbCr texture's bytes refused
 * to the CPU (nmb_texture_get_bytes), as the tablet's bridge refuses them (gp47t: Refused(TextureBytesPrivate)); blits still read it.
 *
 * Devices (WS2 part 5, a device a session): each nmb_device_open makes a numbered device, logged ("mock-nmb: device N opened"); its
 * buffers, textures, queues and command buffers belong to it and keep it, as the runtime's handles keep its core: its release
 * logs how many of them are still alive, and it is freed when the last goes. A commit whose commands use a buffer or texture of
 * another device aborts ("mock-nmb: ... uses ... of device N"): no object crosses from one session's device to another's.
 *
 * MOCK_NMB_RUN_MS=ms (gp48, run-metal-host-test.sh's ws2 flight): every command buffer takes ms more to run, as a GPU's frame does,
 * so that a presentation's command buffer is not done when the guest's waitUntilScheduled comes; and they run one at a time in the
 * order of their commits, as one GPU queue runs them (without it each runs on its thread at once, which a command buffer committed
 * while another runs would overlap). */
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "NativeMetalObjects.h"

static _Thread_local char last_error[256];
static void *error_(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    vsnprintf(last_error, sizeof last_error, format, ap);
    va_end(ap);
    return NULL;
}
const char *nmb_last_error(void) { return last_error; }
const char *nmb_runtime_build(void) { return "mock-nmb (CPU)"; }

static double seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
static size_t copy_out(const char *text, char *out, size_t size) {
    if (out && size) snprintf(out, size, "%s", text);
    return strlen(text);
}

struct NmbDevice {
    unsigned number;
    _Atomic int alive;              /* its objects (buffers, textures, queues, command buffers) not yet released, plus 1 until released */
};
static _Atomic unsigned devices_made;
static NmbDevice *dev_hold(NmbDevice *d) {
    if (d) atomic_fetch_add(&d->alive, 1);
    return d;
}
static void dev_drop(NmbDevice *d) {
    if (d && atomic_fetch_sub(&d->alive, 1) == 1) {
        fprintf(stderr, "mock-nmb: device %u freed\n", d->number);
        free(d);
    }
}
struct NmbBuffer {
    NmbDevice *dev;
    uint64_t length;
    uint8_t *bytes;                 /* what the GPU reads and writes */
    uint8_t *host;                  /* nmb_buffer_new_cached: the CPU's view, NULL otherwise */
};
struct ycbcr;
struct NmbTexture {
    NmbDevice *dev;
    struct NmbTextureDescriptor d;
    struct ycbcr *yc;               /* gp47: a YCbCr texture over a surface's bytes, converted into bytes of its own (below) */
    uint8_t *bytes;
    uint64_t row;                   /* bytes from one row to the next: width * texel, or a texture over a buffer's rows */
    bool borrowed;                  /* bytes are a buffer's (nmb_texture_new_linear, _on_buffer), which the caller keeps */
    struct NmbTexture *parent;      /* a view shares its parent's bytes and holds a reference to it */
    _Atomic int refs;
};
struct NmbLibrary { uint32_t count; char **names; uint64_t *types; };
struct NmbFunction { char *name; uint64_t type; };
/* probe: the probe's functions, which the mock draws into colour attachment 0 (format 80 or 115) through its write mask */
struct NmbRenderPipeline { const char *vertex, *fragment; bool probe; uint64_t mask; };
struct NmbDepthStencil { struct NmbDepthStencilDescriptor d; };
struct NmbSampler { struct NmbSamplerDescriptor d; };
struct NmbComputePipeline { const char *name; };
struct NmbQueue { NmbDevice *dev; };

enum { STAGES = 3, SLOTS = 8 };
struct state {
    uint8_t bytes[STAGES][SLOTS][64];
    struct NmbBuffer *buffers[STAGES][SLOTS];
    uint64_t offsets[STAGES][SLOTS];
};
enum op_kind { OP_CLEAR, OP_DRAW, OP_DISPATCH, OP_COPY, OP_FILL, OP_TEXTURE_COPY };
struct op {
    enum op_kind kind;
    struct NmbTexture *target;
    double clear[4], viewport[6];
    uint32_t count;
    uint64_t mask;   /* OP_DRAW: the pipeline's MTLColorWriteMask (red 8, green 4, blue 2, alpha 1) */
    uint64_t scissor[4];   /* OP_DRAW: x, y, width, height (all of the target when no scissor was set) */
    struct state s;
    const char *pipeline;
    uint64_t threads;
    struct NmbBuffer *source, *destination;
    uint64_t source_offset, destination_offset, size;
    uint8_t value;
    /* OP_TEXTURE_COPY: whole rows of 4-byte texels between two textures or a texture and a buffer (rows of the given pitch) */
    struct NmbTexture *texture_from, *texture_to;
    uint64_t from_origin[3], to_origin[3], extent[3], pitch;
};
struct NmbCommandBuffer {
    NmbDevice *dev;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    struct op *ops;
    size_t count, capacity;
    uint64_t status;
    double start, end;
    void (*handler)(void *);
    void *context;
    uint64_t ticket;    /* MOCK_NMB_RUN_MS: its place in the order of commits (see the top) */
};
struct NmbEncoder {
    struct NmbCommandBuffer *cb;
    struct NmbTexture *target;
    struct NmbRenderPipeline *render;
    struct NmbComputePipeline *compute;
    double viewport[6];
    bool scissored;
    uint64_t scissor[4];
    struct state s;
};

static struct op *add(struct NmbCommandBuffer *cb, enum op_kind kind) {
    if (cb->count == cb->capacity) {
        cb->capacity = cb->capacity ? cb->capacity * 2 : 8;
        cb->ops = realloc(cb->ops, cb->capacity * sizeof *cb->ops);
    }
    struct op *o = &cb->ops[cb->count++];
    memset(o, 0, sizeof *o);
    o->kind = kind;
    return o;
}

/* ---- device ---- */

NmbDevice *nmb_device_open(const char *loader, const char *cache) {
    (void)loader, (void)cache;
    NmbDevice *d = calloc(1, sizeof(NmbDevice));
    d->number = atomic_fetch_add(&devices_made, 1) + 1;
    atomic_init(&d->alive, 1);
    fprintf(stderr, "mock-nmb: device %u opened\n", d->number);
    return d;
}
void nmb_device_release(NmbDevice *device) {
    if (!device) return;
    fprintf(stderr, "mock-nmb: device %u released, %d of its objects alive\n", device->number, atomic_load(&device->alive) - 1);
    dev_drop(device);
}
size_t nmb_device_name(const NmbDevice *device, char *out, size_t size) { (void)device; return copy_out("mock CPU device", out, size); }
size_t nmb_device_vendor_name(const NmbDevice *device, char *out, size_t size) { (void)device; return copy_out("host test", out, size); }
uint64_t nmb_device_max_buffer_length(const NmbDevice *device) { (void)device; return 1u << 30; }
/* As the tablet's libnmb (runtime v2) answers: the runtime-v1 query never, the runtime-v2 counters with SHENG_DIAG=1 only. */
bool nmb_device_shader_cache_stats(const NmbDevice *device, struct NmbShaderCacheStats *out) {
    (void)device, (void)out;
    error_("runtime-v1 statistics schema is unavailable; use runtime-v2 memory and metrics snapshots");
    return false;
}
/* The phase-1 observations (the trace's, WS2 part 3): with SHENG_PHASE1_OBS=1 the 48 words, all zero but the version, as a device
 * that saw no attachment read and no draw. */
bool nmb_device_runtime_metrics_v3(const NmbDevice *device, uint64_t *out, uint32_t capacity_u64, uint32_t *out_written) {
    (void)device;
    const char *on = getenv("SHENG_PHASE1_OBS");
    if (out_written) *out_written = 0;
    if (!on || strcmp(on, "1") || !out || !capacity_u64) return false;
    const uint32_t words = capacity_u64 < 48 ? capacity_u64 : 48;
    memset(out, 0, words * sizeof *out);
    out[0] = 3;
    if (out_written) *out_written = words;
    return true;
}
bool nmb_device_runtime_metrics(const NmbDevice *device, uint64_t *out) {
    (void)device;
    const char *diag = getenv("SHENG_DIAG");
    if (!diag || strcmp(diag, "1")) return false;
    memset(out, 0, 32 * sizeof *out);
    out[0] = 2;   /* no cache: all zero */
    return true;
}
bool nmb_device_max_threads_per_threadgroup(const NmbDevice *device, uint64_t out[3]) {
    (void)device;
    out[0] = out[1] = out[2] = 1024;
    return true;
}

/* The device queries the real runtime answers by selector, a few of them: a plausible GPU's answers, for the census's CARenderer
 * (QuartzCore asks supportsFamily: as it makes its Metal context). Families: Apple1-7 (1001-1007), Mac2 (2002), Common1-3 (3001-3003).
 * Two environment variables of host-serve change them, to see which answer moves CA (the census's constants):
 *   MOCK_NMB_ANSWERS=sel=value,...   more answers, or other values; a selector starting with max or min is a count, any other a flag
 *   MOCK_NMB_FAMILIES=1001,1009,...  the families supportsFamily: answers yes to, in place of the list above */
struct mock_answer { const char *selector; uint32_t kind; uint64_t value; };
static const struct mock_answer mock_defaults[] = {
    {"maxThreadgroupMemoryLength", NMB_ANSWER_COUNT, 32768},
    {"argumentBuffersSupport", NMB_ANSWER_COUNT, 1},
    {"readWriteTextureSupport", NMB_ANSWER_COUNT, 2},
    {"maxColorAttachments", NMB_ANSWER_COUNT, 8},
    {"minConstantBufferAlignmentBytes", NMB_ANSWER_COUNT, 4},
    {"maxTextureWidth1D", NMB_ANSWER_COUNT, 16384},     // without these the base class's limits read 0 x 0: CA's "Surface 226 x 66 is too large"
    {"maxTextureWidth2D", NMB_ANSWER_COUNT, 16384},
    {"maxTextureHeight2D", NMB_ANSWER_COUNT, 16384},
    {"maxTextureWidth3D", NMB_ANSWER_COUNT, 2048},
    {"maxTextureHeight3D", NMB_ANSWER_COUNT, 2048},
    {"maxTextureDepth3D", NMB_ANSWER_COUNT, 2048},
    {"maxTextureDimensionCube", NMB_ANSWER_COUNT, 16384},
    {"maxTextureLayers", NMB_ANSWER_COUNT, 2048},
    {"supports32BitFloatFiltering", NMB_ANSWER_FLAG, 1},
    {"supportsSIMDGroup", NMB_ANSWER_FLAG, 1},
    {"minimumLinearTextureAlignmentForPixelFormat:", NMB_ANSWER_COUNT_ARG, 16},
    {"supportsTextureSampleCount:", NMB_ANSWER_FLAG_ARG, 0},
    {"supportsFamily:", NMB_ANSWER_FLAG_ARG, 0},
    {"supportsPrimitiveType:", NMB_ANSWER_FLAG_ARG, 1},
};
static struct mock_answer *mock_answers;
static size_t mock_answer_count;
static uint64_t mock_families[32];
static size_t mock_family_count;
static pthread_once_t mock_answers_once = PTHREAD_ONCE_INIT;
static void mock_answers_init(void) {
    const size_t defaults = sizeof mock_defaults / sizeof *mock_defaults;
    mock_answers = calloc(defaults + 64, sizeof *mock_answers);
    memcpy(mock_answers, mock_defaults, sizeof mock_defaults);
    mock_answer_count = defaults;
    const char *more = getenv("MOCK_NMB_ANSWERS");
    for (char *list = more ? strdup(more) : NULL, *item = list ? strtok(list, ",") : NULL; item && mock_answer_count < defaults + 64;
         item = strtok(NULL, ",")) {
        char *equals = strchr(item, '=');
        if (!equals) continue;
        *equals = 0;
        const uint64_t value = strtoull(equals + 1, NULL, 0);
        size_t i = 0;
        while (i < mock_answer_count && strcmp(mock_answers[i].selector, item)) i++;
        if (i == mock_answer_count)
            mock_answers[mock_answer_count++] = (struct mock_answer){
                strdup(item), !strncmp(item, "max", 3) || !strncmp(item, "min", 3) ? NMB_ANSWER_COUNT : NMB_ANSWER_FLAG, 0};
        mock_answers[i].value = value;
    }
    const char *families = getenv("MOCK_NMB_FAMILIES");
    if (families) {
        for (const char *f = families; *f && mock_family_count < 32; f += strspn(f, ", ")) {
            char *after;
            mock_families[mock_family_count++] = strtoull(f, &after, 0);
            if (after == f) break;
            f = after;
        }
    } else {
        const uint64_t standard[] = {1001, 1002, 1003, 1004, 1005, 1006, 1007, 2002, 3001, 3002, 3003};
        memcpy(mock_families, standard, sizeof standard);
        mock_family_count = sizeof standard / sizeof *standard;
    }
}
const char *nmb_device_answer_selector(size_t index, uint32_t *kind) {
    pthread_once(&mock_answers_once, mock_answers_init);
    if (index >= mock_answer_count) return NULL;
    if (kind) *kind = mock_answers[index].kind;
    return mock_answers[index].selector;
}
bool nmb_device_answer(const NmbDevice *device, const char *selector, uint64_t arg, uint64_t *out) {
    (void)device;
    pthread_once(&mock_answers_once, mock_answers_init);
    for (size_t i = 0; selector && i < mock_answer_count; i++) {
        if (strcmp(mock_answers[i].selector, selector)) continue;
        if (!strcmp(selector, "supportsFamily:")) {
            *out = 0;
            for (size_t f = 0; f < mock_family_count; f++) *out |= mock_families[f] == arg;
        } else if (!strcmp(selector, "supportsTextureSampleCount:")) {
            *out = arg == 1 || arg == 4;
        } else {
            *out = mock_answers[i].value;
        }
        if (getenv("MOCK_NMB_ANSWERS_LOG")) fprintf(stderr, "mock: answer %s(%llu) = %llu\n", selector, (unsigned long long)arg, (unsigned long long)*out);
        return true;
    }
    error_("mock: no answer to %s", selector ? selector : "(null)");
    return false;
}

/* ---- resources ---- */

NmbBuffer *nmb_buffer_new(NmbDevice *device, uint64_t length, uint64_t options, const void *bytes) {
    (void)options;
    NmbBuffer *b = calloc(1, sizeof *b);
    b->dev = dev_hold(device);
    b->length = length;
    b->bytes = calloc(1, length ? length : 1);
    if (bytes) memcpy(b->bytes, bytes, length);
    return b;
}
NmbBuffer *nmb_buffer_new_cached(NmbDevice *device, uint64_t length, uint64_t options, const void *bytes) {
    NmbBuffer *b = nmb_buffer_new(device, length, options, bytes);
    if (b && ((options >> 4) & 0xf) <= 1) {
        b->host = malloc(length ? length : 1);
        memcpy(b->host, b->bytes, length);   /* the bridge flushes the initial bytes */
    }
    return b;
}
void nmb_buffer_release(NmbBuffer *b) {
    if (!b) return;
    free(b->bytes), free(b->host);
    dev_drop(b->dev);
    free(b);
}
void *nmb_buffer_contents(const NmbBuffer *b) { return b->host ? b->host : b->bytes; }
uint32_t nmb_buffer_host_cached(const NmbBuffer *b) { return b->host ? 2 : 0; }
static bool range_ok(const NmbBuffer *b, uint64_t offset, uint64_t length) {
    return b && offset <= b->length && length <= b->length - offset ? true : (error_("mock: range outside the buffer"), false);
}
bool nmb_buffer_flush(const NmbBuffer *b, uint64_t offset, uint64_t length) {
    if (!range_ok(b, offset, length)) return false;
    if (b->host) memcpy(b->bytes + offset, b->host + offset, length);   /* only what the CPU wrote: the caller's range */
    return true;
}
bool nmb_buffer_invalidate(const NmbBuffer *b, uint64_t offset, uint64_t length) {
    if (!range_ok(b, offset, length)) return false;
    if (!b->host || !length) return true;
    uint64_t lo = offset / 64 * 64, hi = (offset + length + 63) / 64 * 64;
    if (hi > b->length) hi = b->length;
    memcpy(b->host + lo, b->bytes + lo, hi - lo);   /* whole lines: what the CPU wrote there and did not flush is lost */
    return true;
}
size_t nmb_device_memory_report(const NmbDevice *device, char *out, size_t size) {
    (void)device;
    return copy_out("memory types: mock-nmb (CPU): SharedCached is cached and not coherent, a copy of its own that flushes and "
                    "invalidates move", out, size);
}

/* Bytes per texel of an uncompressed MTLPixelFormat, by its range of raw values (8-bit 1-14, 16-bit 20-55, 32-bit 53-94, 64-bit
 * 103-115, 128-bit 123-125; depth 252 and 260 are 4 and 8 here); 0 for the rest (compressed, YCbCr), which the mock does not make
 * (but YCbCr 500 and 505 over a surface's planes, gp47: texel_of). */
static uint64_t texel_bytes(uint64_t format) {
    if (format >= 1 && format <= 14) return 1;
    if (format >= 20 && format <= 45) return 2;
    if (format >= 53 && format <= 94) return 4;
    if (format >= 103 && format <= 115) return 8;
    if (format >= 123 && format <= 125) return 16;
    if (format == 250 || format == 252 || format == 255) return 4;
    if (format == 253 || format == 260) return 8;
    return 0;
}
/* A texture's bytes a texel: a YCbCr texture's converted texels are 4 (RGBA8Unorm or RGB10A2Unorm, as the bridge's backing). */
static uint64_t texel_of(const NmbTexture *t) { return t->yc ? 4 : texel_bytes(t->d.format); }
static void ycbcr_refresh(NmbTexture *t);
/* Level 0 of every slice is kept, rows of width * texel bytes; other levels are not stored. */
NmbTexture *nmb_texture_new(NmbDevice *device, const struct NmbTextureDescriptor *d) {
    const uint64_t texel = texel_bytes(d->format), slices = (d->depth ? d->depth : 1) * (d->array_length ? d->array_length : 1);
    if (!texel || !d->width || !d->height) return error_("the mock makes uncompressed textures only (format %llu)", (unsigned long long)d->format);
    NmbTexture *t = calloc(1, sizeof *t);
    t->d = *d;
    t->refs = 1;
    t->row = d->width * texel;
    t->bytes = calloc(d->width * d->height * slices, texel);
    if (!t->bytes) {
        free(t);
        return error_("no memory");
    }
    t->dev = dev_hold(device);
    return t;
}
void nmb_texture_release(NmbTexture *t) {
    if (!t || atomic_fetch_sub(&t->refs, 1) != 1) return;
    if (t->parent) nmb_texture_release(t->parent);
    else if (!t->borrowed) free(t->bytes);
    if (!t->parent) free(t->yc);
    dev_drop(t->dev);
    free(t);
}
void nmb_texture_describe(const NmbTexture *t, struct NmbTextureDescriptor *out) { *out = t->d; }
static bool region_ok(const NmbTexture *t, const uint64_t r[6], uint64_t bytes_per_row, uint64_t length) {
    const uint64_t texel = texel_of(t);
    return r[0] + r[3] <= t->d.width && r[1] + r[4] <= t->d.height && bytes_per_row >= r[3] * texel && length >= bytes_per_row * r[4];
}
bool nmb_texture_replace(NmbTexture *t, const uint64_t r[6], uint64_t level, uint64_t slice, const void *bytes, uint64_t bytes_per_row,
                         uint64_t bytes_per_image, uint64_t length) {
    (void)slice, (void)bytes_per_image;
    if (level) return true;   // only level 0 is kept
    if (!region_ok(t, r, bytes_per_row, length)) return error_("replace: bad region");
    const uint64_t texel = texel_of(t);
    for (uint64_t y = 0; y < r[4]; y++)
        memcpy(t->bytes + (r[1] + y) * t->row + r[0] * texel, (const uint8_t *)bytes + y * bytes_per_row, r[3] * texel);
    return true;
}
bool nmb_texture_get_bytes(const NmbTexture *t, void *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image, uint64_t length,
                           const uint64_t r[6], uint64_t level, uint64_t slice) {
    (void)level, (void)slice, (void)bytes_per_image;
    if (!region_ok(t, r, bytes_per_row, length)) return error_("get bytes: bad region");
    if ((t->yc || (t->parent && t->parent->yc)) && getenv("MOCK_NMB_YCBCR_NO_CPU"))   // gp49 (see the top)
        return error_("Refused(TextureBytesPrivate): a YCbCr texture's bytes are not read on the CPU (MOCK_NMB_YCBCR_NO_CPU)");
    ycbcr_refresh((NmbTexture *)t);   // the bridge converts again before a CPU read when the seed moved
    const uint64_t texel = texel_of(t);
    for (uint64_t y = 0; y < r[4]; y++)
        memcpy((uint8_t *)bytes + y * bytes_per_row, t->bytes + (r[1] + y) * t->row + r[0] * texel, r[3] * texel);
    return true;
}
static NmbTexture *mock_view(NmbTexture *parent, uint64_t format, uint64_t swizzle) {
    if (!parent || (parent->yc ? format != parent->d.format : texel_bytes(format) != texel_bytes(parent->d.format)))
        return error_("the mock views only formats of the same texel size (a YCbCr texture: its own format)");
    NmbTexture *t = calloc(1, sizeof *t);
    t->d = parent->d;
    t->yc = parent->yc;
    t->d.format = format;
    t->d.swizzle = swizzle;
    t->refs = 1;
    t->bytes = parent->bytes;
    t->row = parent->row;
    t->parent = parent->parent ? parent->parent : parent;
    atomic_fetch_add(&t->parent->refs, 1);
    t->dev = dev_hold(parent->dev);
    return t;
}
NmbTexture *nmb_texture_new_view(NmbTexture *parent, uint64_t format, uint64_t kind, const uint64_t levels[2], const uint64_t slices[2], bool whole) {
    (void)kind, (void)levels, (void)slices, (void)whole;
    return mock_view(parent, format, parent ? parent->d.swizzle : 0);
}
NmbTexture *nmb_texture_new_view_swizzle(NmbTexture *parent, uint64_t format, uint64_t kind, const uint64_t levels[2], const uint64_t slices[2],
                                         uint64_t swizzle) {
    (void)kind, (void)levels, (void)slices;
    return mock_view(parent, format, swizzle);
}
/* A 2D texture over a buffer's rows (the mock keeps one image); the buffer must outlive it, as the app's reference sees to. */
static NmbTexture *on_buffer(NmbBuffer *b, const struct NmbTextureDescriptor *d, uint64_t offset, uint64_t row) {
    const uint64_t texel = texel_bytes(d->format);
    if (!b || !texel || !d->width || !d->height || d->depth > 1 || d->array_length > 1)
        return error_("the mock makes 2D uncompressed textures over buffers only (format %llu)", (unsigned long long)d->format);
    if (row < d->width * texel || offset > b->length || row * (d->height - 1) + d->width * texel > b->length - offset)
        return error_("the texture (%llux%llu, rows %llu at %llu) does not fit its %llu-byte buffer", (unsigned long long)d->width,
                      (unsigned long long)d->height, (unsigned long long)row, (unsigned long long)offset, (unsigned long long)b->length);
    NmbTexture *t = calloc(1, sizeof *t);
    t->d = *d;
    t->refs = 1;
    t->bytes = b->bytes + offset;
    t->row = row;
    t->borrowed = true;
    t->dev = dev_hold(b->dev);
    unsigned long long w = 0, h = 0;
    const char *copy_form = getenv("MOCK_NMB_COPY_FORM");   // see the top
    if (b->host && copy_form && sscanf(copy_form, "%llux%llu", &w, &h) == 2 && w == d->width && h == d->height) {
        const size_t length = (size_t)(row * (d->height - 1) + d->width * texel);
        t->bytes = malloc(length);
        memcpy(t->bytes, b->bytes + offset, length);
        t->borrowed = false;
    }
    return t;
}
NmbTexture *nmb_texture_new_linear(NmbBuffer *b, const struct NmbTextureDescriptor *d, uint64_t offset, uint64_t bytes_per_row,
                                   uint64_t bytes_per_image) {
    (void)bytes_per_image;
    return on_buffer(b, d, offset, bytes_per_row);
}
NmbTexture *nmb_texture_new_on_buffer(NmbBuffer *b, const struct NmbTextureDescriptor *d, uint64_t offset, uint64_t bytes_per_row,
                                      bool iosurface) {
    (void)iosurface;
    return on_buffer(b, d, offset, bytes_per_row);
}
/* gp47 ("video frames", nmb-remote.c): a texture in a YCbCr format over a two-plane surface's bytes, 500 (8-bit codes, '420v' and
 * '420f') or 505 (10-bit codes in the top of 16-bit words, 'x420' and 'xf20'), 4:2:0, over plane 0. As the bridge's
 * (NativeMetalYCbCr.rs and its kernel shaders/ycbcr_convert.metal, output "converted"): the fixed-point coefficients for the range
 * (full for '420f' and 'xf20', else video) and the matrix (0 BT.601, 1 BT.709, 2 BT.2020), the 9/3/3/1 chroma filter, the texels
 * RGBA8Unorm (500) or RGB10A2Unorm (505) of its own; converted when made and again at a bind, a copy from it or a CPU read when the
 * seed reader's value moved since (each conversion logged, the first 40). Plane textures in R8, RG8, R16 or RG16 are textures over
 * the buffer's rows, as nmb_texture_new_on_buffer's. */
struct ycbcr {
    NmbBuffer *source;              /* the caller keeps it alive (the app's texture holds its buffer) */
    uint64_t luma_offset, luma_row, chroma_offset, chroma_row, chroma_w, chroma_h;
    uint32_t bits_mode, range, ostype;
    int k[6];                       /* kb_r, kr_r, kb_g, kr_g, kb_b, kr_b */
    NmbSurfaceSeedFn seed;
    const void *context;
    uint32_t last_seed;
};
static _Atomic unsigned ycbcr_logged;
static uint32_t ycbcr_code(const uint8_t *src, uint64_t row_base, uint64_t index, uint32_t bits_mode) {
    if (!bits_mode) return src[row_base + index];
    uint16_t v;
    memcpy(&v, src + row_base + index * 2, 2);
    return v >> 6;
}
static void ycbcr_convert(NmbTexture *t, const char *why) {
    const struct ycbcr *y = t->yc;
    const uint8_t *src = y->source->bytes;   // what the GPU reads
    const uint32_t bits = y->bits_mode ? 10 : 8, max_code = (1u << bits) - 1, up = 10 - bits;
    for (uint64_t gy = 0; gy < t->d.height; gy++)
        for (uint64_t gx = 0; gx < t->d.width; gx++) {
            const uint32_t yc = ycbcr_code(src, y->luma_offset + gy * y->luma_row, gx, y->bits_mode);
            const uint64_t cx0 = (gx >> 1) < y->chroma_w - 1 ? gx >> 1 : y->chroma_w - 1;
            const uint64_t cx1 = gx & 1 ? (cx0 + 1 < y->chroma_w - 1 ? cx0 + 1 : y->chroma_w - 1) : cx0 ? cx0 - 1 : 0;
            const uint64_t cy0 = (gy >> 1) < y->chroma_h - 1 ? gy >> 1 : y->chroma_h - 1;
            const uint64_t cy1 = gy & 1 ? (cy0 + 1 < y->chroma_h - 1 ? cy0 + 1 : y->chroma_h - 1) : cy0 ? cy0 - 1 : 0;
            uint32_t c[2];
            for (int i = 0; i < 2; i++) {
                const uint64_t r0 = y->chroma_offset + cy0 * y->chroma_row, r1 = y->chroma_offset + cy1 * y->chroma_row;
                c[i] = (9 * ycbcr_code(src, r0, cx0 * 2 + i, y->bits_mode) + 3 * ycbcr_code(src, r0, cx1 * 2 + i, y->bits_mode) +
                        3 * ycbcr_code(src, r1, cx0 * 2 + i, y->bits_mode) + ycbcr_code(src, r1, cx1 * 2 + i, y->bits_mode) + 8) >> 4;
            }
            const int luma = y->range == 0 ? 9576 * ((int)(yc << up) - 64) : 256 * (int)((yc * 32768u + (max_code >> 1)) / max_code);
            const int cb = (int)(c[0] << up) - 512, cr = (int)(c[1] << up) - 512;
            float v[3];
            for (int i = 0; i < 3; i++) {
                const int sum = luma + y->k[2 * i] * cb + y->k[2 * i + 1] * cr, q = (sum + 2048) >> 12;
                v[i] = (float)(q < 0 ? 0 : q > 2048 ? 2048 : q) * (1.0f / 2048.0f);
            }
            uint8_t *at = t->bytes + gy * t->row + gx * 4;
            if (t->d.format == 500) {
                for (int i = 0; i < 3; i++) at[i] = (uint8_t)lrintf(v[i] * 255.0f);
                at[3] = 255;
            } else {
                const uint32_t word = (uint32_t)lrintf(v[0] * 1023.0f) | (uint32_t)lrintf(v[1] * 1023.0f) << 10 |
                                      (uint32_t)lrintf(v[2] * 1023.0f) << 20 | 3u << 30;
                memcpy(at, &word, 4);
            }
        }
    if (atomic_fetch_add(&ycbcr_logged, 1) < 40)
        fprintf(stderr, "mock-nmb: YCbCr texture %p (format %llu, %llux%llu, '%c%c%c%c') converted %s (seed %u)\n", (void *)t,
                (unsigned long long)t->d.format, (unsigned long long)t->d.width, (unsigned long long)t->d.height, (char)(y->ostype >> 24),
                (char)(y->ostype >> 16), (char)(y->ostype >> 8), (char)y->ostype, why, y->last_seed);
}
static const char *ycbcr_wrong(void) {
    const char *wrong = getenv("MOCK_NMB_YCBCR_WRONG");
    return wrong ? wrong : "";
}
static void ycbcr_refresh(NmbTexture *t) {
    if (!t || !t->yc || !strcmp(ycbcr_wrong(), "stale")) return;
    NmbTexture *owner = t->parent ? t->parent : t;
    struct ycbcr *y = owner->yc;
    const uint32_t seed = y->seed ? y->seed(y->context) : 0;
    if (y->seed && seed == y->last_seed) return;
    y->last_seed = seed;
    ycbcr_convert(owner, y->seed ? "again (the seed moved)" : "again (no seed)");
}
NmbTexture *nmb_texture_new_on_surface(NmbDevice *device, NmbBuffer *b, const struct NmbTextureDescriptor *d, uint64_t offset,
                                       uint64_t bytes_per_row, uint32_t pixel_format, uint64_t plane, uint64_t width, uint64_t height,
                                       uint64_t chroma_offset, uint64_t chroma_bytes_per_row, uint32_t ycbcr_matrix,
                                       NmbSurfaceSeedFn surface_seed, const void *surface_context) {
    (void)device, (void)width, (void)height;
    if (!b || !d) return error_("a texture over a surface without a buffer or a descriptor");
    if (d->format != 500 && d->format != 505) return on_buffer(b, d, offset, bytes_per_row);
    const uint32_t bits_mode = d->format == 505;
    if (d->type != 2 || plane || !d->width || !d->height || d->depth > 1 || d->levels > 1 || d->array_length > 1 || !chroma_bytes_per_row)
        return error_("two-plane YCbCr textures need plane 0, 2D, one level and a chroma plane (plane %llu, type %llu)",
                      (unsigned long long)plane, (unsigned long long)d->type);
    const uint64_t code = bits_mode ? 2 : 1, cw = (d->width + 1) / 2, ch = (d->height + 1) / 2;
    if (bytes_per_row < d->width * code || chroma_bytes_per_row < cw * 2 * code ||
        offset + (d->height - 1) * bytes_per_row + d->width * code > b->length ||
        chroma_offset + (ch - 1) * chroma_bytes_per_row + cw * 2 * code > b->length)
        return error_("ycbcr plane layout outside the %llu-byte buffer", (unsigned long long)b->length);
    static const int k[2][3][6] = {   // [range][matrix]: video, full; BT.601, BT.709, BT.2020
        {{-9, 13123, -3218, -6686, 16591, 9}, {-1, 14743, -1753, -4383, 17373, 1}, {0, 13806, -1540, -5349, 17614, -1}},
        {{-8, 11483, -2816, -5850, 14518, 8}, {-1, 12900, -1534, -3835, 15201, 1}, {0, 12080, -1348, -4680, 15412, -1}}};
    const uint32_t full = pixel_format == 0x34323066 || pixel_format == 0x78663230;   // '420f', 'xf20'
    NmbTexture *t = calloc(1, sizeof *t);
    struct ycbcr *y = calloc(1, sizeof *y);
    *y = (struct ycbcr){b, offset, bytes_per_row, chroma_offset, chroma_bytes_per_row, cw, ch, bits_mode, full, pixel_format, {0},
                        surface_context ? surface_seed : NULL, surface_context, 0};
    memcpy(y->k, k[full][ycbcr_matrix < 3 && strcmp(ycbcr_wrong(), "matrix") ? ycbcr_matrix : 0], sizeof y->k);
    y->last_seed = y->seed ? y->seed(y->context) : 0;
    t->d = *d;
    t->yc = y;
    t->refs = 1;
    t->row = d->width * 4;
    t->bytes = calloc(d->width * d->height, 4);
    t->dev = dev_hold(b->dev);
    ycbcr_convert(t, "when made");
    return t;
}
uint64_t nmb_device_linear_bytes_per_row(const NmbDevice *device, uint64_t format, uint64_t width) {
    (void)device;
    const uint64_t texel = texel_bytes(format);
    if (!texel) {
        error_("the mock has no linear rows for format %llu", (unsigned long long)format);
        return 0;
    }
    return (width * texel + 15) / 16 * 16;
}

/* ---- functions and pipelines ---- */

static const char *const known[3] = {"dd_probe_vertex", "dd_probe_fragment", "dd_probe_fill"};
static const uint64_t known_types[3] = {1, 2, 3};

void nmb_library_release(NmbLibrary *lib);
static bool contains(const uint8_t *bytes, size_t length, const char *name) {
    size_t n = strlen(name);
    for (size_t i = 0; i + n <= length; i++)
        if (!memcmp(bytes + i, name, n)) return true;
    return false;
}
static void library_add(NmbLibrary *lib, const char *name, size_t n, uint64_t type) {
    char **names = realloc(lib->names, sizeof *names * (lib->count + 1));
    uint64_t *types = realloc(lib->types, sizeof *types * (lib->count + 1));
    if (names) lib->names = names;
    if (types) lib->types = types;
    if (!names || !types) return;
    lib->names[lib->count] = strndup(name, n);
    lib->types[lib->count++] = type;
}
/* A metallib's function list (the layout metal/metallib.py writes, which is the container's: the list's offset is the u64 at byte 24;
 * per function a u32 size and tags, a fourcc and a u16 length each, up to ENDT), so a library of any functions lists them, a QuartzCore
 * library included (the census, metal/avf-ca-census.m). The stage byte of TYPE becomes the Metal function type. */
static bool library_list(NmbLibrary *lib, const uint8_t *b, size_t length) {
    static const uint64_t types[9] = {1, 2, 3, 5, 5, 5, 6, 7, 8};   /* vertex, fragment, kernel, ..., visible, intersection, mesh, object */
    uint64_t at;
    uint32_t count;
    if (length < 0x58) return false;
    memcpy(&at, b + 24, 8);
    if (at > length - 4) return false;
    memcpy(&count, b + at, 4);
    at += 4;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t size;
        if (at > length - 4) return false;
        memcpy(&size, b + at, 4);
        if (size < 4 || size > length - at) return false;
        const uint64_t end = at + size;
        const char *name = NULL;
        size_t name_length = 0;
        uint64_t type = 5;
        for (uint64_t p = at + 4; p + 4 <= end && memcmp(b + p, "ENDT", 4);) {
            uint16_t n;
            if (p + 6 > end) return false;
            memcpy(&n, b + p + 4, 2);
            if (p + 6 + n > end) return false;
            if (!memcmp(b + p, "NAME", 4) && n) name = (const char *)b + p + 6, name_length = strnlen(name, n);
            if (!memcmp(b + p, "TYPE", 4) && n) type = b[p + 6] < 9 ? types[b[p + 6]] : 5;
            p += 6 + (uint64_t)n;
        }
        if (name) library_add(lib, name, name_length, type);
        at = end;
    }
    return true;
}
NmbLibrary *nmb_library_new(NmbDevice *device, const void *bytes, size_t length, bool air) {
    (void)device;
    const uint8_t *b = bytes;
    static const uint8_t raw[4] = {'B', 'C', 0xc0, 0xde}, wrapped[4] = {0xde, 0xc0, 0x17, 0x0b}, metallib[4] = {'M', 'T', 'L', 'B'};
    if (length < 4 || (air ? memcmp(b, raw, 4) && memcmp(b, wrapped, 4) : memcmp(b, metallib, 4) != 0))
        return error_(air ? "the mock takes AIR bitcode" : "the mock takes a metallib (MTLB)");
    NmbLibrary *lib = calloc(1, sizeof *lib);
    if (!lib) return error_("no memory");
    if (air) {   /* bare AIR (avf-gpu-probe): the probe's functions it mentions */
        for (int i = 0; i < 3; i++)
            if (contains(b, length, known[i])) library_add(lib, known[i], strlen(known[i]), known_types[i]);
    } else if (!library_list(lib, b, length)) {
        nmb_library_release(lib);
        return error_("a metallib whose function list does not parse");
    }
    return lib;
}
void nmb_library_release(NmbLibrary *lib) {
    for (uint32_t i = 0; i < lib->count; i++) free(lib->names[i]);
    free(lib->names);
    free(lib->types);
    free(lib);
}
uint32_t nmb_library_function_count(const NmbLibrary *lib) { return lib->count; }
size_t nmb_library_function_name(const NmbLibrary *lib, uint32_t index, char *out, size_t size) {
    return index < lib->count ? copy_out(lib->names[index], out, size) : 0;
}
NmbFunction *nmb_function_new(NmbLibrary *lib, const char *name) {
    for (uint32_t i = 0; i < lib->count; i++)
        if (!strcmp(lib->names[i], name)) {
            NmbFunction *fn = calloc(1, sizeof *fn);
            if (!fn || !(fn->name = strdup(name))) {
                free(fn);
                return error_("no memory");
            }
            fn->type = lib->types[i];
            return fn;
        }
    return error_("no function %s", name);
}
/* Specialized functions are the library's function: the mock runs none of QuartzCore's, so the constants are checked and dropped. */
static bool constants_ok(const struct NmbConstant *constants, uint32_t count) {
    for (uint32_t i = 0; i < count; i++)
        if (!constants[i].type || (constants[i].length && !constants[i].bytes)) return false;
    return true;
}
NmbFunction *nmb_function_new_specialized(NmbLibrary *lib, const char *name, const struct NmbConstant *constants, uint32_t count) {
    if (!constants_ok(constants, count)) return error_("specialized %s: a constant without a type or bytes", name);
    return nmb_function_new(lib, name);
}
NmbFunction *nmb_function_new_specialized_zero_rest(NmbLibrary *lib, const char *name, const struct NmbConstant *constants, uint32_t count) {
    return nmb_function_new_specialized(lib, name, constants, count);
}
NmbFunction *nmb_function_new_zero_constants(NmbLibrary *lib, const char *name) { return nmb_function_new(lib, name); }
bool nmb_function_set_specialized_name(NmbFunction *fn, const char *name) {
    (void)fn, (void)name;
    return true;   // the alias names the function in Metal's reports; the mock keeps the library's name
}
NmbFunction *nmb_function_new_required_constants(NmbLibrary *lib, const char *name, uint32_t one_index) {
    (void)one_index;
    return nmb_function_new(lib, name);
}
void nmb_function_release(NmbFunction *fn) {
    free(fn->name);
    free(fn);
}
uint64_t nmb_function_type(const NmbFunction *fn) { return fn->type; }

/* MOCK_NMB_PIPELINE_MS=each[,n:ms]: each render pipeline takes `each` ms to make, the nth (from 1) `ms`, as a phone's shader compiler
 * does (the tablet's first CA frame: about 60 ms a pipeline and one of 3.2 s), to see what CA does with slow pipelines. */
static void mock_pipeline_delay(void) {
    static atomic_uint made;
    const char *v = getenv("MOCK_NMB_PIPELINE_MS");
    if (!v) return;
    unsigned n = atomic_fetch_add(&made, 1) + 1, slow = 0;
    char *after;
    unsigned long ms = strtoul(v, &after, 10), slow_ms = 0;
    if (*after == ',') {
        slow = (unsigned)strtoul(after + 1, &after, 10);
        if (*after == ':') slow_ms = strtoul(after + 1, NULL, 10);
    }
    if (n == slow) ms = slow_ms;
    struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) < 0) {}
}

/* Linked functions (gp45): a pipeline that has any logs its lists by function name, "mock-nmb: <what> linked functions: [a b] [c]
 * ...", which run-host-test.sh compares with what the probe's test f gave; a null handle in a list refuses the pipeline. */
static bool log_linked(const char *what, NmbFunction *const *const lists[], const uint64_t counts[], int n) {
    char line[1024];
    int at = snprintf(line, sizeof line, "mock-nmb: %s linked functions:", what);
    for (int i = 0; i < n; i++) {
        at += snprintf(line + at, at < (int)sizeof line ? sizeof line - at : 0, " [");
        for (uint64_t k = 0; k < counts[i]; k++) {
            if (!lists[i] || !lists[i][k]) return false;
            at += snprintf(line + at, at < (int)sizeof line ? sizeof line - at : 0, "%s%s", k ? " " : "", lists[i][k]->name);
        }
        at += snprintf(line + at, at < (int)sizeof line ? sizeof line - at : 0, "]");
    }
    fprintf(stderr, "%s\n", line);
    return true;
}

NmbRenderPipeline *nmb_render_pipeline_new(NmbDevice *device, const struct NmbRenderPipelineDescriptor *d) {
    (void)device;
    if (!d->vertex) return error_("no vertex function");
    const uint64_t counts[4] = {d->vertex_linked_count, d->vertex_private_linked_count, d->fragment_linked_count,
                                d->fragment_private_linked_count};
    NmbFunction *const *const lists[4] = {d->vertex_linked, d->vertex_private_linked, d->fragment_linked, d->fragment_private_linked};
    if ((counts[0] || counts[1] || counts[2] || counts[3]) && !log_linked("render pipeline", lists, counts, 4))
        return error_("a null linked function");
    mock_pipeline_delay();
    NmbRenderPipeline *p = calloc(1, sizeof *p);
    p->vertex = d->vertex->name;
    p->fragment = d->fragment ? d->fragment->name : NULL;
    p->probe = p->fragment && !strcmp(p->vertex, known[0]) && !strcmp(p->fragment, known[1]) &&
               (d->colors[0].format == 80 || d->colors[0].format == 115);
    p->mask = d->colors[0].write_mask;
    return p;
}
void nmb_render_pipeline_release(NmbRenderPipeline *p) { free(p); }
NmbDepthStencil *nmb_depth_stencil_new(NmbDevice *device, const struct NmbDepthStencilDescriptor *d) {
    (void)device;
    NmbDepthStencil *s = calloc(1, sizeof *s);
    s->d = *d;
    return s;
}
void nmb_depth_stencil_release(NmbDepthStencil *s) { free(s); }
NmbSampler *nmb_sampler_new(NmbDevice *device, const struct NmbSamplerDescriptor *d) {
    (void)device;
    NmbSampler *s = calloc(1, sizeof *s);
    s->d = *d;
    return s;
}
void nmb_sampler_release(NmbSampler *s) { free(s); }
/* Fences (task 12): a command buffer's commands run here in order on one thread, so a fence orders nothing; it checks that an encoder
 * names a fence of its own device, and counts the updates and waits that named it (said at its release). */
struct NmbFence { NmbDevice *dev; _Atomic uint64_t updates, waits, stages; };
NmbFence *nmb_fence_new(NmbDevice *device) {
    NmbFence *f = calloc(1, sizeof *f);
    f->dev = dev_hold(device);
    return f;
}
void nmb_fence_release(NmbFence *f) {
    if (!f) return;
    fprintf(stderr, "mock-nmb: fence released after %llu updates and %llu waits (stages %#llx)\n",
            (unsigned long long)atomic_load(&f->updates), (unsigned long long)atomic_load(&f->waits),
            (unsigned long long)atomic_load(&f->stages));
    dev_drop(f->dev);
    free(f);
}
NmbComputePipeline *nmb_compute_pipeline_new(NmbDevice *device, NmbFunction *fn) {
    (void)device;
    if (fn->type != 3) return error_("%s is not a kernel", fn->name);
    NmbComputePipeline *p = calloc(1, sizeof *p);
    p->name = fn->name;
    return p;
}
NmbComputePipeline *nmb_compute_pipeline_new_with_descriptor(NmbDevice *device, const struct NmbComputePipelineDescriptor *d,
                                                             const struct NmbPipelineOptions *options) {
    if (options && options->archive_count) return error_("binary archives");
    const uint64_t counts[2] = {d->linked_count, d->private_linked_count};
    NmbFunction *const *const lists[2] = {d->linked, d->private_linked};
    if ((counts[0] || counts[1]) && !log_linked("compute pipeline", lists, counts, 2)) return error_("a null linked function");
    return nmb_compute_pipeline_new(device, d->function);
}
void nmb_compute_pipeline_release(NmbComputePipeline *p) { free(p); }
uint64_t nmb_compute_pipeline_max_threads(const NmbComputePipeline *p) { (void)p; return 1024; }
uint64_t nmb_compute_pipeline_execution_width(const NmbComputePipeline *p) { (void)p; return 32; }

/* ---- queues and command buffers ---- */

NmbQueue *nmb_queue_new(NmbDevice *device) {
    NmbQueue *q = calloc(1, sizeof(NmbQueue));
    q->dev = dev_hold(device);
    return q;
}
void nmb_queue_release(NmbQueue *q) {
    if (q) dev_drop(q->dev);
    free(q);
}
NmbCommandBuffer *nmb_command_buffer_new(NmbQueue *q) {
    NmbCommandBuffer *cb = calloc(1, sizeof *cb);
    cb->dev = dev_hold(q->dev);
    pthread_mutex_init(&cb->mu, NULL);
    pthread_cond_init(&cb->cv, NULL);
    return cb;
}
void nmb_command_buffer_release(NmbCommandBuffer *cb) {
    if (!cb) return;
    free(cb->ops);
    pthread_mutex_destroy(&cb->mu);
    pthread_cond_destroy(&cb->cv);
    dev_drop(cb->dev);
    free(cb);
}
bool nmb_command_buffer_on_completed(NmbCommandBuffer *cb, void (*handler)(void *), void *context) {
    cb->handler = handler;
    cb->context = context;
    return true;
}

static double edge(const float a[2], const float b[2], double x, double y) { return (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]); }
static uint8_t unorm8(double v) { return (uint8_t)lrint(fmin(fmax(v, 0), 1) * 255); }
/* One texel of a clear (mask 15) or a draw: BGRA8 bytes, or RGBA16Float halves for format 115 (rounded by the compiler's _Float16). */
static void put(struct NmbTexture *t, uint64_t x, uint64_t y, const double rgba[4], uint64_t mask) {
    const uint64_t bit[4] = {8, 4, 2, 1};   // red, green, blue, alpha
    if (t->d.format == 115) {
        uint8_t *at = t->bytes + y * t->row + x * 8;
        for (int c = 0; c < 4; c++) {
            if (!(mask & bit[c])) continue;
            const _Float16 h = (_Float16)rgba[c];
            memcpy(at + 2 * c, &h, 2);
        }
        return;
    }
    if (texel_bytes(t->d.format) != 4) return;   // the census's other targets: not drawn here
    uint8_t *at = t->bytes + y * t->row + x * 4;
    const int byte[4] = {2, 1, 0, 3};   // BGRA
    for (int c = 0; c < 4; c++)
        if (mask & bit[c]) at[byte[c]] = unorm8(rgba[c]);
}

static void run(struct op *o) {
    switch (o->kind) {
    case OP_CLEAR: {
        for (uint64_t y = 0; y < o->target->d.height; y++)
            for (uint64_t x = 0; x < o->target->d.width; x++) put(o->target, x, y, o->clear, 15);
        break;
    }
    case OP_DRAW: {
        /* dd_probe_vertex: positions from vertex buffer 0 (bytes); dd_probe_fragment: the colour in fragment buffer 0 */
        const float(*ndc)[2] = (const float(*)[2])o->s.bytes[1][0];
        const float *color = (const float *)o->s.bytes[2][0];
        const double rgba[4] = {color[0], color[1], color[2], color[3]};
        for (uint32_t first = 0; first + 3 <= o->count; first += 3) {
            float p[3][2];
            for (int i = 0; i < 3; i++) {
                p[i][0] = (float)(o->viewport[0] + (ndc[first + i][0] + 1) / 2 * o->viewport[2]);
                p[i][1] = (float)(o->viewport[1] + (1 - ndc[first + i][1]) / 2 * o->viewport[3]);
            }
            const uint64_t *r = o->scissor;
            for (uint64_t y = r[1]; y < o->target->d.height && y < r[1] + r[3]; y++)
                for (uint64_t x = r[0]; x < o->target->d.width && x < r[0] + r[2]; x++) {
                    double e0 = edge(p[0], p[1], x + 0.5, y + 0.5), e1 = edge(p[1], p[2], x + 0.5, y + 0.5), e2 = edge(p[2], p[0], x + 0.5, y + 0.5);
                    if ((e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0)) put(o->target, x, y, rgba, o->mask);
                }
        }
        break;
    }
    case OP_DISPATCH: {
        /* dd_probe_fill: out[id] = id * 2654435761 + seed */
        struct NmbBuffer *out = o->s.buffers[0][0];
        uint32_t seed;
        memcpy(&seed, o->s.bytes[0][1], 4);
        uint32_t *words = (uint32_t *)(out->bytes + o->s.offsets[0][0]);
        uint64_t n = (out->length - o->s.offsets[0][0]) / 4;
        for (uint64_t id = 0; id < o->threads && id < n; id++) words[id] = (uint32_t)id * 2654435761u + seed;
        break;
    }
    case OP_COPY: memmove(o->destination->bytes + o->destination_offset, o->source->bytes + o->source_offset, o->size); break;
    case OP_FILL: memset(o->destination->bytes + o->destination_offset, o->value, o->size); break;
    case OP_TEXTURE_COPY: {
        const NmbTexture *any = o->texture_from ? o->texture_from : o->texture_to;
        const uint64_t texel = texel_of(any), row = o->extent[0] * texel;
        for (uint64_t y = 0; y < o->extent[1]; y++) {
            const uint8_t *from = o->texture_from ? o->texture_from->bytes + (o->from_origin[1] + y) * o->texture_from->row + o->from_origin[0] * texel
                                                  : o->source->bytes + o->source_offset + y * o->pitch;
            uint8_t *to = o->texture_to ? o->texture_to->bytes + (o->to_origin[1] + y) * o->texture_to->row + o->to_origin[0] * texel
                                        : o->destination->bytes + o->destination_offset + y * o->pitch;
            memmove(to, from, row);
        }
        break;
    }
    }
}

/* MOCK_NMB_RUN_MS (see the top): the run's time, -1 before it is read; the commits' order and the one running. */
static long run_ms = -1;
static pthread_mutex_t run_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t run_cv = PTHREAD_COND_INITIALIZER;
static uint64_t run_tickets, run_serving;
static void *execute(void *context) {
    NmbCommandBuffer *cb = context;
    pthread_mutex_lock(&run_mu);
    const long ms = run_ms;
    while (ms > 0 && run_serving != cb->ticket) pthread_cond_wait(&run_cv, &run_mu);
    pthread_mutex_unlock(&run_mu);
    cb->start = seconds();
    if (ms > 0) {
        const struct timespec t = {(time_t)(ms / 1000), (ms % 1000) * 1000000L};
        nanosleep(&t, NULL);
    }
    for (size_t i = 0; i < cb->count; i++) run(&cb->ops[i]);
    cb->end = seconds();
    if (ms > 0) {
        pthread_mutex_lock(&run_mu);
        run_serving++;
        pthread_cond_broadcast(&run_cv);
        pthread_mutex_unlock(&run_mu);
    }
    pthread_mutex_lock(&cb->mu);
    cb->status = 4;
    pthread_cond_broadcast(&cb->cv);
    pthread_mutex_unlock(&cb->mu);
    if (cb->handler) cb->handler(cb->context);
    return NULL;
}
/* What a command buffer's commands use is its device's (see the top): else the mock aborts. */
static void same_device(const NmbCommandBuffer *cb, const NmbDevice *d, const char *what) {
    if (!d || d == cb->dev) return;
    fprintf(stderr, "mock-nmb: a command buffer of device %u uses a %s of device %u\n", cb->dev ? cb->dev->number : 0, what, d->number);
    abort();
}
bool nmb_command_buffer_commit(NmbCommandBuffer *cb) {
    if (cb->status) return error_("committed already");
    for (size_t i = 0; i < cb->count; i++) {
        const struct op *o = &cb->ops[i];
        if (o->target) same_device(cb, o->target->dev, "texture");
        if (o->texture_from) same_device(cb, o->texture_from->dev, "texture");
        if (o->texture_to) same_device(cb, o->texture_to->dev, "texture");
        if (o->source) same_device(cb, o->source->dev, "buffer");
        if (o->destination) same_device(cb, o->destination->dev, "buffer");
        for (int st = 0; st < STAGES; st++)
            for (int sl = 0; sl < SLOTS; sl++)
                if (o->s.buffers[st][sl]) same_device(cb, o->s.buffers[st][sl]->dev, "buffer");
    }
    cb->status = 2;
    pthread_mutex_lock(&run_mu);
    if (run_ms < 0) run_ms = getenv("MOCK_NMB_RUN_MS") ? atol(getenv("MOCK_NMB_RUN_MS")) : 0;
    cb->ticket = run_tickets++;
    pthread_mutex_unlock(&run_mu);
    pthread_t thread;
    if (pthread_create(&thread, NULL, execute, cb)) return error_("no thread");
    pthread_detach(thread);
    return true;
}
int nmb_command_buffer_wait(NmbCommandBuffer *cb, uint64_t timeout_ms) {
    (void)timeout_ms;
    pthread_mutex_lock(&cb->mu);
    while (cb->status != 4) pthread_cond_wait(&cb->cv, &cb->mu);
    pthread_mutex_unlock(&cb->mu);
    return 0;
}
uint64_t nmb_command_buffer_status(const NmbCommandBuffer *cb) { return cb->status; }
size_t nmb_command_buffer_error(const NmbCommandBuffer *cb, char *out, size_t size) {
    (void)cb;
    if (out && size) out[0] = 0;
    return 0;
}
double nmb_command_buffer_gpu_time(const NmbCommandBuffer *cb, bool end) { return end ? cb->end : cb->start; }

/* ---- encoders ---- */

static NmbEncoder *encoder(NmbCommandBuffer *cb) {
    NmbEncoder *e = calloc(1, sizeof *e);
    e->cb = cb;
    return e;
}
NmbEncoder *nmb_render_encoder_new(NmbCommandBuffer *cb, const struct NmbRenderPassDescriptor *d) {
    if (!d->colors[0].texture) return error_("the mock needs colour attachment 0");
    NmbEncoder *e = encoder(cb);
    e->target = d->colors[0].texture;
    if (d->colors[0].load == 2) {
        struct op *o = add(cb, OP_CLEAR);
        o->target = e->target;
        memcpy(o->clear, d->colors[0].clear, sizeof o->clear);
    }
    return e;
}
NmbEncoder *nmb_compute_encoder_new(NmbCommandBuffer *cb) { return encoder(cb); }
NmbEncoder *nmb_blit_encoder_new(NmbCommandBuffer *cb) { return encoder(cb); }
bool nmb_encoder_end(NmbEncoder *e) {
    free(e);
    return true;
}
void nmb_encoder_discard(NmbEncoder *e) { free(e); }
bool nmb_encoder_set_buffer(NmbEncoder *e, uint32_t stage, NmbBuffer *b, uint64_t offset, uint32_t index) {
    if (stage >= STAGES || index >= SLOTS) return true;   // slots the probe does not use: kept by no draw the mock runs
    e->s.buffers[stage][index] = b;
    e->s.offsets[stage][index] = offset;
    return true;
}
bool nmb_encoder_set_bytes(NmbEncoder *e, uint32_t stage, const void *bytes, size_t length, uint32_t index) {
    if (stage >= STAGES || index >= SLOTS) return true;
    memcpy(e->s.bytes[stage][index], bytes, length < 64 ? length : 64);   // the probe's fit; a longer one is for a pipeline the mock skips
    return true;
}
bool nmb_encoder_set_texture(NmbEncoder *e, uint32_t stage, NmbTexture *t, uint32_t index) {
    if (t) ycbcr_refresh(t);   // gp47: as the bridge, at the bind
    (void)e, (void)stage, (void)t, (void)index;
    return true;   // no draw the mock runs samples a texture
}
bool nmb_render_set_pipeline(NmbEncoder *e, NmbRenderPipeline *p) {
    e->render = p;
    return true;
}
bool nmb_render_set_viewport(NmbEncoder *e, const double viewport[6]) {
    memcpy(e->viewport, viewport, sizeof e->viewport);
    return true;
}
bool nmb_render_draw(NmbEncoder *e, uint64_t primitive, uint32_t start, uint32_t count, uint32_t instances, uint32_t base_instance) {
    (void)base_instance;
    if (!e->render) return error_("draw: no pipeline");
    if (!e->render->probe) return true;   // QuartzCore's: counted by the frontend, run by no one here
    if (primitive != 3 || start || instances != 1 || count > 6) return error_("the mock draws one or two triangles");
    struct op *o = add(e->cb, OP_DRAW);
    o->target = e->target;
    memcpy(o->viewport, e->viewport, sizeof o->viewport);
    o->count = count;
    o->mask = e->render->mask;
    if (e->scissored) memcpy(o->scissor, e->scissor, sizeof o->scissor);
    else o->scissor[2] = e->target->d.width, o->scissor[3] = e->target->d.height;
    o->s = e->s;
    return true;
}
bool nmb_compute_set_pipeline(NmbEncoder *e, NmbComputePipeline *p) {
    e->compute = p;
    return true;
}
bool nmb_compute_dispatch(NmbEncoder *e, const uint64_t size[3], const uint64_t per_group[3], bool threads) {
    if (!e->compute || !e->s.buffers[0][0]) return error_("dispatch: no pipeline or buffer 0");
    struct op *o = add(e->cb, OP_DISPATCH);
    o->s = e->s;
    o->threads = threads ? size[0] * size[1] * size[2] : size[0] * size[1] * size[2] * per_group[0] * per_group[1] * per_group[2];
    return true;
}
bool nmb_blit_copy_buffer(NmbEncoder *e, NmbBuffer *source, uint64_t source_offset, NmbBuffer *destination, uint64_t destination_offset,
                          uint64_t size) {
    if (source_offset + size > source->length || destination_offset + size > destination->length) return error_("copy out of range");
    struct op *o = add(e->cb, OP_COPY);
    o->source = source, o->destination = destination;
    o->source_offset = source_offset, o->destination_offset = destination_offset, o->size = size;
    return true;
}
bool nmb_blit_fill_buffer(NmbEncoder *e, NmbBuffer *b, uint64_t start, uint64_t end, uint8_t value) {
    if (start > end || end > b->length) return error_("fill out of range");
    struct op *o = add(e->cb, OP_FILL);
    o->destination = b, o->destination_offset = start, o->size = end - start, o->value = value;
    return true;
}

/* ---- the rest of WS1's encoder commands: state kept by nobody, indexed draws of pipelines the mock skips, texture copies run ---- */

bool nmb_encoder_set_sampler(NmbEncoder *e, uint32_t stage, NmbSampler *s, uint32_t index) { (void)e, (void)stage, (void)s, (void)index; return true; }
bool nmb_render_set_depth_stencil(NmbEncoder *e, NmbDepthStencil *s) { (void)e, (void)s; return true; }
bool nmb_render_set_scissor(NmbEncoder *e, const uint64_t rect[4]) {
    if (!rect[2] || !rect[3]) return error_("an empty scissor");
    e->scissored = true;   /* the probe's draws keep to it (WS1 part 9's write ranges) */
    memcpy(e->scissor, rect, sizeof e->scissor);
    return true;
}
bool nmb_render_set_raster(NmbEncoder *e, uint64_t cull_mode, uint64_t winding, uint64_t fill_mode) { (void)e, (void)cull_mode, (void)winding, (void)fill_mode; return true; }
bool nmb_render_set_stencil_reference(NmbEncoder *e, uint32_t front, uint32_t back) { (void)e, (void)front, (void)back; return true; }
bool nmb_render_set_blend_color(NmbEncoder *e, const float color[4]) { (void)e, (void)color; return true; }
bool nmb_render_set_depth_bias(NmbEncoder *e, float bias, float slope_scale, float clamp) { (void)e, (void)bias, (void)slope_scale, (void)clamp; return true; }
bool nmb_render_set_depth_clip_mode(NmbEncoder *e, uint64_t mode) { (void)e, (void)mode; return true; }
bool nmb_encoder_set_buffer_offset(NmbEncoder *e, uint32_t stage, uint64_t offset, uint32_t index) {
    if (stage < STAGES && index < SLOTS) e->s.offsets[stage][index] = offset;
    return true;
}
static bool fence(NmbEncoder *e, NmbFence *f, uint64_t stages, bool update) {
    if (!f) return error_("no fence");
    same_device(e->cb, f->dev, "fence");
    atomic_fetch_add(update ? &f->updates : &f->waits, 1);
    atomic_fetch_or(&f->stages, stages);
    return true;
}
bool nmb_encoder_update_fence(NmbEncoder *e, NmbFence *f, uint64_t stages) { return fence(e, f, stages, true); }
bool nmb_encoder_wait_fence(NmbEncoder *e, NmbFence *f, uint64_t stages) { return fence(e, f, stages, false); }
bool nmb_encoder_memory_barrier(NmbEncoder *e, uint64_t after_stages, uint64_t before_stages) { (void)e, (void)after_stages, (void)before_stages; return true; }
bool nmb_encoder_use_resource(NmbEncoder *e, const NmbBuffer *b, const NmbTexture *t, uint64_t usage, uint64_t stages) {
    (void)e, (void)b, (void)usage, (void)stages;
    if (t) ycbcr_refresh((NmbTexture *)t);
    return true;
}
bool nmb_blit_generate_mipmaps(NmbEncoder *e, NmbTexture *t) { (void)e, (void)t; return true; }   // only level 0 is kept
bool nmb_render_draw_indexed(NmbEncoder *e, uint64_t primitive, uint32_t count, uint64_t index_type, NmbBuffer *indices, uint64_t offset,
                             uint32_t instances, int32_t base_vertex, uint32_t base_instance) {
    (void)primitive, (void)base_vertex, (void)base_instance, (void)instances;
    if (!e->render) return error_("indexed draw: no pipeline");
    const uint64_t index_bytes = index_type == 1 ? 4 : 2;   // MTLIndexType: 0 UInt16, 1 UInt32
    if (!indices || offset + count * index_bytes > indices->length) return error_("indexed draw: the indices are out of the buffer");
    if (e->render->probe) return error_("the mock draws the probe's triangles without indices");
    return true;
}
static bool texture_copy(NmbEncoder *e, NmbTexture *from, const uint64_t from_origin[3], NmbTexture *to, const uint64_t to_origin[3],
                         const uint64_t size[3], NmbBuffer *buffer, uint64_t offset, uint64_t pitch, bool to_buffer) {
    const NmbTexture *t = from ? from : to;
    if (from) ycbcr_refresh(from);   // gp47: as the bridge, at a use
    const uint64_t texel = texel_of(t);
    if (from && to && texel_of(to) != texel) return error_("copy between textures of different texel sizes");
    if (from && (from_origin[0] + size[0] > from->d.width || from_origin[1] + size[1] > from->d.height)) return error_("copy: out of the source");
    if (to && (to_origin[0] + size[0] > to->d.width || to_origin[1] + size[1] > to->d.height)) return error_("copy: out of the destination");
    if (buffer && (pitch < size[0] * texel || offset + pitch * (size[1] ? size[1] - 1 : 0) + size[0] * texel > buffer->length))
        return error_("copy: out of the buffer");
    struct op *o = add(e->cb, OP_TEXTURE_COPY);
    o->texture_from = from, o->texture_to = to;
    if (from) memcpy(o->from_origin, from_origin, sizeof o->from_origin);
    if (to) memcpy(o->to_origin, to_origin, sizeof o->to_origin);
    memcpy(o->extent, size, sizeof o->extent);
    o->source = to_buffer ? NULL : buffer, o->destination = to_buffer ? buffer : NULL;
    o->source_offset = o->destination_offset = offset;
    o->pitch = pitch;
    return true;
}
bool nmb_blit_copy_texture(NmbEncoder *e, NmbTexture *source, uint64_t source_slice, uint64_t source_level, const uint64_t source_origin[3],
                           const uint64_t size[3], NmbTexture *destination, uint64_t destination_slice, uint64_t destination_level,
                           const uint64_t destination_origin[3]) {
    (void)source_slice, (void)destination_slice;
    if (source_level || destination_level) return true;   // only level 0 is kept
    return texture_copy(e, source, source_origin, destination, destination_origin, size, NULL, 0, 0, false);
}
bool nmb_blit_buffer_to_texture_options(NmbEncoder *e, NmbBuffer *source, uint64_t offset, uint64_t bytes_per_row, uint64_t bytes_per_image,
                                        const uint64_t size[3], NmbTexture *destination, uint64_t slice, uint64_t level,
                                        const uint64_t origin[3], uint64_t options) {
    (void)bytes_per_image, (void)slice, (void)options;
    if (level) return true;
    return texture_copy(e, NULL, NULL, destination, origin, size, source, offset, bytes_per_row, false);
}
bool nmb_blit_buffer_to_texture(NmbEncoder *e, NmbBuffer *source, uint64_t offset, uint64_t bytes_per_row, uint64_t bytes_per_image,
                                const uint64_t size[3], NmbTexture *destination, uint64_t slice, uint64_t level, const uint64_t origin[3]) {
    return nmb_blit_buffer_to_texture_options(e, source, offset, bytes_per_row, bytes_per_image, size, destination, slice, level, origin, 0);
}
bool nmb_blit_texture_to_buffer_options(NmbEncoder *e, NmbTexture *source, uint64_t slice, uint64_t level, const uint64_t origin[3],
                                        const uint64_t size[3], NmbBuffer *destination, uint64_t offset, uint64_t bytes_per_row,
                                        uint64_t bytes_per_image, uint64_t options) {
    (void)bytes_per_image, (void)slice, (void)options;
    if (level) return error_("the mock keeps level 0 only");
    return texture_copy(e, source, origin, NULL, NULL, size, destination, offset, bytes_per_row, true);
}
bool nmb_blit_texture_to_buffer(NmbEncoder *e, NmbTexture *source, uint64_t slice, uint64_t level, const uint64_t origin[3],
                                const uint64_t size[3], NmbBuffer *destination, uint64_t offset, uint64_t bytes_per_row,
                                uint64_t bytes_per_image) {
    return nmb_blit_texture_to_buffer_options(e, source, slice, level, origin, size, destination, offset, bytes_per_row, bytes_per_image, 0);
}
