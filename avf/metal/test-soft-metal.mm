// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// A host check of AVFSoftMetal's device on a Mac (Apple silicon, any recent macOS): makes the device class the plugin makes, adds an
// instance with Metal's MTLAddDevice (the call that aborted WindowServer when the class lacked the MTLDeviceSPI conformance), then
// asks Metal for its devices and the instance for what WindowServer asks first.
//
//   clang++ -std=c++17 -fobjc-arc -DAVF_SOFT_METAL_TEST avf/metal/test-soft-metal.mm -framework Foundation -framework Metal \
//     -framework IOKit -o test-soft-metal && ./test-soft-metal
#include "AVFSoftMetal.mm"
#import <Metal/Metal.h>

int main()
{
    @autoreleasepool {
        auto add = reinterpret_cast<void (*)(id)>(dlsym(RTLD_DEFAULT, "MTLAddDevice"));
        if (!gDeviceClass || !add) {
            fprintf(stderr, "no device class (%p) or MTLAddDevice (%p)\n", (__bridge void *)gDeviceClass, (void *)add);
            return 1;
        }
        printf("conforms MTLDevice %d MTLDeviceSPI %d\n", class_conformsToProtocol(gDeviceClass, objc_getProtocol("MTLDevice")),
               class_conformsToProtocol(gDeviceClass, objc_getProtocol("MTLDeviceSPI")));
        (void)MTLCopyAllDevices();   // the real devices first, as in WindowServer (Metal registers on first use)
        id device = [[(Class)gDeviceClass alloc] init];
        add(device);
        printf("added %s\n", [[device name] UTF8String]);
        for (id<MTLDevice> d in MTLCopyAllDevices())
            printf("device %s registryID %#llx\n", d.name.UTF8String, (unsigned long long)d.registryID);
        id<MTLDevice> soft = device;
        printf("headless %d lowPower %d unified %d workingSet %llu\n", soft.isHeadless, soft.isLowPower, soft.hasUnifiedMemory,
               (unsigned long long)soft.recommendedMaxWorkingSetSize);
        printf("queue %p\n", (__bridge void *)[soft newCommandQueue]);
    }
    return 0;
}
