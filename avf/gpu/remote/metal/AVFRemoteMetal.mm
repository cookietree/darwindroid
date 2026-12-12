// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// AVFRemoteMetal.bundle (phase 1b of avf/docs/reports/gpu-app-renderer.md): a Metal device whose work runs on the tablet's GPU.
//
// The bundle is AdrenoMetal's Metal frontend (NativeBridgeMetalFrontend.mm, MIT, built unchanged from the pinned tree) linked against
// the guest's remote bridge instead of the bridge itself: guest/nmb-remote.c sends the calls it implements to the DarwinDroid app over
// AF_VSOCK (libddgpu.so runs them on libnmb.so), and the stubs metal/gen-stubs.py writes answer the rest with a refusal. The
// frontend's objects (NBTexture, NBCommandBuffer, ...) answer the Metal protocols; the device is its NativeBridgeMetalDevice, a
// subclass of the system's _MTLDevice.
//
// Two ways in. A program can ask for the device itself (AVFRemoteMetalCreateDevice: dlopen the bundle's executable, or NSBundle and
// dlsym; phase 1b). Or Metal registers it as the process's system device (phase 1c, behind a flag): AVFSoftMetal's
// -[AVFSoftMetalDevice initWithAcceleratorPort:], which IOGPU calls in every process that looks for Metal devices, calls
// AVFRemoteMetalSystemDevice below when the process's flag /var/db/AVFRemoteMetal.NAME exists (or, with the boot argument avf-gpu-apps,
// the bundle's apps.txt names the process: the apps' Metal device on a pool of ports), and returns its answer to Metal
// (MTLAddDevice), so MTLCreateSystemDefaultDevice and MTLCopyAllDevices give the process this device. WindowServer never gets it that
// way: it has its own entry, AVFRemoteMetalWindowServer (WindowServer milestone 1, below), behind its flag and the boot argument
// avf-gpu-ws, with a time-bounded gate, a crash guard and a watchdog. One device per process; the first call connects to the app
// (nmb_device_open: it listens on $AVF_GPU_PORT, default 5100, and waits for the app to connect).
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>
#include <os/log.h>
#include <stdarg.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "IOGPUMetalDeviceShim.h"   // AdrenoMetal's (BSD-2-Clause-Patent): what IOGPU's clients take from a device, for WindowServer
#include "NativeBridgeMetalFrontend.h"
#include "nmb-remote.h"

#define EXPORT extern "C" __attribute__((visibility("default")))

static std::mutex gMissingLock;
static std::set<std::string> *gMissing;

// The frontend names every Metal selector a client sends that it lacks, before the usual unrecognized-selector exception.
static void missing(const char *cls, const char *selector) {
    std::lock_guard<std::mutex> lock(gMissingLock);
    if (!gMissing) gMissing = new std::set<std::string>;
    std::string key = std::string(cls ? cls : "?") + " " + (selector ? selector : "?");
    if (gMissing->insert(key).second) {   // also to the unified log: an app's stderr goes nowhere (the apps' Metal device)
        fprintf(stderr, "AVFRemoteMetal: -[%s %s] is not implemented\n", cls, selector);
        os_log(OS_LOG_DEFAULT, "AVFRemoteMetal: %{public}s: -[%{public}s %{public}s] is not implemented", getprogname(), cls ? cls : "?",
               selector ? selector : "?");
    }
}

// The device, or nil with the reason in AVFRemoteMetalLastError. The frontend's refusals go to stderr too (NMB_LOG_STDERR) unless
// the caller set AVF_METAL_QUIET.
static id<MTLDevice> openDevice(uint64_t registryID) {
    if (!getenv("AVF_METAL_QUIET")) setenv("NMB_LOG_STDERR", "1", 0);
    // No driver library and no shader cache here: the app has both.
    return native_bridge_metal_open(nullptr, nullptr, registryID, missing);
}
// Apple's 10-bit extended-range formats (gp41/gp42): an app's device answers supportsExtendedXR10Formats YES. The frontend answers NO
// for every process (its installAnswers withholds them: on its own display chain a render server offered them picks a 64-bit
// framebuffer that the display cannot show), and the same device answers supportsFamily: Apple3 YES from the app's family list. Apps
// read the two as one: WeatherUI's MetalDeviceInfo takes Apple3 for XR support and gives its CLKUIMetalQuadView's CAMetalLayer
// BGR10_XR_sRGB or BGRA10_XR_sRGB, and QuartzCore's -[CAMetalLayer setPixelFormat:] asks supportsExtendedXR10Formats for those and
// raises CAMetalLayerInvalid on NO (gp41: Weather died there with NSApplicationCrashOnExceptions, and went on after unwinding through
// SwiftUI without it). Here the formats work: a CAMetalLayer's drawable in one is a texture over a 'w30r' or 'w40a' IOSurface's
// bytes, which the app holds as an RGBA16Float stand-in and converts (nmb-remote.c and ddgpu.c, "extended range"), and WindowServer
// reads that surface as BGR10_XR or BGRA10_XR the same way. WindowServer's own device keeps the frontend's NO: its framebuffers stay
// 8-bit BGRA, which the display path (WS2) shows; its CoreAnimation imports an XR window surface whatever its device answers (a
// Mac's CARenderer, measured with the answer forced to NO).
static BOOL extendedXR10Formats(id, SEL) { return YES; }
static id<MTLDevice> appDevice(id<MTLDevice> device) {
    if (device)
        class_replaceMethod(object_getClass(device), sel_registerName("supportsExtendedXR10Formats"), (IMP)extendedXR10Formats, "B16@0:8");
    return device;
}
// ---- the surface hand-off (gp46; nmb-remote.c, "surface hand-off") ----
//
// An app's process (the system device, and a program's own device: the probe) is a producer: it names its imports of whole
// IOSurfaces to the app and stamps a surface after a write-back into it. WindowServer is the consumer: the changed pages of an import
// whose stamp is another session's of the same app are handed over in the app instead of uploaded again. The stamp is the IOSurface
// value "DarwinDroidGpuHandoff" (struct nmb_remote_stamp as bytes), which every process sees and which moves no seed. Off with
// AVF_GPU_HANDOFF=0 (or off) in the environment, or /var/db/AVFRemoteMetal.handoff saying 0 or off (WindowServer and the processes
// with a flag read it; an app in a sandbox cannot, and stamps for nobody then), or handoff=0 in the app's ddgpu-trace.txt (the app
// refuses the query: every process). AVF_GPU_HANDOFF=consume makes a program's own device a consumer (the Mac host test's).
static const CFStringRef kHandoffKey = CFSTR("DarwinDroidGpuHandoff");
static void describeSurface(const void *context, struct nmb_remote_surface_info *out);
static const char *gHandoffSetting = "on";   // for the lines: why it is off, when it is
// Whether a file says 0 or off (its first word); false when there is none or it cannot be read.
static bool fileSaysOff(const char *path) {
    FILE *file = fopen(path, "r");
    if (!file) return false;
    char text[32] = "";
    const size_t n = fread(text, 1, sizeof text - 1, file);
    text[n] = 0;
    fclose(file);
    const char *word = text + strspn(text, " \t\r\n");
    return (word[0] == '0' && (!word[1] || strchr(" \t\r\n#", word[1]))) ||
           (!strncmp(word, "off", 3) && (!word[3] || strchr(" \t\r\n#", word[3])));
}
static void coalesceAtOpen();   // task 16, below
static void drawSkipAtOpen();   // gp56, below
static void copyLeaseEnd();
static bool handoffWanted() {
    if (const char *e = getenv("AVF_GPU_HANDOFF")) {
        const bool off = !strcmp(e, "0") || !strcmp(e, "off");
        if (off) gHandoffSetting = "off (AVF_GPU_HANDOFF)";
        return !off;
    }
    const bool off = fileSaysOff("/var/db/AVFRemoteMetal.handoff");
    if (off) gHandoffSetting = "off (/var/db/AVFRemoteMetal.handoff)";
    return !off;
}
// gp47, video frames (nmb-remote.c, "video frames"): on unless AVF_GPU_VIDEO=0 (or off) in the environment, or else
// /var/db/AVFRemoteMetal.video saying 0 or off. Off, the YCbCr textures are refused here as before gp47 (the video white) and the
// decoder's surfaces are not uploaded; the plane textures still go.
static bool videoWanted() {
    if (const char *e = getenv("AVF_GPU_VIDEO")) return strcmp(e, "0") && strcmp(e, "off");
    return !fileSaysOff("/var/db/AVFRemoteMetal.video");
}
// gp48, frames in flight (nmb-remote.c, "frames in flight"): WindowServer's presentations into the display's framebuffers (WS2) go to
// the app before their command buffer is done, at most one left not done; off (each waits as before gp48) with AVF_GPU_FLIGHT=0 (or
// off) in the environment, or else /var/db/AVFRemoteMetal.flight saying 0 or off. Either saying 2 or 3 leaves that many not done.
// The file is read again every second (the watchdog), so writing it switches a running WindowServer; AVF_REMOTE_METAL_FLIGHT_FILE
// names another file (the Mac host test).
static char gFlightSetting[160] = "on";   // for the lines: why it is off, when it is
static uint32_t gFlightDepth;             // now (WindowServer's device)
static const char *flightFile() {
    const char *path = getenv("AVF_REMOTE_METAL_FLIGHT_FILE");
    return path && *path ? path : "/var/db/AVFRemoteMetal.flight";
}
static uint32_t flightWord(const char *word, const char *where) {
    word += strspn(word, " \t\r\n");
    if ((word[0] == '0' && (!word[1] || strchr(" \t\r\n#", word[1]))) || (!strncmp(word, "off", 3) && (!word[3] || strchr(" \t\r\n#", word[3])))) {
        snprintf(gFlightSetting, sizeof gFlightSetting, "off (%s)", where);
        return 0;
    }
    snprintf(gFlightSetting, sizeof gFlightSetting, "on");
    return word[0] >= '1' && word[0] <= '3' && (!word[1] || strchr(" \t\r\n#", word[1])) ? (uint32_t)(word[0] - '0') : 1;
}
static uint32_t flightDepth() {
    if (const char *e = getenv("AVF_GPU_FLIGHT")) return flightWord(e, "AVF_GPU_FLIGHT");
    char text[32] = "";
    if (FILE *file = fopen(flightFile(), "r")) {
        text[fread(text, 1, sizeof text - 1, file)] = 0;
        fclose(file);
        return flightWord(text, flightFile());
    }
    snprintf(gFlightSetting, sizeof gFlightSetting, "on");
    return 1;
}
static void stampSurface(const void *context, const struct nmb_remote_stamp *stamp) {
    IOSurfaceRef surface = (IOSurfaceRef)context;
    if (!stamp->magic) {
        IOSurfaceRemoveValue(surface, kHandoffKey);
        return;
    }
    if (CFDataRef data = CFDataCreate(nullptr, (const UInt8 *)stamp, sizeof *stamp)) {
        IOSurfaceSetValue(surface, kHandoffKey, data);
        CFRelease(data);
    }
}
// True once read (no stamp there reads as magic 0).
static bool readStamp(const void *context, struct nmb_remote_stamp *out) {
    memset(out, 0, sizeof *out);
    CFTypeRef value = IOSurfaceCopyValue((IOSurfaceRef)context, kHandoffKey);
    if (!value) return true;
    if (CFGetTypeID(value) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)value) == (CFIndex)sizeof *out)
        memcpy(out, CFDataGetBytePtr((CFDataRef)value), sizeof *out);
    CFRelease(value);
    return true;
}
// gp49 (task 10; nmb-remote.c, "video frames"): the mark of a surface this process imported for a YCbCr texture, a value on the
// surface (it lives and dies with it: an IOSurface id is given to a new surface at once once freed), this process's id; true when it
// was there already (the import went while the surface lived on, and this is another).
static const CFStringRef kVideoImportKey = CFSTR("DarwinDroidGpuVideoImport");
static bool markImported(const void *context) {
    IOSurfaceRef surface = (IOSurfaceRef)context;
    const int32_t pid = (int32_t)getpid();
    int32_t had = 0;
    if (CFTypeRef value = IOSurfaceCopyValue(surface, kVideoImportKey)) {
        if (CFGetTypeID(value) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)value, kCFNumberSInt32Type, &had);
        CFRelease(value);
    }
    if (had == pid) return true;
    if (CFNumberRef number = CFNumberCreate(nullptr, kCFNumberSInt32Type, &pid)) {
        IOSurfaceSetValue(surface, kVideoImportKey, number);
        CFRelease(number);
    }
    return false;
}
// Into a configuration: the role, unless the hand-off is off here.
static void handoffConfigure(struct nmb_remote_config *cfg, bool consume) {
    cfg->describe_surface = describeSurface;
    cfg->mark_imported = markImported;   // gp49
    cfg->no_video = !videoWanted();   // gp47
    if (!handoffWanted()) return;
    cfg->handoff_produce = !consume;
    cfg->handoff_consume = consume;
    cfg->stamp_surface = stampSurface;
    cfg->read_stamp = readStamp;
}
// One line on the hand-off since the process started, for the reports.
static void handoffLine(char *out, size_t size, const struct nmb_remote_counts &c) {
    const double mib = 1048576.0;
    const char *state = c.handoff == 1 ? "on" : c.handoff == 2 ? "refused by the app (handoff=0 there, or an app before gp46)" : gHandoffSetting;
    if (c.handoff != 1) {
        snprintf(out, size, "hand-off: %s", c.handoff == 0 && !strcmp(state, "on") ? "not asked for" : state);
        return;
    }
    snprintf(out, size,
             "hand-off: on; %llu surfaces named, %llu stamps; %llu runs handed over in the app (%.2f MiB not uploaded), %llu uploaded "
             "with no stamp that fits (%.2f MiB), %llu refused by the app",
             (unsigned long long)c.handoff_surfaces, (unsigned long long)c.handoff_stamps, (unsigned long long)c.handoffs,
             c.handoff_bytes / mib, (unsigned long long)c.handoff_declined, c.handoff_declined_bytes / mib,
             (unsigned long long)c.handoff_missed);
}

// gp47 (nmb-remote.c, "video frames"): textures over two-plane surfaces since the process started; false when there were none.
static bool videoLine(char *out, size_t size, const struct nmb_remote_counts &c) {
    if (!c.ycbcr_textures && !c.plane_textures && !c.surface_refused) return false;
    snprintf(out, size, "video frames: %llu YCbCr textures converted in the app (%llu refused there), %llu plane textures, %llu refused "
             "here; the app %s; %llu binds sent a surface again (its seed moved)", (unsigned long long)c.ycbcr_textures,
             (unsigned long long)c.ycbcr_failed, (unsigned long long)c.plane_textures, (unsigned long long)c.surface_refused,
             c.ycbcr == 1 ? "converts them" : c.ycbcr == 2 ? "converts none (an app before gp47, or ycbcr=0 there)"
             : c.ycbcr == 3 ? "was not asked (off here: AVF_GPU_VIDEO or /var/db/AVFRemoteMetal.video)" : "was not asked",
             (unsigned long long)c.ycbcr_syncs);
    // gp49 (task 10): of the YCbCr textures, those made with no page sent first (the app had the bytes: a frame drawn again), the
    // first over their import, and of these the imports of a surface imported before (its import had gone while it lived on).
    if (c.ycbcr_textures) {
        const size_t used = strlen(out);
        snprintf(out + used, size - used, "; %llu made with no page sent (the app had the bytes), %llu first over their import, %llu over "
                 "a surface imported again", (unsigned long long)c.ycbcr_same, (unsigned long long)c.ycbcr_first,
                 (unsigned long long)c.ycbcr_reimported);
    }
    return true;
}

EXPORT id<MTLDevice> AVFRemoteMetalCreateDevice(void) {
    // The configuration a program's device had before gp46 (no flag: AVF_GPU_PORT, the default window), and the hand-off's.
    struct nmb_remote_config cfg = {};
    cfg.window = cfg.chunk = UINT32_MAX;
    const char *role = getenv("AVF_GPU_HANDOFF");
    handoffConfigure(&cfg, role && !strcmp(role, "consume"));
    coalesceAtOpen();   // task 16
    drawSkipAtOpen();   // gp56
    nmb_remote_configure(&cfg);
    return appDevice(openDevice(0));
}

EXPORT const char *AVFRemoteMetalLastError(void) { return nmb_last_error(); }

// ---- the system device (phase 1c; the apps' Metal device) ----
//
// A process other than WindowServer gets the remote device as its system device in one of two ways.
// - Its flag /var/db/AVFRemoteMetal.NAME, NAME the process's name (getprogname; AVF_REMOTE_METAL_FLAG names another file, for the Mac
//   host test), whose presence turns the remote device on for that process. What it holds, all optional:
//     [PORT[-LAST] [SECONDS [TRIAL]]]
//   PORT the vsock port the process's connection listens on (default $AVF_GPU_PORT, else 5100: one process per port at a time); with
//   -LAST a pool, the first port of PORT..LAST no other process holds. SECONDS how long device discovery waits for the app to connect
//   (default 30; then the process has no device, as without the flag). TRIAL is WindowServer's alone (below). Text from # on is
//   skipped. WindowServer is refused here whatever flag there is.
// - The apps' list (gpu-app-renderer.md, "The apps' Metal device"), for apps in a sandbox, which can read neither /var/db nor the flag: with
//   the boot argument avf-gpu-apps (any value but 0), a process named in the bundle's Resources/apps.txt, a line each:
//     NAME [PORT[-LAST] [SECONDS]]
//   with the defaults kAppPortFirst-kAppPortLast (the DarwinDroid app's pool, RemoteGpu.java) and kAppSeconds. The sandbox lets an app read the bundle (Metal
//   loads it), and xnu patch 0008 lets it listen on the pool's vsock ports with the same boot argument. AVFSoftMetal reads the same
//   list before it loads this bundle, so a process not on it loads nothing. AVF_REMOTE_METAL_APPS names another list and stands for
//   the boot argument (the Mac host test).
// The lines this says go to stderr and to the unified log (log show --predicate 'eventMessage CONTAINS "AVFRemoteMetal"'): an app's
// stderr goes nowhere.
static const uint32_t kAppPortFirst = 5101, kAppPortLast = 5104, kAppSeconds = 5;

static void systemSay(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void systemSay(const char *format, ...) {
    char line[512];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    fprintf(stderr, "%s\n", line);
    os_log(OS_LOG_DEFAULT, "%{public}s", line);
}

// A boot argument's value (name=value), or empty when it is not there (or there without a value).
static std::string bootArgument(const char *name) {
    char args[1024] = "";
    size_t size = sizeof args - 1;
    if (sysctlbyname("kern.bootargs", args, &size, nullptr, 0)) return "";
    args[size < sizeof args ? size : sizeof args - 1] = 0;
    const size_t n = strlen(name);
    char *save = nullptr;
    for (char *word = strtok_r(args, " \t", &save); word; word = strtok_r(nullptr, " \t", &save)) {
        if (!strncmp(word, name, n) && word[n] == '=') return word + n + 1;
    }
    return "";
}

// A number at *at after blanks, with -LAST after it when last is given (a range); false (and *at as it was) without one.
static bool readPort(const char **at, uint32_t *first, uint32_t *last) {
    const char *p = *at + strspn(*at, " \t\r\n");
    if (*p < '0' || *p > '9') return false;
    char *end = nullptr;
    *first = (uint32_t)strtoul(p, &end, 10);
    if (*end == '-' && end[1] >= '0' && end[1] <= '9') {
        const uint32_t to = (uint32_t)strtoul(end + 1, &end, 10);
        if (last) *last = to;
    }
    *at = end;
    return true;
}

// Metal registers the device with a few calls that are not in the MTLDevice protocol; a device that subclasses IOGPU's device class
// inherits them, this one subclasses Metal's _MTLDevice (the frontend's NativeBridgeMetalDevice). They are answered here as
// AVFSoftMetal answers them, wherever the class chain has none: the accelerator service and the device wrapper Metal hands in, and
// acceleratorPort 0, since there is no IOGPU connection behind this device (its work goes to the app over vsock).
static id gService;
static __weak id gWrapper;
static uint32_t acceleratorPort(id, SEL) { return 0; }
static void setAcceleratorService(id, SEL, id service) { gService = service; }
static id acceleratorService(id, SEL) { return gService; }
static void setDeviceWrapper(id, SEL, id wrapper) { gWrapper = wrapper; }
static id deviceWrapper(id self, SEL) {
    id wrapper = gWrapper;
    return wrapper ? wrapper : self;
}

static void addRegistrationAnswers(Class cls) {
    const struct { const char *sel; IMP imp; const char *types; } answers[] = {
        {"acceleratorPort", (IMP)acceleratorPort, "I16@0:8"},
        {"_setAcceleratorService:", (IMP)setAcceleratorService, "v24@0:8@16"},
        {"acceleratorService", (IMP)acceleratorService, "@16@0:8"},
        {"_setDeviceWrapper:", (IMP)setDeviceWrapper, "v24@0:8@16"},
        {"_deviceWrapper", (IMP)deviceWrapper, "@16@0:8"},
    };
    for (const auto &a : answers) {
        SEL sel = sel_registerName(a.sel);
        if (!class_getInstanceMethod(cls, sel)) class_addMethod(cls, sel, a.imp, a.types);
    }
}

// The process's flag: false when it is not there. A field the flag leaves out leaves its variable as it was; words after the numbers
// go into *options (WindowServer's, below), separated by spaces. *off (WindowServer's, WS2 part 5): the flag's first word is "off".
// *portLast (the system device's): LAST of a PORT-LAST; WindowServer's port is one port.
static bool systemDeviceWanted(const char *name, uint32_t *port, uint32_t *seconds, uint32_t *trial = nullptr,
                               std::string *options = nullptr, bool *off = nullptr, std::string *where = nullptr,
                               uint32_t *portLast = nullptr) {
    char path[1024];
    const char *given = getenv("AVF_REMOTE_METAL_FLAG");
    if (given && *given) snprintf(path, sizeof path, "%s", given);
    else snprintf(path, sizeof path, "/var/db/AVFRemoteMetal.%s", name);
    if (where) *where = path;
    FILE *file = fopen(path, "r");
    if (!file) return false;
    char text[256] = "";
    const size_t n = fread(text, 1, sizeof text - 1, file);
    text[n] = 0;
    fclose(file);
    if (char *hash = strchr(text, '#')) *hash = 0;
    if (off) {
        const char *word = text + strspn(text, " \t\r\n");
        *off = !strncmp(word, "off", 3) && (!word[3] || strchr(" \t\r\n", word[3]));
    }
    const char *at = text;
    uint32_t number = 0;
    if (!readPort(&at, port, portLast)) return true;
    if (!readPort(&at, seconds, nullptr)) return true;
    if (!readPort(&at, &number, nullptr)) return true;
    if (trial) *trial = number;
    if (options) {
        std::string rest(at);
        for (char &c : rest)
            if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        *options = rest;
    }
    return true;
}

// The apps' list (above): the path of the list this bundle carries, or AVF_REMOTE_METAL_APPS's; empty when neither applies (no boot
// argument avf-gpu-apps, or 0).
static std::string appListPath() {
    if (const char *given = getenv("AVF_REMOTE_METAL_APPS")) return given;
    const std::string on = bootArgument("avf-gpu-apps");
    if (on.empty() || on == "0") return "";
    Dl_info info = {};
    if (!dladdr((const void *)&appListPath, &info) || !info.dli_fname) return "";
    std::string path = info.dli_fname;   // .../AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal
    const size_t macos = path.rfind("/MacOS/");
    if (macos == std::string::npos) return "";
    return path.substr(0, macos) + "/Resources/apps.txt";
}

// Whether the list at path names this process; its line's PORT[-LAST] and SECONDS, if it has them, into the variables.
static bool appListed(const std::string &path, const char *name, uint32_t *port, uint32_t *portLast, uint32_t *seconds) {
    FILE *file = fopen(path.c_str(), "r");
    if (!file) return false;
    char line[256];
    bool found = false;
    const size_t n = strlen(name);
    while (!found && fgets(line, sizeof line, file)) {
        if (char *hash = strchr(line, '#')) *hash = 0;
        const char *at = line + strspn(line, " \t");
        if (strncmp(at, name, n) || (at[n] && !strchr(" \t\r\n", at[n]))) continue;
        found = true;
        at += n;
        if (readPort(&at, port, portLast)) readPort(&at, seconds, nullptr);
    }
    fclose(file);
    return found;
}

// The device for Metal to register in this process, or nil (the process then has none, as before): only for a process with a flag
// or on the apps' list, never WindowServer. registryID is the accelerator's (AVFAccelerator), which the device answers as its own.
EXPORT id<MTLDevice> AVFRemoteMetalSystemDevice(uint64_t registryID) {
    const char *name = getprogname();
    if (!strcmp(name, "WindowServer")) return nil;
    uint32_t port = 0, portLast = 0, seconds = 30;
    std::string why = "its flag";
    if (!systemDeviceWanted(name, &port, &seconds, nullptr, nullptr, nullptr, nullptr, &portLast)) {
        const std::string list = appListPath();
        port = kAppPortFirst, portLast = kAppPortLast, seconds = kAppSeconds;
        if (list.empty() || !appListed(list, name, &port, &portLast, &seconds)) return nil;
        why = "the apps' list " + list;
    }
    struct nmb_remote_config cfg = {};
    cfg.port = port;
    cfg.port_last = portLast;
    cfg.window = cfg.chunk = UINT32_MAX;
    cfg.accept_timeout_ms = seconds * 1000u;
    handoffConfigure(&cfg, false);   // gp46: an app's drawables, which WindowServer composites
    coalesceAtOpen();   // task 16
    drawSkipAtOpen();   // gp56
    nmb_remote_configure(&cfg);
    char ports[32] = "$AVF_GPU_PORT or 5100";
    if (port && portLast > port) snprintf(ports, sizeof ports, "a port of %u-%u", port, portLast);
    else if (port) snprintf(ports, sizeof ports, "port %u", port);
    systemSay("AVFRemoteMetal: %s: the system device (%s); waiting for the app on %s at most %u s", name, why.c_str(), ports, seconds);
    id<MTLDevice> device = openDevice(registryID);
    if (!device) {
        systemSay("AVFRemoteMetal: %s: no system device: %s", name, nmb_last_error());
        return nil;
    }
    // The frontend opens the device once per process and answers the same object afterwards; its registry id is the one given to
    // that first open, so the system device must be the process's first.
    if (device.registryID != registryID)
        systemSay("AVFRemoteMetal: %s: the device was opened before Metal asked (registry id %#llx, not %#llx)", name,
                  (unsigned long long)device.registryID, (unsigned long long)registryID);
    addRegistrationAnswers(object_getClass(device));
    appDevice(device);
    const struct ug_hello_reply *hello = nmb_remote_hello(nullptr);
    struct nmb_remote_counts counts = {};
    nmb_remote_counts(&counts);
    systemSay("AVFRemoteMetal: %s: system device for accelerator %#llx on port %u: %s (session %llu in the app); hand-off %s", name,
              (unsigned long long)registryID, nmb_remote_port(), device.name.UTF8String,
              hello ? (unsigned long long)hello->session : 0ull,
              counts.handoff == 1 ? "on" : counts.handoff == 2 ? "refused by the app" : gHandoffSetting);
    return device;
}

static NmbTexture *textureHandle(id<MTLTexture> texture) {
    Class cls = objc_getClass("NBTexture");
    if (!texture || !cls || ![(id)texture isKindOfClass:cls]) return nullptr;
    return ((NmbTexture * (*)(id, SEL))objc_msgSend)((id)texture, sel_registerName("handle"));
}

// Shows a texture of this device (BGRA8Unorm, 2D) in the app's debug overlay once the work committed before it has completed.
// 0 shown, 1 the app has no overlay surface yet, 2 the surface refused it, 3 the overlay shows another session's display (an app
// process next to WindowServer), -1 refused (AVFRemoteMetalLastError says why).
EXPORT int AVFRemoteMetalPresent(id<MTLTexture> texture, uint32_t frame) {
    NmbTexture *handle = textureHandle(texture);
    if (!handle) return -1;
    struct ug_presented shown = {};
    return nmb_remote_present(handle, frame, &shown) ? (int)shown.status : -1;
}

// FNV-1a 64 of the texture's level 0 as getBytes:bytesPerRow:fromRegion:mipmapLevel: with tight rows would give it, computed in the
// app, so a readback can be checked against the app's copy without a second transfer.
EXPORT bool AVFRemoteMetalTextureHash(id<MTLTexture> texture, uint64_t *hash) {
    NmbTexture *handle = textureHandle(texture);
    if (!handle || !hash) return false;
    const uint64_t width = texture.width, height = texture.height, row = width * 4;
    const uint64_t region[6] = {0, 0, 0, width, height, 1};
    return nmb_remote_texture_hash(handle, region, 0, 0, row, row * height, row * height, hash);
}

// Ends the session with the app in order (the app then lets go of this process's objects). The device and every object of it are
// dead afterwards: for a program that is about to exit.
EXPORT void AVFRemoteMetalDisconnect(void) { nmb_remote_disconnect(); }

// The work since the last call, in one line: records each way, the calls that waited for the app (and how much of that was pipelines),
// command buffers and their GPU and app time (the census's breakdown of a frame).
EXPORT size_t AVFRemoteMetalWorkSince(char *out, size_t size) {
    static std::mutex lock;
    static struct nmb_remote_counts last;
    struct nmb_remote_counts c = {};
    nmb_remote_counts(&c);
    std::lock_guard<std::mutex> hold(lock);
    auto d = [](uint64_t now, uint64_t before) { return (unsigned long long)(now - before); };
    const int n = snprintf(out, size,
                           "%llu records out (%.2f MiB), %llu in; %llu round trips %.1f ms, of them %llu pipelines %.1f ms; %llu command buffers, "
                           "GPU %.1f ms, app %.1f ms%s%s",
                           d(c.sent_records, last.sent_records), (c.sent_bytes - last.sent_bytes) / 1048576.0,
                           d(c.received_records, last.received_records), d(c.round_trips, last.round_trips),
                           (c.round_trip_us - last.round_trip_us) / 1e3, d(c.pipelines, last.pipelines), (c.pipeline_us - last.pipeline_us) / 1e3,
                           d(c.commits, last.commits), (c.gpu_us - last.gpu_us) / 1e3, (c.cb_app_us - last.cb_app_us) / 1e3,
                           c.send_waits != last.send_waits ? "; the transport made writes wait" : "",
                           c.handoff_stamps != last.handoff_stamps ? "; surfaces stamped for the hand-off" : "");
    last = c;
    return n > 0 ? (size_t)n : 0;
}

// One report of this process's use of the device: the traffic, the frontend's status line and first problem, the bridge calls the
// frontend made that are stubs, and the Metal selectors it was sent and lacks.
EXPORT size_t AVFRemoteMetalReport(char *out, size_t size) {
    struct nmb_remote_counts c = {};
    nmb_remote_counts(&c);
    char status[512] = "", problem[512] = "", stubs[2048] = "";
    native_bridge_metal_status(status, sizeof status);
    const uint64_t problems = native_bridge_metal_first_problem(problem, sizeof problem);
    nmb_remote_unimplemented_report(stubs, sizeof stubs);
    std::string selectors;
    {
        std::lock_guard<std::mutex> lock(gMissingLock);
        if (gMissing)
            for (const std::string &s : *gMissing) selectors += (selectors.empty() ? "" : ", ") + s;
    }
    char handoff[320], video[320] = "video frames: none";
    handoffLine(handoff, sizeof handoff, c);
    videoLine(video, sizeof video, c);
    const int n = snprintf(out, size,
                           "traffic: sent %.2f MiB in %llu records, received %.2f MiB in %llu records (%llu acks, %llu after a pause), "
                           "%llu writes waited for the transport, %llu cut to its room, %llu objects failed in the app%s%s\n"
                           "%s\n"
                           "%s\n"
                           "frontend: %s\n"
                           "problems: %llu%s%s\n"
                           "stub calls (%llu): %s\n"
                           "missing selectors: %s\n",
                           c.sent_bytes / 1048576.0, (unsigned long long)c.sent_records, c.received_bytes / 1048576.0,
                           (unsigned long long)c.received_records, (unsigned long long)c.acks, (unsigned long long)c.idle_acks,
                           (unsigned long long)c.send_waits, (unsigned long long)c.room_cuts, (unsigned long long)c.object_failures,
                           c.object_failures ? ", last: " : "", c.object_failures ? c.last_failure : "", handoff, video,
                           status[0] ? status : "-",
                           (unsigned long long)problems, problems ? ", first: " : "", problems ? problem : "",
                           (unsigned long long)nmb_remote_unimplemented_calls(), stubs[0] ? stubs : "none",
                           selectors.empty() ? "none" : selectors.c_str());
    return n > 0 ? (size_t)n : 0;
}

// ---- WindowServer, milestone 1 ----
//
// WindowServer is refused the system device above. It has this entry of its own (the design in avf/docs/reports/gpu-app-renderer.md,
// "WindowServer on the remote device"): AVFSoftMetal's -initWithAcceleratorPort: calls AVFRemoteMetalWindowServer in WindowServer when the flag
// /var/db/AVFRemoteMetal.WindowServer exists ([PORT [SECONDS [TRIAL [OPTION ...]]]] as above, or off) or the boot arguments have
// avf-gpu-ws (WS2 part 5: without the flag it tries with defaults, see kDefaultGateSeconds). What it does follows the boot argument
// avf-gpu-ws (AVF_GPU_WS in the environment instead, for the Mac host test):
//   absent or 0   nothing but a line; AVFSoftMetal composites
//   dry           step 1, the dry run: on a thread of its own the remote bridge listens for the app (SECONDS, default 10), pings it 20
//                 times, clears a 64x64 texture on the tablet's GPU, reads it back and compares, says how that went, and disconnects.
//                 The answer is nil: AVFSoftMetal composites
//   1             step 2: the tablet's GPU composites, after a gate (SECONDS, default 3, at most 10), with a watchdog (below)
//   2             WS2 part 1: step 2, and the app shows the display's framebuffers itself instead of their write-back (below, "the
//                 display")
// The crash guard: /tmp/AVFRemoteMetal.WindowServer.trying (AVF_REMOTE_METAL_TRYING names another). A WindowServer that finds it at its
// start knows the last try went down with it: it removes it, says so (with what the file says) and does not try, so a crash never
// repeats at each restart; the start after that tries again. /tmp: WindowServer runs as _windowserver, which cannot write in /var/db,
// and a reboot clears it. The dry run makes it before it connects and removes it when it is done.
//   AVFRemoteMetalWindowServerResult: 0 nothing tried, 1 running, 2 passed (dry: the dry run; 1: the device was given to Metal),
//   3 failed, no app, or the guard was left (the Mac host test waits on it)
static std::atomic<int> gWSResult{0};
static const char *const kWS = "AVFRemoteMetal: WindowServer";
// Task 16: a periodic line on stderr and, whole, in the unified log (log show --predicate 'eventMessage CONTAINS "AVFRemoteMetal"'):
// the console cuts its lines at about 250 characters, and the activity line is longer.
static void wsSay(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void wsSay(const char *format, ...) {
    char line[1536];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    fprintf(stderr, "%s\n", line);
    os_log(OS_LOG_DEFAULT, "%{public}s", line);
}

static uint64_t nowUsWS() {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

// avf-gpu-ws's value from the boot arguments (or AVF_GPU_WS), empty when it is not there.
static std::string windowServerMode() {
    if (const char *e = getenv("AVF_GPU_WS")) return e;
    return bootArgument("avf-gpu-ws");
}

static const char *tryingPath() {
    const char *given = getenv("AVF_REMOTE_METAL_TRYING");
    return given && *given ? given : "/tmp/AVFRemoteMetal.WindowServer.trying";
}

// Writes the guard with one line saying why it is there; false if it cannot be made.
static bool writeGuard(const char *why) {
    FILE *f = fopen(tryingPath(), "w");
    if (!f) return false;
    fprintf(f, "%s\n", why);
    fclose(f);
    return true;
}

struct WSDry { uint32_t port, seconds; };

static void *windowServerDryRun(void *arg) {
    const WSDry dry = *(WSDry *)arg;
    delete (WSDry *)arg;
    const char *const me = "AVFRemoteMetal: WindowServer: dry run";
    bool ok = false;
    if (!writeGuard("a dry run (avf-gpu-ws=dry)"))
        fprintf(stderr, "%s: cannot make %s, so no crash guard this time\n", me, tryingPath());
    struct nmb_remote_config cfg = {};
    cfg.port = dry.port;
    cfg.window = cfg.chunk = UINT32_MAX;
    cfg.accept_timeout_ms = dry.seconds * 1000u;
    nmb_remote_configure(&cfg);
    const uint64_t t0 = nowUsWS();
    NmbDevice *device = nmb_device_open(nullptr, nullptr);
    if (!device) {
        fprintf(stderr, "%s: no app within %u s (%s); WindowServer stays on AVFSoftMetal\n", me, dry.seconds, nmb_last_error());
    } else {
        const struct ug_hello_reply *hello = nmb_remote_hello(device);
        fprintf(stderr, "%s: the app connected after %.1f s: %s, runtime %s\n", me, (nowUsWS() - t0) / 1e6, hello->name, hello->runtime);
        // Pings: the median and the worst of 20.
        uint64_t t[20] = {}, app = 0;
        uint8_t payload[64] = {1};
        bool pinged = true;
        for (int i = 0; i < 20 && pinged; i++) {
            const uint64_t p0 = nowUsWS();
            pinged = nmb_remote_ping(device, payload, sizeof payload, &app);
            t[i] = nowUsWS() - p0;
        }
        std::sort(t, t + 20);
        // A clear on the tablet's GPU, read back: (0.2, 0.4, 0.6, 1) is B153 G102 R51 A255 in BGRA8Unorm.
        enum { SIDE = 64 };
        const uint64_t c0 = nowUsWS();
        NmbQueue *queue = nmb_queue_new(device);
        struct NmbTextureDescriptor d = {};
        d.type = 2, d.format = 80, d.width = SIDE, d.height = SIDE, d.depth = 1, d.levels = 1, d.samples = 1, d.array_length = 1;
        d.usage = 1 | 4, d.allow_gpu_optimized_contents = 1;
        NmbTexture *target = nmb_texture_new(device, &d);
        NmbCommandBuffer *cb = queue && target ? nmb_command_buffer_new(queue) : nullptr;
        bool cleared = false;
        unsigned wrong = SIDE * SIDE;
        if (cb) {
            struct NmbRenderPassDescriptor pass = {};
            pass.width = pass.height = SIDE;
            pass.colors[0].texture = target, pass.colors[0].load = 2, pass.colors[0].store = 1;
            const double clear[4] = {0.2, 0.4, 0.6, 1.0};
            memcpy(pass.colors[0].clear, clear, sizeof clear);
            NmbEncoder *e = nmb_render_encoder_new(cb, &pass);
            cleared = e && nmb_encoder_end(e) && nmb_command_buffer_commit(cb) && nmb_command_buffer_wait(cb, 30000) == 0 &&
                      nmb_command_buffer_status(cb) == 4;
            static uint8_t pixels[SIDE * SIDE * 4];
            const uint64_t region[6] = {0, 0, 0, SIDE, SIDE, 1};
            if (cleared && nmb_texture_get_bytes(target, pixels, SIDE * 4, sizeof pixels, sizeof pixels, region, 0, 0)) {
                wrong = 0;
                for (unsigned i = 0; i < SIDE * SIDE; i++) {
                    const uint8_t *px = pixels + i * 4;
                    wrong += abs(px[0] - 153) > 1 || abs(px[1] - 102) > 1 || abs(px[2] - 51) > 1 || px[3] != 255;
                }
            }
        }
        const double clearMs = (nowUsWS() - c0) / 1e3;
        ok = pinged && cleared && !wrong;
        fprintf(stderr, "%s: 20 pings %s (median %.2f ms, worst %.2f ms); clear %dx%d and read back: %s in %.1f ms%s%s\n", me,
                pinged ? "answered" : "failed", t[10] / 1e3, t[19] / 1e3, SIDE, SIDE,
                !cleared ? "the command buffer failed" : wrong ? "wrong pixels" : "every pixel right", clearMs,
                ok ? "" : ": ", ok ? "" : nmb_last_error());
        if (cb) nmb_command_buffer_release(cb);
        if (target) nmb_texture_release(target);
        if (queue) nmb_queue_release(queue);
        struct nmb_remote_counts n;
        nmb_remote_counts(&n);
        nmb_device_release(device);
        fprintf(stderr, "%s: %s; sent %llu records, received %llu; disconnected. WindowServer composites with AVFSoftMetal as before\n",
                me, ok ? "PASS" : "FAIL", (unsigned long long)n.sent_records, (unsigned long long)n.received_records);
    }
    unlink(tryingPath());
    gWSResult = ok ? 2 : 3;
    return nullptr;
}

// ---- step 2 (avf-gpu-ws=1): the tablet's GPU composites ----
//
// The gate. Metal registers WindowServer's device inside SkyLight's MTLCopyAllDevicesWithObserver (33 s into WindowServer's life in
// gp12), and SkyLight picks its compositor once (WSGetDefaultMetalAccelerator, dispatch_once): there is no way back to the CPU
// compositor in this process afterwards. So what can be checked is checked before the answer, on a thread of its own, and the answer
// waits for that thread at most SECONDS + 5 s, whatever it is doing:
//   1. the frontend's device (the one WindowServer will use): the remote bridge listens for the app SECONDS (the app tries every 2 s);
//   2. 20 pings;
//   3. the IOSurface path every window and the display take: two 64x64 BGRA surfaces imported as textures (the frontend's no-copy
//      buffers and nmb_texture_new_on_buffer), A filled by the CPU, B cleared on the tablet's GPU and A's top half copied into B's
//      bottom half, then B's own memory read by the CPU: A's pages went up at the commit and B's came back in the write-back, which is
//      how a composited frame reaches the display surface (readback). B is read when waitUntilScheduled returns and again at the
//      completion: SkyLight swaps a frame right after commitAndWaitUntilSubmitted, and the display takes the surface's pages as they
//      are then, so the gate says whether they were all in by then (nmb-remote's present_after_write_back, which this sets).
// A failure, a missing accelerator service or the deadline: nil, the guard removed, AVFSoftMetal as before. A pass: the device, made an
// IOGPU device for its clients (IOGPUMetalDeviceShim.h's iogpu::install: acceleratorPort answers the accelerator's port, so SkyLight
// composites with Metal, CompositorMetal, which looks the device up by that port; IOGPU's other answers, queue priorities, userDictionary,
// protocol conformances), and CoreAnimation told to keep framebuffers and IOSurfaces uncompressed (plain rows, as the frontend imports
// them; registered defaults, which last only as long as this process). Every call to the app then waits at most 30 s (a refused call,
// not a hang), and a command buffer that wrote an IOSurface is "scheduled" only once its write-back is in (the display's order).
//
// The watchdog: a thread that looks once a second and ends WindowServer (an exit, no crash report; an abort only for the hang) when
//   - the connection to the app has ended (the app quit, the VM's vsock went away): every command buffer in flight has failed and the
//     screen would stay as it is;
//   - a command buffer has waited 20 s for the app and the app has sent nothing for 10 s (the app hangs);
//   - command buffers fail and none completes for 10 s (the tablet lost its GPU, say);
//   - TRIAL seconds have passed (the flag's third field; default 180, 0 for no limit): a run nobody watches gets AVFSoftMetal back after
//     TRIAL even when the screen stays black while everything answers, which the checks above cannot see.
// It writes the reason into the guard first. launchd starts WindowServer again; that one finds the guard, says the reason, removes it
// and composites with AVFSoftMetal. The guard stays for as long as the remote device composites, so any end of this WindowServer (CA
// or SkyLight aborting on a refused pipeline too) brings the next one up on AVFSoftMetal. Status lines at 5, 15, 30 and 60 s and then
// every minute: command buffers, the traffic each way (the write-backs are the frames read back), where the app's time per command
// buffer went (WS1 part 7), the surface imports by name with their write-backs (WindowServer names its surfaces: the display's
// framebuffers among them), the presentations that waited for their write-back and the write-backs skipped because the pages were
// read-only here (nmb-remote.c); the frontend's details at 15 s and from 60 s. And every 5 s with frames in it, a line of frames per
// second (activityLine: presentations, at most the display's frames).
struct WSGate {
    std::mutex lock;
    std::condition_variable cv;
    bool done = false, abandoned = false, passed = false;
    uint64_t registryID = 0;
    uint32_t seconds = 3;
    id<MTLDevice> device = nil;
    std::string summary;
};
static void sayLines(const char *head, const std::string &text);

// Step 3 of the gate: wrong pixels (SIDE * SIDE when the work failed), with what failed in why. *early gets the pixels not yet right
// when waitUntilScheduled returned: SkyLight swaps a frame after commitAndWaitUntilSubmitted (commit and waitUntilScheduled), and the
// display takes the surface's pages as they are then, so they must be in by that time (nmb-remote.c, "presentation").
static unsigned surfaceCheck(id<MTLDevice> device, char *why, size_t size, unsigned *early) {
    enum { SIDE = 64 };
    NSDictionary *properties = @{(__bridge id)kIOSurfaceWidth : @(SIDE), (__bridge id)kIOSurfaceHeight : @(SIDE),
                                 (__bridge id)kIOSurfaceBytesPerElement : @4, (__bridge id)kIOSurfacePixelFormat : @0x42475241u};   // 'BGRA'
    IOSurfaceRef a = IOSurfaceCreate((__bridge CFDictionaryRef)properties), b = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    unsigned wrong = SIDE * SIDE;
    auto pattern = [](unsigned x, unsigned y, uint8_t px[4]) {
        px[0] = (uint8_t)(x * 4), px[1] = (uint8_t)(y * 4), px[2] = (uint8_t)(255 - x * 2), px[3] = 255;
    };
    id<MTLTexture> ta = nil, tb = nil;
    if (a && b) {
        // Named as WindowServer names its surfaces, so the status lines' accounting by name shows the gate's own.
        IOSurfaceSetValue(a, kIOSurfaceName, CFSTR("AVFRemoteMetal gate"));
        IOSurfaceSetValue(b, kIOSurfaceName, CFSTR("AVFRemoteMetal gate"));
        IOSurfaceLock(a, 0, nullptr);
        uint8_t *bytes = (uint8_t *)IOSurfaceGetBaseAddress(a);
        const size_t row = IOSurfaceGetBytesPerRow(a);
        for (unsigned y = 0; y < SIDE; y++)
            for (unsigned x = 0; x < SIDE; x++) pattern(x, y, bytes + y * row + x * 4);
        IOSurfaceUnlock(a, 0, nullptr);
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SIDE height:SIDE
                                                                                mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeShared;
        ta = [device newTextureWithDescriptor:d iosurface:a plane:0];
        tb = [device newTextureWithDescriptor:d iosurface:b plane:0];
    }
    id<MTLCommandQueue> queue = ta && tb ? [device newCommandQueue] : nil;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        snprintf(why, size, "%s", !a || !b ? "no IOSurface" : !ta || !tb ? "a surface import was refused" : "no command buffer");
    } else {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = tb;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 1.0);
        [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:ta sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SIDE, SIDE / 2, 1)
                     toTexture:tb destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, SIDE / 2, 0)];
        [blit endEncoding];
        auto count = [&] {
            unsigned n = 0;
            IOSurfaceLock(b, kIOSurfaceLockReadOnly, nullptr);
            const uint8_t *bytes = (const uint8_t *)IOSurfaceGetBaseAddress(b);
            const size_t row = IOSurfaceGetBytesPerRow(b);
            for (unsigned y = 0; y < SIDE; y++)
                for (unsigned x = 0; x < SIDE; x++) {
                    const uint8_t *px = bytes + y * row + x * 4;
                    uint8_t want[4] = {153, 102, 51, 255};   // the clear, (0.2, 0.4, 0.6, 1) in BGRA8Unorm
                    if (y >= SIDE / 2) pattern(x, y - SIDE / 2, want);
                    n += abs(px[0] - want[0]) > 1 || abs(px[1] - want[1]) > 1 || abs(px[2] - want[2]) > 1 || px[3] != want[3];
                }
            IOSurfaceUnlock(b, kIOSurfaceLockReadOnly, nullptr);
            return n;
        };
        [cb commit];
        [cb waitUntilScheduled];   // as SkyLight's frame does before its swap
        *early = count();
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            snprintf(why, size, "the command buffer failed: %s", cb.error.localizedDescription.UTF8String ?: "no error");
        } else {
            wrong = count();
            if (wrong) snprintf(why, size, "%u of %u pixels wrong in the surface's memory", wrong, SIDE * SIDE);
        }
    }
    ta = tb = nil;
    if (a) CFRelease(a);
    if (b) CFRelease(b);
    return wrong;
}

// WindowServer's wb= and wbcheck= options (windowServerOptions), which the gate sends once the app is connected.
static int gWriteBackMode = -1;    // UG_WB_*, or -1 for the app's default
static uint32_t gWriteBackEvery;   // 0 for the app's default
static bool gDisplay;              // avf-gpu-ws=2: the app shows the display's framebuffers ("the display")

static void *windowServerGate(void *arg) {
    std::shared_ptr<WSGate> gate = *(std::shared_ptr<WSGate> *)arg;
    delete (std::shared_ptr<WSGate> *)arg;
    pthread_setname_np("AVFRemoteMetal gate");
    bool passed = false;
    char text[600];
    id<MTLDevice> device = nil;
    @autoreleasepool {
        const uint64_t t0 = nowUsWS();
        device = openDevice(gate->registryID);
        if (!device) {
            snprintf(text, sizeof text, "no app within %u s (%s)", gate->seconds, nmb_last_error());
        } else {
            const double connected = (nowUsWS() - t0) / 1e6;
            const struct ug_hello_reply *hello = nmb_remote_hello(nullptr);
            if (gWriteBackMode >= 0 || gWriteBackEvery) {   // before the gate's own command buffers (WS1 part 9)
                static const char *const names[] = {"held", "written", "ranges"};
                const uint32_t mode = gWriteBackMode >= 0 ? (uint32_t)gWriteBackMode : UG_WB_RANGES;
                const bool sent = nmb_remote_set_write_back(mode, gWriteBackEvery);
                fprintf(stderr, "%s: write-back: asked the app to compare %s, all held every %u command buffers%s\n", kWS, names[mode],
                        gWriteBackEvery ? gWriteBackEvery : 30, sent ? "" : " (NOT sent)");
            }
            uint64_t t[20] = {}, app = 0;
            uint8_t payload[64] = {1};
            bool pinged = true;
            for (int i = 0; i < 20 && pinged; i++) {
                const uint64_t p0 = nowUsWS();
                pinged = nmb_remote_ping(nullptr, payload, sizeof payload, &app);
                t[i] = nowUsWS() - p0;
            }
            std::sort(t, t + 20);
            char why[200] = "";
            const uint64_t s0 = nowUsWS();
            unsigned early = 64 * 64;
            const unsigned wrong = pinged ? surfaceCheck(device, why, sizeof why, &early) : 64 * 64;
            passed = pinged && !wrong;
            char right[120] = "every pixel right";
            if (early) snprintf(right, sizeof right, "every pixel right (%u not yet when scheduled: the display would show frames late)", early);
            else strcat(right, " (all in the surface when scheduled)");
            // Two lines (the console cuts one at about 250 characters).
            snprintf(text, sizeof text,
                     "the app connected after %.1f s (%s, runtime %.16s); 20 pings %s (median %.2f ms, worst %.2f ms)\n"
                     "IOSurfaces up and back (64x64 BGRA, a CPU pattern copied on the GPU, a GPU clear): %s in %.1f ms", connected,
                     hello ? hello->name : "?", hello ? hello->runtime : "?", pinged ? "answered" : "failed", t[10] / 1e3, t[19] / 1e3,
                     !pinged ? "not tried" : wrong ? why : right, (nowUsWS() - s0) / 1e3);
        }
    }
    bool late;
    {
        std::lock_guard<std::mutex> hold(gate->lock);
        late = gate->abandoned;
        if (!late) {
            gate->device = device;
            gate->passed = passed;
            gate->summary = text;
            gate->done = true;
        }
    }
    gate->cv.notify_all();
    if (late) {   // WindowServer went on with AVFSoftMetal: this connection is nobody's
        sayLines("the gate ended after WindowServer had gone on without it: ", text);
        if (device) fprintf(stderr, "%s: disconnected from the app\n", kWS);
        if (device) nmb_remote_disconnect();
    }
    return nullptr;
}

// The work between two counts into out: command buffers and their GPU and app time, the traffic each way (up: records with the pages
// of surfaces and buffers that changed; down: replies and the write-backs, the frames read back), round trips and pipelines.
static void workLine(char *out, size_t size, const struct nmb_remote_counts &c, const struct nmb_remote_counts *last) {
    const double mib = 1048576.0;
    // gp44: writes the transport refused for a moment, and writes cut to the socket's room (the app's vsock credit; nmb-remote.c,
    // write_all), when there were any
    char transport[96] = "", handed[64] = "";
    if (c.handoff_bytes != last->handoff_bytes)   // gp46: pages handed over in the app in place of an upload
        snprintf(handed, sizeof handed, "; %.2f MiB more handed over in the app", (c.handoff_bytes - last->handoff_bytes) / mib);
    if (c.send_waits != last->send_waits || c.room_cuts != last->room_cuts)
        snprintf(transport, sizeof transport, "; %llu writes waited for the transport, %llu cut to its room",
                 (unsigned long long)(c.send_waits - last->send_waits), (unsigned long long)(c.room_cuts - last->room_cuts));
    snprintf(out, size,
             "%llu command buffers (GPU %.0f ms, app %.0f ms); up %.2f MiB (pages %.2f MiB%s), down %.2f MiB (write-backs %.2f MiB); "
             "%llu round trips %.0f ms (%llu pipelines %.0f ms)%s",
             (unsigned long long)(c.commits - last->commits), (c.gpu_us - last->gpu_us) / 1e3, (c.cb_app_us - last->cb_app_us) / 1e3,
             (c.sent_bytes - last->sent_bytes) / mib, (c.buffer_write_bytes - last->buffer_write_bytes) / mib, handed,
             (c.received_bytes - last->received_bytes) / mib, (c.buffer_data_bytes - last->buffer_data_bytes) / mib,
             (unsigned long long)(c.round_trips - last->round_trips), (c.round_trip_us - last->round_trip_us) / 1e3,
             (unsigned long long)(c.pipelines - last->pipelines), (c.pipeline_us - last->pipeline_us) / 1e3, transport);
}

// Where the app's time went, per command buffer, between two counts (struct ug_cb_split, WS1 part 7): waiting for the app's executor
// (the records before the commit, pipelines among them), the bridge's commit call, the run (the GPU and the bridge's waits), and the
// write-back (comparing shared buffers, sending what differs); with what it compared and sent, and the buffers kept in the app.
static void splitLine(char *out, size_t size, const struct nmb_remote_counts &c, const struct nmb_remote_counts *last) {
    const uint64_t n = c.splits - last->splits;
    if (!n) {
        snprintf(out, size, "no command buffer completed with the app's split%s", c.commits && !c.splits ? " (an app before WS1 part 7)" : "");
        return;
    }
    const double mib = 1048576.0;
    snprintf(out, size,
             "%llu command buffers, each: queued %.1f ms, commit %.1f ms, run %.1f ms, write-back %.1f ms (compared %.1f MiB, sent %.2f "
             "MiB; %.1f buffers kept in the app)",
             (unsigned long long)n, (c.queued_us - last->queued_us) / 1e3 / n, (c.commit_call_us - last->commit_call_us) / 1e3 / n,
             (c.run_us - last->run_us) / 1e3 / n, (c.write_back_us - last->write_back_us) / 1e3 / n,
             (c.compared_bytes - last->compared_bytes) / mib / n, (c.written_back_bytes - last->written_back_bytes) / mib / n,
             (double)(c.kept_buffers - last->kept_buffers) / n);
}

// The write-back per command buffer from an app of WS1 part 9 (empty before): of its time the sending and the thread's CPU time, what
// it compared against the shared buffers held (all of which an app before part 9 compared), and the bytes its whole compares found
// changed outside the ranges tracked (missed: 0 unless a write went untracked; such bytes still went back, at that compare).
static bool writeBackLine(char *out, size_t size, const struct nmb_remote_counts &c, const struct nmb_remote_counts *last) {
    const uint64_t n = c.splits - last->splits;
    if (!n || c.held_bytes == last->held_bytes) return false;
    const double mib = 1048576.0;
    snprintf(out, size, "write-back, each: %.1f ms, of it sending %.1f ms and CPU %.1f ms; compared %.2f of %.2f MiB held; missed %.1f KiB "
             "in all", (c.write_back_us - last->write_back_us) / 1e3 / n, (c.send_us - last->send_us) / 1e3 / n,
             (c.write_back_cpu_us - last->write_back_cpu_us) / 1e3 / n, (c.compared_bytes - last->compared_bytes) / mib / n,
             (c.held_bytes - last->held_bytes) / mib / n, (c.missed_bytes - last->missed_bytes) / 1024.0);
    return true;
}

// gp46, for a program (the probe's -t w): the app's split of the command buffers since the last call (splitLine, writeBackLine) and
// what the hand-off did, in one line.
EXPORT size_t AVFRemoteMetalSplitSince(char *out, size_t size) {
    static std::mutex lock;
    static struct nmb_remote_counts last;
    struct nmb_remote_counts c = {};
    nmb_remote_counts(&c);
    std::lock_guard<std::mutex> hold(lock);
    char split[400], wb[300] = "", handed[160] = "";
    splitLine(split, sizeof split, c, &last);
    if (!writeBackLine(wb, sizeof wb, c, &last)) wb[0] = 0;
    if (c.handoff == 1)
        snprintf(handed, sizeof handed, "; hand-off: %llu stamps, %llu runs handed over (%.2f MiB), %llu uploaded, %llu refused",
                 (unsigned long long)(c.handoff_stamps - last.handoff_stamps), (unsigned long long)(c.handoffs - last.handoffs),
                 (c.handoff_bytes - last.handoff_bytes) / 1048576.0, (unsigned long long)(c.handoff_declined - last.handoff_declined),
                 (unsigned long long)(c.handoff_missed - last.handoff_missed));
    last = c;
    const int n = snprintf(out, size, "%s%s%s%s", split, wb[0] ? "; " : "", wb, handed);
    return n > 0 ? (size_t)n : 0;
}

// gp46, the probe's pair test: the hand-off's counts since the connection began: state (0 off here, 1 on, 2 refused by the app),
// surfaces named, stamps left, hand-offs, their bytes, uploads of whole surfaces with no stamp that fits, their bytes, hand-offs the
// app refused; gp50 (task 13): frames handed over, the sum and the worst of their ages (µs), those older than a second, frames
// never handed over (nmb-remote.h). Fills at most count of them; answers how many there are.
EXPORT size_t AVFRemoteMetalHandoffCounts(uint64_t *out, size_t count) {
    struct nmb_remote_counts c = {};
    nmb_remote_counts(&c);
    const uint64_t v[13] = {c.handoff, c.handoff_surfaces, c.handoff_stamps, c.handoffs, c.handoff_bytes, c.handoff_declined,
                            c.handoff_declined_bytes, c.handoff_missed, c.handoff_frames, c.handoff_age_us, c.handoff_age_worst_us,
                            c.handoff_stale, c.handoff_skipped};
    for (size_t i = 0; i < count && i < 13; i++) out[i] = v[i];
    return 13;
}

// An IOSurface pixel format as its four characters ('BGRA'), or the number.
static std::string fourCC(uint32_t f) {
    char text[16];
    const char c[4] = {(char)(f >> 24), (char)(f >> 16), (char)(f >> 8), (char)f};
    if (std::all_of(c, c + 4, [](char x) { return x >= 32 && x < 127; })) snprintf(text, sizeof text, "%.4s", c);
    else snprintf(text, sizeof text, "%#x", f);
    return text;
}

// The surfaces by name (nmb_remote_surface_groups), the most written back first, a line each: the latest import's shape, imports
// (alive), write-backs and their bytes in all and since the last status, when the last landed, and whether they stay in the app.
static void surfaceLines(unsigned most) {
    struct nmb_remote_surface_group groups[NMB_REMOTE_SURFACE_GROUPS];
    const size_t count = nmb_remote_surface_groups(groups, NMB_REMOTE_SURFACE_GROUPS);
    struct nmb_remote_display display = {};
    nmb_remote_display(&display);   // refused: an app before WS2 writes the display's framebuffers back
    static struct { char name[48]; uint64_t bytes; } before[NMB_REMOTE_SURFACE_GROUPS];
    static size_t beforeCount;
    for (size_t i = 0; i < count && i < most; i++) {
        const struct nmb_remote_surface_group &gr = groups[i];
        uint64_t earlier = 0;
        for (size_t j = 0; j < beforeCount; j++)
            if (!strcmp(before[j].name, gr.name)) earlier = before[j].bytes;
        char last[48] = "never";
        if (gr.written) snprintf(last, sizeof last, "%.1f s ago", gr.last_written_us / 1e6);
        fprintf(stderr, "%s:   '%.40s' %ux%u %s: %llu imports (%llu alive, %.1f MiB), %llu write-backs %.1f MiB (+%.1f), last %s%s\n", kWS,
                gr.name, gr.width, gr.height, fourCC(gr.format).c_str(), (unsigned long long)gr.imports, (unsigned long long)gr.alive,
                gr.alive_bytes / 1048576.0, (unsigned long long)gr.write_backs, gr.written_bytes / 1048576.0,
                (gr.written_bytes - earlier) / 1048576.0, last,
                gr.displayed && display.refused ? "; the app refused to show it"
                : gr.displayed ? (gr.displayed == gr.imports ? "; shown by the app" : "; some shown by the app")
                : gr.kept ? (gr.kept == gr.imports ? "; kept in the app" : "; some kept in the app") : "");
    }
    if (count > most) fprintf(stderr, "%s:   and %zu more names\n", kWS, count - most);
    beforeCount = std::min(count, (size_t)NMB_REMOTE_SURFACE_GROUPS);
    for (size_t i = 0; i < beforeCount; i++) {
        snprintf(before[i].name, sizeof before[i].name, "%s", groups[i].name);
        before[i].bytes = groups[i].written_bytes;
    }
}

// Text with a line per \n, each after the prefix.
static void sayLines(const char *head, const std::string &text) {
    size_t at = 0;
    for (bool first = true; at <= text.size(); first = false) {
        const size_t end = std::min(text.find('\n', at), text.size());
        fprintf(stderr, "%s: %s%.*s\n", kWS, first ? head : "  ", (int)(end - at), text.c_str() + at);
        at = end + 1;
    }
}

// Long text in lines the console keeps whole (it cuts at about 250 characters).
static void sayLong(const char *title, const char *text) {
    const size_t n = strlen(text);
    for (size_t at = 0; at < n || !at; at += 180) {
        fprintf(stderr, "%s: %s%s%.180s\n", kWS, at ? "" : title, at ? "  " : ": ", text + at);
        if (!n) break;
    }
}

// gp48 (nmb-remote.c, "frames in flight"): its state, and the presentations since the process started that went before their command
// buffer was done, the waits of the later ones for them, those that waited as before and why, the app's late answers.
static void flightLine(char *out, size_t size, const struct nmb_remote_display &d) {
    const char *why = !gFlightDepth ? gFlightSetting
                      : d.flight == 2 ? "the app offers none (flight=0 there, or an app before gp48)"
                      : d.flight == 0 ? "not asked for" : nullptr;
    if (why && !d.in_flight) {
        snprintf(out, size, "frames in flight: %s", why);
        return;
    }
    char state[200] = "off after late answers";
    if (why) snprintf(state, sizeof state, "%s", why);
    else if (d.flight == 1) snprintf(state, sizeof state, "on (at most %u left not done)", gFlightDepth);
    snprintf(out, size, "frames in flight: %s; %llu presentations sent before their command buffer was done, %llu waited for an "
             "earlier one (%.2f ms each, worst %.1f ms); %llu waited for their own as before (%llu may write another surface, %llu "
             "wrote no display framebuffer); %llu answered late by the app", state,
             (unsigned long long)d.in_flight, (unsigned long long)d.flight_waits,
             d.flight_waits ? d.flight_wait_us / 1e3 / d.flight_waits : 0.0, d.flight_wait_worst_us / 1e3,
             (unsigned long long)(d.flight_other_surface + d.flight_no_display), (unsigned long long)d.flight_other_surface,
             (unsigned long long)d.flight_no_display, (unsigned long long)d.flight_late);
}

// The display shown by the app (avf-gpu-ws=2, "the display"), since the process started: the framebuffers marked, the presentations
// sent and the app's answers (shown, no surface: the app's screen off or its overlay gone, the surface refused, nothing new since the
// last, held: WS2 part 4, CoreAnimation commits and waits in the middle of a frame every 64 render targets, and the app shows such a
// presentation only once it knows the frame did not go on in that framebuffer), and the copy into the app's surface; and the frames
// whose framebuffer bytes were behind the GPU's copy the app showed instead (WS2 part 2).
static void displayLine() {
    struct nmb_remote_display d;
    nmb_remote_display(&d);
    if (d.refused) {
        fprintf(stderr, "%s: display: the app does not show it (an app before WS2): the framebuffers are written back as before\n", kWS);
        return;
    }
    const uint64_t shown = d.answers[UG_DISPLAY_SHOWN];
    fprintf(stderr, "%s: display: %llu framebuffers shown by the app; %llu presentations sent, the app answered %llu shown, %llu without a "
            "surface, %llu refused by the surface, %llu with nothing new, %llu held in the middle of a frame%s; copy %.2f ms each (worst "
            "%.2f ms), post %.2f ms each; %llu with the framebuffer's bytes behind the app's GPU copy\n", kWS,
            (unsigned long long)d.framebuffers, (unsigned long long)d.presents, (unsigned long long)shown,
            (unsigned long long)d.answers[UG_DISPLAY_NO_SURFACE], (unsigned long long)d.answers[UG_DISPLAY_SURFACE_FAILED],
            (unsigned long long)d.answers[UG_DISPLAY_NOTHING_NEW], (unsigned long long)d.answers[UG_DISPLAY_HELD],
            d.other ? " (and other answers)" : "",
            shown ? d.copy_us / 1e3 / shown : 0.0, d.copy_worst_us / 1e3, shown ? d.post_us / 1e3 / shown : 0.0,
            (unsigned long long)d.behind);
    char flight[400];
    flightLine(flight, sizeof flight, d);
    fprintf(stderr, "%s: display: %s\n", kWS, flight);
}

static void windowServerStatus(unsigned up, bool details) {
    static struct nmb_remote_counts last;
    static unsigned lastUp;
    struct nmb_remote_health h;
    nmb_remote_health(&h);
    struct nmb_remote_counts c = {};
    nmb_remote_counts(&c);
    fprintf(stderr, "%s: %u s on the tablet's GPU: %llu command buffers done (%llu failed), %u in flight (oldest %.1f s), the app last "
            "heard from %.1f s ago; surface imports and other no-copy buffers %llu (%.1f MiB)\n", kWS, up,
            (unsigned long long)h.completed, (unsigned long long)h.failed, h.in_flight, h.oldest_in_flight_us / 1e6,
            h.since_received_us / 1e6, (unsigned long long)h.no_copy_buffers, h.no_copy_bytes / 1048576.0);
    char work[400], split[400], wb[300];
    workLine(work, sizeof work, c, &last);
    splitLine(split, sizeof split, c, &last);
    wsSay("%s: from %u to %u s: %s", kWS, lastUp, up, work);   // task 16: whole in the unified log too
    wsSay("%s: from %u to %u s: %s", kWS, lastUp, up, split);
    if (writeBackLine(wb, sizeof wb, c, &last)) wsSay("%s: from %u to %u s: %s", kWS, lastUp, up, wb);
    last = c;
    lastUp = up;
    // The display: SkyLight composites into the display's framebuffers (IOSurface imports, which WindowServer names) and swaps once
    // the frame's write-back is in them (nmb-remote.c, "presentation"). The names say which surfaces the write-backs go to.
    fprintf(stderr, "%s: surfaces: %llu imported, %llu write-backs into them; by name, the most written back first:\n", kWS,
            (unsigned long long)h.surfaces, (unsigned long long)h.surface_write_backs);
    surfaceLines(details ? 12 : 5);
    fprintf(stderr, "%s: presentations that waited for their write-back %llu (mean %.1f ms, worst %.1f ms, %llu gave up); write-backs "
            "skipped %llu (%.0f KiB not writable here)\n", kWS, (unsigned long long)h.presents,
            h.presents ? h.present_us / 1e3 / h.presents : 0.0, h.present_worst_us / 1e3, (unsigned long long)h.present_timeouts,
            (unsigned long long)h.skips, h.skipped_bytes / 1024.0);
    if (gDisplay) displayLine();
    char status[512] = "", problem[512] = "", stubs[4096] = "";
    native_bridge_metal_status(status, sizeof status);
    const uint64_t problems = native_bridge_metal_first_problem(problem, sizeof problem);
    fprintf(stderr, "%s: frontend %.150s; problems %llu\n", kWS, status[0] ? status : "-", (unsigned long long)problems);
    // Apple's extended-range formats, which the app holds as RGBA16Float (nmb-remote.c, "extended range"; WS1 part 8): gp18's glass.
    if (c.xr_textures || c.xr_pipelines || c.xr_refused || c.xr_other_views || c.xr_over)
        fprintf(stderr, "%s: extended range (BGR10_XR and the like, held as RGBA16Float in the app): %llu textures and views, %llu "
                "pipelines, %llu CPU copies converted, %llu GPU copies refused, %llu views passed on as they are; %llu textures over "
                "surfaces and buffers (converted in the app)\n", kWS,
                (unsigned long long)c.xr_textures, (unsigned long long)c.xr_pipelines, (unsigned long long)c.xr_cpu_copies,
                (unsigned long long)c.xr_refused, (unsigned long long)c.xr_other_views, (unsigned long long)c.xr_over);
    char handoff[320];   // gp46
    handoffLine(handoff, sizeof handoff, c);
    fprintf(stderr, "%s: %s\n", kWS, handoff);
    char video[320];   // gp47
    if (videoLine(video, sizeof video, c)) fprintf(stderr, "%s: %s\n", kWS, video);
    if (!details) return;
    if (problems) sayLong("first problem", problem);
    nmb_remote_unimplemented_report(stubs, sizeof stubs);
    char title[64];
    snprintf(title, sizeof title, "stub calls (%llu)", (unsigned long long)nmb_remote_unimplemented_calls());
    sayLong(title, stubs[0] ? stubs : "none");
    std::string selectors;
    {
        std::lock_guard<std::mutex> lock(gMissingLock);
        if (gMissing)
            for (const std::string &sel : *gMissing) selectors += (selectors.empty() ? "" : ", ") + sel;
    }
    sayLong("missing selectors", selectors.empty() ? "none" : selectors.c_str());
}

// The watchdog's end of this WindowServer. A planned end (the trial is over, the connection to the app ended, the GPU fails every
// command buffer) exits with kPlannedExit: an exit is no crash, so there is no crash report and no "WindowServer quit unexpectedly" at
// the next login, which gp16's abort at the end of its trial left. launchd starts WindowServer again as after a crash (its job is
// started on demand, by its Mach services, when loginwindow asks again). A hang (a command buffer the app has not answered) still
// aborts, for the crash report's stacks of every thread. AVF_REMOTE_METAL_WATCHDOG_EXIT (the Mac host test) exits with its code
// in both cases.
static const int kPlannedExit = 75;   // EX_TEMPFAIL
[[noreturn]] static void windowServerGiveUp(unsigned up, const char *reason, bool hang) {
    windowServerStatus(up, true);
    copyLeaseEnd();   // task 16: WindowServer comes back on AVFSoftMetal: DroidVMDisplay copies its swaps at once
    if (!writeGuard(reason)) fprintf(stderr, "%s: cannot write %s\n", kWS, tryingPath());
    fprintf(stderr, "%s: watchdog: %s\n", kWS, reason);
    const char *code = getenv("AVF_REMOTE_METAL_WATCHDOG_EXIT");
    const int exitCode = code ? atoi(code) : kPlannedExit;
    if (hang && !code)
        fprintf(stderr, "%s: WindowServer aborts here (a hang: its crash report has the stacks); launchd starts it again, which finds %s "
                "and composites with AVFSoftMetal\n", kWS, tryingPath());
    else
        fprintf(stderr, "%s: WindowServer exits here (code %d, no crash report); launchd starts it again, which finds %s and composites "
                "with AVFSoftMetal\n", kWS, exitCode, tryingPath());
    fflush(stderr);
    if (!hang || code) _exit(exitCode);
    abort();
}

// gp50 (task 13), with activityLine, in a line of its own (the console cuts at about 200 characters): of the apps' frames that came
// here by the surface hand-off in those seconds, how many, how long after their app's command buffer was done (its stamp, just
// before the completed handlers that present the frame) this process committed the command buffer that composites them (on average;
// the worst since WindowServer connected), those older than a second, and the frames drawn and presented that never got here (replaced on
// their surface before WindowServer took them). With a drawable that comes back ~80 ms after its present (gp48), this tells the
// wait for WindowServer to composite the frame from the wait after that for WindowServer to let go of it.
static void handoffAgeLine(unsigned up, const struct nmb_remote_counts &c) {
    static uint64_t frames, ageUs, stale, skipped;
    const uint64_t n = c.handoff_frames - frames;
    if (n) {
        const uint64_t aged = n - (c.handoff_stale - stale);
        wsSay("%s: %u s: hand-off: %llu app frames composited, %.1f ms after their app's command buffer was done (worst so far "
                "%.1f), %llu over a second, %llu never composited", kWS, up, (unsigned long long)n,
                aged ? (c.handoff_age_us - ageUs) / 1e3 / aged : 0.0, c.handoff_age_worst_us / 1e3,
                (unsigned long long)(c.handoff_stale - stale), (unsigned long long)(c.handoff_skipped - skipped));
    }
    frames = c.handoff_frames, ageUs = c.handoff_age_us, stale = c.handoff_stale, skipped = c.handoff_skipped;
}

// Every 5 s with presentations in them (the watchdog's): the presentations (command buffers that wrote an IOSurface and waited for
// their write-back, as SkyLight's commitAndWaitUntilSubmitted does before a swap; one that only wrote an intermediate surface counts
// too, so this is at most the display's frame rate), per second, the command buffers and the app's time for each, the presentations'
// waits, and the write-backs. A 600 s trial's interactions (Control Center, a window drag, scrolling) show as runs of these lines.
static void activityLine(unsigned up, const struct nmb_remote_health &h, const struct nmb_remote_counts &c) {
    static uint64_t presents, presentUs, commits, appUs, written, handed, shownBefore, behindBefore, heldBefore, videoBefore;
    static uint64_t flightBefore, flightWaitsBefore, flightWaitUsBefore, recordsBefore, writeUsBefore, comparedBefore, syncUsBefore;
    static uint64_t writesBefore, timerBefore;   // task 16
    static uint64_t skippedBefore, slowestBefore;   // gp52
    static unsigned since;
    struct nmb_remote_display d = {};
    if (gDisplay) nmb_remote_display(&d);
    // gp48: a presentation in flight did not wait for its own command buffer (h.presents counts those that did)
    const uint64_t waited = h.presents - presents, flights = d.in_flight - flightBefore, frames = waited + flights;
    const uint64_t shown = d.answers[UG_DISPLAY_SHOWN];
    if (frames && up > since) {
        const uint64_t cbs = c.commits - commits;
        char display[192] = "", held[64] = "";
        if (d.answers[UG_DISPLAY_HELD] > heldBefore)   // WS2 part 4
            snprintf(held, sizeof held, ", held %llu in the middle of a frame", (unsigned long long)(d.answers[UG_DISPLAY_HELD] - heldBefore));
        if (gDisplay && !d.refused)
            snprintf(display, sizeof display, "; the app showed %llu%s%s", (unsigned long long)(shown - shownBefore), held,
                     d.behind > behindBefore ? " (some with the framebuffer's bytes behind its GPU copy)" : "");
        char handoff[64] = "";   // gp46
        if (c.handoff_bytes != handed) snprintf(handoff, sizeof handoff, "; handed over %.2f MiB", (c.handoff_bytes - handed) / 1048576.0);
        char video[48] = "";   // gp47: video frames' textures made (nmb-remote.c, "video frames")
        if (c.ycbcr_textures != videoBefore)
            snprintf(video, sizeof video, "; video frames %llu", (unsigned long long)(c.ycbcr_textures - videoBefore));
        char fb[96] = "";   // gp52
        if (c.display_skipped_bytes != skippedBefore || c.compare_slowest_us != slowestBefore)
            snprintf(fb, sizeof fb, " (framebuffers skipped %.1f MiB; slowest compare %.2f MiB in %.1f ms)",
                     (c.display_skipped_bytes - skippedBefore) / 1048576.0 / frames, c.compare_slowest_bytes / 1048576.0,
                     c.compare_slowest_us / 1e3);
        char flight[128] = "";   // gp48
        if (flights) {
            const uint64_t waits = d.flight_waits - flightWaitsBefore;
            snprintf(flight, sizeof flight, ", %llu in flight (%llu waited for the one before, %.1f ms each)", (unsigned long long)flights,
                     (unsigned long long)waits, waits ? (d.flight_wait_us - flightWaitUsBefore) / 1e3 / waits : 0.0);
        }
        // gp48: the records sent and the time their writes took, a presentation's share (the guest's side of a frame); task 16: in
        // how many writes (nmb-remote.c, "the send buffer"), and how many of those the flusher's timer made
        wsSay("%s: %u s: %llu presentations in %u s (%.1f/s), %llu command buffers (app %.0f ms each), presentations waited "
                "%.0f ms each%s; a presentation: %.0f records written in %.1f ms (%.1f writes, %.1f by the timer), commits compared "
                "%.1f MiB in %.1f ms%s; write-backs %.2f MiB%s%s%s", kWS, up, (unsigned long long)frames, up - since,
                (double)frames / (up - since), (unsigned long long)cbs, cbs ? (c.cb_app_us - appUs) / 1e3 / cbs : 0.0,
                waited ? (h.present_us - presentUs) / 1e3 / waited : 0.0, flight, (double)(c.sent_records - recordsBefore) / frames,
                (c.write_us - writeUsBefore) / 1e3 / frames, (double)(c.send_writes - writesBefore) / frames,
                (double)(c.timer_flushes - timerBefore) / frames, (c.commit_compared_bytes - comparedBefore) / 1048576.0 / frames,
                (c.commit_sync_us - syncUsBefore) / 1e3 / frames, fb, (c.buffer_data_bytes - written) / 1048576.0, handoff, video,
                display);
    }
    if (frames && up > since) handoffAgeLine(up, c);   // gp50
    presents = h.presents, presentUs = h.present_us, commits = c.commits, appUs = c.cb_app_us, written = c.buffer_data_bytes;
    handed = c.handoff_bytes, videoBefore = c.ycbcr_textures;
    flightBefore = d.in_flight, flightWaitsBefore = d.flight_waits, flightWaitUsBefore = d.flight_wait_us;
    recordsBefore = c.sent_records, writeUsBefore = c.write_us, comparedBefore = c.commit_compared_bytes, syncUsBefore = c.commit_sync_us;
    writesBefore = c.send_writes, timerBefore = c.timer_flushes;
    skippedBefore = c.display_skipped_bytes, slowestBefore = c.compare_slowest_us;   // gp52
    shownBefore = shown, behindBefore = d.behind, heldBefore = d.answers[UG_DISPLAY_HELD];
    since = up;
}

// gp48, AVFDisplayLink's lease (avf/kext/AVFDisplayLink/AVFDisplayLink.cpp, "the lease"): while the app shows the display (WS2) the
// boot framebuffer under its overlay holds a still picture, and AVFDisplayLink's copy of it thirty times a second out of uncached
// memory is kernel_task's time for nothing, so it copies slowly (avf-display-slow-ms, 500 by default) while the lease lasts; renewed
// here every second for 3 s. Off (its copies at their period as before, from the next second) with /var/db/AVFRemoteMetal.scan
// saying 0 or off, read every second. A kernel without the sysctl (before gp48) is told nothing more.
static void displayLease() {
    static int state;   // 0 not yet, 1 renewing, 2 off here, 3 no such sysctl
    if (!gDisplay || state == 3) return;
    if (fileSaysOff("/var/db/AVFRemoteMetal.scan")) {
        if (state == 1) {
            int none = 0;   // the lease ends now
            sysctlbyname("debug.avf_display_lease", nullptr, nullptr, &none, sizeof none);
        }
        if (state != 2)
            fprintf(stderr, "%s: display: AVFDisplayLink's copies at their period (/var/db/AVFRemoteMetal.scan says off)\n", kWS);
        state = 2;
        return;
    }
    struct nmb_remote_display d = {};
    nmb_remote_display(&d);
    if (d.refused || !d.framebuffers) return;
    int ms = 3000;
    if (sysctlbyname("debug.avf_display_lease", nullptr, nullptr, &ms, sizeof ms)) {
        state = 3;
        fprintf(stderr, "%s: display: no AVFDisplayLink lease (debug.avf_display_lease: %s): its copies stay at their period\n", kWS,
                strerror(errno));
        return;
    }
    if (state != 1)
        fprintf(stderr, "%s: display: AVFDisplayLink copies the boot framebuffer slowly while the app shows the display (a lease of 3 "
                "s, renewed every second; sysctl debug.avf_display_scans counts them)\n", kWS);
    state = 1;
}

// Task 16, DroidVMDisplay's lease (avf/patches/macos-droidvm/0007, sysctl debug.droidvm_display_lease): while the app shows the
// display, DroidVMDisplay copied each swapped framebuffer on the CPU into the boot framebuffer under the app's overlay (5.4 ms each,
// gp50; on WS2 those pages hold no picture) and made each swap wait for the copy before it. While the lease lasts a swap completes at
// once with no copy; renewed here every second for 3 s, like AVFDisplayLink's. Off (copies as before, from the next swap) with
// /var/db/AVFRemoteMetal.skipcopy saying 0 or off, read every second. A kernel without the sysctl (before 0007) is told nothing more.
static int gCopyLeaseState;   // 0 not yet, 1 renewing, 2 off here, 3 no such sysctl
static void copyLeaseEnd() {
    if (gCopyLeaseState != 1) return;
    int none = 0;
    sysctlbyname("debug.droidvm_display_lease", nullptr, nullptr, &none, sizeof none);
    gCopyLeaseState = 0;
}
static void copyLease() {
    if (!gDisplay || gCopyLeaseState == 3) return;
    if (fileSaysOff("/var/db/AVFRemoteMetal.skipcopy")) {
        copyLeaseEnd();
        if (gCopyLeaseState != 2)
            fprintf(stderr, "%s: display: DroidVMDisplay copies every swap as before (/var/db/AVFRemoteMetal.skipcopy says off)\n", kWS);
        gCopyLeaseState = 2;
        return;
    }
    struct nmb_remote_display d = {};
    nmb_remote_display(&d);
    if (d.refused || !d.framebuffers) return;
    int ms = 3000;
    if (sysctlbyname("debug.droidvm_display_lease", nullptr, nullptr, &ms, sizeof ms)) {
        gCopyLeaseState = 3;
        fprintf(stderr, "%s: display: no DroidVMDisplay lease (debug.droidvm_display_lease: %s, a kernel before 0007): it copies every "
                "swap\n", kWS, strerror(errno));
        return;
    }
    if (gCopyLeaseState != 1)
        fprintf(stderr, "%s: display: DroidVMDisplay completes the swaps without copying them while the app shows the display (a lease "
                "of 3 s, renewed every second)\n", kWS);
    gCopyLeaseState = 1;
}

// Task 16 (nmb-remote.c, "the send buffer"): the records go in batches unless AVF_GPU_COALESCE says otherwise in the environment or
// /var/db/AVFRemoteMetal.coalesce says 0 or off (a write per record, as before), read every second (the watchdog's) so that writing
// it switches a running WindowServer; at the device's opening for the other processes. AVF_REMOTE_METAL_COALESCE_FILE names another
// file (the Mac host test).
static const char *coalesceFile() {
    const char *path = getenv("AVF_REMOTE_METAL_COALESCE_FILE");
    return path && *path ? path : "/var/db/AVFRemoteMetal.coalesce";
}
static void coalesceAtOpen() {
    if (!getenv("AVF_GPU_COALESCE") && fileSaysOff(coalesceFile())) nmb_remote_set_coalesce(0);
}

// gp56 (nmb-remote.c, "an app's drawables at a commit"): an app's commits compare its CAMetalLayer drawables only when their seed has
// moved, unless AVF_GPU_DRAWSKIP=0 in the environment or /var/db/AVFRemoteMetal.drawskip says 0 or off (then at every commit, as
// before), read at the device's opening. WindowServer compares its imports of them as before either way.
static void drawSkipAtOpen() {
    const char *env = getenv("AVF_GPU_DRAWSKIP");
    const bool compare = env && *env ? !strcmp(env, "0") || !strcmp(env, "off") : fileSaysOff("/var/db/AVFRemoteMetal.drawskip");
    if (compare) {
        nmb_remote_set_drawable_compare(true);
        fprintf(stderr, "AVFRemoteMetal: drawables compared at every commit, as before gp56 (drawskip off)\n");
    }
}
static void coalesceSwitch() {
    static int off = -1;
    if (getenv("AVF_GPU_COALESCE")) return;
    const int now = fileSaysOff(coalesceFile()) ? 1 : 0;
    if (now == off) return;
    if (off >= 0 || now) nmb_remote_set_coalesce(now ? 0 : UINT32_MAX);
    off = now;
    const uint32_t bytes = nmb_remote_coalesce();
    if (bytes) fprintf(stderr, "%s: records: written in batches of up to %u bytes (nmb-remote's send buffer)\n", kWS, bytes);
    else fprintf(stderr, "%s: records: a write each, as before task 16 (%s says off)\n", kWS, coalesceFile());
}

// gp52 (nmb-remote.c, "the display's framebuffers at a commit"): WindowServer's commits do not compare the display's framebuffers
// unless /var/db/AVFRemoteMetal.fbskip says 0 or off (then they compare them as before gp52), read every second (the watchdog's).
// AVF_REMOTE_METAL_FBSKIP_FILE names another file (the Mac host test).
static const char *fbSkipFile() {
    const char *path = getenv("AVF_REMOTE_METAL_FBSKIP_FILE");
    return path && *path ? path : "/var/db/AVFRemoteMetal.fbskip";
}
static void fbSkipSwitch() {
    static int compare = -1;
    if (!gDisplay) return;
    const int now = fileSaysOff(fbSkipFile()) ? 1 : 0;
    if (now == compare) return;
    nmb_remote_set_display_compare(now);
    compare = now;
    fprintf(stderr, "%s: display: the commits %s\n", kWS,
            now ? "compare the framebuffers' pages as before gp52 (the fbskip file says off)" : "skip the framebuffers' pages (gp52)");
}

// gp49 (task 10), QuickTime's paused frame black: QuartzCore's compositor in WindowServer may take a layer whose contents are an
// IOSurface it can show as it is (a paused video's frame, a two-plane '420v' surface) out of the frame and hand it to the display
// as a layer of its own (CA::OGL::detach_contents, CA::WindowServer::IOMFBDisplay::detach_layer: "detached layers"), leaving a clear
// hole in the framebuffer for it. Here nothing shows such a layer: with WS2 the app shows the 'CA Framebuffer' surfaces, and
// DroidVMDisplay (gp47's console: "swap layers 0x7: 1: 1280x800 BGRA 2: 1280x912 420v") shows one surface. So the paused frame
// went black (the hole) once QuartzCore detached it, at the first re-composite after the pause (the controls fading, a tap). On a
// VZ guest QuartzCore never detaches (CADeviceIsVirtualized, reason 0xb), but the boot argument vmm-hidden=WindowServer hides
// kern.hv_vmm_present from it (its BGRA framebuffer needs that). Its debug option CA_DISABLE_DETACHED (detach_contents reads it at
// each layer: reason 0x10, composited) keeps every layer in the frame. Set here once the gate has passed, by name (the options'
// order is QuartzCore's; CAGetDebugOptionEnvVariableName answers NULL past the last), with CASetDebugOption (QuartzCore's own SPI:
// it reads its options from the environment first, so a later read does not undo it). On unless AVF_GPU_DETACH=1 (or on) in the
// environment, or else /var/db/AVFRemoteMetal.detach saying 1 or on: QuartzCore may detach as before gp49. The file is read again
// every second (the watchdog); AVF_REMOTE_METAL_DETACH_FILE names another file (the Mac host test).
static const char *detachFile() {
    const char *path = getenv("AVF_REMOTE_METAL_DETACH_FILE");
    return path && *path ? path : "/var/db/AVFRemoteMetal.detach";
}
// Whether QuartzCore may detach layers (false: our default), and why, into setting.
static bool detachWanted(char *setting, size_t size) {
    char text[32] = "";
    const char *where = "AVF_GPU_DETACH";
    if (const char *e = getenv("AVF_GPU_DETACH")) snprintf(text, sizeof text, "%s", e);
    else if (FILE *file = fopen(detachFile(), "r")) {
        text[fread(text, 1, sizeof text - 1, file)] = 0;
        fclose(file);
        where = detachFile();
    } else where = nullptr;
    const char *word = text + strspn(text, " \t\r\n");
    const bool on = (word[0] == '1' && (!word[1] || strchr(" \t\r\n#", word[1]))) ||
                    (!strncmp(word, "on", 2) && (!word[2] || strchr(" \t\r\n#", word[2])));
    if (on) snprintf(setting, size, "on, as before gp49 (%s says so)", where);
    else snprintf(setting, size, "off%s%s%s", where ? " (" : "", where ? where : "", where ? ")" : "");
    return on;
}
// QuartzCore's option, set when it differs from the wish (the watchdog's every second; first from windowServerDevice). -1: not
// looked up yet, -2: QuartzCore without it (said once).
static int gDetachOption = -1;
static int gDetachSet = -1;   // what was last set: 0 QuartzCore may detach, 1 not
static void detachSwitch() {
    if (gDetachOption == -2) return;
    using NameFn = const char *(*)(int);
    using SetFn = void (*)(int, int);
    using GetFn = bool (*)(int);
    static NameFn name;
    static SetFn set;
    static GetFn get;
    if (gDetachOption == -1) {
        // In WindowServer QuartzCore is loaded (SkyLight's); not loaded, it is not this process's compositor: left alone.
        void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_LAZY | RTLD_NOLOAD);
        name = qc ? (NameFn)dlsym(qc, "CAGetDebugOptionEnvVariableName") : nullptr;
        set = qc ? (SetFn)dlsym(qc, "CASetDebugOption") : nullptr;
        get = qc ? (GetFn)dlsym(qc, "CAGetDebugOption") : nullptr;
        for (int i = 0; name && set && get && i < 1024; i++) {
            const char *n = name(i);
            if (!n) break;
            if (!strcmp(n, "CA_DISABLE_DETACHED")) {
                gDetachOption = i;
                break;
            }
        }
        if (gDetachOption < 0) {
            gDetachOption = -2;
            fprintf(stderr, "%s: QuartzCore's detached layers: left as they are (%s)\n", kWS,
                    !qc ? "QuartzCore is not loaded in this process"
                        : !name || !set || !get ? "no CAGetDebugOptionEnvVariableName, CASetDebugOption or CAGetDebugOption"
                                                : "no debug option CA_DISABLE_DETACHED");
            return;
        }
    }
    char setting[200];
    const int off = detachWanted(setting, sizeof setting) ? 0 : 1;
    if (off == gDetachSet) return;
    const bool first = gDetachSet < 0;
    set(gDetachOption, off);
    gDetachSet = off;
    const bool now = get(gDetachOption);
    fprintf(stderr, "%s: QuartzCore's detached layers%s: %s; CA_DISABLE_DETACHED (debug option %d) %s%s\n", kWS, first ? "" : " now",
            setting, gDetachOption, now ? "set" : "clear", (bool)off == now ? "" : " (NOT as asked)");
}

// gp48: /var/db/AVFRemoteMetal.flight read again (the watchdog's, every second), and a change passed on.
static void flightSwitch() {
    if (!gDisplay) return;
    const uint32_t depth = flightDepth();
    if (depth == gFlightDepth) return;
    gFlightDepth = depth;
    nmb_remote_set_flight(depth);
    fprintf(stderr, "%s: display: frames in flight now %s%s\n", kWS, depth ? "on" : gFlightSetting,
            depth > 1 ? " (more than one left not done)" : "");
}

struct WSWatch { uint32_t trial; uint64_t start; };
static bool gQuiet;   // the flag's option quiet (below, WindowServer's options), set before the watchdog starts

// An exit of the process (ws-frames in the Mac host test; WindowServer itself ends by the watchdog's _exit, abort or a signal) runs
// the static destructors, among them the frontend's mutexes, which the watchdog's lines take: a TSan build, which sleeps a second in
// exit, aborted on a destroyed mutex (std::system_error). The watchdog does its work under gWatchWork, and an atexit handler,
// registered when the watchdog starts and so run before those destructors, stops it. The watchdog's own end is _exit or abort.
static pthread_mutex_t gWatchWork = PTHREAD_MUTEX_INITIALIZER;
static bool gWatchStopped;
static void windowServerWatchStop(void) {
    pthread_mutex_lock(&gWatchWork);
    gWatchStopped = true;
    pthread_mutex_unlock(&gWatchWork);
}

static void *windowServerWatch(void *arg) {
    const WSWatch watch = *(WSWatch *)arg;
    delete (WSWatch *)arg;
    pthread_setname_np("AVFRemoteMetal watchdog");
    struct Seen { unsigned up; uint64_t completed, failed; } seen[16] = {};
    unsigned next = 5, count = 0, nextActivity = 5;
    for (;;) {
        sleep(1);
        pthread_mutex_lock(&gWatchWork);
        if (gWatchStopped) {
            pthread_mutex_unlock(&gWatchWork);
            return nullptr;
        }
        const unsigned up = (unsigned)((nowUsWS() - watch.start) / 1000000u);
        struct nmb_remote_health h;
        nmb_remote_health(&h);
        seen[count++ % 16] = {up, h.completed, h.failed};
        const Seen *before = nullptr;   // the newest look at least 10 s old
        for (const Seen &s : seen)
            if (s.up + 10 <= up && (!before || s.up > before->up) && (s.completed || s.failed || s.up)) before = &s;
        char reason[256] = "";
        bool hang = false;
        if (h.dead || !h.open)
            snprintf(reason, sizeof reason, "the connection to the app ended");
        else if (h.in_flight && h.oldest_in_flight_us > 20000000u && h.since_received_us > 10000000u)
            hang = snprintf(reason, sizeof reason, "a command buffer has waited %.0f s for the app, which has sent nothing for %.0f s",
                            h.oldest_in_flight_us / 1e6, h.since_received_us / 1e6) > 0;
        else if (before && h.failed - before->failed >= 10 && h.completed == before->completed)
            snprintf(reason, sizeof reason, "%llu command buffers failed in the last %u s and none completed",
                     (unsigned long long)(h.failed - before->failed), up - before->up);
        else if (watch.trial && up >= watch.trial)
            snprintf(reason, sizeof reason, "the trial of %u s is over (the flag's third field; 0 runs without a limit)", watch.trial);
        if (reason[0]) windowServerGiveUp(up, reason, hang);
        displayLease();   // gp48
        copyLease();      // task 16
        coalesceSwitch();
        fbSkipSwitch();   // gp52
        flightSwitch();
        detachSwitch();   // gp49
        if (up >= nextActivity && !gQuiet) {
            struct nmb_remote_counts c = {};
            nmb_remote_counts(&c);
            activityLine(up, h, c);
            nextActivity = up - up % 5 + 5;
        }
        if (up >= next) {   // the details (first problem, stub calls, missing selectors) at 15 s too: gp14's ended at 8 s
            windowServerStatus(up, next == 15 || (up >= 60 && (up < 120 || (!gQuiet && up % 600 < 60))));
            next = next < 15 ? 15 : next < 30 ? 30 : next < 60 ? 60 : next + (gQuiet ? 600 : 60);
        }
        pthread_mutex_unlock(&gWatchWork);
    }
}

// WindowServer's options, the words after the flag's numbers (WS1 part 7):
//   wbonly=TEXT   once the gate has passed, write back only into the IOSurfaces whose name (WindowServer labels its surfaces; the
//                 status lines list them) has TEXT in it; what the GPU writes into the others stays in the app (UG_OBJECT_KEEP), for
//                 the GPU's later reads. Up to 4 of them, any of which may match. An experiment: a surface the CPU here reads after the
//                 GPU wrote it then shows what the CPU last put there.
//   wb=MODE       what the app's write-back compares after each command buffer (WS1 part 9): ranges (an app of part 9 does so
//                 unasked: the bytes the command buffer's commands may write), written (all of each shared buffer they may write) or
//                 held (every shared buffer it holds, as before part 9: the fallback if ranges misses writes). Sent once the app is
//                 connected, before the gate.
//   wbcheck=N     every N command buffers one compares all it holds and counts the bytes changed outside the ranges ("missed" in
//                 the status lines); the app's default is 30.
//   display=TEXT  avf-gpu-ws=2 (WS2 part 1): the display's framebuffers are the IOSurfaces whose name has TEXT in it, instead of
//                 'CA Framebuffer' (what WindowServer names them). Up to 4, any of which may match. Said and ignored with avf-gpu-ws=1.
//   quiet         WS2 as the normal path ("5100 5 0 quiet"): no line of frames every 5 s (activityLine), and after the first minute a
//                 status line every 10 minutes instead of every minute, the details only at 15 and 60 s; the gate's lines, the
//                 watchdog's and its last status stay.
// An unknown word is said and ignored.
static std::vector<std::string> gWriteBackOnly, gDisplayNames;
static std::atomic<bool> gKeepArmed{false};   // after the gate: its own surfaces must come back

// ---- the display (avf-gpu-ws=2, WS2 part 1) ----
//
// With avf-gpu-ws=1 every frame SkyLight composites on the tablet's GPU comes back over vsock into the display's framebuffer (the
// write-back) before the swap, for DroidVMDisplay to copy and AVFDisplayLink's tiles to take to the app again: gp27 sent 279 of its
// 290 MiB down for 'CA Framebuffer', 12-26 ms a command buffer at 70-80 MiB/s. With avf-gpu-ws=2 the app shows those framebuffers
// itself: once the gate has passed, an import of a surface named 'CA Framebuffer' (display=) is marked as the display's
// (nmb-remote's UG_OBJECT_DISPLAY: no write-back), and each presentation, once its command buffer is done, has the app copy the
// framebuffer drawn last into its overlay surface, which it lays over the VM's screen (nmb-remote.c and ddgpu.c, "the display").
// What does not change: the gate, the watchdog and the trial; every other surface is written back (the capture surfaces of guest
// screenshots, window snapshots); the presentation still waits for its command buffer, so CoreAnimation stays a frame at most ahead.
// What changes for the kernel: nothing in this part. DroidVMDisplay still takes each swap and copies the framebuffer's guest pages,
// now a still picture (what the CPU last put there), into the scanout with its software cursor over it, and AVFDisplayLink sends the
// tiles that change (the cursor's) to the app, whose overlay covers them; the cursor shown is the tablet's own pointer (the app's
// overlay shows Android's arrow), not macOS's. When the app goes, the watchdog ends WindowServer as before, and the next one composites
// with AVFSoftMetal, whose frames reach the screen through DroidVMDisplay again.
static std::atomic<bool> gDisplayArmed{false};

static void windowServerOptions(const std::string &options) {
    size_t at = 0;
    while (at < options.size()) {
        const size_t start = options.find_first_not_of(' ', at);
        if (start == std::string::npos) break;
        const size_t end = std::min(options.find(' ', start), options.size());
        const std::string word = options.substr(start, end - start);
        at = end;
        if (word.rfind("wbonly=", 0) == 0 && word.size() > 7 && gWriteBackOnly.size() < 4) gWriteBackOnly.push_back(word.substr(7));
        else if (word == "wb=held") gWriteBackMode = UG_WB_HELD;
        else if (word == "wb=written") gWriteBackMode = UG_WB_WRITTEN;
        else if (word == "wb=ranges") gWriteBackMode = UG_WB_RANGES;
        else if (word.rfind("wbcheck=", 0) == 0 && word.size() > 8 && strspn(word.c_str() + 8, "0123456789") == word.size() - 8 &&
                 word.size() <= 15)
            gWriteBackEvery = (uint32_t)std::max(1ul, strtoul(word.c_str() + 8, nullptr, 10));
        else if (word.rfind("display=", 0) == 0 && word.size() > 8 && gDisplayNames.size() < 4 && gDisplay)
            gDisplayNames.push_back(word.substr(8));
        else if (word.rfind("display=", 0) == 0 && !gDisplay)
            fprintf(stderr, "%s: the flag's option '%s' is for avf-gpu-ws=2; ignored\n", kWS, word.c_str());
        else if (word == "quiet")
            gQuiet = true;
        else
            fprintf(stderr, "%s: the flag's option '%s' is not one of this build's (wbonly=TEXT, wb=ranges|written|held, wbcheck=N, "
                    "display=TEXT, quiet); ignored\n", kWS, word.c_str());
    }
}

// nmb-remote asks about each IOSurface the frontend imports; the context is the surface, which the frontend retains then: its name
// (kIOSurfaceName, which WindowServer sets on its surfaces), id and shape for the accounting by name, and whether it stays in the app.
static void describeSurface(const void *context, struct nmb_remote_surface_info *out) {
    CFTypeRef object = (CFTypeRef)context;
    if (CFGetTypeID(object) != IOSurfaceGetTypeID()) return;
    IOSurfaceRef surface = (IOSurfaceRef)object;
    out->id = IOSurfaceGetID(surface);
    out->width = (uint32_t)IOSurfaceGetWidth(surface);
    out->height = (uint32_t)IOSurfaceGetHeight(surface);
    out->format = IOSurfaceGetPixelFormat(surface);
    // gp46, the hand-off: the frontend imports a surface's texture as all of its pages, its allocation rounded up to whole pages
    const size_t page = (size_t)getpagesize(), allocation = IOSurfaceGetAllocSize(surface);
    out->base = IOSurfaceGetBaseAddress(surface);
    out->alloc_size = page && allocation ? (allocation + page - 1) / page * page : 0;
    if (CFTypeRef name = IOSurfaceCopyValue(surface, kIOSurfaceName)) {
        if (CFGetTypeID(name) == CFStringGetTypeID()) {
            CFIndex used = 0;   // as much of the name as fits, cut at a character
            CFStringGetBytes((CFStringRef)name, CFRangeMake(0, CFStringGetLength((CFStringRef)name)), kCFStringEncodingUTF8, '?', false,
                             (UInt8 *)out->name, sizeof out->name - 1, &used);
            out->name[used] = 0;
        }
        CFRelease(name);
    }
    out->bytes_per_row = (uint32_t)IOSurfaceGetBytesPerRow(surface);
    auto named = [&](const std::vector<std::string> &texts) {
        return std::any_of(texts.begin(), texts.end(), [&](const std::string &text) { return strstr(out->name, text.c_str()) != nullptr; });
    };
    // One plane, 4 bytes a pixel: a framebuffer the app can copy as it is (nmb-remote checks the format and the size again).
    if (gDisplayArmed.load() && named(gDisplayNames) && !IOSurfaceGetPlaneCount(surface) && IOSurfaceGetBytesPerElement(surface) == 4) {
        out->display = true;
        return;
    }
    if (gWriteBackOnly.empty() || !gKeepArmed.load()) return;
    out->keep = !named(gWriteBackOnly);
}

// The gate, then the device or nil (see above).
static id<MTLDevice> windowServerDevice(uint64_t registryID, uint32_t port, uint32_t seconds, uint32_t trial) {
    const char *const mode = gDisplay ? "avf-gpu-ws=2" : "avf-gpu-ws=1";
    char guard[200];
    snprintf(guard, sizeof guard, "a try of the tablet's GPU (%s) that did not end: WindowServer went down in it (its crash report says how)",
             mode);
    if (!writeGuard(guard)) {
        // Without the guard a crash on the remote device would repeat at every start: no try.
        fprintf(stderr, "%s: cannot make the crash guard %s: no try; AVFSoftMetal as before\n", kWS, tryingPath());
        gWSResult = 3;
        return nil;
    }
    struct nmb_remote_config cfg = {};
    cfg.port = port;
    cfg.window = cfg.chunk = UINT32_MAX;
    cfg.accept_timeout_ms = seconds * 1000u;
    cfg.reply_timeout_ms = 30000;
    cfg.present_after_write_back = true;   // SkyLight swaps after commitAndWaitUntilSubmitted: the frame must be in the surface by then
    cfg.flight = gFlightDepth = gDisplay ? flightDepth() : 0;   // gp48: not a frame into the display's framebuffers (the app shows them)
    handoffConfigure(&cfg, true);          // gp46: the apps' drawables' pages handed over in the app (sets describe_surface)
    coalesceAtOpen();   // task 16
    nmb_remote_configure(&cfg);
    auto gate = std::make_shared<WSGate>();
    gate->registryID = registryID;
    gate->seconds = seconds;
    fprintf(stderr, "%s: %s: the gate waits for the app at most %u s (all of it at most %u s), then the tablet's GPU composites "
            "or AVFSoftMetal does\n", kWS, mode, seconds, seconds + 5);
    const uint64_t t0 = nowUsWS();
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    auto *arg = new std::shared_ptr<WSGate>(gate);
    const bool started = !pthread_create(&thread, &attr, windowServerGate, arg);
    pthread_attr_destroy(&attr);
    if (!started) delete arg;
    bool done = false, passed = false;
    id<MTLDevice> device = nil;
    std::string summary = "no thread for the gate";
    if (started) {
        std::unique_lock<std::mutex> hold(gate->lock);
        done = gate->cv.wait_for(hold, std::chrono::seconds(seconds + 5), [&] { return gate->done; });
        if (done) device = gate->device, passed = gate->passed, summary = gate->summary;
        else gate->abandoned = true, summary = "the gate did not end in time";
        gate->device = nil;
    }
    const double took = (nowUsWS() - t0) / 1e6;
    io_service_t accelerator = MACH_PORT_NULL;
    if (passed) {
        accelerator = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(registryID));
        if (!accelerator) summary += "; but no IOService has the accelerator's registry id, and CompositorMetal needs its port";
    }
    if (!passed || !accelerator) {
        char head[96];
        snprintf(head, sizeof head, "gate FAILED after %.1f s: ", took);
        sayLines(head, summary);
        fprintf(stderr, "%s: WindowServer composites with AVFSoftMetal as before\n", kWS);
        if (device) nmb_remote_disconnect();
        unlink(tryingPath());
        gWSResult = 3;
        return nil;
    }
    // CoreAnimation reads these when it makes its renderer, after the device is registered. Registered defaults are this process's
    // alone and are not written anywhere.
    setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
    [[NSUserDefaults standardUserDefaults]
        registerDefaults:@{@"CAEnableFramebufferCompression" : @NO, @"CAEnableIOSurfaceCompression" : @NO}];
    CFTypeRef compression = CFPreferencesCopyAppValue(CFSTR("CAEnableFramebufferCompression"), kCFPreferencesCurrentApplication);
    const bool compressionOff = compression && CFGetTypeID(compression) == CFBooleanGetTypeID() && !CFBooleanGetValue((CFBooleanRef)compression);
    if (compression) CFRelease(compression);
    iogpu::install(device, accelerator);   // keeps its own reference to the port
    const uint32_t answered = ((uint32_t (*)(id, SEL))objc_msgSend)(device, sel_registerName("acceleratorPort"));
    IOObjectRelease(accelerator);
    char head[96];
    snprintf(head, sizeof head, "gate PASSED in %.1f s: ", took);
    sayLines(head, summary);
    fprintf(stderr, "%s: the tablet's GPU composites: %s for accelerator %#llx, acceleratorPort %#x (CompositorMetal); framebuffer "
            "compression %s\n", kWS, device.name.UTF8String, (unsigned long long)registryID, answered,
            compressionOff ? "off" : "NOT off (CoreAnimation reads another value)");
    detachSwitch();   // gp49: before CoreAnimation's first frame on this device; the watchdog (below) reads the switch again
    fprintf(stderr, "%s: calls wait at most 30 s; watchdog on, trial %s%s; %s stays until this WindowServer ends%s\n", kWS,
            trial ? std::to_string(trial).c_str() : "none", trial ? " s" : "", tryingPath(),
            gQuiet ? "; quiet: no line of frames, a status line every 10 minutes after the first" : "");
    if (!gWriteBackOnly.empty()) {
        std::string list;
        for (const std::string &text : gWriteBackOnly) list += (list.empty() ? "'" : ", '") + text + "'";
        fprintf(stderr, "%s: write-backs only into surfaces named with %s (wbonly); the GPU's writes into the others stay in the app\n",
                kWS, list.c_str());
        gKeepArmed = true;
    }
    if (gDisplay) {
        std::string list;
        for (const std::string &text : gDisplayNames) list += (list.empty() ? "'" : ", '") + text + "'";
        fprintf(stderr, "%s: the display (avf-gpu-ws=2): the app shows the framebuffers named with %s itself, without their write-back; "
                "DroidVMDisplay keeps a still picture under its surface\n", kWS, list.c_str());
        gDisplayArmed = true;
    }
    auto *watch = new WSWatch{trial, nowUsWS()};
    atexit(windowServerWatchStop);
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attr, windowServerWatch, watch)) {
        delete watch;
        fprintf(stderr, "%s: no thread for the watchdog: no try; AVFSoftMetal as before\n", kWS);
        pthread_attr_destroy(&attr);
        nmb_remote_disconnect();
        unlink(tryingPath());
        gWSResult = 3;
        return nil;
    }
    pthread_attr_destroy(&attr);
    gWSResult = 2;
    return device;
}

// WS2 part 5, the default (gpu-app-renderer.md, "WS2 part 5"): without the flag, a WindowServer whose boot arguments have avf-gpu-ws
// (make-avf-boot.py adds avf-gpu-ws=2 to a boot disk with the GPU bundle) tries with these: the port $AVF_GPU_PORT or 5100 (the app's
// RemoteGpu.PORT, which it serves by default), a gate of 5 s (the app connects every 2 s), no trial limit, and the option quiet. A
// flag whose first word is off keeps it on AVFSoftMetal; so do avf-gpu-ws=0 (or none) and the app's gpuserver=0 (the gate fails).
enum : uint32_t { kDefaultGateSeconds = 5 };
static const char kDefaultOptions[] = "quiet";

EXPORT id<MTLDevice> AVFRemoteMetalWindowServer(uint64_t registryID) {
    uint32_t port = 0, seconds = 0, trial = 180;
    std::string options, where;
    bool off = false;
    const bool flagged = systemDeviceWanted("WindowServer", &port, &seconds, &trial, &options, &off, &where);
    const std::string mode = windowServerMode();
    if (flagged && off) {
        fprintf(stderr, "%s: the flag %s says off; AVFSoftMetal as before\n", kWS, where.c_str());
        return nil;
    }
    if (mode.empty() || mode == "0") {
        if (flagged) fprintf(stderr, "%s: the flag is there but not the boot argument avf-gpu-ws; AVFSoftMetal as before\n", kWS);
        else fprintf(stderr, "%s: no boot argument avf-gpu-ws (or avf-gpu-ws=0); AVFSoftMetal as before\n", kWS);
        return nil;
    }
    if (!flagged) {
        seconds = kDefaultGateSeconds, trial = 0, options = kDefaultOptions;
        const char *given = getenv("AVF_GPU_PORT");
        fprintf(stderr, "%s: no flag %s: the defaults: port %s, a gate of %u s, no trial limit, %s (a flag saying off turns the tablet's "
                "GPU off)\n", kWS, where.c_str(), given && *given ? given : "5100", seconds, options.c_str());
    }
    if (mode != "dry" && mode != "1" && mode != "2") {
        fprintf(stderr, "%s: avf-gpu-ws=%s is not in this build (dry, 1 and 2 are); AVFSoftMetal as before\n", kWS, mode.c_str());
        return nil;
    }
    // One answer per process: IOGPU asks once per accelerator, and there is one.
    static std::mutex once;
    static bool asked;
    static id<MTLDevice> answer;
    std::lock_guard<std::mutex> hold(once);
    if (asked) return answer;
    asked = true;
    if (!access(tryingPath(), F_OK)) {
        char why[256] = "";
        if (FILE *f = fopen(tryingPath(), "r")) {
            if (!fgets(why, sizeof why, f)) why[0] = 0;
            fclose(f);
            why[strcspn(why, "\n")] = 0;
        }
        unlink(tryingPath());
        fprintf(stderr, "%s: %s is left from a try that went down with WindowServer: no try this time (the next start tries again)\n",
                kWS, tryingPath());
        fprintf(stderr, "%s: the guard says: %s\n", kWS, why[0] ? why : "nothing");
        gWSResult = 3;
        return nil;
    }
    if (mode == "1" || mode == "2") {
        gDisplay = mode == "2";
        windowServerOptions(options);
        if (gDisplay && gDisplayNames.empty()) gDisplayNames.push_back("CA Framebuffer");
        return answer = windowServerDevice(registryID, port, seconds ? std::min(seconds, 10u) : 3, trial);
    }
    gWSResult = 1;
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    const uint32_t wait = seconds ? seconds : 10;
    auto *dry = new WSDry{port, wait};
    if (pthread_create(&thread, &attr, windowServerDryRun, dry)) {
        delete dry;
        gWSResult = 3;
        fprintf(stderr, "%s: no thread for the dry run\n", kWS);
    } else {
        fprintf(stderr, "%s: dry run (avf-gpu-ws=dry): waiting for the app at most %u s on its own thread; AVFSoftMetal composites\n",
                kWS, wait);
    }
    pthread_attr_destroy(&attr);
    return nil;
}
EXPORT int AVFRemoteMetalWindowServerResult(void) { return gWSResult; }
