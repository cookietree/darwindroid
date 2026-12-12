/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* avf-gpu-probe: GPU phase 1a's guest tool (avf/docs/reports/gpu-app-renderer.md, "Phase 1"). It drives the tablet's GPU through the
 * remote bridge (nmb-remote.c) in plain C, without any Metal frontend, and checks and times the path end to end:
 *
 *   c  clear a 1280x800 BGRA8Unorm texture and draw a triangle with our own shaders (shaders/dd-probe.ll, AIR bitcode), read it
 *      back with nmb_texture_get_bytes and compare every pixel with the same triangle rasterized here; the app's hash of the
 *      texture must equal ours of the readback
 *   k  a compute kernel fills a 64K-word shared buffer and a blit copies it; both come back through the buffers' write-back
 *   f  pipelines with linked functions (gp45, as Weather's VFX scene makes them): a render pipeline whose stages name functions and
 *      private functions, and a compute pipeline from a descriptor with both lists, go to the app with them (the mock libnmb logs
 *      the lists by name, which run-host-test.sh checks) and draw and fill as test c's and k's do; 4097 linked functions are refused
 *      here, and so is a tessellating descriptor. Not in the default set: its lists name entry points, not visible functions, which
 *      the tablet's runtime may refuse to link; run-host-test.sh runs it against the mock (-t f)
 *   n  a no-copy buffer over our own memory (nmb_buffer_new_no_copy_releasing, as Metal's newBufferWithBytesNoCopy:deallocator:): a
 *      blit reads it, another writes it back into our memory, and its deallocator runs once, after the command buffer that still
 *      names it finishes, though we release it before that
 *   o  a no-copy buffer whose second half we made read-only (as QuartzCore does to an image's bytes): the GPU writes all of it, the
 *      write-back lands in the first half only and is said to be skipped for the rest (no fault: gp14's WindowServer died of one),
 *      and the next commit sends the read-only half's own bytes back; then a command buffer marked as a presentation
 *      (nmb_command_buffer_native_presentation) is done, its write-back in, when nmb_command_buffer_wait_scheduled returns; last a
 *      texture over the read-only half that a blit only reads: the app should send none of the buffer back (a note says how much it
 *      did: on the tablet that tells whether the runtime rewrites a buffer the GPU only reads, which is how gp14's write-back into
 *      CoreAnimation's read-only pages came about)
 *   e  two shared buffers named as IOSurface imports (nmb_buffer_set_surface_seed_source, which asks the configuration's
 *      describe_surface), one of them kept in the app (UG_OBJECT_KEEP, WindowServer's wbonly option): a blit writes both, only the
 *      other comes back; the kept one's GPU bytes are in the app (read there, and copied by the GPU into a third buffer, which comes
 *      back), a page we write into it still reaches the app, and the accounting by name and the app's split agree (WS1 part 7)
 *   l  a texture over a shared buffer's bytes (nmb_texture_new_linear, Metal's newLinearTextureWithDescriptor:..., which QuartzCore's
 *      renderer makes): reading it shows what we wrote into the buffer, a blit from it takes what we wrote after that, a blit into it
 *      lands in the buffer (the write-back), nmb_texture_replace does before it returns, and the texture still works after the
 *      buffer's release
 *   x  Apple's extended-range formats, which nmb-remote has the app hold as RGBA16Float (WS1 part 8): a pipeline and a 64x32 target in
 *      BGR10_XR, cleared and drawn into with values outside 0-1, read back in Metal's layout; through an RGBA16Float view the app's
 *      alpha is 1 (BGR10_XR has none); the hash is of Metal's bytes; a DontCare pass clears; replace and get bytes give back the same
 *      bytes in BGRA10_XR, BGRA10_XR_sRGB, BGR10_XR and BGR10_XR_sRGB; a copy from a buffer into it is refused at the call
 *   w  what the app's write-back compares (WS1 part 9): two 64x64 textures over shared buffers A and B; a blit into rows 16-32 of A
 *      (B only read) compares the page those rows are in, a render pass that loads A with a scissor on rows 40-48 the pages of those
 *      rows; asked to compare the buffers written, all of A, every buffer held (as before part 9), both; compared whole every command
 *      buffer, nothing changed outside the ranges (missed 0); a pass that clears A, all of A; every pixel lands
 *   r  round trips: 64-byte pings and empty command buffers (commit to completion)
 *   u  upload a 4 MiB texture (nmb_texture_replace) and confirm it by the app's hash
 *   b  read the 1280x800 texture back again, timed
 *   p  present the texture in the app's overlay, then animate the triangle for -f frames
 *
 *   avf-gpu-probe [-p PORT] [-t TESTS] [-n ROUNDS] [-f FRAMES] [-W WINDOW_KiB] [-T ACCEPT_S] [-s] [-v] [-l]
 *
 * -s makes every creation wait for the app's answer (failures then show at the creating call), -v logs every record, -l runs
 * again after each run (the app reconnects). The last line is "avf-gpu-probe: PASS" or "avf-gpu-probe: FAIL (...)". */
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>
#include "nmb-remote.h"
#include "dd-probe-air.h"   /* build-guest.sh: dd_probe_air[], dd_probe_air_len */

enum { WIDTH = 1280, HEIGHT = 800, WORDS = 65536 };
enum { BGRA8Unorm = 80, TextureType2D = 2, UsageShaderRead = 1, UsageRenderTarget = 4, LoadClear = 2, StoreStore = 1,
       PrimitiveTriangle = 3, StageCompute = 0, StageVertex = 1, StageFragment = 2 };

static const double CLEAR[4] = {0.2, 0.4, 0.6, 1.0};          /* exact in 8 bits: 51, 102, 153, 255 */
static const float COLOR[4] = {1.0f, 0.8f, 0.0f, 1.0f};       /* 255, 204, 0, 255 */
static const uint8_t CLEAR_BGRA[4] = {153, 102, 51, 255};
static const uint8_t COLOR_BGRA[4] = {0, 204, 255, 255};
/* The triangle in pixels, off the pixel grid so that no edge runs through many pixel centres. */
static const double TRI[3][2] = {{200.25, 120.75}, {1100.5, 260.125}, {520.75, 700.375}};

static int failures;
static char first_failure[200];

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    printf("avf-gpu-probe: ");
    vprintf(format, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}
static void fail(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void fail(const char *format, ...) {
    char text[sizeof first_failure];
    va_list ap;
    va_start(ap, format);
    vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    if (!failures++) snprintf(first_failure, sizeof first_failure, "%s", text);
    say("FAILED: %s", text);
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
static int compare_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static void percentiles(uint64_t *v, size_t n, uint64_t *median, uint64_t *p99) {
    qsort(v, n, sizeof *v, compare_u64);
    *median = v[n / 2];
    *p99 = v[n * 99 / 100 < n ? n * 99 / 100 : n - 1];
}
static double mib_per_s(uint64_t bytes, uint64_t us) { return us ? (double)bytes / (1 << 20) / ((double)us / 1e6) : 0; }

/* ---- the scene ---- */

struct gpu {
    NmbDevice *device;
    NmbQueue *queue;
    NmbFunction *vertex, *fragment, *fill;
    NmbRenderPipeline *render;
    NmbComputePipeline *compute;
    NmbTexture *target;
};

static NmbTexture *texture_2d(NmbDevice *device, uint64_t width, uint64_t height, uint64_t usage) {
    struct NmbTextureDescriptor d = {.type = TextureType2D, .format = BGRA8Unorm, .width = width, .height = height, .depth = 1,
                                     .levels = 1, .samples = 1, .array_length = 1, .usage = usage, .options = 0,
                                     .allow_gpu_optimized_contents = 1};
    return nmb_texture_new(device, &d);
}

/* Draws the triangle `tri` (pixels) over the clear colour into the target and waits; the command buffer's round trip in *us. */
static bool draw(struct gpu *g, const double tri[3][2], uint64_t *us, double *gpu_ms) {
    uint64_t t0 = now_us();
    NmbCommandBuffer *cb = nmb_command_buffer_new(g->queue);
    if (!cb) {
        fail("command buffer: %s", nmb_last_error());
        return false;
    }
    struct NmbRenderPassDescriptor pass = {.width = WIDTH, .height = HEIGHT};
    pass.colors[0] = (struct NmbPassAttachment){.texture = g->target, .load = LoadClear, .store = StoreStore};
    memcpy(pass.colors[0].clear, CLEAR, sizeof CLEAR);
    NmbEncoder *e = nmb_render_encoder_new(cb, &pass);
    float positions[3][2];
    for (int i = 0; i < 3; i++) {   /* Metal's normalized device coordinates: y up, the framebuffer's origin top left */
        positions[i][0] = (float)(tri[i][0] / (WIDTH / 2.0) - 1.0);
        positions[i][1] = (float)(1.0 - tri[i][1] / (HEIGHT / 2.0));
    }
    const double viewport[6] = {0, 0, WIDTH, HEIGHT, 0, 1};
    bool ok = e && nmb_render_set_pipeline(e, g->render) && nmb_render_set_viewport(e, viewport) &&
              nmb_encoder_set_bytes(e, StageVertex, positions, sizeof positions, 0) &&
              nmb_encoder_set_bytes(e, StageFragment, COLOR, sizeof COLOR, 0) &&
              nmb_render_draw(e, PrimitiveTriangle, 0, 3, 1, 0);
    if (e) ok = nmb_encoder_end(e) && ok;
    ok = ok && nmb_command_buffer_commit(cb) && nmb_command_buffer_wait(cb, 30000) == 0;
    uint64_t status = nmb_command_buffer_status(cb);
    if (!ok || status != 4) {
        char error[256] = "";
        nmb_command_buffer_error(cb, error, sizeof error);
        fail("render: status %" PRIu64 ", %s", status, error[0] ? error : nmb_last_error());
        ok = false;
    }
    if (us) *us = now_us() - t0;
    if (gpu_ms) *gpu_ms = (nmb_command_buffer_gpu_time(cb, true) - nmb_command_buffer_gpu_time(cb, false)) * 1e3;
    nmb_command_buffer_release(cb);
    return ok;
}

/* Twice the signed area of (a, b, p). */
static double edge(const double a[2], const double b[2], double px, double py) {
    return (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
}

/* Compares a readback with the scene; pixels whose centre lies within a hair of an edge may go either way and are skipped. */
static uint64_t check_image(const uint8_t *pixels, uint64_t *off_by_one, uint64_t *skipped, int *box) {
    double area = edge(TRI[0], TRI[1], TRI[2][0], TRI[2][1]);
    uint64_t wrong = 0;
    *off_by_one = *skipped = 0;
    box[0] = box[1] = INT32_MAX;
    box[2] = box[3] = -1;
    for (int y = 0; y < HEIGHT; y++) {
        for (int x = 0; x < WIDTH; x++) {
            double px = x + 0.5, py = y + 0.5;
            double e0 = edge(TRI[1], TRI[2], px, py) / area, e1 = edge(TRI[2], TRI[0], px, py) / area,
                   e2 = edge(TRI[0], TRI[1], px, py) / area;
            const double hair = 1e-4;
            if (fabs(e0) < hair || fabs(e1) < hair || fabs(e2) < hair) {
                (*skipped)++;
                continue;
            }
            const uint8_t *want = e0 > 0 && e1 > 0 && e2 > 0 ? COLOR_BGRA : CLEAR_BGRA;
            const uint8_t *got = pixels + ((size_t)y * WIDTH + x) * 4;
            int most = 0;
            for (int c = 0; c < 4; c++) {
                int d = abs((int)got[c] - (int)want[c]);
                if (d > most) most = d;
            }
            if (most == 1) (*off_by_one)++;
            if (most > 1) {
                if (!wrong) say("first wrong pixel (%d, %d): B%u G%u R%u A%u, expected B%u G%u R%u A%u", x, y, got[0], got[1], got[2],
                                got[3], want[0], want[1], want[2], want[3]);
                wrong++;
                if (x < box[0]) box[0] = x;
                if (y < box[1]) box[1] = y;
                if (x > box[2]) box[2] = x;
                if (y > box[3]) box[3] = y;
            }
        }
    }
    return wrong;
}

static bool readback(struct gpu *g, uint8_t *pixels, uint64_t *us) {
    const uint64_t region[6] = {0, 0, 0, WIDTH, HEIGHT, 1};
    uint64_t t0 = now_us();
    bool ok = nmb_texture_get_bytes(g->target, pixels, WIDTH * 4, (uint64_t)WIDTH * HEIGHT * 4, (uint64_t)WIDTH * HEIGHT * 4,
                                    region, 0, 0);
    *us = now_us() - t0;
    if (!ok) fail("get_bytes: %s", nmb_last_error());
    return ok;
}

static void test_render(struct gpu *g, uint8_t *pixels) {
    uint64_t us = 0, read_us = 0;
    double gpu_ms = 0;
    if (!draw(g, TRI, &us, &gpu_ms)) return;
    say("render %dx%d (clear + triangle): status 4, gpu %.3f ms, commit to completion %.2f ms", WIDTH, HEIGHT, gpu_ms, us / 1e3);
    if (!readback(g, pixels, &read_us)) return;
    uint64_t off_by_one, skipped;
    int box[4];
    uint64_t wrong = check_image(pixels, &off_by_one, &skipped, box);
    const uint64_t bytes = (uint64_t)WIDTH * HEIGHT * 4;
    say("readback %" PRIu64 " bytes in %.2f ms (%.1f MiB/s): %d pixels, %" PRIu64 " wrong, %" PRIu64 " off by one, %" PRIu64
        " on an edge skipped", bytes, read_us / 1e3, mib_per_s(bytes, read_us), WIDTH * HEIGHT, wrong, off_by_one, skipped);
    if (wrong) fail("%" PRIu64 " wrong pixels in (%d, %d)-(%d, %d)", wrong, box[0], box[1], box[2], box[3]);
    const uint64_t region[6] = {0, 0, 0, WIDTH, HEIGHT, 1};
    uint64_t app = 0, here = ug_fnv1a64(UG_FNV_BASIS, pixels, bytes);
    if (!nmb_remote_texture_hash(g->target, region, 0, 0, WIDTH * 4, bytes, bytes, &app)) fail("hash: %s", nmb_last_error());
    else if (app != here) fail("the app's hash %016" PRIx64 " is not the readback's %016" PRIx64, app, here);
    else say("hash of the texture in the app = hash of the readback: %016" PRIx64, here);
}

static void test_compute(struct gpu *g);
static void test_linked(struct gpu *g, uint8_t *pixels) {
    struct nmb_remote_counts before, after;
    nmb_remote_counts(&before);
    NmbFunction *const vertex_private[] = {g->fill}, *const fragment[] = {g->vertex, g->fill}, *const fragment_private[] = {g->fragment};
    struct NmbRenderPipelineDescriptor d = {.vertex = g->vertex, .fragment = g->fragment, .samples = 1, .rasterization = 1,
                                            .vertex_private_linked = vertex_private, .vertex_private_linked_count = 1,
                                            .fragment_linked = fragment, .fragment_linked_count = 2,
                                            .fragment_private_linked = fragment_private, .fragment_private_linked_count = 1};
    for (int i = 0; i < 8; i++) d.colors[i] = (struct NmbColorAttachment){.write_mask = 0xf, .source_rgb = 1, .source_alpha = 1};
    d.colors[0].format = BGRA8Unorm;
    NmbRenderPipeline *render = nmb_render_pipeline_new(g->device, &d);
    if (!render) fail("linked render pipeline: %s", nmb_last_error());
    NmbFunction *const linked[] = {g->vertex}, *const private_linked[] = {g->fragment, g->vertex};
    struct NmbComputePipelineDescriptor cd = {.function = g->fill, .max_call_stack_depth = 1, .linked = linked, .linked_count = 1,
                                              .private_linked = private_linked, .private_linked_count = 2};
    NmbComputePipeline *compute = nmb_compute_pipeline_new_with_descriptor(g->device, &cd, NULL);
    if (!compute) fail("linked compute pipeline: %s", nmb_last_error());
    else say("linked compute pipeline: max threads %" PRIu64 ", execution width %" PRIu64, nmb_compute_pipeline_max_threads(compute),
             nmb_compute_pipeline_execution_width(compute));
    if (render && compute) {   /* tests c and k with these pipelines */
        NmbRenderPipeline *plain_render = g->render;
        NmbComputePipeline *plain_compute = g->compute;
        g->render = render, g->compute = compute;
        test_render(g, pixels);
        test_compute(g);
        g->render = plain_render, g->compute = plain_compute;
    }
    nmb_render_pipeline_release(render);
    nmb_compute_pipeline_release(compute);
    /* refused here, nothing sent: too many linked functions, and tessellation */
    enum { TOO_MANY = UG_MAX_LINKED + 1 };
    NmbFunction **many = malloc(TOO_MANY * sizeof *many);
    if (many) {
        for (int i = 0; i < TOO_MANY; i++) many[i] = g->fill;
        struct NmbRenderPipelineDescriptor big = d;
        big.vertex_private_linked_count = big.fragment_private_linked_count = 0;
        big.fragment_linked = many, big.fragment_linked_count = TOO_MANY;
        NmbRenderPipeline *refused = nmb_render_pipeline_new(g->device, &big);
        if (refused) {
            fail("a render pipeline with %d linked functions was made", TOO_MANY);
            nmb_render_pipeline_release(refused);
        } else {
            say("%d linked functions refused: %s", TOO_MANY, nmb_last_error());
        }
        free(many);
    }
    struct NmbRenderPipelineDescriptor tess = d;
    tess.tessellation.tessellates = 1;
    NmbRenderPipeline *refused = nmb_render_pipeline_new(g->device, &tess);
    if (refused) {
        fail("a tessellating render pipeline was made");
        nmb_render_pipeline_release(refused);
    } else {
        say("tessellation refused: %s", nmb_last_error());
    }
    nmb_remote_counts(&after);
    if (after.linked_pipelines - before.linked_pipelines != (uint64_t)(render != NULL) + (compute != NULL))
        fail("linked pipelines counted %" PRIu64 ", made %d", after.linked_pipelines - before.linked_pipelines, (render != NULL) + (compute != NULL));
}

static void test_compute(struct gpu *g) {
    const uint32_t seed = 0x1234567u;
    NmbBuffer *out = nmb_buffer_new(g->device, WORDS * 4, 0, NULL), *copy = nmb_buffer_new(g->device, WORDS * 4, 0, NULL);
    NmbCommandBuffer *cb = out && copy ? nmb_command_buffer_new(g->queue) : NULL;
    if (!cb) {
        fail("compute setup: %s", nmb_last_error());
        nmb_buffer_release(out);
        nmb_buffer_release(copy);
        return;
    }
    memset(nmb_buffer_contents(copy), 0xee, WORDS * 4);   /* overwritten by the blit: the commit uploads it, the GPU replaces it */
    uint64_t t0 = now_us();
    NmbEncoder *e = nmb_compute_encoder_new(cb);
    const uint64_t size[3] = {WORDS, 1, 1}, group[3] = {64, 1, 1};
    bool ok = e && nmb_compute_set_pipeline(e, g->compute) && nmb_encoder_set_buffer(e, StageCompute, out, 0, 0) &&
              nmb_encoder_set_bytes(e, StageCompute, &seed, sizeof seed, 1) && nmb_compute_dispatch(e, size, group, true);
    if (e) ok = nmb_encoder_end(e) && ok;
    NmbEncoder *blit = ok ? nmb_blit_encoder_new(cb) : NULL;
    ok = ok && blit && nmb_blit_copy_buffer(blit, out, 0, copy, 0, WORDS * 4);
    if (blit) ok = nmb_encoder_end(blit) && ok;
    ok = ok && nmb_command_buffer_commit(cb) && nmb_command_buffer_wait(cb, 30000) == 0;
    uint64_t us = now_us() - t0, status = nmb_command_buffer_status(cb);
    if (!ok || status != 4) {
        char error[256] = "";
        nmb_command_buffer_error(cb, error, sizeof error);
        fail("compute: status %" PRIu64 ", %s", status, error[0] ? error : nmb_last_error());
    } else {
        const uint32_t *a = nmb_buffer_contents(out), *b = nmb_buffer_contents(copy);
        uint32_t wrong = 0, wrong_copy = 0;
        for (uint32_t i = 0; i < WORDS; i++) {
            uint32_t want = i * 2654435761u + seed;
            if (a[i] != want && !wrong++) say("first wrong word %u: %#x, expected %#x", i, a[i], want);
            if (b[i] != want) wrong_copy++;
        }
        say("compute %u words + blit copy: status 4, %.2f ms, %u wrong, %u wrong in the copy", WORDS, us / 1e3, wrong, wrong_copy);
        if (wrong || wrong_copy) fail("compute: %u wrong, %u wrong in the copy", wrong, wrong_copy);
    }
    nmb_command_buffer_release(cb);
    nmb_buffer_release(out);
    nmb_buffer_release(copy);
}

/* The no-copy buffer's deallocator: how often it ran, with what, and whether the command buffer that names it had finished by then. */
static struct {
    _Atomic int calls;
    void *pointer;
    uint64_t length;
    NmbCommandBuffer *cb;
    _Atomic int early;   /* calls while the command buffer had not completed (status below 4) */
} dealloc;
static void no_copy_release(void *context, void *pointer, uint64_t length) {
    (void)context;
    dealloc.pointer = pointer;
    dealloc.length = length;
    if (!dealloc.cb || nmb_command_buffer_status(dealloc.cb) < 4) dealloc.early++;
    dealloc.calls++;
}

static void test_no_copy(struct gpu *g) {
    enum { BYTES = WORDS * 4 };
    uint32_t *mine = NULL;
    if (posix_memalign((void **)&mine, 16384, BYTES)) {
        fail("no-copy: no memory");
        return;
    }
    for (uint32_t i = 0; i < WORDS; i++) mine[i] = i ^ 0x5a5a0000u;
    memset(&dealloc, 0, sizeof dealloc);
    NmbBuffer *wrapped = nmb_buffer_new_no_copy_releasing(g->device, mine, BYTES, 0, no_copy_release, NULL);
    NmbBuffer *copy = nmb_buffer_new(g->device, BYTES, 0, NULL), *back = nmb_buffer_new(g->device, BYTES, 0, NULL);
    NmbCommandBuffer *cb = wrapped && copy && back ? nmb_command_buffer_new(g->queue) : NULL;
    if (!cb) {
        fail("no-copy setup: %s", nmb_last_error());
        nmb_buffer_release(wrapped);
        nmb_buffer_release(copy);
        nmb_buffer_release(back);
        if (!wrapped) free(mine);
        return;
    }
    dealloc.cb = cb;
    if (nmb_buffer_contents(wrapped) != mine) fail("no-copy: contents %p is not our memory %p", nmb_buffer_contents(wrapped), (void *)mine);
    uint32_t *b = nmb_buffer_contents(back);
    for (uint32_t i = 0; i < WORDS; i++) b[i] = ~i;
    /* One command buffer: wrapped -> copy (the commit uploads our bytes), then back -> wrapped (the write-back lands in our memory). */
    NmbEncoder *blit = nmb_blit_encoder_new(cb);
    bool ok = blit && nmb_blit_copy_buffer(blit, wrapped, 0, copy, 0, BYTES) && nmb_blit_copy_buffer(blit, back, 0, wrapped, 0, BYTES);
    if (blit) ok = nmb_encoder_end(blit) && ok;
    ok = ok && nmb_command_buffer_commit(cb);
    nmb_buffer_release(wrapped);   /* the command buffer still names it: the deallocator must wait for it */
    const int before = dealloc.calls;
    ok = ok && nmb_command_buffer_wait(cb, 30000) == 0;
    const uint64_t status = nmb_command_buffer_status(cb);
    if (!ok || status != 4) {
        char error[256] = "";
        nmb_command_buffer_error(cb, error, sizeof error);
        fail("no-copy: status %" PRIu64 ", %s", status, error[0] ? error : nmb_last_error());
    } else {
        /* The deallocator runs on the bridge's callback thread once the command buffer is done: give it a moment. */
        for (int i = 0; i < 200 && !dealloc.calls; i++) usleep(5000);
        const uint32_t *c = nmb_buffer_contents(copy);
        uint32_t wrong = 0, wrong_back = 0;
        for (uint32_t i = 0; i < WORDS; i++) {
            wrong += c[i] != (i ^ 0x5a5a0000u);
            wrong_back += mine[i] != ~i;
        }
        say("no-copy buffer: %u wrong in the copy of our memory, %u wrong written back into it; deallocator ran %d time(s) (%d before "
            "the command buffer completed, %d at release)", wrong, wrong_back, (int)dealloc.calls, (int)dealloc.early, before);
        if (wrong || wrong_back) fail("no-copy: %u wrong in the copy, %u wrong written back", wrong, wrong_back);
        if (dealloc.calls != 1 || dealloc.early || before)
            fail("no-copy: the deallocator ran %d time(s), %d early", (int)dealloc.calls, (int)dealloc.early);
        else if (dealloc.pointer != mine || dealloc.length != BYTES) fail("no-copy: the deallocator got %p, %" PRIu64, dealloc.pointer, dealloc.length);
    }
    dealloc.cb = NULL;
    nmb_command_buffer_release(cb);
    nmb_buffer_release(copy);
    nmb_buffer_release(back);
    if (dealloc.calls) free(mine);   /* ours again; without the call the bridge may still use it, so it leaks */
}

static bool linear_blit(struct gpu *g, NmbTexture *from, NmbTexture *to, uint32_t w, uint32_t h);
/* Test o (see the top): our pages, a no-copy buffer over them, the second half read-only while the GPU writes the whole buffer. */
static uint8_t read_only_byte(size_t i) { return (uint8_t)(i * 7 + 1); }
static uint8_t gpu_byte(size_t i) { return (uint8_t)((i * 13) ^ 0xa5); }
static bool run_blit(struct gpu *g, NmbBuffer *from, NmbBuffer *to, uint64_t bytes, bool presentation, bool *done_at_scheduled) {
    NmbCommandBuffer *cb = nmb_command_buffer_new(g->queue);
    NmbEncoder *blit = cb ? nmb_blit_encoder_new(cb) : NULL;
    bool ok = blit && nmb_blit_copy_buffer(blit, from, 0, to, 0, bytes);
    if (blit) ok = nmb_encoder_end(blit) && ok;
    if (ok && presentation) ok = nmb_command_buffer_native_presentation(cb);
    ok = ok && nmb_command_buffer_commit(cb);
    if (ok && done_at_scheduled) {
        ok = nmb_command_buffer_wait_scheduled(cb);
        *done_at_scheduled = nmb_command_buffer_status(cb) >= 4;
    }
    ok = ok && nmb_command_buffer_wait(cb, 30000) == 0 && nmb_command_buffer_status(cb) == 4;
    if (!ok) {
        char error[256] = "";
        if (cb) nmb_command_buffer_error(cb, error, sizeof error);
        fail("a blit failed: %s", error[0] ? error : nmb_last_error());
    }
    nmb_command_buffer_release(cb);
    return ok;
}
static void test_read_only(struct gpu *g) {
    const size_t page = (size_t)getpagesize(), bytes = 4 * page, half = bytes / 2;
    uint8_t *mine = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mine == MAP_FAILED) {
        fail("read-only: no memory");
        return;
    }
    for (size_t i = 0; i < bytes; i++) mine[i] = read_only_byte(i);
    NmbBuffer *wrapped = nmb_buffer_new_no_copy(g->device, mine, bytes, 0);
    NmbBuffer *from = nmb_buffer_new(g->device, bytes, 0, NULL), *copy = nmb_buffer_new(g->device, bytes, 0, NULL);
    if (!wrapped || !from || !copy) {
        fail("read-only setup: %s", nmb_last_error());
    } else {
        uint8_t *f = nmb_buffer_contents(from);
        for (size_t i = 0; i < bytes; i++) f[i] = gpu_byte(i);
        struct nmb_remote_health before, after;
        nmb_remote_health(&before);
        bool ok = !mprotect(mine + half, half, PROT_READ);
        if (!ok) fail("read-only: mprotect: %s", strerror(errno));
        /* The GPU writes the whole buffer; the write-back may land in the first half only. */
        ok = ok && run_blit(g, from, wrapped, bytes, false, NULL);
        nmb_remote_health(&after);
        size_t wrong_first = 0, wrong_second = 0;
        for (size_t i = 0; ok && i < bytes; i++) {
            if (i < half) wrong_first += mine[i] != gpu_byte(i);
            else wrong_second += mine[i] != read_only_byte(i);
        }
        /* The next commit that names it sends the read-only half's own bytes: a copy of the buffer shows them. */
        ok = ok && run_blit(g, wrapped, copy, bytes, false, NULL);
        const uint8_t *c = nmb_buffer_contents(copy);
        size_t wrong_copy = 0;
        for (size_t i = 0; ok && i < bytes; i++) wrong_copy += c[i] != (i < half ? gpu_byte(i) : read_only_byte(i));
        /* A presentation: done, its write-back in, when "scheduled" returns (present_after_write_back). */
        bool done_at_scheduled = false;
        for (size_t i = 0; i < bytes; i++) f[i] = (uint8_t)~gpu_byte(i);
        ok = ok && run_blit(g, from, copy, bytes, true, &done_at_scheduled);
        size_t wrong_present = 0;
        for (size_t i = 0; ok && i < bytes; i++) wrong_present += c[i] != (uint8_t)~gpu_byte(i);
        struct nmb_remote_health last;
        nmb_remote_health(&last);
        /* A texture over the read-only half, only read (a blit from it into a plain texture): no write-back is due. */
        uint64_t row = nmb_device_linear_bytes_per_row(g->device, BGRA8Unorm, 64);
        if (!row || row > half) row = 256;
        const uint32_t rows = (uint32_t)(half / row < 64 ? half / row : 64);
        struct NmbTextureDescriptor d = {.type = TextureType2D, .format = BGRA8Unorm, .width = 64, .height = rows, .depth = 1, .levels = 1,
                                         .samples = 1, .array_length = 1, .usage = UsageShaderRead, .options = 0};
        NmbTexture *over = ok ? nmb_texture_new_linear(wrapped, &d, half, row, row * rows) : NULL;
        NmbTexture *plain = ok ? texture_2d(g->device, 64, rows, UsageShaderRead) : NULL;
        struct nmb_remote_counts n0, n1;
        nmb_remote_counts(&n0);
        if (ok && (!over || !plain)) fail("read-only: a texture over the read-only half: %s", nmb_last_error());
        else if (ok && linear_blit(g, over, plain, 64, rows)) {
            nmb_remote_counts(&n1);
            const uint64_t back = n1.buffer_data_bytes - n0.buffer_data_bytes;
            say("read-only half under a texture a blit only reads (64x%u, rows %" PRIu64 "): %" PRIu64 " bytes of the buffer came back%s",
                rows, row, back, back ? ": NOTE the app rewrote a buffer the GPU only read (the guest skipped what it could not write)" : "");
        }
        nmb_texture_release(over);
        nmb_texture_release(plain);
        mprotect(mine + half, half, PROT_READ | PROT_WRITE);
        if (ok) {
            say("read-only half: %" PRIu64 " write-back(s) skipped, %" PRIu64 " bytes (%zu read-only); %zu wrong in the writable half, %zu "
                "changed in the read-only one, %zu wrong in a copy made after; a presentation was %sdone when scheduled (%" PRIu64 " waited)",
                after.skips - before.skips, after.skipped_bytes - before.skipped_bytes, half, wrong_first, wrong_second, wrong_copy,
                done_at_scheduled ? "" : "NOT ", last.presents - after.presents);
            if (after.skips == before.skips || after.skipped_bytes - before.skipped_bytes != half)
                fail("read-only: %" PRIu64 " bytes skipped, not %zu", after.skipped_bytes - before.skipped_bytes, half);
            if (wrong_first || wrong_second || wrong_copy || wrong_present)
                fail("read-only: %zu, %zu, %zu, %zu wrong", wrong_first, wrong_second, wrong_copy, wrong_present);
            if (!done_at_scheduled || last.presents != after.presents + 1) fail("read-only: the presentation was not done when scheduled");
        }
    }
    nmb_buffer_release(wrapped);
    nmb_buffer_release(from);
    nmb_buffer_release(copy);
    munmap(mine, bytes);
}

/* Test e (see the top): the names the probe gives its two "surfaces" (the context nmb_buffer_set_surface_seed_source passes on). */
static const char KEPT_NAME[] = "probe: kept in the app", BACK_NAME[] = "probe: written back";
static void probe_describe(const void *context, struct nmb_remote_surface_info *out) {
    snprintf(out->name, sizeof out->name, "%s", (const char *)context);
    out->width = 64, out->height = 64, out->format = 0x42475241;   /* 'BGRA' */
    out->keep = context == KEPT_NAME;
}
/* A name's entry now, or zeros (the names add up over the process's runs: -l). */
static struct nmb_remote_surface_group group_named(const char *name) {
    struct nmb_remote_surface_group groups[NMB_REMOTE_SURFACE_GROUPS], none;
    memset(&none, 0, sizeof none);
    const size_t count = nmb_remote_surface_groups(groups, NMB_REMOTE_SURFACE_GROUPS);
    for (size_t i = 0; i < count && i < NMB_REMOTE_SURFACE_GROUPS; i++)
        if (!strcmp(groups[i].name, name)) return groups[i];
    return none;
}
static void test_keep(struct gpu *g) {
    const size_t bytes = 16384, page = 4096;
    const struct nmb_remote_surface_group k0 = group_named(KEPT_NAME), b0 = group_named(BACK_NAME);
    NmbBuffer *from = nmb_buffer_new(g->device, bytes, 0, NULL), *kept = nmb_buffer_new(g->device, bytes, 0, NULL);
    NmbBuffer *back = nmb_buffer_new(g->device, bytes, 0, NULL), *copy = nmb_buffer_new(g->device, bytes, 0, NULL);
    uint8_t *f = from ? nmb_buffer_contents(from) : NULL, *k = kept ? nmb_buffer_contents(kept) : NULL;
    uint8_t *b = back ? nmb_buffer_contents(back) : NULL, *c = copy ? nmb_buffer_contents(copy) : NULL, *app = malloc(bytes);
    if (!f || !k || !b || !c || !app || !nmb_buffer_set_surface_seed_source(kept, NULL, KEPT_NAME) ||
        !nmb_buffer_set_surface_seed_source(back, NULL, BACK_NAME)) {
        fail("keep setup: %s", nmb_last_error());
    } else {
        for (size_t i = 0; i < bytes; i++) f[i] = gpu_byte(i);
        struct nmb_remote_counts n0, n1;
        nmb_remote_counts(&n0);
        bool ok = run_blit(g, from, kept, bytes, false, NULL) && run_blit(g, from, back, bytes, false, NULL);
        nmb_remote_counts(&n1);
        size_t kept_changed = 0, back_wrong = 0, app_wrong = 0, copy_wrong = 0, mine_wrong = 0;
        for (size_t i = 0; ok && i < bytes; i++) kept_changed += k[i] != 0, back_wrong += b[i] != gpu_byte(i);
        /* The GPU's bytes are in the app: read there, and copied by the GPU into a buffer that is written back. */
        ok = ok && nmb_remote_buffer_read(kept, 0, bytes, app);
        for (size_t i = 0; ok && i < bytes; i++) app_wrong += app[i] != gpu_byte(i);
        ok = ok && run_blit(g, kept, copy, bytes, false, NULL);
        for (size_t i = 0; ok && i < bytes; i++) copy_wrong += c[i] != gpu_byte(i);
        /* A page we write into the kept buffer still goes to the app at the next commit; the rest stays the GPU's. */
        for (size_t i = 0; i < page; i++) k[i] = read_only_byte(i);
        ok = ok && run_blit(g, kept, copy, bytes, false, NULL);
        for (size_t i = 0; ok && i < bytes; i++) mine_wrong += c[i] != (i < page ? read_only_byte(i) : gpu_byte(i));
        const struct nmb_remote_surface_group k1 = group_named(KEPT_NAME), b1 = group_named(BACK_NAME);
        const uint64_t kept_backs = k1.write_backs - k0.write_backs, kept_imports = k1.kept - k0.kept;
        const uint64_t other_backs = b1.write_backs - b0.write_backs, other_bytes = b1.written_bytes - b0.written_bytes;
        const uint64_t other_kept = b1.kept - b0.kept;
        const uint64_t splits = n1.splits - n0.splits, kept_buffers = n1.kept_buffers - n0.kept_buffers;
        if (ok) {
            say("keep: kept buffer %zu bytes changed here, %zu wrong in the app, %zu wrong in a GPU copy, %zu wrong after our own page; the "
                "other %zu wrong; by name: kept %" PRIu64 " write-backs (%" PRIu64 " kept), other %" PRIu64 " write-backs %" PRIu64
                " bytes; split: %" PRIu64 " completions, %" PRIu64 " buffers kept, %.1f KiB compared, %.1f KiB sent",
                kept_changed, app_wrong, copy_wrong, mine_wrong, back_wrong, kept_backs, kept_imports, other_backs, other_bytes, splits,
                kept_buffers,
                (n1.compared_bytes - n0.compared_bytes) / 1024.0, (n1.written_back_bytes - n0.written_back_bytes) / 1024.0);
            if (kept_changed || app_wrong || copy_wrong || mine_wrong || back_wrong)
                fail("keep: %zu, %zu, %zu, %zu, %zu wrong", kept_changed, app_wrong, copy_wrong, mine_wrong, back_wrong);
            if (kept_backs || kept_imports != 1 || !other_backs || other_bytes != bytes || other_kept)
                fail("keep: the accounting by name is off");
            if (splits != 2 || kept_buffers != 1) fail("keep: %" PRIu64 " splits, %" PRIu64 " kept buffers (2 and 1 expected)", splits, kept_buffers);
        }
    }
    free(app);
    nmb_buffer_release(from);
    nmb_buffer_release(kept);
    nmb_buffer_release(back);
    nmb_buffer_release(copy);
}

/* Test l's pixels: x, y, the step and a marker, so that a pixel from the wrong place or step shows. bytes is pixel (x0, y0). */
static void linear_fill(uint8_t *bytes, uint64_t row, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint8_t step) {
    for (uint32_t y = y0; y < y0 + h; y++)
        for (uint32_t x = x0; x < x0 + w; x++) {
            uint8_t *p = bytes + (y - y0) * row + (x - x0) * 4;
            p[0] = (uint8_t)x, p[1] = (uint8_t)y, p[2] = step, p[3] = 0x5a;
        }
}
/* Pixels of the w x h image (rows `row` apart) that are not step's; with inner set, those inside it must be inner_step's. */
static uint32_t linear_wrong(const uint8_t *bytes, uint64_t row, uint32_t w, uint32_t h, uint8_t step, const uint32_t *inner,
                             uint8_t inner_step) {
    uint32_t wrong = 0;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = bytes + y * row + x * 4;
            const bool in = inner && x >= inner[0] && x < inner[0] + inner[2] && y >= inner[1] && y < inner[1] + inner[3];
            wrong += p[0] != (uint8_t)x || p[1] != (uint8_t)y || p[2] != (in ? inner_step : step) || p[3] != 0x5a;
        }
    return wrong;
}
static bool linear_blit(struct gpu *g, NmbTexture *from, NmbTexture *to, uint32_t w, uint32_t h) {
    static const uint64_t origin[3] = {0, 0, 0};
    const uint64_t size[3] = {w, h, 1};
    NmbCommandBuffer *cb = nmb_command_buffer_new(g->queue);
    NmbEncoder *blit = cb ? nmb_blit_encoder_new(cb) : NULL;
    bool ok = blit && nmb_blit_copy_texture(blit, from, 0, 0, origin, size, to, 0, 0, origin);
    if (blit) ok = nmb_encoder_end(blit) && ok;
    ok = ok && nmb_command_buffer_commit(cb) && nmb_command_buffer_wait(cb, 30000) == 0 && nmb_command_buffer_status(cb) == 4;
    if (!ok) {
        char error[256] = "";
        if (cb) nmb_command_buffer_error(cb, error, sizeof error);
        fail("linear: blit: status %" PRIu64 ", %s", cb ? nmb_command_buffer_status(cb) : 0, error[0] ? error : nmb_last_error());
    }
    nmb_command_buffer_release(cb);
    return ok;
}

static void test_linear(struct gpu *g) {
    enum { W = 64, H = 32 };
    uint64_t row = nmb_device_linear_bytes_per_row(g->device, BGRA8Unorm, W);
    if (!row) {
        say("linear: requiredLinearTextureBytesPerRow refused (%s); using 256", nmb_last_error());
        row = 256;
    }
    const uint64_t whole[6] = {0, 0, 0, W, H, 1};
    const uint32_t box[4] = {8, 4, 16, 8};
    const uint64_t region[6] = {box[0], box[1], 0, box[2], box[3], 1};
    struct NmbTextureDescriptor d = {.type = TextureType2D, .format = BGRA8Unorm, .width = W, .height = H, .depth = 1, .levels = 1,
                                     .samples = 1, .array_length = 1, .usage = UsageShaderRead | UsageRenderTarget, .options = 0};
    NmbBuffer *b = nmb_buffer_new(g->device, row * H, 0, NULL);
    uint8_t *bytes = b ? nmb_buffer_contents(b) : NULL, *out = malloc((size_t)W * H * 4), *patch = malloc((size_t)box[2] * box[3] * 4);
    NmbTexture *plain = texture_2d(g->device, W, H, UsageShaderRead), *t = NULL;
    uint32_t read = UINT32_MAX, from = UINT32_MAX, into = UINT32_MAX, replaced = UINT32_MAX, released = UINT32_MAX;
    if (bytes) {
        linear_fill(bytes, row, 0, 0, W, H, 1);
        t = nmb_texture_new_linear(b, &d, 0, row, row * H);
    }
    if (!t || !plain || !out || !patch) {
        fail("linear setup: %s", nmb_last_error());
        goto done;
    }
    /* 1: the texture reads the buffer's bytes, which no command buffer has sent yet */
    if (nmb_texture_get_bytes(t, out, W * 4, W * H * 4, W * H * 4, whole, 0, 0)) read = linear_wrong(out, W * 4, W, H, 1, NULL, 0);
    else fail("linear: get bytes: %s", nmb_last_error());
    /* 2: a blit from it takes what we wrote after that (the commit sends the buffer's pages) */
    linear_fill(bytes, row, 0, 0, W, H, 2);
    if (linear_blit(g, t, plain, W, H) && nmb_texture_get_bytes(plain, out, W * 4, W * H * 4, W * H * 4, whole, 0, 0))
        from = linear_wrong(out, W * 4, W, H, 2, NULL, 0);
    /* 3: a blit into it lands in the buffer (the write-back) */
    linear_fill(out, W * 4, 0, 0, W, H, 3);
    if (nmb_texture_replace(plain, whole, 0, 0, out, W * 4, W * H * 4, W * H * 4) && linear_blit(g, plain, t, W, H))
        into = linear_wrong(bytes, row, W, H, 3, NULL, 0);
    /* 4: nmb_texture_replace lands in the buffer before it returns */
    linear_fill(patch, box[2] * 4, box[0], box[1], box[2], box[3], 4);
    if (nmb_texture_replace(t, region, 0, 0, patch, box[2] * 4, box[2] * box[3] * 4, box[2] * box[3] * 4))
        replaced = linear_wrong(bytes, row, W, H, 3, box, 4);
    else fail("linear: replace: %s", nmb_last_error());
    /* 5: the texture holds its buffer */
    nmb_buffer_release(b);
    b = NULL;
    if (nmb_texture_get_bytes(t, out, W * 4, W * H * 4, W * H * 4, whole, 0, 0)) released = linear_wrong(out, W * 4, W, H, 3, box, 4);
    else fail("linear: get bytes after the buffer's release: %s", nmb_last_error());
    say("linear texture over a buffer (rows %" PRIu64 "): wrong pixels reading the buffer through it %d, in a blit from it %d, written "
        "back by a blit into it %d, after nmb_texture_replace %d, after the buffer's release %d (-1: not run)", row, (int)read, (int)from,
        (int)into, (int)replaced, (int)released);
    if (read || from || into || replaced || released)
        fail("linear: wrong pixels %d/%d/%d/%d/%d", (int)read, (int)from, (int)into, (int)replaced, (int)released);
done:
    nmb_texture_release(t);
    nmb_texture_release(plain);
    nmb_buffer_release(b);
    free(out);
    free(patch);
}

static void test_round_trips(struct gpu *g, unsigned rounds) {
    uint64_t *t = calloc(rounds, sizeof *t);
    uint8_t payload[64] = {1};
    uint64_t median, p99, app = 0;
    if (!t) return;
    for (unsigned i = 0; i < rounds; i++) {
        uint64_t t0 = now_us();
        if (!nmb_remote_ping(g->device, payload, sizeof payload, &app)) {
            fail("ping: %s", nmb_last_error());
            free(t);
            return;
        }
        t[i] = now_us() - t0;
    }
    percentiles(t, rounds, &median, &p99);
    say("ping 64 B x%u: median %" PRIu64 " us, p99 %" PRIu64 " us", rounds, median, p99);
    for (unsigned i = 0; i < rounds; i++) {
        uint64_t t0 = now_us();
        NmbCommandBuffer *cb = nmb_command_buffer_new(g->queue);
        bool ok = cb && nmb_command_buffer_commit(cb) && nmb_command_buffer_wait(cb, 10000) == 0 && nmb_command_buffer_status(cb) == 4;
        t[i] = now_us() - t0;
        nmb_command_buffer_release(cb);
        if (!ok) {
            fail("empty command buffer: %s", nmb_last_error());
            free(t);
            return;
        }
    }
    percentiles(t, rounds, &median, &p99);
    say("empty command buffer (new, commit, completion) x%u: median %" PRIu64 " us, p99 %" PRIu64 " us", rounds, median, p99);
    free(t);
}

static void test_upload(struct gpu *g) {
    enum { SIDE = 1024 };
    const uint64_t bytes = (uint64_t)SIDE * SIDE * 4;
    uint8_t *pattern = malloc(bytes);
    NmbTexture *t = pattern ? texture_2d(g->device, SIDE, SIDE, UsageShaderRead) : NULL;
    if (!t) {
        fail("upload setup: %s", nmb_last_error());
        free(pattern);
        return;
    }
    for (uint64_t i = 0; i < bytes; i++) pattern[i] = (uint8_t)(i * 7 + (i >> 12));
    const uint64_t region[6] = {0, 0, 0, SIDE, SIDE, 1};
    uint64_t best = UINT64_MAX;
    for (int round = 0; round < 3; round++) {
        uint64_t t0 = now_us();   /* until a ping returns: the app has taken every byte before it answers */
        if (!nmb_texture_replace(t, region, 0, 0, pattern, SIDE * 4, bytes, bytes) || !nmb_remote_ping(g->device, NULL, 0, NULL)) {
            fail("upload: %s", nmb_last_error());
            break;
        }
        uint64_t us = now_us() - t0;
        if (us < best) best = us;
    }
    uint64_t app = 0, here = ug_fnv1a64(UG_FNV_BASIS, pattern, bytes);
    if (best != UINT64_MAX) {
        if (!nmb_remote_texture_hash(t, region, 0, 0, SIDE * 4, bytes, bytes, &app)) fail("upload hash: %s", nmb_last_error());
        else if (app != here) fail("uploaded texture: the app's hash %016" PRIx64 " is not ours %016" PRIx64, app, here);
        else say("upload 4 MiB texture (replace, until a ping returns), best of 3: %.2f ms (%.1f MiB/s), hash matches", best / 1e3,
                 mib_per_s(bytes, best));
    }
    nmb_texture_release(t);
    free(pattern);
}

static void test_readback(struct gpu *g, uint8_t *pixels) {
    uint64_t best = UINT64_MAX, us;
    for (int round = 0; round < 3; round++) {
        if (!readback(g, pixels, &us)) return;
        if (us < best) best = us;
    }
    const uint64_t bytes = (uint64_t)WIDTH * HEIGHT * 4;
    say("readback %dx%d BGRA8, best of 3: %.2f ms (%.1f MiB/s)", WIDTH, HEIGHT, best / 1e3, mib_per_s(bytes, best));
}

static void test_present(struct gpu *g, unsigned frames) {
    struct ug_presented shown = {0};
    if (!draw(g, TRI, NULL, NULL)) return;
    if (!nmb_remote_present(g->target, 0, &shown)) {
        fail("present: %s", nmb_last_error());
        return;
    }
    say("present: status %d (0 shown, 1 no overlay surface yet), app readback %.2f ms, post %.2f ms", shown.status,
        shown.readback_us / 1e3, shown.post_us / 1e3);
    if (!frames) return;
    uint64_t t0 = now_us(), worst = 0;
    for (unsigned f = 1; f <= frames; f++) {
        double a = f * 0.05, tri[3][2];
        for (int i = 0; i < 3; i++) {   /* the triangle turned about its centre */
            double cx = 640, cy = 400, x = TRI[i][0] - cx, y = TRI[i][1] - cy;
            tri[i][0] = cx + x * cos(a) - y * sin(a);
            tri[i][1] = cy + x * sin(a) + y * cos(a);
        }
        uint64_t f0 = now_us();
        if (!draw(g, tri, NULL, NULL) || !nmb_remote_present(g->target, f, &shown)) {
            fail("frame %u: %s", f, nmb_last_error());
            return;
        }
        if (now_us() - f0 > worst) worst = now_us() - f0;
    }
    uint64_t us = now_us() - t0;
    say("%u frames drawn and presented in %.2f s: %.1f fps, slowest frame %.1f ms", frames, us / 1e6, frames / (us / 1e6), worst / 1e3);
}

/* ---- x: extended range (WS1 part 8) ---- */

enum { XR_W = 64, XR_H = 32, RGBA16Float = 115, RGB10A8_2P_XR10 = 550, BGRA10_XR = 552, BGR10_XR = 554, LoadDontCare = 0 };
static const double XR_CLEAR[4] = {-0.5, 0.25, 1.25, 0.25};   /* alpha 0.25: BGR10_XR has none, the stand-in's is cleared to 1 */
static const float XR_COLOR[4] = {1.0f, -0.75f, 0.5f, 0.5f};  /* the triangle's alpha is not written into it */

/* Metal's code for an XR value: round(v * 510 + 384), clamped (measured on a Mac's Metal, WS1 part 8). */
static uint32_t xr_q(double v) {
    const double q = v * 510 + 384;
    return q <= 0 ? 0 : q >= 1023 ? 1023 : (uint32_t)lrint(q);
}
static uint16_t half_bits(float v) {
    const _Float16 h = (_Float16)v;
    uint16_t b;
    memcpy(&b, &h, sizeof b);
    return b;
}

/* One render pass into t (w x h) with load action `load` and, with a colour, the triangle over the upper left corner; waits. */
static bool xr_pass(struct gpu *g, NmbRenderPipeline *pipeline, NmbTexture *t, uint64_t load, const float *color) {
    NmbCommandBuffer *cb = nmb_command_buffer_new(g->queue);
    if (!cb) {
        fail("extended range: command buffer: %s", nmb_last_error());
        return false;
    }
    struct NmbRenderPassDescriptor pass = {.width = XR_W, .height = XR_H};
    pass.colors[0] = (struct NmbPassAttachment){.texture = t, .load = load, .store = StoreStore};
    memcpy(pass.colors[0].clear, XR_CLEAR, sizeof XR_CLEAR);
    NmbEncoder *e = nmb_render_encoder_new(cb, &pass);
    /* pixels (-1, -1), (XR_W, -1), (-1, XR_H): pixel (1, 1) inside, (XR_W - 2, XR_H - 2) outside */
    const float positions[3][2] = {{-1 - 2.0f / XR_W, 1 + 2.0f / XR_H}, {1, 1 + 2.0f / XR_H}, {-1 - 2.0f / XR_W, -1}};
    const double viewport[6] = {0, 0, XR_W, XR_H, 0, 1};
    bool ok = e && nmb_render_set_pipeline(e, pipeline) && nmb_render_set_viewport(e, viewport);
    if (ok && color)
        ok = nmb_encoder_set_bytes(e, StageVertex, positions, sizeof positions, 0) &&
             nmb_encoder_set_bytes(e, StageFragment, color, 4 * sizeof *color, 0) && nmb_render_draw(e, PrimitiveTriangle, 0, 3, 1, 0);
    if (e) ok = nmb_encoder_end(e) && ok;
    ok = ok && nmb_command_buffer_commit(cb) && nmb_command_buffer_wait(cb, 30000) == 0 && nmb_command_buffer_status(cb) == 4;
    if (!ok) {
        char error[256] = "";
        nmb_command_buffer_error(cb, error, sizeof error);
        fail("extended range: render pass: %s", error[0] ? error : nmb_last_error());
    }
    nmb_command_buffer_release(cb);
    return ok;
}

/* The R, G, B codes of BGR10_XR texel (x, y) of a readback (or of a two-plane format's colour word), and its top two bits. */
static void xr_codes(const uint8_t *pixels, int x, int y, uint32_t q[4]) {
    uint32_t w;
    memcpy(&w, pixels + ((size_t)y * XR_W + x) * 4, sizeof w);
    q[0] = w >> 20 & 1023, q[1] = w >> 10 & 1023, q[2] = w & 1023, q[3] = w >> 30;
}
/* How far codes q are from (r, g, b); 1024 when the top two bits are not `top` (BGR10_XR's 3, a two-plane colour word's 0). */
static int xr_off_top(const uint32_t q[4], double r, double g, double b, uint32_t top) {
    const int d[3] = {abs((int)q[0] - (int)xr_q(r)), abs((int)q[1] - (int)xr_q(g)), abs((int)q[2] - (int)xr_q(b))};
    const int most = d[0] > d[1] ? d[0] : d[1];
    return q[3] != top ? 1024 : most > d[2] ? most : d[2];
}
static int xr_off(const uint32_t q[4], double r, double g, double b) { return xr_off_top(q, r, g, b, 3); }

static void test_extended_range(struct gpu *g) {
    struct nmb_remote_counts before, after;
    nmb_remote_counts(&before);
    const uint64_t whole[6] = {0, 0, 0, XR_W, XR_H, 1}, levels[2] = {0, 1}, slices[2] = {0, 1};
    struct NmbRenderPipelineDescriptor d = {.vertex = g->vertex, .fragment = g->fragment, .samples = 1, .rasterization = 1};
    for (int i = 0; i < 8; i++) d.colors[i] = (struct NmbColorAttachment){.write_mask = 0xf, .source_rgb = 1, .source_alpha = 1};
    d.colors[0].format = BGR10_XR;
    NmbRenderPipeline *pipeline = nmb_render_pipeline_new(g->device, &d);
    struct NmbTextureDescriptor td = {.type = TextureType2D, .format = BGR10_XR, .width = XR_W, .height = XR_H, .depth = 1, .levels = 1,
                                      .samples = 1, .array_length = 1, .usage = UsageShaderRead | UsageRenderTarget};
    NmbTexture *t = pipeline ? nmb_texture_new(g->device, &td) : NULL, *raw = NULL;
    uint8_t *pixels = malloc(XR_W * XR_H * 4), *halves = malloc(XR_W * XR_H * 8);
    NmbBuffer *b = nmb_buffer_new(g->device, XR_W * XR_H * 4, 0, NULL);
    if (!pipeline || !t || !pixels || !halves || !b) {
        fail("extended range setup (a BGR10_XR pipeline and target): %s", nmb_last_error());
        goto done;
    }
    struct NmbTextureDescriptor described;
    nmb_texture_describe(t, &described);
    if (described.format != BGR10_XR) fail("extended range: the texture describes itself as format %" PRIu64, described.format);
    /* 1: clear and triangle; Metal's bytes come back */
    if (!xr_pass(g, pipeline, t, LoadClear, XR_COLOR)) goto done;
    if (!nmb_texture_get_bytes(t, pixels, XR_W * 4, XR_W * XR_H * 4, XR_W * XR_H * 4, whole, 0, 0)) {
        fail("extended range: get bytes: %s", nmb_last_error());
        goto done;
    }
    uint32_t in[4], out[4];
    xr_codes(pixels, 1, 1, in);
    xr_codes(pixels, XR_W - 2, XR_H - 2, out);
    const int off_in = xr_off(in, XR_COLOR[0], XR_COLOR[1], XR_COLOR[2]), off_out = xr_off(out, XR_CLEAR[0], XR_CLEAR[1], XR_CLEAR[2]);
    if (off_in > 1 || off_out > 1)
        fail("extended range: triangle R%u G%u B%u top %u (expected %u %u %u 3), clear R%u G%u B%u top %u (expected %u %u %u 3)", in[0],
             in[1], in[2], in[3], xr_q(XR_COLOR[0]), xr_q(XR_COLOR[1]), xr_q(XR_COLOR[2]), out[0], out[1], out[2], out[3], xr_q(XR_CLEAR[0]),
             xr_q(XR_CLEAR[1]), xr_q(XR_CLEAR[2]));
    /* 2: what the app holds, through a view in RGBA16Float: alpha 1 under the triangle and the clear */
    raw = nmb_texture_new_view(t, RGBA16Float, TextureType2D, levels, slices, true);
    uint16_t a_in = 0, a_out = 0, r_in = 0;
    if (!raw || !nmb_texture_get_bytes(raw, halves, XR_W * 8, XR_W * XR_H * 8, XR_W * XR_H * 8, whole, 0, 0)) {
        fail("extended range: the RGBA16Float view: %s", nmb_last_error());
    } else {
        memcpy(&r_in, halves + (1 * XR_W + 1) * 8, 2);
        memcpy(&a_in, halves + (1 * XR_W + 1) * 8 + 6, 2);
        memcpy(&a_out, halves + ((size_t)(XR_H - 2) * XR_W + XR_W - 2) * 8 + 6, 2);
        if (a_in != half_bits(1) || a_out != half_bits(1) || r_in != half_bits(XR_COLOR[0]))
            fail("extended range: the app holds alpha %04x under the triangle, %04x in the clear (expected %04x), red %04x (expected %04x)",
                 a_in, a_out, half_bits(1), r_in, half_bits(XR_COLOR[0]));
    }
    /* 3: the hash is of Metal's bytes */
    uint64_t hash = 0, here = ug_fnv1a64(UG_FNV_BASIS, pixels, XR_W * XR_H * 4);
    if (!nmb_remote_texture_hash(t, whole, 0, 0, XR_W * 4, XR_W * XR_H * 4, XR_W * XR_H * 4, &hash)) fail("extended range: hash: %s", nmb_last_error());
    else if (hash != here) fail("extended range: hash %016" PRIx64 ", the readback's %016" PRIx64, hash, here);
    /* 4: a pass that does not care about the contents clears them (alpha 1) */
    uint32_t cleared[4] = {0};
    if (xr_pass(g, pipeline, t, LoadDontCare, NULL) &&
        nmb_texture_get_bytes(t, pixels, XR_W * 4, XR_W * XR_H * 4, XR_W * XR_H * 4, whole, 0, 0)) {
        xr_codes(pixels, 1, 1, cleared);
        if (xr_off(cleared, 0, 0, 0)) fail("extended range: after a DontCare pass R%u G%u B%u top %u, expected 384 384 384 3", cleared[0],
                                           cleared[1], cleared[2], cleared[3]);
    }
    /* 5: replace and get bytes give back the same bytes, in each of the six formats (a two-plane one's colour words, top bits 0) */
    int exact = 0;
    for (uint64_t f = RGB10A8_2P_XR10; f <= BGR10_XR + 1; f++) {
        const uint64_t texel = f == BGRA10_XR || f == BGRA10_XR + 1 ? 8 : 4, region[6] = {0, 0, 0, 16, 8, 1};
        uint8_t mine[16 * 8 * 8], back[16 * 8 * 8];
        for (int i = 0; i < 16 * 8; i++) {
            uint32_t q[4];
            for (int c = 0; c < 4; c++) q[c] = (uint32_t)(i * 37 + c * 211 + (i >> 4) * 101) % 1024;
            if (texel == 4) {
                const uint32_t w = q[0] | q[1] << 10 | q[2] << 20 | (f < BGRA10_XR ? 0u : 3u << 30);
                memcpy(mine + i * 4, &w, 4);
            } else {
                const uint16_t w[4] = {(uint16_t)(q[0] << 6), (uint16_t)(q[1] << 6), (uint16_t)(q[2] << 6), (uint16_t)(q[3] << 6)};
                memcpy(mine + i * 8, w, 8);
            }
        }
        struct NmbTextureDescriptor rd = td;
        rd.format = f, rd.width = 16, rd.height = 8, rd.usage = UsageShaderRead;
        NmbTexture *rt = nmb_texture_new(g->device, &rd);
        memset(back, 0, sizeof back);
        if (!rt || !nmb_texture_replace(rt, region, 0, 0, mine, 16 * texel, 16 * 8 * texel, 16 * 8 * texel) ||
            !nmb_texture_get_bytes(rt, back, 16 * texel, 16 * 8 * texel, 16 * 8 * texel, region, 0, 0))
            fail("extended range: format %" PRIu64 " replace and get bytes: %s", f, nmb_last_error());
        else if (memcmp(mine, back, 16 * 8 * texel))
            fail("extended range: format %" PRIu64 ": get bytes did not give back what replace wrote", f);
        else
            exact++;
        nmb_texture_release(rt);
    }
    /* 6: a GPU copy from a buffer into it would need converting: refused at the call, which fails nothing in the app */
    NmbCommandBuffer *cb = nmb_command_buffer_new(g->queue);
    NmbEncoder *e = cb ? nmb_blit_encoder_new(cb) : NULL;
    const uint64_t size[3] = {XR_W, XR_H, 1}, origin[3] = {0, 0, 0};
    char refusal[200] = "";
    if (e && nmb_blit_buffer_to_texture(e, b, 0, XR_W * 4, XR_W * XR_H * 4, size, t, 0, 0, origin))
        fail("extended range: a copy from a buffer into a BGR10_XR texture was taken");
    else snprintf(refusal, sizeof refusal, "%s", nmb_last_error());
    if (e) nmb_encoder_end(e);
    if (!cb || !nmb_command_buffer_commit(cb) || nmb_command_buffer_wait(cb, 30000) != 0 || nmb_command_buffer_status(cb) != 4)
        fail("extended range: the command buffer after the refused copy: %s", nmb_last_error());
    nmb_command_buffer_release(cb);
    if (!strstr(refusal, "extended range")) fail("extended range: the refusal says \"%s\"", refusal);
    /* 7: RGB10A8_2P_XR10 (WS1 part 10): a target with alpha. Its colour words come back with their top bits 0, the app keeps the alpha
     * the pass wrote (0.25 cleared, 0.5 under the triangle), and a replace of colour words leaves that alpha as it was. */
    uint32_t p_in[4] = {0}, p_out[4] = {0};
    int p_off_in = 1024, p_off_out = 1024;
    uint16_t pa_in = 0, pa_out = 0, pa_kept = 0;
    bool planes_replaced = false;
    d.colors[0].format = RGB10A8_2P_XR10;
    td.format = RGB10A8_2P_XR10;
    NmbRenderPipeline *pp = nmb_render_pipeline_new(g->device, &d);
    NmbTexture *pt = pp ? nmb_texture_new(g->device, &td) : NULL, *pv = NULL;
    if (!pp || !pt) {
        fail("extended range: an RGB10A8_2P_XR10 pipeline and target: %s", nmb_last_error());
    } else if (xr_pass(g, pp, pt, LoadClear, XR_COLOR) &&
               nmb_texture_get_bytes(pt, pixels, XR_W * 4, XR_W * XR_H * 4, XR_W * XR_H * 4, whole, 0, 0)) {
        xr_codes(pixels, 1, 1, p_in);
        xr_codes(pixels, XR_W - 2, XR_H - 2, p_out);
        p_off_in = xr_off_top(p_in, XR_COLOR[0], XR_COLOR[1], XR_COLOR[2], 0);
        p_off_out = xr_off_top(p_out, XR_CLEAR[0], XR_CLEAR[1], XR_CLEAR[2], 0);
        if (p_off_in > 1 || p_off_out > 1)
            fail("extended range: RGB10A8_2P_XR10 triangle R%u G%u B%u top %u, clear R%u G%u B%u top %u (expected top 0)", p_in[0], p_in[1],
                 p_in[2], p_in[3], p_out[0], p_out[1], p_out[2], p_out[3]);
        pv = nmb_texture_new_view(pt, RGBA16Float, TextureType2D, levels, slices, true);
        const uint64_t corner[6] = {0, 0, 0, 16, 8, 1};
        uint8_t words[16 * 8 * 4];
        for (int i = 0; i < 16 * 8; i++) {
            const uint32_t w = (uint32_t)(i * 7 % 1024) | (uint32_t)(i * 13 % 1024) << 10 | (uint32_t)(i * 29 % 1024) << 20;
            memcpy(words + i * 4, &w, 4);
        }
        if (!pv || !nmb_texture_get_bytes(pv, halves, XR_W * 8, XR_W * XR_H * 8, XR_W * XR_H * 8, whole, 0, 0)) {
            fail("extended range: the RGBA16Float view of RGB10A8_2P_XR10: %s", nmb_last_error());
        } else {
            memcpy(&pa_in, halves + (1 * XR_W + 1) * 8 + 6, 2);
            memcpy(&pa_out, halves + ((size_t)(XR_H - 2) * XR_W + XR_W - 2) * 8 + 6, 2);
            if (pa_in != half_bits(XR_COLOR[3]) || pa_out != half_bits((float)XR_CLEAR[3]))
                fail("extended range: RGB10A8_2P_XR10 alpha %04x under the triangle (expected %04x), %04x in the clear (expected %04x)",
                     pa_in, half_bits(XR_COLOR[3]), pa_out, half_bits((float)XR_CLEAR[3]));
            uint8_t back[16 * 8 * 4] = {0};
            planes_replaced = nmb_texture_replace(pt, corner, 0, 0, words, 16 * 4, 16 * 8 * 4, sizeof words) &&
                              nmb_texture_get_bytes(pt, back, 16 * 4, 16 * 8 * 4, sizeof back, corner, 0, 0) && !memcmp(words, back, sizeof back) &&
                              nmb_texture_get_bytes(pv, halves, XR_W * 8, XR_W * XR_H * 8, XR_W * XR_H * 8, whole, 0, 0);
            if (planes_replaced) memcpy(&pa_kept, halves + (1 * XR_W + 1) * 8 + 6, 2);
            if (!planes_replaced || pa_kept != pa_in)
                fail("extended range: RGB10A8_2P_XR10 replace: %s, alpha after it %04x (expected %04x)",
                     planes_replaced ? "exact" : nmb_last_error(), pa_kept, pa_in);
        }
    }
    nmb_texture_release(pv);
    nmb_texture_release(pt);
    nmb_render_pipeline_release(pp);
    nmb_remote_counts(&after);
    const uint64_t made = after.xr_textures - before.xr_textures, pipelines = after.xr_pipelines - before.xr_pipelines,
                   copies = after.xr_cpu_copies - before.xr_cpu_copies, refused = after.xr_refused - before.xr_refused,
                   views = after.xr_other_views - before.xr_other_views;
    say("extended range: BGR10_XR target %dx%d held as RGBA16Float: triangle R%u G%u B%u, clear R%u G%u B%u (codes off by %d/%d), the "
        "app's alpha %04x/%04x, hash %s, DontCare pass cleared to %u; replace/get bytes exact in %d of 6 formats; buffer copy refused "
        "(\"%.60s\"); counts: %" PRIu64 " textures, %" PRIu64 " pipelines, %" PRIu64 " CPU copies, %" PRIu64 " refused, %" PRIu64
        " other views", XR_W, XR_H, in[0], in[1], in[2], out[0], out[1], out[2], off_in, off_out, a_in, a_out,
        hash == here ? "matches" : "differs", cleared[0], exact, refusal, made, pipelines, copies, refused, views);
    say("extended range: RGB10A8_2P_XR10 target %dx%d: triangle R%u G%u B%u, clear R%u G%u B%u (codes off by %d/%d, top bits %u/%u), the "
        "app's alpha %04x/%04x (0.5 and 0.25), after a replace of colour words %s, alpha %04x", XR_W, XR_H, p_in[0], p_in[1], p_in[2],
        p_out[0], p_out[1], p_out[2], p_off_in, p_off_out, p_in[3], p_out[3], pa_in, pa_out, planes_replaced ? "exact" : "not exact",
        pa_kept);
    if (made != 8 || pipelines != 2 || copies != 18 || refused != 1 || views != 2)
        fail("extended range: counts %" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 ", expected 8/2/18/1/2", made, pipelines,
             copies, refused, views);
done:
    nmb_texture_release(raw);
    nmb_texture_release(t);
    nmb_render_pipeline_release(pipeline);
    nmb_buffer_release(b);
    free(pixels);
    free(halves);
}

/* ---- setup ---- */

static NmbFunction *function(NmbLibrary *lib, const char *name, uint64_t type) {
    NmbFunction *fn = nmb_function_new(lib, name);
    if (!fn) fail("function %s: %s", name, nmb_last_error());
    else if (nmb_function_type(fn) != type) fail("function %s: type %" PRIu64 ", expected %" PRIu64, name, nmb_function_type(fn), type);
    return fn;
}

/* ---- test w: what the app's write-back compares (WS1 part 9) ---- */

enum { WB_W = 64, WB_H = 64, LoadLoad = 1 };

/* The bytes [lo, hi) of a buffer `length` long, widened to whole pages as the app compares them. */
static uint64_t wb_pages(uint64_t lo, uint64_t hi, uint64_t length) {
    lo = lo / 4096 * 4096;
    hi = (hi + 4095) / 4096 * 4096;
    return (hi < length ? hi : length) - lo;
}
/* Pixels of buffer A (rows `row` apart) that are not what test w put there: rows [16, 32) the copy's step, rows [40, 48) the
 * triangle's colour once drawn, the rest step 1. */
static uint32_t wb_wrong(const uint8_t *bytes, uint64_t row, uint8_t copied, bool drawn) {
    uint32_t wrong = 0;
    for (uint32_t y = 0; y < WB_H; y++)
        for (uint32_t x = 0; x < WB_W; x++) {
            const uint8_t *p = bytes + y * row + x * 4;
            if (drawn && y >= 40 && y < 48) wrong += memcmp(p, COLOR_BGRA, 4) != 0;
            else wrong += p[0] != (uint8_t)x || p[1] != (uint8_t)y || p[2] != (y >= 16 && y < 32 ? copied : 1) || p[3] != 0x5a;
        }
    return wrong;
}
/* One command buffer of test w, and what its write-back compared, held, sent and missed (the counts' change: nothing else runs). */
struct wb_step {
    uint64_t compared, held, sent, missed;
};
static bool wb_commit(NmbCommandBuffer *cb, const char *what, struct wb_step *out) {
    struct nmb_remote_counts n0, n1;
    nmb_remote_counts(&n0);
    bool ok = cb && nmb_command_buffer_commit(cb) && nmb_command_buffer_wait(cb, 30000) == 0 && nmb_command_buffer_status(cb) == 4;
    nmb_remote_counts(&n1);
    if (!ok) {
        char error[256] = "";
        if (cb) nmb_command_buffer_error(cb, error, sizeof error);
        fail("write-back: %s: %s", what, error[0] ? error : nmb_last_error());
    }
    out->compared = n1.compared_bytes - n0.compared_bytes, out->held = n1.held_bytes - n0.held_bytes;
    out->sent = n1.written_back_bytes - n0.written_back_bytes, out->missed = n1.missed_bytes - n0.missed_bytes;
    nmb_command_buffer_release(cb);
    return ok;
}
/* Copies rows [16, 32) of `from` into the same rows of `to` and, in the same command buffer, all of `read` into `scratch` (so that
 * read's buffer is held and only read). */
static bool wb_copy(struct gpu *g, NmbTexture *from, NmbTexture *to, NmbTexture *read, NmbTexture *scratch, const char *what,
                    struct wb_step *out) {
    const uint64_t origin[3] = {0, 16, 0}, size[3] = {WB_W, 16, 1}, zero[3] = {0, 0, 0}, all[3] = {WB_W, WB_H, 1};
    NmbCommandBuffer *cb = nmb_command_buffer_new(g->queue);
    NmbEncoder *e = cb ? nmb_blit_encoder_new(cb) : NULL;
    bool ok = e && nmb_blit_copy_texture(e, from, 0, 0, origin, size, to, 0, 0, origin) &&
              nmb_blit_copy_texture(e, read, 0, 0, zero, all, scratch, 0, 0, zero);
    if (e) ok = nmb_encoder_end(e) && ok;
    return wb_commit(cb, what, out) && ok;
}
/* A render pass on `t` that loads (rows [40, 48) drawn: a scissor and a triangle over all of it) or clears it; `read` is bound to the
 * fragment stage, held and only read. */
static bool wb_pass(struct gpu *g, NmbTexture *t, NmbTexture *read, uint64_t load, const char *what, struct wb_step *out) {
    NmbCommandBuffer *cb = nmb_command_buffer_new(g->queue);
    struct NmbRenderPassDescriptor pass = {.width = WB_W, .height = WB_H};
    pass.colors[0] = (struct NmbPassAttachment){.texture = t, .load = load, .store = StoreStore};
    memcpy(pass.colors[0].clear, CLEAR, sizeof CLEAR);
    NmbEncoder *e = cb ? nmb_render_encoder_new(cb, &pass) : NULL;
    const float positions[3][2] = {{-1, -1}, {3, -1}, {-1, 3}};
    const double viewport[6] = {0, 0, WB_W, WB_H, 0, 1};
    const uint64_t scissor[4] = {0, 40, WB_W, 8};
    bool ok = e && nmb_render_set_pipeline(e, g->render) && nmb_render_set_viewport(e, viewport) &&
              nmb_encoder_set_texture(e, StageFragment, read, 0);
    if (ok && load == LoadLoad)
        ok = nmb_render_set_scissor(e, scissor) && nmb_encoder_set_bytes(e, StageVertex, positions, sizeof positions, 0) &&
             nmb_encoder_set_bytes(e, StageFragment, COLOR, sizeof COLOR, 0) && nmb_render_draw(e, PrimitiveTriangle, 0, 3, 1, 0);
    if (e) ok = nmb_encoder_end(e) && ok;
    return wb_commit(cb, what, out) && ok;
}

static void test_write_back(struct gpu *g) {
    uint64_t row = nmb_device_linear_bytes_per_row(g->device, BGRA8Unorm, WB_W);
    if (!row) row = 256;
    /* B is 1 MiB (its texture over the first rows): the app measures its read speeds at the first command buffer holding one so large */
    const uint64_t length = row * WB_H, other_length = length > (1u << 20) ? length : 1u << 20, whole[6] = {0, 0, 0, WB_W, WB_H, 1};
    struct NmbTextureDescriptor d = {.type = TextureType2D, .format = BGRA8Unorm, .width = WB_W, .height = WB_H, .depth = 1, .levels = 1,
                                     .samples = 1, .array_length = 1, .usage = UsageShaderRead | UsageRenderTarget, .options = 0};
    NmbBuffer *a = nmb_buffer_new(g->device, length, 0, NULL), *b = nmb_buffer_new(g->device, other_length, 0, NULL);
    uint8_t *bytes = a ? nmb_buffer_contents(a) : NULL, *other = b ? nmb_buffer_contents(b) : NULL, *image = malloc(WB_W * WB_H * 4);
    NmbTexture *ta = NULL, *tb = NULL, *source = texture_2d(g->device, WB_W, WB_H, UsageShaderRead),
               *scratch = texture_2d(g->device, WB_W, WB_H, UsageShaderRead);
    struct wb_step ranges = {0}, pass = {0}, written = {0}, held = {0}, check = {0}, cleared = {0};
    uint32_t wrong[6] = {0};
    if (bytes && other) {
        linear_fill(bytes, row, 0, 0, WB_W, WB_H, 1);
        linear_fill(other, row, 0, 0, WB_W, WB_H, 1);
        ta = nmb_texture_new_linear(a, &d, 0, row, length);
        tb = nmb_texture_new_linear(b, &d, 0, row, length);   /* B's other bytes: zeros */
    }
    if (!ta || !tb || !source || !scratch || !image) {
        fail("write-back setup: %s", nmb_last_error());
        goto done;
    }
    /* Each step: a new pattern in the source, rows [16, 32) of it copied into A, B only read. */
#define WB_SOURCE(step) (linear_fill(image, WB_W * 4, 0, 0, WB_W, WB_H, step), \
                         nmb_texture_replace(source, whole, 0, 0, image, WB_W * 4, WB_W * WB_H * 4, WB_W * WB_H * 4))
    /* 1: the ranges written, no whole compare: the page of rows [16, 32) */
    if (!nmb_remote_set_write_back(UG_WB_RANGES, 1000000)) fail("write-back: the mode: %s", nmb_last_error());
    if (WB_SOURCE(7) && wb_copy(g, source, ta, tb, scratch, "a blit into rows 16-32", &ranges)) wrong[0] = wb_wrong(bytes, row, 7, false);
    if (!ranges.held) {
        fail("write-back: the app sent no WS1 part 9 split (held bytes 0): an app before part 9?");
        goto restore;
    }
    /* 2: a render pass that loads A, scissored to rows [40, 48), B bound to the fragment stage */
    if (wb_pass(g, ta, tb, LoadLoad, "a scissored pass that loads", &pass)) wrong[1] = wb_wrong(bytes, row, 7, true);
    /* 3: all of each buffer written */
    nmb_remote_set_write_back(UG_WB_WRITTEN, 1000000);
    if (WB_SOURCE(8) && wb_copy(g, source, ta, tb, scratch, "a blit (written)", &written)) wrong[2] = wb_wrong(bytes, row, 8, true);
    /* 4: every buffer held (as before part 9) */
    nmb_remote_set_write_back(UG_WB_HELD, 0);
    if (WB_SOURCE(9) && wb_copy(g, source, ta, tb, scratch, "a blit (held)", &held)) wrong[3] = wb_wrong(bytes, row, 9, true);
    /* 5: the ranges, with every command buffer compared whole: nothing changed outside them */
    nmb_remote_set_write_back(UG_WB_RANGES, 1);
    if (WB_SOURCE(10) && wb_copy(g, source, ta, tb, scratch, "a blit (whole check)", &check)) wrong[4] = wb_wrong(bytes, row, 10, true);
    /* 6: a pass that clears writes all of A */
    nmb_remote_set_write_back(UG_WB_RANGES, 1000000);
    if (wb_pass(g, ta, tb, LoadClear, "a pass that clears", &cleared))
        for (uint32_t y = 0; y < WB_H; y++)
            for (uint32_t x = 0; x < WB_W; x++) wrong[5] += memcmp(bytes + y * row + x * 4, CLEAR_BGRA, 4) != 0;
#undef WB_SOURCE
    {
        const uint64_t copy = wb_pages(16 * row, 32 * row, length), drawn = wb_pages(40 * row, 48 * row, length);
        say("write-back (A %" PRIu64 " bytes, B %" PRIu64 ", rows %" PRIu64 "): compared/held/sent bytes: ranges %" PRIu64 "/%" PRIu64 "/%" PRIu64
            ", scissored pass %" PRIu64 "/%" PRIu64 "/%" PRIu64 ", written %" PRIu64 "/%" PRIu64 ", held %" PRIu64 "/%" PRIu64
            ", whole check %" PRIu64 "/%" PRIu64 " (missed %" PRIu64 "), clear %" PRIu64 "/%" PRIu64 "; wrong pixels %u %u %u %u %u %u",
            length, other_length, row, ranges.compared, ranges.held, ranges.sent, pass.compared, pass.held, pass.sent, written.compared, written.held,
            held.compared, held.held, check.compared, check.held, check.missed, cleared.compared, cleared.held, wrong[0], wrong[1],
            wrong[2], wrong[3], wrong[4], wrong[5]);
        if (wrong[0] || wrong[1] || wrong[2] || wrong[3] || wrong[4] || wrong[5])
            fail("write-back: wrong pixels %u/%u/%u/%u/%u/%u", wrong[0], wrong[1], wrong[2], wrong[3], wrong[4], wrong[5]);
        const struct {
            const char *what;
            uint64_t got, want;
        } expect[] = {
            {"ranges: compared", ranges.compared, copy},
            {"ranges: held", ranges.held, length + other_length},
            {"ranges: sent", ranges.sent, copy},
            {"scissored pass: compared", pass.compared, drawn},
            {"scissored pass: held", pass.held, length + other_length},
            {"written: compared", written.compared, length},
            {"held: compared", held.compared, length + other_length},
            {"whole check: compared", check.compared, length + other_length},
            {"whole check: missed", check.missed, 0},
            {"clear: compared", cleared.compared, length},
        };
        for (size_t i = 0; i < sizeof expect / sizeof *expect; i++)
            if (expect[i].got != expect[i].want)
                fail("write-back: %s %" PRIu64 " bytes, expected %" PRIu64, expect[i].what, expect[i].got, expect[i].want);
    }
restore:
    nmb_remote_set_write_back(UG_WB_RANGES, 0);   /* the app's default */
done:
    nmb_texture_release(ta);
    nmb_texture_release(tb);
    nmb_texture_release(source);
    nmb_texture_release(scratch);
    nmb_buffer_release(a);
    nmb_buffer_release(b);
    free(image);
}

static bool setup(struct gpu *g) {
    const struct ug_hello_reply *hello = nmb_remote_hello(g->device);
    say("device %s (%s), runtime %s, max buffer %" PRIu64 " MiB, threads %" PRIu64 ", device open in the app %.1f ms, session %" PRIu64
        ", window %u KiB chunk %u KiB", hello->name, hello->vendor, hello->runtime, hello->max_buffer_length >> 20, hello->max_threads[0],
        hello->open_us / 1e3, hello->session, hello->window >> 10, hello->chunk >> 10);
    uint64_t t0 = now_us();
    NmbLibrary *lib = nmb_library_new(g->device, dd_probe_air, dd_probe_air_len, true);
    if (!lib) {
        fail("library: %s", nmb_last_error());
        return false;
    }
    char names[256] = "";
    for (uint32_t i = 0; i < nmb_library_function_count(lib); i++) {
        char name[64];
        nmb_library_function_name(lib, i, name, sizeof name);
        snprintf(names + strlen(names), sizeof names - strlen(names), " %s", name);
    }
    say("library (%u bytes of AIR) in %.1f ms: %u functions:%s", dd_probe_air_len, (now_us() - t0) / 1e3,
        nmb_library_function_count(lib), names);
    g->vertex = function(lib, "dd_probe_vertex", 1);
    g->fragment = function(lib, "dd_probe_fragment", 2);
    g->fill = function(lib, "dd_probe_fill", 3);
    nmb_library_release(lib);
    if (!g->vertex || !g->fragment || !g->fill) return false;
    struct NmbRenderPipelineDescriptor d = {.vertex = g->vertex, .fragment = g->fragment, .samples = 1, .rasterization = 1};
    for (int i = 0; i < 8; i++) d.colors[i] = (struct NmbColorAttachment){.write_mask = 0xf, .source_rgb = 1, .source_alpha = 1};
    d.colors[0].format = BGRA8Unorm;
    t0 = now_us();
    g->render = nmb_render_pipeline_new(g->device, &d);
    uint64_t render_us = now_us() - t0;
    if (!g->render) {
        fail("render pipeline: %s", nmb_last_error());
        return false;
    }
    t0 = now_us();
    g->compute = nmb_compute_pipeline_new(g->device, g->fill);
    if (!g->compute) {
        fail("compute pipeline: %s", nmb_last_error());
        return false;
    }
    say("render pipeline %.1f ms, compute pipeline %.1f ms (max threads %" PRIu64 ", execution width %" PRIu64 ")", render_us / 1e3,
        (now_us() - t0) / 1e3, nmb_compute_pipeline_max_threads(g->compute), nmb_compute_pipeline_execution_width(g->compute));
    g->queue = nmb_queue_new(g->device);
    g->target = texture_2d(g->device, WIDTH, HEIGHT, UsageShaderRead | UsageRenderTarget);
    if (!g->queue || !g->target) {
        fail("queue or texture: %s", nmb_last_error());
        return false;
    }
    return true;
}

static void teardown(struct gpu *g) {
    nmb_texture_release(g->target);
    nmb_queue_release(g->queue);
    nmb_compute_pipeline_release(g->compute);
    nmb_render_pipeline_release(g->render);
    nmb_function_release(g->vertex);
    nmb_function_release(g->fragment);
    nmb_function_release(g->fill);
}

static void usage(void) {
    fprintf(stderr, "usage: avf-gpu-probe [-p PORT] [-t ckfnoelxwrubp] [-n ROUNDS] [-f FRAMES] [-W WINDOW_KiB] [-T ACCEPT_S] [-s] [-v] [-l]\n");
    exit(2);
}

int main(int argc, char **argv) {
    /* present_after_write_back: only a command buffer marked as a presentation waits for it (test o's last one). */
    struct nmb_remote_config cfg = {.window = UINT32_MAX, .chunk = UINT32_MAX, .present_after_write_back = true,
                                    .describe_surface = probe_describe};
    const char *tests = "cknoelxwrubp";
    unsigned rounds = 200, frames = 120, accept_s = 1200;
    int loop = 0, option;
    while ((option = getopt(argc, argv, "p:t:n:f:W:T:svl")) != -1) {
        switch (option) {
        case 'p': cfg.port = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 't': tests = optarg; break;
        case 'n': rounds = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'f': frames = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'W': cfg.window = (uint32_t)strtoul(optarg, NULL, 0) << 10; break;
        case 'T': accept_s = (unsigned)strtoul(optarg, NULL, 0); break;
        case 's': cfg.sync_creations = true; break;
        case 'v': cfg.verbose = true; break;
        case 'l': loop = 1; break;
        default: usage();
        }
    }
    if (!rounds || optind != argc) usage();
    cfg.accept_timeout_ms = accept_s * 1000u;
    uint8_t *pixels = malloc((size_t)WIDTH * HEIGHT * 4);
    if (!pixels) return 1;
    do {
        failures = 0;
        first_failure[0] = 0;
        nmb_remote_configure(&cfg);
        say("waiting for the app (start DarwinDroid with --es gpuserver %u)", cfg.port ? cfg.port : UG_DEFAULT_PORT);
        uint64_t t0 = now_us();
        struct gpu g = {.device = nmb_device_open(NULL, NULL)};
        if (!g.device) {
            fail("no device: %s", nmb_last_error());
        } else {
            say("connected after %.1f s", (now_us() - t0) / 1e6);
            if (setup(&g)) {
                for (const char *t = tests; *t; t++) {
                    switch (*t) {
                    case 'c': test_render(&g, pixels); break;
                    case 'k': test_compute(&g); break;
                    case 'f': test_linked(&g, pixels); break;
                    case 'n': test_no_copy(&g); break;
                    case 'o': test_read_only(&g); break;
                    case 'e': test_keep(&g); break;
                    case 'l': test_linear(&g); break;
                    case 'x': test_extended_range(&g); break;
                    case 'w': test_write_back(&g); break;
                    case 'r': test_round_trips(&g, rounds); break;
                    case 'u': test_upload(&g); break;
                    case 'b': test_readback(&g, pixels); break;
                    case 'p': test_present(&g, frames); break;
                    default: say("no test '%c'", *t); break;
                    }
                }
            }
            struct nmb_remote_counts n;
            nmb_remote_counts(&n);
            say("traffic: sent %.1f MiB in %" PRIu64 " records in %" PRIu64 " writes (%" PRIu64 " by the timer; task 16; buffer pages "
                "%.1f MiB), received %.1f MiB in %" PRIu64 " records (buffer write-back %.1f MiB), %" PRIu64 " acks (%" PRIu64
                " after a pause), %" PRIu64 " writes waited for the transport, %" PRIu64 " cut to its room, %" PRIu64
                " objects failed in the app%s%s",
                n.sent_bytes / 1048576.0, n.sent_records, n.send_writes, n.timer_flushes, n.buffer_write_bytes / 1048576.0,
                n.received_bytes / 1048576.0,
                n.received_records, n.buffer_data_bytes / 1048576.0, n.acks, n.idle_acks, n.send_waits, n.room_cuts, n.object_failures,
                n.object_failures ? ": " : "",
                n.last_failure);
            if (n.object_failures) fail("%" PRIu64 " objects failed in the app", n.object_failures);
            teardown(&g);
            nmb_device_release(g.device);
        }
        if (failures) say("FAIL (%d: %s)", failures, first_failure);
        else say("PASS");
    } while (loop);
    free(pixels);
    return failures ? 1 : 0;
}
