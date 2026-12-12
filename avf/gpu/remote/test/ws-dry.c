// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// ws-dry: WindowServer's stand-in in the Mac host test of WindowServer milestone 1 (metal/AVFRemoteMetal.mm). It loads
// AVFRemoteMetal.bundle as AVFSoftMetal does in WindowServer and calls AVFRemoteMetalWindowServer with the registry id of a real
// IOService of this Mac (IOPlatformExpertDevice stands in for the accelerator: step 2 looks the accelerator's port up by that id). The
// flag and avf-gpu-ws come from AVF_REMOTE_METAL_FLAG and AVF_GPU_WS here.
//   avf-gpu-ws absent, 0 or dry: the answer must be nil; it waits up to SECONDS for the dry run to end.
//   avf-gpu-ws=1 or 2: it names the answer (a device: its name and whether its acceleratorPort is 0). With "disconnect" it then ends the
//     session with the app (AVFRemoteMetalDisconnect), as the app going away would, and waits up to SECONDS for the watchdog to end the
//     process; without it, it waits up to SECONDS (a trial in the flag ends it). AVF_REMOTE_METAL_WATCHDOG_EXIT makes the watchdog
//     _exit with that code instead of abort().
// Its last line is "ws-dry: result N" (0 nothing tried, 2 passed, 3 failed or no app), unless the watchdog ended it first.
//
//   ws-dry BUNDLE_EXECUTABLE SECONDS [disconnect]
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 3 || argc > 4 || (argc == 4 && strcmp(argv[3], "disconnect"))) {
        fprintf(stderr, "usage: ws-dry BUNDLE_EXECUTABLE SECONDS [disconnect]\n");
        return 2;
    }
    void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    void *(*windowServer)(uint64_t) = bundle ? (void *(*)(uint64_t))dlsym(bundle, "AVFRemoteMetalWindowServer") : NULL;
    int (*result)(void) = bundle ? (int (*)(void))dlsym(bundle, "AVFRemoteMetalWindowServerResult") : NULL;
    void (*disconnect)(void) = bundle ? (void (*)(void))dlsym(bundle, "AVFRemoteMetalDisconnect") : NULL;
    if (!windowServer || !result || !disconnect) {
        printf("ws-dry: %s\n", bundle ? "the bundle lacks AVFRemoteMetalWindowServer, its result or AVFRemoteMetalDisconnect" : dlerror());
        return 1;
    }
    uint64_t registry = 0;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"));
    if (service) {
        IORegistryEntryGetRegistryEntryID(service, &registry);
        IOObjectRelease(service);
    }
    const char *mode = getenv("AVF_GPU_WS");
    const bool step2 = mode && (!strcmp(mode, "1") || !strcmp(mode, "2"));
    const int seconds = atoi(argv[2]);
    void *device = windowServer(registry);
    if (device && !step2) {
        printf("ws-dry: AVFRemoteMetalWindowServer answered a device without avf-gpu-ws=1 or 2\n");
        return 1;
    }
    if (device) {
        const uint32_t port = ((uint32_t (*)(void *, SEL))objc_msgSend)(device, sel_registerName("acceleratorPort"));
        void *name = ((void *(*)(void *, SEL))objc_msgSend)(device, sel_registerName("name"));
        const char *text = name ? ((const char *(*)(void *, SEL))objc_msgSend)(name, sel_registerName("UTF8String")) : NULL;
        printf("ws-dry: device %s, acceleratorPort %s\n", text ? text : "?", port ? "not 0" : "0");
        fflush(stdout);
        if (argc == 4) disconnect();
        for (int i = 0; i < seconds * 20; i++) usleep(50000);
        printf("ws-dry: still running after %d s\n", seconds);
    } else {
        printf("ws-dry: nil\n");
        for (int i = 0; i < seconds * 20 && result() == 1; i++) usleep(50000);
    }
    printf("ws-dry: result %d\n", result());
    fflush(stdout);
    return 0;
}
