// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// ws-frames: WindowServer's stand-in in the Mac host test of WS2 part 1 (avf-gpu-ws=2, metal/AVFRemoteMetal.mm, "the display"). It
// loads AVFRemoteMetal.bundle as ws-dry does, takes the device AVFRemoteMetalWindowServer answers once the gate has passed, and then
// draws as SkyLight does: frames composited into two IOSurfaces named 'CA Framebuffer' (the display's, which the app shows itself),
// each committed and waited for at waitUntilScheduled (a presentation), and a capture surface (read here on the CPU, as a guest
// screenshot is). Run with AVF_GPU_WS=2 and METAL2VULKAN_WAIT_SCHED_SURFACE=0 (as ws1 in run-metal-host-test.sh), against host-serve.
//   1. framebuffer A cleared to (0.2, 0.4, 0.6, 1), presented;
//   2. framebuffer B cleared to (0.8, 0.6, 0.4, 1) and the capture surface to (0.4, 0.2, 0.8, 1), presented;
//   3. the capture surface alone cleared to (0.6, 0.8, 0.2, 1), presented (nothing new for the display).
// It checks here: the framebuffers' guest pages still hold the pattern the CPU put there (no write-back), the capture surface's hold
// each clear (written back). What the app showed host-serve says (its overlay's last frame: B), and the status lines of the bundle
// (the display line: 2 framebuffers, 3 presentations, 2 shown, 1 with nothing new). Then it waits for the flag's trial to end the
// process (the watchdog, AVF_REMOTE_METAL_WATCHDOG_EXIT). WS_FRAMES_WRITTEN_BACK=1: the app is one before WS2, which refuses the
// display: the framebuffers must then be written back as with avf-gpu-ws=1 (A's pages (0.2, 0.4, 0.6, 1), B's (0.8, 0.6, 0.4, 1)).
// WS_FRAMES_SPLIT=K (WS2 part 4): frames as CoreAnimation commits one of more than 63 render targets, in pieces: a piece is its
// framebuffer cleared to a colour the frame does not end with and K - 1 more passes into a texture of its own, committed and waited
// for (a presentation the app must hold); then
//   1. A's piece (1, 0, 0), then A cleared to (0.2, 0.4, 0.6): the piece dropped, A shown;
//   2. B's piece (0, 1, 0), then B cleared to (0.8, 0.6, 0.4) with the capture surface: the piece dropped, B shown;
//   3. as above (nothing new);
//   4. A's piece (0.2, 0.8, 0.2) and then nothing for 300 ms: a whole frame, shown once the app has seen nothing more come;
//   5. B's piece (0.6, 0.2, 0.8), then A cleared to (0.8, 0.8, 0.2): B's piece was a whole frame, shown at A's pass, then A.
// So the overlay shows A, B, A (0.2, 0.8, 0.2), B (0.6, 0.2, 0.8), A (0.8, 0.8, 0.2), and never (1, 0, 0) or (0, 1, 0) (host-serve's
// line of centre pixels posted); the display line: 8 presentations, 3 shown, 1 with nothing new, 4 held.
// WS_FRAMES_KILLED=1 with WS_FRAMES_SPLIT (WS2 part 5, gp38's WindowServer restart): the process ends as `killall -9 WindowServer`
// ends it, in the middle of frames: after A's piece (a presentation the app holds), a command buffer of K passes into a texture of
// its own (CoreAnimation's offscreen passes: no framebuffer, so the hold goes on) committed and not waited for, and a third with
// another such pass encoded and never committed, it sends itself SIGKILL. The app's session ends with a presentation held, a command
// buffer in flight and one never committed; the next ws-frames, at once, is the restarted WindowServer.
// WS_FRAMES_UNTIL=PATH (the apps' Metal device, run-metal-host-test.sh's apps): after its frames it waits until PATH exists (or
// SECONDS), WindowServer while app processes come and go.
// WS_FRAMES_BURST=N (gp46, the app's lines of the display's bursts): after frame 3, N more frames into A and B by turns (A's and B's
// colours as above), then a pause of 1.2 s and B once more: the app's line for presentations 1 to N + 3 comes at that last one.
// WS_FRAMES_FLIGHT=N (gp48, frames in flight): after frame 3, N frames into A and B by turns as SkyLight ends them, commit and
// waitUntilScheduled with no waitUntilCompleted, each after WS_FRAMES_ENCODE_MS (30) of "encoding" (a sleep, the guest's CPU work
// for a frame); then the last one is waited for. It says how long a frame took from the first commit to the last one's return from
// waitUntilScheduled. With the mock's MOCK_NMB_RUN_MS (each command buffer's run) that is about encode + run when each presentation
// waits for its command buffer, and about the larger of the two when they go in flight. WS_FRAMES_FLIGHT_SWITCH=PATH: after half of
// them it writes 0 into PATH (the bundle's AVF_REMOTE_METAL_FLIGHT_FILE, as /var/db/AVFRemoteMetal.flight on the tablet) and waits
// 1.5 s, in which the watchdog reads it: the rest wait as before.
// gp49 (task 10, QuickTime's paused frame black: AVFRemoteMetal.mm, "detached layers"): ws-frames links QuartzCore, as WindowServer
// does, and says QuartzCore's debug option CA_DISABLE_DETACHED (by name) once the device was taken: the bundle sets it (1) unless
// told not to. WS_FRAMES_DETACH_SWITCH=PATH: after the frames it writes on into PATH (the bundle's AVF_REMOTE_METAL_DETACH_FILE, as
// /var/db/AVFRemoteMetal.detach on the tablet), waits 1.5 s, in which the watchdog reads it, and the option must be 0 then.
//
//   ws-frames BUNDLE_EXECUTABLE SECONDS
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <signal.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { WIDTH = 100, HEIGHT = 60, SIDE = 32 };   // 100 pixels: rows that IOSurface may pad

static IOSurfaceRef surface(const char *name, unsigned width, unsigned height) {
    NSDictionary *properties = @{(__bridge id)kIOSurfaceWidth : @(width), (__bridge id)kIOSurfaceHeight : @(height),
                                 (__bridge id)kIOSurfaceBytesPerElement : @4, (__bridge id)kIOSurfacePixelFormat : @0x42475241u};   // 'BGRA'
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    if (s) IOSurfaceSetValue(s, kIOSurfaceName, (__bridge CFStringRef)[NSString stringWithUTF8String:name]);
    return s;
}

static void fill(IOSurfaceRef s, uint8_t value) {
    IOSurfaceLock(s, 0, NULL);
    memset(IOSurfaceGetBaseAddress(s), value, IOSurfaceGetBytesPerRow(s) * IOSurfaceGetHeight(s));
    IOSurfaceUnlock(s, 0, NULL);
}

// Pixels of s (BGRA) that are not want; or, with want NULL, bytes that are not value.
static unsigned wrong(IOSurfaceRef s, const uint8_t *want, uint8_t value) {
    unsigned n = 0;
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *bytes = IOSurfaceGetBaseAddress(s);
    const size_t row = IOSurfaceGetBytesPerRow(s), width = IOSurfaceGetWidth(s), height = IOSurfaceGetHeight(s);
    for (size_t y = 0; y < height; y++)
        for (size_t x = 0; x < width; x++) {
            const uint8_t *px = bytes + y * row + x * 4;
            if (want) n += abs(px[0] - want[0]) > 1 || abs(px[1] - want[1]) > 1 || abs(px[2] - want[2]) > 1 || px[3] != want[3];
            else n += px[0] != value || px[1] != value || px[2] != value || px[3] != value;
        }
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    return n;
}

static void clear(id<MTLCommandBuffer> cb, id<MTLTexture> t, double r, double g, double b) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = t;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1.0);
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
}

// WS_FRAMES_SPLIT: a piece of a frame as CoreAnimation flushes one at its 64th render target: fb cleared, passes - 1 more passes
// into own (see the top).
static void piece(id<MTLCommandBuffer> cb, id<MTLTexture> fb, id<MTLTexture> own, unsigned passes, double r, double g, double b) {
    clear(cb, fb, r, g, b);
    for (unsigned i = 1; i < passes; i++) clear(cb, own, i % 2, 0.5, 0.25);
}

// QuartzCore's debug option CA_DISABLE_DETACHED (gp49): its index, looked up by name as the bundle does (-1: none), and its value.
static bool (*caGetDebugOption)(int);
static int detachOption(void) {
    const char *(*name)(int) = (const char *(*)(int))dlsym(RTLD_DEFAULT, "CAGetDebugOptionEnvVariableName");
    caGetDebugOption = (bool (*)(int))dlsym(RTLD_DEFAULT, "CAGetDebugOption");
    for (int i = 0; name && caGetDebugOption && i < 1024; i++) {
        const char *n = name(i);
        if (!n) break;
        if (!strcmp(n, "CA_DISABLE_DETACHED")) return i;
    }
    return -1;
}

// A frame as SkyLight's MetalContext ends one: commit and waitUntilScheduled (commitAndWaitUntilSubmitted), then the swap.
static bool present(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilScheduled];
    [cb waitUntilCompleted];
    return cb.status == MTLCommandBufferStatusCompleted;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: ws-frames BUNDLE_EXECUTABLE SECONDS\n");
        return 2;
    }
    void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    id<MTLDevice> (*windowServer)(uint64_t) = bundle ? (id<MTLDevice> (*)(uint64_t))dlsym(bundle, "AVFRemoteMetalWindowServer") : NULL;
    if (!windowServer) {
        printf("ws-frames: %s\n", bundle ? "the bundle lacks AVFRemoteMetalWindowServer" : dlerror());
        return 1;
    }
    uint64_t registry = 0;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"));
    if (service) {
        IORegistryEntryGetRegistryEntryID(service, &registry);
        IOObjectRelease(service);
    }
    bool ok = true;
    @autoreleasepool {
        id<MTLDevice> device = windowServer(registry);
        if (!device) {
            printf("ws-frames: no device (the gate failed?)\n");
            return 1;
        }
        const int detach = detachOption();   // gp49
        printf("ws-frames: QuartzCore's CA_DISABLE_DETACHED (debug option %d): %d once the device was taken\n", detach,
               detach >= 0 ? (int)caGetDebugOption(detach) : -1);
        IOSurfaceRef a = surface("CA Framebuffer", WIDTH, HEIGHT), b = surface("CA Framebuffer", WIDTH, HEIGHT);
        IOSurfaceRef capture = surface("SL.1:CaptureSurface", SIDE, SIDE);
        if (!a || !b || !capture) {
            printf("ws-frames: no IOSurface\n");
            return 1;
        }
        printf("ws-frames: framebuffers %ux%u, %zu bytes a row\n", WIDTH, HEIGHT, IOSurfaceGetBytesPerRow(a));
        fill(a, 0x10), fill(b, 0x10), fill(capture, 0x10);
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:WIDTH height:HEIGHT
                                                                                mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [device newTextureWithDescriptor:d iosurface:a plane:0];
        id<MTLTexture> tb = [device newTextureWithDescriptor:d iosurface:b plane:0];
        d.width = d.height = SIDE;
        id<MTLTexture> tc = [device newTextureWithDescriptor:d iosurface:capture plane:0];
        const char *split = getenv("WS_FRAMES_SPLIT");
        const unsigned passes = split ? (unsigned)atoi(split) : 0;
        d.width = d.height = 16;
        d.storageMode = MTLStorageModePrivate;
        id<MTLTexture> own = passes ? [device newTextureWithDescriptor:d] : nil;
        id<MTLCommandQueue> queue = ta && tb && tc && (!passes || own) ? [device newCommandQueue] : nil;
        if (!queue) {
            printf("ws-frames: a surface import, the texture or the queue was refused\n");
            return 1;
        }
        bool pieces = true;
        if (passes) printf("ws-frames: frames in pieces of %u render passes (WS_FRAMES_SPLIT)\n", passes);
        // 1. A, presented (after a piece of it).
        id<MTLCommandBuffer> cb;
        if (passes) {
            cb = [queue commandBuffer];
            piece(cb, ta, own, passes, 1, 0, 0);
            pieces &= present(cb);
        }
        const char *killed = getenv("WS_FRAMES_KILLED");
        if (passes && killed && *killed == '1') {
            cb = [queue commandBuffer];
            for (unsigned i = 0; i < passes; i++) clear(cb, own, i % 2, 0.5, 0.25);
            [cb commit];
            cb = [queue commandBuffer];
            clear(cb, own, 0, 0, 1);
            printf("ws-frames: killed in the middle of frames: a presentation held, a command buffer in flight, one never committed\n");
            fflush(stdout);
            kill(getpid(), SIGKILL);
        }
        cb = [queue commandBuffer];
        clear(cb, ta, 0.2, 0.4, 0.6);
        const bool one = present(cb);
        // 2. B and the capture surface, presented (after a piece of B).
        if (passes) {
            cb = [queue commandBuffer];
            piece(cb, tb, own, passes, 0, 1, 0);
            pieces &= present(cb);
        }
        cb = [queue commandBuffer];
        clear(cb, tb, 0.8, 0.6, 0.4);
        clear(cb, tc, 0.4, 0.2, 0.8);
        const bool two = present(cb);
        const uint8_t captured2[4] = {204, 51, 102, 255};   // (0.4, 0.2, 0.8, 1) in BGRA8Unorm
        const unsigned capture2 = wrong(capture, captured2, 0);
        // 3. The capture surface alone, presented: nothing new for the display.
        cb = [queue commandBuffer];
        clear(cb, tc, 0.6, 0.8, 0.2);
        const bool three = present(cb);
        const uint8_t captured3[4] = {51, 204, 153, 255};   // (0.6, 0.8, 0.2, 1)
        const unsigned capture3 = wrong(capture, captured3, 0);
        const char *burstSetting = getenv("WS_FRAMES_BURST");
        const unsigned burst = burstSetting ? (unsigned)atoi(burstSetting) : 0;
        if (burst) {
            bool burstOk = true;
            for (unsigned i = 0; i < burst; i++) {
                cb = [queue commandBuffer];
                if (i % 2) clear(cb, tb, 0.8, 0.6, 0.4);
                else clear(cb, ta, 0.2, 0.4, 0.6);
                burstOk &= present(cb);
            }
            usleep(1200000);
            cb = [queue commandBuffer];
            clear(cb, tb, 0.8, 0.6, 0.4);
            burstOk &= present(cb);
            printf("ws-frames: a burst of %u frames, a pause of 1.2 s, then B: %s\n", burst, burstOk ? "completed" : "FAILED");
            pieces &= burstOk;
        }
        const char *flightSetting = getenv("WS_FRAMES_FLIGHT"), *encodeSetting = getenv("WS_FRAMES_ENCODE_MS");
        const unsigned flights = flightSetting ? (unsigned)atoi(flightSetting) : 0;
        if (flights) {   // gp48 (see the top)
            const unsigned encodeMs = encodeSetting ? (unsigned)atoi(encodeSetting) : 30;
            bool flightOk = true;
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            const char *switchPath = getenv("WS_FRAMES_FLIGHT_SWITCH");
            for (unsigned i = 0; i < flights; i++) {
                if (switchPath && *switchPath && i == flights / 2) {
                    FILE *file = fopen(switchPath, "w");
                    if (file) fputs("0\n", file), fclose(file);
                    printf("ws-frames: %s says 0 after %u frames\n", switchPath, i);
                    fflush(stdout);
                    usleep(1500000);
                    clock_gettime(CLOCK_MONOTONIC, &t0);   // the time a frame takes, of the second half
                }
                usleep(encodeMs * 1000);
                cb = [queue commandBuffer];
                if (i % 2) clear(cb, tb, 0.8, 0.6, 0.4);
                else clear(cb, ta, 0.2, 0.4, 0.6);
                [cb commit];
                [cb waitUntilScheduled];
            }
            clock_gettime(CLOCK_MONOTONIC, &t1);
            [cb waitUntilCompleted];
            flightOk = cb.status == MTLCommandBufferStatusCompleted;
            const unsigned timed = switchPath && *switchPath ? flights - flights / 2 : flights;
            const double ms = ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / timed;
            printf("ws-frames: %u frames ended as SkyLight ends them (commit, waitUntilScheduled), %u ms of encoding each: %.1f ms a "
                   "frame; the last one %s\n", flights, encodeMs, ms, flightOk ? "completed" : "FAILED");
            pieces &= flightOk;
        }
        if (passes) {
            // 4. A whole frame in one piece, then nothing for a while.
            cb = [queue commandBuffer];
            piece(cb, ta, own, passes, 0.2, 0.8, 0.2);
            pieces &= present(cb);
            usleep(300000);
            // 5. B's whole frame in one piece, then A's next frame.
            cb = [queue commandBuffer];
            piece(cb, tb, own, passes, 0.6, 0.2, 0.8);
            pieces &= present(cb);
            cb = [queue commandBuffer];
            clear(cb, ta, 0.8, 0.8, 0.2);
            pieces &= present(cb);
            printf("ws-frames: frames in pieces %s\n", pieces ? "completed" : "FAILED");
        }
        const char *back = getenv("WS_FRAMES_WRITTEN_BACK");
        const bool writtenBack = back && *back == '1';
        const uint8_t frameA[4] = {153, 102, 51, 255}, frameB[4] = {102, 153, 204, 255};
        const unsigned keptA = writtenBack ? wrong(a, frameA, 0) : wrong(a, NULL, 0x10),
                       keptB = writtenBack ? wrong(b, frameB, 0) : wrong(b, NULL, 0x10);
        printf("ws-frames: 3 frames %s\n", one && two && three ? "completed" : "FAILED");
        if (writtenBack)
            printf("ws-frames: framebuffers A and B got their frames (written back, an app before WS2): %s (%u and %u pixels wrong)\n",
                   !keptA && !keptB ? "yes" : "NO", keptA, keptB);
        else
            printf("ws-frames: framebuffers A and B kept the CPU's pattern (not written back): %s (%u and %u pixels changed)\n",
                   !keptA && !keptB ? "yes" : "NO", keptA, keptB);
        printf("ws-frames: the capture surface got each clear (written back): %s (%u and %u pixels wrong)\n",
               !capture2 && !capture3 ? "yes" : "NO", capture2, capture3);
        bool detachOk = true;
        const char *detachSwitch = getenv("WS_FRAMES_DETACH_SWITCH");
        if (detachSwitch && *detachSwitch) {   // gp49 (see the top)
            FILE *file = fopen(detachSwitch, "w");
            if (file) fputs("on\n", file), fclose(file);
            usleep(1500000);
            const int now = detach >= 0 ? (int)caGetDebugOption(detach) : -1;
            detachOk = now == 0;
            printf("ws-frames: %s says on: CA_DISABLE_DETACHED %d 1.5 s later\n", detachSwitch, now);
        }
        ok = one && two && three && pieces && !keptA && !keptB && !capture2 && !capture3 && detachOk;
        printf("ws-frames: %s\n", ok ? "PASS" : "FAIL");
        fflush(stdout);
        // Until the trial ends the process (the watchdog), its status lines in between; WS_FRAMES_UNTIL=PATH: or until PATH exists.
        const char *until = getenv("WS_FRAMES_UNTIL");
        int waited = 0;
        for (; waited < atoi(argv[2]) * 20 && !(until && *until && !access(until, F_OK)); waited++) usleep(50000);
        if (until && *until && !access(until, F_OK)) printf("ws-frames: %s is there after %.1f s\n", until, waited / 20.0);
        else printf("ws-frames: still running after %s s\n", argv[2]);
        ta = tb = tc = own = nil;
        CFRelease(a), CFRelease(b), CFRelease(capture);
    }
    // As WindowServer, which never returns from main: exit() would run the bundle's C++ static destructors (its mutexes) while its
    // threads (the watchdog, the connection's) still run (ws2 default, with no trial to end the process, aborted so under TSan).
    fflush(stdout);
    _exit(ok ? 0 : 1);
}
