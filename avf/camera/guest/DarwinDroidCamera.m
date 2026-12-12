/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DarwinDroidCamera: the tablet's camera as the Mac's "Tablet Camera" (avf/docs/reports/camera.md).
 *
 * A CoreMediaIO camera extension, written against the public CMIOExtension API. It is not installed through the system extension
 * daemon (that wants a Developer ID team and a notarized app): launchd starts it from /Library/LaunchDaemons/dev.darwindroid.camera.plist
 * (../stage-guest.py), a job that subscribes to CoreMediaIO's extension event stream the way the system's own camera extensions do.
 * Its bundle (Info.plist with the CMIOExtension dictionary) is /Library/Application Support/DarwinDroid/DarwinDroidCamera.systemextension.
 *
 * It listens on AF_VSOCK port 5420 for the DarwinDroid app (GuestCamera.java; ../ddcam-wire.h). While a Mac app streams, the app has
 * the tablet's camera open and sends NV12 frames, which go out as sample buffers stamped with the guest's clock on arrival. While
 * no frame comes (no app, the permission not granted yet, the camera busy) the stream carries a dark frame ten times a second, so
 * that a Mac app shows a black picture instead of hanging; the tablet's microphone gives silence in the same case.
 *
 *   DarwinDroidCamera [-p PORT]               PORT 5420 by default
 *
 * Lines go to stderr (the job's log, /tmp/ddcam.log) and to the system log (subsystem dev.darwindroid.camera).
 *
 * Built with -DDDCAM_TCP for the Mac's host test (../test/run-host-test.sh): TCP on 127.0.0.1 instead of vsock, and -n runs it
 * without CoreMediaIO's service: "open WIDTH HEIGHT", "close" and "quit" on stdin stand for a Mac app, and every sample buffer that
 * would go to the stream is a line on stdout instead.
 */
#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <os/log.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include "ddcam-link.h"

#define FPS 30
#define DARK_AFTER_NS 500000000ull  /* no frame for this long: dark frames */
#define DARK_EVERY_MS 100

static const struct { int width, height; } kSizes[] = {{1280, 720}, {640, 480}};   /* every Android camera has both */
enum { kSizeCount = sizeof kSizes / sizeof kSizes[0] };

static os_log_t gLog;
static bool gTest;                  /* -n */

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    char text[512], stamp[32];
    va_list ap;
    va_start(ap, format);
    vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
    fprintf(stderr, "ddcam %s: %s\n", stamp, text);
    os_log(gLog, "%{public}s", text);
}

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);   /* the host time clock CoreMediaIO's streams run on */
}

static const char *status_text(uint32_t status) {
    switch (status) {
    case UXCAM_OK: return "open";
    case UXCAM_NO_PERMISSION: return "waiting for Android's camera permission";
    case UXCAM_NO_CAMERA: return "no camera for this size";
    case UXCAM_BUSY: return "the camera is busy";
    default: return "unknown status";
    }
}

/* ---- the stream ---- */

@interface DarwinDroidStream : NSObject <CMIOExtensionStreamSource>
@property(nonatomic, weak) CMIOExtensionStream *stream;
- (void)linkSession:(const struct uxcam_hello *)app ended:(const char *)ended;
- (void)linkFormat:(const struct uxcam_format *)format;
- (void)linkFrame:(const struct uxcam_frame *)frame picture:(const uint8_t *)picture bytes:(size_t)bytes;
- (void)run:(int)port;
@end

@implementation DarwinDroidStream {
    struct uxcam_link _link;
    NSArray<CMIOExtensionStreamFormat *> *_formats;
    NSLock *_lock;                  /* everything below */
    NSUInteger _active;             /* index into kSizes */
    int _streaming;                 /* Mac apps between start and stop */
    CVPixelBufferPoolRef _pool;     /* for kSizes[_active] */
    struct uxcam_format _coming;    /* the app's last FORMAT */
    uint64_t _lastFrame;            /* now_ns of the last frame from the app */
    bool _first;                    /* the next sample buffer starts a run */
    bool _darkTold;
    uint64_t _frames, _dark, _refused, _lost;   /* since the last start */
    uint32_t _sequence;
    dispatch_source_t _timer;
}

- (instancetype)init {
    if (!(self = [super init])) return nil;
    _lock = [NSLock new];
    NSMutableArray *formats = [NSMutableArray array];
    for (int i = 0; i < kSizeCount; i++) {
        CMVideoFormatDescriptionRef description = NULL;
        CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, kSizes[i].width,
                                       kSizes[i].height, NULL, &description);
        CMTime duration = CMTimeMake(1, FPS);
        [formats addObject:[CMIOExtensionStreamFormat streamFormatWithFormatDescription:description maxFrameDuration:duration
                                                                       minFrameDuration:duration validFrameDurations:nil]];
        CFRelease(description);
    }
    _formats = formats;
    return self;
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats {
    return _formats;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:CMIOExtensionPropertyStreamActiveFormatIndex, CMIOExtensionPropertyStreamFrameDuration, nil];
}

- (CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)error {
    (void)error;
    CMIOExtensionStreamProperties *answer = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) {
        [_lock lock];
        answer.activeFormatIndex = @(_active);
        [_lock unlock];
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) {
        answer.frameDuration = CFBridgingRelease(CMTimeCopyAsDictionary(CMTimeMake(1, FPS), kCFAllocatorDefault));
    }
    return answer;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)properties error:(NSError **)error {
    (void)error;
    NSNumber *index = properties.activeFormatIndex;
    if (index && index.unsignedIntegerValue < kSizeCount) {
        [_lock lock];
        if (_active != index.unsignedIntegerValue) {
            _active = index.unsignedIntegerValue;
            [self dropPool];
            say("format: %dx%d", kSizes[_active].width, kSizes[_active].height);
            if (_streaming) [self ask];   /* the app closes the camera and opens it in the new size */
        }
        [_lock unlock];
    }
    return YES;   /* the frame rate is always 30: nothing else to set */
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client {
    (void)client;
    return YES;   /* macOS has asked the user for the app already (its camera privacy setting) */
}

- (BOOL)startStreamAndReturnError:(NSError **)error {
    (void)error;
    [self start];
    return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError **)error {
    (void)error;
    [self stop];
    return YES;
}

/* With the lock held. */
- (void)ask {
    struct uxcam_open open = {.width = (uint32_t)kSizes[_active].width, .height = (uint32_t)kSizes[_active].height, .fps = FPS,
                              .codec = UXCAM_NV12};
    memset(&_coming, 0, sizeof _coming);
    _coming.status = UXCAM_BUSY;   /* until the app's FORMAT says otherwise, frames are refused */
    uxcam_link_want(&_link, &open);
}

- (void)dropPool {
    if (_pool) CVPixelBufferPoolRelease(_pool);
    _pool = NULL;
}

- (void)start {
    [_lock lock];
    if (_streaming++ == 0) {
        _first = true;
        _darkTold = false;
        _lastFrame = 0;
        _frames = _dark = _refused = _lost = 0;
        say("stream started: asking the app for %dx%d at %d fps", kSizes[_active].width, kSizes[_active].height, FPS);
        [self ask];
        _timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
        dispatch_source_set_timer(_timer, dispatch_time(DISPATCH_TIME_NOW, DARK_EVERY_MS * NSEC_PER_MSEC),
                                  DARK_EVERY_MS * NSEC_PER_MSEC, 5 * NSEC_PER_MSEC);
        __weak DarwinDroidStream *weak = self;
        dispatch_source_set_event_handler(_timer, ^{ [weak darkTick]; });
        dispatch_resume(_timer);
    }
    [_lock unlock];
}

- (void)stop {
    [_lock lock];
    if (_streaming > 0 && --_streaming == 0) {
        uxcam_link_want(&_link, NULL);
        dispatch_source_cancel(_timer);
        _timer = nil;
        say("stream stopped: %llu frames from the tablet (%llu lost before the guest, %llu refused), %llu dark",
            (unsigned long long)_frames, (unsigned long long)_lost, (unsigned long long)_refused, (unsigned long long)_dark);
    }
    [_lock unlock];
}

/* A pixel buffer of the active size, IOSurface-backed so that it crosses to the Mac app without a copy. With the lock held. */
- (CVPixelBufferRef)newBuffer CF_RETURNS_RETAINED {
    if (!_pool) {
        NSDictionary *attributes = @{
            (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
            (id)kCVPixelBufferWidthKey: @(kSizes[_active].width),
            (id)kCVPixelBufferHeightKey: @(kSizes[_active].height),
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        };
        if (CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, (__bridge CFDictionaryRef)attributes, &_pool)) return NULL;
    }
    CVPixelBufferRef buffer = NULL;
    if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, _pool, &buffer)) return NULL;
    /* What Android's cameras give (ddcam-wire.h), so that the Mac app converts the colours the right way. */
    CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
    return buffer;
}

/* The picture (NULL: dark) as a sample buffer to the Mac apps. With the lock held. */
- (void)send:(const uint8_t *)picture {
    int width = kSizes[_active].width, height = kSizes[_active].height;
    CVPixelBufferRef buffer = [self newBuffer];
    if (!buffer) return;
    CVPixelBufferLockBaseAddress(buffer, 0);
    for (size_t plane = 0; plane < 2; plane++) {
        uint8_t *to = CVPixelBufferGetBaseAddressOfPlane(buffer, plane);
        size_t stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, plane), rows = plane ? (size_t)height / 2 : (size_t)height;
        for (size_t row = 0; row < rows; row++, to += stride) {
            if (!picture) {
                memset(to, plane ? 128 : 0, (size_t)width);
            } else {
                memcpy(to, picture, (size_t)width);
                picture += width;
            }
        }
    }
    unsigned luma = *(const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(buffer, 0);   /* for the test's line */
    CVPixelBufferUnlockBaseAddress(buffer, 0);

    uint64_t host = now_ns();
    CMVideoFormatDescriptionRef description = NULL;
    CMSampleBufferRef sample = NULL;
    CMSampleTimingInfo timing = {.duration = CMTimeMake(1, FPS), .presentationTimeStamp = CMTimeMake((int64_t)host, NSEC_PER_SEC),
                                 .decodeTimeStamp = kCMTimeInvalid};
    if (!CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, buffer, &description) &&
        !CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, buffer, description, &timing, &sample)) {
        CMIOExtensionStreamDiscontinuityFlags gap = _first ? CMIOExtensionStreamDiscontinuityFlagTime : CMIOExtensionStreamDiscontinuityFlagNone;
        _first = false;
        if (gTest) {
            printf("sample %dx%d %s first-luma %u\n", width, height, picture ? "picture" : "dark", luma);
            fflush(stdout);
        } else {
            [self.stream sendSampleBuffer:sample discontinuity:gap hostTimeInNanoseconds:host];
        }
    }
    (void)luma;
    if (sample) CFRelease(sample);
    if (description) CFRelease(description);
    CVPixelBufferRelease(buffer);
}

- (void)darkTick {
    [_lock lock];
    if (_streaming && now_ns() - _lastFrame > DARK_AFTER_NS) {
        if (!_darkTold) {
            _darkTold = true;
            say("no frames from the tablet (%s): dark frames meanwhile", _link.conn < 0 ? "the app is not connected" : status_text(_coming.status));
        }
        _dark++;
        [self send:NULL];
    }
    [_lock unlock];
}

- (void)linkSession:(const struct uxcam_hello *)app ended:(const char *)ended {
    if (app) {
        say("the app connected: protocol %u, cameras%s%s", app->version, app->cameras & UXCAM_FRONT ? " front" : "",
            app->cameras & UXCAM_BACK ? " back" : "");
    } else {
        say("session ended: %s", ended);
    }
    [_lock lock];
    if (!app) _coming.status = UXCAM_BUSY;
    _darkTold = false;
    [_lock unlock];
    if (gTest) {
        printf(app ? "session cameras %u\n" : "session ended\n", app ? app->cameras : 0);
        fflush(stdout);
    }
}

- (void)linkFormat:(const struct uxcam_format *)format {
    [_lock lock];
    _coming = *format;
    _darkTold = false;
    _sequence = 0;
    [_lock unlock];
    say("the tablet's camera: %s, %ux%u at %u fps, %s%s", status_text(format->status), format->width, format->height, format->fps,
        format->facing == UXCAM_BACK ? "back" : "front", format->turned ? ", sideways" : "");
    if (gTest) {
        printf("format %u %ux%u %u %u %u %u\n", format->status, format->width, format->height, format->fps, format->codec,
               format->facing, format->turned);
        fflush(stdout);
    }
}

- (void)linkFrame:(const struct uxcam_frame *)frame picture:(const uint8_t *)picture bytes:(size_t)bytes {
    [_lock lock];
    size_t width = (size_t)kSizes[_active].width, height = (size_t)kSizes[_active].height;
    /* A frame of another size is one the app sent before it heard of a format change, or after the stream stopped. */
    if (!_streaming || _coming.status != UXCAM_OK || _coming.codec != UXCAM_NV12 || _coming.width != width ||
        _coming.height != height || bytes != width * height * 3 / 2) {
        _refused++;
    } else {
        if (_frames && frame->sequence != _sequence + 1) _lost += frame->sequence - _sequence - 1;
        _sequence = frame->sequence;
        if (_frames++ == 0) say("first frame from the tablet");
        _lastFrame = now_ns();
        _darkTold = false;
        if (gTest) printf("frame %u ", frame->sequence);
        [self send:picture];
    }
    [_lock unlock];
}

static void on_session(void *context, const struct uxcam_hello *app, const char *ended) {
    [(__bridge DarwinDroidStream *)context linkSession:app ended:ended];
}

static void on_format(void *context, const struct uxcam_format *format) {
    [(__bridge DarwinDroidStream *)context linkFormat:format];
}

static void on_frame(void *context, const struct uxcam_frame *frame, const uint8_t *picture, size_t bytes) {
    [(__bridge DarwinDroidStream *)context linkFrame:frame picture:picture bytes:bytes];
}

/* The link's thread: for good. */
- (void)run:(int)port {
    uxcam_link_init(&_link, port, (__bridge void *)self);
    _link.session = on_session;
    _link.format = on_format;
    _link.frame = on_frame;
    [NSThread detachNewThreadWithBlock:^{
        for (;;) {
            say("waiting for the app on port %d", port);
            uxcam_link_run(&self->_link);
            /* EPERM here is a sandbox that refuses AF_VSOCK (the sound's plug-in met one inside coreaudiod's driver host). */
            say("cannot listen on port %d: %s; again in 5 s", port, strerror(errno));
            sleep(5);
        }
    }];
}

@end

/* ---- the device and the provider ---- */

@interface DarwinDroidDevice : NSObject <CMIOExtensionDeviceSource>
@end

@implementation DarwinDroidDevice

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:CMIOExtensionPropertyDeviceModel, nil];
}

- (CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)error {
    (void)error;
    CMIOExtensionDeviceProperties *answer = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) answer.model = @"DarwinDroid Tablet Camera";
    return answer;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)properties error:(NSError **)error {
    (void)properties;
    (void)error;
    return YES;
}

@end

@interface DarwinDroidProvider : NSObject <CMIOExtensionProviderSource>
@end

@implementation DarwinDroidProvider

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)error {
    (void)error;
    say("client connected: pid %d", client.pid);
    return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client {
    say("client disconnected: pid %d", client.pid);
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:CMIOExtensionPropertyProviderName, CMIOExtensionPropertyProviderManufacturer, nil];
}

- (CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)error {
    (void)error;
    CMIOExtensionProviderProperties *answer = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyProviderName]) answer.name = @"DarwinDroid Camera";
    if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) answer.manufacturer = @"DarwinDroid";
    return answer;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)properties error:(NSError **)error {
    (void)properties;
    (void)error;
    return YES;
}

@end

#ifdef DDCAM_TCP
/* -n: stdin stands for the Mac apps. */
static void test_commands(DarwinDroidStream *stream) {
    char line[128];
    int width, height;
    while (fgets(line, sizeof line, stdin)) {
        if (sscanf(line, "open %d %d", &width, &height) == 2) {
            for (NSUInteger i = 0; i < kSizeCount; i++) {
                if (kSizes[i].width != width || kSizes[i].height != height) continue;
                CMIOExtensionStreamProperties *set = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
                set.activeFormatIndex = @(i);
                [stream setStreamProperties:set error:NULL];
            }
            [stream startStreamAndReturnError:NULL];
        } else if (!strncmp(line, "close", 5)) {
            [stream stopStreamAndReturnError:NULL];
        } else if (!strncmp(line, "quit", 4)) {
            break;
        }
    }
}
#endif

int main(int argc, char **argv) {
    int port = UXCAM_PORT;
    gLog = os_log_create("dev.darwindroid.camera", "camera");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && i + 1 < argc) {
            port = atoi(argv[++i]);
#ifdef DDCAM_TCP
        } else if (!strcmp(argv[i], "-n")) {
            gTest = true;
#endif
        } else {
            fprintf(stderr, "usage: DarwinDroidCamera [-p PORT]\n");
            return 2;
        }
    }
    @autoreleasepool {
        /* Fixed identifiers (random, chosen for this project): a Mac app remembers its camera by them. */
        NSUUID *deviceID = [[NSUUID alloc] initWithUUIDString:@"6C0F2F0A-5B8E-4E63-9B1D-7F3A1C5D2E41"];
        NSUUID *streamID = [[NSUUID alloc] initWithUUIDString:@"B2A7D9E4-3C16-4F58-8A0B-94E6D1F7C253"];
        DarwinDroidProvider *providerSource = [DarwinDroidProvider new];
        DarwinDroidDevice *deviceSource = [DarwinDroidDevice new];
        DarwinDroidStream *streamSource = [DarwinDroidStream new];
        [streamSource run:port];
#ifdef DDCAM_TCP
        if (gTest) {
            test_commands(streamSource);
            return 0;
        }
#endif
        CMIOExtensionProvider *provider = [CMIOExtensionProvider providerWithSource:providerSource clientQueue:nil];
        CMIOExtensionDevice *device = [CMIOExtensionDevice deviceWithLocalizedName:@"Tablet Camera" deviceID:deviceID legacyDeviceID:nil
                                                                            source:deviceSource];
        CMIOExtensionStream *stream = [CMIOExtensionStream streamWithLocalizedName:@"Tablet Camera" streamID:streamID
                                                                         direction:CMIOExtensionStreamDirectionSource
                                                                         clockType:CMIOExtensionStreamClockTypeHostTime source:streamSource];
        streamSource.stream = stream;
        NSError *error = nil;
        if (![device addStream:stream error:&error] || ![provider addDevice:device error:&error]) {
            say("cannot publish the camera: %s", error.description.UTF8String);
            return 1;
        }
        say("Tablet Camera published: %dx%d and %dx%d at %d fps, port %d, pid %d", kSizes[0].width, kSizes[0].height, kSizes[1].width,
            kSizes[1].height, FPS, port, getpid());
        [CMIOExtensionProvider startServiceWithProvider:provider];
        CFRunLoopRun();
    }
    return 0;
}
