/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddcam-ctl: what the guest's cameras look like from a Mac app's side, from the console shell (avf/docs/reports/camera.md).
 *
 *   ddcam-ctl list            every camera CoreMediaIO has (the layer below) and every one AVFoundation offers to apps
 *   ddcam-ctl grab [N]        streams N frames (default 30) from "Tablet Camera" and says what arrived; gives up after 15 s
 *
 * list needs no permission and answers the first question on the tablet: did the extension register. grab opens the camera as an
 * app does, so macOS asks its camera privacy question for the console's shell first (or refuses it without asking).
 * Exit status: 0 when "Tablet Camera" is there (list) or all frames came (grab), 1 otherwise.
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreMediaIO/CMIOHardware.h>
#import <Foundation/Foundation.h>
#include <stdio.h>

static NSString *const kName = @"Tablet Camera";

static NSString *string_property(CMIOObjectID object, CMIOObjectPropertySelector selector) {
    CMIOObjectPropertyAddress address = {selector, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain};
    CFStringRef value = NULL;
    UInt32 used = 0;
    if (CMIOObjectGetPropertyData(object, &address, 0, NULL, sizeof value, &used, &value) || !value) return @"?";
    return CFBridgingRelease(value);
}

static bool list(void) {
    bool found = false;
    CMIOObjectPropertyAddress address = {kCMIOHardwarePropertyDevices, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain};
    UInt32 size = 0, used = 0;
    CMIOObjectGetPropertyDataSize(kCMIOObjectSystemObject, &address, 0, NULL, &size);
    NSMutableData *ids = [NSMutableData dataWithLength:size];
    if (size && CMIOObjectGetPropertyData(kCMIOObjectSystemObject, &address, 0, NULL, size, &used, ids.mutableBytes)) used = 0;
    const CMIOObjectID *device = ids.bytes;
    printf("CoreMediaIO: %u devices\n", (unsigned)(used / sizeof *device));
    for (UInt32 i = 0; i < used / sizeof *device; i++) {
        NSString *name = string_property(device[i], kCMIOObjectPropertyName);
        printf("  %u \"%s\" uid %s\n", (unsigned)device[i], name.UTF8String, string_property(device[i], kCMIODevicePropertyDeviceUID).UTF8String);
        found |= [name isEqualToString:kName];
    }
    NSArray<AVCaptureDevice *> *devices =
        [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera, AVCaptureDeviceTypeExternal]
                                                               mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionUnspecified].devices;
    printf("AVFoundation: %lu cameras\n", (unsigned long)devices.count);
    for (AVCaptureDevice *d in devices) {
        printf("  \"%s\" uid %s, %lu formats\n", d.localizedName.UTF8String, d.uniqueID.UTF8String, (unsigned long)d.formats.count);
    }
    printf("%s\n", found ? "Tablet Camera is registered" : "Tablet Camera is NOT registered");
    return found;
}

@interface Grabber : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(atomic) int wanted, got, dark;
@property(nonatomic, strong) dispatch_semaphore_t done;
@end

@implementation Grabber

- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection *)connection {
    (void)output;
    (void)connection;
    CVPixelBufferRef buffer = CMSampleBufferGetImageBuffer(sample);
    if (!buffer) return;
    CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
    /* The mean of a sparse grid of the luma plane tells a picture from the extension's dark frames. */
    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(buffer, 0);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, 0), width = CVPixelBufferGetWidth(buffer), height = CVPixelBufferGetHeight(buffer);
    unsigned long sum = 0, count = 0;
    for (size_t row = 0; y && row < height; row += 16) {
        for (size_t column = 0; column < width; column += 16, count++) sum += y[row * stride + column];
    }
    CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
    unsigned mean = count ? (unsigned)(sum / count) : 0;
    int n = ++self.got;
    if (mean == 0) self.dark++;
    printf("frame %d: %zux%zu at %.3f s, mean luma %u\n", n, width, height, CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample)), mean);
    if (n == self.wanted) dispatch_semaphore_signal(self.done);
}

@end

static bool grab(int frames) {
    AVCaptureDevice *camera = nil;
    for (AVCaptureDevice *d in [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeExternal]
                                                                                     mediaType:AVMediaTypeVideo
                                                                                      position:AVCaptureDevicePositionUnspecified].devices) {
        if ([d.localizedName isEqualToString:kName]) camera = d;
    }
    if (!camera) {
        printf("AVFoundation has no \"%s\"\n", kName.UTF8String);
        return false;
    }
    dispatch_semaphore_t asked = dispatch_semaphore_create(0);
    __block BOOL allowed = NO;
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
        allowed = granted;
        dispatch_semaphore_signal(asked);
    }];
    dispatch_semaphore_wait(asked, DISPATCH_TIME_FOREVER);
    if (!allowed) {
        printf("macOS refuses this process the camera (its camera privacy setting): try a Mac app instead\n");
        return false;
    }
    NSError *error = nil;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:camera error:&error];
    AVCaptureSession *session = [AVCaptureSession new];
    if (!input || ![session canAddInput:input]) {
        printf("cannot open the camera: %s\n", error.description.UTF8String);
        return false;
    }
    [session addInput:input];
    Grabber *grabber = [Grabber new];
    grabber.wanted = frames;
    grabber.done = dispatch_semaphore_create(0);
    AVCaptureVideoDataOutput *output = [AVCaptureVideoDataOutput new];
    [output setSampleBufferDelegate:grabber queue:dispatch_queue_create("grab", DISPATCH_QUEUE_SERIAL)];
    [session addOutput:output];
    [session startRunning];
    bool all = !dispatch_semaphore_wait(grabber.done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC));
    [session stopRunning];
    printf("%d of %d frames, %d of them dark\n", grabber.got, frames, grabber.dark);
    return all;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc >= 2 && !strcmp(argv[1], "list")) return list() ? 0 : 1;
        if (argc >= 2 && !strcmp(argv[1], "grab")) return grab(argc >= 3 && atoi(argv[2]) > 0 ? atoi(argv[2]) : 30) ? 0 : 1;
        fprintf(stderr, "usage: ddcam-ctl list | grab [N]\n");
        return 2;
    }
}
