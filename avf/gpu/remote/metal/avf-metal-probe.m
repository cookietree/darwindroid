// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// avf-metal-probe: phase 1b of avf/docs/reports/gpu-app-renderer.md. Draws phase 1a's scene through the Metal API on the device of
// AVFRemoteMetal.bundle, whose work runs on the tablet's GPU, and checks every pixel.
//
//   avf-metal-probe [-s | -S | -m] [-b BUNDLE] [-p PORT] [-t crkfxpvlwReEHhyFS] [-n ROUNDS] [-f FRAMES] [-d SECONDS] [-r RATE]   (default -t crkxp)
//
// Where the device comes from:
//   (default)  AVFRemoteMetalCreateDevice, the bundle's own entry (phase 1b)
//   -s         MTLCreateSystemDefaultDevice, as any program gets its device (phase 1c): Metal asks AVFSoftMetal, which hands over
//              AVFRemoteMetal's device when the flag /var/db/AVFRemoteMetal.avf-metal-probe exists; checked to be the bundle's device
//              and in MTLCopyAllDevices
//   -S         AVFRemoteMetalSystemDevice, the entry AVFSoftMetal calls, called here directly (the 1c device without Metal's registration:
//              tells a fault in the registration from one in the device; also what the Mac host test runs)
//   -m         gp50 (task 13), only with -t w, R and S: this machine's own Metal device, no bundle (shaders from source): on a Mac, the
//              window test as Apple's Metal and WindowServer run it, to hold the drawables' round trip against the bridge's (-S); for
//              S (task 17) the pictures Apple's Metal draws, against which the test's expected pixels were written
//
// Only these calls are the bundle's own: AVFRemoteMetalCreateDevice or AVFRemoteMetalSystemDevice (the device, in place of
// MTLCreateSystemDefaultDevice unless -s), AVFRemoteMetalPresent (the app's debug overlay; there is no drawable yet), AVFRemoteMetalTextureHash,
// AVFRemoteMetalReport and AVFRemoteMetalDisconnect (the end of the session). Everything else is Metal: a library from our own AIR in a metallib (newLibraryWithData:), functions, a render
// and a compute pipeline, a texture, a command queue, command buffers with completed handlers, render, compute and blit encoders,
// buffers, getBytes. The tests:
//   c  clear + triangle into a 1280x800 BGRA8 texture, getBytes, every pixel compared with the same triangle rasterized here
//      (1 off is counted, not failed; pixels on an edge are skipped), and the app's hash of the texture against the readback's; then
//      three more draws and readbacks, timed, of which the best counts (one stall of the tablet, such as a suspend with its screen
//      off, then shows as first >> best instead of becoming the number)
//   r  round trips of an empty command buffer (commandBuffer, commit, waitUntilCompleted): median, p99 and the slowest
//   k  compute fill of 65536 words, blit copy to a second buffer, both checked
//   f  gp45, pipelines with linked functions as Weather's VFX scene makes them (its custom shaders call vfx::api's functions, which
//      it gives as the stages' MTLLinkedFunctions privateFunctions; gp43e: every one refused, "tessellation and linked functions are
//      not forwarded yet"): a render pipeline whose vertex stage links the fill kernel privately and whose fragment stage links the
//      vertex and fill functions and privately the fragment function, and a compute pipeline from a descriptor that links the vertex
//      function and privately the fragment and vertex functions. The bundle sends both with their lists (the mock logs them by name,
//      which run-metal-host-test.sh checks), and they draw and fill as c's and k's pipelines do. Not in the default set: the lists name
//      entry points, not visible functions, which the tablet's runtime may refuse to link (the Mac host test runs -S -t f on the mock)
//   x  Apple's extended-range formats, which the app holds as RGBA16Float (nmb-remote.c, "extended range"; WS1 part 8): a pipeline
//      and a 64x32 texture in BGR10_XR, cleared and drawn into with values outside 0-1, getBytes in Metal's layout (the codes this
//      Mac's own Metal stores), the bundle's hash of it; replaceRegion and getBytes give back the same bytes in BGRA10_XR_sRGB; a blit
//      from a buffer into the BGR10_XR texture fails its command buffer with the reason; the same pipeline, pass and getBytes in
//      RGB10A8_2P_XR10 (550, WS1 part 10), whose colour words come back with their top two bits clear, as this Mac's Metal writes them
//   p  present to the app's overlay, then FRAMES frames of the turning triangle, each drawn and presented
//   v  a view the app refuses (gp40: Weather's VFX had one refused and died 30 ms later): the guest's newTextureView answers a view
//      as any other, not nil and owned once by the caller, since the app makes it after the call returns; the refusal comes back as
//      a failed object, a blit that names the view is refused in the app while its command buffer completes, releasing the view is
//      safe, and the next draw is right. The view: R16Float of an RGBA8Unorm texture, which the tablet's runtime refuses
//      (TextureViewFormat) and the Mac host test's mock too (another texel size)
//   l  a CAMetalLayer without a window, as an app's own Metal drawing goes to the screen. First the surface CA gives a layer left
//      framebufferOnly, as apps leave it, is named (this Mac's CA gives a lossless-compressed '&BGA', tiled in 16x16 elements, whatever
//      the device answers, and the bridge cannot import that); then, with framebufferOnly off (plain 'BGRA' surfaces), 3 drawables
//      (IOSurfaces), each cleared and drawn with the turning triangle on the remote device, and each surface, read by the CPU after
//      the command buffer, holds that frame (the clear colour at a corner, the triangle's colour at its centroid): the write-back
//      into the surface that WindowServer composites
//   w  the same in a window (the guest: launchctl asuser 501 avf-metal-probe -s -t w -f FRAMES): FRAMES frames at 30 a second, each
//      presented (presentDrawable) and its surface checked; the probe says where the window is, for a screenshot of the guest. gp46:
//      with -d SECONDS frames for that long instead, -r RATE another pace (0: none); then where each frame's time went (nextDrawable,
//      encode and commit, until completed, the surface check, the rest), the app's split of the command buffers, and how many frames
//      CoreAnimation reported presented and how long after their commit. Each frame runs in an autorelease pool of its own, as an
//      app's run loop drains one each turn (AVF_METAL_PROBE_FRAME_POOL=0: not, as before gp46); AVF_METAL_PROBE_DISPLAY_SYNC=0 turns
//      the layer's displaySyncEnabled off. gp50 (task 13): each drawable's round trip, from its present to nextDrawable giving it back
//      (how long nextDrawable took, in buckets; how long after its present a drawable came back and how many frames later; when
//      WindowServer let go of it, its presented handler; whether that handler came before nextDrawable was asked, while it waited
//      (and how long nextDrawable gave the drawable after it) or after the drawable was back (and how much later); the surface's use
//      count then), and whether AppKit had the window on screen
//   R  gp50 (task 13), w's frames and lines with a CARenderer of this process on the same device in WindowServer's place, 30 times a
//      second (AVF_METAL_PROBE_RENDER_HZ): CoreAnimation's image queue between the layer and its compositor without SkyLight and
//      the display (testRendererLoop). Its presented handlers come in batches long after the drawables are back (this Mac's Metal
//      too), so only the drawables' times say something there
//   H, h  gp46, the surface hand-off between two processes (the Mac host test's pair; nmb-remote.c "surface hand-off"): H, the
//      producer, makes a global 256x128 'BGRA' IOSurface and draws into it on the device; h, the consumer (AVF_GPU_HANDOFF=consume, as
//      WindowServer is), imports it and reads it back through a blit after each step: the producer's GPU frames reach it handed over in
//      the app, a CPU write under the surface's lock is uploaded (the seed moved), a CPU write without the lock is caught by the hash
//      (the app refuses the hand-off; that frame shows the bytes before, the next all of the surface's), and a producer gone (its
//      process ended, its stamp left) is refused the same way. With the hand-off off (or an app without it) every readback is right
//      at once. They meet through files in $AVF_METAL_PROBE_PAIR (default /tmp/avf-metal-probe-pair)
//   e  gp42, a CAMetalLayer in Apple's extended-range formats, as WeatherUI's quad views ask (gp41: setPixelFormat: raised
//      CAMetalLayerInvalid, the device answering supportsExtendedXR10Formats NO): the device's answer (YES), then for BGR10_XR_sRGB
//      and BGRA10_XR_sRGB each: setPixelFormat: taken; the surface CA gives the layer left framebufferOnly named (and drawn once where it
//      is a plain 'w30r' or 'w40a' one); with framebufferOnly off 3 drawables cleared inside 0-1 and drawn with the triangle outside
//      0-1 on the remote device, each surface holding Metal's codes for them (the app's RGBA16Float stand-in converted back); getBytes
//      of a drawable against its surface, the bundle's hash (BGR10_XR_sRGB), replaceRegion/getBytes, and the replaced texels kept
//      through a pass that loads the drawable
//   E  both layers side by side in a window for SECONDS (-d, default 30), every frame presented and its surface checked, for a
//      screenshot of the guest: the guest's WindowServer imports the surfaces as BGR10_XR and BGRA10_XR (its stand-ins in the app)
//   y  gp47, video frames (nmb-remote.c, "video frames"): two-plane surfaces as a decoder's ('420v' with BT.709, '420f' full range
//      with no matrix named, BT.601, 'x420' 10-bit with BT.2020), 64x36. Textures over plane 0 and plane 1 (R8 and RG8, R16 and
//      RG16) hold the planes' bytes; a texture over plane 0 in the YCbCr format QuartzCore asks for (500, 505) holds the converted
//      picture as made, after the next frame written into the surface (a blit from it: the surface's pages go again once, and not
//      on a second blit with nothing written) and as a new texture over the recycled surface, as QuartzCore makes one each frame;
//      gp49 (task 10): each picture read through a blit (the CPU's read of the first said, not checked: the tablet's bridge refuses
//      a YCbCr texture's bytes to the CPU), then a paused frame drawn again (both textures released, a new one over the unchanged
//      surface: no page sent) and over the surface imported again (every held import let go, as at memory pressure: a new import,
//      counted as one of a surface imported before); BGRA8Unorm over a plane and YCbCr over plane 1 are refused with their reason.
//      AVF_METAL_PROBE_NO_YCBCR=1: the app converts
//      none (an app before gp47, ycbcr=0), the YCbCr texture refused with that reason and the planes still right; =2: the same with
//      video frames off here (AVF_GPU_VIDEO=0 or /var/db/AVFRemoteMetal.video)
//   F  task 12, fences (MTLFence) as Maps uses them: one command buffer over untracked resources whose encoders are ordered only by
//      fences (a fill, the compute kernel over its words, a copy of them, a render pass's clear updating a fence after its fragment
//      stage, a copy of the texture), every word and texel checked. Without fences the frontend refused such a command buffer
//      ("foreign fence"). AVF_METAL_PROBE_FENCES=none: the app makes none (an app before task 12, fences=0), newFence must be nil
//   S  task 17, shapes with a hole as a 2D renderer draws them, 64x64, every pixel checked (testShapes): (1) QuartzCore's way, coverage
//      added up by blending into a float attachment (R16Float, memoryless) whose pass also holds the BGRA8 picture, +1 for an outer
//      square and -1 for an inner one, then a cover draw that reads the coverage by framebuffer fetch, blends colour * min(|coverage|, 1)
//      into the picture and writes the coverage back to 0; then a second shape (+0.5) in the same pass over part of the ring and
//      beyond, covered the same way: half its colour over the ring's where they overlap (a coverage not written back to 0, or a fetch
//      that reads it from before the second shape's blend, shows there); (2) stencil then cover: the outer square counter-clockwise
//      and the inner clockwise in one draw, the front face's stencil op IncrementClamp and the back's DecrementClamp, then a cover
//      where the stencil is not 0, once with counter-clockwise front faces (the ring) and once with clockwise (the hole alone: a face
//      or winding turned over on the way shows as the other picture, back ops dropped as a filled square)
// AVF_METAL_PROBE_HOLD=PATH: after the tests the connection stays until PATH exists (the apps' Metal device in the Mac host test: its
// port stays taken meanwhile).
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CABase.h>
#import <QuartzCore/CARenderer.h>
#import <QuartzCore/CATransaction.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <getopt.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "ddgpu-wire.h"            // ug_fnv1a64, UG_DEFAULT_PORT
#include "dd-probe-metallib.h"     // build: dd_probe_metallib[], dd_probe_metallib_len (metallib.py around shaders/dd-probe.ll)

enum { WIDTH = 1280, HEIGHT = 800, WORDS = 65536 };
static const MTLClearColor CLEAR = {0.2, 0.4, 0.6, 1.0};        // exact in 8 bits: 51, 102, 153, 255
static const float COLOR[4] = {1.0f, 0.8f, 0.0f, 1.0f};         // 255, 204, 0, 255
static const uint8_t CLEAR_BGRA[4] = {153, 102, 51, 255};
static const uint8_t COLOR_BGRA[4] = {0, 204, 255, 255};
static const double TRI[3][2] = {{200.25, 120.75}, {1100.5, 260.125}, {520.75, 700.375}};   // pixels, off the grid

static id<MTLDevice> (*createDevice)(void);
static id<MTLDevice> (*systemDevice)(uint64_t);
static const char *(*lastError)(void);
static int (*present)(id<MTLTexture>, uint32_t);
static bool (*textureHash)(id<MTLTexture>, uint64_t *);
static size_t (*report)(char *, size_t);
static void (*disconnect)(void);
static size_t (*splitSince)(char *, size_t);            // gp46, optional: the app's split of the command buffers since the last call
static size_t (*handoffCounts)(uint64_t *, size_t);     // gp46, optional: the hand-off's counts (the pair test)
static uint64_t (*relieveMemory)(void);                 // gp49, the frontend's: held surface imports let go (-t y)

static int failures;
static char firstFailure[240];

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    printf("avf-metal-probe: ");
    vprintf(format, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}
static void fail(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void fail(const char *format, ...) {
    char text[sizeof firstFailure];
    va_list ap;
    va_start(ap, format);
    vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    if (!failures++) snprintf(firstFailure, sizeof firstFailure, "%s", text);
    say("FAILED: %s", text);
}
static const char *why(NSError *error) {
    return error ? error.localizedDescription.UTF8String : (lastError && lastError()[0] ? lastError() : "no reason given");
}
static uint64_t nowUs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
static int compareU64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

struct scene {
    id<MTLDevice> device;
    id<MTLFunction> vertex, fragment, fill;
    id<MTLLibrary> library;   // task 17: the shape test's own functions (coverage, cover) come from it
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> render;
    id<MTLComputePipelineState> compute;
    id<MTLTexture> target;
};

// ---- setup ----

static id<MTLFunction> function(id<MTLLibrary> library, NSString *name, MTLFunctionType type) {
    id<MTLFunction> fn = [library newFunctionWithName:name];
    if (!fn) fail("function %s: %s", name.UTF8String, why(nil));
    else if (fn.functionType != type) fail("function %s: type %lu, expected %lu", name.UTF8String, (unsigned long)fn.functionType, (unsigned long)type);
    return fn;
}

static bool setup(struct scene *s) {
    say("device %s (%s), registry id %llu, low power %d, headless %d", s->device.name.UTF8String, object_getClassName(s->device),
        (unsigned long long)s->device.registryID, s->device.lowPower, s->device.headless);
    uint64_t t0 = nowUs();
    dispatch_data_t data = dispatch_data_create(dd_probe_metallib, dd_probe_metallib_len, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error = nil;
    id<MTLLibrary> library = [s->device newLibraryWithData:data error:&error];
    if (!library) {
        fail("newLibraryWithData: %s", why(error));
        return false;
    }
    say("library (metallib of %u bytes around our AIR) in %.1f ms: %s", dd_probe_metallib_len, (nowUs() - t0) / 1e3,
        [library.functionNames componentsJoinedByString:@" "].UTF8String);
    id<MTLFunction> vertex = function(library, @"dd_probe_vertex", MTLFunctionTypeVertex);
    id<MTLFunction> fragment = function(library, @"dd_probe_fragment", MTLFunctionTypeFragment);
    id<MTLFunction> fill = function(library, @"dd_probe_fill", MTLFunctionTypeKernel);
    if (!vertex || !fragment || !fill) return false;
    s->vertex = vertex, s->fragment = fragment, s->fill = fill, s->library = library;

    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vertex;
    d.fragmentFunction = fragment;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    t0 = nowUs();
    s->render = [s->device newRenderPipelineStateWithDescriptor:d error:&error];
    const uint64_t renderUs = nowUs() - t0;
    if (!s->render) {
        fail("newRenderPipelineStateWithDescriptor: %s", why(error));
        return false;
    }
    t0 = nowUs();
    s->compute = [s->device newComputePipelineStateWithFunction:fill error:&error];
    if (!s->compute) {
        fail("newComputePipelineStateWithFunction: %s", why(error));
        return false;
    }
    say("render pipeline %.1f ms, compute pipeline %.1f ms (max threads %lu, execution width %lu)", renderUs / 1e3, (nowUs() - t0) / 1e3,
        (unsigned long)s->compute.maxTotalThreadsPerThreadgroup, (unsigned long)s->compute.threadExecutionWidth);

    s->queue = [s->device newCommandQueue];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:WIDTH height:HEIGHT
                                                                             mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    t.storageMode = MTLStorageModeShared;
    s->target = [s->device newTextureWithDescriptor:t];
    if (!s->queue || !s->target) {
        fail("command queue or texture: %s", why(nil));
        return false;
    }
    return true;
}

// gp50, -m: the same scene on this machine's own Metal device (the window test only), its shaders from source: the triangle's
// positions in vertex buffer 0, its colour in fragment buffer 0, as the AIR's.
static bool setupLocal(struct scene *s) {
    say("device %s (%s), this machine's own Metal (no bundle)", s->device.name.UTF8String, object_getClassName(s->device));
    static const char *source =
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "struct V { float4 position [[position]]; };\n"
        "vertex V dd_probe_vertex(uint i [[vertex_id]], constant float2 *p [[buffer(0)]]) { V v; v.position = float4(p[i], 0, 1); return v; }\n"
        "fragment float4 dd_probe_fragment(constant float4 &c [[buffer(0)]]) { return c; }\n"
        "struct K { float value [[color(1)]]; };\n"
        "fragment K dd_probe_coverage(constant float4 &v [[buffer(0)]]) { return {v.x}; }\n"
        "struct C { float4 color [[color(0)]]; float coverage [[color(1)]]; };\n"
        "fragment C dd_probe_cover(float m [[color(1)]], constant float4 &c [[buffer(0)]]) { return {c * min(fabs(m), 1.0f), 0.0f}; }\n";
    NSError *error = nil;
    id<MTLLibrary> library = [s->device newLibraryWithSource:@(source) options:nil error:&error];
    if (!library) {
        fail("newLibraryWithSource: %s", why(error));
        return false;
    }
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = function(library, @"dd_probe_vertex", MTLFunctionTypeVertex);
    d.fragmentFunction = function(library, @"dd_probe_fragment", MTLFunctionTypeFragment);
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    if (!d.vertexFunction || !d.fragmentFunction) return false;
    s->vertex = d.vertexFunction, s->fragment = d.fragmentFunction, s->library = library;
    s->render = [s->device newRenderPipelineStateWithDescriptor:d error:&error];
    s->queue = [s->device newCommandQueue];
    if (!s->render || !s->queue) {
        fail("render pipeline or command queue: %s", why(error));
        return false;
    }
    return true;
}

// ---- the scene ----

// Draws `tri` (pixels) over the clear colour into the target and waits; the command buffer's round trip in *us.
static bool draw(struct scene *s, const double tri[3][2], uint64_t *us, double *gpuMs) {
    const uint64_t t0 = nowUs();
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    if (!cb) {
        fail("commandBuffer: %s", why(nil));
        return false;
    }
    __block int handled = 0;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        __atomic_add_fetch(&handled, 1, __ATOMIC_SEQ_CST);
    }];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = s->target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = CLEAR;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    float positions[3][2];
    for (int i = 0; i < 3; i++) {   // normalized device coordinates: y up, the framebuffer's origin top left
        positions[i][0] = (float)(tri[i][0] / (WIDTH / 2.0) - 1.0);
        positions[i][1] = (float)(1.0 - tri[i][1] / (HEIGHT / 2.0));
    }
    [e setRenderPipelineState:s->render];
    [e setViewport:(MTLViewport){0, 0, WIDTH, HEIGHT, 0, 1}];
    [e setVertexBytes:positions length:sizeof positions atIndex:0];
    [e setFragmentBytes:COLOR length:sizeof COLOR atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (us) *us = nowUs() - t0;
    if (gpuMs) *gpuMs = (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        fail("render: status %lu, %s", (unsigned long)cb.status, why(cb.error));
        return false;
    }
    if (__atomic_load_n(&handled, __ATOMIC_SEQ_CST) != 1) {
        fail("render: the completed handler ran %d times before waitUntilCompleted returned", handled);
        return false;
    }
    return true;
}

static double edge(const double a[2], const double b[2], double px, double py) {
    return (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
}

static uint64_t checkImage(const uint8_t *pixels, uint64_t *offByOne, uint64_t *skipped, int *box) {
    const double area = edge(TRI[0], TRI[1], TRI[2][0], TRI[2][1]);
    uint64_t wrong = 0;
    *offByOne = *skipped = 0;
    box[0] = box[1] = INT32_MAX;
    box[2] = box[3] = -1;
    for (int y = 0; y < HEIGHT; y++) {
        for (int x = 0; x < WIDTH; x++) {
            const double px = x + 0.5, py = y + 0.5;
            const double e0 = edge(TRI[1], TRI[2], px, py) / area, e1 = edge(TRI[2], TRI[0], px, py) / area,
                         e2 = edge(TRI[0], TRI[1], px, py) / area;
            if (fabs(e0) < 1e-4 || fabs(e1) < 1e-4 || fabs(e2) < 1e-4) {
                (*skipped)++;
                continue;
            }
            const uint8_t *want = e0 > 0 && e1 > 0 && e2 > 0 ? COLOR_BGRA : CLEAR_BGRA;
            const uint8_t *got = pixels + ((size_t)y * WIDTH + x) * 4;
            int most = 0;
            for (int c = 0; c < 4; c++) most = MAX(most, abs((int)got[c] - (int)want[c]));
            if (most == 1) (*offByOne)++;
            if (most > 1) {
                if (!wrong) say("first wrong pixel (%d, %d): B%u G%u R%u A%u, expected B%u G%u R%u A%u", x, y, got[0], got[1], got[2],
                                got[3], want[0], want[1], want[2], want[3]);
                wrong++;
                box[0] = MIN(box[0], x);
                box[1] = MIN(box[1], y);
                box[2] = MAX(box[2], x);
                box[3] = MAX(box[3], y);
            }
        }
    }
    return wrong;
}

static void testRender(struct scene *s, uint8_t *pixels) {
    uint64_t us = 0;
    double gpuMs = 0;
    if (!draw(s, TRI, &us, &gpuMs)) return;
    say("render %dx%d (clear + triangle): status completed, gpu %.3f ms, commit to completion %.2f ms", WIDTH, HEIGHT, gpuMs, us / 1e3);
    const uint64_t t0 = nowUs();
    [s->target getBytes:pixels bytesPerRow:WIDTH * 4 fromRegion:MTLRegionMake2D(0, 0, WIDTH, HEIGHT) mipmapLevel:0];
    const uint64_t readUs = nowUs() - t0, bytes = (uint64_t)WIDTH * HEIGHT * 4;
    uint64_t offByOne, skipped;
    int box[4];
    const uint64_t wrong = checkImage(pixels, &offByOne, &skipped, box);
    say("getBytes %" PRIu64 " bytes in %.2f ms (%.1f MiB/s): %d pixels, %" PRIu64 " wrong, %" PRIu64 " off by one, %" PRIu64
        " on an edge skipped", bytes, readUs / 1e3, readUs ? bytes / 1048576.0 / (readUs / 1e6) : 0, WIDTH * HEIGHT, wrong, offByOne,
        skipped);
    if (wrong) fail("%" PRIu64 " wrong pixels in (%d, %d)-(%d, %d)", wrong, box[0], box[1], box[2], box[3]);
    uint64_t app = 0, here = ug_fnv1a64(UG_FNV_BASIS, pixels, bytes);
    if (!textureHash(s->target, &app)) fail("hash: %s", why(nil));
    else if (app != here) fail("the app's hash %016" PRIx64 " is not the readback's %016" PRIx64, app, here);
    else say("hash of the texture in the app = hash of the readback: %016" PRIx64, here);

    uint64_t bestDraw = UINT64_MAX, bestRead = UINT64_MAX;
    for (int i = 0; i < 3; i++) {
        uint64_t drawUs = 0;
        double ms = 0;
        if (!draw(s, TRI, &drawUs, &ms)) return;
        const uint64_t r0 = nowUs();
        [s->target getBytes:pixels bytesPerRow:WIDTH * 4 fromRegion:MTLRegionMake2D(0, 0, WIDTH, HEIGHT) mipmapLevel:0];
        bestRead = MIN(bestRead, nowUs() - r0);
        bestDraw = MIN(bestDraw, drawUs);
    }
    say("render + getBytes again, best of 3: commit to completion %.2f ms, getBytes %.2f ms (%.1f MiB/s)", bestDraw / 1e3,
        bestRead / 1e3, bestRead ? bytes / 1048576.0 / (bestRead / 1e6) : 0);
}

static void testRoundTrips(struct scene *s, unsigned rounds) {
    uint64_t *t = calloc(rounds, sizeof *t);
    if (!t || !rounds) return;
    for (unsigned i = 0; i < rounds; i++) {
        const uint64_t t0 = nowUs();
        id<MTLCommandBuffer> cb = [s->queue commandBuffer];
        [cb commit];
        [cb waitUntilCompleted];
        t[i] = nowUs() - t0;
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fail("empty command buffer %u: status %lu, %s", i, (unsigned long)cb.status, why(cb.error));
            free(t);
            return;
        }
    }
    qsort(t, rounds, sizeof *t, compareU64);
    say("empty command buffer (commandBuffer, commit, waitUntilCompleted) x%u: median %" PRIu64 " us, p99 %" PRIu64 " us, slowest %"
        PRIu64 " us", rounds, t[rounds / 2], t[MIN(rounds * 99 / 100, rounds - 1)], t[rounds - 1]);
    free(t);
}

static void testCompute(struct scene *s) {
    const uint32_t seed = 0x1234567u;
    id<MTLBuffer> out = [s->device newBufferWithLength:WORDS * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> copy = [s->device newBufferWithLength:WORDS * 4 options:MTLResourceStorageModeShared];
    if (!out || !copy || out.length != WORDS * 4 || !out.contents) {
        fail("newBufferWithLength: %s", why(nil));
        return;
    }
    memset(copy.contents, 0xee, WORDS * 4);   // the blit replaces it on the GPU; the copy back must bring the new words
    const uint64_t t0 = nowUs();
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:s->compute];
    [e setBuffer:out offset:0 atIndex:0];
    [e setBytes:&seed length:sizeof seed atIndex:1];
    [e dispatchThreads:MTLSizeMake(WORDS, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:out sourceOffset:0 toBuffer:copy destinationOffset:0 size:WORDS * 4];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const uint64_t us = nowUs() - t0;
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        fail("compute: status %lu, %s", (unsigned long)cb.status, why(cb.error));
        return;
    }
    const uint32_t *a = out.contents, *b = copy.contents;
    uint32_t wrong = 0, wrongCopy = 0;
    for (uint32_t i = 0; i < WORDS; i++) {
        const uint32_t want = i * 2654435761u + seed;
        if (a[i] != want && !wrong++) say("first wrong word %u: %#x, expected %#x", i, a[i], want);
        if (b[i] != want) wrongCopy++;
    }
    say("compute %u words + blit copy: status completed, %.2f ms, %u wrong, %u wrong in the copy", WORDS, us / 1e3, wrong, wrongCopy);
    if (wrong || wrongCopy) fail("compute: %u wrong, %u wrong in the copy", wrong, wrongCopy);
}

// Task 12: fences (MTLFence) as Maps uses them, one encoder updating a fence and the next waiting for it, here in one command buffer
// over untracked resources, so that on the GPU the fences are the only order between its encoders: a fill, then the compute kernel
// over the filled words (a fill after it leaves them wrong), a copy of them, a render pass that clears a texture and updates a fence
// after its fragment stage, and a copy of the texture. Without fences (newFence nil) the frontend refuses the command buffer ("foreign
// fence"). AVF_METAL_PROBE_FENCES=none (run-metal-host-test.sh's apps without fences): newFence must be nil.
enum { FENCE_SIDE = 16 };
static void testFences(struct scene *s) {
    const char *expect = getenv("AVF_METAL_PROBE_FENCES");
    id<MTLFence> f[3] = {[s->device newFence], [s->device newFence], [s->device newFence]};
    if (expect && !strcmp(expect, "none")) {
        if (f[0] || f[1] || f[2]) fail("fences: newFence made one where the app makes none");
        else say("fences: newFence nil, as expected (the app makes none)");
        return;
    }
    if (!f[0] || !f[1] || !f[2]) {
        fail("fences: newFence nil: %s", why(nil));
        return;
    }
    const MTLResourceOptions untracked = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
    id<MTLBuffer> out = [s->device newBufferWithLength:WORDS * 4 options:untracked];
    id<MTLBuffer> copy = [s->device newBufferWithLength:WORDS * 4 options:untracked];
    id<MTLBuffer> pix = [s->device newBufferWithLength:FENCE_SIDE * FENCE_SIDE * 4 options:untracked];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:FENCE_SIDE
                                                                                 height:FENCE_SIDE mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    id<MTLTexture> target = [s->device newTextureWithDescriptor:td];
    if (!out || !copy || !pix || !target || !copy.contents || !pix.contents) {
        fail("fences: buffers and texture: %s", why(nil));
        return;
    }
    memset(copy.contents, 0xee, WORDS * 4);   // the GPU's copies replace these
    memset(pix.contents, 0xee, FENCE_SIDE * FENCE_SIDE * 4);
    const uint32_t seed = 0x2468aceu;
    const uint64_t t0 = nowUs();
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    id<MTLBlitCommandEncoder> fill = [cb blitCommandEncoder];
    [fill fillBuffer:out range:NSMakeRange(0, WORDS * 4) value:0x11];
    [fill updateFence:f[0]];
    [fill endEncoding];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e waitForFence:f[0]];
    [e setComputePipelineState:s->compute];
    [e setBuffer:out offset:0 atIndex:0];
    [e setBytes:&seed length:sizeof seed atIndex:1];
    [e dispatchThreads:MTLSizeMake(WORDS, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e updateFence:f[1]];
    [e endEncoding];
    id<MTLBlitCommandEncoder> words = [cb blitCommandEncoder];
    [words waitForFence:f[1]];
    [words copyFromBuffer:out sourceOffset:0 toBuffer:copy destinationOffset:0 size:WORDS * 4];
    [words endEncoding];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0.2, 0, 1);   // BGRA8 bytes 0, 51, 255, 255
    id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
    [r updateFence:f[2] afterStages:MTLRenderStageFragment];
    [r endEncoding];
    id<MTLBlitCommandEncoder> texels = [cb blitCommandEncoder];
    [texels waitForFence:f[2]];
    [texels copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(FENCE_SIDE, FENCE_SIDE, 1) toBuffer:pix destinationOffset:0
     destinationBytesPerRow:FENCE_SIDE * 4 destinationBytesPerImage:FENCE_SIDE * FENCE_SIDE * 4];
    [texels endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const uint64_t us = nowUs() - t0;
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        fail("fences: status %lu, %s", (unsigned long)cb.status, why(cb.error));
        return;
    }
    const uint32_t *a = out.contents, *b = copy.contents;
    uint32_t wrong = 0, wrongCopy = 0, wrongTexels = 0;
    for (uint32_t i = 0; i < WORDS; i++) {
        const uint32_t want = i * 2654435761u + seed;
        if (a[i] != want && !wrong++) say("fences: first wrong word %u: %#x, expected %#x", i, a[i], want);
        if (b[i] != want) wrongCopy++;
    }
    const uint8_t *px = pix.contents, want[4] = {0, 51, 255, 255};
    for (uint32_t i = 0; i < FENCE_SIDE * FENCE_SIDE; i++)
        if (memcmp(px + i * 4, want, 4) && !wrongTexels++)
            say("fences: first wrong texel %u: %u %u %u %u, expected 0 51 255 255", i, px[i * 4], px[i * 4 + 1], px[i * 4 + 2], px[i * 4 + 3]);
    say("fences: 3 made; fill, compute, copy, a render pass's clear and a copy of it ordered by them: status completed, %.2f ms, %u "
        "wrong words, %u wrong in the copy, %u wrong texels", us / 1e3, wrong, wrongCopy, wrongTexels);
    if (wrong || wrongCopy || wrongTexels) fail("fences: %u wrong words, %u wrong in the copy, %u wrong texels", wrong, wrongCopy, wrongTexels);
}

static void testLinked(struct scene *s, uint8_t *pixels) {
    MTLLinkedFunctions *vertexLinked = [MTLLinkedFunctions linkedFunctions], *fragmentLinked = [MTLLinkedFunctions linkedFunctions];
    vertexLinked.privateFunctions = @[ s->fill ];
    fragmentLinked.functions = @[ s->vertex, s->fill ];
    fragmentLinked.privateFunctions = @[ s->fragment ];
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = s->vertex;
    d.fragmentFunction = s->fragment;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.vertexLinkedFunctions = vertexLinked;
    d.fragmentLinkedFunctions = fragmentLinked;
    NSError *error = nil;
    id<MTLRenderPipelineState> render = [s->device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!render) fail("linked render pipeline: %s", why(error));
    MTLLinkedFunctions *linked = [MTLLinkedFunctions linkedFunctions];
    linked.functions = @[ s->vertex ];
    linked.privateFunctions = @[ s->fragment, s->vertex ];
    MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
    cd.computeFunction = s->fill;
    cd.linkedFunctions = linked;
    error = nil;
    id<MTLComputePipelineState> compute = [s->device newComputePipelineStateWithDescriptor:cd options:MTLPipelineOptionNone reflection:nil
                                                                                      error:&error];
    if (!compute) fail("linked compute pipeline: %s", why(error));
    if (!render || !compute) return;
    say("linked pipelines made: render, and compute (max threads %lu, execution width %lu)",
        (unsigned long)compute.maxTotalThreadsPerThreadgroup, (unsigned long)compute.threadExecutionWidth);
    id<MTLRenderPipelineState> plainRender = s->render;
    id<MTLComputePipelineState> plainCompute = s->compute;
    s->render = render, s->compute = compute;
    testRender(s, pixels);
    testCompute(s);
    s->render = plainRender, s->compute = plainCompute;
}

static void testPresent(struct scene *s, unsigned frames) {
    if (!draw(s, TRI, NULL, NULL)) return;
    const int status = present(s->target, 0);
    if (status < 0) {
        fail("present: %s", why(nil));
        return;
    }
    say("present: status %d (0 shown, 1 no overlay surface yet, 3 the overlay shows another session's display)", status);
    if (!frames) return;
    uint64_t t0 = nowUs(), worst = 0;
    for (unsigned f = 1; f <= frames; f++) {
        const double a = f * 0.05;
        double tri[3][2];
        for (int i = 0; i < 3; i++) {   // the triangle turned about the centre
            const double cx = 640, cy = 400, x = TRI[i][0] - cx, y = TRI[i][1] - cy;
            tri[i][0] = cx + x * cos(a) - y * sin(a);
            tri[i][1] = cy + x * sin(a) + y * cos(a);
        }
        const uint64_t f0 = nowUs();
        if (!draw(s, tri, NULL, NULL) || present(s->target, f) < 0) {
            fail("frame %u: %s", f, why(nil));
            return;
        }
        worst = MAX(worst, nowUs() - f0);
    }
    const uint64_t us = nowUs() - t0;
    say("%u frames drawn and presented in %.2f s: %.1f fps, slowest frame %.1f ms", frames, us / 1e6, frames / (us / 1e6), worst / 1e3);
}

// ---- v: a view the app refuses (gp40) ----

// The count of objects that failed in the app, from the bundle's report, and the last one's reason (empty where none).
static unsigned long long objectFailures(char *last, size_t size) {
    char text[4096];
    report(text, sizeof text);
    const char *at = strstr(text, " objects failed in the app");
    unsigned long long n = 0;
    if (at) {
        const char *digits = at;
        while (digits > text && digits[-1] >= '0' && digits[-1] <= '9') digits--;
        n = strtoull(digits, NULL, 10);
    }
    const char *reason = at ? strstr(at, ", last: ") : NULL;
    if (last && size) snprintf(last, size, "%.*s", reason ? (int)strcspn(reason + 8, "\n") : 0, reason ? reason + 8 : "");
    return n;
}

static void testRefusedView(struct scene *s) {
    enum { SIDE = 16 };
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> parent = [s->device newTextureWithDescriptor:td];
    id<MTLBuffer> out = [s->device newBufferWithLength:SIDE * SIDE * 2 options:MTLResourceStorageModeShared];
    if (!parent || !out) {
        fail("refused view: a texture and a buffer: %s", why(nil));
        return;
    }
    memset(out.contents, 0x5a, out.length);
    const unsigned long long before = objectFailures(NULL, 0);
    long references = 0;
    MTLCommandBufferStatus status = MTLCommandBufferStatusNotEnqueued;
    char error[200] = "";
    __weak id<MTLTexture> released = nil;
    @autoreleasepool {
        id<MTLTexture> view = nil;
        // The count is the caller's once the call's own autoreleases are drained (a sanitizer build leaves the return value in
        // the pool, where ARC's handshake would have taken it back).
        @autoreleasepool { view = [parent newTextureViewWithPixelFormat:MTLPixelFormatR16Float]; }
        if (!view) {
            fail("refused view: nil (the guest refused it at once: %s)", why(nil));
            return;
        }
        references = CFGetRetainCount((__bridge CFTypeRef)view);
        released = view;
        id<MTLCommandBuffer> cb = [s->queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:view sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SIDE, SIDE, 1)
                     toBuffer:out destinationOffset:0 destinationBytesPerRow:SIDE * 2 destinationBytesPerImage:SIDE * SIDE * 2];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        status = cb.status;
        if (cb.error) snprintf(error, sizeof error, "%s", why(cb.error));
    }   // the view and its command buffer released: the app has no such object
    const bool drawn = draw(s, TRI, NULL, NULL);   // the session goes on: its round trip also brings the failures sent before it
    size_t untouched = 0;
    for (size_t i = 0; i < out.length; i++) untouched += ((const uint8_t *)out.contents)[i] == 0x5a;
    char last[300];
    const unsigned long long after = objectFailures(last, sizeof last);
    say("refused view: a view object (retain count %ld), its blit's command buffer status %lu%s%s, the buffer %s; %llu objects failed in "
        "the app since (last: %s); a draw after it %s; the view %s once released", references, (unsigned long)status, error[0] ? ": " : "",
        error, untouched == out.length ? "untouched" : "written", after - before, last, drawn ? "right" : "failed",
        released ? "still alive" : "freed");
    if (references != 1) fail("refused view: retain count %ld, expected 1 (the caller's own)", references);
    if (status != MTLCommandBufferStatusCompleted) fail("refused view: the blit's command buffer did not complete: %s", error);
    if (after - before < 2) fail("refused view: %llu objects failed in the app, expected the view and the blit", after - before);
    if (!strstr(last, "no such object")) fail("refused view: the last failure is not the blit's (%s)", last);
}

// ---- l, w: a CAMetalLayer's drawables ----

enum { LAYER_W = 320, LAYER_H = 200 };

// The triangle of frame f at the layer's size, turned about the centre; its centroid in *cx, *cy.
static void layerTriangle(unsigned f, double tri[3][2], double *cx, double *cy) {
    const double a = f * 0.3, scale = (double)LAYER_W / WIDTH;
    *cx = *cy = 0;
    for (int i = 0; i < 3; i++) {
        const double x = TRI[i][0] - WIDTH / 2.0, y = TRI[i][1] - HEIGHT / 2.0;
        tri[i][0] = (WIDTH / 2.0 + x * cos(a) - y * sin(a)) * scale;
        tri[i][1] = (HEIGHT / 2.0 + x * sin(a) + y * cos(a)) * scale;
        *cx += tri[i][0] / 3, *cy += tri[i][1] / 3;
    }
}

// The surface as IOSurface describes it: size, pixel format, planes and their rows, allocation.
static const char *surfaceText(IOSurfaceRef surface, char *text, size_t size) {
    const uint32_t f = IOSurfaceGetPixelFormat(surface);
    const size_t planes = IOSurfaceGetPlaneCount(surface);
    int n = snprintf(text, size, "surface %u: %zux%zu '%c%c%c%c', rows %zu, %zu bytes, %zu planes", IOSurfaceGetID(surface),
                     IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), (char)(f >> 24), (char)(f >> 16), (char)(f >> 8), (char)f,
                     IOSurfaceGetBytesPerRow(surface), IOSurfaceGetAllocSize(surface), planes);
    for (size_t p = 0; p < planes && n > 0 && (size_t)n < size; p++)
        n += snprintf(text + n, size - n, "%s plane %zu: %zux%zu, rows %zu, element %zux%zu of %zu bytes, at %zu", p ? ";" : ":", p,
                      IOSurfaceGetWidthOfPlane(surface, p), IOSurfaceGetHeightOfPlane(surface, p), IOSurfaceGetBytesPerRowOfPlane(surface, p),
                      IOSurfaceGetElementWidthOfPlane(surface, p), IOSurfaceGetElementHeightOfPlane(surface, p),
                      IOSurfaceGetBytesPerElementOfPlane(surface, p),
                      (size_t)((const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surface, p) - (const uint8_t *)IOSurfaceGetBaseAddress(surface)));
    return text;
}

// A surface the frontend imports as it is: one linear plane of BGRA rows.
static bool plainSurface(IOSurfaceRef surface) {
    return IOSurfaceGetPixelFormat(surface) == 'BGRA' && !IOSurfaceGetPlaneCount(surface);
}

// gp46: where a frame's time goes (layerFrame's parts, summed; worst of each), and the presentations CoreAnimation reported (the
// drawable's presented handler: the time from the commit to presentedTime, 0 for a frame never shown).
static struct {
    uint64_t frames, next_us, next_worst, encode_us, wait_us, wait_worst, check_us;
    _Atomic uint64_t presented, unshown, presented_us, presented_worst;
} gFrame;

// gp50 (task 13): a drawable's round trip, from its present to nextDrawable giving the same surface back. nextDrawable waits on
// CoreAnimation's image queue: QuartzCore in WindowServer tells this process an image is collectable once a later one is on the
// display (SkyLight releases a frame's present when the display says that swap was shown: DisplayableObject::did_display, which
// also calls the presented handlers, with presentedTime 0 for a frame never said shown). So the presented handler's arrival is the
// moment WindowServer let go of that frame (shown or not): present -> let go is WindowServer's share, let go -> given back this
// process's. Not so with a CARenderer of this process (-t R): its image queue gives the drawable back without the handler, which comes
// in batches up to seconds later; the third line counts handlers that came after their drawable was back, and how much later. present: a completed handler added after presentDrawable's (the frontend presents in its own completed handler, the
// first; Metal on a Mac presents at scheduling, a little earlier). Kept per frame in a ring (a drawable comes back a few frames on).
enum { TRIP_RING = 64, TRIP_SURFACES = 8 };
static struct trip {
    _Atomic uint32_t frame;          // the frame this slot holds (0: none)
    uint32_t surface;                // its drawable's IOSurface id
    _Atomic uint64_t present_us, release_us, given_us;   // given: nextDrawable gave the surface back before the handler came
} gTrip[TRIP_RING];
static struct {
    uint32_t surface[TRIP_SURFACES], frame[TRIP_SURFACES];   // each surface's last frame
    uint64_t took[7];                // nextDrawable's times: <2, 2-20, 20-40, 40-70, 70-100, 100-150, >=150 ms
    uint64_t back, back_us, back_worst, later;                 // given back: after its present, frames later
    uint64_t before, during, after_us, after_worst;            // the handler had come before nextDrawable was asked, while it
                                                               // waited; from the handler to the drawable given (the latter)
    // the presented handlers, counted where they run (any thread): after the present, and those after the drawable came back
    _Atomic uint64_t released, release_us, release_worst, late, late_us, late_worst;
    uint64_t use[3];                 // the surface's use count when nextDrawable gave it: 0, 1, 2 or more
} gTrips;
static void atomicMax(_Atomic uint64_t *at, uint64_t v) {
    uint64_t was = *at;
    while (v > was && !atomic_compare_exchange_weak(at, &was, v)) {}
}
static void tripTook(uint64_t us) {
    static const uint64_t edge[6] = {2000, 20000, 40000, 70000, 100000, 150000};
    unsigned i = 0;
    while (i < 6 && us >= edge[i]) i++;
    gTrips.took[i]++;
}
// nextDrawable gave `surface` (asked at t0, given at t1) for frame f: where its last frame's round trip went.
static void tripBack(IOSurfaceRef surface, unsigned f, uint64_t t0, uint64_t t1) {
    tripTook(t1 - t0);
    const uint32_t id = IOSurfaceGetID(surface);
    const int use = IOSurfaceGetUseCount(surface);
    gTrips.use[use <= 0 ? 0 : use == 1 ? 1 : 2]++;
    for (unsigned i = 0; i < TRIP_SURFACES; i++) {
        if (gTrips.surface[i] != id || !gTrips.frame[i]) continue;
        const uint32_t pf = gTrips.frame[i];
        struct trip *r = &gTrip[pf % TRIP_RING];
        const uint64_t present = r->present_us;
        if (r->frame != pf || !present || f <= pf) return;
        const uint64_t back = t1 > present ? t1 - present : 0;
        gTrips.back++, gTrips.back_us += back, gTrips.later += f - pf;
        gTrips.back_worst = MAX(gTrips.back_worst, back);
        uint64_t release = 0;
        if (!atomic_compare_exchange_strong(&r->release_us, &release, 0)) {   // the handler has come (release its time)
            if (release <= t0) {
                gTrips.before++;
            } else {
                gTrips.during++;
                gTrips.after_us += t1 - release;
                gTrips.after_worst = MAX(gTrips.after_worst, t1 - release);
            }
        } else {
            r->given_us = t1;   // the handler, when it comes, counts itself late
            // it may have come between the two, seeing no given_us: then it is counted here (the exchange: by one side only)
            release = r->release_us;
            uint64_t given = t1;
            if (release && atomic_compare_exchange_strong(&r->given_us, &given, 0)) {
                if (release > t1) {
                    gTrips.late++, gTrips.late_us += release - t1;
                    atomicMax(&gTrips.late_worst, release - t1);
                } else if (release <= t0) {
                    gTrips.before++;
                } else {
                    gTrips.during++;
                    gTrips.after_us += t1 - release;
                    gTrips.after_worst = MAX(gTrips.after_worst, t1 - release);
                }
            }
        }
        return;
    }
}
// The presented handler of frame f's drawable (any thread): WindowServer let go of the frame now.
static void tripReleased(struct trip *r, unsigned f) {
    if (r->frame != f) return;
    const uint64_t now = nowUs(), present = r->present_us;
    r->release_us = now;
    if (present) {
        const uint64_t held = now > present ? now - present : 0;
        gTrips.released++, gTrips.release_us += held;
        atomicMax(&gTrips.release_worst, held);
    }
    uint64_t given = r->given_us;   // nextDrawable gave the surface back already: this handler came that much later
    if (given && atomic_compare_exchange_strong(&r->given_us, &given, 0)) {
        const uint64_t late = now > given ? now - given : 0;
        gTrips.late++, gTrips.late_us += late;
        atomicMax(&gTrips.late_worst, late);
    }
}
// Frame f presents `surface`: its slot, and the surface's last frame.
static struct trip *tripPresenting(IOSurfaceRef surface, unsigned f) {
    const uint32_t id = IOSurfaceGetID(surface);
    struct trip *r = &gTrip[f % TRIP_RING];
    r->frame = 0;
    r->present_us = 0, r->release_us = 0, r->given_us = 0;
    r->surface = id;
    r->frame = f;
    unsigned slot = TRIP_SURFACES;
    for (unsigned i = 0; i < TRIP_SURFACES && slot == TRIP_SURFACES; i++)
        if (gTrips.surface[i] == id || !gTrips.frame[i]) slot = i;
    if (slot == TRIP_SURFACES) slot = f % TRIP_SURFACES;   // more surfaces than kept: the oldest one's place, roughly
    gTrips.surface[slot] = id, gTrips.frame[slot] = f;
    return r;
}
static void tripLines(const char *name) {
    say("%s: nextDrawable took under 2 ms %llu times, 2-20 ms %llu, 20-40 ms %llu, 40-70 ms %llu, 70-100 ms %llu, 100-150 ms %llu, "
        "150 ms or more %llu", name, (unsigned long long)gTrips.took[0], (unsigned long long)gTrips.took[1], (unsigned long long)gTrips.took[2],
        (unsigned long long)gTrips.took[3], (unsigned long long)gTrips.took[4], (unsigned long long)gTrips.took[5],
        (unsigned long long)gTrips.took[6]);
    if (!gTrips.back) return;
    const double n = (double)gTrips.back, r = gTrips.released ? (double)gTrips.released : 1;
    say("%s: a drawable came back %.1f ms after its present (worst %.1f), %.2f frames later; WindowServer let go of it (its presented "
        "handler) %.1f ms after its present (worst %.1f, %llu handlers)", name, gTrips.back_us / 1e3 / n, gTrips.back_worst / 1e3,
        gTrips.later / n, gTrips.release_us / 1e3 / r, gTrips.release_worst / 1e3, (unsigned long long)gTrips.released);
    say("%s: of %llu drawables given back, the handler had come before nextDrawable was asked %llu, while it waited %llu (given %.1f ms "
        "after the handler, worst %.1f), after it gave the drawable %llu (%.1f ms after, worst %.1f); the surface's use count then 0 in "
        "%llu, 1 in %llu, 2 or more in %llu", name, (unsigned long long)gTrips.back, (unsigned long long)gTrips.before,
        (unsigned long long)gTrips.during, gTrips.during ? gTrips.after_us / 1e3 / gTrips.during : 0.0, gTrips.after_worst / 1e3,
        (unsigned long long)gTrips.late, gTrips.late ? gTrips.late_us / 1e3 / gTrips.late : 0.0, gTrips.late_worst / 1e3,
        (unsigned long long)gTrips.use[0], (unsigned long long)gTrips.use[1], (unsigned long long)gTrips.use[2]);
}

// One frame into the layer's next drawable: cleared, the triangle drawn, presented where `show`, and after the command buffer its
// surface read by the CPU at a corner and at the triangle's centroid. False on a failure (reported).
static bool layerFrame(struct scene *s, CAMetalLayer *layer, unsigned f, bool show) {
    const uint64_t t0 = nowUs();
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    const uint64_t t1 = nowUs();
    gFrame.next_us += t1 - t0;
    gFrame.next_worst = MAX(gFrame.next_worst, t1 - t0);
    if (!drawable) {
        fail("layer frame %u: nextDrawable gave nil", f);
        return false;
    }
    id<MTLTexture> t = drawable.texture;
    IOSurfaceRef surface = t.iosurface;
    if (!surface || t.width != LAYER_W || t.height != LAYER_H) {
        fail("layer frame %u: the drawable's texture is %lux%lu%s", f, (unsigned long)t.width, (unsigned long)t.height,
             surface ? "" : ", no IOSurface");
        return false;
    }
    if (!plainSurface(surface)) {
        char text[600];
        say("layer frame %u: the drawable's %s", f, surfaceText(surface, text, sizeof text));
        fail("layer frame %u: the drawable's surface is not a plain 'BGRA' one, which the bridge cannot draw", f);
        return false;
    }
    if (show) tripBack(surface, f, t0, t1);   // gp50
    double tri[3][2], cx, cy;
    layerTriangle(f, tri, &cx, &cy);
    float positions[3][2];
    for (int i = 0; i < 3; i++) positions[i][0] = (float)(tri[i][0] / (LAYER_W / 2.0) - 1.0), positions[i][1] = (float)(1.0 - tri[i][1] / (LAYER_H / 2.0));
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = t;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = CLEAR;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:s->render];
    [e setViewport:(MTLViewport){0, 0, LAYER_W, LAYER_H, 0, 1}];
    [e setVertexBytes:positions length:sizeof positions atIndex:0];
    [e setFragmentBytes:COLOR length:sizeof COLOR atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    if (show) {
        const CFTimeInterval committed = CACurrentMediaTime();
        struct trip *trip = tripPresenting(surface, f);   // gp50
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            tripReleased(trip, f);   // gp50
            const CFTimeInterval at = shown.presentedTime;
            if (at <= 0) {
                gFrame.unshown++;
                return;
            }
            const uint64_t us = at > committed ? (uint64_t)((at - committed) * 1e6) : 0;
            gFrame.presented++;
            gFrame.presented_us += us;
            uint64_t worst = gFrame.presented_worst;
            while (us > worst && !atomic_compare_exchange_weak(&gFrame.presented_worst, &worst, us)) {}
        }];
        [cb presentDrawable:drawable];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {   // after presentDrawable's (gp50)
            (void)done;
            if (trip->frame == f) trip->present_us = nowUs();
        }];
    }
    [cb commit];
    const uint64_t t2 = nowUs();
    [cb waitUntilCompleted];
    const uint64_t t3 = nowUs();
    gFrame.encode_us += t2 - t1;
    gFrame.wait_us += t3 - t2;
    gFrame.wait_worst = MAX(gFrame.wait_worst, t3 - t2);
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fail("layer frame %u: status %lu, %s", f, (unsigned long)cb.status, why(cb.error));
        return false;
    }
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    const size_t row = IOSurfaceGetBytesPerRow(surface);
    uint8_t corner[4], centre[4];
    memcpy(corner, base + 2 * row + 2 * 4, 4);
    memcpy(centre, base + (size_t)cy * row + (size_t)cx * 4, 4);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    int off = 0;
    for (int c = 0; c < 4; c++) off = MAX(off, MAX(abs(corner[c] - CLEAR_BGRA[c]), abs(centre[c] - COLOR_BGRA[c])));
    if (off > 1) {
        char text[600];
        say("layer frame %u: the drawable's %s", f, surfaceText(surface, text, sizeof text));
        fail("layer frame %u: the surface holds B%u G%u R%u A%u at the corner and B%u G%u R%u A%u at the triangle's centroid (%.0f, %.0f), "
             "expected the clear colour and the triangle's", f, corner[0], corner[1], corner[2], corner[3], centre[0], centre[1],
             centre[2], centre[3], cx, cy);
        return false;
    }
    gFrame.check_us += nowUs() - t3;
    gFrame.frames++;
    return true;
}

// framebufferOnly off: a drawable then is a plain surface ('BGRA', rows of pixels), the kind the bridge imports.
static CAMetalLayer *newLayer(struct scene *s, bool framebufferOnly) {
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = s->device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = framebufferOnly;
    layer.contentsScale = 1;
    layer.drawableSize = CGSizeMake(LAYER_W, LAYER_H);
    if (layer.device != s->device) fail("CAMetalLayer: took the device %s instead", layer.device.name.UTF8String);
    return layer.device == s->device ? layer : nil;
}

static void testLayer(struct scene *s) {
    @autoreleasepool {   // what an app that leaves framebufferOnly gets: named, not drawn
        CAMetalLayer *apps = newLayer(s, true);
        id<CAMetalDrawable> drawable = apps.nextDrawable;
        IOSurfaceRef surface = drawable.texture.iosurface;
        char text[600];
        if (surface)
            say("layer left framebufferOnly, as apps leave it: a %s %s", plainSurface(surface) ? "plain" : "NOT plain (the bridge cannot draw it)",
                surfaceText(surface, text, sizeof text));
        else
            say("layer left framebufferOnly, as apps leave it: %s", drawable ? "a drawable without an IOSurface" : "no drawable");
    }
    CAMetalLayer *layer = newLayer(s, false);
    if (!layer) return;
    const uint64_t t0 = nowUs();
    for (unsigned f = 1; f <= 3; f++)
        if (!layerFrame(s, layer, f, false)) return;
    say("layer: 3 drawables of %dx%d drawn on the device, each surface right as the CPU reads it (%.1f ms)", LAYER_W, LAYER_H,
        (nowUs() - t0) / 1e3);
}

// The events that came, then one frame presented in the window.
static bool windowFrame(struct scene *s, CAMetalLayer *layer, unsigned f) {
    for (NSEvent *event; (event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:nil inMode:NSDefaultRunLoopMode dequeue:YES]);)
        [NSApp sendEvent:event];
    return layerFrame(s, layer, f, true);
}

// gp46, -t w with -d SECONDS: frames for that long instead of FRAMES; -r RATE: the pace (default 30 a second, 0 none). Then where each
// frame's time went: the wait in nextDrawable (CoreAnimation hands a drawable back once WindowServer has let go of it), encoding and
// the commit, the wait for the command buffer (the app's run and write-back, the guest's surface updated), the CPU's check of the
// surface, and the rest (events, pacing); the app's split of the command buffers; and the presentations CoreAnimation reported.
// gp46's window loop and its lines (prefix "window" or "renderer"): FRAMES frames, or for SECONDS; RATE a second (0: as fast as they go).
// `window` pumps AppKit's events before each frame; without it (the CARenderer loop) the run loop turns once.
static void frameLoop(struct scene *s, CAMetalLayer *layer, const char *name, bool window, unsigned frames, unsigned seconds, unsigned rate) {
    char split[600];
    if (splitSince) splitSince(split, sizeof split);   // from here on
    memset(&gFrame, 0, sizeof gFrame);
    memset(&gTrips, 0, sizeof gTrips);   // gp50
    for (unsigned i = 0; i < TRIP_RING; i++) gTrip[i].frame = 0;
    const uint64_t t0 = nowUs();
    unsigned drawn = 0;
    // Each frame in an autorelease pool of its own, as an app's run loop drains one each turn (the drawable and its texture go
    // then); AVF_METAL_PROBE_FRAME_POOL=0 leaves them to the end, as the probe did before gp46.
    const char *poolSetting = getenv("AVF_METAL_PROBE_FRAME_POOL");
    const bool framePool = !poolSetting || strcmp(poolSetting, "0");
    for (unsigned f = 1; seconds ? nowUs() - t0 < (uint64_t)seconds * 1000000u : f <= frames; f++) {
        bool ok;
        if (framePool) {
            @autoreleasepool {
                if (!window) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
                ok = window ? windowFrame(s, layer, f) : layerFrame(s, layer, f, true);
            }
        } else {
            if (!window) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
            ok = window ? windowFrame(s, layer, f) : layerFrame(s, layer, f, true);
        }
        if (!ok) break;
        drawn++;
        if (!rate) continue;
        const uint64_t due = t0 + (uint64_t)f * 1000000u / rate;
        const uint64_t now = nowUs();
        if (now < due) usleep((useconds_t)(due - now));
    }
    const uint64_t us = nowUs() - t0;
    say("%s: %u frames drawn, presented and right in their surfaces in %.1f s (%.1f fps)", name, drawn, us / 1e6, drawn / (us / 1e6));
    if (gFrame.frames) {
        const double n = (double)gFrame.frames;
        const double rest = (us - gFrame.next_us - gFrame.encode_us - gFrame.wait_us - gFrame.check_us) / 1e3 / n;
        say("%s: each frame %.1f ms: nextDrawable %.1f ms (worst %.1f), encode and commit %.1f ms, until completed %.1f ms (worst %.1f), "
            "surface check %.2f ms, the rest (events, pacing) %.1f ms", name, us / 1e3 / n, gFrame.next_us / 1e3 / n, gFrame.next_worst / 1e3,
            gFrame.encode_us / 1e3 / n, gFrame.wait_us / 1e3 / n, gFrame.wait_worst / 1e3, gFrame.check_us / 1e3 / n, rest);
        tripLines(name);   // gp50
    }
    if (splitSince && splitSince(split, sizeof split)) say("%s: the app: %s", name, split);
}
static void presentedLine(const char *name) {
    usleep(200000);   // the last presentations' handlers
    const uint64_t shown = gFrame.presented;
    say("%s: CoreAnimation presented %llu of the frames, %.1f ms after the commit on average (worst %.1f ms), %llu never shown", name,
        (unsigned long long)shown, shown ? gFrame.presented_us / 1e3 / shown : 0.0, gFrame.presented_worst / 1e3,
        (unsigned long long)gFrame.unshown);
}
static const char *pooledText(CAMetalLayer *layer, char *out, size_t size) {
    snprintf(out, size, "%s%s; %lu drawables",
             getenv("AVF_METAL_PROBE_FRAME_POOL") && !strcmp(getenv("AVF_METAL_PROBE_FRAME_POOL"), "0") ? ", no autorelease pool a frame" : "",
             layer.displaySyncEnabled ? "" : ", display sync off", (unsigned long)layer.maximumDrawableCount);
    return out;
}

static void testWindow(struct scene *s, unsigned frames, unsigned seconds, unsigned rate) {
    CAMetalLayer *layer = newLayer(s, false);
    if (!layer) return;
    // gp46: AVF_METAL_PROBE_DISPLAY_SYNC=0 presents without waiting for the display's refresh (displaySyncEnabled NO), which tells a
    // wait paced by the display from one for WindowServer to give a drawable back
    const char *sync = getenv("AVF_METAL_PROBE_DISPLAY_SYNC");
    if (sync && !strcmp(sync, "0")) layer.displaySyncEnabled = NO;
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(160, 160, LAYER_W, LAYER_H) styleMask:NSWindowStyleMaskTitled
                                                     backing:NSBackingStoreBuffered defer:NO];
    window.title = @"avf-metal-probe";
    window.releasedWhenClosed = NO;
    NSView *view = window.contentView;
    view.layer = layer;   // layer-hosting: the layer first, then wantsLayer
    view.wantsLayer = YES;
    [NSApp finishLaunching];
    [window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    const NSRect frame = window.frame, content = [window contentRectForFrameRect:frame];
    const CGFloat screen = NSMaxY(NSScreen.screens.firstObject.frame);
    char pace[48];
    if (rate) snprintf(pace, sizeof pace, "at %u a second", rate);
    else snprintf(pace, sizeof pace, "as fast as they go");
    char pooled[96];
    pooledText(layer, pooled, sizeof pooled);
    if (seconds)
        say("window: its content %dx%d at (%.0f, %.0f) from the screen's top left, frames for %u s %s%s", LAYER_W, LAYER_H,
            content.origin.x, screen - NSMaxY(content), seconds, pace, pooled);
    else
        say("window: its content %dx%d at (%.0f, %.0f) from the screen's top left, %u frames %s%s", LAYER_W, LAYER_H,
            content.origin.x, screen - NSMaxY(content), frames, pace, pooled);
    frameLoop(s, layer, "window", true, frames, seconds, rate);
    // gp50: whether WindowServer had the window on screen (a window it does not show lets its images go at once, never shown)
    const NSWindowOcclusionState occlusion = window.occlusionState;
    say("window: on screen %s (AppKit's occlusion state %#lx, %s, on the active space %s)",
        occlusion & NSWindowOcclusionStateVisible ? "yes" : "no", (unsigned long)occlusion, NSApp.active ? "the app active" : "the app not active",
        window.onActiveSpace ? "yes" : "no");
    presentedLine("window");
    [window orderOut:nil];
}

// gp50 (task 13), R: the window test's loop with a CARenderer standing in for WindowServer. The same layer, drawables and frames as
// -t w, but the layer is the sublayer of a CARenderer's tree on the same device, which a thread of this process renders
// AVF_METAL_PROBE_RENDER_HZ times a second (default 30, the guest display's VBL): beginFrameAtTime, render, endFrame, then a command
// buffer after CA's waited for, as WindowServer's QuartzCore composites a frame. CoreAnimation's own image queue sits between them:
// the layer's images, what the renderer takes of them, and when it lets them go (its update's end, did_display with no time, which
// calls the presented handlers), so the round-trip lines say what that queue costs with the bridge on both sides, without SkyLight
// and the display. With -m, on this machine's own Metal device for comparison.
static struct {
    CARenderer *renderer;
    id<MTLCommandQueue> queue;
    unsigned hz;
    _Atomic bool stop;
    _Atomic uint64_t frames, render_us, render_worst, late;
} gRender;
static void *rendererThread(void *unused) {
    (void)unused;
    const uint64_t period = 1000000u / gRender.hz, start = nowUs();
    for (uint64_t k = 1; !gRender.stop; k++) {
        @autoreleasepool {
            const uint64_t t0 = nowUs();
            [gRender.renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
            [gRender.renderer addUpdateRect:gRender.renderer.bounds];
            [gRender.renderer render];
            [gRender.renderer endFrame];
            id<MTLCommandBuffer> after = [gRender.queue commandBuffer];   // CA committed its work to this queue: after it, done after it
            [after commit];
            [after waitUntilCompleted];
            const uint64_t took = nowUs() - t0;
            gRender.frames++, gRender.render_us += took;
            if (took > gRender.render_worst) gRender.render_worst = took;
            const uint64_t due = start + k * period, now = nowUs();
            if (now < due) usleep((useconds_t)(due - now));
            else if (now > due + period) gRender.late++, k = (now - start) / period;
        }
    }
    return NULL;
}
static void testRendererLoop(struct scene *s, unsigned frames, unsigned seconds, unsigned rate) {
    CAMetalLayer *layer = newLayer(s, false);
    if (!layer) return;
    const char *sync = getenv("AVF_METAL_PROBE_DISPLAY_SYNC");
    if (sync && !strcmp(sync, "0")) layer.displaySyncEnabled = NO;
    const char *hz = getenv("AVF_METAL_PROBE_RENDER_HZ");
    gRender.hz = hz && atoi(hz) > 0 ? (unsigned)atoi(hz) : 30;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:LAYER_W
                                                                                height:LAYER_H mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [s->device newTextureWithDescriptor:d];
    gRender.queue = [s->device newCommandQueue];
    gRender.renderer = target && gRender.queue ?
        [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue : gRender.queue}] : nil;
    if (!gRender.renderer) {
        fail("renderer: no CARenderer on the device (%s)", why(nil));
        return;
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, LAYER_W, LAYER_H);
    layer.frame = root.bounds;
    [root addSublayer:layer];
    gRender.renderer.layer = root;
    gRender.renderer.bounds = root.bounds;
    [CATransaction commit];
    [CATransaction flush];
    char pace[48], pooled[96];
    if (rate) snprintf(pace, sizeof pace, "at %u a second", rate);
    else snprintf(pace, sizeof pace, "as fast as they go");
    pooledText(layer, pooled, sizeof pooled);
    say("renderer: a CARenderer on the device composites the layer %u times a second, as WindowServer would; frames %s%s", gRender.hz,
        pace, pooled);
    gRender.stop = false, gRender.frames = gRender.render_us = gRender.render_worst = gRender.late = 0;
    pthread_t thread;
    if (pthread_create(&thread, NULL, rendererThread, NULL)) {
        fail("renderer: no thread");
        return;
    }
    usleep(100000);   // a few frames of the tree before the first image
    const uint64_t before = gRender.frames, beforeUs = gRender.render_us;
    frameLoop(s, layer, "renderer", false, frames, seconds, rate);
    const uint64_t rendered = gRender.frames - before;
    gRender.stop = true;
    pthread_join(thread, NULL);
    say("renderer: %llu frames composited meanwhile, %.1f ms each (worst %.1f), %llu periods missed",
        (unsigned long long)rendered, rendered ? (gRender.render_us - beforeUs) / 1e3 / rendered : 0.0, gRender.render_worst / 1e3,
        (unsigned long long)gRender.late);
    presentedLine("renderer");
    gRender.renderer = nil, gRender.queue = nil;
}

// ---- x: extended range (WS1 part 8) ----

enum { XR_W = 64, XR_H = 32 };
static const MTLClearColor XR_CLEAR = {-0.5, 0.25, 1.25, 0.25};   // BGR10_XR has no alpha
static const float XR_COLOR[4] = {1.0f, -0.75f, 0.5f, 0.5f};

// Metal's code for an XR value: round(v * 510 + 384), clamped (this Mac's Metal stores BGR10_XR so).
static uint32_t xrQ(double v) {
    const double q = v * 510 + 384;
    return q <= 0 ? 0 : q >= 1023 ? 1023 : (uint32_t)lrint(q);
}
// How far BGR10_XR texel (x, y) of a readback is from (r, g, b), in codes; 1024 when its top two bits are not `top` (BGR10_XR's 3,
// RGB10A8_2P_XR10's colour word's 0).
static int xrOffTop(const uint8_t *pixels, int x, int y, double r, double g, double b, uint32_t q[3], uint32_t top) {
    uint32_t w;
    memcpy(&w, pixels + ((size_t)y * XR_W + x) * 4, sizeof w);
    q[0] = w >> 20 & 1023, q[1] = w >> 10 & 1023, q[2] = w & 1023;
    const int d = MAX(abs((int)q[0] - (int)xrQ(r)), MAX(abs((int)q[1] - (int)xrQ(g)), abs((int)q[2] - (int)xrQ(b))));
    return w >> 30 != top ? 1024 : d;
}
static int xrOff(const uint8_t *pixels, int x, int y, double r, double g, double b, uint32_t q[3]) {
    return xrOffTop(pixels, x, y, r, g, b, q, 3);
}

// RGB10A8_2P_XR10 (550; not in the public headers): the pipeline, clear, triangle and getBytes of step 1. Metal's getBytes gives only
// the colour plane, 4 bytes a texel (measured on this Mac's Metal). The text of the result, or NULL with the failure reported.
static NSString *xrPlanes(struct scene *s) {
    const MTLPixelFormat planes = (MTLPixelFormat)550;
    NSError *error = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = s->vertex;
    d.fragmentFunction = s->fragment;
    d.colorAttachments[0].pixelFormat = planes;
    id<MTLRenderPipelineState> pipeline = [s->device newRenderPipelineStateWithDescriptor:d error:&error];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:planes width:XR_W height:XR_H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [s->device newTextureWithDescriptor:td];
    if (!pipeline || !t) {
        fail("extended range: an RGB10A8_2P_XR10 pipeline and texture: %s", why(error));
        return nil;
    }
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = t;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = XR_CLEAR;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    const float positions[3][2] = {{-1 - 2.0f / XR_W, 1 + 2.0f / XR_H}, {1, 1 + 2.0f / XR_H}, {-1 - 2.0f / XR_W, -1}};
    [e setRenderPipelineState:pipeline];
    [e setViewport:(MTLViewport){0, 0, XR_W, XR_H, 0, 1}];
    [e setVertexBytes:positions length:sizeof positions atIndex:0];
    [e setFragmentBytes:XR_COLOR length:sizeof XR_COLOR atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fail("extended range: RGB10A8_2P_XR10 render: status %lu, %s", (unsigned long)cb.status, why(cb.error));
        return nil;
    }
    uint8_t pixels[XR_W * XR_H * 4];
    [t getBytes:pixels bytesPerRow:XR_W * 4 fromRegion:MTLRegionMake2D(0, 0, XR_W, XR_H) mipmapLevel:0];
    uint32_t in[3], out[3];
    const int offIn = xrOffTop(pixels, 1, 1, XR_COLOR[0], XR_COLOR[1], XR_COLOR[2], in, 0);
    const int offOut = xrOffTop(pixels, XR_W - 2, XR_H - 2, XR_CLEAR.red, XR_CLEAR.green, XR_CLEAR.blue, out, 0);
    if (offIn > 1 || offOut > 1)
        fail("extended range: RGB10A8_2P_XR10 triangle R%u G%u B%u, clear R%u G%u B%u (expected %u %u %u and %u %u %u), top bits %s",
             in[0], in[1], in[2], out[0], out[1], out[2], xrQ(XR_COLOR[0]), xrQ(XR_COLOR[1]), xrQ(XR_COLOR[2]), xrQ(XR_CLEAR.red),
             xrQ(XR_CLEAR.green), xrQ(XR_CLEAR.blue), offIn > 1000 || offOut > 1000 ? "not clear" : "clear");
    uint64_t hash = 0;
    const uint64_t here = ug_fnv1a64(UG_FNV_BASIS, pixels, sizeof pixels);
    const bool hashed = textureHash(t, &hash);
    if (hashed && hash != here) fail("extended range: RGB10A8_2P_XR10 hash %016" PRIx64 ", the readback's %016" PRIx64, hash, here);
    return [NSString stringWithFormat:@"RGB10A8_2P_XR10: triangle R%u G%u B%u, clear R%u G%u B%u (codes off by %d/%d, top bits clear), "
                                      "hash %s", in[0], in[1], in[2], out[0], out[1], out[2], offIn, offOut,
                                      !hashed ? "not taken" : hash == here ? "matches" : "differs"];
}

static void testExtendedRange(struct scene *s) {
    NSError *error = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = s->vertex;
    d.fragmentFunction = s->fragment;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGR10_XR;
    id<MTLRenderPipelineState> pipeline = [s->device newRenderPipelineStateWithDescriptor:d error:&error];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10_XR width:XR_W height:XR_H
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [s->device newTextureWithDescriptor:td];
    if (!pipeline || !t) {
        fail("extended range: a BGR10_XR pipeline and texture: %s", why(error));
        return;
    }
    // 1: clear and triangle (pixels (-1, -1), (XR_W, -1), (-1, XR_H): pixel (1, 1) inside, (XR_W - 2, XR_H - 2) outside)
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = t;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = XR_CLEAR;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    const float positions[3][2] = {{-1 - 2.0f / XR_W, 1 + 2.0f / XR_H}, {1, 1 + 2.0f / XR_H}, {-1 - 2.0f / XR_W, -1}};
    [e setRenderPipelineState:pipeline];
    [e setViewport:(MTLViewport){0, 0, XR_W, XR_H, 0, 1}];
    [e setVertexBytes:positions length:sizeof positions atIndex:0];
    [e setFragmentBytes:XR_COLOR length:sizeof XR_COLOR atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fail("extended range: render: status %lu, %s", (unsigned long)cb.status, why(cb.error));
        return;
    }
    uint8_t pixels[XR_W * XR_H * 4];
    [t getBytes:pixels bytesPerRow:XR_W * 4 fromRegion:MTLRegionMake2D(0, 0, XR_W, XR_H) mipmapLevel:0];
    uint32_t in[3], out[3];
    const int offIn = xrOff(pixels, 1, 1, XR_COLOR[0], XR_COLOR[1], XR_COLOR[2], in);
    const int offOut = xrOff(pixels, XR_W - 2, XR_H - 2, XR_CLEAR.red, XR_CLEAR.green, XR_CLEAR.blue, out);
    if (offIn > 1 || offOut > 1)
        fail("extended range: triangle R%u G%u B%u (expected %u %u %u), clear R%u G%u B%u (expected %u %u %u), top bits %s", in[0], in[1],
             in[2], xrQ(XR_COLOR[0]), xrQ(XR_COLOR[1]), xrQ(XR_COLOR[2]), out[0], out[1], out[2], xrQ(XR_CLEAR.red), xrQ(XR_CLEAR.green),
             xrQ(XR_CLEAR.blue), offIn > 1000 || offOut > 1000 ? "not set" : "set");
    // 2: the bundle's hash is of Metal's bytes
    uint64_t hash = 0;
    const uint64_t here = ug_fnv1a64(UG_FNV_BASIS, pixels, sizeof pixels);
    if (!textureHash(t, &hash)) fail("extended range: hash: %s", why(nil));
    else if (hash != here) fail("extended range: hash %016" PRIx64 ", the readback's %016" PRIx64, hash, here);
    // 3: replaceRegion and getBytes in BGRA10_XR_sRGB
    MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA10_XR_sRGB width:16 height:8
                                                                              mipmapped:NO];
    rd.storageMode = MTLStorageModeShared;
    id<MTLTexture> r = [s->device newTextureWithDescriptor:rd];
    uint16_t mine[16 * 8 * 4], back[16 * 8 * 4] = {0};
    for (int i = 0; i < 16 * 8 * 4; i++) mine[i] = (uint16_t)(((i * 37 + (i >> 6) * 101) % 1024) << 6);
    [r replaceRegion:MTLRegionMake2D(0, 0, 16, 8) mipmapLevel:0 withBytes:mine bytesPerRow:16 * 8];
    [r getBytes:back bytesPerRow:16 * 8 fromRegion:MTLRegionMake2D(0, 0, 16, 8) mipmapLevel:0];
    const bool same = r && !memcmp(mine, back, sizeof mine);
    if (!same) fail("extended range: BGRA10_XR_sRGB getBytes did not give back what replaceRegion wrote");
    // 4: a blit from a buffer into it would need converting on the GPU: its command buffer fails, saying why
    id<MTLBuffer> b = [s->device newBufferWithLength:sizeof pixels options:MTLResourceStorageModeShared];
    cb = [s->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:XR_W * 4 sourceBytesPerImage:sizeof pixels sourceSize:MTLSizeMake(XR_W, XR_H, 1)
               toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    NSString *reason = cb.error.localizedDescription ?: @"";
    const bool refused = cb.status == MTLCommandBufferStatusError && [reason containsString:@"extended range"];
    if (!refused) fail("extended range: the blit from a buffer: status %lu, %s", (unsigned long)cb.status, why(cb.error));
    say("extended range: BGR10_XR %dx%d: triangle R%u G%u B%u, clear R%u G%u B%u (codes off by %d/%d), hash %s; BGRA10_XR_sRGB "
        "replaceRegion/getBytes %s; blit from a buffer %s", XR_W, XR_H, in[0], in[1], in[2], out[0], out[1], out[2], offIn, offOut,
        hash == here ? "matches" : "differs", same ? "exact" : "differ", refused ? "refused with the reason" : "not refused");
    // 5: the two-plane format with alpha (WS1 part 10)
    NSString *planes = xrPlanes(s);
    if (planes) say("extended range: %s", planes.UTF8String);
}

// ---- e, E: a CAMetalLayer's extended-range drawables (gp42) ----
// WeatherUI's quad views ask a CAMetalLayer for BGR10_XR_sRGB (555) or BGRA10_XR_sRGB (553), and CAMetalLayer's setPixelFormat: raises
// CAMetalLayerInvalid unless the device answers supportsExtendedXR10Formats YES (gp41). Such a layer's drawables are textures over
// IOSurfaces in Metal's XR layouts ('w30r', 4 bytes a texel; 'w40a', 8), which the app holds as RGBA16Float stand-ins and converts
// (ddgpu.c, "extended range over a buffer"). Colours: the clear is inside 0-1, the triangle outside (red over 1, blue below 0); in
// sRGB they are test w's, so on screen the window looks like test w's: blue-grey (51, 102, 153) and orange-yellow (255, 204, 0, red
// clipped at 1).

struct xrLayerFormat { MTLPixelFormat format; const char *name; uint32_t fourcc; size_t texel; };
static const struct xrLayerFormat XR_LAYERS[2] = {{MTLPixelFormatBGR10_XR_sRGB, "BGR10_XR_sRGB", 'w30r', 4},
                                                  {MTLPixelFormatBGRA10_XR_sRGB, "BGRA10_XR_sRGB", 'w40a', 8}};
// sRGB's curve and its inverse, extended to negative values by symmetry (as Metal encodes the sRGB twins).
static double xrSrgb(double l) {
    const double a = fabs(l);
    return copysign(a <= 0.0031308 ? a * 12.92 : 1.055 * pow(a, 1 / 2.4) - 0.055, l);
}
static double xrLinear(double v) {
    const double a = fabs(v);
    return copysign(a <= 0.04045 ? a / 12.92 : pow((a + 0.055) / 1.055, 2.4), v);
}
// The colours as a shader writes them (linear); their codes on this Mac's Metal: clear R486 G588 B690 A894, triangle R946 G792 B206
// A894 (gp42 measured both formats).
static void xrLayerColours(double clear[4], float color[4]) {
    clear[0] = xrLinear(0.2), clear[1] = xrLinear(0.4), clear[2] = xrLinear(0.6), clear[3] = 1;
    color[0] = 1.25f, color[1] = (float)xrLinear(0.8), color[2] = -0.1f, color[3] = 1;
}
// The codes Metal stores for linear (r, g, b, a) in an sRGB twin: R, G, B encoded with sRGB's curve, alpha as it is.
static void xrCodes(const double v[4], uint32_t q[4]) {
    for (int c = 0; c < 4; c++) q[c] = xrQ(c < 3 ? xrSrgb(v[c]) : v[c]);
}
// Texel (x, y) of an XR surface's bytes: R, G, B, A codes (A 894, i.e. 1, for BGR10_XR, which has none); false when its spare bits are
// not Metal's (BGR10_XR's top two set, BGRA10_XR's low six of each word clear).
static bool xrTexel(const uint8_t *base, size_t row, const struct xrLayerFormat *f, size_t x, size_t y, uint32_t q[4]) {
    const uint8_t *at = base + y * row + x * f->texel;
    if (f->texel == 4) {
        uint32_t w;
        memcpy(&w, at, sizeof w);
        q[0] = w >> 20 & 1023, q[1] = w >> 10 & 1023, q[2] = w & 1023, q[3] = xrQ(1);
        return w >> 30 == 3;
    }
    uint16_t w[4];
    memcpy(w, at, sizeof w);
    q[0] = w[2] >> 6, q[1] = w[1] >> 6, q[2] = w[0] >> 6, q[3] = w[3] >> 6;
    return !((w[0] | w[1] | w[2] | w[3]) & 63);
}
static int xrCodesOff(const uint32_t q[4], const uint32_t want[4]) {
    int off = 0;
    for (int c = 0; c < 4; c++) off = MAX(off, abs((int)q[c] - (int)want[c]));
    return off;
}
// A layer in the format on the device: setPixelFormat: must take it (gp41: it raised). nil on a failure (reported).
static CAMetalLayer *xrNewLayer(struct scene *s, const struct xrLayerFormat *f, bool framebufferOnly) {
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = s->device;
    @try {
        layer.pixelFormat = f->format;
    } @catch (NSException *exception) {
        fail("layer %s: setPixelFormat: raised %s: %s", f->name, exception.name.UTF8String, exception.reason.UTF8String);
        return nil;
    }
    if (layer.device != s->device || layer.pixelFormat != f->format) {
        fail("layer %s: it took device %s and format %lu", f->name, layer.device.name.UTF8String, (unsigned long)layer.pixelFormat);
        return nil;
    }
    layer.framebufferOnly = framebufferOnly;
    layer.contentsScale = 1;
    layer.drawableSize = CGSizeMake(LAYER_W, LAYER_H);
    return layer;
}
static id<MTLRenderPipelineState> xrLayerPipeline(struct scene *s, const struct xrLayerFormat *f) {
    static id<MTLRenderPipelineState> made[2];
    const int i = f == &XR_LAYERS[1];
    if (made[i]) return made[i];
    NSError *error = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = s->vertex;
    d.fragmentFunction = s->fragment;
    d.colorAttachments[0].pixelFormat = f->format;
    made[i] = [s->device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!made[i]) fail("layer %s: a pipeline in its format: %s", f->name, why(error));
    return made[i];
}
// A surface the frontend imports as it is: one linear plane in the format's layout.
static bool xrPlainSurface(IOSurfaceRef surface, const struct xrLayerFormat *f) {
    return IOSurfaceGetPixelFormat(surface) == f->fourcc && !IOSurfaceGetPlaneCount(surface) && IOSurfaceGetBytesPerElement(surface) == f->texel;
}
// Into a drawable's texture t: cleared (or loaded, `load`), the triangle of frame n drawn, `present` presented where given; after
// the command buffer its surface's codes at a corner (the clear's, unless `load`) and at the triangle's centroid against Metal's.
// False on a failure (reported); *worst the largest code difference seen.
static bool xrDraw(struct scene *s, const struct xrLayerFormat *f, id<MTLTexture> t, id<CAMetalDrawable> present, unsigned n, bool load,
                   int *worst) {
    IOSurfaceRef surface = t.iosurface;
    double tri[3][2], cx, cy, clear[4];
    float color[4], positions[3][2];
    xrLayerColours(clear, color);
    layerTriangle(n, tri, &cx, &cy);
    for (int i = 0; i < 3; i++) positions[i][0] = (float)(tri[i][0] / (LAYER_W / 2.0) - 1.0), positions[i][1] = (float)(1.0 - tri[i][1] / (LAYER_H / 2.0));
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = t;
    pass.colorAttachments[0].loadAction = load ? MTLLoadActionLoad : MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(clear[0], clear[1], clear[2], clear[3]);
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:xrLayerPipeline(s, f)];
    [e setViewport:(MTLViewport){0, 0, LAYER_W, LAYER_H, 0, 1}];
    [e setVertexBytes:positions length:sizeof positions atIndex:0];
    [e setFragmentBytes:color length:sizeof color atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    if (present) [cb presentDrawable:present];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fail("layer %s frame %u: status %lu, %s", f->name, n, (unsigned long)cb.status, why(cb.error));
        return false;
    }
    const double colour[4] = {color[0], color[1], color[2], color[3]};
    uint32_t wantClear[4], wantColor[4], corner[4], centre[4];
    xrCodes(clear, wantClear);
    xrCodes(colour, wantColor);
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    const size_t row = IOSurfaceGetBytesPerRow(surface);
    const bool spareCorner = xrTexel(base, row, f, 2, 2, corner), spareCentre = xrTexel(base, row, f, (size_t)cx, (size_t)cy, centre);
    const bool spare = (load || spareCorner) && spareCentre;
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    const int off = MAX(load ? 0 : xrCodesOff(corner, wantClear), xrCodesOff(centre, wantColor));
    if (worst) *worst = MAX(*worst, off);
    if (off > 1 || !spare) {
        char text[600];
        say("layer %s frame %u: the drawable's %s", f->name, n, surfaceText(surface, text, sizeof text));
        fail("layer %s frame %u: the surface holds R%u G%u B%u A%u at the corner and R%u G%u B%u A%u at the triangle's centroid (%.0f, "
             "%.0f), expected R%u G%u B%u A%u and R%u G%u B%u A%u (Metal's codes)%s", f->name, n, corner[0], corner[1], corner[2],
             corner[3], centre[0], centre[1], centre[2], centre[3], cx, cy, wantClear[0], wantClear[1], wantClear[2], wantClear[3],
             wantColor[0], wantColor[1], wantColor[2], wantColor[3], spare ? "" : "; its spare bits are not Metal's");
        return false;
    }
    return true;
}
// One frame into the layer's next drawable (xrDraw, cleared), presented where `show`; the drawable in *out where given.
static bool xrFrame(struct scene *s, CAMetalLayer *layer, const struct xrLayerFormat *f, unsigned n, bool show, id<CAMetalDrawable> *out,
                    int *worst) {
    id<MTLRenderPipelineState> pipeline = xrLayerPipeline(s, f);
    id<CAMetalDrawable> drawable = pipeline ? [layer nextDrawable] : nil;
    if (!drawable) {
        if (pipeline) fail("layer %s frame %u: nextDrawable gave nil", f->name, n);
        return false;
    }
    id<MTLTexture> t = drawable.texture;
    IOSurfaceRef surface = t.iosurface;
    if (!surface || t.width != LAYER_W || t.height != LAYER_H || t.pixelFormat != f->format || !xrPlainSurface(surface, f)) {
        char text[600];
        if (surface) say("layer %s frame %u: the drawable's %s", f->name, n, surfaceText(surface, text, sizeof text));
        fail("layer %s frame %u: the drawable's texture is %lux%lu format %lu%s", f->name, n, (unsigned long)t.width,
             (unsigned long)t.height, (unsigned long)t.pixelFormat, surface ? ", its surface not a plain one in the format" : ", no IOSurface");
        return false;
    }
    if (!xrDraw(s, f, t, show ? drawable : nil, n, false, worst)) return false;
    if (out) *out = drawable;
    return true;
}
// The CPU's copies of a drawable not framebufferOnly: getBytes of a corner against the surface's bytes; for BGR10_XR_sRGB the bundle's
// hash of all of it against the surface's rows; then replaceRegion of 8x8 texels (codes R900 G100 B1000 A1000, outside 0-1 too),
// getBytes back exact, and a pass that loads the drawable and draws the triangle away from them: the replaced texels come back
// through the app's stand-in (the conversion in, the GPU's store, the conversion back) within a code. The text of the result, or nil (reported).
static NSString *xrCopies(struct scene *s, const struct xrLayerFormat *f, id<CAMetalDrawable> drawable, unsigned n) {
    id<MTLTexture> t = drawable.texture;
    IOSurfaceRef surface = t.iosurface;
    const size_t texel = f->texel, row = IOSurfaceGetBytesPerRow(surface);
    uint8_t corner[16 * 16 * 8], all[LAYER_W * 8];
    [t getBytes:corner bytesPerRow:16 * texel fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    bool same = true;
    for (size_t y = 0; y < 16; y++) same &= !memcmp(corner + y * 16 * texel, base + y * row, 16 * texel);
    uint64_t here = UG_FNV_BASIS;
    for (size_t y = 0; y < LAYER_H && texel == 4; y++) {
        memcpy(all, base + y * row, LAYER_W * texel);
        here = ug_fnv1a64(here, all, LAYER_W * texel);
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    if (!same) {
        fail("layer %s: getBytes of a 16x16 corner differs from the surface's bytes", f->name);
        return nil;
    }
    uint64_t hash = 0;
    if (texel == 4 && !textureHash(t, &hash)) {
        fail("layer %s: the bundle's hash of the drawable: %s", f->name, why(nil));
        return nil;
    }
    if (texel == 4 && hash != here) {
        fail("layer %s: the bundle's hash of the drawable %016" PRIx64 ", the surface's %016" PRIx64, f->name, hash, here);
        return nil;
    }
    // replaceRegion, getBytes, then a pass that loads it: Metal's bytes for codes R900 G100 B1000 A1000
    const uint32_t mine[4] = {900, 100, 1000, f->texel == 4 ? xrQ(1) : 1000};
    uint8_t region[8 * 8 * 8], back[8 * 8 * 8];
    for (size_t i = 0; i < 64; i++) {
        if (texel == 4) {
            const uint32_t w = mine[2] | mine[1] << 10 | mine[0] << 20 | 3u << 30;
            memcpy(region + i * 4, &w, 4);
        } else {
            const uint16_t w[4] = {(uint16_t)(mine[2] << 6), (uint16_t)(mine[1] << 6), (uint16_t)(mine[0] << 6), (uint16_t)(mine[3] << 6)};
            memcpy(region + i * 8, w, 8);
        }
    }
    [t replaceRegion:MTLRegionMake2D(4, 4, 8, 8) mipmapLevel:0 withBytes:region bytesPerRow:8 * texel];
    [t getBytes:back bytesPerRow:8 * texel fromRegion:MTLRegionMake2D(4, 4, 8, 8) mipmapLevel:0];
    if (memcmp(region, back, 64 * texel)) {
        size_t i = 0;
        while (!memcmp(region + i * texel, back + i * texel, texel)) i++;
        uint32_t q[4], want[4];
        xrTexel(back, 8 * texel, f, i % 8, i / 8, q);
        xrTexel(region, 8 * texel, f, i % 8, i / 8, want);
        fail("layer %s: getBytes did not give back what replaceRegion wrote: texel (%zu, %zu) of the region R%u G%u B%u A%u, written R%u "
             "G%u B%u A%u", f->name, 4 + i % 8, 4 + i / 8, q[0], q[1], q[2], q[3], want[0], want[1], want[2], want[3]);
        return nil;
    }
    // A pass that loads the drawable (its triangle away from the replaced texels) into the same texture, not presented.
    int worst = 0;
    if (!xrDraw(s, f, t, nil, n + 1, true, &worst)) return nil;
    uint32_t q[4];
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
    const bool spare = xrTexel(IOSurfaceGetBaseAddress(surface), row, f, 6, 6, q);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    const int off = xrCodesOff(q, mine);
    if (off > 1 || !spare) {
        fail("layer %s: the replaced texels after a pass that loads them: R%u G%u B%u A%u, expected R%u G%u B%u A%u%s", f->name, q[0], q[1],
             q[2], q[3], mine[0], mine[1], mine[2], mine[3], spare ? "" : " (spare bits not Metal's)");
        return nil;
    }
    return [NSString stringWithFormat:@"getBytes = surface, %sreplaceRegion/getBytes exact, the replaced texels through a loading pass "
                                      "off by %d", texel == 4 ? "hash = surface, " : "", off];
}

static void testExtendedLayer(struct scene *s) {
    const bool answers = ((BOOL (*)(id, SEL))objc_msgSend)(s->device, sel_registerName("supportsExtendedXR10Formats"));
    say("extended-range layers: the device answers supportsExtendedXR10Formats %s", answers ? "YES" : "NO");
    if (!answers) fail("the device answers supportsExtendedXR10Formats NO: CAMetalLayer refuses the XR formats (gp41)");
    for (int i = 0; i < 2; i++) {
        const struct xrLayerFormat *f = &XR_LAYERS[i];
        @autoreleasepool {   // as apps leave it (framebufferOnly): named; drawn too where its surface is a plain one
            CAMetalLayer *apps = xrNewLayer(s, f, true);
            id<CAMetalDrawable> drawable = apps.nextDrawable;
            IOSurfaceRef surface = drawable.texture.iosurface;
            char text[600];
            const bool plain = surface && xrPlainSurface(surface, f);
            if (surface)
                say("layer %s left framebufferOnly, as apps leave it: a %s %s", f->name, plain ? "plain" : "NOT plain (the bridge cannot draw it)",
                    surfaceText(surface, text, sizeof text));
            else if (apps)
                say("layer %s left framebufferOnly, as apps leave it: %s", f->name, drawable ? "a drawable without an IOSurface" : "no drawable");
            drawable = nil;
            int worst = 0;
            if (plain && xrFrame(s, apps, f, 1, false, NULL, &worst))
                say("layer %s left framebufferOnly: a frame drawn, its surface Metal's codes (off by %d)", f->name, worst);
        }
        CAMetalLayer *layer = xrNewLayer(s, f, false);
        if (!layer) continue;
        const uint64_t t0 = nowUs();
        id<CAMetalDrawable> last = nil;
        int worst = 0;
        unsigned f3 = 1;
        for (; f3 <= 3; f3++)
            if (!xrFrame(s, layer, f, f3, false, &last, &worst)) break;
        if (f3 <= 3) continue;
        say("layer %s: 3 drawables of %dx%d drawn on the device, each surface Metal's codes (clear inside 0-1, triangle outside; off by %d) "
            "(%.1f ms)", f->name, LAYER_W, LAYER_H, worst, (nowUs() - t0) / 1e3);
        NSString *copies = xrCopies(s, f, last, 3);
        if (copies) say("layer %s: %s", f->name, copies.UTF8String);
    }
}

// E: both formats side by side in a window for `seconds` (a screenshot of the guest), every frame presented and its surface checked.
static void testExtendedWindow(struct scene *s, unsigned seconds) {
    CAMetalLayer *layers[2];
    for (int i = 0; i < 2; i++)
        if (!(layers[i] = xrNewLayer(s, &XR_LAYERS[i], false))) return;
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(160, 160, 2 * LAYER_W, LAYER_H) styleMask:NSWindowStyleMaskTitled
                                                     backing:NSBackingStoreBuffered defer:NO];
    window.title = @"avf-metal-probe: BGR10_XR_sRGB | BGRA10_XR_sRGB";
    window.releasedWhenClosed = NO;
    NSView *view = window.contentView;
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, 2 * LAYER_W, LAYER_H);
    for (int i = 0; i < 2; i++) {
        layers[i].frame = CGRectMake(i * LAYER_W, 0, LAYER_W, LAYER_H);
        [root addSublayer:layers[i]];
    }
    view.layer = root;   // layer-hosting: the layer first, then wantsLayer
    view.wantsLayer = YES;
    [NSApp finishLaunching];
    [window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    const NSRect frame = window.frame, content = [window contentRectForFrameRect:frame];
    const CGFloat screen = NSMaxY(NSScreen.screens.firstObject.frame);
    say("extended-range window: its content %dx%d at (%.0f, %.0f) from the screen's top left, for %u s: left BGR10_XR_sRGB, right "
        "BGRA10_XR_sRGB, each blue-grey (51, 102, 153) with an orange-yellow triangle (255, 204, 0) turning, as test w's", 2 * LAYER_W,
        LAYER_H, content.origin.x, screen - NSMaxY(content), seconds);
    const uint64_t t0 = nowUs(), end = t0 + (uint64_t)seconds * 1000000u;
    unsigned drawn = 0;
    int worst = 0;
    bool ok = true;
    for (unsigned n = 1; ok && nowUs() < end; n++) {
        for (NSEvent *event; (event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:nil inMode:NSDefaultRunLoopMode dequeue:YES]);)
            [NSApp sendEvent:event];
        for (int i = 0; i < 2 && ok; i++) ok = xrFrame(s, layers[i], &XR_LAYERS[i], n, true, NULL, &worst);
        if (ok) drawn++;
        const uint64_t due = t0 + (uint64_t)n * 1000000u / 30, now = nowUs();
        if (now < due) usleep((useconds_t)(due - now));
    }
    const uint64_t us = nowUs() - t0;
    say("extended-range window: %u frames of both layers drawn, presented and Metal's codes in their surfaces (off by %d) in %.1f s "
        "(%.1f fps)", drawn, worst, us / 1e6, drawn / (us / 1e6));
    [window orderOut:nil];
}

// ---- main ----

// loaded: the bundle must be in the process already (-s: AVFSoftMetal loaded it for Metal), and this is the same image.
static bool loadBundle(const char *path, bool loaded) {
    NSString *given = [NSString stringWithUTF8String:path];
    NSBundle *bundle = [NSBundle bundleWithPath:given];
    NSString *executable = bundle.executablePath ?: given;   // a bundle, or its executable itself
    void *handle = dlopen(executable.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL | (loaded ? RTLD_NOLOAD : 0));
    if (!handle) {
        if (loaded) fail("%s is not loaded: the system device is not AVFRemoteMetal's", executable.UTF8String);
        else fail("dlopen %s: %s", executable.UTF8String, dlerror());
        return false;
    }
    createDevice = (id<MTLDevice> (*)(void))dlsym(handle, "AVFRemoteMetalCreateDevice");
    systemDevice = (id<MTLDevice> (*)(uint64_t))dlsym(handle, "AVFRemoteMetalSystemDevice");
    lastError = (const char *(*)(void))dlsym(handle, "AVFRemoteMetalLastError");
    present = (int (*)(id<MTLTexture>, uint32_t))dlsym(handle, "AVFRemoteMetalPresent");
    textureHash = (bool (*)(id<MTLTexture>, uint64_t *))dlsym(handle, "AVFRemoteMetalTextureHash");
    report = (size_t (*)(char *, size_t))dlsym(handle, "AVFRemoteMetalReport");
    disconnect = (void (*)(void))dlsym(handle, "AVFRemoteMetalDisconnect");
    splitSince = (size_t (*)(char *, size_t))dlsym(handle, "AVFRemoteMetalSplitSince");
    handoffCounts = (size_t (*)(uint64_t *, size_t))dlsym(handle, "AVFRemoteMetalHandoffCounts");
    relieveMemory = (uint64_t (*)(void))dlsym(handle, "native_bridge_metal_relieve_memory");
    if (!createDevice || !systemDevice || !lastError || !present || !textureHash || !report || !disconnect) {
        fail("%s lacks the AVFRemoteMetal entry points", executable.UTF8String);
        return false;
    }
    say("bundle %s", executable.UTF8String);
    return true;
}

// ---- H, h: the surface hand-off between two processes (gp46) ----

enum { PAIR_W = 256, PAIR_H = 128 };
static const char *pairDir(void) {
    const char *d = getenv("AVF_METAL_PROBE_PAIR");
    return d && *d ? d : "/tmp/avf-metal-probe-pair";
}
static void pairPut(const char *name, unsigned value) {
    char path[1024], tmp[1100];
    snprintf(path, sizeof path, "%s/%s", pairDir(), name);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%u\n", value);
    fclose(f);
    rename(tmp, path);
}
static bool pairWait(const char *name, unsigned *value) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", pairDir(), name);
    for (int i = 0; i < 6000; i++) {   // 60 s
        FILE *f = fopen(path, "r");
        if (f) {
            unsigned v = 0;
            const bool ok = fscanf(f, "%u", &v) == 1;
            fclose(f);
            if (ok) {
                if (value) *value = v;
                return true;
            }
        }
        usleep(10000);
    }
    fail("pair: no %s after 60 s", path);
    return false;
}
// The pair's counts (AVFRemoteMetalHandoffCounts): state, surfaces named, stamps, hand-offs, bytes, declined, declined bytes, missed;
// gp50: frames handed over, their ages' sum and worst (µs), those older than a second, frames never handed over (a bundle before
// gp50 leaves them 0).
struct pairCounts {
    uint64_t state, surfaces, stamps, handoffs, bytes, declined, declined_bytes, missed, frames, age_us, age_worst_us, stale, skipped;
};
static struct pairCounts pairCounts(void) {
    struct pairCounts c = {0};
    if (handoffCounts) handoffCounts((uint64_t *)&c, sizeof c / sizeof(uint64_t));
    return c;
}
static bool pairClear(struct scene *s, id<MTLTexture> t, MTLClearColor colour) {
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = t;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = colour;
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) fail("pair: the clear's status %lu, %s", (unsigned long)cb.status, why(cb.error));
    return cb.status == MTLCommandBufferStatusCompleted;
}
// Every pixel of the surface's rows set to one BGRA value on the CPU, under the surface's lock (the seed moves) or not.
static void pairFill(IOSurfaceRef surface, const uint8_t bgra[4], bool locked) {
    if (locked) IOSurfaceLock(surface, 0, NULL);
    uint8_t *base = IOSurfaceGetBaseAddress(surface);
    const size_t row = IOSurfaceGetBytesPerRow(surface);
    for (unsigned y = 0; y < PAIR_H; y++)
        for (unsigned x = 0; x < PAIR_W; x++) memcpy(base + y * row + x * 4, bgra, 4);
    if (locked) IOSurfaceUnlock(surface, 0, NULL);
}
// The consumer's view of the surface in the app: a blit of the texture into a buffer, read here. True when every pixel is `bgra`;
// else *seen is the first pixel that is not.
static bool pairRead(struct scene *s, id<MTLTexture> t, id<MTLBuffer> out, const uint8_t bgra[4], uint8_t seen[4]) {
    memset(out.contents, 0xee, out.length);
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(PAIR_W, PAIR_H, 1)
                 toBuffer:out destinationOffset:0 destinationBytesPerRow:PAIR_W * 4 destinationBytesPerImage:PAIR_W * 4 * PAIR_H];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fail("pair: the readback's status %lu, %s", (unsigned long)cb.status, why(cb.error));
        memset(seen, 0, 4);
        return false;
    }
    const uint8_t *p = out.contents;
    for (size_t i = 0; i < (size_t)PAIR_W * PAIR_H; i++)
        if (memcmp(p + i * 4, bgra, 4)) {
            memcpy(seen, p + i * 4, 4);
            return false;
        }
    memcpy(seen, bgra, 4);
    return true;
}
static const MTLClearColor PAIR_A = {1, 0, 0, 1}, PAIR_B = {0, 1, 0, 1}, PAIR_D = {0, 0, 1, 1}, PAIR_F = {1, 1, 0, 1};
static const uint8_t PAIR_A_BGRA[4] = {0, 0, 255, 255}, PAIR_B_BGRA[4] = {0, 255, 0, 255}, PAIR_C_BGRA[4] = {10, 20, 30, 255},
                     PAIR_D_BGRA[4] = {255, 0, 0, 255}, PAIR_E_BGRA[4] = {40, 50, 60, 255}, PAIR_F_BGRA[4] = {0, 255, 255, 255};

static void testPair(struct scene *s, bool producer) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:PAIR_W
                                                                              height:PAIR_H mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    if (producer) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        NSDictionary *p = @{(id)kIOSurfaceWidth: @(PAIR_W), (id)kIOSurfaceHeight: @(PAIR_H), (id)kIOSurfaceBytesPerElement: @4,
                            (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'), (id)kIOSurfaceIsGlobal: @YES};
#pragma clang diagnostic pop
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)p);
        id<MTLTexture> t = surface ? [s->device newTextureWithDescriptor:d iosurface:surface plane:0] : nil;
        if (!t) {
            fail("pair producer: no surface or no texture over it: %s", why(nil));
            return;
        }
        say("pair producer: surface %u (%zu bytes), drawing A", IOSurfaceGetID(surface), IOSurfaceGetAllocSize(surface));
        if (!pairClear(s, t, PAIR_A)) return;
        pairPut("producer-state", (unsigned)pairCounts().state);   // 1: it stamps (the consumer then expects hand-offs)
        pairPut("surface", IOSurfaceGetID(surface));
        if (!pairWait("imported", NULL)) return;
        if (!pairClear(s, t, PAIR_B)) return;   // 1: a GPU frame
        pairPut("step", 1);
        if (!pairWait("checked-1", NULL)) return;
        pairFill(surface, PAIR_C_BGRA, true);  // 2: a CPU write under the lock
        pairPut("step", 2);
        if (!pairWait("checked-2", NULL)) return;
        if (!pairClear(s, t, PAIR_D)) return;   // 3: a GPU frame after it (the producer uploads C first)
        pairPut("step", 3);
        if (!pairWait("checked-3", NULL)) return;
        pairFill(surface, PAIR_E_BGRA, false);  // 4: a CPU write without the lock: the seed stays
        pairPut("step", 4);
        if (!pairWait("checked-4", NULL)) return;
        if (!pairClear(s, t, PAIR_F)) return;   // 5: a GPU frame, then this process ends without a word (its stamp stays)
        const struct pairCounts c = pairCounts();
        say("pair producer: hand-off state %llu, %llu surfaces named, %llu stamps; ending without a disconnect",
            (unsigned long long)c.state, (unsigned long long)c.surfaces, (unsigned long long)c.stamps);
        if (c.state == 1 && (c.surfaces < 1 || c.stamps < 2)) fail("pair producer: the surface was not named or not stamped twice");
        say("%s", failures ? "FAIL" : "PASS");
        fflush(stdout);
        pairPut("step", 5);
        _exit(failures ? 1 : 0);
    }
    unsigned surfaceID = 0;
    if (!pairWait("surface", &surfaceID)) return;
    IOSurfaceRef surface = IOSurfaceLookup(surfaceID);
    id<MTLTexture> t = surface ? [s->device newTextureWithDescriptor:d iosurface:surface plane:0] : nil;
    id<MTLBuffer> out = [s->device newBufferWithLength:(NSUInteger)PAIR_W * PAIR_H * 4 options:MTLResourceStorageModeShared];
    if (!t || !out) {
        fail("pair consumer: surface %u: no texture over it or no buffer: %s", surfaceID, why(nil));
        return;
    }
    uint8_t seen[4];
    if (!pairRead(s, t, out, PAIR_A_BGRA, seen))
        fail("pair consumer: A (imported): B%u G%u R%u A%u", seen[0], seen[1], seen[2], seen[3]);
    pairPut("imported", 1);
    unsigned producerState = 0;
    pairWait("producer-state", &producerState);
    const bool on = pairCounts().state == 1 && producerState == 1;
    say("pair consumer: surface %u imported; the hand-off %s", surfaceID, on ? "on" : pairCounts().state == 1 ? "off (the producer stamps nothing)" : "off");
    static const char *const names[] = {"", "B (a GPU frame)", "C (a CPU write under the lock)", "D (a GPU frame)",
                                        "E (a CPU write without the lock)", "F (a GPU frame, its producer gone)"};
    const uint8_t *want[] = {NULL, PAIR_B_BGRA, PAIR_C_BGRA, PAIR_D_BGRA, PAIR_E_BGRA, PAIR_F_BGRA},
                  *before[] = {NULL, PAIR_A_BGRA, PAIR_B_BGRA, PAIR_C_BGRA, PAIR_D_BGRA, PAIR_E_BGRA};
    for (unsigned step = 1; step <= 5; step++) {
        unsigned at = 0;
        do {
            if (!pairWait("step", &at)) return;
            if (at < step) usleep(10000);
        } while (at < step);
        // Step 5 wants the producer's session over in the app: with AVF_METAL_PROBE_PAIR_GONE=1 (the host test, which sees the app
        // say so) until the file producer-gone is there; else a second, after which a hand-off from a session not yet ended is right
        // too (said so).
        const bool gated = getenv("AVF_METAL_PROBE_PAIR_GONE") && !strcmp(getenv("AVF_METAL_PROBE_PAIR_GONE"), "1");
        if (step == 5 && gated && !pairWait("producer-gone", NULL)) return;
        if (step == 5 && !gated) usleep(1000000);
        const struct pairCounts c0 = pairCounts();
        const bool right = pairRead(s, t, out, want[step], seen);
        const struct pairCounts c1 = pairCounts();
        const uint64_t handed = c1.handoffs - c0.handoffs, declined = c1.declined - c0.declined, missed = c1.missed - c0.missed;
        bool again = false;
        // On: GPU frames handed over (1, 3), the locked write uploaded (2); the unlocked write and the producer gone refused (4, 5),
        // that frame the one before, the next right. Off: every one uploaded and right.
        const bool early = on && step == 5 && !gated && right && handed == 1 && !missed;   // the producer's session not yet ended
        const bool refusedStep = on && (step == 4 || step == 5) && !early;
        if (refusedStep) {
            if (right || memcmp(seen, before[step], 4)) fail("pair consumer: %s: the first readback B%u G%u R%u A%u, expected the frame before", names[step], seen[0], seen[1], seen[2], seen[3]);
            if (handed != 1 || missed != 1) fail("pair consumer: %s: %llu hand-offs, %llu refused (expected 1, 1)", names[step], (unsigned long long)handed, (unsigned long long)missed);
            again = pairRead(s, t, out, want[step], seen);
            if (!again) fail("pair consumer: %s: after the refusal B%u G%u R%u A%u", names[step], seen[0], seen[1], seen[2], seen[3]);
        } else if (!right) {
            fail("pair consumer: %s: B%u G%u R%u A%u", names[step], seen[0], seen[1], seen[2], seen[3]);
        }
        const bool handedStep = on && (step == 1 || step == 3 || early);
        if (!refusedStep && handedStep && (handed != 1 || declined || missed))
            fail("pair consumer: %s: %llu hand-offs, %llu uploaded, %llu refused (expected 1, 0, 0)", names[step], (unsigned long long)handed,
                 (unsigned long long)declined, (unsigned long long)missed);
        if (!refusedStep && !handedStep && (handed || missed))
            fail("pair consumer: %s: %llu hand-offs, %llu refused (expected none)", names[step], (unsigned long long)handed, (unsigned long long)missed);
        const struct pairCounts c2 = pairCounts();
        say("pair consumer: %s: %s%s; %llu handed over, %llu uploaded, %llu refused", names[step], right ? "right" : again ? "the frame before, then right" : "WRONG",
            refusedStep ? " (refused, as expected)" : early ? " (handed over: the producer's session had not ended in the app yet)" : "",
            (unsigned long long)(c2.handoffs - c0.handoffs),
            (unsigned long long)(c2.declined - c0.declined), (unsigned long long)(c2.missed - c0.missed));
        if (step < 5) {
            char name[16];
            snprintf(name, sizeof name, "checked-%u", step);
            pairPut(name, 1);
        }
    }
    const struct pairCounts c = pairCounts();
    say("pair consumer: hand-off state %llu: %llu hand-offs (%llu bytes), %llu uploads of the whole surface's pages (%llu bytes), %llu refused",
        (unsigned long long)c.state, (unsigned long long)c.handoffs, (unsigned long long)c.bytes, (unsigned long long)c.declined,
        (unsigned long long)c.declined_bytes, (unsigned long long)c.missed);
    // gp50 (task 13): the frames that came by the hand-off (B, D and F: three, in a row of the surface's), each a few polls after
    // its stamp
    const uint64_t aged = c.frames - c.stale;
    say("pair consumer: %llu frames handed over, %.1f ms after their stamp (worst %.1f), %llu over a second, %llu never handed over",
        (unsigned long long)c.frames, aged ? c.age_us / 1e3 / aged : 0.0, c.age_worst_us / 1e3, (unsigned long long)c.stale,
        (unsigned long long)c.skipped);
    if (on && (c.frames != 3 || c.stale || c.skipped || c.age_worst_us > 500000))
        fail("pair consumer: the frames handed over: %llu, %llu over a second, %llu skipped, worst %.1f ms (expected 3, 0, 0, under 500)",
             (unsigned long long)c.frames, (unsigned long long)c.stale, (unsigned long long)c.skipped, c.age_worst_us / 1e3);
    CFRelease(surface);
}

// ---- y: video frames (gp47) ----

// A two-plane 4:2:0 surface as a decoder's CVPixelBuffer is ('420v', '420f': 8-bit codes; 'x420': 10-bit codes in the top of 16-bit
// words), its planes in rows of whole 64-byte steps, the chroma plane after the luma's at a 4 KiB boundary, the matrix as CoreVideo
// names it on the surface.
enum { VIDEO_W = 64, VIDEO_H = 36 };
struct videoFormat { uint32_t fourcc; const char *name; size_t code; MTLPixelFormat ycbcr, out; const char *matrix; bool full; };
static const struct videoFormat VIDEO_FORMATS[3] = {
    {'420v', "420v", 1, (MTLPixelFormat)500, MTLPixelFormatRGBA8Unorm, "ITU_R_709_2", false},
    {'420f', "420f", 1, (MTLPixelFormat)500, MTLPixelFormatRGBA8Unorm, NULL, true},   // no matrix named: BT.601
    {'x420', "x420", 2, (MTLPixelFormat)505, MTLPixelFormatRGB10A2Unorm, "ITU_R_2020", false},
};
static size_t videoRow(const struct videoFormat *f) { return (VIDEO_W * f->code + 63) & ~(size_t)63; }
static size_t videoChromaAt(const struct videoFormat *f) { return (videoRow(f) * VIDEO_H + 4095) & ~(size_t)4095; }
static IOSurfaceRef videoSurface(const struct videoFormat *f) {
    const size_t row = videoRow(f), at = videoChromaAt(f), size = at + row * VIDEO_H / 2;
    NSDictionary *luma = @{(id)kIOSurfacePlaneWidth : @(VIDEO_W), (id)kIOSurfacePlaneHeight : @(VIDEO_H),
                           (id)kIOSurfacePlaneBytesPerRow : @(row), (id)kIOSurfacePlaneOffset : @0, (id)kIOSurfacePlaneSize : @(row * VIDEO_H),
                           (id)kIOSurfacePlaneBytesPerElement : @(f->code)};
    NSDictionary *chroma = @{(id)kIOSurfacePlaneWidth : @(VIDEO_W / 2), (id)kIOSurfacePlaneHeight : @(VIDEO_H / 2),
                             (id)kIOSurfacePlaneBytesPerRow : @(row), (id)kIOSurfacePlaneOffset : @(at),
                             (id)kIOSurfacePlaneSize : @(row * VIDEO_H / 2), (id)kIOSurfacePlaneBytesPerElement : @(2 * f->code)};
    NSDictionary *properties = @{(id)kIOSurfaceWidth : @(VIDEO_W), (id)kIOSurfaceHeight : @(VIDEO_H), (id)kIOSurfacePixelFormat : @(f->fourcc),
                                 (id)kIOSurfaceAllocSize : @((size + 4095) & ~(size_t)4095), (id)kIOSurfacePlaneInfo : @[luma, chroma]};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    if (surface && f->matrix)
        IOSurfaceSetValue(surface, CFSTR("IOSurfaceYCbCrMatrix"), (__bridge CFStringRef)[NSString stringWithUTF8String:f->matrix]);
    return surface;
}
// Frame k's codes (10-bit ones scaled to the range): luma a gradient across the whole range, chroma another.
static unsigned videoY(const struct videoFormat *f, unsigned x, unsigned y, unsigned k) {
    const unsigned v = 16 + (x * 3 + y * 5 + k * 40) % 220;
    return f->code == 2 ? v * 4 + (x + k) % 4 : v;
}
static unsigned videoC(const struct videoFormat *f, unsigned x, unsigned y, unsigned c, unsigned k) {
    const unsigned v = c ? 60 + (y * 9 + x * 2 + k * 20) % 140 : 40 + (x * 11 + k * 30) % 180;
    return f->code == 2 ? v * 4 + (y + k) % 4 : v;
}
static void videoFill(const struct videoFormat *f, IOSurfaceRef surface, unsigned k) {
    IOSurfaceLock(surface, 0, NULL);   // a write: the seed moves at the unlock, as a decoder's
    uint8_t *luma = IOSurfaceGetBaseAddressOfPlane(surface, 0), *chroma = IOSurfaceGetBaseAddressOfPlane(surface, 1);
    const size_t row = videoRow(f);
    for (unsigned y = 0; y < VIDEO_H; y++)
        for (unsigned x = 0; x < VIDEO_W; x++) {
            const unsigned v = videoY(f, x, y, k);
            if (f->code == 1) luma[y * row + x] = (uint8_t)v;
            else ((uint16_t *)(luma + y * row))[x] = (uint16_t)(v << 6);
        }
    for (unsigned y = 0; y < VIDEO_H / 2; y++)
        for (unsigned x = 0; x < VIDEO_W / 2; x++)
            for (unsigned c = 0; c < 2; c++) {
                const unsigned v = videoC(f, x, y, c, k);
                if (f->code == 1) chroma[y * row + x * 2 + c] = (uint8_t)v;
                else ((uint16_t *)(chroma + y * row))[x * 2 + c] = (uint16_t)(v << 6);
            }
    IOSurfaceUnlock(surface, 0, NULL);
}
// What Metal gives for texel (x, y) of the YCbCr texture of frame k: the 4:2:0 chroma filtered from its four neighbours (9/3/3/1,
// cosited), then the matrix in floating point, in 0-1.
static void videoExpected(const struct videoFormat *f, unsigned x, unsigned y, unsigned k, double rgb[3]) {
    const unsigned cw = VIDEO_W / 2, ch = VIDEO_H / 2, cx0 = x / 2 < cw - 1 ? x / 2 : cw - 1, cy0 = y / 2 < ch - 1 ? y / 2 : ch - 1;
    const unsigned cx1 = x & 1 ? (cx0 + 1 < cw - 1 ? cx0 + 1 : cw - 1) : cx0 ? cx0 - 1 : 0;
    const unsigned cy1 = y & 1 ? (cy0 + 1 < ch - 1 ? cy0 + 1 : ch - 1) : cy0 ? cy0 - 1 : 0;
    const double max = f->code == 2 ? 1023 : 255, scale = f->code == 2 ? 4 : 1;
    double c[2];
    for (unsigned i = 0; i < 2; i++)
        c[i] = (9.0 * videoC(f, cx0, cy0, i, k) + 3.0 * videoC(f, cx1, cy0, i, k) + 3.0 * videoC(f, cx0, cy1, i, k) +
                videoC(f, cx1, cy1, i, k)) / 16;
    const double yv = videoY(f, x, y, k);
    const double luma = f->full ? yv / max : (yv - 16 * scale) / (219 * scale);
    const double pb = (c[0] - 128 * scale) / (f->full ? 256 * scale : 224 * scale), pr = (c[1] - 128 * scale) / (f->full ? 256 * scale : 224 * scale);
    double kr = 0.299, kb = 0.114;   // BT.601
    if (f->matrix && !strcmp(f->matrix, "ITU_R_709_2")) kr = 0.2126, kb = 0.0722;
    if (f->matrix && !strcmp(f->matrix, "ITU_R_2020")) kr = 0.2627, kb = 0.0593;
    const double kg = 1 - kr - kb;
    rgb[0] = luma + 2 * (1 - kr) * pr;
    rgb[2] = luma + 2 * (1 - kb) * pb;
    rgb[1] = (luma - kr * rgb[0] - kb * rgb[2]) / kg;
    for (int i = 0; i < 3; i++) rgb[i] = rgb[i] < 0 ? 0 : rgb[i] > 1 ? 1 : rgb[i];
}
// Texels of the converted picture (RGBA8Unorm, or RGB10A2Unorm for 10-bit codes) against frame k: how many are off by more than
// 2 codes in 8 bits (6 in 10), and the worst.
static unsigned videoOff(const struct videoFormat *f, const uint8_t *texels, size_t row, unsigned k, int *worst) {
    unsigned off = 0;
    *worst = 0;
    for (unsigned y = 0; y < VIDEO_H; y++)
        for (unsigned x = 0; x < VIDEO_W; x++) {
            double want[3];
            videoExpected(f, x, y, k, want);
            const uint8_t *at = texels + y * row + x * 4;
            uint32_t word;
            memcpy(&word, at, 4);
            for (int i = 0; i < 3; i++) {
                const int got = f->code == 2 ? (int)(word >> (10 * i) & 1023) : at[i];
                const int d = abs(got - (int)lrint(want[i] * (f->code == 2 ? 1023 : 255)));
                if (d > *worst) *worst = d;
                if (d > (f->code == 2 ? 6 : 2)) off++;
            }
        }
    return off;
}
// The bundle's video counts since the process started (AVFRemoteMetalReport's "video frames:" line); gp49: same, first, again (a
// bundle before gp49 has none of them: 0).
struct videoCounts { unsigned long long made, failed, planes, refused, syncs, same, first, again; };
static struct videoCounts videoCounts(void) {
    char text[4096];
    report(text, sizeof text);
    struct videoCounts c = {0};
    const char *line = strstr(text, "video frames: ");
    if (line && sscanf(line, "video frames: %llu YCbCr textures converted in the app (%llu refused there), %llu plane textures, %llu",
                       &c.made, &c.failed, &c.planes, &c.refused) == 4) {
        const size_t length = strcspn(line, "\n");
        for (const char *at = line; (at = strstr(at, "; ")) && at < line + length; at += 2) {   // its last part: the binds
            unsigned long long v = 0;
            int n = 0;
            if (sscanf(at, "; %llu binds sent%n", &v, &n) == 1 && n) c.syncs = v;
            unsigned long long first = 0, again = 0;
            if (sscanf(at, "; %llu made with no page sent (the app had the bytes), %llu first over their import, %llu over a surface "
                           "imported again", &v, &first, &again) == 3)
                c.same = v, c.first = first, c.again = again;
        }
    }
    return c;
}
// Returned retained (no autorelease), made in a pool of its own (the frontend's table of imports answers a hit autoreleased): a
// texture released by the caller is gone at once, and its import too once the frontend lets it go (gp49's steps E and F; QuartzCore
// drains its pool every frame).
static id<MTLTexture> videoTexture(struct scene *s, IOSurfaceRef surface, MTLPixelFormat format, size_t w, size_t h, NSUInteger plane)
    __attribute__((ns_returns_retained));
static id<MTLTexture> videoTexture(struct scene *s, IOSurfaceRef surface, MTLPixelFormat format, size_t w, size_t h, NSUInteger plane) {
    id<MTLTexture> t = nil;
    @autoreleasepool {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;   // as QuartzCore's (task 8's experiment)
        td.storageMode = MTLStorageModeShared;
        t = [s->device newTextureWithDescriptor:td iosurface:surface plane:plane];
    }
    return t;
}
// A plane's texture against the plane's bytes, row by row.
static bool videoPlaneRight(struct scene *s, const struct videoFormat *f, IOSurfaceRef surface, NSUInteger plane) {
    const size_t w = plane ? VIDEO_W / 2 : VIDEO_W, h = plane ? VIDEO_H / 2 : VIDEO_H, texel = (plane ? 2 : 1) * f->code;
    const MTLPixelFormat format = f->code == 1 ? (plane ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm)
                                               : (plane ? MTLPixelFormatRG16Unorm : MTLPixelFormatR16Unorm);
    id<MTLTexture> t = videoTexture(s, surface, format, w, h, plane);
    if (!t) {
        fail("video %s: a texture in format %lu over plane %lu: %s", f->name, (unsigned long)format, (unsigned long)plane, why(nil));
        return false;
    }
    uint8_t *got = calloc(w * h, texel);
    [t getBytes:got bytesPerRow:w * texel fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    const uint8_t *bytes = IOSurfaceGetBaseAddressOfPlane(surface, plane);
    size_t wrong = 0;
    for (size_t y = 0; y < h; y++) wrong += memcmp(got + y * w * texel, bytes + y * videoRow(f), w * texel) != 0;
    free(got);
    if (wrong) fail("video %s: the texture over plane %lu has %zu of %zu rows not the plane's", f->name, (unsigned long)plane, wrong, h);
    return !wrong;
}
// A blit from the YCbCr texture into a texture of the picture's format, read back: Metal converts at that use. (In a pool of its
// own: the command buffer, which names the texture, goes with it, so a texture released after it is gone at once.)
static bool videoBlitRead(struct scene *s, const struct videoFormat *f, id<MTLTexture> from, uint8_t *texels) {
  @autoreleasepool {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f->out width:VIDEO_W height:VIDEO_H mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> to = [s->device newTextureWithDescriptor:td];
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(VIDEO_W, VIDEO_H, 1)
                toTexture:to destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fail("video %s: the blit from the YCbCr texture: %s", f->name, why(cb.error));
        return false;
    }
    [to getBytes:texels bytesPerRow:VIDEO_W * 4 fromRegion:MTLRegionMake2D(0, 0, VIDEO_W, VIDEO_H) mipmapLevel:0];
    return true;
  }
}
// The picture of a YCbCr texture against frame k, read through a blit (~0u: the blit failed); worst its worst texel.
static unsigned videoBlitOff(struct scene *s, const struct videoFormat *f, id<MTLTexture> t, uint8_t *texels, unsigned k, int *worst) {
    if (!t) return ~0u;
    memset(texels, 0, VIDEO_W * VIDEO_H * 4);
    return videoBlitRead(s, f, t, texels) ? videoOff(f, texels, VIDEO_W * 4, k, worst) : ~0u;
}
static void testVideo(struct scene *s) {
    // AVF_METAL_PROBE_NO_YCBCR: 1 the app converts none, 2 video frames off here (AVF_GPU_VIDEO=0): YCbCr refused for that reason
    const int none = getenv("AVF_METAL_PROBE_NO_YCBCR") ? atoi(getenv("AVF_METAL_PROBE_NO_YCBCR")) : 0;
    const char *noneReason = none == 2 ? "video frames are off here" : "the app converts no YCbCr surface";
    uint8_t *texels = malloc(VIDEO_W * VIDEO_H * 4);
    for (size_t i = 0; i < sizeof VIDEO_FORMATS / sizeof *VIDEO_FORMATS; i++) {
        const struct videoFormat *f = &VIDEO_FORMATS[i];
        IOSurfaceRef surface = videoSurface(f);
        if (!surface || IOSurfaceGetPlaneCount(surface) != 2) {
            fail("video %s: no two-plane surface", f->name);
            if (surface) CFRelease(surface);
            continue;
        }
        videoFill(f, surface, 0);
        const bool planes = videoPlaneRight(s, f, surface, 0) && videoPlaneRight(s, f, surface, 1);
        const struct videoCounts c0 = videoCounts();
        id<MTLTexture> t = videoTexture(s, surface, f->ycbcr, VIDEO_W, VIDEO_H, 0);
        if (none) {
            const char *error = why(nil);
            say("video %s: planes %s; the YCbCr texture %s (%s)", f->name, planes ? "right" : "wrong", t ? "made" : "refused", error);
            if (t) fail("video %s: the app converts none, yet a YCbCr texture was made", f->name);
            else if (!strstr(error, noneReason)) fail("video %s: refused for another reason: %s", f->name, error);
            CFRelease(surface);
            continue;
        }
        if (!t) {
            fail("video %s: the YCbCr texture (format %lu): %s", f->name, (unsigned long)f->ycbcr, why(nil));
            CFRelease(surface);
            continue;
        }
        int worst[6] = {0}, cpuWorst = 0;
        unsigned off[6];
        // A: the texture as made, through a blit. The CPU's read of it too, said and not checked: the tablet's bridge refuses a YCbCr
        // texture's bytes to the CPU (gp47t: Refused(TextureBytesPrivate), the texels left as they were), as it may (Metal's own
        // answer for a texture over a two-plane surface is the driver's); the blits are QuartzCore's way to the picture, a draw's.
        off[0] = videoBlitOff(s, f, t, texels, 0, &worst[0]);
        memset(texels, 0, VIDEO_W * VIDEO_H * 4);
        @autoreleasepool {
            [t getBytes:texels bytesPerRow:VIDEO_W * 4 fromRegion:MTLRegionMake2D(0, 0, VIDEO_W, VIDEO_H) mipmapLevel:0];
        }
        const unsigned cpuOff = videoOff(f, texels, VIDEO_W * 4, 0, &cpuWorst);
        // B: the decoder writes the next frame into the same surface; the texture kept, a blit from it
        videoFill(f, surface, 1);
        const struct videoCounts c1 = videoCounts();
        off[1] = videoBlitOff(s, f, t, texels, 1, &worst[1]);
        const struct videoCounts c2 = videoCounts();
        // C: the same blit with nothing written: no pages go again
        off[2] = videoBlitOff(s, f, t, texels, 1, &worst[2]);
        const struct videoCounts c3 = videoCounts();
        // D: QuartzCore's way, a new texture for the next frame over the recycled surface
        videoFill(f, surface, 2);
        id<MTLTexture> next = videoTexture(s, surface, f->ycbcr, VIDEO_W, VIDEO_H, 0);
        if (!next) fail("video %s: the next frame's texture: %s", f->name, why(nil));
        off[3] = videoBlitOff(s, f, next, texels, 2, &worst[3]);
        const struct videoCounts c4 = videoCounts();
        // E (gp49, task 10): a paused video's frame drawn again: both textures released, a new one over the surface with nothing
        // written since (the import stays while the surface lives): no page goes, the app converts the bytes it has
        t = next = nil;
        id<MTLTexture> again = videoTexture(s, surface, f->ycbcr, VIDEO_W, VIDEO_H, 0);
        if (!again) fail("video %s: the texture over the unchanged surface: %s", f->name, why(nil));
        off[4] = videoBlitOff(s, f, again, texels, 2, &worst[4]);
        const struct videoCounts c5 = videoCounts();
        // F (gp49): the surface imported again, as after memory pressure or a pause long enough for the import to go: the texture
        // released, every held import let go (the frontend's native_bridge_metal_relieve_memory), a new texture over the surface,
        // a new import of its pages (the bytes with it)
        again = nil;
        if (relieveMemory) relieveMemory();
        else fail("video %s: no native_bridge_metal_relieve_memory in the bundle", f->name);
        id<MTLTexture> fresh = videoTexture(s, surface, f->ycbcr, VIDEO_W, VIDEO_H, 0);
        if (!fresh) fail("video %s: the texture over the surface imported again: %s", f->name, why(nil));
        off[5] = videoBlitOff(s, f, fresh, texels, 2, &worst[5]);
        fresh = nil;
        const struct videoCounts c6 = videoCounts();
        say("video %s (%s, %s range): planes %s; made %s, off %u (worst %d); next frame by a blit %s, off %u (worst %d), %llu binds sent "
            "the surface again; the blit again %s, off %u, %llu more; a new texture over the next frame %s, off %u (worst %d); %llu YCbCr "
            "textures made, %llu refused in the app", f->name, f->matrix ? f->matrix : "BT.601", f->full ? "full" : "video",
            planes ? "right" : "wrong", off[0] ? "wrong" : "right", off[0], worst[0], off[1] ? "wrong" : "right", off[1], worst[1],
            c2.syncs - c1.syncs, off[2] ? "wrong" : "right", off[2], c3.syncs - c2.syncs, off[3] ? "wrong" : "right", off[3], worst[3],
            c4.made - c0.made, c4.failed - c0.failed);
        say("video %s: drawn again (a new texture over the unchanged surface) %s, off %u (worst %d), %llu made with no page sent; "
            "imported again %s, off %u (worst %d), %llu first over their import, %llu over a surface imported again; the CPU's read as "
            "made %s, off %u (worst %d; not checked: the tablet's bridge refuses it)", f->name, off[4] ? "wrong" : "right", off[4], worst[4],
            c5.same - c4.same, off[5] ? "wrong" : "right", off[5], worst[5], c6.first - c5.first, c6.again - c5.again,
            cpuOff ? "wrong" : "right", cpuOff, cpuWorst);
        const char *steps[6] = {"as made", "after the next frame, by a blit", "by the blit again", "a new texture over the next frame",
                                "drawn again over the unchanged surface", "over the surface imported again"};
        for (int k = 0; k < 6; k++)
            if (off[k]) fail("video %s: the picture %s is not right (%u off, worst %d)", f->name, steps[k], off[k], worst[k]);
        if (c2.syncs - c1.syncs != 1) fail("video %s: the blit after a new frame sent the surface %llu times, expected 1", f->name, c2.syncs - c1.syncs);
        if (c3.syncs != c2.syncs) fail("video %s: the blit with nothing new sent the surface again", f->name);
        if (c4.made - c0.made != 2) fail("video %s: %llu YCbCr textures made, expected 2", f->name, c4.made - c0.made);
        if (c6.made - c4.made != 2) fail("video %s: %llu YCbCr textures made drawn again and imported again, expected 2", f->name,
                                         c6.made - c4.made);
        if (c5.same - c4.same != 1) fail("video %s: the texture over the unchanged surface: %llu made with no page sent, expected 1",
                                         f->name, c5.same - c4.same);
        if (c5.first != c4.first) fail("video %s: the texture over the unchanged surface was over a new import", f->name);
        if (c6.first - c5.first != 1 || c6.again - c5.again != 1)
            fail("video %s: imported again: %llu first over their import and %llu over a surface imported again, expected 1 and 1",
                 f->name, c6.first - c5.first, c6.again - c5.again);
        CFRelease(surface);
    }
    // What is refused, with its reason: another format over a plane, YCbCr over the chroma plane.
    const struct videoFormat *f = &VIDEO_FORMATS[0];
    IOSurfaceRef surface = videoSurface(f);
    id<MTLTexture> bgra = videoTexture(s, surface, MTLPixelFormatBGRA8Unorm, VIDEO_W / 4, VIDEO_H, 0);
    char reason[2][320];
    snprintf(reason[0], sizeof reason[0], "%s", why(nil));
    id<MTLTexture> chroma = videoTexture(s, surface, f->ycbcr, VIDEO_W / 2, VIDEO_H / 2, 1);
    snprintf(reason[1], sizeof reason[1], "%s", why(nil));
    say("video refusals: BGRA8Unorm over plane 0 %s (%s); format 500 over plane 1 %s (%s)", bgra ? "made" : "refused", reason[0],
        chroma ? "made" : "refused", reason[1]);
    if (bgra || !strstr(reason[0], "is not forwarded")) fail("video: BGRA8Unorm over a plane was not refused as expected");
    if (chroma || !strstr(reason[1], none ? noneReason : "is not converted"))
        fail("video: a YCbCr texture over plane 1 was not refused as expected");
    CFRelease(surface);
    free(texels);
}

// Task 17: shapes with a hole, drawn as QuartzCore draws paths and masks and as a stencil-then-cover renderer does, 64x64 BGRA8, every
// pixel checked. YouTube's player-bar icons came out broken on the tablet's WindowServer (gp50c) while text and plain icons were right;
// this is the part of a 2D renderer those icons need beyond a triangle: coverage that adds up and cancels (a hole), read back within
// the pass by framebuffer fetch, and front and back faces with different stencil ops. Pixel centres sit at .5, the squares' edges on
// whole pixels, so no pixel is on an edge and every one is checked (2 off allowed: the half-coverage colour rounds either way).
enum { SHAPE = 64 };
static const double SHAPE_OUTER[4] = {8, 8, 56, 56}, SHAPE_INNER[4] = {24, 24, 40, 40}, SHAPE_SECOND[4] = {32, 32, 64, 64};

// Six vertices of the square r (x0, y0, x1, y1 in pixels, y down) at v, in normalized device coordinates, its two triangles
// counter-clockwise (as seen with y up, Metal's) or clockwise.
static void shapeSquare(float v[6][2], const double r[4], bool ccw) {
    const float l = (float)(r[0] / (SHAPE / 2.0) - 1), rt = (float)(r[2] / (SHAPE / 2.0) - 1);
    const float b = (float)(1 - r[3] / (SHAPE / 2.0)), t = (float)(1 - r[1] / (SHAPE / 2.0));
    const float a[6][2] = {{l, b}, {rt, b}, {rt, t}, {l, b}, {rt, t}, {l, t}};
    const float c[6][2] = {{l, b}, {rt, t}, {rt, b}, {l, b}, {l, t}, {rt, t}};
    memcpy(v, ccw ? a : c, sizeof a);
}
static bool shapeIn(const double r[4], int x, int y) {
    return x + 0.5 > r[0] && x + 0.5 < r[2] && y + 0.5 > r[1] && y + 0.5 < r[3];
}
// A pixel as a letter for the map printed when a picture is wrong: . background, R red, G green, Y half green over red, B blue.
static char shapeLetter(const uint8_t *p) {
    static const struct { char letter; uint8_t bgra[3]; } known[] = {
        {'.', {0, 0, 0}}, {'R', {0, 0, 255}}, {'G', {0, 128, 0}}, {'Y', {0, 128, 128}}, {'B', {255, 0, 0}},
    };
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
        if (abs(p[0] - known[i].bgra[0]) <= 2 && abs(p[1] - known[i].bgra[1]) <= 2 && abs(p[2] - known[i].bgra[2]) <= 2) return known[i].letter;
    return '?';
}
// The target's pixels against want(x, y); the wrong ones counted, the first named and, when any, the picture as a map of letters
// (every second pixel each way), the expected one beside it.
static void shapeCheck(id<MTLTexture> target, const char *what, void (^want)(int x, int y, uint8_t bgra[4])) {
    uint8_t got[SHAPE * SHAPE * 4];
    [target getBytes:got bytesPerRow:SHAPE * 4 fromRegion:MTLRegionMake2D(0, 0, SHAPE, SHAPE) mipmapLevel:0];
    uint32_t wrong = 0;
    for (int y = 0; y < SHAPE; y++)
        for (int x = 0; x < SHAPE; x++) {
            uint8_t w[4];
            want(x, y, w);
            const uint8_t *g = got + (y * SHAPE + x) * 4;
            bool off = false;
            for (int k = 0; k < 4; k++) off |= abs(g[k] - w[k]) > 2;
            if (off && !wrong++)
                say("shapes: %s: first wrong pixel (%d, %d): BGRA %u %u %u %u, expected %u %u %u %u", what, x, y, g[0], g[1], g[2], g[3],
                    w[0], w[1], w[2], w[3]);
        }
    say("shapes: %s: %u of %u pixels wrong", what, wrong, SHAPE * SHAPE);
    if (!wrong) return;
    fail("shapes: %s: %u pixels wrong", what, wrong);
    for (int y = 0; y < SHAPE; y += 2) {
        char line[2 * (SHAPE / 2) + 4], *p = line;
        for (int x = 0; x < SHAPE; x += 2) *p++ = shapeLetter(got + (y * SHAPE + x) * 4);
        *p++ = ' ', *p++ = ' ';
        for (int x = 0; x < SHAPE; x += 2) {
            uint8_t w[4];
            want(x, y, w);
            *p++ = shapeLetter(w);
        }
        *p = 0;
        say("shapes: %s", line);
    }
}
static bool shapeRun(id<MTLCommandBuffer> cb, const char *what) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted && !cb.error) return true;
    fail("shapes: %s: status %lu, %s", what, (unsigned long)cb.status, why(cb.error));
    return false;
}

static void testShapes(struct scene *s) {
    id<MTLFunction> coverage = function(s->library, @"dd_probe_coverage", MTLFunctionTypeFragment);
    id<MTLFunction> cover = function(s->library, @"dd_probe_cover", MTLFunctionTypeFragment);
    if (!coverage || !cover) return;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SHAPE height:SHAPE
                                                                             mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [s->device newTextureWithDescriptor:td];
    // QuartzCore's coverage attachment is memoryless: it lives only in the pass (the bridge keeps it as a private texture).
    td.pixelFormat = MTLPixelFormatR16Float;
    td.storageMode = MTLStorageModeMemoryless;
    id<MTLTexture> mask = [s->device newTextureWithDescriptor:td];
    td.pixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> stencil = [s->device newTextureWithDescriptor:td];
    if (!target || !mask || !stencil) {
        fail("shapes: textures: %s", why(nil));
        return;
    }
    NSError *error = nil;

    // (1) Coverage in a float attachment, read back by framebuffer fetch.
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = s->vertex;
    d.fragmentFunction = coverage;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
    d.colorAttachments[1].pixelFormat = MTLPixelFormatR16Float;
    d.colorAttachments[1].blendingEnabled = YES;
    d.colorAttachments[1].sourceRGBBlendFactor = d.colorAttachments[1].sourceAlphaBlendFactor = MTLBlendFactorOne;
    d.colorAttachments[1].destinationRGBBlendFactor = d.colorAttachments[1].destinationAlphaBlendFactor = MTLBlendFactorOne;
    id<MTLRenderPipelineState> add = [s->device newRenderPipelineStateWithDescriptor:d error:&error];
    d.fragmentFunction = cover;
    d.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    d.colorAttachments[0].blendingEnabled = YES;
    d.colorAttachments[0].sourceRGBBlendFactor = d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    d.colorAttachments[0].destinationRGBBlendFactor = d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    d.colorAttachments[1].blendingEnabled = NO;
    id<MTLRenderPipelineState> paint = add ? [s->device newRenderPipelineStateWithDescriptor:d error:&error] : nil;
    if (!add || !paint) {
        fail("shapes: coverage pipelines: %s", why(error));
        return;
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    pass.colorAttachments[1].texture = mask;
    pass.colorAttachments[1].loadAction = MTLLoadActionClear;
    pass.colorAttachments[1].storeAction = MTLStoreActionDontCare;
    pass.colorAttachments[1].clearColor = MTLClearColorMake(0, 0, 0, 0);
    const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1}, blue[4] = {0, 0, 1, 1};
    const float plus[4] = {1, 0, 0, 0}, minus[4] = {-1, 0, 0, 0}, half[4] = {0.5f, 0, 0, 0};
    float outer[6][2], inner[6][2], second[6][2];
    shapeSquare(outer, SHAPE_OUTER, true);
    shapeSquare(inner, SHAPE_INNER, true);
    shapeSquare(second, SHAPE_SECOND, true);
    const MTLViewport viewport = {0, 0, SHAPE, SHAPE, 0, 1};
    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setViewport:viewport];
    [e setRenderPipelineState:add];   // the ring: +1 outside, -1 inside
    [e setVertexBytes:outer length:sizeof outer atIndex:0];
    [e setFragmentBytes:plus length:sizeof plus atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [e setVertexBytes:inner length:sizeof inner atIndex:0];
    [e setFragmentBytes:minus length:sizeof minus atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [e setRenderPipelineState:paint];   // covered over its bounds, red
    [e setVertexBytes:outer length:sizeof outer atIndex:0];
    [e setFragmentBytes:red length:sizeof red atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [e setRenderPipelineState:add];   // the second shape at half coverage
    [e setVertexBytes:second length:sizeof second atIndex:0];
    [e setFragmentBytes:half length:sizeof half atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [e setRenderPipelineState:paint];   // covered, green
    [e setFragmentBytes:green length:sizeof green atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [e endEncoding];
    if (!shapeRun(cb, "coverage")) return;
    shapeCheck(target, "coverage by blending and framebuffer fetch", ^(int x, int y, uint8_t w[4]) {
        const bool ring = shapeIn(SHAPE_OUTER, x, y) && !shapeIn(SHAPE_INNER, x, y);
        w[0] = 0, w[1] = 0, w[2] = ring ? 255 : 0, w[3] = 255;
        if (shapeIn(SHAPE_SECOND, x, y)) w[1] = 128, w[2] = ring ? 128 : 0;   // half green over it
    });

    // (2) Stencil then cover, front and back faces with different ops.
    d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = s->vertex;
    d.fragmentFunction = s->fragment;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
    d.depthAttachmentPixelFormat = d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> mark = [s->device newRenderPipelineStateWithDescriptor:d error:&error];
    d.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    id<MTLRenderPipelineState> fill = mark ? [s->device newRenderPipelineStateWithDescriptor:d error:&error] : nil;
    MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
    ds.depthCompareFunction = MTLCompareFunctionAlways;
    ds.depthWriteEnabled = NO;
    ds.frontFaceStencil.stencilCompareFunction = ds.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
    ds.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
    ds.backFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementClamp;
    id<MTLDepthStencilState> count = [s->device newDepthStencilStateWithDescriptor:ds];
    ds = [MTLDepthStencilDescriptor new];
    ds.frontFaceStencil.stencilCompareFunction = ds.backFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
    id<MTLDepthStencilState> where = [s->device newDepthStencilStateWithDescriptor:ds];
    if (!mark || !fill || !count || !where) {
        fail("shapes: stencil pipelines and states: %s", why(error));
        return;
    }
    float path[12][2], bounds[6][2];
    shapeSquare(path, SHAPE_OUTER, true);           // counter-clockwise
    shapeSquare(path + 6, SHAPE_INNER, false);      // clockwise, drawn after it
    shapeSquare(bounds, SHAPE_OUTER, true);
    for (int round = 0; round < 2; round++) {
        const bool ccwFront = round == 0;
        pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        pass.depthAttachment.texture = pass.stencilAttachment.texture = stencil;
        pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
        pass.stencilAttachment.clearStencil = 0;
        cb = [s->queue commandBuffer];
        e = [cb renderCommandEncoderWithDescriptor:pass];
        [e setViewport:viewport];
        [e setCullMode:MTLCullModeNone];
        [e setFrontFacingWinding:ccwFront ? MTLWindingCounterClockwise : MTLWindingClockwise];
        [e setRenderPipelineState:mark];
        [e setDepthStencilState:count];
        [e setVertexBytes:path length:sizeof path atIndex:0];
        [e setFragmentBytes:blue length:sizeof blue atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        [e setRenderPipelineState:fill];
        [e setDepthStencilState:where];
        [e setStencilReferenceValue:0];
        [e setVertexBytes:bounds length:sizeof bounds atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e endEncoding];
        if (!shapeRun(cb, "stencil")) return;
        // Counter-clockwise front: the outer square +1, the inner -1, the ring left 1. Clockwise front: the outer square's back face
        // clamps at 0, the inner's front face then makes the hole 1.
        shapeCheck(target, ccwFront ? "stencil, counter-clockwise front faces" : "stencil, clockwise front faces", ^(int x, int y, uint8_t w[4]) {
            const bool ring = shapeIn(SHAPE_OUTER, x, y) && !shapeIn(SHAPE_INNER, x, y), hole = shapeIn(SHAPE_INNER, x, y);
            const bool lit = ccwFront ? ring : hole;
            w[0] = lit ? 255 : 0, w[1] = 0, w[2] = 0, w[3] = 255;
        });
    }
}

static void usage(void) {
    fprintf(stderr, "usage: avf-metal-probe [-s | -S | -m] [-b BUNDLE] [-p PORT] [-t crkfxpvlwReEHhyFS] [-n ROUNDS] [-f FRAMES] [-d SECONDS] "
            "[-r RATE]\n");
    exit(2);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundle = "/Library/GPUBundles/AVFRemoteMetal.bundle", *tests = "crkxp";
        unsigned port = 0, rounds = 200, frames = 120, seconds = 30, wSeconds = 0, rate = 30;
        char from = 0;   // 0 the bundle's entry, 's' Metal's system device, 'S' the system-device entry, 'm' this machine's own (gp50)
        for (int c; (c = getopt(argc, argv, "msSb:p:t:n:f:d:r:h")) != -1;) {
            switch (c) {
            case 's': case 'S': case 'm': from = (char)c; break;
            case 'b': bundle = optarg; break;
            case 'p': port = (unsigned)strtoul(optarg, NULL, 0); break;
            case 't': tests = optarg; break;
            case 'n': rounds = (unsigned)strtoul(optarg, NULL, 0); break;
            case 'f': frames = (unsigned)strtoul(optarg, NULL, 0); break;
            case 'd': seconds = wSeconds = (unsigned)strtoul(optarg, NULL, 0); break;
            case 'r': rate = (unsigned)strtoul(optarg, NULL, 0); break;
            default: usage();
            }
        }
        if (optind != argc) usage();
        if (port) setenv("AVF_GPU_PORT", [NSString stringWithFormat:@"%u", port].UTF8String, 1);
        const char *portText = getenv("AVF_GPU_PORT");
        struct scene s = {0};
        const uint64_t t0 = nowUs();
        bool loaded = false, local = false;
        if (from == 'm') {   // gp50: Apple's Metal, for the window test's round trips
            s.device = MTLCreateSystemDefaultDevice();
            if (!s.device) fail("MTLCreateSystemDefaultDevice: no device");
            else if (strspn(tests, "wRS") != strlen(tests)) fail("-m runs -t w, R and S only (the other tests need the bundle)");
            else local = true;
        } else if (from == 's') {
            say("asking Metal for the system device (the app must be serving: DarwinDroid with --es gpuserver %s)",
                portText ? portText : "5100");
            s.device = MTLCreateSystemDefaultDevice();
            if (!s.device) fail("MTLCreateSystemDefaultDevice: no device (is there a /var/db/AVFRemoteMetal.%s?)", getprogname());
            else loaded = loadBundle(bundle, true);
            if (loaded) {
                NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();
                // The frontend's one device; only then is asking the bundle for its device free of a second connection.
                const bool own = !strcmp(object_getClassName(s.device), "NativeBridgeMetalDevice") && createDevice() == s.device;
                say("system device %s (%s), registry id %#llx, %lu in MTLCopyAllDevices (this one %s), the bundle's own device: %s",
                    s.device.name.UTF8String, object_getClassName(s.device), (unsigned long long)s.device.registryID,
                    (unsigned long)all.count, [all containsObject:s.device] ? "among them" : "not among them", own ? "yes" : "no");
                if (!own) fail("the system device is not AVFRemoteMetal's");
                if (![all containsObject:s.device]) fail("the system device is not in MTLCopyAllDevices");
            }
        } else if ((loaded = loadBundle(bundle, false))) {
            say("waiting for the app (start DarwinDroid with --es gpuserver %s)", portText ? portText : "5100");
            s.device = from == 'S' ? systemDevice(0x5afe) : createDevice();
            if (!s.device) fail("%s: %s", from == 'S' ? "AVFRemoteMetalSystemDevice (no flag for this process?)" : "AVFRemoteMetalCreateDevice",
                                why(nil));
            if (s.device && from == 'S') {
                // What Metal's registration asks of a device beyond the protocol (AVFRemoteMetal.mm answers it where _MTLDevice does not).
                id device = s.device;
                SEL setWrapper = sel_registerName("_setDeviceWrapper:"), wrapper = sel_registerName("_deviceWrapper"),
                    port = sel_registerName("acceleratorPort");
                const bool answers = [device respondsToSelector:setWrapper] && [device respondsToSelector:wrapper] &&
                                     [device respondsToSelector:port];
                say("AVFRemoteMetalSystemDevice: %s (%s), registry id %#llx, registration calls %s", s.device.name.UTF8String,
                    object_getClassName(device), (unsigned long long)s.device.registryID, answers ? "answered" : "missing");
                if (!answers) fail("the system device lacks Metal's registration calls");
                if (s.device.registryID != 0x5afe) fail("the system device's registry id is not the accelerator's");
            }
        }
        if ((loaded || local) && s.device) {
            {
                if (loaded) say("connected after %.1f s", (nowUs() - t0) / 1e6);
                if (![s.device conformsToProtocol:@protocol(MTLDevice)]) fail("the device does not conform to MTLDevice");
                uint8_t *pixels = malloc((size_t)WIDTH * HEIGHT * 4);
                if (pixels && (local ? setupLocal(&s) : setup(&s))) {
                    for (const char *t = tests; *t; t++) {
                        switch (*t) {
                        case 'c': testRender(&s, pixels); break;
                        case 'r': testRoundTrips(&s, rounds); break;
                        case 'k': testCompute(&s); break;
                        case 'f': testLinked(&s, pixels); break;
                        case 'x': testExtendedRange(&s); break;
                        case 'p': testPresent(&s, frames); break;
                        case 'v': testRefusedView(&s); break;
                        case 'l': testLayer(&s); break;
                        case 'w': testWindow(&s, frames, wSeconds, rate); break;
                        case 'R': testRendererLoop(&s, frames, wSeconds, rate); break;   // gp50
                        case 'H': testPair(&s, true); break;
                        case 'h': testPair(&s, false); break;
                        case 'e': testExtendedLayer(&s); break;
                        case 'E': testExtendedWindow(&s, seconds); break;
                        case 'y': testVideo(&s); break;
                        case 'F': testFences(&s); break;   // task 12
                        case 'S': testShapes(&s); break;   // task 17
                        default: fail("unknown test '%c'", *t);
                        }
                    }
                }
                free(pixels);
                // AVF_METAL_PROBE_HOLD=PATH (run-metal-host-test.sh's apps, the apps' Metal device): the connection stays until PATH
                // exists (at most 120 s), so another process finds this one's port taken.
                const char *hold = getenv("AVF_METAL_PROBE_HOLD");
                if (hold && *hold) {
                    say("holding the connection until %s exists", hold);
                    fflush(stdout);
                    for (int i = 0; i < 2400 && access(hold, F_OK); i++) usleep(50000);
                }
                if (loaded) {
                    char text[4096];
                    report(text, sizeof text);
                    for (char *line = text, *next; *line; line = next) {
                        next = strchr(line, '\n');
                        if (next) *next++ = 0;
                        else next = line + strlen(line);
                        say("%s", line);
                    }
                    disconnect();
                }
            }
        }
        if (failures) say("FAIL (%d: %s)", failures, firstFailure);
        else say("PASS");
        fflush(stdout);
        // The frontend keeps its one device for the life of the process; after the disconnect no object of it may be touched.
        _exit(failures ? 1 : 0);
    }
}
