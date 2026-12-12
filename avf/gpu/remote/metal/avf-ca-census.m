// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// avf-ca-census: WS1a of avf/docs/reports/gpu-app-renderer.md. Runs QuartzCore's Metal renderer (the CA::OGL Metal context that
// WindowServer's compositor draws with) on the device of AVFRemoteMetal.bundle, whose work runs on the tablet's GPU, through the public
// CARenderer, on a small layer tree of our own, and reports what CA asked of the device that it could not have: the bridge calls that are
// still stubs, the Metal selectors the frontend lacks, and every function specialization and pipeline the frontend refused, with the
// function's name and its constants. That list is what WS1 (WindowServer on the remote device) needs. No WindowServer is involved.
//
//   avf-ca-census [-s | -S | -m] [-B] [-b BUNDLE] [-p PORT] [-f FRAMES] [-j DIR] [-o FILE.ppm]
//
// Where the device comes from, as avf-metal-probe:
//   (default)  AVFRemoteMetalCreateDevice, the bundle's own entry
//   -s         MTLCreateSystemDefaultDevice (phase 1c; needs the flag /var/db/AVFRemoteMetal.avf-ca-census)
//   -S         AVFRemoteMetalSystemDevice called directly (the Mac host test)
//   -m         the process's own Metal device, no bundle: on a Mac, its GPU, the reference the checks below were made against
//
// CA gives up on the first pipeline it cannot make (abort_with_payload in its pipeline creation), so the renderer runs in a child
// process and this one reports: it shows the child's output as it comes (with OS_ACTIVITY_DT_MODE, CA's own "Metal failed to ..." log
// lines are in it on a Mac; the child's abort handler also reads them from the unified log, which the tablet's guest needs), then
// reads the frontend's pipeline journal (SHENG_PHASE1_OBS/_SH/_OUT, NativeBridgeMetalFrontend.mm: one line per specialization, render
// and compute pipeline, written as it happens, so an abort keeps it) and prints the census: how the child ended,
// what was refused and why, the stubs reached, the selectors missing, and the WS1 list. The journal stays in DIR (default
// /tmp/avf-ca-census) as pipelines-obs5.log.
//
// The layer tree (512x384, sRGB, one CARenderer frame and FRAMES-1 more, default 2): a background; a solid layer; an image layer of four
// coloured quadrants; a rounded layer with a shadow; a backdrop layer that blurs stripes beneath it (CABackdropLayer with CA's gaussian
// blur filter); stripes blurred by a filter of their own; a text layer. After the frame, getBytes and coarse checks that hold on any
// correct renderer (colours at the centres, the rounded corner, the shadow's darkening, the blur's softened stripes, the text's ink);
// -o writes the frame as a PPM.
//
// QuartzCore reads the user default CADisableBackdrops once (+[CABackdropLayer initialize]) and with it YES commits every backdrop layer
// disabled: no capture, no blur, no pipeline for them, and the stripes beneath show through sharp. A guest image that once staged it in
// /Library/Preferences/.GlobalPreferences keeps it, and the backdrop check then failed for a reason that is not the device's (the tablet's
// WS1b census: the same 8 pipelines as a Mac census run with the default set). The census says where the default comes from and runs its
// renderer with -CADisableBackdrops NO (the argument domain, which no other domain overrides, nothing written); -B keeps the system's.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreGraphics/CoreGraphics.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <getopt.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum { W = 512, H = 384 };
static const char *const CHILD = "AVF_CA_CENSUS_CHILD";
static const char *const JOURNAL = "pipelines-obs5.log";

static id<MTLDevice> (*createDevice)(void);
static id<MTLDevice> (*systemDevice)(uint64_t);
static const char *(*lastError)(void);
static size_t (*report)(char *, size_t);
static void (*disconnect)(void);
static size_t (*workSince)(char *, size_t);   // optional: an older bundle has no breakdown of a frame

static int failures, checks;
static char firstFailure[240];

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    printf("avf-ca-census: ");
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
static const char *why(void) { return lastError && lastError()[0] ? lastError() : "no reason given"; }
static uint64_t nowUs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

// This process's own share of a stretch of time (getrusage, every thread): CPU time, page faults that read the disk (XNU's pageins)
// and the others, block reads, context switches. WS1 part 4's first frame of a boot took 3.6 s, of which 0.5 s waited for the app,
// and the same frame took 0.25 s in a second census of the same boot: only what outlives a process (the guest's file cache, the
// daemons') differs, and this line tells CPU work from waiting on the disk.
static struct rusage usageNow(void) {
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return r;
}
static double ms(struct timeval t) { return t.tv_sec * 1e3 + t.tv_usec / 1e3; }
static void sayUsage(const char *what, const struct rusage *before) {
    const struct rusage now = usageNow();
    say("%s: this process: CPU %.1f ms (user %.1f, system %.1f); %ld page faults from the disk, %ld others; %ld block reads; "
        "%ld waits, %ld preemptions", what, ms(now.ru_utime) - ms(before->ru_utime) + ms(now.ru_stime) - ms(before->ru_stime),
        ms(now.ru_utime) - ms(before->ru_utime), ms(now.ru_stime) - ms(before->ru_stime), now.ru_majflt - before->ru_majflt,
        now.ru_minflt - before->ru_minflt, now.ru_inblock - before->ru_inblock, now.ru_nvcsw - before->ru_nvcsw,
        now.ru_nivcsw - before->ru_nivcsw);
}

// ---- the child: the device, the layer tree, the frame ----

static bool loadBundle(const char *path, bool loaded) {
    NSString *given = [NSString stringWithUTF8String:path];
    NSString *executable = [NSBundle bundleWithPath:given].executablePath ?: given;
    void *handle = dlopen(executable.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL | (loaded ? RTLD_NOLOAD : 0));
    if (!handle) {
        if (loaded) fail("%s is not loaded: the system device is not AVFRemoteMetal's", executable.UTF8String);
        else fail("dlopen %s: %s", executable.UTF8String, dlerror());
        return false;
    }
    createDevice = (id<MTLDevice> (*)(void))dlsym(handle, "AVFRemoteMetalCreateDevice");
    systemDevice = (id<MTLDevice> (*)(uint64_t))dlsym(handle, "AVFRemoteMetalSystemDevice");
    lastError = (const char *(*)(void))dlsym(handle, "AVFRemoteMetalLastError");
    report = (size_t (*)(char *, size_t))dlsym(handle, "AVFRemoteMetalReport");
    disconnect = (void (*)(void))dlsym(handle, "AVFRemoteMetalDisconnect");
    workSince = (size_t (*)(char *, size_t))dlsym(handle, "AVFRemoteMetalWorkSince");
    if (!createDevice || !systemDevice || !lastError || !report || !disconnect) {
        fail("%s lacks the AVFRemoteMetal entry points", executable.UTF8String);
        return false;
    }
    say("bundle %s", executable.UTF8String);
    return true;
}

static void printReport(void) {
    if (!report) return;
    char text[8192];
    report(text, sizeof text);
    for (char *line = text, *next; *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        else next = line + strlen(line);
        say("%s", line);
    }
}

// CA's own words from the unified log (OSLogStore, the current process's entries; OSLog.framework is opened here, not linked): the
// tablet's guest showed none of them on stderr, OS_ACTIVITY_DT_MODE or not. The entries of Metal's and QuartzCore's subsystems, and
// any that says "Metal failed", the last 24 lines, each as "os_log: TEXT" (the parent adds them to what QuartzCore said).
static void printOwnLog(void) {
    if (!dlopen("/System/Library/Frameworks/OSLog.framework/OSLog", RTLD_NOW | RTLD_LOCAL)) return;
    Class store = NSClassFromString(@"OSLogStore");
    if (!store) return;
    @autoreleasepool {
        NSError *__autoreleasing error = nil;
        id current = ((id (*)(Class, SEL, NSInteger, NSError *__autoreleasing *))objc_msgSend)(
            store, sel_registerName("storeWithScope:error:"), 1 /* OSLogStoreCurrentProcessIdentifier */, &error);
        id entries = current ? ((id (*)(id, SEL, NSError *__autoreleasing *))objc_msgSend)(
                                   current, sel_registerName("entriesEnumeratorAndReturnError:"), &error)
                             : nil;
        if (!entries) {
            say("os_log: (the log of this process could not be read: %s)", error.localizedDescription.UTF8String ?: "no reason");
            return;
        }
        NSMutableArray<NSString *> *lines = [NSMutableArray array];
        for (id entry in entries) {
            NSString *text = [entry valueForKey:@"composedMessage"];
            NSString *subsystem = [entry respondsToSelector:sel_registerName("subsystem")] ? [entry valueForKey:@"subsystem"] : nil;
            if (![text isKindOfClass:[NSString class]]) continue;
            const bool ours = [subsystem isKindOfClass:[NSString class]] &&
                              ([subsystem hasPrefix:@"com.apple.Metal"] || [subsystem hasPrefix:@"com.apple.coreanimation"] ||
                               [subsystem hasPrefix:@"com.apple.QuartzCore"]);
            if (!ours && [text rangeOfString:@"Metal failed"].location == NSNotFound) continue;
            for (NSString *line in [text componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet])
                if (line.length) [lines addObject:line];
        }
        const NSUInteger from = lines.count > 24 ? lines.count - 24 : 0;
        if (!lines.count) say("os_log: (no entries of Metal or QuartzCore in the log of this process)");
        for (NSUInteger i = from; i < lines.count; i++) say("os_log: %s", lines[i].UTF8String);
    }
}

// The log read must not keep the abort from happening: after 10 s, the abort as it was.
static void onAbortTimeout(int sig) {
    (void)sig;
    sigset_t abort;
    sigemptyset(&abort);
    sigaddset(&abort, SIGABRT);
    signal(SIGABRT, SIG_DFL);
    sigprocmask(SIG_UNBLOCK, &abort, NULL);
    raise(SIGABRT);
}

// CA's abort: the bundle's counts while they can still be had (the stubs' first calls and the missing selectors are on stderr already),
// then what CA and Metal logged.
static void onAbort(int sig) {
    static const char head[] = "avf-ca-census: the renderer is aborting; the bridge's report at that point:\n";
    (void)!write(STDOUT_FILENO, head, sizeof head - 1);
    if (report) {
        static char text[8192];
        report(text, sizeof text);
        for (char *line = text, *next; *line; line = next) {   // each line under our name, as printReport's
            next = strchr(line, '\n');
            next = next ? next + 1 : line + strlen(line);
            (void)!write(STDOUT_FILENO, "avf-ca-census: ", 15);
            (void)!write(STDOUT_FILENO, line, (size_t)(next - line));
        }
    }
    signal(SIGALRM, onAbortTimeout);
    alarm(10);
    printOwnLog();
    signal(sig, SIG_DFL);
    raise(sig);
}

static CGColorSpaceRef srgb(void) {
    static CGColorSpaceRef space;
    if (!space) space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return space;
}
static CGColorRef color(double r, double g, double b) {
    const CGFloat c[4] = {r, g, b, 1};
    return CGColorCreate(srgb(), c);   // released by the caller (the layer keeps its own reference)
}
static void setBackground(CALayer *layer, double r, double g, double b) {
    CGColorRef c = color(r, g, b);
    layer.backgroundColor = c;
    CGColorRelease(c);
}

// An image of our own, w x h, from a function of the pixel (row 0 at the top).
static CGImageRef image(int w, int h, void (^paint)(int x, int y, uint8_t rgb[3])) {
    CGContextRef ctx = CGBitmapContextCreate(NULL, w, h, 8, (size_t)w * 4, srgb(), (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    uint8_t *p = CGBitmapContextGetData(ctx);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *px = p + ((size_t)y * w + x) * 4;
            paint(x, y, px);
            px[3] = 255;
        }
    CGImageRef out = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    return out;
}

// CA's own gaussian blur filter (QuartzCore's CAFilter: no Core Image), or nil.
static id blurFilter(double radius) {
    Class cls = NSClassFromString(@"CAFilter");
    if (![cls respondsToSelector:@selector(filterWithType:)]) return nil;
    id filter = ((id (*)(Class, SEL, NSString *))objc_msgSend)(cls, @selector(filterWithType:), @"gaussianBlur");
    [filter setValue:@(radius) forKey:@"inputRadius"];
    return filter;
}

// The frame's geometry (points = pixels; the root is flipped, so y grows downwards as in the texture).
static const CGRect SOLID = {{24, 24}, {128, 96}}, PICTURE = {{176, 24}, {128, 96}}, ROUND = {{328, 24}, {128, 96}};
static const CGRect STRIPES = {{24, 152}, {464, 72}}, BACKDROP = {{136, 152}, {240, 72}};
static const CGRect SOFT = {{24, 240}, {224, 64}}, TEXT = {{264, 240}, {224, 64}};
static const uint8_t BG[3] = {51, 102, 153};
static const uint8_t QUADRANT[4][3] = {{255, 204, 0}, {0, 64, 255}, {255, 0, 255}, {0, 255, 255}};   // TL, TR, BL, BR

static bool backdropMade;
static bool backdropsDisabled;   // CADisableBackdrops as the renderer's QuartzCore reads it

static CALayer *layerTree(void) {
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, W, H);
    root.geometryFlipped = YES;
    root.opaque = YES;
    setBackground(root, BG[0] / 255.0, BG[1] / 255.0, BG[2] / 255.0);

    CALayer *solid = [CALayer layer];
    solid.frame = SOLID;
    setBackground(solid, 1, 0, 0);
    [root addSublayer:solid];

    CALayer *picture = [CALayer layer];
    picture.frame = PICTURE;
    CGImageRef quadrants = image(128, 96, ^(int x, int y, uint8_t rgb[3]) { memcpy(rgb, QUADRANT[(y >= 48) * 2 + (x >= 64)], 3); });
    picture.contents = (__bridge id)quadrants;
    CGImageRelease(quadrants);
    picture.contentsGravity = kCAGravityResize;
    [root addSublayer:picture];

    CALayer *round = [CALayer layer];
    round.frame = ROUND;
    setBackground(round, 0, 1, 0);
    round.cornerRadius = 24;
    CGColorRef black = color(0, 0, 0);
    round.shadowColor = black;
    CGColorRelease(black);
    round.shadowOpacity = 1;
    round.shadowRadius = 6;
    round.shadowOffset = CGSizeMake(8, 8);
    [root addSublayer:round];

    CGImageRef stripes = image(464, 72, ^(int x, int y, uint8_t rgb[3]) { (void)y; memset(rgb, (x / 8) & 1 ? 255 : 0, 3); });
    CALayer *sharp = [CALayer layer];
    sharp.frame = STRIPES;
    sharp.contents = (__bridge id)stripes;
    [root addSublayer:sharp];
    Class backdropClass = NSClassFromString(@"CABackdropLayer");
    id blur = blurFilter(12);
    if (backdropClass && blur) {
        CALayer *backdrop = [backdropClass layer];
        backdrop.frame = BACKDROP;
        backdrop.filters = @[ blur ];
        if ([backdrop respondsToSelector:@selector(setWindowServerAware:)]) [backdrop setValue:@NO forKey:@"windowServerAware"];
        if ([backdrop respondsToSelector:@selector(setEnabled:)]) [backdrop setValue:@YES forKey:@"enabled"];
        [root addSublayer:backdrop];
        backdropMade = true;
    } else {
        say("no CABackdropLayer or CAFilter in this QuartzCore: the backdrop is left out");
    }

    CALayer *soft = [CALayer layer];
    soft.frame = SOFT;
    soft.contents = (__bridge id)stripes;
    soft.contentsGravity = kCAGravityResize;
    if (blur) soft.filters = @[ blurFilter(6) ];
    [root addSublayer:soft];
    CGImageRelease(stripes);

    CATextLayer *text = [CATextLayer layer];
    text.frame = TEXT;
    text.string = @"AVF 0123";
    text.font = (__bridge CFTypeRef) @"Helvetica";
    text.fontSize = 40;
    CGColorRef white = color(1, 1, 1);
    text.foregroundColor = white;
    CGColorRelease(white);
    text.alignmentMode = kCAAlignmentCenter;
    text.contentsScale = 1;
    [root addSublayer:text];
    return root;
}

// ---- checks on the frame ----
//
// The frame is BGRA with CARenderer's orientation: row 0 of the texture is the bottom of the layer tree (as GL's), the same on this Mac's
// GPU, where the checks were made, and on any device, since CA's own projection decides it. x, y below are the tree's (y downwards).

static const uint8_t *pixelAt(const uint8_t *frame, int x, int y) { return frame + ((size_t)(H - 1 - y) * W + x) * 4; }
static int luma(const uint8_t *p) { return (p[2] * 3 + p[1] * 6 + p[0]) / 10; }

static void checkColour(const uint8_t *frame, const char *what, int x, int y, const uint8_t rgb[3], int tolerance) {
    const uint8_t *p = pixelAt(frame, x, y);
    checks++;
    const bool ok = abs(p[2] - rgb[0]) <= tolerance && abs(p[1] - rgb[1]) <= tolerance && abs(p[0] - rgb[2]) <= tolerance;
    if (ok) say("check %s at %d,%d: ok (%u %u %u)", what, x, y, p[2], p[1], p[0]);
    else fail("check %s at %d,%d: %u %u %u, expected %u %u %u (+-%d)", what, x, y, p[2], p[1], p[0], rgb[0], rgb[1], rgb[2], tolerance);
}

// The largest step between neighbours along row y from x0 to x1, and the row's mean (red channel; the stripes are grey).
static void rowSteps(const uint8_t *frame, int y, int x0, int x1, int *step, int *mean) {
    int big = 0;
    long sum = 0;
    for (int x = x0; x <= x1; x++) {
        const int v = pixelAt(frame, x, y)[2];
        sum += v;
        if (x > x0) big = MAX(big, abs(v - pixelAt(frame, x - 1, y)[2]));
    }
    *step = big;
    *mean = (int)(sum / (x1 - x0 + 1));
}

static void checkFrame(const uint8_t *frame) {
    checkColour(frame, "background", 8, 8, BG, 3);
    checkColour(frame, "background", 256, 360, BG, 3);
    checkColour(frame, "solid layer", (int)CGRectGetMidX(SOLID), (int)CGRectGetMidY(SOLID), (const uint8_t[3]){255, 0, 0}, 3);
    const char *names[4] = {"image top left", "image top right", "image bottom left", "image bottom right"};
    for (int q = 0; q < 4; q++)
        checkColour(frame, names[q], (int)PICTURE.origin.x + 32 + 64 * (q & 1), (int)PICTURE.origin.y + 24 + 48 * (q >> 1), QUADRANT[q], 3);
    checkColour(frame, "rounded layer", (int)CGRectGetMidX(ROUND), (int)CGRectGetMidY(ROUND), (const uint8_t[3]){0, 255, 0}, 3);

    const uint8_t *corner = pixelAt(frame, (int)ROUND.origin.x + 2, (int)ROUND.origin.y + 2);
    checks++;
    if (corner[1] < 128) say("check rounded corner: ok (green %u outside the radius)", corner[1]);
    else fail("check rounded corner: green %u at its top left, square corner", corner[1]);

    const int bgLuma = luma((const uint8_t[4]){BG[2], BG[1], BG[0], 255});
    const uint8_t *shade = pixelAt(frame, (int)CGRectGetMaxX(ROUND) + 4, (int)CGRectGetMidY(ROUND));
    checks++;
    if (luma(shade) * 10 < bgLuma * 6) say("check shadow right of the rounded layer: ok (luma %d, background %d)", luma(shade), bgLuma);
    else fail("check shadow right of the rounded layer: luma %d, background %d: no shadow", luma(shade), bgLuma);

    int step, mean;
    const int stripesRow = (int)CGRectGetMidY(STRIPES);
    rowSteps(frame, stripesRow, (int)STRIPES.origin.x + 8, (int)BACKDROP.origin.x - 16, &step, &mean);
    checks++;
    if (step >= 200) say("check stripes beside the backdrop: ok (sharp, step %d)", step);
    else fail("check stripes beside the backdrop: step %d, expected sharp stripes (>= 200)", step);
    if (backdropMade) {
        rowSteps(frame, stripesRow, (int)BACKDROP.origin.x + 32, (int)CGRectGetMaxX(BACKDROP) - 32, &step, &mean);
        checks++;
        if (step <= 80 && mean >= 80 && mean <= 175) say("check backdrop blur: ok (step %d, mean %d)", step, mean);
        else fail("check backdrop blur: step %d, mean %d, expected soft stripes (step <= 80, mean 80..175)%s", step, mean,
                  backdropsDisabled ? "; CADisableBackdrops is YES, so CA drew no backdrop (run without -B)" : "");
    }
    rowSteps(frame, (int)CGRectGetMidY(SOFT), (int)SOFT.origin.x + 32, (int)CGRectGetMaxX(SOFT) - 32, &step, &mean);
    checks++;
    if (step <= 80 && mean >= 80 && mean <= 175) say("check filter blur: ok (step %d, mean %d)", step, mean);
    else fail("check filter blur: step %d, mean %d, expected soft stripes (step <= 80, mean 80..175)", step, mean);

    int ink = 0;
    for (int y = (int)TEXT.origin.y; y < (int)CGRectGetMaxY(TEXT); y++)
        for (int x = (int)TEXT.origin.x; x < (int)CGRectGetMaxX(TEXT); x++) {
            const uint8_t *p = pixelAt(frame, x, y);
            if (abs(p[2] - BG[0]) + abs(p[1] - BG[1]) + abs(p[0] - BG[2]) > 90) ink++;
        }
    checks++;
    if (ink >= 300) say("check text: ok (%d pixels of ink)", ink);
    else fail("check text: %d pixels of ink, expected at least 300", ink);
}

static void writePPM(const char *path, const uint8_t *frame) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        fail("%s: %s", path, strerror(errno));
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int y = 0; y < H; y++)   // upright: the tree's top row first
        for (int x = 0; x < W; x++) {
            const uint8_t *p = pixelAt(frame, x, y);
            const uint8_t rgb[3] = {p[2], p[1], p[0]};
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
    say("frame written to %s", path);
}

static void render(id<MTLDevice> device, unsigned frames, const char *ppm) {
    say("device %s (%s), registry id %#llx", device.name.UTF8String, object_getClassName(device), (unsigned long long)device.registryID);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [device newTextureWithDescriptor:d];
    if (!queue || !target) {
        fail("%s: %s", queue ? "the target texture" : "the command queue", why());
        return;
    }
    const uint64_t made = nowUs();
    struct rusage use = usageNow();
    CARenderer *renderer = [CARenderer rendererWithMTLTexture:target
                                                      options:@{kCARendererMetalCommandQueue : queue, kCARendererColorSpace : (__bridge id)srgb()}];
    if (!renderer) {
        fail("CARenderer rendererWithMTLTexture: no renderer");
        return;
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer *root = layerTree();
    renderer.layer = root;
    renderer.bounds = CGRectMake(0, 0, W, H);
    [CATransaction commit];
    [CATransaction flush];
    say("CARenderer %p on the device in %.1f ms; layer tree of %lu layers; rendering %u frame(s)", (__bridge void *)renderer,
        (nowUs() - made) / 1e3, (unsigned long)root.sublayers.count + 1, frames);
    sayUsage("the renderer and its layer tree", &use);
    char work[512];
    if (workSince) workSince(work, sizeof work);   // from here on
    for (unsigned f = 1; f <= frames; f++) {
        const uint64_t t0 = nowUs();
        use = usageNow();
        [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
        [renderer addUpdateRect:renderer.bounds];
        [renderer render];
        [renderer endFrame];
        // CA committed its work to our queue; a command buffer after it completes after it.
        id<MTLCommandBuffer> after = [queue commandBuffer];
        [after commit];
        [after waitUntilCompleted];
        say("frame %u: rendered in %.1f ms (status %ld%s%s)", f, (nowUs() - t0) / 1e3, (long)after.status, after.error ? ": " : "",
            after.error ? after.error.localizedDescription.UTF8String : "");
        if (workSince && workSince(work, sizeof work)) say("frame %u: %s", f, work);
        char what[32];
        snprintf(what, sizeof what, "frame %u", f);
        sayUsage(what, &use);
    }
    uint8_t *frame = malloc((size_t)W * H * 4);
    [target getBytes:frame bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    checkFrame(frame);
    if (ppm) writePPM(ppm, frame);
    free(frame);
}

// What the device answers to the questions that choose CA's shaders: isFramebufferReadSupported (QuartzCore's fc_framebuffer_fetch,
// AVF_GPU_FRAMEBUFFER_FETCH overrides it) and the GPU families.
static void printAnswers(id<MTLDevice> device) {
    const SEL fetch = sel_registerName("isFramebufferReadSupported");
    const char *read = [device respondsToSelector:fetch] ? (((BOOL (*)(id, SEL))objc_msgSend)(device, fetch) ? "yes" : "no") : "not answered";
    static const long families[] = {1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 1009, 1010, 2002, 3001, 3002, 3003, 5001, 5002};
    char list[256] = "";
    size_t at = 0;
    for (size_t i = 0; i < sizeof families / sizeof *families && at < sizeof list - 8; i++)
        if ([device supportsFamily:(MTLGPUFamily)families[i]]) at += (size_t)snprintf(list + at, sizeof list - at, " %ld", families[i]);
    say("device answers: isFramebufferReadSupported %s; supportsFamily:%s", read, at ? list : " none");
}

// The renderer's device, or nil (the failure said why). From here on an abort prints the bridge's report first.
static id<MTLDevice> openDevice(char from, const char *bundle) {
    id<MTLDevice> device = nil;
    if (from == 'm') {
        device = MTLCreateSystemDefaultDevice();
        if (!device) fail("MTLCreateSystemDefaultDevice: no device");
    } else if (from == 's') {
        device = MTLCreateSystemDefaultDevice();
        if (!device) fail("MTLCreateSystemDefaultDevice: no device (is there a /var/db/AVFRemoteMetal.%s?)", getprogname());
        else if (!loadBundle(bundle, true)) device = nil;
        else if (createDevice() != device) {   // the frontend's one device: asking for it again opens nothing
            fail("the system device is not AVFRemoteMetal's");
            device = nil;
        }
    } else if (loadBundle(bundle, false)) {
        device = from == 'S' ? systemDevice(0x5afe) : createDevice();
        if (!device) fail("%s: %s", from == 'S' ? "AVFRemoteMetalSystemDevice (no flag for this process?)" : "AVFRemoteMetalCreateDevice", why());
    }
    if (device) signal(SIGABRT, onAbort);
    return device;
}

// ---- the parent: the census ----

struct list {
    char **items;
    unsigned count;
};
static void add(struct list *l, const char *text, size_t n) {
    for (unsigned i = 0; i < l->count; i++)
        if (strlen(l->items[i]) == n && !strncmp(l->items[i], text, n)) return;
    l->items = realloc(l->items, sizeof *l->items * (l->count + 1));
    l->items[l->count++] = strndup(text, n);
}
static void sayList(const char *title, const struct list *l) {
    if (!l->count) {
        say("%s: none", title);
        return;
    }
    say("%s (%u):", title, l->count);
    // A long item (a specialization's constants) wraps at spaces, its continuation lines indented further.
    for (unsigned i = 0; i < l->count; i++) {
        const char *s = l->items[i];
        for (bool first = true; *s; first = false) {
            size_t n = strlen(s);
            if (n > 150) {
                size_t cut = 150;
                while (cut > 40 && s[cut] != ' ') cut--;
                n = s[cut] == ' ' ? cut : 150;
            }
            say("%s%.*s", first ? "  " : "      ", (int)n, s);
            s += n;
            while (*s == ' ') s++;
        }
    }
}

// The 8 stubs whose zero answer is the right one (an empty waiver list, no patch type, nothing purged, no binary archive: CA logs "Metal
// failed to load binary archive" and compiles without it, the Mac host test's census showed; no runtime metrics: the frontend's journal
// then leaves out the pipeline cache's counts); the rest of the stubs reached are what WS1 needs. (nmb_device_answer_selector was one
// until the census showed CA needs supportsFamily: from it; nmb-remote forwards it now.)
static bool answeredRight(const char *stub) {
    static const char *const right[] = {"nmb_device_family_waivers", "nmb_function_patch_type", "nmb_buffer_hold", "nmb_buffer_unhold",
                                        "nmb_texture_hold", "nmb_texture_unhold", "nmb_binary_archive_new", "nmb_device_runtime_metrics"};
    for (size_t i = 0; i < sizeof right / sizeof *right; i++)
        if (!strcmp(stub, right[i])) return true;
    return false;
}

// One journal line without QuartzCore's callers (" | qc ..."; they stay in the file).
static size_t withoutCallers(const char *line) {
    const char *qc = strstr(line, " | qc");
    return qc ? (size_t)(qc - line) : strcspn(line, "\n");
}

// Where CADisableBackdrops comes from for this process (the renderer's domains but the argument one), as a line.
static void reportBackdropDefault(bool keep) {
    static const char *const where[] = {"/Library/Preferences/.GlobalPreferences (every user)", "this user's .GlobalPreferences",
                                        "this user's ByHost .GlobalPreferences"};
    const CFStringRef key = CFSTR("CADisableBackdrops");
    NSMutableString *from = [NSMutableString string];
    for (size_t i = 0; i < 3; i++) {
        const CFStringRef user = i ? kCFPreferencesCurrentUser : kCFPreferencesAnyUser;
        const CFStringRef host = i == 2 ? kCFPreferencesCurrentHost : kCFPreferencesAnyHost;
        CFPropertyListRef v = CFPreferencesCopyValue(key, kCFPreferencesAnyApplication, user, host);
        if (v) {
            id value = (__bridge id)v;
            NSString *text = [value isKindOfClass:[NSNumber class]] ? ([value boolValue] ? @"YES" : @"NO") : [value description];
            [from appendFormat:@"%s%@ in %s", from.length ? "; " : "", text, where[i]];
            CFRelease(v);
        }
    }
    id effective = [[NSUserDefaults standardUserDefaults] objectForKey:(__bridge NSString *)key];
    if (!effective) say("CADisableBackdrops: not set (QuartzCore draws backdrop layers)");
    else
        say("CADisableBackdrops: %s here (%s); QuartzCore draws no backdrop layer with YES. The renderer runs %s",
            [effective boolValue] ? "YES" : "NO", from.length ? from.UTF8String : "this program's own domain",
            keep ? "with it (-B)" : "with -CADisableBackdrops NO (-B keeps it)");
}

static int parent(int argc, char **argv, const char *journalDir, bool keepBackdrops) {
    char path[4096];
    uint32_t size = sizeof path;
    if (_NSGetExecutablePath(path, &size)) {
        fprintf(stderr, "avf-ca-census: no executable path\n");
        return 2;
    }
    mkdir(journalDir, 0755);
    char journal[4200];
    snprintf(journal, sizeof journal, "%s/%s", journalDir, JOURNAL);
    unlink(journal);
    // The child's environment: ours, its mark, the frontend's journal, and os_log on stderr (CA's own words when it gives up).
    unsigned n = 0;
    while (environ[n]) n++;
    char **env = calloc(n + 6, sizeof *env);
    unsigned e = 0;
    for (unsigned i = 0; i < n; i++)
        if (strncmp(environ[i], "SHENG_PHASE1_", 13) && strncmp(environ[i], "OS_ACTIVITY_DT_MODE=", 20)) env[e++] = environ[i];
    char out[4200];
    snprintf(out, sizeof out, "SHENG_PHASE1_OUT=%s", journalDir);
    env[e++] = (char *)"AVF_CA_CENSUS_CHILD=1";
    env[e++] = (char *)"SHENG_PHASE1_OBS=1";
    env[e++] = (char *)"SHENG_PHASE1_SH=1";
    env[e++] = out;
    env[e++] = (char *)"OS_ACTIVITY_DT_MODE=1";

    int fds[2];
    if (pipe(fds)) {
        perror("avf-ca-census: pipe");
        return 2;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, fds[1]);
    pid_t pid;
    // The child's arguments: ours, then (without -B) CADisableBackdrops NO for NSUserDefaults' argument domain, past getopt's "--".
    reportBackdropDefault(keepBackdrops);
    char **args = calloc((size_t)argc + 4, sizeof *args);
    int a = 0;
    for (int i = 0; i < argc; i++) args[a++] = argv[i];
    if (!keepBackdrops) {
        args[a++] = (char *)"--";
        args[a++] = (char *)"-CADisableBackdrops";
        args[a++] = (char *)"NO";
    }
    const int spawned = posix_spawn(&pid, path, &actions, NULL, args, env);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    free(args);
    if (spawned) {
        fprintf(stderr, "avf-ca-census: posix_spawn %s: %s\n", path, strerror(spawned));
        return 2;
    }

    // The child's lines as they come, and what they say.
    struct list stubs = {0}, missing = {0}, said = {0};
    int pixelsOk = -1, pixelChecks = 0, pixelFailures = 0, frames = 0;
    FILE *in = fdopen(fds[0], "r");
    char *line = NULL;
    size_t cap = 0;
    int keepCA = 0;   // lines of CA's message after "Metal failed" (function=..., then the error)
    for (ssize_t got; (got = getline(&line, &cap, in)) > 0;) {
        fputs(line, stdout);
        fflush(stdout);
        const char *s;
        if ((s = strstr(line, "nmb-remote: ")) && strstr(line, " is not forwarded to the app (stub, first call)")) {
            s += strlen("nmb-remote: ");
            add(&stubs, s, strcspn(s, " "));
        } else if ((s = strstr(line, "AVFRemoteMetal: -[")) && strstr(line, "] is not implemented")) {
            s += strlen("AVFRemoteMetal: ");
            add(&missing, s, (size_t)(strstr(s, "] is not implemented") - s) + 1);
        } else if ((s = strstr(line, "avf-ca-census: os_log: "))) {   // the child's abort read them from the unified log
            s += strlen("avf-ca-census: os_log: ");
            while (*s == ' ' || *s == '\t') s++;
            if (*s != '(') add(&said, s, strcspn(s, "\n"));
        } else if ((s = strstr(line, "Metal failed to ")) || (keepCA && !strstr(line, "avf-ca-census: "))) {
            if (s) keepCA = 3;
            keepCA--;
            const char *text = s ? s : line;
            while (*text == ' ' || *text == '\t') text++;
            add(&said, text, strcspn(text, "\n"));
        }
        if (strstr(line, "avf-ca-census: check ")) pixelChecks++;
        if (strstr(line, "avf-ca-census: FAILED: check ")) pixelChecks++, pixelFailures++;
        if (strstr(line, "avf-ca-census: frame ") && strstr(line, ": rendered in ")) frames++;
    }
    free(line);
    fclose(in);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (pixelChecks) pixelsOk = pixelFailures == 0;

    say("---- census ----");
    if (WIFEXITED(status)) say("the renderer exited with status %d after %d frame(s)", WEXITSTATUS(status), frames);
    else if (WIFSIGNALED(status))
        say("the renderer was killed by signal %d%s after %d frame(s)", WTERMSIG(status),
            WTERMSIG(status) == SIGABRT ? " (SIGABRT: CA gave up, see what it said below)" : "", frames);

    // The frontend's journal: S specializations, R render and C compute pipelines; ok=0 is a refusal.
    unsigned made[3] = {0}, refused[3] = {0};
    struct list refusals = {0};
    FILE *j = fopen(journal, "r");
    if (j) {
        char *jl = NULL;
        size_t jcap = 0;
        for (ssize_t got; (got = getline(&jl, &jcap, j)) > 0;) {
            const int kind = jl[0] == 'S' ? 0 : jl[0] == 'R' ? 1 : jl[0] == 'C' ? 2 : -1;
            if (kind < 0 || jl[1] != ' ') continue;
            if (strstr(jl, " ok=0")) {
                refused[kind]++;
                // The useful part: from the name or the first " | " on, without the callers. A specialization's is the function, the
                // frontend's reason and every constant (name:MTLDataType:value bytes in hex, as the journal writes them).
                const char *from = kind == 0 ? strstr(jl, " name=") : strstr(jl, " | ");
                from = from ? from + 1 : jl;
                const size_t len = withoutCallers(from);
                char *item = NULL;
                const char *constants = kind == 0 ? strstr(from, " k=") : NULL, *reason = kind == 0 ? strstr(from, " err=") : NULL;
                if (constants && reason && constants < reason && reason < from + len) {
                    unsigned count = 1;
                    for (const char *c = constants + 3; c < reason; c++) count += *c == ' ';
                    asprintf(&item, "specialization %.*s, %u constants: %.*s; constants: %.*s", (int)(constants - from - 5), from + 5, count,
                             (int)(from + len - reason - 5), reason + 5, (int)(reason - constants - 3), constants + 3);
                } else {
                    asprintf(&item, "%s %.*s", kind == 0 ? "specialization" : kind == 1 ? "render pipeline" : "compute pipeline", (int)len, from);
                }
                if (item) add(&refusals, item, strlen(item));
                free(item);
            } else {
                made[kind]++;
            }
        }
        free(jl);
        fclose(j);
        say("journal %s: specializations %u made, %u refused; render pipelines %u made, %u refused; compute pipelines %u made, %u refused",
            journal, made[0], refused[0], made[1], refused[1], made[2], refused[2]);
    } else {
        say("no journal at %s (the device was not opened, or this frontend has no journal)", journal);
    }
    sayList("refused by the frontend", &refusals);
    sayList("what QuartzCore said", &said);
    sayList("stubs reached", &stubs);
    sayList("Metal selectors the frontend lacks", &missing);
    struct list needs = {0};
    for (unsigned i = 0; i < stubs.count; i++)
        if (!answeredRight(stubs.items[i])) add(&needs, stubs.items[i], strlen(stubs.items[i]));
    for (unsigned i = 0; i < missing.count; i++) add(&needs, missing.items[i], strlen(missing.items[i]));
    sayList("WS1 needs (stubs whose zero answer is not right, then missing selectors; the refusals above say where CA stopped)", &needs);
    if (pixelsOk < 0) say("pixels: not checked (the renderer did not get that far)");
    else say("pixels: %d checks, %d failed", pixelChecks, pixelFailures);
    const bool clean = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    say("DONE: %s", clean ? "CA rendered the frame and every check passed"
                          : WIFSIGNALED(status) ? "CA stopped; the list above is what it needed first" : "see the failures above");
    return clean ? 0 : 1;
}

static void usage(void) {
    fprintf(stderr, "usage: avf-ca-census [-s | -S | -m] [-B] [-b BUNDLE] [-p PORT] [-f FRAMES] [-j DIR] [-o FILE.ppm]\n");
    exit(2);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundle = "/Library/GPUBundles/AVFRemoteMetal.bundle", *journalDir = "/tmp/avf-ca-census", *ppm = NULL;
        unsigned port = 0, frames = 2;
        char from = 0;
        bool keepBackdrops = false;
        for (int c; (c = getopt(argc, argv, "sSmBb:p:f:j:o:h")) != -1;) {
            switch (c) {
            case 's': case 'S': case 'm': from = (char)c; break;
            case 'B': keepBackdrops = true; break;
            case 'b': bundle = optarg; break;
            case 'p': port = (unsigned)strtoul(optarg, NULL, 0); break;
            case 'f': frames = (unsigned)strtoul(optarg, NULL, 0); break;
            case 'j': journalDir = optarg; break;
            case 'o': ppm = optarg; break;
            default: usage();
            }
        }
        // The child's arguments end with "-- -CADisableBackdrops NO" (for NSUserDefaults' argument domain), which getopt leaves.
        if ((optind != argc && !getenv(CHILD)) || !frames) usage();
        if (!getenv(CHILD)) return parent(argc, argv, journalDir, keepBackdrops);

        if (port) setenv("AVF_GPU_PORT", [NSString stringWithFormat:@"%u", port].UTF8String, 1);
        const char *portText = getenv("AVF_GPU_PORT");
        if (from != 'm') say("waiting for the app (start DarwinDroid with --es gpuserver %s)", portText ? portText : "5100");
        const uint64_t t0 = nowUs();
        id<MTLDevice> device = openDevice(from, bundle);
        if (device) {
            say("device after %.1f s", (nowUs() - t0) / 1e6);
            printAnswers(device);
            backdropsDisabled = [[NSUserDefaults standardUserDefaults] boolForKey:@"CADisableBackdrops"];
            say("CADisableBackdrops as QuartzCore reads it here: %s", backdropsDisabled ? "YES (CA draws no backdrop layer)" : "NO");
            render(device, frames, ppm);
            printReport();
            if (disconnect) disconnect();
        }
        if (failures) say("FAIL (%d of %d checks or steps: %s)", failures, checks, firstFailure);
        else say("PASS (%d checks)", checks);
        fflush(stdout);
        _exit(failures ? 1 : 0);
    }
}
