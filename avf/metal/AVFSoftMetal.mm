// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-FileCopyrightText: 2026 macOS-DroidVM contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// AVFSoftMetal: a Metal device with no GPU behind it, for the tablet's VM (avf/README.md, the GUI).
//
// macOS 27's WindowServer waits for a Metal device and gives up without one (SkyLight: "No suitable Metal devices present after 30
// seconds"). Which device it composites with is decided by -[MTLDevice acceleratorPort]: with a port SkyLight composites with
// Metal, with 0 it composites on the CPU (CompositorSW; macOS-DroidVM's overlay/metal/NativeAdrenoMetalPlugin.mm, and the notes of
// github.com/Rubanoxd/macos-pixel8a). This plugin gives Metal a device whose port is 0.
//
// How it gets loaded: AVFAccelerator (avf/kext) is an IOAccelerator with MetalPluginName AVFSoftMetal and MetalPluginClassName
// AVFSoftMetalDevice. IOGPU's +[IOGPUMetalDevice registerAcceleratorService:] loads /Library/GPUBundles/AVFSoftMetal.bundle, takes
// the class only if it subclasses IOGPUMetalDevice, and registers what -initWithAcceleratorPort: returns (MTLAddDevice). The file
// must be in the boot's trust cache (make-avf-boot.py --gpu-bundle) for platform processes to map it.
//
// What it returns is not an IOGPUMetalDevice: that class's methods need the IOGPU connection its own initializer opens, and there is
// no GPU to open. It is an instance of a subclass of Metal's _MTLDevice made at load time (the class is private, so it is looked up,
// not linked), with:
//   - the few answers registration and device lookup need (name, registryID, acceleratorPort 0, the service and wrapper setters);
//   - conformance to MTLDevice and MTLDeviceSPI, which MTLAddDevice asserts;
//   - every other MTLDevice and MTLDeviceSPI method that _MTLDevice does not implement answering nil, 0 or NO, and saying so on
//     stderr the first time a process calls it, with
//     the caller's image and symbol. stderr-log=1 puts that in the kernel's log, which is how to learn what SkyLight and QuartzCore
//     ask of a device on this path (methods returning a structure keep _MTLDevice's own answer);
//   - selectors outside the protocol that nothing implements answered the same way (+resolveInstanceMethod:), also logged.
// In WindowServer it also prints a backtrace and the crash annotations on a fatal signal or uncaught exception (below).
// Other processes get no device (-initWithAcceleratorPort:), so they draw on the CPU instead of rendering with this one, except a
// process with a flag /var/db/AVFRemoteMetal.NAME (GPU phase 1c), or named in AVFRemoteMetal's apps.txt with the boot argument
// avf-gpu-apps (the apps' Metal device): it gets AVFRemoteMetal.bundle's device, whose work runs on the tablet's GPU. Without either
// nothing changes. WindowServer asks AVFRemoteMetal with its flag or the boot argument avf-gpu-ws (WS2).
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <IOKit/IOKitLib.h>
#include <os/log.h>
#include <IOSurface/IOSurfaceRef.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <dlfcn.h>
#include <execinfo.h>
#include <initializer_list>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mutex>
#include <pthread.h>
#include <ptrauth.h>
#include <signal.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef AVF_SOFT_METAL_TEST   // test-soft-metal.mm builds this file on a Mac without IOGPU's stub
@interface IOGPUMetalDevice : NSObject
- (id)initWithAcceleratorPort:(io_service_t)port;
@end

@interface AVFSoftMetalDevice : IOGPUMetalDevice
@end
#endif

static uint64_t gRegistryID;
static id gAcceleratorService;
static __weak id gDeviceWrapper;
static Class gDeviceClass;

static void note(const char *what, SEL sel, void *caller)
{
    // Never destroyed: WindowServer's cursor thread still asks the device while exit() runs the static destructors, and a
    // destroyed std::mutex throws ("mutex lock failed: Invalid argument", an abort at each shutdown).
    static auto *lock = new std::mutex;
    static auto *seen = new std::set<std::string>;
    std::string key = std::string(what) + sel_getName(sel);
    {
        std::lock_guard<std::mutex> guard(*lock);
        if (!seen->insert(key).second || seen->size() > 400)
            return;
    }
    Dl_info info = {};
    dladdr(caller, &info);
    const char *image = info.dli_fname ? strrchr(info.dli_fname, '/') : nullptr;
    fprintf(stderr, "AVFSoftMetal: %s: %s -%s from %s %s\n", getprogname(), what, sel_getName(sel), image ? image + 1 : "?",
            info.dli_sname ? info.dli_sname : "?");
}

// The answers.
static NSString *deviceName(id, SEL) { return @"AVF Software Renderer"; }
static uint64_t registryID(id, SEL) { return gRegistryID; }
static uint32_t acceleratorPort(id, SEL sel) { note("asked", sel, __builtin_return_address(0)); return 0; }
static void setAcceleratorService(id, SEL, id service) { gAcceleratorService = service; }
static id acceleratorService(id, SEL) { return gAcceleratorService; }
static void setDeviceWrapper(id, SEL, id wrapper) { gDeviceWrapper = wrapper; }
static id deviceWrapper(id self, SEL) { id wrapper = gDeviceWrapper; return wrapper ? wrapper : self; }
static BOOL no(id, SEL sel) { note("asked", sel, __builtin_return_address(0)); return NO; }
static BOOL yes(id, SEL sel) { note("asked", sel, __builtin_return_address(0)); return YES; }
static uint64_t workingSet(id, SEL) { return 1ULL << 30; }

// The rest of the protocol.
static uintptr_t stubWord(id, SEL sel) { note("stubbed", sel, __builtin_return_address(0)); return 0; }
static double stubDouble(id, SEL sel) { note("stubbed", sel, __builtin_return_address(0)); return 0; }

// cls is the new class with only our own answers added: class_addMethod does nothing for a selector it has already. A method
// _MTLDevice implements keeps that implementation (the base class's generic answer, e.g. -initLimits, which MTLAddDevice calls).
static void addProtocolStubs(Class cls, Protocol *protocol)
{
    Class base = class_getSuperclass(cls);
    for (BOOL required : {YES, NO}) {
        unsigned count = 0;
        objc_method_description *methods = protocol_copyMethodDescriptionList(protocol, required, YES, &count);
        for (unsigned i = 0; i < count; i++) {
            const char *types = methods[i].types;
            if (!types || class_getInstanceMethod(base, methods[i].name))
                continue;
            const char *ret = types;
            while (*ret && strchr("rnNoORVA", *ret))   // type qualifiers (const, oneway, in/out, atomic)
                ret++;
            switch (*ret) {
            case '{': case '(':
                continue;   // a structure: _MTLDevice's answer stays (a word stub would leave the caller's memory unset)
            case 'f': case 'd':
                class_addMethod(cls, methods[i].name, (IMP)stubDouble, types);
                break;
            default:
                class_addMethod(cls, methods[i].name, (IMP)stubWord, types);
            }
        }
        free(methods);
    }
}

// A selector no class in the chain has (not even the protocol): logged, then answered as a word stub ("@@:" is only a label; the
// stub ignores its arguments and returns 0 in x0).
static BOOL resolveInstanceMethod(id cls, SEL, SEL sel)
{
    note("missing", sel, __builtin_return_address(0));
    return class_addMethod((Class)cls, sel, (IMP)stubWord, "@@:");
}

// Crash diagnostics for WindowServer. Its crash reports do not get written here (AMFI denies the core dump and the kernel stops
// making corpses after a few), so a fatal signal or an uncaught exception prints the backtrace, as image+offset and the nearest
// exported symbol, and every loaded image's crash annotation (__crash_info: the "Application Specific Information" of a report,
// where SkyLight and friends put their abort reasons), all on stderr, which stderr-log=1 sends to the kernel's log.
struct CrashInfo { uint64_t version, message, signature, backtrace, message2, thread, dialog, abort; };

// The shared cache (avf/docs/reports/glass-parity-summary.md): its start, and its slide from the unslid base kCacheBase; a frame
// dladdr places in no image (gp15c: two) then gives its unslid address.
static uintptr_t gCacheStart;
static size_t gCacheLength;
static constexpr uintptr_t kCacheBase = 0x180000000;

static void findSharedCache()
{
    using CacheRange = const void *(*)(size_t *);
    if (auto range = reinterpret_cast<CacheRange>(dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_range")))
        gCacheStart = reinterpret_cast<uintptr_t>(range(&gCacheLength));
}

static void printFrame(int index, void *address)
{
    Dl_info info = {};
    auto at = reinterpret_cast<uintptr_t>(address);
    if (gCacheStart && at >= gCacheStart && at - gCacheStart < gCacheLength && !(dladdr(address, &info) && info.dli_fname)) {
        fprintf(stderr, "AVFSoftMetal:   %2d %p (shared cache, no image: unslid %#lx)\n", index, address,
                (unsigned long)(at - gCacheStart + kCacheBase));
        return;
    }
    if (dladdr(address, &info) && info.dli_fname) {
        const char *image = strrchr(info.dli_fname, '/');
        fprintf(stderr, "AVFSoftMetal:   %2d %s+%#lx %s+%#lx\n", index, image ? image + 1 : info.dli_fname,
                (unsigned long)((char *)address - (char *)info.dli_fbase), info.dli_sname ? info.dli_sname : "?",
                (unsigned long)(info.dli_saddr ? (char *)address - (char *)info.dli_saddr : 0));
    } else
        fprintf(stderr, "AVFSoftMetal:   %2d %p\n", index, address);
}

static void printAnnotations()
{
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const auto *header = reinterpret_cast<const struct mach_header_64 *>(_dyld_get_image_header(i));
        for (const char *segment : {"__DATA", "__DATA_DIRTY", "__AUTH"}) {
            unsigned long size = 0;
            auto *info = reinterpret_cast<CrashInfo *>(getsectiondata(header, segment, "__crash_info", &size));
            if (!info || size < sizeof(CrashInfo))
                continue;
            const char *image = strrchr(_dyld_get_image_name(i), '/');
            if (info->message)
                fprintf(stderr, "AVFSoftMetal: %s says: %.900s\n", image ? image + 1 : "?", (const char *)info->message);
            if (info->message2)
                fprintf(stderr, "AVFSoftMetal: %s says: %.900s\n", image ? image + 1 : "?", (const char *)info->message2);
            if (info->signature)
                fprintf(stderr, "AVFSoftMetal: %s signature: %.400s\n", image ? image + 1 : "?", (const char *)info->signature);
        }
    }
}

static void fatalSignal(int signal, siginfo_t *info, void *context)
{
    static std::atomic<int> once{0};
    if (once.fetch_add(1) == 0) {
        auto *uc = static_cast<ucontext_t *>(context);
        void *pc = uc ? (void *)arm_thread_state64_get_pc(uc->uc_mcontext->__ss) : nullptr;
        void *lr = uc ? (void *)arm_thread_state64_get_lr(uc->uc_mcontext->__ss) : nullptr;
        fprintf(stderr, "AVFSoftMetal: %s: signal %d (%s) at %p, code %d, thread %p\n", getprogname(), signal, strsignal(signal),
                info ? info->si_addr : nullptr, info ? info->si_code : 0, (void *)pthread_self());
        if (gCacheStart)
            fprintf(stderr, "AVFSoftMetal: %s: shared cache at %#lx, %#lx bytes: slide %#lx (unslid base %#lx)\n", getprogname(),
                    (unsigned long)gCacheStart, (unsigned long)gCacheLength, (unsigned long)(gCacheStart - kCacheBase),
                    (unsigned long)kCacheBase);
        printFrame(-2, pc);
        printFrame(-1, lr);
        void *frames[48];
        int count = backtrace(frames, 48);
        for (int i = 0; i < count; i++)
            printFrame(i, frames[i]);
        printAnnotations();
        fflush(stderr);
    }
    ::signal(signal, SIG_DFL);
    raise(signal);
}

static void uncaughtException(NSException *exception)
{
    fprintf(stderr, "AVFSoftMetal: %s: uncaught %s: %.900s\n", getprogname(), exception.name.UTF8String, exception.reason.UTF8String);
    int index = 0;
    for (NSNumber *address in exception.callStackReturnAddresses)
        printFrame(index++, (void *)address.unsignedLongValue);
    fflush(stderr);
}

__attribute__((constructor)) static void installCrashDiagnostics()
{
    if (strcmp(getprogname(), "WindowServer"))
        return;
    struct sigaction action = {};
    action.sa_sigaction = fatalSignal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    for (int signal : {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGTRAP, SIGFPE, SIGSYS})
        sigaction(signal, &action, nullptr);
    NSSetUncaughtExceptionHandler(uncaughtException);
    findSharedCache();
    fprintf(stderr, "AVFSoftMetal: %s: crash diagnostics on (shared cache slide %#lx)\n", getprogname(),
            gCacheStart ? (unsigned long)(gCacheStart - kCacheBase) : 0ul);
}

// QuartzCore's CPU renderer (CA::OGL, what SkyLight's CompositorSW draws windows with) asserts on a backdrop (blur) layer:
// prepare_layers_roi wants the update's backdrop invalidations finalized ("r.update ()->_backdrop_invalidations_finalized",
// ogl-layer.cpp), so the login window (UserSelector) brought WindowServer down at each start. Finalizing is left to
// CARenderUpdateClipBackdropInvalidations when the update "will clip backdrops" (CARenderUpdateSetWillClipBackdrops), and SkyLight
// calls that only on its Metal path (___MetalCompositeLayer_block_invoke); the CPU path (_CGLayerKitFetch) goes straight to
// CARenderOGLRender.
//
// The fix: CoreAnimation debug option 11, which skips the check (and the region of interest, ROI, in prepare_layers_roi).
// Option 11 is CA_DISABLE_OCCLUSION_CULLING (CAGetDebugOptionEnvVariableName(11)). macOS 27.2's QuartzCore reads it in two
// places, and in both it turns occlusion work off: prepare_layers_roi does not grow the region by the update's backdrop shapes
// (the assert sits on that path), and render_contents_background does not subtract the region covered from above from a layer's
// clip. With it on, CA draws more, not less: it does not hide layers.
//
// Tried first and kept behind /var/db/AVFSoftMetal.roi (any content): SkyLight calls CARenderOGLRender through the shared cache's
// GOT, so WindowServer's copy of that slot is pointed at a wrapper that finalizes an update that is not finalized yet (with
// will-clip set, CARenderUpdateClipBackdropInvalidations(update, NULL): nothing clipped away) and then renders. It keeps the ROI
// but loses what is drawn over a backdrop: the Dock's icons and Calculator's buttons (glass) were not drawn, and a PAC crash
// was on this path. With the WindowServer fixes below (carry, no shadows), option 11 drew them all at the same speed: 74 against
// 75 swaps in 20 s of a ticking clock (2026-12-06).
static constexpr uint32_t kCADebugNoOcclusionCulling = 1u << 11;   // CASetDebugFlags(mask, values): ca_debug_options[11] at bit 11

// CA::Render::Update (QuartzCore of macOS 27.2): the byte of its flags that holds the two backdrop bits.
static constexpr size_t kUpdateFlagsByte = 0x593;
static constexpr uint8_t kWillClipBackdrops = 1 << 2;          // set by CARenderUpdateSetWillClipBackdrops
static constexpr uint8_t kBackdropsFinalized = 1 << 4;         // set once the backdrop invalidations are finalized

using RenderFn = void (*)(void *renderer, void *update);
static RenderFn gRender;
// WindowServer milestone 1, step 2 (avf/docs/reports/gpu-app-renderer.md): AVFRemoteMetalWindowServer gave Metal the remote
// device, so SkyLight composites with Metal (CompositorMetal). The hooks stay installed (without the app this device is the
// fallback and needs them); CompositorSW's are not reached, and the wrappers on SkyLight's calls of CARenderOGLRender and
// CARenderOGLSetUpdateRect, which the Metal path makes too, pass every call straight on.
static std::atomic<bool> gRemoteCompositing{false};
static void (*gClipBackdrops)(void *update, void *region);
static void (*gSetWillClipBackdrops)(void *update, bool);
static std::atomic<unsigned> gFinalized{0};

static void renderFinalized(void *renderer, void *update)
{
    if (update && !gRemoteCompositing.load(std::memory_order_relaxed)) {
        uint8_t flags = static_cast<volatile uint8_t *>(update)[kUpdateFlagsByte];
        if (!(flags & kBackdropsFinalized)) {
            if (!(flags & kWillClipBackdrops))
                gSetWillClipBackdrops(update, true);
            gClipBackdrops(update, nullptr);
            if (!(flags & kWillClipBackdrops))
                gSetWillClipBackdrops(update, false);
            if (gFinalized.fetch_add(1) == 0)
                fprintf(stderr, "AVFSoftMetal: %s: finalized an update's backdrops before CARenderOGLRender\n", getprogname());
        }
    }
    gRender(renderer, update);
}

static bool codeIs(void *function, size_t offset, std::initializer_list<uint32_t> words)
{
    auto *code = reinterpret_cast<const uint32_t *>(static_cast<char *>(ptrauth_strip(function, ptrauth_key_asia)) + offset);
    for (uint32_t word : words)
        if (*code++ != word)
            return false;
    return true;
}

// Whether [address, address + size) is mapped readable, looking into submaps (the shared cache is one). The last region found is
// kept: the branch targets come in runs.
static bool readable(uintptr_t address, size_t size)
{
    static mach_vm_address_t start, end;
    if (address >= start && address + size <= end)
        return true;
    for (natural_t depth = 0;; depth++) {
        mach_vm_address_t region = address;
        mach_vm_size_t length = 0;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        natural_t reached = depth;
        if (mach_vm_region_recurse(mach_task_self(), &region, &length, &reached, (vm_region_recurse_info_t)&info, &count) ||
            region > address)
            return false;
        if (info.is_submap && depth < 4)
            continue;
        if (info.is_submap || !(info.protection & VM_PROT_READ))
            return false;
        start = region, end = region + length;
        return address + size <= end;
    }
}

// The GOT slot of an arm64e stub through an authenticated pointer, or null: the linker's four-instruction stub that forms the
// slot's address, loads it and branches through it, authenticated with that address.
static void **stubSlot(const uint32_t *stub)
{
    if (!readable(reinterpret_cast<uintptr_t>(stub), 16) || (stub[0] & 0x9f00001f) != 0x90000011 ||
        (stub[1] & 0xffc003ff) != 0x91000231 || stub[2] != 0xf9400230 || stub[3] != 0xd71f0a11)
        return nullptr;
    int64_t pages = ((int64_t)((stub[0] >> 5) & 0x7ffff) << 2) | ((stub[0] >> 29) & 3);
    pages = (pages << 43) >> 43;   // 21 bits, signed
    return reinterpret_cast<void **>(((uintptr_t)stub & ~(uintptr_t)0xfff) + (pages << 12) + ((stub[1] >> 10) & 0xfff));
}

// The GOT slots SkyLight reaches function through: the stubs its B and BL instructions go to, outside its own code.
static std::set<void **> slotsOf(const char *imageSuffix, void *function)
{
    std::set<void **> slots;
    void *target = ptrauth_strip(function, ptrauth_key_asia);
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const char *name = _dyld_get_image_name(i);
        size_t length = strlen(name), suffix = strlen(imageSuffix);
        if (length < suffix || strcmp(name + length - suffix, imageSuffix))
            continue;
        unsigned long size = 0;
        auto *text = reinterpret_cast<const uint32_t *>(
            getsectiondata(reinterpret_cast<const struct mach_header_64 *>(_dyld_get_image_header(i)), "__TEXT", "__text", &size));
        const uint32_t *textEnd = text + size / 4;
        std::set<const uint32_t *> seen;
        for (const uint32_t *pc = text; pc < textEnd; pc++) {
            if ((*pc & 0x7c000000) != 0x14000000)   // B, BL
                continue;
            const uint32_t *stub = pc + (((int64_t)(*pc & 0x3ffffff) << 38) >> 38);
            if ((stub >= text && stub < textEnd) || !seen.insert(stub).second)
                continue;
            void **slot = stubSlot(stub);
            if (slot && readable(reinterpret_cast<uintptr_t>(slot), 8) && ptrauth_strip(*slot, ptrauth_key_asia) == target)
                slots.insert(slot);
        }
    }
    return slots;
}

static bool hookRender()
{
    gRender = reinterpret_cast<RenderFn>(dlsym(RTLD_DEFAULT, "CARenderOGLRender"));
    gClipBackdrops = reinterpret_cast<void (*)(void *, void *)>(dlsym(RTLD_DEFAULT, "CARenderUpdateClipBackdropInvalidations"));
    gSetWillClipBackdrops = reinterpret_cast<void (*)(void *, bool)>(dlsym(RTLD_DEFAULT, "CARenderUpdateSetWillClipBackdrops"));
    if (!gRender || !gClipBackdrops || !gSetWillClipBackdrops) {
        fprintf(stderr, "AVFSoftMetal: %s: CARenderOGLRender hook: QuartzCore functions not found\n", getprogname());
        return false;
    }
    // Only the QuartzCore whose code matches the flag layout above: SetWillClipBackdrops starts as expected, and
    // ClipBackdropInvalidations is a tail call to ClipBackdropInvalidations2, which finalizes only with the will-clip bit set.
    auto *clip = static_cast<const uint32_t *>(ptrauth_strip((void *)gClipBackdrops, ptrauth_key_asia));
    void *clip2 = clip[0] == 0x52800002 && (clip[1] & 0xfc000000) == 0x14000000
                      ? (void *)(clip + 1 + (((int64_t)(clip[1] & 0x3ffffff) << 38) >> 38)) : nullptr;
    if (!clip2 || !codeIs((void *)gSetWillClipBackdrops, 0, {0x7100003f, 0xf942c808, 0x52a08009}) ||
        !codeIs(clip2, 0x1cc, {0x39564e88, 0x36100088})) {
        fprintf(stderr, "AVFSoftMetal: %s: CARenderOGLRender hook: not the QuartzCore of macOS 27.2\n", getprogname());
        return false;
    }
    std::set<void **> slots = slotsOf("/SkyLight", (void *)gRender);
    if (slots.empty()) {
        fprintf(stderr, "AVFSoftMetal: %s: CARenderOGLRender hook: no GOT slot found\n", getprogname());
        return false;
    }
    for (void **slot : slots) {
        vm_address_t page = reinterpret_cast<uintptr_t>(slot) & ~(uintptr_t)(vm_page_size - 1);
        kern_return_t error = vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
        if (error) {
            fprintf(stderr, "AVFSoftMetal: %s: CARenderOGLRender hook: vm_protect %p: %s\n", getprogname(), slot,
                    mach_error_string(error));
            return false;   // a slot already written stays written: the wrapper works with the option too
        }
        *slot = ptrauth_sign_unauthenticated(ptrauth_strip((void *)renderFinalized, ptrauth_key_asia), ptrauth_key_asia, slot);
        vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
        fprintf(stderr, "AVFSoftMetal: %s: CARenderOGLRender hook in GOT slot %p\n", getprogname(), slot);
    }
    return true;
}

// CoreAnimation's own options, by name, for finding out what the CPU renderer does with glass (b49: Finder's sidebar items and
// toolbar buttons went when its update's backdrop layers went from 3 to 11). QuartzCore exports CAGetDebugOptionEnvVariableName
// (index -> "CA_..." name, null past the last, 0x129 in macOS 27.2), CAGetDebugOption and CASetDebugOption (index, on: the byte,
// then kCADebugOptionsDidChange on the local center, as CASetDebugFlags posts too). The indices move between releases (27.2 has
// 0x12a options, 26.3 has 0x102), so they are looked up by name.
//   /var/db/AVFSoftMetal.caopts: option names, separated by blanks or lines; a name with a leading - is turned off. Each is logged
//     with its index and state, and so is the list of this QuartzCore's options for backdrops, glass, SDF shapes, flattening,
//     caches, offscreen passes, detaching and occlusion (an empty file logs just the list). Turning off
//     CA_DISABLE_OCCLUSION_CULLING without the ROI hook brings back the assert above.
static const char *(*gCAOptionName)(unsigned);
static bool (*gCAGetOption)(unsigned);
static void (*gCASetOption)(unsigned, bool);

static const char *caOptionName(unsigned index)
{
    const char *name = gCAOptionName ? gCAOptionName(index) : nullptr;
    return name ? name : "?";
}

static void caOptions()
{
    FILE *file = fopen("/var/db/AVFSoftMetal.caopts", "r");
    if (!file)
        return;
    if (!gCAOptionName || !gCAGetOption || !gCASetOption) {
        fprintf(stderr, "AVFSoftMetal: %s: caopts: CoreAnimation's option functions not found\n", getprogname());
        fclose(file);
        return;
    }
    unsigned count = 0;
    while (count < 1024 && gCAOptionName(count))
        count++;
    static const char *const kTopics[] = {"BACKDROP", "GLASS", "SDF", "FLATTEN", "CACHE", "OFFSCREEN", "DETACH", "OCCLUSION", "VIBRAN"};
    char line[200];
    size_t used = 0;
    for (unsigned i = 0; i <= count; i++) {
        const char *name = i < count ? gCAOptionName(i) : nullptr;
        bool topic = false;
        for (const char *word : kTopics)
            topic |= name && strstr(name, word);
        if (name && !topic)
            continue;
        int length = name ? snprintf(nullptr, 0, " %u %s", i, name + 3) : 0;   // without "CA_"
        if (used && (!name || used + length > 150)) {   // console lines are cut at about 250 characters
            fprintf(stderr, "AVFSoftMetal: %s: CoreAnimation options (of %u):%s\n", getprogname(), count, line);
            used = 0;
        }
        if (name)
            used += snprintf(line + used, sizeof line - used, " %u %s", i, name + 3);
    }
    char word[96];
    while (fscanf(file, "%95s", word) == 1) {
        bool on = word[0] != '-';
        const char *wanted = on ? word : word + 1;
        unsigned i = 0;
        while (i < count && strcmp(gCAOptionName(i), wanted))
            i++;
        if (i == count) {
            fprintf(stderr, "AVFSoftMetal: %s: CoreAnimation option %s: not in this QuartzCore\n", getprogname(), wanted);
            continue;
        }
        gCASetOption(i, on);
        fprintf(stderr, "AVFSoftMetal: %s: CoreAnimation option %u %s %s (caopts)\n", getprogname(), i, wanted,
                gCAGetOption(i) ? "on" : "off");
    }
    fclose(file);
}

__attribute__((constructor)) static void avoidBackdropAssert()
{
    if (strcmp(getprogname(), "WindowServer"))
        return;
    gCAOptionName = reinterpret_cast<const char *(*)(unsigned)>(dlsym(RTLD_DEFAULT, "CAGetDebugOptionEnvVariableName"));
    gCAGetOption = reinterpret_cast<bool (*)(unsigned)>(dlsym(RTLD_DEFAULT, "CAGetDebugOption"));
    gCASetOption = reinterpret_cast<void (*)(unsigned, bool)>(dlsym(RTLD_DEFAULT, "CASetDebugOption"));
    if (getenv("AVF_SOFT_METAL_BACKDROPS") || (!access("/var/db/AVFSoftMetal.roi", F_OK) && hookRender())) {
        caOptions();
        return;
    }
    auto setFlags = reinterpret_cast<void (*)(uint32_t, uint32_t)>(dlsym(RTLD_DEFAULT, "CASetDebugFlags"));
    if (setFlags)
        setFlags(kCADebugNoOcclusionCulling, kCADebugNoOcclusionCulling);
    fprintf(stderr, "AVFSoftMetal: %s: CoreAnimation debug option 11 (%s) %s\n", getprogname(), caOptionName(11),
            setFlags ? "on" : "not found");
    caOptions();
}

// Fixes to SkyLight's CPU compositing. CompositorSW's methods are called virtually, through authenticated vtable pointers, so a
// slot of CompositorSW's vtable (__ZTV12CompositorSW in SkyLight's __AUTH_CONST) gets a wrapper, signed for that slot (address
// and discriminator), through a private copy of its page as for the GOT above. Where the vtable is comes from macOS 27.2's shared
// cache (its address plus the cache's slide), checked: the slot must point at the method, and the method's code must read its
// arguments as the wrapper expects.
static constexpr uintptr_t kCompositorSWVtable = 0x1e2240420;   // __ZTV12CompositorSW + 0x10, the address point

static intptr_t skyLightSlide(bool *found)
{
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const char *name = _dyld_get_image_name(i);
        size_t length = strlen(name);
        if (length >= 9 && !strcmp(name + length - 9, "/SkyLight"))
            return *found = true, _dyld_get_image_vmaddr_slide(i);
    }
    return *found = false, 0;
}

struct CodeCheck {
    size_t offset;
    std::initializer_list<uint32_t> words;
};

// Points CompositorSW's vtable slot at offset (from the address point) at replacement, and returns the method it pointed at, signed
// as a plain function pointer; null if the slot or the method's code is not the one expected.
static void *hookCompositorSW(const char *method, size_t offset, uint16_t discriminator, uintptr_t function,
                              std::initializer_list<CodeCheck> checks, void *replacement)
{
    bool found;
    intptr_t slide = skyLightSlide(&found);
    auto **slot = reinterpret_cast<void **>(kCompositorSWVtable + offset + slide);
    void *code = reinterpret_cast<void *>(function + slide);
    bool matches = found && readable(reinterpret_cast<uintptr_t>(slot), 8) && readable(function + slide, 0x100) &&
                   ptrauth_strip(*slot, ptrauth_key_asia) == code;
    for (const CodeCheck &check : checks)
        matches = matches && codeIs(code, check.offset, check.words);
    if (!matches) {
        fprintf(stderr, "AVFSoftMetal: %s: CompositorSW::%s hook: not the SkyLight of macOS 27.2\n", getprogname(), method);
        return nullptr;
    }
    vm_address_t page = reinterpret_cast<uintptr_t>(slot) & ~(uintptr_t)(vm_page_size - 1);
    kern_return_t error = vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (error) {
        fprintf(stderr, "AVFSoftMetal: %s: CompositorSW::%s hook: vm_protect %p: %s\n", getprogname(), method, slot,
                mach_error_string(error));
        return nullptr;
    }
    *slot = ptrauth_sign_unauthenticated(ptrauth_strip(replacement, ptrauth_key_asia), ptrauth_key_asia,
                                         ptrauth_blend_discriminator(slot, discriminator));
    vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
    fprintf(stderr, "AVFSoftMetal: %s: CompositorSW::%s hook in vtable slot %p\n", getprogname(), method, slot);
    return ptrauth_sign_unauthenticated(code, ptrauth_key_function_pointer, 0);
}

// 1. CompositeLayersToDestination(WSCompositeSourceLayer *, WSCompositeDestination *, unsigned long long) draws only what changed
// into the framebuffer it is handed (a WSCompositeDestination of an IOSurface), as if that framebuffer still held the frame before.
// QuartzCore's display (IOMobileFramebuffer, DroidVMDisplay) rotates two or three framebuffers, so each held a different past frame
// and the screen flipped between them: windows and widgets that came and went, a screen that seemed to redraw from scratch at
// every change. The kernel copying each frame it shows into the framebuffer shown before (avf/patches/macos-droidvm 0004) guesses
// which one comes next, and guessed wrong once QuartzCore used three. Here the destination is known: before CompositorSW draws into
// a framebuffer other than the one it drew into last (same size, row length and pixel format), the last one's pixels are copied in,
// so every frame starts from the frame before, on WindowServer's own thread, with no race against the display. 1280x800: about
// 4 ms a frame. /var/db/AVFSoftMetal.nocarry (any content) leaves this method alone.
static constexpr size_t kDestinationType = 0x10, kDestinationSurface = 0x98;   // type 2: an IOSurface

using CompositeFn = uint64_t (*)(void *compositor, void *layers, void *destination, uint64_t options);
static CompositeFn gComposite;

// The framebuffer drawn into last, for each size and format seen (a display and anything else CompositorSW draws into).
struct LastFrame {
    IOSurfaceRef surface;
    size_t width, height, rowBytes;
    OSType format;
};
static LastFrame gLastFrames[4];
static unsigned gLastFrameNext;
static std::mutex gLastFramesLock;
static uint64_t gCarried, gCarryNs;

static uint32_t carryLastFrame(IOSurfaceRef surface)   // the ID of the surface carried from, 0 if none
{
    uint32_t from = 0;
    size_t width = IOSurfaceGetWidth(surface), height = IOSurfaceGetHeight(surface), rowBytes = IOSurfaceGetBytesPerRow(surface);
    OSType format = IOSurfaceGetPixelFormat(surface);
    if (IOSurfaceGetPlaneCount(surface) || !rowBytes || !height || IOSurfaceGetAllocSize(surface) < rowBytes * height)
        return 0;
    std::lock_guard<std::mutex> hold(gLastFramesLock);
    LastFrame *last = nullptr;
    for (LastFrame &frame : gLastFrames)
        if (frame.surface && frame.width == width && frame.height == height && frame.rowBytes == rowBytes && frame.format == format)
            last = &frame;
    if (!last) {
        last = &gLastFrames[gLastFrameNext++ % 4];
        if (last->surface)
            CFRelease(last->surface);
        *last = {nullptr, width, height, rowBytes, format};
    }
    if (last->surface == surface)
        return 0;
    if (last->surface) {
        from = IOSurfaceGetID(last->surface);
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (IOSurfaceLock(last->surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
            if (IOSurfaceLock(surface, 0, nullptr) == kIOReturnSuccess) {
                memcpy(IOSurfaceGetBaseAddress(surface), IOSurfaceGetBaseAddress(last->surface), rowBytes * height);
                IOSurfaceUnlock(surface, 0, nullptr);
            }
            IOSurfaceUnlock(last->surface, kIOSurfaceLockReadOnly, nullptr);
        }
        gCarryNs += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        if (++gCarried == 1 || gCarried % 1000 == 0)
            fprintf(stderr, "AVFSoftMetal: %s: %llu frames carried into the next %zux%zu framebuffer, mean %llu us\n", getprogname(),
                    gCarried, width, height, gCarryNs / gCarried / 1000);
        CFRelease(last->surface);
    }
    CFRetain(surface);
    last->surface = surface;
    return from;
}

static void noShadows();   // 2. below
static void memoBegin();   // 4. below
static void memoEnd();
static void dragCompositeEnd(uint64_t serial, uint64_t startNs);   // 3. below
static unsigned glassBegin(void *compositor, void *layers, void *destination, IOSurfaceRef frame, uint64_t options, uint64_t serial);   // 6.
static void glassEnd(uint64_t serial);
// speedlog (avf/docs/reports/cpu-speed.md, speedEnd after 6.): where the fetches went, counted always (fetchRender,
// memoRenderTiles, glassServe).
static std::atomic<unsigned> gSpeedCA{0}, gSpeedMemoServed{0}, gSpeedMemoRenders{0}, gSpeedGlassServed{0}, gSpeedGlassRenders{0};
// With speedlog (gp28 A/B, speedEnd): the time of those renders, summed over the blit threads (several render at once), and the
// memo's pixels, those its tiles rendered and those it served.
static bool gSpeedLog;
static std::atomic<uint64_t> gSpeedCANs{0}, gSpeedMemoNs{0}, gSpeedGlassNs{0}, gSpeedMemoPx{0}, gSpeedServedPx{0};
// capool (header of 6.; avf/docs/reports/gp32-faults.md), counted always: CA's buffers given out again from the pool, mapped new
// for it, passed on to mmap (larger than its largest block, or a map that failed), and the bytes of idle blocks unmapped (unused
// 5 s, or over the cap).
static std::atomic<uint64_t> gPoolReused{0}, gPoolNew{0}, gPoolPassed{0}, gPoolTrimmed{0};
struct SpeedFetches {
    unsigned ca, memo, memoRenders, glass, glassRenders;
    uint64_t caNs, memoNs, glassNs, memoPx, servedPx;
    uint64_t poolReused, poolNew, poolPassed, poolTrimmed;
};
static SpeedFetches speedFetches()
{
    auto get = [](const std::atomic<unsigned> &n) { return n.load(std::memory_order_relaxed); };
    auto get64 = [](const std::atomic<uint64_t> &n) { return n.load(std::memory_order_relaxed); };
    return {get(gSpeedCA), get(gSpeedMemoServed), get(gSpeedMemoRenders), get(gSpeedGlassServed), get(gSpeedGlassRenders),
            get64(gSpeedCANs), get64(gSpeedMemoNs), get64(gSpeedGlassNs), get64(gSpeedMemoPx), get64(gSpeedServedPx),
            get64(gPoolReused), get64(gPoolNew), get64(gPoolPassed), get64(gPoolTrimmed)};
}
static void speedMark();   // speedlog: the system's counters at a display composite's start (after 6.)
static void speedEnd(uint64_t serial, uint64_t startNs, uint64_t mainNs, uint64_t endNs, unsigned passes, const SpeedFetches &before);
static void animEnd(uint64_t serial);   // the animation watch (header of 6.; avf/docs/reports/glass-parity-summary.md)
static double animAhead(const void *update);

// The surfaces CompositeLayersToDestination drew into: the display's framebuffers (by IOSurface ID, so nothing is kept alive).
static uint32_t gFrameSurfaces[8];
static unsigned gFrameSurfaceNext;

static bool isFrameSurface(IOSurfaceRef surface)
{
    uint32_t id = IOSurfaceGetID(surface);
    for (uint32_t known : gFrameSurfaces)
        if (known == id)
            return true;
    return false;
}

// Which composites draw a display's framebuffer: SkyLight's virtual calls of CompositeLayersToDestination are
// WS::Displays::SLCADisplay::render_update (options 2) and CaptureSurfaceSW::Populate (options 0: a screen capture into a
// "CaptureSurface (sw)", which may be 1280x800 BGRA as well); they are told apart by return address. Only the first is a
// framebuffer: a capture must neither become the last frame nor be carried into. A display composite with no layers draws nothing
// (CompositorSW returns at once); if its framebuffer is swapped anyway (not read in the code) it would show the frame before last,
// so it is carried too. Unknown SkyLight (returns 0): as before, every IOSurface destination with layers.
static uintptr_t gDisplayComposite, gCaptureComposite;   // return addresses, with the slide
static bool gCarryLog;                                   // /var/db/AVFSoftMetal.carrylog
static std::atomic<uint64_t> gComposites{0};
static std::atomic<uint64_t> gCompositeSerial{0};   // the composite running (the last begun), for 3. and the logs; 0: not hooked

// DroidVMDisplay's "DVT copy ... hash" (sysctl debug.droidvm_display_trace=1, BGRA): rows 0, 8, 16..., pixels 0, 8, 16...
static uint32_t traceHash(IOSurfaceRef surface)
{
    if (IOSurfaceGetPixelFormat(surface) != 'BGRA' || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess)
        return 0;
    auto *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surface));
    size_t width = IOSurfaceGetWidth(surface), height = IOSurfaceGetHeight(surface), rowBytes = IOSurfaceGetBytesPerRow(surface);
    uint32_t digest = 0;
    for (size_t y = 0; y < height; y += 8) {
        auto *row = reinterpret_cast<const uint32_t *>(base + y * rowBytes);
        for (size_t x = 0; x < width; x += 8)
            digest = digest * 31 + row[x];
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    return digest;
}

static uint64_t compositeOntoLastFrame(void *compositor, void *layers, void *destination, uint64_t options)
{
    auto from = reinterpret_cast<uintptr_t>(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address));
    bool display = gDisplayComposite ? from == gDisplayComposite : layers != nullptr;
    auto *bytes = static_cast<char *>(destination);
    IOSurfaceRef surface = nullptr;
    uint32_t carried = 0;
    if (bytes && *reinterpret_cast<int32_t *>(bytes + kDestinationType) == 2)
        surface = *reinterpret_cast<IOSurfaceRef *>(bytes + kDestinationSurface);
    if (surface && display) {
        if (!isFrameSurface(surface))
            gFrameSurfaces[gFrameSurfaceNext++ % 8] = IOSurfaceGetID(surface);
        carried = carryLastFrame(surface);
    }
    noShadows();
    uint64_t serial = ++gComposites;
    gCompositeSerial.store(serial, std::memory_order_relaxed);
    memoBegin();
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    SpeedFetches fetches = speedFetches();
    if (gSpeedLog && surface && display && layers)
        speedMark();
    unsigned passes = 0;
    if (surface && display && layers)
        passes = glassBegin(compositor, layers, destination, surface, options, serial);   // backdropfill: what lies below each glass window
    uint64_t mainStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t result = gComposite(compositor, layers, destination, options);
    uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    glassEnd(serial);
    animEnd(serial);
    memoEnd();
    dragCompositeEnd(serial, start);
    if (surface && display && layers)
        speedEnd(serial, start, mainStart, end, passes, fetches);
    if (gCarryLog && surface)
        fprintf(stderr, "AVFSoftMetal: %s: composite #%llu %s into surface %u %zux%zu layers %s options %llu carried from %u hash %08x\n",
                getprogname(), (unsigned long long)serial,
                from == gDisplayComposite ? "display" : from == gCaptureComposite ? "capture" : "other", IOSurfaceGetID(surface),
                IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), layers ? "yes" : "none", (unsigned long long)options, carried,
                traceHash(surface));
    return result;
}

// FillSurface and CopySurface write into a surface too, and WindowServer uses them on the framebuffers (a window being dragged):
// a frame made by one of them must be carried into the next framebuffer like a composited one, or what it drew went back to the
// older picture in the frame after, which left a dark band behind the window while it moved. Only the framebuffers of 1 are
// carried; other surfaces (shadows, captures) are left alone. The first calls are logged, then a count.
using float4 = float __attribute__((ext_vector_type(4)));
using FillFn = uint64_t (*)(void *compositor, IOSurfaceRef surface, CGRect rect, uint32_t format, float4 color);
using CopyFn = uint64_t (*)(void *compositor, IOSurfaceRef source, void *sourceSpace, CGRect sourceRect, IOSurfaceRef destination,
                            void *destinationSpace, CGRect destinationRect, void *region, float4 color);
static FillFn gFill;
static CopyFn gCopy;
static std::atomic<unsigned> gFills{0}, gCopies{0};

static void noteWrite(const char *method, std::atomic<unsigned> &count, IOSurfaceRef surface, CGRect rect, bool frame)
{
    unsigned n = ++count;
    if (n <= 12 || n % 1000 == 0)
        fprintf(stderr, "AVFSoftMetal: %s: CompositorSW::%s #%u into %s %zux%zu, rect %.0f,%.0f %.0fx%.0f\n", getprogname(), method,
                n, frame ? "a framebuffer" : "a surface", IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), rect.origin.x,
                rect.origin.y, rect.size.width, rect.size.height);
}

static uint64_t fillOntoLastFrame(void *compositor, IOSurfaceRef surface, CGRect rect, uint32_t format, float4 color)
{
    if (surface) {
        bool frame = isFrameSurface(surface);
        noteWrite("FillSurface", gFills, surface, rect, frame);
        if (frame)
            carryLastFrame(surface);
    }
    return gFill(compositor, surface, rect, format, color);
}

static uint64_t copyOntoLastFrame(void *compositor, IOSurfaceRef source, void *sourceSpace, CGRect sourceRect,
                                  IOSurfaceRef destination, void *destinationSpace, CGRect destinationRect, void *region,
                                  float4 color)
{
    if (destination) {
        bool frame = isFrameSurface(destination);
        noteWrite("CopySurface", gCopies, destination, destinationRect, frame);
        if (frame)
            carryLastFrame(destination);
    }
    return gCopy(compositor, source, sourceSpace, sourceRect, destination, destinationSpace, destinationRect, region, color);
}

// The capture format (avf/docs/reports/ws-capture.md). A capture gets its surface from Compositor::CreateCaptureSurface (a
// virtual method) with a WSPixelFormat. WS::Capture::create_iosurface_for_window_list asks for 7 ('RGhA', half float) when the
// client wants dynamic range (as Digital Color Meter does), or for a stream in dynamic range mode 2 or 3 on a display with a
// float framebuffer; otherwise it asks for 4 ('BGRA'). CompositorSW makes a "CaptureSurface (sw)" IOSurface in that format (it is
// the only maker of CaptureSurfaceSW), and both CaptureSurfaceSW::Populate variants draw into it through
// WSCompositeDestinationCreateWithIOSurface. That function takes only 32ARGB, 'BGRA', 'RGBA', 'R10k', 'l10r', 'b64a' and 'RGfA',
// and aborts WindowServer on any other format ("Unimplemented pixel format of 1380411457", gp26). So a format the CPU destination
// cannot take becomes 4. BGRA, because the client's create_image_from_iosurface makes a CGImage only from 'BGRA' or 'RGhA' (any
// other format, 'RGfA' included, gives no image), and because the CPU path's framebuffers are 'BGRA', so nothing on screen is
// lost. The GPU path (CompositorMetal, CaptureSurfaceMetal) never calls this slot. /var/db/AVFSoftMetal.nocapturebgra leaves the
// slot alone.
// The first 8 surfaces and the first 8 remaps are logged, then every 1000th; WindowServer makes some of its own (the menu bar's
// per-connection images, transitions), so /var/db/AVFSoftMetal.capturelog logs every one.
using CreateCaptureFn = void *(*)(void *compositor, CGRect rect, uint32_t a, uint32_t b, uint32_t format, float scale, bool flag,
                                  void *space, uint32_t c, uint64_t d);
static CreateCaptureFn gCreateCapture;
static std::atomic<unsigned> gCaptureSurfaces{0}, gCaptureRemaps{0};
static bool gCaptureLog;   // /var/db/AVFSoftMetal.capturelog

static bool swDestinationTakes(uint32_t format)   // WSPixelFormat: 4 'BGRA', 5 'l10r', 8 'RGfA', 11 'b64a'
{
    return format == 4 || format == 5 || format == 8 || format == 11;
}

static const char *wsPixelFormatName(uint32_t format)   // WSPixelFormatFromIOSurfaceFormat, read backwards
{
    static const char *const names[] = {"?", "L008", "?", "2vuy", "BGRA", "l10r", "l64r", "RGhA", "RGfA", "w30r", "w40a", "b64a"};
    return format < sizeof names / sizeof *names ? names[format] : "?";
}

// The log names who asked for the surface (avf/docs/reports/ws-capture2.md): SkyLight calls the slot from 11 places, told apart
// by the return address (macOS 27.2's addresses; SkyLight's slide taken off). "flatten" is a window's flattened copy, which
// Mission Control's window clones (CAPluginLayer, "com.apple.WindowServer.CGSWindow") are drawn from on the CPU path; "window
// list" is a screenshot of windows. Any other caller is logged as its address.
static intptr_t gCaptureSlide;

static const char *captureCaller(uintptr_t from)
{
    static const struct {
        uintptr_t from;
        const char *name;
    } callers[] = {
        {0x18270b998, "flatten"},          // WSCALayerBacking::Flatten
        {0x1827bca4c, "tile snapshot"},    // pkg_tile_entry_replace_with_snapshot_for_connection
        {0x1828b4b6c, "transition"},       // Transition::PopulateCapture
        {0x1829386c4, "menu desktop"},     // WSCaptureMenuResolveDesktopChanges (block)
        {0x18298dbf0, "freeze"},           // WindowFreeze::Update
        {0x182991b3c, "device"},           // device_composite_windows
        {0x182997324, "menu bar image"},   // SolariumMenuBarContext::update_per_connection_image
        {0x182a25ecc, "pip zoom"},         // PipZoomState::CreateCaptureSurfaceOnWindow
        {0x182a365d8, "clone"},            // CreateCloneOfWindow (status bar items)
        {0x182a51d10, "window list"},      // WS::Capture::create_iosurface_for_window_list
        {0x182a53fdc, "capture list"},     // captureWindowList
    };
    for (const auto &caller : callers)
        if (from == caller.from)
            return caller.name;
    return nullptr;
}

static void *createCaptureSurfaceBGRA(void *compositor, CGRect rect, uint32_t a, uint32_t b, uint32_t format, float scale, bool flag,
                                      void *space, uint32_t c, uint64_t d)
{
    unsigned n = ++gCaptureSurfaces;
    bool remap = !swDestinationTakes(format);
    unsigned remaps = remap ? ++gCaptureRemaps : gCaptureRemaps.load();
    if (gCaptureLog || n <= 8 || n % 1000 == 0 || (remap && (remaps <= 8 || remaps % 1000 == 0))) {
        uintptr_t from = reinterpret_cast<uintptr_t>(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address)) -
                         gCaptureSlide;
        char address[24];
        const char *caller = captureCaller(from);
        if (!caller)
            snprintf(address, sizeof address, "%#lx", static_cast<unsigned long>(from)), caller = address;
        fprintf(stderr, "AVFSoftMetal: %s: CompositorSW::CreateCaptureSurface #%u %.0fx%.0f scale %.1f format %u %s%s, %u remapped, by %s\n",
                getprogname(), n, rect.size.width, rect.size.height, scale, format, wsPixelFormatName(format),
                remap ? " -> 4 BGRA (not drawable on the CPU)" : "", remaps, caller);
    }
    return gCreateCapture(compositor, rect, a, b, remap ? 4 : format, scale, flag, space, c, d);
}

// 3. A window being dragged. While a window moved under the pointer, its place on the screen was flat #AAAAAA (layer_blit_entry's
// scratch fill) and black, in the window's shape, and its content was drawn at twice its origin, clipped to the window: at p the
// window, at 2p its title bar. _CGLayerKitFetch (kLayerKitFetch below), which renders a window's CA update into a tile for the CPU
// compositor, places the update at the window's origin p (from the window transform, "origin4a8" in the logs), correctly for a
// window at rest; during the drag the content inside the update sits at +p as well (what adds it was not found). _CGLayerKitFetch
// is SkyLight's only caller of CARenderOGLSetUpdateRect and CARenderSoftwareSetDestination, so their GOT slots get wrappers that
// act only when called from it (return address), with its layerkit struct (the window, and whether the update is flipped) and the
// scale. While PKGWindowIsDragging says the window is dragged, the update rect and the destination move by p (times the scale):
// TextEdit and Safari dragged across the screen were drawn in place in every frame, with no #AAAAAA and nothing at 2p (2026-12-06,
// df/dfs).
// But PKGWindowIsDragging and the +p do not change in the same composite: the first capture after a drag began (a53-d2) had
// Safari's content up by its origin y (109 px) and the bottom 109 rows of the window black, the shift applied to content not at
// +p (yet). The displacement follows the window's system transform (the origin SkyLight's Metal path uses, from the inverse of
// that transform: "origin528" in the logs): the content sits at origin4a8 - origin528 inside the update. At rest origin528 is the
// window's origin (b47 #140: 180,95 both). SkyLight moves a dragged window by an interim offset (WSWindowsAddInterimOffset;
// WSWindowsClearInterimPositioning at the drop), and origin528 reads 0,0 from the drag's first moved composite to the first one
// after the drop (b47 #141-#178, b44 #111-#150), so the content sits at the whole of p; then it is the origin again (b44 #151: in
// place, unshifted). PKGWindowIsDragging turns one composite earlier at both ends (b47 #140: dragging, origin528 not 0,0 yet;
// #178: not dragging, origin528 still 0,0).
// So the shift is decided once per window and composite (all blit threads alike, which the per-thread 8 ms cache did not ensure), as
// origin4a8 - origin528, while the window is dragged. Once PKGWindowIsDragging says no, a window is shifted only in the 2 s after the
// drop, only without backdrop layers, and only where the probe below finds the content at +shift (b44 #150: probe d, in place):
// nothing is shifted unchecked then. The probe: two strips of kProbeRows device rows across the middle half of the window, its bottom
// with the shift and its top without. Content at +shift leaves the top strip empty and fills the bottom one; content in place does the
// opposite (the bottom strip with the shift lies below the content: a53-d2's black rows). Anything else, a strip of one flat colour,
// a vertical shift under 6 rows, or a window with backdrop layers (4. below) leaves origin4a8 - origin528 while dragged.
// A window with backdrop layers is not shifted where its snapshot can draw it (5. below): its glass does not sit at +p with the rest.
// The settle. A window drawn displaced (shifted, from its snapshot, or neither) must be drawn once more at rest: b47's drop composite
// (#178) came while origin528 was still 0,0 and nothing composited the window after it, so that frame stayed. After a composite that
// drew a window displaced, a check is queued on WindowServer's main queue (its server loop drains it: post_port_data, when the
// message is on gMainDispatchQueuePort, calls _dispatch_main_queue_callback_4CF), 100 ms later. If the window (CGXWindowByID, there)
// has not been composited since and is not dragged, its screen rect is invalidated as window_list_modify_transforms does at the drop
// (CGXInvalidateDisplayShape(0, 0, region); CGXScheduleUpdateAllDisplays(0, 0, reason)); if it is, the check waits for that
// composite. Up to kSettleTries times, in the 2 s after the drop, until a composite draws the window at rest.
//   /var/db/AVFSoftMetal.nodragfix: leave the two calls alone.
//   /var/db/AVFSoftMetal.nodragprobe: shift by origin4a8 - origin528 unchecked while dragged (decided once per window and composite
//     still), and not at all after the drop.
//   /var/db/AVFSoftMetal.probeglass: probe windows with backdrop layers too.
//   /var/db/AVFSoftMetal.nodropshift: no shift once PKGWindowIsDragging says no, not even one the probe confirms.
//   /var/db/AVFSoftMetal.nodragsettle: no check after a drag (b47).
//   /var/db/AVFSoftMetal.draglog: one line per composite for each window dragged, displaced after a drag, shifted or probed:
//     PKGWindowIsDragging, the probe (top/bottom strip: 1 content, 2 content of one colour, 0 empty, -1 not rendered), the shift (of
//     the fetches not drawn from the snapshot), the fetches, the snapshot (5.: "drew n missing m", "kept" at rest, "-"), both
//     origins, the window's backdrop layers, and the bounding boxes of the client context's bounds and opaque regions and of the
//     window's opaque shape; a line for a window at rest whose origin528 is not its origin4a8 (once per change); a line when a
//     window displaced by a drag is drawn at rest again; 40 lines a second. And the settle's lines.
//   /var/db/AVFSoftMetal.draglogfetch: the former per-fetch line (rect, origins, the backing's update rect), 20 lines a second.
static constexpr uintptr_t kLayerKitFetch = 0x182a24d90, kPKGWindowIsDragging = 0x182942d18, kLayerGenCABacked = 0x1827a8af4,
                           kSetSystemTransform = 0x182a09e68;
static constexpr size_t kAfterSetUpdateRect = 0x15c, kAfterSetDestination = 0x1a0;

static void (*gSetUpdateRect)(void *, const CGRect *);
static void (*gSetDestination)(void *, void *, long, void *, void *, long, long, long, int, int);
static bool (*gWindowIsDragging)(const void *window);
static uintptr_t gFetch;
static bool gDragCorrect, gDragLog, gDragLogFetch, gDragProbe, gDropShift, gDragSettle, gDragGlassNoShift;
static thread_local long tShiftX, tShiftY;   // device pixels, from SetUpdateRect to SetDestination of one fetch (renderer per thread)
enum : uint8_t { kSnapNone, kSnapKeep, kSnapDraw };   // 5. below: a fetch kept in its window's snapshot, or drawn from it

// One _CGLayerKitFetch on this thread, from SetUpdateRect to CARenderOGLRender (4. below).
struct FetchCall {
    void *renderer;                 // null: not a fetch, or consumed
    const char *layerKit, *source;  // the WSCompositeSourceLayer (null if not found)
    int fill;                       // the byte layer_blit_entry leaves under this fetch's rows (4. below)
    float scale;
    bool flipped, destination;
    long shiftX, shiftY;
    void *data, *data2;
    long rowBytes, format, rowBytes2, x, y;
    int width, height;
    uint8_t snap;                   // kSnap... (5. below)
    int8_t index;                   // the window's entry in gDragWindows, -1 if none
    uint32_t backdrops;             // the update's backdrop layers when the window's first fetch of the composite decided
    CGRect rect;                    // the update rect the fetch set (6. sets it back after its probe)
};
static thread_local FetchCall tCall;
static bool gMemoInstalled;   // the CARenderOGLRender wrapper of 4. and 5. is in place
static bool gSnapOn;          // 5. below
static const char *fetchRecord(const char *frame, const char *layerKit);
static int blitFill(const char *record);
static uint32_t backdropLayers(const void *update);
static bool snapHolds(const char *window, const char *source, const CGRect &rect, int fill, float scale, bool flipped);

static double windowField(const char *base, size_t offset) { return *reinterpret_cast<const double *>(base + offset); }

// PKGWindowIsDragging makes an ObjC call and the fetch runs on blit threads: asked once per window per 8 ms per thread.
static bool windowDragging(const char *window)
{
    static thread_local const char *last;
    static thread_local uint64_t until;
    static thread_local bool result;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (window != last || now > until)
        last = window, until = now + 8000000, result = gWindowIsDragging && gWindowIsDragging(window);
    return result;
}

static constexpr uint64_t kAfterDragNs = 2000000000;   // after the drop: the snapshot, a shift the probe confirms, the settle
static constexpr uint64_t kSettleNs = 100000000, kSettleDraggedNs = 250000000;   // the settle's checks
static constexpr unsigned kSettleTries = 6;
static constexpr long kProbeRows = 16;
struct DragWindow {
    const char *window;
    uint64_t serial;       // the composite of the decision below
    uint64_t lastDragNs;   // PKGWindowIsDragging last true
    bool deciding, drag, shift, logged, flipped;
    bool owed;             // drawn displaced after (or during) a drag in this composite: one must draw it at rest (the settle)
    bool settling;         // a check is queued on the main queue (dragSettle)
    bool settled;          // drawn at rest again in this composite, after a drag (draglog)
    uint8_t snap;          // kSnap...: this window's fetches kept in its snapshot (at rest) or drawn from it (displaced)
    uint8_t settles;       // the settle's invalidations since the window was last drawn at rest
    char probe;            // '-' not probed, 'u' content in place, 'd' content at +shift, '?' undecided (origin4a8 - origin528)
    int8_t top, bottom;    // the strips: 1 content, 2 content of one colour, 0 empty, -1 not rendered
    uint32_t wid;
    unsigned fetches, backdrops;
    int32_t bounds[4];     // the source's bounds (x, max x, y, max y, points) at the decision, for the settle
    float scale;
    double ax, ay, mx, my;
    double dx, dy;         // the displacement (points, y down): origin4a8 - origin528; the fetches shift by it if shift
    double restAx, restAy, restMx, restMy;   // the origins of the last at-rest line (draglog)
};
static DragWindow gDragWindows[16];
static std::atomic<unsigned> gDragDrawn[16], gDragMissing[16];   // this composite's fetches drawn from the snapshot, or not in it
static std::atomic<unsigned> gSnapRefused[16];   // this composite's fetches at rest not kept: the backdrop count differs (5. below)
static std::atomic<uint32_t> gSnapTaken[16];     // the backdrop count of the snapshot those fetches were kept in, drawn from or not
                                                 // kept in, plus 1 (0: no snapshot)
static std::mutex gDragLock;
static std::condition_variable gDragDecided;
static const char *(*gWindowByID)(uint32_t);                                   // CGXWindowByID: main thread only
static void (*gInvalidateDisplayShape)(void *connection, void *display, const void *region);   // CGXInvalidateDisplayShape
static void (*gScheduleUpdateAllDisplays)(void *connection, uint32_t, CFStringRef reason);     // CGXScheduleUpdateAllDisplays
static const void *(*gRegionCreateWithRect)(CGRect);                           // CGRegionCreateWithRect
static const void *(*gRegionUnion)(const void *, const void *);                // CGRegionCreateUnionWithRegion
static void (*gSetScale)(void *, double);
static void (*gSetFeatureFlags)(void *, uint32_t);
static RenderFn gProbeRender;          // CA's CARenderOGLRender itself
static const uint64_t *gFormatTable;   // _CGLayerKitFetch's destination format by [src+0x180] - 4 (its table, checked at install)
static CGRect (*gDragRegionBounds)(const void *region);
static bool gProbeGlass;

// Renders kProbeRows rows across the middle half of the window, its top (unshifted) and its bottom (shifted by dx, dy points), on
// this fetch's renderer before the fetch sets its own update rect, scale, flags and destination. The strips start from the byte
// layer_blit_entry leaves under the fetch (4. below), so CA sees what it sees in a fetch, and a strip whose pixels are all of one
// value says nothing about where the content is (a flat fill could lie anywhere).
static char dragProbe(const char *layerKit, const char *frame, void *renderer, float scale, bool flipped, double dx, double dy,
                      int8_t *top, int8_t *bottom)
{
    const char *record = fetchRecord(frame, layerKit);
    const char *source = record ? *reinterpret_cast<char *const *>(record) : nullptr;
    int fill = blitFill(record);
    void *update = *reinterpret_cast<void *const *>(layerKit + 0x10);
    if (!source || !update || !gSetScale || !gSetFeatureFlags || !gProbeRender || !gFormatTable)
        return '?';
    uint32_t type = *reinterpret_cast<const uint32_t *>(source + 0x180) - 4;
    size_t bpp = (*reinterpret_cast<const uint64_t *>(source + 0x248) >> 8) & 0xff;
    if (type > 8 || !((0x145 >> type) & 1) || (bpp != 4 && bpp != 8))   // the types _CGLayerKitFetch renders
        return '?';
    auto *bounds = reinterpret_cast<const int32_t *>(source + 0x50);   // x, max x, y, max y (inclusive)
    double s = scale;
    long width = lround((bounds[1] - bounds[0] + 1.0) * s), height = lround((bounds[3] - bounds[2] + 1.0) * s);
    long shiftX = lround(dx * s), shiftY = lround((flipped ? dy : -dy) * s);
    long rows = std::min(kProbeRows, long(floor(fabs(dy) * s)));   // the strips must lie within the displacement
    if (rows < 6 || height < 4 * rows || width < 64)
        return '?';
    long x = width / 4, w = width / 2;
    size_t rowBytes = (w * bpp + 63) & ~size_t(63), size = rowBytes * rows;
    auto *pixels = static_cast<uint8_t *>(malloc(size));
    if (!pixels)
        return '?';
    void *format = reinterpret_cast<void *>(gFormatTable[type]);
    uint32_t flags = *reinterpret_cast<const uint32_t *>(layerKit + 0x18) | 0x80;   // as _CGLayerKitFetch
    auto strip = [&](long px, long py) -> int8_t {
        memset(pixels, fill, size);
        CGRect rect = {{double(px), double(py)}, {double(w), double(rows)}};
        gSetUpdateRect(renderer, &rect);
        gSetScale(renderer, s);
        gSetFeatureFlags(renderer, flags);
        gSetDestination(renderer, pixels, rowBytes, format, nullptr, 0, px, py, int(w), int(rows));
        gProbeRender(renderer, update);
        bool content = false, uniform = true;
        for (long row = 0; row < rows; row++) {
            const uint8_t *line = pixels + row * rowBytes;
            for (long i = 0; i < w * long(bpp); i++)
                content |= line[i] != fill;
            for (long i = 0; i < w && uniform; i++)
                uniform = !memcmp(line + i * bpp, pixels, bpp);
        }
        return content ? uniform ? 2 : 1 : 0;
    };
    // Update space: [0, width) x [0, height), y down if flipped, else up.
    *bottom = strip(x + shiftX, (flipped ? height - rows : 0) + shiftY);
    *top = strip(x, flipped ? 0 : height - rows);
    free(pixels);
    return *bottom == 0 && *top == 1 ? 'u' : *bottom == 1 && *top == 0 ? 'd' : '?';   // 2 (one colour) decides nothing
}

// Whether this window's fetches shift (by *dx, *dy: points, y down) and whether they go to its snapshot (*snap, 5. below), the same
// for all of them in one composite: the first fetch decides, the others wait for it. *index: the window's entry, -1 if none.
static bool dragDecide(const char *window, const char *layerKit, const char *frame, void *renderer, float scale, bool flipped,
                       double ax, double ay, double mx, double my, const char *source, double *dx, double *dy, uint8_t *snap,
                       int *index, uint32_t *backdropsOut)
{
    *dx = ax - mx, *dy = ay - my;
    *snap = kSnapNone, *index = -1, *backdropsOut = 0;
    uint64_t serial = gCompositeSerial.load(std::memory_order_relaxed);
    if (!serial)   // composites not hooked (nocarry): unchecked
        return windowDragging(window) && (*dx || *dy);
    std::unique_lock<std::mutex> hold(gDragLock);
    DragWindow *entry = nullptr;
    for (;;) {
        DragWindow *oldest = nullptr;
        for (auto &candidate : gDragWindows) {
            if (candidate.window == window) {
                entry = &candidate;
                break;
            }
            if (!candidate.deciding && (!oldest || candidate.serial < oldest->serial))
                oldest = &candidate;
        }
        if (!entry) {
            if (!oldest)   // 16 windows deciding at once
                return windowDragging(window) && (*dx || *dy);
            entry = oldest;
            *entry = {};   // a check queued for the window it held finds it gone (dragSettle)
            entry->window = window;
        }
        if (entry->serial != serial || !entry->deciding)
            break;
        gDragDecided.wait(hold);
        entry = nullptr;   // it may have been given to another window meanwhile
    }
    *index = int(entry - gDragWindows);
    if (entry->serial == serial) {
        entry->fetches++;
        *dx = entry->dx, *dy = entry->dy, *snap = entry->snap, *backdropsOut = entry->backdrops;
        return entry->shift;
    }
    entry->serial = serial, entry->deciding = true, entry->logged = false, entry->fetches = 1;
    gDragDrawn[*index] = 0, gDragMissing[*index] = 0, gSnapRefused[*index] = 0, gSnapTaken[*index] = 0;
    uint64_t lastDrag = entry->lastDragNs;
    hold.unlock();
    bool drag = gWindowIsDragging && gWindowIsDragging(window);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (drag)
        lastDrag = now;
    // A window at rest is not shifted whatever origin528 says (b47 #120-#121: origin4a8 192,100 and 182,96, origin528 180,95, while
    // Finder's window opened and grew); draglog's at-rest line shows the origins of such windows.
    bool displaced = *dx || *dy, dropped = !drag && lastDrag && now - lastDrag < kAfterDragNs;
    void *update = *reinterpret_cast<void *const *>(layerKit + 0x10);
    uint32_t backdrops = update ? backdropLayers(update) : 0;
    uint8_t keep = kSnapNone;
    if (gSnapOn && backdrops)
        keep = !drag && !displaced ? kSnapKeep : displaced && (drag || dropped) ? kSnapDraw : kSnapNone;
    bool shift = displaced && (drag ? !(backdrops && gDragGlassNoShift) : dropped && gDropShift && !backdrops);
    char probe = '-';
    int8_t top = -1, bottom = -1;
    if (shift && gDragProbe && gDragCorrect && (!backdrops || gProbeGlass)) {
        probe = dragProbe(layerKit, frame, renderer, scale, flipped, *dx, *dy, &top, &bottom);
        if (probe == 'u' || probe == 'd')
            shift = probe == 'd';
    }
    if (!drag && probe != 'd')   // not dragged: only a shift the probe confirms (b44 #150)
        shift = false;
    bool owed = displaced && (drag || dropped);
    hold.lock();
    entry->settled = entry->owed && !owed;
    if (!owed)
        entry->settles = 0;
    entry->drag = drag, entry->shift = shift, entry->lastDragNs = lastDrag, entry->probe = probe, entry->top = top;
    entry->bottom = bottom, entry->flipped = flipped, entry->scale = scale, entry->ax = ax, entry->ay = ay, entry->mx = mx, entry->my = my;
    entry->dx = *dx, entry->dy = *dy, entry->backdrops = backdrops, entry->snap = keep, entry->owed = owed;
    entry->wid = *reinterpret_cast<const uint32_t *>(window);
    if (source)
        memcpy(entry->bounds, source + 0x50, sizeof entry->bounds);
    entry->deciding = false;
    gDragDecided.notify_all();
    *snap = keep, *backdropsOut = backdrops;
    return shift;
}

// The settle (header of 3.), on the main queue: index and window name the entry, serial the composite after which it was queued.
static void dragSettleLater(unsigned index, const char *window, uint32_t wid, uint64_t serial, uint64_t delayNs);

static void dragSettle(unsigned index, const char *window, uint32_t wid, uint64_t serial)
{
    bool alive = gWindowByID(wid) == window;   // a closed window's entry may stay until it is given to another
    bool drag = alive && gWindowIsDragging && gWindowIsDragging(window);
    double ax = 0, ay = 0, mx = 0, my = 0;
    if (alive) {
        ax = floor(0x1p-8 - windowField(window, 0x508)), ay = floor(0x1p-8 - windowField(window, 0x510));
        mx = floor(windowField(window, 0x708) + 0x1p-8), my = floor(windowField(window, 0x710) + 0x1p-8);
    }
    int32_t bounds[4];
    double lastAx, lastAy;
    unsigned tries;
    {
        std::lock_guard<std::mutex> hold(gDragLock);
        DragWindow &entry = gDragWindows[index];
        if (entry.window != window || entry.wid != wid || !entry.settling)
            return;
        if (!alive || !entry.owed) {
            entry.settling = false;
            entry.owed &= alive;
            return;
        }
        if (drag || entry.deciding || entry.serial != serial) {   // still dragged, or composited since: check after that composite
            uint64_t last = entry.serial;
            dragSettleLater(index, window, wid, last, drag ? kSettleDraggedNs : kSettleNs);
            return;
        }
        entry.settling = false;
        if (entry.settles >= kSettleTries) {
            entry.owed = false;
            if (gDragLog)
                fprintf(stderr, "AVFSoftMetal: %s: drag settle window %u: not drawn at rest after %u invalidations, left (origin4a8 %.0f,%.0f "
                        "origin528 %.0f,%.0f)\n", getprogname(), wid, kSettleTries, ax, ay, mx, my);
            return;
        }
        tries = ++entry.settles;
        memcpy(bounds, entry.bounds, sizeof bounds);
        lastAx = entry.ax, lastAy = entry.ay;
    }
    // Where the window was last drawn, and there moved as its origin has moved since (a drop may place it anew).
    CGRect last = {{double(bounds[0]), double(bounds[2])}, {bounds[1] - bounds[0] + 1.0, bounds[3] - bounds[2] + 1.0}}, now = last;
    now.origin.x += ax - lastAx;
    now.origin.y += ay - lastAy;
    bool known = bounds[1] > bounds[0] && bounds[3] > bounds[2];   // the source was found at the decision
    const void *was = known ? gRegionCreateWithRect(last) : nullptr, *is = known ? gRegionCreateWithRect(now) : nullptr;
    const void *region = was && is ? gRegionUnion(was, is) : nullptr;
    if (region) {
        gInvalidateDisplayShape(nullptr, nullptr, region);
        gScheduleUpdateAllDisplays(nullptr, 0, CFSTR("AVFSoftMetal drag settle"));
        CFRelease(region);
    }
    if (was)
        CFRelease(was);
    if (is)
        CFRelease(is);
    if (gDragLog)
        fprintf(stderr, "AVFSoftMetal: %s: drag settle window %u: not composited since #%llu, not dragged (origin4a8 %.0f,%.0f origin528 "
                "%.0f,%.0f): %s %.0f,%.0f %.0fx%.0f, try %u\n", getprogname(), wid, (unsigned long long)serial, ax, ay, mx, my,
                region ? "invalidated" : "no region for", now.origin.x, now.origin.y, now.size.width, now.size.height, tries);
}

static void dragSettleLater(unsigned index, const char *window, uint32_t wid, uint64_t serial, uint64_t delayNs)
{
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(delayNs)), dispatch_get_main_queue(), ^{
        dragSettle(index, window, wid, serial);
    });
}

// After each composite: a check for each window it drew displaced, unless one is queued.
static void dragSettleQueue(uint64_t serial)
{
    struct { unsigned index; const char *window; uint32_t wid; } queue[16];
    unsigned count = 0;
    {
        std::lock_guard<std::mutex> hold(gDragLock);
        for (unsigned i = 0; i < 16; i++) {
            DragWindow &entry = gDragWindows[i];
            if (entry.window && entry.serial == serial && !entry.deciding && entry.owed && !entry.settling) {
                entry.settling = true;
                queue[count++] = {i, entry.window, entry.wid};
            }
        }
    }
    for (unsigned i = 0; i < count; i++)
        dragSettleLater(queue[i].index, queue[i].window, queue[i].wid, serial, kSettleNs);
}

static void logRegionBounds(char *line, size_t size, const char *name, const void *region)
{
    if (!region || !gDragRegionBounds) {
        snprintf(line, size, " %s none", name);
        return;
    }
    CGRect box = gDragRegionBounds(region);
    snprintf(line, size, " %s %.0f,%.0f %.0fx%.0f", name, box.origin.x, box.origin.y, box.size.width, box.size.height);
}

// After the composite, on its thread: the settle's checks, and one line for each window it dragged, shifted or probed (with the
// composite's time: frozen fetches do not reach memolog's).
static void dragCompositeEnd(uint64_t serial, uint64_t startNs)
{
    if (gDragSettle)
        dragSettleQueue(serial);
    if (!gDragLog)
        return;
    static uint64_t second;
    static int lines;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000;
    for (unsigned i = 0; i < 16; i++) {
        DragWindow entry;
        {
            std::lock_guard<std::mutex> hold(gDragLock);
            DragWindow &live = gDragWindows[i];
            if (!live.window || live.serial != serial || live.deciding || live.logged)
                continue;
            bool moving = live.drag || live.shift || live.probe != '-' || live.owed;
            bool apart = (live.ax != live.mx || live.ay != live.my) && (live.ax != live.restAx || live.ay != live.restAy ||
                                                                        live.mx != live.restMx || live.my != live.restMy);
            if (!moving && !apart && !live.settled)
                continue;
            if (!moving)
                live.restAx = live.ax, live.restAy = live.ay, live.restMx = live.mx, live.restMy = live.my;
            live.logged = true;
            entry = live;
        }
        if (second != now)
            second = now, lines = 0;
        if (lines++ >= 40)
            return;
        // The backdrop count and the snapshot first: the console cuts lines at about 250 characters (b49).
        uint32_t taken = gSnapTaken[i].load();
        unsigned refused = gSnapRefused[i].load();
        char snap[64] = "-";
        if (entry.snap == kSnapKeep && refused)
            snprintf(snap, sizeof snap, "not kept (%u fetches, taken at %u)", refused, taken - 1);
        else if (entry.snap == kSnapKeep)
            snprintf(snap, sizeof snap, taken ? "kept (taken at %u)" : "kept", taken - 1);
        else if (entry.snap == kSnapDraw)
            snprintf(snap, sizeof snap, taken ? "drew %u missing %u (taken at %u)" : "drew %u missing %u", gDragDrawn[i].load(),
                     gDragMissing[i].load(), taken - 1);
        if (!(entry.drag || entry.shift || entry.probe != '-' || entry.owed)) {
            fprintf(stderr, "AVFSoftMetal: %s: drag composite #%llu window %u backdrops %u: %s, not shifted, snapshot %s: origin4a8 %.0f,%.0f "
                    "origin528 %.0f,%.0f\n", getprogname(), (unsigned long long)serial, *reinterpret_cast<const uint32_t *>(entry.window),
                    entry.backdrops, !entry.settled ? "at rest" : entry.ax == entry.mx && entry.ay == entry.my ? "at rest again after a drag"
                                                                                               : "2 s after a drag, still displaced",
                    snap, entry.ax, entry.ay, entry.mx, entry.my);
            continue;
        }
        const char *backing = *reinterpret_cast<char *const *>(entry.window + 0x10);
        char bounds[64], opaque[64], shape[64];
        logRegionBounds(bounds, sizeof bounds, "context bounds", backing ? *reinterpret_cast<void *const *>(backing + 0xc0) : nullptr);
        logRegionBounds(opaque, sizeof opaque, "opaque", backing ? *reinterpret_cast<void *const *>(backing + 0xb8) : nullptr);
        logRegionBounds(shape, sizeof shape, "window opaque", *reinterpret_cast<void *const *>(entry.window + 0xf0));
        long shiftX = entry.shift ? lround(entry.dx * entry.scale) : 0;
        long shiftY = entry.shift ? lround((entry.flipped ? entry.dy : -entry.dy) * entry.scale) : 0;
        fprintf(stderr, "AVFSoftMetal: %s: drag composite #%llu window %u backdrops %u: dragging %d snapshot %s shift %ld,%ld probe %c "
                "(top %d bottom %d) fetches %u flip %d scale %.2f origin4a8 %.0f,%.0f origin528 %.0f,%.0f, composite %.1f ms;%s;%s;%s\n",
                getprogname(), (unsigned long long)serial, *reinterpret_cast<const uint32_t *>(entry.window), entry.backdrops, entry.drag,
                snap, shiftX, shiftY, entry.probe, entry.top, entry.bottom, entry.fetches, entry.flipped, entry.scale, entry.ax, entry.ay,
                entry.mx, entry.my, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - startNs) / 1e6, bounds, opaque, shape);
    }
}

extern "C" __attribute__((visibility("hidden"))) void avfDragSetUpdateRect(void *renderer, const CGRect *rect, const char *layerKit,
                                                                         const char *frame, float scale)
{
    tShiftX = tShiftY = 0;
    tCall.renderer = nullptr;
    if (gRemoteCompositing.load(std::memory_order_relaxed))
        return gSetUpdateRect(renderer, rect);
    auto from = reinterpret_cast<uintptr_t>(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address));
    const char *window = layerKit ? *reinterpret_cast<char *const *>(layerKit) : nullptr;
    if (from != gFetch + kAfterSetUpdateRect || !window)
        return gSetUpdateRect(renderer, rect);
    bool flipped = layerKit[0x18] & 1;
    // The origin the fetch used (layergen_ca_backed_window, origin4a8): floor(2^-8 - m41/m42) of the window transform; the one the
    // Metal path uses (___MetalCompositeLayer_block_invoke, origin528): m41/m42 of the inverse of the system transform, which the
    // window keeps.
    double ax = floor(0x1p-8 - windowField(window, 0x508)), ay = floor(0x1p-8 - windowField(window, 0x510));
    double mx = floor(windowField(window, 0x708) + 0x1p-8), my = floor(windowField(window, 0x710) + 0x1p-8);
    const char *record = fetchRecord(frame, layerKit);
    const char *source = record ? *reinterpret_cast<char *const *>(record) : nullptr;
    int fill = blitFill(record);
    double dx, dy;
    uint8_t snap;
    int index;
    uint32_t backdrops;
    bool drag = dragDecide(window, layerKit, frame, renderer, scale, flipped, ax, ay, mx, my, source, &dx, &dy, &snap, &index,
                           &backdrops);
    if (snap == kSnapDraw) {   // drawn from the snapshot, unshifted, if it holds the rect (5. below); else as decided
        bool held = snapHolds(window, source, *rect, fill, scale, flipped);
        if (index >= 0)
            ++(held ? gDragDrawn : gDragMissing)[index];
        if (held)
            drag = false;
        else
            snap = kSnapNone;
    }
    if (drag && gDragCorrect) {   // cancel a displacement of (+dx, +dy) on the screen; the rect of an unflipped update is y-up
        tShiftX = lround(dx * scale);
        tShiftY = lround((flipped ? dy : -dy) * scale);
    }
    if (gDragLogFetch && (drag || ax != mx || ay != my)) {
        static std::atomic<uint64_t> second;
        static std::atomic<int> lines;
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000;
        if (second.exchange(now) != now)
            lines = 0;
        const char *backing = *reinterpret_cast<char *const *>(window + 0x10);
        if (lines++ < 20)
            fprintf(stderr, "AVFSoftMetal: %s: drag fetch window %u drag %d flip %d scale %.2f rect %.0f,%.0f %.0fx%.0f origin4a8 %.0f,%.0f "
                    "origin528 %.0f,%.0f update %.0f,%.0f %.0fx%.0f shift %ld,%ld\n", getprogname(),
                    *reinterpret_cast<const uint32_t *>(window), drag, flipped, scale, rect->origin.x, rect->origin.y,
                    rect->size.width, rect->size.height, ax, ay, mx, my, backing ? windowField(backing, 0x118) : -1,
                    backing ? windowField(backing, 0x120) : -1, backing ? windowField(backing, 0x128) : -1,
                    backing ? windowField(backing, 0x130) : -1, tShiftX, tShiftY);
    }
    CGRect shifted = *rect;   // (CGRectOffset is CoreGraphics', which the bundle does not link)
    shifted.origin.x += tShiftX;
    shifted.origin.y += tShiftY;
    if (gMemoInstalled) {
        tCall = {renderer, layerKit, source, fill, scale, flipped, false, tShiftX, tShiftY};
        tCall.snap = snap, tCall.index = int8_t(index), tCall.backdrops = backdrops, tCall.rect = shifted;
    }
    gSetUpdateRect(renderer, &shifted);
}

// The stub branches here without linking, so LR is still _CGLayerKitFetch's; x28 (the layerkit struct) and s8 (the scale) are
// passed on.
__attribute__((naked)) static void avfDragSetUpdateRectThunk()
{
    asm("hint #34\n"   // bti c
        "mov x2, x28\n"
        "mov x3, x29\n"   // _CGLayerKitFetch's frame pointer (4. below)
        "fmov s0, s8\n"
        "b _avfDragSetUpdateRect\n");
}

static void avfDragSetDestination(void *renderer, void *a1, long a2, void *a3, void *a4, long a5, long x, long y, int width,
                                  int height)
{
    auto from = reinterpret_cast<uintptr_t>(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address));
    if (from == gFetch + kAfterSetDestination) {
        x += tShiftX, y += tShiftY;
        if (tCall.renderer == renderer) {
            tCall.destination = true;
            tCall.data = a1, tCall.rowBytes = a2, tCall.format = reinterpret_cast<long>(a3), tCall.data2 = a4, tCall.rowBytes2 = a5;
            tCall.x = x, tCall.y = y, tCall.width = width, tCall.height = height;
        }
    }
    gSetDestination(renderer, a1, a2, a3, a4, a5, x, y, width, height);
}

static bool redirectSkyLightCall(const char *symbol, void *replacement, void **original)
{
    void *function = dlsym(RTLD_DEFAULT, symbol);
    std::set<void **> slots = function ? slotsOf("/SkyLight", function) : std::set<void **>();
    if (slots.empty()) {
        fprintf(stderr, "AVFSoftMetal: %s: drag fix: no GOT slot for %s\n", getprogname(), symbol);
        return false;
    }
    *original = function;   // dlsym's pointer is signed as a plain function pointer
    for (void **slot : slots) {
        vm_address_t page = reinterpret_cast<uintptr_t>(slot) & ~(uintptr_t)(vm_page_size - 1);
        if (vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY))
            return false;
        *slot = ptrauth_sign_unauthenticated(ptrauth_strip(replacement, ptrauth_key_asia), ptrauth_key_asia, slot);
        vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
        fprintf(stderr, "AVFSoftMetal: %s: drag fix: %s in GOT slot %p\n", getprogname(), symbol, slot);
    }
    return true;
}

// 4. One CA render per window and band of rows, instead of one per few rows. layer_blit_entry (kBlitEntry below) blits each work
// entry of the walk in chunks of rows that fit its 16 KB stack scratch, shared by all the layers that fetch, so a 1240-pixel-wide
// entry is cut into chunks of 3 rows over one fetching layer and of 1 row over two (the window over the wallpaper), and each chunk
// is a whole CARenderOGLRender of the window's update. Here the first fetch of a window's update in a composite renders a band of
// kMemoBand rows across the part of the window the composite redraws (the bounds of the walk's shape, within the source's bounds)
// into a buffer of ours, and every fetch inside it copies from that buffer instead of rendering. A buffer lives for one
// CompositeLayersToDestination, which waits for all its blits.
// A band starts from what a fetch renders onto. layer_blit_entry fills its 16 KB scratch with 0xAA once per work entry and clears
// a layer's rows before each chunk only if the layer's format has alpha or is of type 2 (blitFill below); otherwise a fetch draws
// onto 0xAA or its previous chunk.
// What CA leaves there can matter: a window's glass (backdrop layers) captures the destination in place (capture_in_place_backdrop)
// and tracks its luma (update_backdrop_luma: sampled at most every 1/4 s per backdrop, kept in the backdrop state across renders and
// composites, moved only by steps over 0.4), which the glass's symbols adapt to. b44's bands started from zero, black: Finder's
// sidebar items and toolbar buttons were missing (white on its white window, by this reading) while the fetches of the same update
// drew them; so were they in the one memo-off composite whose probe strips, also from zero, ran first (#162). memozero brings b44's
// bands back. The byte differs between the fetches of one window (by this reading its opaque shape has an opaque format word and
// its rounded edges one with alpha): b47's memos took the fill of their first fetch, 00 for the whole of Finder's window (#122) and
// aa for its sidebar alone (#130). So a memo is a window's update and one fill: it starts from that byte and serves the fetches of
// that fill, and the fetches of the other fill have a memo of their own.
// cpu-speed: on by default, and in tiles. A memo is cut into tiles of kMemoBand rows by kMemoTile columns or more (16 across at
// most); a fetch renders the runs of tiles it needs that nobody has rendered, one CA render a run (a fetch across the whole width
// renders the band at once, as before), and waits for those another blit thread is rendering. Any fetch inside the memo is
// served, however narrow: a narrow one (a corner, a separator, a nested pass clipped to a glass rect, 6.) costs one tile, not a
// CA render per chunk of 1-3 rows. The memo spans the nested passes of 6. and the main pass (one display composite,
// gCompositeDepth 1), so a window under glass is rendered once a composite, not once per pass and chunk
// (avf/docs/reports/glass-parity-summary.md). Windows whose update has backdrop layers are left to CA unless memoglass: 6.
// renders the glass windows once a composite already, and the others (a fifth glass window, a group with glass, a displaced one)
// stay as they were drawn.
//   /var/db/AVFSoftMetal.nomemo: off (every fetch a CA render, as before cpu-speed). /var/db/AVFSoftMetal.memo: on, also with
//   nodefaults. /var/db/AVFSoftMetal.memolog: each composite's fetches per memo (CA renders of runs of tiles, tiles rendered,
//   served, narrow ones served) and the window's backdrop layers (CARenderUpdateGetBackdropLayerCount), 20 lines a second, also
//   with the memo off; with the memo on, the ink of the tiles rendered (memoInk: dark opaque pixels, text and glyphs), to see
//   which composite loses a window's content.
//   /var/db/AVFSoftMetal.memozero: tiles and probe strips start from zero, as in b44 (to show the glass go).
//   /var/db/AVFSoftMetal.memoglass: windows whose update has backdrop layers are memoized too (as before cpu-speed; memonoglass,
//   the old way to leave them to CA, is now the default).
static constexpr size_t kAfterRender = 0x1ac;   // _CGLayerKitFetch: the return address of its CARenderOGLRender call
static constexpr uintptr_t kBlitEntry = 0x1829c9b9c, kAfterBlitFetch = 0x3d4;   // layer_blit_entry, and the return of its fetch call
static constexpr long kMemoBand = 256;          // device rows of a tile
static constexpr long kMemoTile = 256;          // device columns of a tile at least (a memo wider than 16 of them has wider tiles)
static constexpr unsigned kMemoBands = 32, kMemoTiles = 16, kMemos = 48;
static constexpr size_t kMemoBytes = 96u << 20;   // of a composite's memos

struct Memo {
    const void *layerKit, *update;
    int fill;                 // the byte its tiles start from: the fill of the fetches it serves (blitFill)
    long x, y, w, h;          // update space, device pixels (after the drag shift)
    long shiftX, shiftY;      // the drag shift these include
    uint32_t backdrops;       // the update's backdrop layers
    bool flipped, off;        // off: this window's fetches go to CA as before
    size_t bpp, rowBytes, size;
    long tileW;               // device columns of a tile (the last of a band may be narrower; 16 tiles across at most)
    uint8_t *pixels;          // rows in screen order, top first
    uint8_t tile[kMemoBands][kMemoTiles];   // 0 not rendered, 1 being rendered, 2 rendered
    unsigned fetches, renders, served, narrow;   // renders: CA renders of runs of tiles; narrow: served fetches under 64 columns
    unsigned tiles, ink;      // tiles rendered; memolog: dark opaque pixels in them (memoInk)
};
static std::mutex gMemoLock;
static std::condition_variable gMemoDone;
static Memo gMemos[kMemos];
static unsigned gMemoCount;
static size_t gMemoBytes;   // of this composite's memos, at most kMemoBytes
static int gCompositeDepth;
static uint64_t gCompositeStart;   // of the outermost composite
static bool gMemoOn, gMemoLog, gMemoActive;   // gMemoActive: inside a composite that overlaps no other
static bool gMemoZero, gMemoNoGlass;
static uint32_t (*gBackdropLayerCount)(const void *update);   // CARenderUpdateGetBackdropLayerCount
static RenderFn gRenderNext;
static void caRender(void *renderer, void *update);   // gRenderNext, sampled with rendersample (header of 6.)
static void animNote(void *update, uint32_t window);  // the animation watch (the same)
static thread_local uint32_t tRenderWindow;           // the window of this thread's fetch (avfMemoRender)
static uintptr_t gBlitFetchReturn;
static CGRect (*gRegionBounds)(const void *region);   // CGRegionGetBoundingBox
static struct { uint8_t *pixels; size_t size; } gMemoPool[8];

// layer_blit_entry passes the fetch its record of the layer (the WSCompositeSourceLayer, then the layer's format word), which
// _CGLayerKitFetch keeps in its frame (frame - 0x48 below; frame + 8 is its return address). The source must point back at the
// layerkit struct.
static const char *fetchRecord(const char *frame, const char *layerKit)
{
    if (!frame || !gBlitFetchReturn ||
        reinterpret_cast<uintptr_t>(ptrauth_strip(*reinterpret_cast<void *const *>(frame + 8), ptrauth_key_return_address)) != gBlitFetchReturn)
        return nullptr;
    const char *record = *reinterpret_cast<char *const *>(frame - 0x48);
    const char *source = record ? *reinterpret_cast<char *const *>(record) : nullptr;
    return source && *reinterpret_cast<const char *const *>(source + 0x48) == layerKit ? record : nullptr;
}

// The byte under a fetch's rows before CA draws (header of 4.): 0 for a format with alpha or of type 2, else 0xAA (an entry's first
// chunk; later chunks have the previous one's rows). Unknown record: 0, as before.
static int blitFill(const char *record)
{
    if (!record || gMemoZero)
        return 0;
    uint64_t format = *reinterpret_cast<const uint64_t *>(record + 8);
    return (format & 0x10) || (format & 0xf) == 2 ? 0 : 0xaa;
}

static uint32_t backdropLayers(const void *update)
{
    return gBackdropLayerCount ? gBackdropLayerCount(update) : 0;
}

static uint8_t *memoAlloc(size_t size)   // under gMemoLock
{
    for (auto &slot : gMemoPool)
        if (slot.pixels && slot.size >= size) {
            uint8_t *pixels = slot.pixels;
            slot.pixels = nullptr;
            return pixels;
        }
    return static_cast<uint8_t *>(malloc(size));
}

static void memoClear()   // under gMemoLock, no fetch running
{
    for (unsigned i = 0; i < gMemoCount; i++) {
        Memo &memo = gMemos[i];
        if (!memo.pixels)
            continue;
        auto *slot = &gMemoPool[0];
        for (auto &candidate : gMemoPool)
            if (!candidate.pixels || candidate.size < slot->size)
                slot = &candidate;
        if (slot->pixels && slot->size >= memo.size)
            free(memo.pixels);
        else {
            free(slot->pixels);
            *slot = {memo.pixels, memo.size};
        }
    }
    gMemoCount = 0;
    gMemoBytes = 0;
}

static void memoBegin()
{
    if (!gMemoInstalled)
        return;
    std::lock_guard<std::mutex> hold(gMemoLock);
    if (gCompositeDepth++ == 0) {
        memoClear();
        gMemoActive = true;
        gCompositeStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    } else
        gMemoActive = false;   // composites overlap: fetches go to CA until the outer one ends
}

static void memoEnd()
{
    if (!gMemoInstalled)
        return;
    std::lock_guard<std::mutex> hold(gMemoLock);
    if (--gCompositeDepth)
        return;
    if (gMemoLog) {
        static uint64_t second;
        static int lines;
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000;
        if (second != now)
            second = now, lines = 0;
        unsigned fetches = 0, renders = 0;
        for (unsigned i = 0; i < gMemoCount; i++)   // a fetch not served goes to CA
            fetches += gMemos[i].fetches, renders += gMemos[i].renders + gMemos[i].fetches - gMemos[i].served;
        if (fetches >= 64 && lines++ < 20)
            fprintf(stderr, "AVFSoftMetal: %s: memo composite #%llu %.1f ms, %u memos, %u fetches, %u CA renders\n", getprogname(),
                    (unsigned long long)gCompositeSerial.load(std::memory_order_relaxed),
                    (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - gCompositeStart) / 1e6, gMemoCount, fetches, renders);
        for (unsigned i = 0; i < gMemoCount && lines < 20; i++) {
            const Memo &memo = gMemos[i];
            if (memo.fetches < 8)
                continue;
            lines++;
            const char *window = *reinterpret_cast<char *const *>(memo.layerKit);
            fprintf(stderr, "AVFSoftMetal: %s: memo window %u backdrops %u ink %u: %ldx%ld fill %02x shift %ld,%ld, %u fetches, %u CA "
                    "renders of %u tiles (%ld wide), %u served (%u narrow)%s\n", getprogname(),
                    window ? *reinterpret_cast<const uint32_t *>(window) : 0, memo.backdrops, memo.ink, memo.w, memo.h, memo.fill,
                    memo.shiftX, memo.shiftY, memo.fetches, memo.renders, memo.tiles, memo.tileW, memo.served, memo.narrow,
                    memo.off ? " (off)" : "");
        }
    }
    memoClear();
    gMemoActive = false;
}

// The memo of this fetch's window, update and fill, made at its first fetch: the part of the window this composite redraws, in
// update space as _CGLayerKitFetch maps it: from the source's bounds times the scale, y from the top if flipped, else from the
// bottom.
static Memo *memoFind(const FetchCall &call, const void *update)   // under gMemoLock
{
    for (unsigned i = 0; i < gMemoCount; i++)
        if (gMemos[i].layerKit == call.layerKit && gMemos[i].update == update && gMemos[i].fill == call.fill)
            return &gMemos[i];
    if (gMemoCount == kMemos)
        return nullptr;
    Memo &memo = gMemos[gMemoCount++];
    memo = {call.layerKit, update, call.fill};
    memo.off = true;
    memo.backdrops = backdropLayers(update);
    const char *source = call.source;
    size_t bpp = source ? (*reinterpret_cast<const uint64_t *>(source + 0x248) >> 8) & 0xff : 0;   // layer_format: bytes per pixel
    if (!gMemoOn || !gMemoActive || !source || call.data2 || call.rowBytes2 || (bpp != 4 && bpp != 8) || (gMemoNoGlass && memo.backdrops))
        return &memo;
    auto *bounds = reinterpret_cast<const int32_t *>(source + 0x50);   // x, max x, y, max y (inclusive)
    double x0 = bounds[0], x1 = bounds[1] + 1.0, y0 = bounds[2], y1 = bounds[3] + 1.0;
    if (const void *region = *reinterpret_cast<const void *const *>(source + 0x1a8); region && gRegionBounds) {
        CGRect shape = gRegionBounds(region);
        x0 = fmax(x0, floor(shape.origin.x)), x1 = fmin(x1, ceil(shape.origin.x + shape.size.width));
        y0 = fmax(y0, floor(shape.origin.y)), y1 = fmin(y1, ceil(shape.origin.y + shape.size.height));
    }
    double s = call.scale;
    if (x1 <= x0 || y1 <= y0 || s != floor(s) || s < 1)   // the fetch truncates; integer scales map exactly
        return &memo;
    memo.x = lround((x0 - bounds[0]) * s) + call.shiftX;
    memo.w = lround((x1 - x0) * s);
    memo.y = lround((call.flipped ? y0 - bounds[2] : bounds[3] + 1.0 - y1) * s) + call.shiftY;
    memo.h = lround((y1 - y0) * s);
    memo.shiftX = call.shiftX, memo.shiftY = call.shiftY;
    memo.flipped = call.flipped;
    memo.bpp = bpp;
    memo.rowBytes = (memo.w * bpp + 63) & ~size_t(63);
    memo.size = memo.rowBytes * memo.h;
    memo.tileW = std::max(kMemoTile, ((memo.w + kMemoTiles - 1) / kMemoTiles + 63) & ~63L);
    if (memo.h > long(kMemoBand * kMemoBands) || gMemoBytes + memo.size > kMemoBytes || !(memo.pixels = memoAlloc(memo.size)))
        return &memo;
    gMemoBytes += memo.size;
    memo.off = false;
    return &memo;
}

// Text and glyphs in a light window: pixels opaque and dark in all three colours. 4 bytes: 8-bit colour, alpha last; 8 bytes: half
// floats, alpha last (the fill 0xAA reads as negative there and is not counted). b49's Finder window lost its sidebar items and
// toolbar buttons and kept its title and traffic lights: the count of a band falls by the lost text and glyphs, with no screenshot.
static unsigned memoInk(const uint8_t *pixels, size_t rowBytes, long width, long rows, size_t bpp)
{
    unsigned ink = 0;
    for (long row = 0; row < rows; row++) {
        const uint8_t *line = pixels + row * rowBytes;
        if (bpp == 4) {
            for (long i = 0; i < width; i++, line += 4)
                ink += line[3] >= 0xc0 && line[0] < 0x70 && line[1] < 0x70 && line[2] < 0x70;
        } else {
            auto *half = reinterpret_cast<const uint16_t *>(line);
            for (long i = 0; i < width; i++, half += 4)   // 0x3800 = 0.5, 0x3700 = 0.4375
                ink += half[3] >= 0x3a00 && half[3] < 0x8000 && half[0] < 0x3700 && half[1] < 0x3700 && half[2] < 0x3700;
        }
    }
    return ink;
}

// Tiles first to last (inclusive) of a band in one CA render.
static unsigned memoRenderTiles(Memo &memo, unsigned band, unsigned first, unsigned last, const FetchCall &call, void *update)
{
    long top = band * kMemoBand, rows = std::min(kMemoBand, memo.h - top);
    long left = first * memo.tileW, columns = std::min(long(last + 1) * memo.tileW, memo.w) - left;
    uint8_t *pixels = memo.pixels + top * memo.rowBytes + left * memo.bpp;
    for (long row = 0; row < rows; row++)   // what the fetch would render onto (header of 4.)
        memset(pixels + row * memo.rowBytes, memo.fill, columns * memo.bpp);
    long x = memo.x + left, y = memo.flipped ? memo.y + top : memo.y + memo.h - top - rows;
    CGRect rect = {{double(x), double(y)}, {double(columns), double(rows)}};
    gSetUpdateRect(call.renderer, &rect);   // the scale and feature flags stay those this fetch set for the same window
    gSetDestination(call.renderer, pixels, memo.rowBytes, reinterpret_cast<void *>(call.format), nullptr, 0, x, y, int(columns),
                    int(rows));
    uint64_t start = gSpeedLog ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    caRender(call.renderer, update);
    gSpeedMemoRenders.fetch_add(1, std::memory_order_relaxed);
    if (start) {
        gSpeedMemoNs.fetch_add(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start, std::memory_order_relaxed);
        gSpeedMemoPx.fetch_add(uint64_t(rows) * columns, std::memory_order_relaxed);
    }
    return gMemoLog ? memoInk(pixels, memo.rowBytes, columns, rows, memo.bpp) : 0;
}

// Fills the fetch's destination from the memo; false: render as before.
static bool memoServe(const FetchCall &call, void *update)
{
    std::unique_lock<std::mutex> hold(gMemoLock);
    if (!gMemoActive && !gMemoLog)
        return false;
    Memo *memo = memoFind(call, update);
    if (!memo)
        return false;
    memo->fetches++;
    if (memo->off || !gMemoActive)
        return false;
    if (call.width < 1 || call.height < 1 || call.shiftX != memo->shiftX || call.shiftY != memo->shiftY || call.x < memo->x ||
        call.x + call.width > memo->x + memo->w || call.y < memo->y || call.y + call.height > memo->y + memo->h)
        return false;
    long top = memo->flipped ? call.y - memo->y : memo->y + memo->h - call.y - call.height;   // the first row asked, in screen order
    long left = call.x - memo->x;
    unsigned firstBand = unsigned(top / kMemoBand), lastBand = unsigned((top + call.height - 1) / kMemoBand);
    unsigned firstTile = unsigned(left / memo->tileW), lastTile = unsigned((left + call.width - 1) / memo->tileW);
    // The runs of tiles nobody has begun, each in one render; then those other threads render. No thread waits holding a tile.
    for (unsigned band = firstBand; band <= lastBand; band++)
        for (unsigned tile = firstTile; tile <= lastTile; tile++) {
            if (memo->tile[band][tile])
                continue;
            unsigned last = tile;
            while (last < lastTile && !memo->tile[band][last + 1])
                last++;
            for (unsigned i = tile; i <= last; i++)
                memo->tile[band][i] = 1;
            memo->renders++;
            memo->tiles += last - tile + 1;
            hold.unlock();
            unsigned ink = memoRenderTiles(*memo, band, tile, last, call, update);
            hold.lock();
            memo->ink += ink;
            for (unsigned i = tile; i <= last; i++)
                memo->tile[band][i] = 2;
            gMemoDone.notify_all();
            tile = last;
        }
    for (unsigned band = firstBand; band <= lastBand; band++)
        for (unsigned tile = firstTile; tile <= lastTile; tile++)
            while (memo->tile[band][tile] == 1)
                gMemoDone.wait(hold);
    memo->served++;
    memo->narrow += call.width < 64;
    hold.unlock();
    if (gSpeedLog)
        gSpeedServedPx.fetch_add(uint64_t(call.width) * call.height, std::memory_order_relaxed);
    const uint8_t *from = memo->pixels + top * memo->rowBytes + left * memo->bpp;
    for (int row = 0; row < call.height; row++)
        memcpy(static_cast<uint8_t *>(call.data) + row * call.rowBytes, from + row * memo->rowBytes, call.width * memo->bpp);
    return true;
}

// 5. Windows with backdrop layers while displaced (3. above). In a dragged window the plain layers sit at +p and its glass does not:
// b47's Finder, shifted by p, had its traffic lights, title and body in place and none of its sidebar items, toolbar buttons or
// search glyph, in every frame of the drag and after the drop (what a shift by p does to layers that sit unmoved: it puts them out
// of the window). One CA render has one destination offset, so no shift draws both. Such a window is drawn as it was last drawn at
// rest instead: each fetch of it at rest (not dragged, origin4a8 = origin528) is copied into a snapshot of the whole window, in
// update space (no shift), rows in screen order, with per pixel whether it was drawn onto 0 or onto 0xAA (blitFill: a fetch draws
// onto what layer_blit_entry left there, and the glass captures it); while the window is displaced (dragged, or in the 2 s after
// the drop), a fetch whose rect the snapshot holds drawn onto the same fill is copied from it, unshifted, and CA does not render.
// A rect the snapshot does not hold is rendered as 3. decides (shifted while dragged). What the window draws meanwhile shows when
// it is drawn at rest again (the settle, 3.). At most kSnaps windows and 64 MB; a snapshot used in the last 2 s is kept.
//   /var/db/AVFSoftMetal.nodragfreeze: no snapshots (b47: windows with backdrop layers are shifted like the others).
//   /var/db/AVFSoftMetal.dragglassnoshift: windows with backdrop layers are never shifted. With nodragfreeze every fetch of a
//     dragged Finder is rendered where CA puts it: its glass in place and the rest at +p, if the reading above is right.
//   /var/db/AVFSoftMetal.snapanyfill: a fetch is drawn from the snapshot whatever fill its pixels were drawn onto (if draglog's
//     "missing" is high because the walk entries of a drag do not match those at rest).
//
// A snapshot is taken at one count of the update's backdrop layers, and a fetch at rest is not kept in it while the count differs
// (b49: Finder's window had 3 at rest, complete; the click before the drag made it 11 (#226), and that composite's render, already
// without the sidebar items and toolbar buttons, was kept and then drawn through the drag). The new count is taken only once it has
// held for kSnapRekeyNs over fetches at rest, with no fetch drawn from the snapshot in between; until then the snapshot keeps
// what it had. A snapshot is drawn from whatever the count when it is drawn (draglog shows both).
static constexpr unsigned kSnaps = 8;
static constexpr size_t kSnapBytes = 64u << 20;
static constexpr uint64_t kSnapKeepNs = 2000000000;
static constexpr uint64_t kSnapRekeyNs = 2000000000;
static bool gDragFreeze;   // snapshots asked for (not nodragfreeze); gSnapOn once the render wrapper is in place
static bool gSnapAnyFill;

struct Snapshot {
    const char *window;
    uint32_t wid;
    long w, h;                // the window in device pixels: the source's bounds times the scale
    size_t bpp, rowBytes, words;   // words: of a coverage row
    long format;              // the fetches' destination format
    float scale;
    bool flipped;
    uint8_t *pixels;          // rows in screen order, top first
    uint64_t *cover[2];       // a bit per pixel: held, drawn onto 0 ([0]) or onto 0xAA ([1])
    size_t bytes;
    uint64_t usedNs;
    uint32_t backdrops;       // the count it was taken at
    uint32_t otherBackdrops;  // another count seen at rest since otherNs (0 with otherNs 0: none)
    uint64_t otherNs;
};
static Snapshot gSnaps[kSnaps];
static std::mutex gSnapLock;
static size_t gSnapBytes;

static bool snapGeometry(const char *source, float scale, long *w, long *h, size_t *bpp)
{
    if (!source || scale != floorf(scale) || scale < 1)   // integer scales map exactly (as the memo)
        return false;
    auto *bounds = reinterpret_cast<const int32_t *>(source + 0x50);   // x, max x, y, max y (inclusive)
    *w = lround((bounds[1] - bounds[0] + 1.0) * scale), *h = lround((bounds[3] - bounds[2] + 1.0) * scale);
    *bpp = (*reinterpret_cast<const uint64_t *>(source + 0x248) >> 8) & 0xff;
    return (*bpp == 4 || *bpp == 8) && *w > 0 && *h > 0 && *w <= 16384 && *h <= 16384;
}

static void snapFree(Snapshot &snap)   // under gSnapLock
{
    free(snap.pixels);
    free(snap.cover[0]);
    gSnapBytes -= snap.bytes;
    snap = {};
}

// The window's snapshot of this geometry; with create, a new one (or the old one cleared) if there is none.
static Snapshot *snapGet(const char *window, long w, long h, size_t bpp, float scale, bool flipped, bool create)   // under gSnapLock
{
    uint32_t wid = *reinterpret_cast<const uint32_t *>(window);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    Snapshot *found = nullptr, *spare = nullptr;
    for (auto &snap : gSnaps) {
        if (snap.pixels && snap.window == window && snap.wid == wid) {
            found = &snap;
            break;
        }
        if (!snap.pixels) {   // an empty slot first, else the one used longest ago, if not in the last 2 s
            if (!spare || spare->pixels)
                spare = &snap;
        } else if (now - snap.usedNs > kSnapKeepNs && (!spare || (spare->pixels && snap.usedNs < spare->usedNs)))
            spare = &snap;
    }
    if (found && found->w == w && found->h == h && found->bpp == bpp && found->scale == scale && found->flipped == flipped) {
        found->usedNs = now;
        return found;
    }
    if (!create)
        return nullptr;
    if (found)
        snapFree(*found), spare = found;
    if (!spare)
        return nullptr;
    if (spare->pixels)
        snapFree(*spare);
    size_t rowBytes = w * bpp, words = (w + 63) / 64, bytes = rowBytes * h + 2 * words * 8 * h;
    if (gSnapBytes + bytes > kSnapBytes)
        return nullptr;
    auto *pixels = static_cast<uint8_t *>(malloc(rowBytes * h));
    auto *cover = static_cast<uint64_t *>(calloc(2 * words * h, 8));
    if (!pixels || !cover) {
        free(pixels), free(cover);
        return nullptr;
    }
    *spare = {window, wid, w, h, bpp, rowBytes, words, 0, scale, flipped, pixels, {cover, cover + words * h}, bytes, now, 0, 0, 0};
    gSnapBytes += bytes;
    return spare;
}

// The rows of an update-space rect in the snapshot (screen order): false if it does not lie inside.
static bool snapPlace(const Snapshot &snap, long x, long y, long width, long height, long *top)
{
    *top = snap.flipped ? y : snap.h - y - height;
    return x >= 0 && width > 0 && height > 0 && x + width <= snap.w && *top >= 0 && *top + height <= snap.h;
}

static void coverSet(uint64_t *row, long x, long n, bool on)
{
    for (long i = x, end = x + n; i < end;) {
        long bit = i & 63, count = std::min<long>(64 - bit, end - i);
        uint64_t mask = (count == 64 ? ~0ull : (1ull << count) - 1) << bit;
        row[i >> 6] = on ? row[i >> 6] | mask : row[i >> 6] & ~mask;
        i += count;
    }
}

static bool coverAll(const uint64_t *row, long x, long n)
{
    for (long i = x, end = x + n; i < end;) {
        long bit = i & 63, count = std::min<long>(64 - bit, end - i);
        uint64_t mask = (count == 64 ? ~0ull : (1ull << count) - 1) << bit;
        if ((row[i >> 6] & mask) != mask)
            return false;
        i += count;
    }
    return true;
}

static bool snapHeld(const Snapshot &snap, long x, long top, long width, long height, int fill)   // under gSnapLock
{
    const uint64_t *plane = snap.cover[fill != 0], *other = snap.cover[fill == 0];
    for (long row = top; row < top + height; row++)
        if (!coverAll(plane + row * snap.words, x, width)) {
            if (!gSnapAnyFill)
                return false;
            for (long i = x; i < x + width; i++)   // each pixel drawn onto one fill or the other
                if (!((plane[row * snap.words + (i >> 6)] | other[row * snap.words + (i >> 6)]) >> (i & 63) & 1))
                    return false;
        }
    return true;
}

// Whether the window's snapshot holds this fetch's rect (update space, unshifted) drawn onto its fill.
static bool snapHolds(const char *window, const char *source, const CGRect &rect, int fill, float scale, bool flipped)
{
    long w, h, top;
    size_t bpp;
    if (!snapGeometry(source, scale, &w, &h, &bpp))
        return false;
    std::lock_guard<std::mutex> hold(gSnapLock);
    Snapshot *snap = snapGet(window, w, h, bpp, scale, flipped, false);
    long x = lround(rect.origin.x), y = lround(rect.origin.y), width = lround(rect.size.width), height = lround(rect.size.height);
    return snap && snapPlace(*snap, x, y, width, height, &top) && snapHeld(*snap, x, top, width, height, fill);
}

// A fetch of the window at rest: its rows into the snapshot.
static void snapKeep(const FetchCall &call)
{
    long w, h, top;
    size_t bpp;
    const char *window = *reinterpret_cast<char *const *>(call.layerKit);
    if (call.data2 || call.rowBytes2 || call.shiftX || call.shiftY || !window || !snapGeometry(call.source, call.scale, &w, &h, &bpp))
        return;
    std::lock_guard<std::mutex> hold(gSnapLock);
    Snapshot *snap = snapGet(window, w, h, bpp, call.scale, call.flipped, false);
    bool fresh = !snap;
    if (fresh && !(snap = snapGet(window, w, h, bpp, call.scale, call.flipped, true)))
        return;
    if (fresh)
        snap->backdrops = call.backdrops;
    if (call.backdrops != snap->backdrops) {   // not kept until the new count has held (header of 5.)
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        bool first = !snap->otherNs || snap->otherBackdrops != call.backdrops;
        if (first)
            snap->otherBackdrops = call.backdrops, snap->otherNs = now;
        if (gDragLog && first)
            fprintf(stderr, "AVFSoftMetal: %s: snapshot of window %u: backdrops %u, not kept (taken at %u)\n", getprogname(), snap->wid,
                    call.backdrops, snap->backdrops);
        if (now - snap->otherNs < kSnapRekeyNs) {
            if (call.index >= 0)
                ++gSnapRefused[call.index], gSnapTaken[call.index] = snap->backdrops + 1;
            return;
        }
        if (gDragLog)
            fprintf(stderr, "AVFSoftMetal: %s: snapshot of window %u: backdrops %u for %.1f s at rest, kept from now (taken at %u)\n",
                    getprogname(), snap->wid, call.backdrops, (now - snap->otherNs) / 1e9, snap->backdrops);
        snap->backdrops = call.backdrops;
    }
    snap->otherNs = 0, snap->otherBackdrops = 0;
    if (call.index >= 0)
        gSnapTaken[call.index] = snap->backdrops + 1;
    if (!snapPlace(*snap, call.x, call.y, call.width, call.height, &top))
        return;
    if (snap->format != call.format) {   // another format: what it holds is of no use
        memset(snap->cover[0], 0, 2 * snap->words * 8 * snap->h);
        snap->format = call.format;
    }
    for (long row = 0; row < call.height; row++) {
        memcpy(snap->pixels + (top + row) * snap->rowBytes + call.x * bpp, static_cast<const uint8_t *>(call.data) + row * call.rowBytes,
               call.width * bpp);
        coverSet(snap->cover[call.fill != 0] + (top + row) * snap->words, call.x, call.width, true);
        coverSet(snap->cover[call.fill == 0] + (top + row) * snap->words, call.x, call.width, false);
    }
}

// A fetch of the window displaced: its rows from the snapshot; false if it no longer holds them.
static bool snapDraw(const FetchCall &call)
{
    long w, h, top;
    size_t bpp;
    const char *window = *reinterpret_cast<char *const *>(call.layerKit);
    if (call.data2 || call.rowBytes2 || call.shiftX || call.shiftY || !window || !snapGeometry(call.source, call.scale, &w, &h, &bpp))
        return false;
    std::lock_guard<std::mutex> hold(gSnapLock);
    Snapshot *snap = snapGet(window, w, h, bpp, call.scale, call.flipped, false);
    if (!snap || snap->format != call.format || !snapPlace(*snap, call.x, call.y, call.width, call.height, &top) ||
        !snapHeld(*snap, call.x, top, call.width, call.height, call.fill))
        return false;
    snap->otherNs = 0, snap->otherBackdrops = 0;   // a count seen before the drag must hold again after it
    if (call.index >= 0)
        gSnapTaken[call.index] = snap->backdrops + 1;
    for (long row = 0; row < call.height; row++)
        memcpy(static_cast<uint8_t *>(call.data) + row * call.rowBytes, snap->pixels + (top + row) * snap->rowBytes + call.x * bpp,
               call.width * bpp);
    return true;
}

// 6. Glass over what lies beneath it (avf/docs/reports/glass-parity-summary.md). On the CPU path a window's CA tree is rendered on
// its own: layer_blit_entry fetches each layer of a tile into its own rows of its scratch (0xAA, or zero for a format with alpha:
// header of 4.), and only then blends them, in one call of _layer_blit_byte, which starts from a constant (opaque black for an
// opaque destination), not from the framebuffer. So a backdrop layer (glass) captures 0 or 0xAA and never the windows below it:
// glass that takes its look from what is behind it (the Dock's platter, Control Center, the menu bar) comes out clear or flat.
// The Metal path renders the windows one after another into the framebuffer (CARenderOGLSetDestinationOffset), so its backdrops
// see what is already there. backdropfill gives the CPU path the same, for each top-level window whose update has backdrop layers
// and that the composite redraws (its walk shape not empty), at most gGlassWindows, the bottom one first:
//   - the layers below it (the list from its next entry; the list is top first) are composited first, by CompositeLayersToDestination
//     itself, into a surface of the framebuffer's size kept for that window: the destination's surface (kDestinationSurface) is
//     swapped for the call, and the function locks it and takes its base and row bytes itself. Only what the composite redraws is
//     drawn there; the rest is what was below the window in earlier composites (a new surface starts as a copy of the framebuffer).
//     No entry of the list is changed. A glass window lower down is drawn in that pass from its own render (below);
//   - the window's first fetch then renders its whole redrawn part (the walk bounds within the source's bounds, plus a margin for
//     the blur, within the framebuffer) in one CA render, onto those pixels of its surface (made opaque), and every fetch of the
//     window in the composite copies its rows from there. The result is opaque, so the blend that follows puts it in place as it
//     is: the window drawn over what lies below it where it draws, and what lies below it where it does not, which is what the
//     blend made there.
// Re-rendering: SkyLight redraws a window wherever anything beneath it changed (the blend needs every layer of a pixel it redraws,
// so the layers below are in the walk too); glass within the margin of a change outside the region redrawn keeps its old blur until
// the window is redrawn there. Cost: the layers below each glass window are blended twice where the composite redraws (with the memo
// on, their CA renders are shared), and the window is rendered once per composite, by one thread. Only a framebuffer of 'BGRA',
// scale 1, and unshifted fetches of 4 bytes per pixel; anything else goes to CA as before. A window kept in its snapshot (5.) is kept
// with what was below it.
// CA's clear. CA::OGL::Renderer::render fills the update's shape with 0, blending off, before render_layers when feature flag
// kFeatureClear (0x400) is set, in the global flags or in those CARenderOGLSetFeatureFlags set. The CPU fetch passes the window's
// flags (| 0x80), the Metal path bit 0 alone. So on the CPU path a render starts from transparent black wherever CA draws, whatever
// lies under it: gp1's probes found every redrawn pixel the same over black and over white, and gp2's fill below survived only
// where CA did not draw (Control Center's module platters and the Dock's stayed clear). backdropfill renders its glass windows with
// the flags less 0x400, onto the fill below, as the Metal path renders onto the framebuffer.
// Correction: the render takes the flags again at its start (Renderer::render calls Context::prepare_context, which combines the
// global feature flags with those CARenderOGLSetFeatureFlags kept), and gp3's windows have no 0x400 in their own flags (0 or
// 0x800000, | 0x80), so taking it out of them changed nothing: what rewrote every probed pixel comes from the global flags or from
// elsewhere. backdropfill now also takes 0x400 out of the global flags (CARenderSetGlobalFeatureFlags) for its renders and the
// probe's when they carry it, and puts them back after. The global is the process's: a fetch of another window that starts
// meanwhile renders without the clear too (onto its scratch, which is zero for a format with alpha: what the clear writes). The
// install line gives the global flags.
// WindowServer-aware backdrops: the Dock's platter, the banner's and Calculator's are backdrop layers marked windowServerAware
// (CARenderUpdateGetWindowServerAwareBackdropCount counts them). CA captures a backdrop only when its state was invalidated for
// this update (capture_backdrop), and Update::invalidate_backdrops reaches a windowServerAware one only when asked to by
// CARenderUpdateInvalidateBackdrops. SkyLight calls that on its Metal path alone (___MetalCompositeLayer_block_invoke: the update
// and the window's draw region in the update's space), just before CARenderUpdateAddedAllContexts, which adds the invalidated
// backdrops to the update's shape. The CPU path calls AddedAllContexts too (layer_tile_traverse, inside
// CompositeLayersToDestination) but never invalidates, so those backdrops are never captured and draw nothing: no platter and no
// tint, CA_COLOR_BACKDROPS or not. backdropfill can invalidate them for each glass window it takes, before the composite (so before
// AddedAllContexts), over the rect it renders, in the update's space. A window with them that backdropfill does not take (more
// than gGlassWindows, not redrawn) is left as before.
// What a backdrop captures. gp6 invalidated them, and nothing came of it but the loss of Control Center's vibrant glyphs; the
// global flags carry no clear (0). CA captures a backdrop from the surface it renders into, and on the CPU path that is never the
// destination: CA::OGL::Renderer::render renders an update with backdrop layers into an intermediate surface of its own when the
// context has no current surface, which a context with a memory destination never has: CARenderSoftwareSetDestination only
// stores the rows (SWContext::set_destination), and only Context::push_surface sets the current surface. That surface
// ("ImageRenderPreparedLayers") starts as zero, the layers are rendered into it, and emit_combine puts it onto the destination,
// replacing what was there: gp6's probes found the Dock's whole window, the banner's and Control Center's redrawn parts zeroed,
// over black and over white alike. So every backdrop, CA's own (Control Center's platter: a flat grey over sharp windows in gp3)
// and WindowServer-aware, captures this window's own layers over transparent black, and never the fill below; invalidated, the
// WindowServer-aware ones capture that nothing, and the vibrant glyphs drawn from them come out as nothing. The Metal path pushes
// its destination texture as the current surface (MetalContext::set_destination_textures calls Context::push_surface), so it
// renders onto the framebuffer and its backdrops capture the windows below.
// backdropsurface gives the CPU path the same: around the glass window's render (and the probe's), a surface of the SW context
// over the very rows rendered into, which hold the fill below, is made current (SWContext::create_surface_from_data,
// Context::track_surface, Context::push_surface; then pop_surface and release_surface, which frees the surface but not the rows,
// which a surface made from data does not own). The render then draws onto the fill and its backdrops capture it, blur and tint it
// as on the Metal path. The surface has the rows the way SWContext::set_destination lays them out (the last row first, rows going
// up, unless feature flag 0x1). Non-exported functions of macOS 27.2's QuartzCore, called at their addresses (plus the shared
// cache's slide) after their code is checked at install, and only for a context whose vtable has SWContext::set_destination in
// CARenderSoftwareSetDestination's slot (kSetDestinationSlot) and no current surface; anything else renders as before. With it,
// the WindowServer-aware backdrops of a glass window of 4 bytes a pixel (one glassRender can put onto its fill) are invalidated;
// any other is left alone, so that it never captures CA's zeroed surface.
//   /var/db/AVFSoftMetal.backdropsurface: on (with backdropfill); it also invalidates the WindowServer-aware backdrops.
//   /var/db/AVFSoftMetal.nowsbackdrops: with backdropsurface, leave WindowServer-aware backdrops as SkyLight's CPU path does.
//   /var/db/AVFSoftMetal.wsbackdrops: without backdropsurface, invalidate them anyway (gp6: it costs Control Center its glyphs).
// Correction: gp3 to gp8 ran with CADisableBackdrops set in the guest's global defaults (+[CABackdropLayer initialize] reads it,
// and the layer then commits itself as not enabled), so no backdrop was drawn at all, and nothing above was ever tested. With
// backdrops enabled (gp9), every one of them is an opaque 50% grey on the CPU path, whatever lies below: CA's software renderer
// does not capture backdrops. CA::OGL::render_background asks the context Context::sw_renderer_p (a virtual method); SWContext's
// answers 1, and for a backdrop layer (subclass type 3) render_background then draws render_solid_background with
// (0.5, 0.5, 0.5, 1.0) instead of the backdrop visitor (render_subclass's visit_subclass(BackdropLayer), which every other renderer
// takes). capture_backdrop returns early on the same answer. The visitor captures in place: it pushes a surface of its own
// ("ImageRenderBackdrop"), copies into it the chain of surfaces under it (capture_in_place_backdrop, collect_surfaces: at most 8,
// those marked as drawn into), draws the layer's colour and runs its filters (blur, colour matrix) on it; vibrancy already does the
// same on the CPU path (render_vibrant_color_matrix calls capture_in_place_backdrop), which is why Control Center's glyphs draw.
// cabackdrops points SWContext's sw_renderer_p vtable slot (kSWRendererPSlot; QuartzCore's __AUTH_CONST, copied on write, as
// CompositorSW's above) at avfSWRendererP, which answers 0 only to render_background, and only for a backdrop layer it would paint
// grey (the same checks as its software branch), and 1 to everything else. The chain those backdrops copy is CA's intermediate
// surface (above: this window's own layers over transparent black), which is right for a backdrop inside a window (a toolbar over
// its document); for one that shows what lies behind the window (Control Center, a menu), backdropsurface puts the fill into it
// (with cabackdrops also marked as drawn into, which the capture requires: glassRenderOnto).
//   /var/db/AVFSoftMetal.cabackdrops: on (any process start of WindowServer; needs no other flag, best with backdropfill and
//     backdropsurface).
// What the visitor draws. gp11: the grey gone, every backdrop drew nothing. The visitor copies in place only for a layer that
// allows it on a context that says so (Context::get(kPropertyInPlace), another virtual method), and SWContext::get says no.
// Otherwise it draws the copy kept for this context in the backdrop group, which only capture_backdrop makes, and that returns
// early on the CPU path (above): nothing. cainplace points SWContext's get slot at avfSWGet, which answers "in place" with 1 to
// that visitor and to prepare_layer_image's (which then sets the renderer's in-place flag) and passes every other question to
// SWContext::get. The visitor then makes its "ImageRenderBackdrop" surface, copies in place, draws the layer's colour and runs its
// filters. CA's gaussian blur has a CPU version (SWContext::blur_surface calls gaussian_blur); Liquid Glass
// (GlassBackgroundFilter::render) ends in two context methods nothing else calls, which SWContext may not have.
// ownblur blurs the fill under each backdrop layer CARenderUpdateGetAllBackdropLayerInfo reports, before CA renders the glass
// window. Each of its entries gives the backdrop's bounds and region of interest (CGRects in the update's space), its radius and
// the radius's maximum, and flags (what they are: below); SkyLight builds CGXWindow::BackdropInfo from the same entries. A box blur
// at a quarter scale, three passes (about a gaussian of the entry's radius), more saturation, a light tint and a thin light rim,
// in the rect with rounded corners.
// CA then draws the window over it, so it shows only where the window is transparent over the backdrop: the platters of the Dock
// and the banners (windowServerAware: CA never draws those on the CPU path), of Control Center and of menus. Under a toolbar the
// window's own content covers it. The look follows Apple's published description of Liquid Glass, not Apple code.
//   /var/db/AVFSoftMetal.cainplace: with cabackdrops, CA's in-place backdrops (its own blur and tint) on the CPU path.
//   /var/db/AVFSoftMetal.ownblur: on (with backdropfill); numbers in it, optional: corner radius (default 24), tint (0.18 of
//     white), saturation (1.25).
//   /var/db/AVFSoftMetal.ownblurflip: the entries' y the other way up (if glasslog's own blur lines put them off their platters).
// Which entries, and where. gp13: own blur made the Dock's and Control Center's platters glass, drew a second, larger one behind
// Control Center's, and cost Finder 21 to 69 ms a composite. An entry's flags are four bits: 1 a windowServerAware layer, the
// first of its backdrop group (a later one of the group is merged into it, and counted); 2 over an earlier entry, and then its
// bounds grow by the largest radius of those, in the update's space; 4 a blur filter (gaussianBlur, atom 0x124, or 0x307) with
// inputNormalizeEdges set; 8 a glass filter (0x63, 0xd1, glassBackground 0x127 or glassForeground 0x128; the names are inferred
// from the order of this Mac's QuartzCore atoms). A windowServerAware layer with no filter of those makes an entry of flags alone:
// its bounds are not written (the array is zeroed). The bounds are the layer's rect (or its backdrop rect, when that is not empty)
// grown by its capture margin before they are mapped (BackdropLayer::get_backdrop_bounds): the banner's 464x178 entry is a
// platter of about 348x62 and a margin of 58 (its icon and text sit centred in that).
// ownblur now draws the platter: the layer's rect, at the entry's scale, about the entry's centre (the margin and flag 2's growth
// are even about it); the rect and margin come from the update's backdrop list, walked as CARenderUpdateGetAllBackdropLayerInfo
// walks it (each node's layer, its BackdropLayer and filters, its group), checked at install. A windowServerAware layer whose group
// has an entry already, of any flags, is merged into it: its bounds join the entry's (the union, bounds and roi) and its flags do
// not (gp13's Dock: two windowServerAware layers, one entry, its bounds changing). So the platter is the bounds, as the first own
// blur drew it, when the layer's rect does not explain them (its two sides give two scales, or grew by different amounts or by
// more than the entry's largest radius), and an entry is in-window only with flag 1 clear and nothing merged in. It leaves alone
// an in-window entry (a toolbar's: it shows the window's own layers, which the fill does not hold), a blur that a later glass entry
// over it lies within (Control Center's entry 0, flags 0x5: a gaussian blur under the platter, 34 wider each side and lower), and
// one the window covers: after the render up to 256 points of each platter are compared with what lay there before it; fewer than
// 5% untouched and a slope of luma (after against before, where before varies) under 0.25 is covered; twice in a row, and the
// entry is left, but still measured over the sharp fill, and blurred again once the window shows it (Finder and Calculator: opaque
// over every entry).
//   /var/db/AVFSoftMetal.ownblurall: every entry at its bounds, as the first own blur drew them.
// What draws the flat white and black. gp13's probes found Finder, TextEdit and Calculator opaque over every backdrop. gp11c's
// grey backdrops showed in TextEdit's toolbar (28095 grey pixels: its 586x48) and in Finder (14861, 39675), so their backdrop
// layers lie over the white, which on the Metal path their captures cover (the visitor's cached path draws them); Calculator's
// did not (9), so its black lies over its backdrops. CA captures in capture_backdrop (render_layers calls it for each backdrop
// layer), which returns early on the CPU path (it asks sw_renderer_p too). cacapture answers 0 there too: CA captures from the
// surface it renders into (with backdropsurface the fill and the layers drawn so far), runs the backdrop's filters, and the
// visitor draws the capture in the layer's place. Code of CA's never run on the CPU path:
// Context::capture_backdrop_surface_compute answers 0 on it, and an assert sits in capture_backdrop.
//   /var/db/AVFSoftMetal.cacapture: with cabackdrops, capture_backdrop runs on the CPU path. Best without nowsbackdrops (the
//     windowServerAware backdrops of a glass window are then invalidated, so captured) and without glassprobe (its renders over
//     black and white would leave their captures in CA's backdrop state).
// Logging and timing. gp15's own blur times were glasslog's own: the guest console takes about 5 to 10 ms for each line (and
// breaks a line after 200 bytes), and a window's entries were printed on most composites (the 5-second limit took the oldest slot
// even when the window had one). Now a window's entries are printed when they change (bounds or flags), at most once a second, and
// every 30 s, in two lines each; the own blur time leaves the log out and splits into walk (the backdrop info and list, the
// platters), blur (with the cache) and measure (the points before the render and after it), with the log's time beside it; the
// render's into the fill copy and CA's render; each glass window's composite line gives the time of day (UTC, to the
// millisecond) to line up with snapshots. A crash prints the shared cache's slide, and a frame outside every image (dladdr finds
// none) with its unslid address.
// Built-in defaults, the animation watch and the render sampler. The VM default is built in: backdropfill, cabackdrops,
// backdropsurface and ownblur are on without their files (numbers in a file still apply), and the WindowServer-aware backdrops are
// left alone, as nowsbackdrops did; a file no<flag> turns one of the four off, wsbackdrops invalidates those backdrops (with or
// without backdropsurface), and nodefaults brings back the earlier rule (each flag needs its file). The animation watch
// (glasslog, or animwatch alone): each fetch's update gives CA's next time (CARenderUpdateGetNextTime: when an animation in it
// wants its next frame; SkyLight reads it in WSCAWindowBacking::BeginUpdate, WSCALayerBacking::ResolveUpdate fits it to the
// display's VBLs, and finalize_coreanimation schedules autonomous_update_callback for the earliest, which calls
// CGXScheduleUpdateDisplay). A glass window's composite line gives it, and if no composite comes in the 150 ms after the earliest
// one, one line says so (at most every 2 s). rendersample: a thread samples each thread inside a CA render (the fetch's, the
// memo's, backdropfill's and the probe's) every 2 ms once the render is 10 ms old, and a render that took at least the file's
// number of ms (default 100) prints where its samples were, shared cache addresses unslid. The sampler suspends the sampled
// thread for each sample (thread_get_state, then the frame records read in place), and takes no lock and allocates nothing
// meanwhile.
//   /var/db/AVFSoftMetal.nodefaults: no built-in default; each flag needs its file, as before the defaults.
//   /var/db/AVFSoftMetal.nobackdropfill, nocabackdrops, nobackdropsurface, noownblur, nosdftiles, nocapool: that default off.
//   /var/db/AVFSoftMetal.animwatch: the animation watch without glasslog.
//   /var/db/AVFSoftMetal.rendersample: the render sampler; a number in it is the threshold in ms (default 100, at least 20).
// SDF tiles. Control Center's modules are each a Liquid Glass tile on the GPU: CA::Render::SDFElementLayers (subclass type 0x32)
// below the glass backdrop layer, whose glass filter (0x127) takes its shape from them (CA::OGL::accumulate_sdf_element_bounds,
// from prepare_layers_roi); the backdrop info gives only their union, which own blur draws as one platter. With sdftiles, a glass
// entry's backdrop layers (its own and those merged into it) have their sublayers walked as CA's element count does
// (count_sdf_element_layers: a hidden layer or one of no opacity is left with what it holds; an element is not entered), each
// layer mapped into its parent as compute_frame_transform does (position, anchor point, transform, the parent's sublayer
// transform about its anchor, the flips, the bounds' origin), and the backdrop layer into the update's space up its layer nodes
// as LayerNode::MapGeometry::map does. With no element below them, an SDFLayer (type 0x33) holding a backdrop layer (its layer
// node's parent, or that one's) is walked instead. Each element in shape mode, union operation and axis-aligned is one tile: its
// bounds as mapped, its corner radius (or its corner radii, when the same) scaled. A subtraction element, a hidden one and an
// empty one are left out; an element in contents mode (its shape an image), a rotated or projected one, uneven or masked corners,
// or more than 48 tiles keep the union platter, as does a walk that finds no element. Tiles are lighter than platters (tint, blur
// and rim from the file), their glass all computed from what lies below before any is drawn, and kept in a cache of their own
// (32). The walk is not cached: commits change render layers in place.
//   /var/db/AVFSoftMetal.sdftiles: SDF tiles; numbers in it: tint, blur radius, rim (default 0.08 8 0.5). A built-in default since
//   gp28: nosdftiles (or nodefaults) turns it off.
// Control Center's container. gp22o drew a frosted platter at entry 0's bounds behind the tiles, where the GPU shows the wallpaper
// sharp. Entry 0 is a gaussian blur (flags 0x5) whose radius reads 8.4 while Control Center opens and 0 at rest. While it opens,
// entry 1's glass platter springs 4 pixels past entry 0's top (954,22 332x508 over 928,26 384x546), so it was not within entry 0,
// and own blur drew entry 0 with its tint (composites #67 to #75). Own blur would also draw a radius under 1 at 24. Now a blur
// entry is under glass when at least 90% of a later glass entry's platter lies in its bounds. A blur entry without a glass filter
// whose radius and maximum are both under 1 is left ("radius 0"), because CA's blur of 0 leaves the backdrop as it is; the
// composite's own blur line counts it with "under glass".
// layerlog: what a glass window's layers carry. In gp22o Control Center drew the subtitles but not "Wi-Fi", "Bluetooth", "AirDrop"
// or "Focus". The log covers a window whose glass entry is drawn as 3 tiles or more (Control Center). It runs on the window's
// first composite, then at most every 2 s, up to 8 times a window. Each run walks the layer tree from the root above the entry's
// layer node, up to 512 layers and depth 16, hidden ones included. Each layer that has any of the following prints one line, up
// to 60 lines: contents, a compositing filter, filters, background filters, hidden set, or no opacity. The line gives its order,
// its depth, its rect on screen, its opacity (of 255), hidden, its subclass type, its contents type, and the type atoms of each
// filter (0x124 gaussianBlur, 0x127 and 0x128 glassBackground and glassForeground).
//   /var/db/AVFSoftMetal.layerlog: on.
// The fill below: the rect is first copied from the framebuffer (carried: the screen as it is, which the Metal path's destination
// holds outside the update), then the layers below are drawn over it where the composite redraws (the pass above), or, for a window
// with nothing below it in the list (the composite left the layers below out: opaque there, or the bottom one), the redrawn part
// is filled with opaque black, the blend's start. Glass and luma-adaptive symbols outside the redrawn part read the screen, not a
// copy kept from an earlier composite.
//   /var/db/AVFSoftMetal.backdropfill: on; a number in it is the margin in pixels (default 32, at most 128).
//   /var/db/AVFSoftMetal.backdropclear: render the glass windows with the window's flags as they are (CA's clear kept: gp2).
//   /var/db/AVFSoftMetal.backdropfillauto: also fill windows without backdrop layers whose pixels glassprobe found drawn over what
//     lies around them below (blurred or refracted: a background filter, CA::OGL::GlassBackgroundFilter, by our reading, for glass
//     that is not a backdrop layer), until a probe of the window finds none. Turns on the probe of the windows without backdrop
//     layers.
//   /var/db/AVFSoftMetal.backdropfillswap: swap red and blue from the framebuffer into the fetch's format.
//   /var/db/AVFSoftMetal.substitute: give CA's CPU renderer the backdrop substitute colour of the Metal path (SkyLight's Metal
//     path calls CARenderOGLSetBackdropSubstituteColor(r, 0.75, 0.75, 0.75, 1.0)), or "r g b a" from the file, before each fetch.
//     capture_backdrop fills with it the part of a backdrop it has no pixels for; SkyLight's CPU path never sets it.
//   /var/db/AVFSoftMetal.glasslog: a line per glass window per composite (backdrop layers or "probed", rect, the times of the pass
//     below and of the render, fetches served and left to CA, the fetch format, the window's flags and whether CA's clear was
//     kept), and the framebuffer's rect once; 20 lines a second.
//   /var/db/AVFSoftMetal.glassprobe: at most every 5 s per window with backdrop layers, the part of it a composite redraws (64x64 to
//     1280x800) is rendered three times more without CA's clear (as backdropfill renders: 0x400 out of the window's flags and of the
//     global flags, WindowServer-aware backdrops invalidated before each render), onto opaque black, opaque white and a checkerboard
//     of the two (8-pixel squares), and its pixels counted: zeroed (0 over black and over white: written as transparent black, by a
//     clear or a copy, so what lay under it is lost and glass cannot show there), not drawn (each fill kept), opaque (the same over
//     black and white, not 0), translucent (over the checkerboard as over the fill under it: drawn over the pixel below alone), and
//     glass (otherwise: drawn over what lies around it below, a blur or refraction), with the bounds of each, in screen pixels. For
//     a window backdropfill renders, the probe runs after that render, in the same fetch: what its renders leave in CA's backdrop
//     state (captures over black and white) comes after the render the window is drawn from.
//   /var/db/AVFSoftMetal.glassprobeall: the probe for every window the fetch renders, with backdrop layers or not (finds the windows
//     whose glass is not a backdrop layer). A probe of a window with backdrop layers renders them onto black and white, and their
//     luma (update_backdrop_luma, sampled at most every 1/4 s and kept) may follow for a moment: luma-adaptive symbols can flicker
//     every 5 s while it runs; windows without backdrop layers keep no luma.
//   /var/db/AVFSoftMetal.glasslist: the display composite's list of layers, top first, when it differs from the last 8 logged (at
//     most 2 lists a second): per entry its type, bounds, redrawn rect (walk shape), and for a window the fetch renders its ID,
//     backdrop layers (and WindowServer-aware ones), flags, the background blur radius the window asked for and whether
//     backdropfill takes it; a group's (type 0x1e) entries follow it, indented; "legacy blur" is the radius SkyLight's
//     process_legacy_blur put on an entry, which only the Metal path draws (_MetalCompositeLayer; CompositorSW never reads it,
//     Compositor::prepare_layers only insets the occluding shape by it). To find which window is which (the Dock, the banner) and
//     which glass is not CA's.
// Control Center's slow composites (avf/docs/reports/gp32-faults.md). With Control Center open, gp28 and gp32 had composites of 1.9
// to 16 s, one to five in a row; in gp32 their CA fetches took 2 to 11 ms and about 100 to 470 page faults each on average, against
// 0.02 ms and 2 faults in the composites around them. By this reading (the speed lines name no window) the composite then had five
// glass windows (Control Center, the menu bar, the Dock, Safari and Finder), backdropfill took four of them, top first, and the
// fifth went to CA fetch by fetch: memo leaves a window with backdrop layers to CA, and each fetch (a run of rows) renders the
// window's update again, its backdrops' capture, blur and glass with it, in the nested pass of each glass window over it and in the
// main pass. gp32 C (nosdftiles) had none because its Safari had crashed during the drag (AMFI denied it a core dump at 21:10:40),
// which left four; sdftiles changes only the pixels of own blur's fill.
// The faults are CA's own: CA::Render::aligned_malloc, where every software surface's pixels come from, maps fresh memory each time
// (mmap of the size rounded to the page, read and write, private and anonymous, tagged VM_MAKE_TAG(51)), and aligned_free and
// aligned_release (an image's data provider) unmap it, so every surface a render makes is zero-filled page by page (16 KB pages)
// and unmapped after.
// Now backdropfill takes up to 8 glass windows, and capool keeps those buffers: the GOT slots QuartzCore reaches mmap and munmap
// through (the stubs of the calls above) point at avfPoolMmap and avfPoolMunmap. avfPoolMmap takes aligned_malloc's call alone
// (its return address and those arguments) and gives a block of the size class (8 classes a doubling, a page at least, 32 MB at
// most) from the pool, zeroed over the size asked, or maps a new one; avfPoolMunmap puts a block aligned_free or aligned_release
// unmaps back in the pool. Every other call goes on to mmap or munmap. Idle blocks are kept up to 96 MB, each for 5 s.
// The speed log follows each slow composite's lines with the window whose CA fetches took the most thread-ms and why they went to
// CA (over the glass windows, in a group, its glass render declined them, backdrop layers memo leaves to CA, or memo's), and each
// of its lines with the pool's counts.
//   /var/db/AVFSoftMetal.glasswindows: a number, 1 to 8, the most glass windows backdropfill takes (default 8; 4 before gp32).
//   /var/db/AVFSoftMetal.nocapool: CA maps and unmaps its buffers itself, as before (capool is a built-in default).
static constexpr unsigned kGlassWindows = 8;     // the most glass windows a composite fills (gp32-faults: Control Center made five)
static unsigned gGlassWindows = kGlassWindows;   // glasswindows: fewer
static constexpr uint32_t kFeatureClear = 0x400;   // the feature flag of CA's clear (CA::OGL::Renderer::render)
static bool gGlassFill, gGlassSwap, gGlassLog, gGlassProbe, gGlassSubstitute, gGlassClear, gGlassProbeAll, gGlassAuto, gGlassList;
static bool gGlassWS;        // invalidate WindowServer-aware backdrops (backdropsurface and not nowsbackdrops, or wsbackdrops)
static bool gGlassSurface;   // backdropsurface, installed: render the glass windows onto their fill (header of 6.)
static long gGlassMargin = 32;
static uint32_t (*gWSAwareBackdrops)(const void *update);   // CARenderUpdateGetWindowServerAwareBackdropCount
static void (*gInvalidateBackdrops)(void *update, const void *region);   // CARenderUpdateInvalidateBackdrops
static uint32_t (*gGlobalFeatureFlags)();          // CARenderGetGlobalFeatureFlags
static void (*gSetGlobalFeatureFlags)(uint32_t);   // CARenderSetGlobalFeatureFlags

// WindowServer-aware backdrops of an update invalidated over a rect in its space (header of 6.); false if it has none or the
// functions are missing.
static bool glassInvalidateWS(const void *update, long x, long y, long width, long height)
{
    if (!gGlassWS || !update || !gInvalidateBackdrops || !gRegionCreateWithRect || !gWSAwareBackdrops || !gWSAwareBackdrops(update))
        return false;
    const void *region = gRegionCreateWithRect(CGRectMake(x, y, width, height));
    if (!region)
        return false;
    gInvalidateBackdrops(const_cast<void *>(update), region);   // CA::Shape::new_shape copies the region
    CFRelease(region);
    return true;
}

// CA's clear out of the global feature flags for one render (header of 6.); true if it was there, then glassGlobalClearBack after
// the render. Overlapping renders (the probe of one fetch, the render of another) share one save.
static std::mutex gGlobalClearLock;
static unsigned gGlobalClearUsers;
static uint32_t gGlobalClearSaved;

static bool glassGlobalClearOff()
{
    if (gGlassClear || !gGlobalFeatureFlags || !gSetGlobalFeatureFlags)
        return false;
    std::lock_guard<std::mutex> hold(gGlobalClearLock);
    if (gGlobalClearUsers) {
        gGlobalClearUsers++;
        return true;
    }
    uint32_t flags = gGlobalFeatureFlags();
    if (!(flags & kFeatureClear))
        return false;
    gGlobalClearSaved = flags;
    gSetGlobalFeatureFlags(flags & ~kFeatureClear);
    gGlobalClearUsers = 1;
    return true;
}

static void glassGlobalClearBack()
{
    std::lock_guard<std::mutex> hold(gGlobalClearLock);
    if (gGlobalClearUsers && !--gGlobalClearUsers)
        gSetGlobalFeatureFlags(gGlobalClearSaved);
}

// backdropsurface (header of 6.): QuartzCore of macOS 27.2, unslid addresses.
static constexpr uintptr_t kSWCreateSurfaceFromData = 0x18df50af4;   // SWContext::create_surface_from_data(void *, long, int x4, bool)
static constexpr uintptr_t kTrackSurface = 0x18dea5cd4;              // Context::track_surface(Surface *)
static constexpr uintptr_t kPushSurface = 0x18dea4868;               // Context::push_surface(Surface *, bool, unsigned, unsigned)
static constexpr uintptr_t kPopSurface = 0x18dd7b3a4;                // Context::pop_surface()
static constexpr uintptr_t kReleaseSurface = 0x18dd7b470;            // Context::release_surface(Surface *)
static constexpr uintptr_t kSWSetDestination = 0x18df51658;          // SWContext::set_destination
static constexpr uintptr_t kSoftwareSetDestination = 0x18df2cf44;    // CARenderSoftwareSetDestination (exported: the slide check)
static constexpr size_t kSetDestinationSlot = 0x4f0;   // the vtable slot CARenderSoftwareSetDestination calls through
static constexpr size_t kCurrentSurface = 0x2e8;       // Context::_current_surface (set by push_surface)
static constexpr size_t kSurfaceMarks = 0x98;          // Surface flags: bit 31 drawn into (Context::marked_surface), 30 cleared, 29 to clear
static bool gGlassVisit;   // cabackdrops, installed
static void *(*gCreateSurfaceFromData)(void *context, void *data, long rowBytes, int x, int y, int width, int height, bool type8);   // type8: surface type 8, else 0xf
static void (*gTrackSurface)(void *context, void *surface);
static void (*gPushSurface)(void *context, void *surface, bool clear, unsigned usage, unsigned binding);
static void (*gPopSurface)(void *context);
static void (*gReleaseSurface)(void *context, void *surface);
static uintptr_t gSWSetDestinationAt;   // kSWSetDestination plus the slide

// The functions above found and checked; false (and backdropsurface off) if this is not that QuartzCore.
static bool quartzCoreSlide(intptr_t *slide);

static bool glassSurfaceInstall()
{
    intptr_t slide = 0;
    if (!quartzCoreSlide(&slide))
        return false;
    struct Check {
        uintptr_t address;
        std::initializer_list<uint32_t> words;
    };
    const Check checks[] = {
        {kSWCreateSurfaceFromData, {0xd2800000, 0x710004bf, 0x5400088b, 0xd503237f}},   // null for an empty size
        {kTrackSurface, {0xd503237f, 0xd10183ff, 0xa90357f6, 0xa9044ff4, 0xa9057bfd, 0x910143fd, 0xf9400828}},
        {kPushSurface, {0xd503237f, 0xd101c3ff, 0xa90267fa, 0xa9035ff8, 0xa90457f6, 0xa9054ff4, 0xa9067bfd, 0x910183fd, 0xb4000cc1,
                        0xaa0103f4, 0xaa0003f5, 0xf9417408}},   // reads kCurrentSurface
        {kPopSurface, {0xd503237f, 0xa9be4ff4, 0xa9017bfd, 0x910043fd, 0xf9417401}},   // reads kCurrentSurface
        {kReleaseSurface, {0xd503237f, 0xd10183ff, 0xa90357f6, 0xa9044ff4, 0xa9057bfd, 0x910143fd, 0xb9400028}},
        {kSWSetDestination, {0x294023e9, 0xb4000181, 0xb944000a}},   // reads the context's feature flags
    };
    for (const Check &check : checks)
        if (!readable(check.address + slide, check.words.size() * 4) || !codeIs(reinterpret_cast<void *>(check.address + slide), 0, check.words))
            return false;
    auto sign = [slide](uintptr_t address) { return ptrauth_sign_unauthenticated(reinterpret_cast<void *>(address + slide),
                                                                                 ptrauth_key_function_pointer, 0); };
    gCreateSurfaceFromData = reinterpret_cast<void *(*)(void *, void *, long, int, int, int, int, bool)>(sign(kSWCreateSurfaceFromData));
    gTrackSurface = reinterpret_cast<void (*)(void *, void *)>(sign(kTrackSurface));
    gPushSurface = reinterpret_cast<void (*)(void *, void *, bool, unsigned, unsigned)>(sign(kPushSurface));
    gPopSurface = reinterpret_cast<void (*)(void *)>(sign(kPopSurface));
    gReleaseSurface = reinterpret_cast<void (*)(void *, void *)>(sign(kReleaseSurface));
    gSWSetDestinationAt = kSWSetDestination + slide;
    return true;
}

// Renders an update whose destination the caller set to pixels (x, y, width by height in the update's space, 4 bytes a pixel),
// through a current surface over those same pixels when backdropsurface is on and the renderer's context is a SW context without one
// (header of 6.); true if it did, false if it rendered as before.
static bool glassRenderOnto(void *renderer, void *update, uint8_t *pixels, size_t rowBytes, long x, long y, long width, long height,
                            bool flipped)
{
    void *context = gGlassSurface ? *static_cast<void **>(renderer) : nullptr, *surface = nullptr;   // the renderer's context, as CARenderOGLSetFeatureFlags finds it
    if (context && !*reinterpret_cast<void **>(static_cast<char *>(context) + kCurrentSurface)) {
        auto vtable = reinterpret_cast<uintptr_t>(ptrauth_strip(*static_cast<void **>(context), ptrauth_key_asda));
        void *method = *reinterpret_cast<void **>(vtable + kSetDestinationSlot);
        if (reinterpret_cast<uintptr_t>(ptrauth_strip(method, ptrauth_key_asia)) == gSWSetDestinationAt) {
            uint8_t *first = flipped ? pixels : pixels + rowBytes * (height - 1);   // as SWContext::set_destination (feature flag 0x1)
            surface = gCreateSurfaceFromData(context, first, flipped ? long(rowBytes) : -long(rowBytes), int(x), int(y), int(width),
                                             int(height), false);
        }
    }
    if (surface) {
        gTrackSurface(context, surface);
        gPushSurface(context, surface, false, 0, 0);
        // With cabackdrops, marked as drawn into (bit 31 of kSurfaceMarks), as Context::marked_surface does: it holds the fill,
        // and the in-place capture copies only marked surfaces (collect_surfaces), which SWContext marks only once it draws into
        // one (draw_elements calls Context::marked_destination), so a backdrop drawn first in its window (Control Center's
        // platter) would find nothing. push_surface keeps bit 31 (and sets bit 29 only for a clear).
        if (gGlassVisit) {
            auto *marks = reinterpret_cast<uint32_t *>(static_cast<char *>(surface) + kSurfaceMarks);
            *marks = 0x80000000u | (*marks & 0x3fffffffu);
        }
    }
    caRender(renderer, update);
    if (surface) {
        gPopSurface(context);
        gReleaseSurface(context, surface);
    }
    return surface;
}

// cabackdrops (header of 6.): QuartzCore of macOS 27.2, unslid addresses.
static constexpr uintptr_t kSWContextVtable = 0x1e2ceae30;   // __ZTVN2CA3OGL9SWContextE + 0x10, the address point
static constexpr size_t kSWRendererPSlot = 0x500;            // Context::sw_renderer_p's vtable slot
static constexpr uint16_t kSWRendererPDiscriminator = 0x471;   // the slot's pointer-authentication discriminator
static constexpr uintptr_t kSWRendererP = 0x18df51fc4;       // SWContext::sw_renderer_p (answers 1)
static constexpr uintptr_t kRenderBackgroundAsks = 0x18ddb8c64;   // render_background's call of sw_renderer_p
static constexpr uintptr_t kRenderBackgroundGrey = 0x18ddb8fa0;   // its software branch: the type 3 test, then the grey
extern "C" __attribute__((visibility("hidden"))) uintptr_t avfRenderBackgroundReturn;   // kRenderBackgroundAsks + 0x14 + slide:
uintptr_t avfRenderBackgroundReturn;                                                    // where sw_renderer_p returns to
extern "C" __attribute__((visibility("hidden"))) uint32_t avfVisitCount;   // backdrop layers sent to the visitor
uint32_t avfVisitCount;
static constexpr uintptr_t kCaptureAsks = 0x18ddbedb0;   // capture_backdrop's call of sw_renderer_p, then its return on 1
extern "C" __attribute__((visibility("hidden"))) uintptr_t avfCaptureReturn;   // kCaptureAsks + 0x18 + slide with cacapture, else 0
uintptr_t avfCaptureReturn;
extern "C" __attribute__((visibility("hidden"))) uint32_t avfCaptureCount;     // capture_backdrop calls let past the question
uint32_t avfCaptureCount;

// SWContext::sw_renderer_p's stand-in: 0 for render_background about to paint a backdrop layer grey, so that it takes the backdrop
// visitor; 1 (as SWContext's) otherwise. Naked: it reads the caller's x19, which holds render_background's layer there, and
// repeats the software branch's checks on it (the loads and the type 3 test below), so the visitor's own unchecked loads never
// meet a null. With cacapture, 0 to capture_backdrop as well (header of 6.).
extern "C" __attribute__((naked, used, visibility("hidden"))) bool avfSWRendererP(void *)
{
    asm volatile("adrp x16, _avfCaptureReturn@PAGE\n"   // 0 without cacapture: never a return address
                 "ldr x16, [x16, _avfCaptureReturn@PAGEOFF]\n"
                 "cmp x30, x16\n"
                 "b.ne 2f\n"
                 "adrp x16, _avfCaptureCount@PAGE\n"
                 "add x16, x16, _avfCaptureCount@PAGEOFF\n"
                 "mov w17, #1\n"
                 "stadd w17, [x16]\n"
                 "mov w0, #0\n"
                 "ret\n"
                 "2:\n"
                 "adrp x16, _avfRenderBackgroundReturn@PAGE\n"
                 "ldr x16, [x16, _avfRenderBackgroundReturn@PAGEOFF]\n"
                 "cmp x30, x16\n"
                 "b.ne 1f\n"
                 "ldr x16, [x19, #0x18]\n"
                 "cbz x16, 1f\n"
                 "ldr x16, [x16, #0x88]\n"
                 "cbz x16, 1f\n"
                 "ldr x16, [x16]\n"
                 "cbz x16, 1f\n"
                 "ldr w16, [x16, #0xc]\n"
                 "mov w17, #0x10ff\n"
                 "and w16, w16, w17\n"
                 "cmp w16, #0x3\n"
                 "b.ne 1f\n"
                 "adrp x16, _avfVisitCount@PAGE\n"   // counted for glasslog (gp11: they drew nothing)
                 "add x16, x16, _avfVisitCount@PAGEOFF\n"
                 "mov w17, #1\n"
                 "stadd w17, [x16]\n"
                 "mov w0, #0\n"
                 "ret\n"
                 "1:\n"
                 "mov w0, #1\n"
                 "ret\n");
}

// The QuartzCore slide, checked against an exported neighbour; false if this is not the QuartzCore these addresses are from.
static bool quartzCoreSlide(intptr_t *slide)
{
    bool found = false;
    for (uint32_t i = 0; i < _dyld_image_count() && !found; i++) {
        const char *name = _dyld_get_image_name(i);
        size_t length = strlen(name);
        if (length >= 11 && !strcmp(name + length - 11, "/QuartzCore"))
            found = true, *slide = _dyld_get_image_vmaddr_slide(i);
    }
    void *exported = dlsym(RTLD_DEFAULT, "CARenderSoftwareSetDestination");
    return found && exported && reinterpret_cast<uintptr_t>(ptrauth_strip(exported, ptrauth_key_asia)) == kSoftwareSetDestination + *slide;
}

// Points SWContext's sw_renderer_p slot at avfSWRendererP once the vtable (its set_destination and sw_renderer_p entries) and the
// code around render_background's question are the ones above; false and nothing changed otherwise.
static bool glassVisitInstall()
{
    intptr_t slide = 0;
    if (!quartzCoreSlide(&slide))
        return false;
    auto **table = reinterpret_cast<void **>(kSWContextVtable + slide);
    auto entry = [table](size_t offset) { return reinterpret_cast<uintptr_t>(ptrauth_strip(table[offset / 8], ptrauth_key_asia)); };
    if (!readable(reinterpret_cast<uintptr_t>(table) + kSetDestinationSlot, 0x18) || entry(kSetDestinationSlot) != kSWSetDestination + slide ||
        entry(kSWRendererPSlot) != kSWRendererP + slide)
        return false;
    struct Check {
        uintptr_t address;
        std::initializer_list<uint32_t> words;
    };
    const Check checks[] = {
        {kSWRendererP, {0x52800020, 0xd65f03c0}},   // returns 1
        {kRenderBackgroundAsks, {0xd280a011, 0x8b110210, 0xf9400208, 0xf2e08e30, 0xd73f0910, 0xf9400e68, 0xf9404508}},
        // the checks avfSWRendererP repeats, then the grey
        {kRenderBackgroundGrey, {0xb4ffe968, 0xf9400108, 0xb4ffe928, 0xb9400d08, 0x52821fe9, 0x0a090108, 0x71000d1f, 0x54ffe881,
                                 0x6f00e400, 0xaa1403e0, 0xaa1303e1, 0xb2058be2, 0xf2e78002}},
    };
    for (const Check &check : checks)
        if (!readable(check.address + slide, check.words.size() * 4) || !codeIs(reinterpret_cast<void *>(check.address + slide), 0, check.words))
            return false;
    void **slot = &table[kSWRendererPSlot / 8];
    vm_address_t page = reinterpret_cast<uintptr_t>(slot) & ~(uintptr_t)(vm_page_size - 1);
    if (vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY))
        return false;
    avfRenderBackgroundReturn = kRenderBackgroundAsks + 0x14 + slide;
    *slot = ptrauth_sign_unauthenticated(ptrauth_strip(reinterpret_cast<void *>(&avfSWRendererP), ptrauth_key_asia), ptrauth_key_asia,
                                         ptrauth_blend_discriminator(slot, kSWRendererPDiscriminator));
    vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
    return true;
}

// cainplace (header of 6.): QuartzCore of macOS 27.2, unslid addresses.
static constexpr size_t kGetSlot = 0xf8;                        // Context::get(ContextProperty)'s vtable slot
static constexpr uint16_t kGetDiscriminator = 0x39cb;           // the slot's pointer-authentication discriminator
static constexpr uintptr_t kSWGet = 0x18df500d0;                // SWContext::get
static constexpr uintptr_t kVisitorAsksInPlace = 0x18ddc41e8;   // render_subclass's visitor: its "in place" question
static constexpr uintptr_t kPrepareAsksInPlace = 0x18de659fc;   // prepare_layer_image's visitor: the same question
static constexpr uint32_t kPropertyInPlace = 0x1b;
static uint64_t (*gSWGet)(const void *context, uint32_t property);
static uintptr_t gVisitorAsksReturn, gPrepareAsksReturn;   // plus the slide: where Context::get returns to in each visitor
static std::atomic<unsigned> gInPlaceRender, gInPlacePrepare;
static bool gGlassInPlace;   // cainplace, installed

// SWContext::get's stand-in: 1 for "in place" (0x1b) to the two backdrop visitors, SWContext::get's answer to anything else.
static uint64_t avfSWGet(const void *context, uint32_t property)
{
    if (property == kPropertyInPlace) {
        auto from = reinterpret_cast<uintptr_t>(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address));
        if (from == gVisitorAsksReturn) {
            gInPlaceRender++;
            return 1;
        }
        if (from == gPrepareAsksReturn) {
            gInPlacePrepare++;
            return 1;
        }
    }
    return gSWGet(context, property);
}

// Points SWContext's Context::get slot at avfSWGet, once cabackdrops is in and the slot and the code around both questions are
// the ones above; false and nothing changed otherwise.
static bool glassInPlaceInstall()
{
    intptr_t slide = 0;
    if (!gGlassVisit || !quartzCoreSlide(&slide))
        return false;
    auto **table = reinterpret_cast<void **>(kSWContextVtable + slide);
    if (!readable(reinterpret_cast<uintptr_t>(table) + kGetSlot, 8) ||
        reinterpret_cast<uintptr_t>(ptrauth_strip(table[kGetSlot / 8], ptrauth_key_asia)) != kSWGet + slide)
        return false;
    struct Check {
        uintptr_t address;
        std::initializer_list<uint32_t> words;
    };
    const Check checks[] = {
        {kSWGet, {0x7100703f, 0x54000248, 0x52800020}},   // its property range check
        // Context::get(kPropertyInPlace) through kGetSlot, then a branch on the answer
        {kVisitorAsksInPlace, {0xf84f8e08, 0xaa1403e0, 0x52800361, 0xf2e73970, 0xd73f0910, 0x34000b80}},
        {kPrepareAsksInPlace, {0xf84f8e08, 0x52800361, 0xf2e73970, 0xd73f0910, 0x340000c0}},   // the same question
    };
    for (const Check &check : checks)
        if (!readable(check.address + slide, check.words.size() * 4) || !codeIs(reinterpret_cast<void *>(check.address + slide), 0, check.words))
            return false;
    void **slot = &table[kGetSlot / 8];
    vm_address_t page = reinterpret_cast<uintptr_t>(slot) & ~(uintptr_t)(vm_page_size - 1);
    if (vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY))
        return false;
    gSWGet = reinterpret_cast<uint64_t (*)(const void *, uint32_t)>(
        ptrauth_sign_unauthenticated(reinterpret_cast<void *>(kSWGet + slide), ptrauth_key_function_pointer, 0));
    gVisitorAsksReturn = kVisitorAsksInPlace + 0x14 + slide;
    gPrepareAsksReturn = kPrepareAsksInPlace + 0x10 + slide;
    *slot = ptrauth_sign_unauthenticated(ptrauth_strip(reinterpret_cast<void *>(&avfSWGet), ptrauth_key_asia), ptrauth_key_asia,
                                         ptrauth_blend_discriminator(slot, kGetDiscriminator));
    vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
    return true;
}

// cacapture (header of 6.): lets capture_backdrop past its software question, once cabackdrops is in (the slot is avfSWRendererP)
// and the code around the question is the one above; false and nothing changed otherwise.
static bool gGlassCapture;   // cacapture, installed
static bool glassCaptureInstall()
{
    intptr_t slide = 0;
    if (!gGlassVisit || !quartzCoreSlide(&slide))
        return false;
    // sw_renderer_p through kSWRendererPSlot, then the early return on 1
    if (!readable(kCaptureAsks + slide, 7 * 4) ||
        !codeIs(reinterpret_cast<void *>(kCaptureAsks + slide), 0,
                {0xd280a011, 0x8b110210, 0xf9400208, 0xaa1403e0, 0xf2e08e30, 0xd73f0910, 0x35000740}))
        return false;
    __atomic_store_n(&avfCaptureReturn, kCaptureAsks + 0x18 + slide, __ATOMIC_RELEASE);
    return true;
}

// capool (header of 6.): CA::Render::aligned_malloc's buffers kept and given out again. QuartzCore of macOS 27.2, unslid: its
// calls of mmap and munmap, each followed by its return address.
static constexpr uintptr_t kAlignedMallocMaps = 0x18dd40430;     // aligned_malloc: the mmap arguments set, then the call
static constexpr uintptr_t kAlignedFreeUnmaps = 0x18dd5f060;     // aligned_free's call of munmap
static constexpr uintptr_t kAlignedReleaseUnmaps = 0x18dd5f168;  // aligned_release's call of munmap
static constexpr size_t kPoolMostBlock = size_t(32) << 20;      // larger: passed on to mmap
static size_t gPoolMostIdle = size_t(96) << 20;                  // idle bytes kept at most
static uint64_t gPoolIdleNs = 5000000000ull;                     // an idle block unmapped after this
static bool gPoolOn;      // capool, installed
static std::atomic<uint64_t> gPoolIdleBytes{0};
static void *(*gPoolMap)(void *, size_t, int, int, int, off_t) = mmap;   // the functions the slots held
static int (*gPoolUnmap)(void *, size_t) = munmap;
static uintptr_t gPoolMapReturn, gPoolFreeReturn, gPoolReleaseReturn;   // slid; 0 until installed
struct PoolIdle {
    void *at;
    uint64_t since;
};
struct PoolGiven {
    size_t block, asked;   // its size class and the size aligned_malloc asked for (a multiple of the page)
};
static std::mutex gPoolLock;
static std::unordered_map<size_t, std::vector<PoolIdle>> gPoolIdle;   // by size class, the latest freed last
static std::unordered_map<uintptr_t, PoolGiven> gPoolGiven;
static uint64_t gPoolTrimmedAt;

static size_t poolClass(size_t size)   // 8 classes a doubling, a page at least; 0 for none (larger than kPoolMostBlock)
{
    if (!size || size > kPoolMostBlock)
        return 0;
    size_t step = std::max<size_t>(vm_page_size, (size_t(1) << (63 - __builtin_clzll(size))) / 8);   // a power of 2
    return (size + step - 1) & ~(step - 1);
}

// The blocks idle for gPoolIdleNs, out of the pool (gPoolLock held), at most once a second; the caller unmaps them unlocked.
static void poolTrimLocked(uint64_t now, std::vector<std::pair<void *, size_t>> &out)
{
    if (now - gPoolTrimmedAt < 1000000000ull)
        return;
    gPoolTrimmedAt = now;
    for (auto &[block, idle] : gPoolIdle) {
        size_t kept = 0;
        for (const PoolIdle &entry : idle)   // the oldest first
            if (now - entry.since >= gPoolIdleNs)
                out.push_back({entry.at, block}), gPoolIdleBytes.fetch_sub(block, std::memory_order_relaxed);
            else
                idle[kept++] = entry;
        idle.resize(kept);
    }
}

static void poolUnmap(const std::vector<std::pair<void *, size_t>> &blocks)
{
    for (auto [at, size] : blocks) {
        gPoolUnmap(at, size);
        gPoolTrimmed.fetch_add(size, std::memory_order_relaxed);
    }
}

// aligned_malloc's map: a block of the pool, zeroed over the size asked, or a new one of its class (MAP_FAILED if that fails).
static void *poolTake(size_t size, int prot, int flags, int tag)
{
    size_t block = poolClass(size);
    if (!block) {
        gPoolPassed.fetch_add(1, std::memory_order_relaxed);
        void *at = gPoolMap(nullptr, size, prot, flags, tag, 0);
        std::lock_guard<std::mutex> hold(gPoolLock);
        gPoolGiven.erase(reinterpret_cast<uintptr_t>(at));   // an entry left by an unmap past the pool: not this map's
        return at;
    }
    void *at = nullptr;
    std::vector<std::pair<void *, size_t>> trimmed;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    {
        std::lock_guard<std::mutex> hold(gPoolLock);
        auto found = gPoolIdle.find(block);
        if (found != gPoolIdle.end() && !found->second.empty()) {
            at = found->second.back().at;
            found->second.pop_back();
            gPoolIdleBytes.fetch_sub(block, std::memory_order_relaxed);
        }
        poolTrimLocked(now, trimmed);
    }
    poolUnmap(trimmed);
    if (at) {
        memset(at, 0, size);   // as a fresh map reads
        gPoolReused.fetch_add(1, std::memory_order_relaxed);
    } else {
        at = gPoolMap(nullptr, block, prot, flags, tag, 0);
        if (at == MAP_FAILED) {
            gPoolPassed.fetch_add(1, std::memory_order_relaxed);
            return at;
        }
        gPoolNew.fetch_add(1, std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> hold(gPoolLock);
    gPoolGiven[reinterpret_cast<uintptr_t>(at)] = {block, size};
    return at;
}

// aligned_free's or aligned_release's unmap of what poolTake gave (true): back into the pool for the size given, else the whole
// block unmapped. False, nothing done, for an address the pool did not give (mapped before the pool, or passed on).
static bool poolGive(void *at, size_t size, int *result)
{
    PoolGiven given;
    std::vector<std::pair<void *, size_t>> trimmed;
    {
        std::lock_guard<std::mutex> hold(gPoolLock);
        auto found = gPoolGiven.find(reinterpret_cast<uintptr_t>(at));
        if (found == gPoolGiven.end())
            return false;
        given = found->second;
        gPoolGiven.erase(found);
        if (size == given.asked && gPoolIdleBytes.load(std::memory_order_relaxed) + given.block <= gPoolMostIdle) {
            uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            gPoolIdle[given.block].push_back({at, now});
            gPoolIdleBytes.fetch_add(given.block, std::memory_order_relaxed);
            poolTrimLocked(now, trimmed);
            given.block = 0;
        }
    }
    poolUnmap(trimmed);
    *result = 0;
    if (given.block) {   // not kept: the whole block, and anything past it the caller named
        *result = gPoolUnmap(at, std::max(size, given.block));
        gPoolTrimmed.fetch_add(given.block, std::memory_order_relaxed);
    }
    return true;
}

// The GOT slots' functions, by their return address. The stubs branch without linking, so it is the caller's in QuartzCore.
static void *poolMapFrom(uintptr_t from, void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    if (!from || from != gPoolMapReturn || addr || prot != (PROT_READ | PROT_WRITE) || flags != (MAP_PRIVATE | MAP_ANON) ||
        fd != VM_MAKE_TAG(51) || offset)
        return gPoolMap(addr, length, prot, flags, fd, offset);
    return poolTake(length, prot, flags, fd);
}

static int poolUnmapFrom(uintptr_t from, void *addr, size_t length)   // only CA's two frees reach the pool: no lock for any other
{
    int result = 0;
    if (from && (from == gPoolFreeReturn || from == gPoolReleaseReturn) && poolGive(addr, length, &result))
        return result;
    return gPoolUnmap(addr, length);
}

static void *avfPoolMmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    auto from = reinterpret_cast<uintptr_t>(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address));
    return poolMapFrom(from, addr, length, prot, flags, fd, offset);
}

static int avfPoolMunmap(void *addr, size_t length)
{
    auto from = reinterpret_cast<uintptr_t>(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address));
    return poolUnmapFrom(from, addr, length);
}

// A GOT slot pointed at replacement, signed with the slot's address (as the stub authenticates it), as redirectSkyLightCall
// signs them.
static bool pointSlot(void **slot, void *replacement)
{
    vm_address_t page = reinterpret_cast<uintptr_t>(slot) & ~(uintptr_t)(vm_page_size - 1);
    if (vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY))
        return false;
    *slot = ptrauth_sign_unauthenticated(ptrauth_strip(replacement, ptrauth_key_asia), ptrauth_key_asia, slot);
    vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
    return true;
}

// The slots of the stubs aligned_malloc, aligned_free and aligned_release call, once their code is the one above and the slots
// hold mmap and munmap; false and nothing changed otherwise.
static bool poolInstall()
{
    intptr_t slide = 0;
    if (!quartzCoreSlide(&slide))
        return false;
    struct Check {
        uintptr_t address;
        std::initializer_list<uint32_t> words;
    };
    const Check checks[] = {
        {kAlignedMallocMaps, {0x52800062, 0x52820043, 0x52a66004, 0xd2800005, 0x948ee704}},
        {kAlignedFreeUnmaps, {0xaa0103f3, 0x948e6c03}},
        {kAlignedReleaseUnmaps, {0xaa1303e1, 0x948e6bc1}},
    };
    for (const Check &check : checks)
        if (!readable(check.address + slide, check.words.size() * 4) || !codeIs(reinterpret_cast<void *>(check.address + slide), 0, check.words))
            return false;
    auto slotOf = [slide](uintptr_t call) {   // the GOT slot of the stub a BL at call goes to
        auto *pc = reinterpret_cast<const uint32_t *>(call + slide);
        return stubSlot(pc + (((int64_t)(*pc & 0x3ffffff) << 38) >> 38));
    };
    void **mapSlot = slotOf(kAlignedMallocMaps + 0x10), **freeSlot = slotOf(kAlignedFreeUnmaps + 4);
    void **releaseSlot = slotOf(kAlignedReleaseUnmaps + 4);
    auto holds = [](void **slot, void *function) {
        return slot && readable(reinterpret_cast<uintptr_t>(slot), 8) &&
               ptrauth_strip(*slot, ptrauth_key_asia) == ptrauth_strip(function, ptrauth_key_asia);
    };
    if (!holds(mapSlot, (void *)mmap) || !holds(freeSlot, (void *)munmap) || releaseSlot != freeSlot)
        return false;
    gPoolMapReturn = kAlignedMallocMaps + 0x14 + slide;
    gPoolFreeReturn = kAlignedFreeUnmaps + 8 + slide;
    gPoolReleaseReturn = kAlignedReleaseUnmaps + 8 + slide;
    if (!pointSlot(freeSlot, (void *)avfPoolMunmap))   // munmap first: it passes on what the pool never gave
        return false;
    if (!pointSlot(mapSlot, (void *)avfPoolMmap)) {
        pointSlot(freeSlot, (void *)munmap);
        return false;
    }
    return true;
}

// ownblur (header of 6.).
struct BackdropEntry {   // CARenderUpdateGetAllBackdropLayerInfo's, 0x60 bytes
    CGRect bounds, roi;  // the update's space
    double radius, maxRadius;
    uint64_t merged;     // counted up by the windowServerAware layers of its group merged into it
    uint64_t flags;      // 1 windowServerAware, 2 over an earlier entry, 4 a blur with normalized edges, 8 glass (header of 6.)
};

// The update's backdrop list as CARenderUpdateGetAllBackdropLayerInfo walks it (header of 6.), QuartzCore of macOS 27.2.
static constexpr uintptr_t kAllBackdropInfoList = 0x18df165a4;   // where it loads the update's backdrop list
static constexpr uintptr_t kAllBackdropInfoNode = 0x18df165d8;   // a node: its layer, BackdropLayer, flags, filters, group
static constexpr uintptr_t kAllBackdropInfoNext = 0x18df16c38;   // the next node, and the loop
static constexpr uintptr_t kGetBackdropBounds = 0x18df611c4;     // BackdropLayer::get_backdrop_bounds
static bool gOwnWalk;     // the walk below is this QuartzCore's
static bool gOwnAll;      // ownblurall
struct OwnLayer {         // what an entry was made from
    bool bounded;         // it has bounds (a filter the info knows); else flags alone, its bounds not written
    double width, height; // the layer's rect, or its backdrop rect, in its own space
    double margin;        // what get_backdrop_bounds grows that by (its capture margin)
    const char *nodes[4]; // the layer nodes of its backdrop layers: its own, then those merged into it (sdftiles)
    unsigned nodeCount;
    bool nodesOver;       // more than 4 merged
};

static bool ownWalkInstall()
{
    intptr_t slide = 0;
    if (!quartzCoreSlide(&slide))
        return false;
    struct Check {
        uintptr_t address;
        std::initializer_list<uint32_t> words;
    };
    const Check checks[] = {
        {kAllBackdropInfoList, {0xf9411017}},
        {0x18df165bc, {0x52822019}},   // the BackdropLayer flag mask (0x1100) ownWalk tests
        {0x18df165cc, {0x5280032e}},   // the set of filter atoms 0x124, 0x127, 0x128
        // The node walk of the backdrop-info pass, from loading the layer's backdrop list to the flag test after the loop: it
        // reads the atom types (0x123..0x128, 0x307, 0x63, 0xd1) that the patch below relies on, so all of it must match.
        {kAllBackdropInfoNode, {0xf94006e8, 0xf9401108, 0xf9404509, 0xb40032a9, 0xf9400128, 0xb40000a8, 0x3940310a, 0x71000d5f,
                                0x9a9f0100, 0x14000002, 0xd2800000, 0xb9400c08, 0x0a19010a, 0x7104015f, 0x54003141, 0xf9403129,
                                0xb4003109, 0x37580068, 0x5280001b, 0x1400000c, 0xa94aabf5, 0xeb0a02bf, 0x54000100, 0xf9400aeb,
                                0xf94002ac, 0xeb0b019f, 0x54001400, 0x910042b5, 0xeb0a02bf, 0x54ffff61, 0x5280003b, 0xb940112a,
                                0x340002ea, 0xd280000b, 0x91006129, 0xf86b7935, 0xb9402aac, 0x71048d9f, 0x5400014d, 0x5104918d,
                                0x710011bf, 0x1acd22cd, 0x0a0e01ad, 0x7a4099a4, 0x540002e1, 0x710c1d9f, 0x540002a0, 0x14000005,
                                0x71018d9f, 0x54000240, 0x7103459f, 0x54000200, 0x9100056b, 0xf100054a, 0x54fffda1, 0x36582c28}},
        {0x18df16704, {0x94012ab0}},   // its call of get_backdrop_bounds
        {kAllBackdropInfoNext, {0xf94002f7, 0xb5ffccf7}},
        // get_backdrop_bounds: the capture margin, the backdrop rect if it is not empty, else the layer's bounds, and a negative
        // margin taken as 0 under the flag ownWalk tests too
        {kGetBackdropBounds, {0xbd402400, 0x6d470801, 0x1e622020, 0x1e624c21, 0x1e602028, 0x5400016c, 0x3cc48021, 0x3cc58022,
                              0xad000841, 0x39403808, 0x1e202008, 0x1a9f57e9, 0x6a48153f, 0x6f00e401, 0x1e201c20, 0x14000003,
                              0xad430801}},
    };
    for (const Check &check : checks)
        if (!readable(check.address + slide, check.words.size() * 4) || !codeIs(reinterpret_cast<void *>(check.address + slide), 0, check.words))
            return false;
    return true;
}

// One OwnLayer per entry CARenderUpdateGetAllBackdropLayerInfo writes, in its order: a node whose BackdropLayer passes the info's
// test (flags & 0x1100 == 0x100) and has filters makes one if it has a filter the info knows, or is windowServerAware (flags
// alone), unless it is windowServerAware and an entry of its group exists (merged). 0 when more than capacity, or a node CA's own walk
// would not take (a subclass object not a BackdropLayer: it would load from null).
static size_t ownWalk(const void *update, OwnLayer *layers, size_t capacity)
{
    const void *groups[256];
    size_t count = 0;
    for (auto *node = *reinterpret_cast<const char *const *>(static_cast<const char *>(update) + 0x220); node;
         node = *reinterpret_cast<const char *const *>(node)) {
        auto *layerNode = *reinterpret_cast<const char *const *>(node + 0x8);
        auto *layer = layerNode ? *reinterpret_cast<const char *const *>(layerNode + 0x20) : nullptr;
        auto *holder = layer ? *reinterpret_cast<const char *const *>(layer + 0x88) : nullptr;
        if (!holder)
            continue;
        auto *backdrop = *reinterpret_cast<const char *const *>(holder);
        if (!backdrop || *reinterpret_cast<const uint8_t *>(backdrop + 0xc) != 3)
            return 0;
        uint32_t flags = *reinterpret_cast<const uint32_t *>(backdrop + 0xc);
        auto *filters = *reinterpret_cast<const char *const *>(holder + 0x60);
        if ((flags & 0x1100) != 0x100 || !filters)
            continue;
        const void *group = *reinterpret_cast<const void *const *>(node + 0x10);
        bool aware = flags & 0x800;
        const void **merged = aware ? std::find(groups, groups + count, group) : groups + count;
        if (merged != groups + count) {   // merged into that entry: its layer node kept (sdftiles)
            OwnLayer &into = layers[merged - groups];
            if (into.nodeCount < 4)
                into.nodes[into.nodeCount++] = layerNode;
            else
                into.nodesOver = true;
            continue;
        }
        bool known = false;
        uint32_t n = *reinterpret_cast<const uint32_t *>(filters + 0x10);
        for (uint32_t i = 0; i < n && !known; i++) {
            uint32_t type = *reinterpret_cast<const uint32_t *>(reinterpret_cast<const char *const *>(filters + 0x18)[i] + 0x28);
            known = type == 0x63 || type == 0xd1 || type == 0x124 || type == 0x127 || type == 0x128 || type == 0x307;
        }
        if (!known && !aware)
            continue;
        if (count == capacity || count == 256)
            return 0;
        groups[count] = group;
        OwnLayer &out = layers[count++];
        double rectWidth = *reinterpret_cast<const double *>(backdrop + 0x70);
        double rectHeight = *reinterpret_cast<const double *>(backdrop + 0x78);
        float margin = *reinterpret_cast<const float *>(backdrop + 0x24);
        bool rect = std::min(rectWidth, rectHeight) > 0;
        if (!rect && margin < 0 && (*reinterpret_cast<const uint8_t *>(backdrop + 0xe) & 0x20))
            margin = 0;
        out.bounded = known;
        out.width = rect ? rectWidth : *reinterpret_cast<const double *>(layer + 0x58);
        out.height = rect ? rectHeight : *reinterpret_cast<const double *>(layer + 0x60);
        out.margin = margin;
        out.nodes[0] = layerNode, out.nodeCount = 1, out.nodesOver = false;
    }
    return count;
}

// The platter in the update's space: the layer's rect about the entry's centre, at the entry's scale s. With flag 2 the bounds
// grew in the update's space by a radius r it does not give, at most the entry's largest: width = s (w + 2 margin) + 2r, height =
// s (h + 2 margin) + 2r, so s = (width - height) / (w - h), or 1 when w and h are close. False, and the bounds, when the rect does
// not explain them (a merged layer's bounds joined them, or the map is more than a scale).
static bool ownPlatter(const BackdropEntry &entry, const OwnLayer &layer, CGRect *platter, double *scaleOut, double *grownOut)
{
    const CGRect &b = entry.bounds;
    double w = layer.width + 2 * layer.margin, h = layer.height + 2 * layer.margin, s = 0, grown = 0;
    *platter = b, *scaleOut = 1, *grownOut = 0;
    if (!(layer.width >= 1 && layer.height >= 1 && layer.width < 1e5 && layer.height < 1e5 && w >= 1 && h >= 1))
        return false;
    if (!(entry.flags & 2)) {
        double sw = b.size.width / w, sh = b.size.height / h;
        if (fabs(sw - sh) <= 0.03 * std::max(sw, sh))
            s = (sw + sh) / 2;
    } else {
        s = fabs(layer.width - layer.height) >= 8 ? (b.size.width - b.size.height) / (layer.width - layer.height) : 1;
        grown = (b.size.width - s * w) / 2;
        if (grown < -1 || grown > std::max(entry.maxRadius, 0.0) + 1 || fabs((b.size.height - s * h) / 2 - grown) > 1.5)
            s = 0;
    }
    if (!(s >= 0.25 && s <= 4))
        return false;
    double pw = std::min(layer.width * s, b.size.width), ph = std::min(layer.height * s, b.size.height);
    *scaleOut = s, *grownOut = std::max(grown, 0.0);
    *platter = CGRectMake(b.origin.x + (b.size.width - pw) / 2, b.origin.y + (b.size.height - ph) / 2, pw, ph);
    return true;
}

// sdftiles (header of 6.): a glass entry's SDF elements, each its own tile.
static bool gSdfTiles;
static float gTileTint = 0.08f, gTileBlur = 8, gTileRim = 0.5f;
struct SdfMat {   // 4x4 in CA's order: a point is a row, p' = p M
    double m[16];
};

static SdfMat sdfIdentity()
{
    SdfMat r = {};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1;
    return r;
}

static SdfMat sdfTranslate(double x, double y, double z)
{
    SdfMat r = sdfIdentity();
    r.m[12] = x, r.m[13] = y, r.m[14] = z;
    return r;
}

static SdfMat sdfMul(const SdfMat &a, const SdfMat &b)   // a, then b
{
    SdfMat r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r.m[i * 4 + j] = a.m[i * 4] * b.m[j] + a.m[i * 4 + 1] * b.m[4 + j] + a.m[i * 4 + 2] * b.m[8 + j] + a.m[i * 4 + 3] * b.m[12 + j];
    return r;
}

static bool sdfApply(const SdfMat &a, double x, double y, double *ox, double *oy)   // a point of z 0; false behind the eye
{
    double w = x * a.m[3] + y * a.m[7] + a.m[15];
    if (!(w > 1e-9))
        return false;
    *ox = (x * a.m[0] + y * a.m[4] + a.m[12]) / w, *oy = (x * a.m[1] + y * a.m[5] + a.m[13]) / w;
    return true;
}

static SdfMat sdfVector(const char *vector)   // a Render::Vector of 16 values, else the identity, as CA
{
    SdfMat r = sdfIdentity();
    if (vector && *reinterpret_cast<const uint32_t *>(vector + 0x10) > 15)
        memcpy(r.m, vector + 0x18, sizeof r.m);
    return r;
}

// The CA::Render::Layer fields read below, as macOS 27.2's QuartzCore has them: position, bounds, opacity, flags (masked corners,
// hidden, the flips), sublayers (an array, or one layer), and the ext: the subclass (its type: 0x32 SDFElementLayer, 0x33 SDFLayer,
// 3 BackdropLayer), transform, sublayer transform, corner radii, anchor point and its z, z position, corner radius. No ext: the
// anchor point (0.5, 0.5), or (0, 0) with a flag set.
static void sdfAnchor(const char *layer, double *ax, double *ay, double *az)   // the anchor point, in the bounds' size
{
    const char *ext = *reinterpret_cast<const char *const *>(layer + 0x88);
    double w = *reinterpret_cast<const double *>(layer + 0x58), h = *reinterpret_cast<const double *>(layer + 0x60);
    if (ext) {
        *ax = w * *reinterpret_cast<const double *>(ext + 0xc0), *ay = h * *reinterpret_cast<const double *>(ext + 0xc8);
        *az = *reinterpret_cast<const double *>(ext + 0xd0);
    } else {
        bool zero = *reinterpret_cast<const uint8_t *>(layer + 0x33) & 4;
        *ax = zero ? 0 : w / 2, *ay = zero ? 0 : h / 2, *az = 0;
    }
}

// A layer's bounds space to its parent's, as Layer::compute_frame_transform (with no extra matrix): the origin taken off, the flips,
// the anchor point off, the transform, the position on, then the parent's sublayer transform about its anchor point.
static SdfMat sdfFrame(const char *layer, const char *parent)
{
    const char *ext = *reinterpret_cast<const char *const *>(layer + 0x88);
    double ax, ay, az;
    sdfAnchor(layer, &ax, &ay, &az);
    SdfMat m = sdfMul(sdfMul(sdfTranslate(-ax, -ay, -az), sdfVector(ext ? *reinterpret_cast<const char *const *>(ext + 0x10) : nullptr)),
                      sdfTranslate(*reinterpret_cast<const double *>(layer + 0x38), *reinterpret_cast<const double *>(layer + 0x40),
                                   ext ? *reinterpret_cast<const double *>(ext + 0xd8) : 0));
    const char *parentExt = parent ? *reinterpret_cast<const char *const *>(parent + 0x88) : nullptr;
    if (const char *sublayer = parentExt ? *reinterpret_cast<const char *const *>(parentExt + 0x18) : nullptr) {
        double px, py, pz;
        sdfAnchor(parent, &px, &py, &pz);
        px += *reinterpret_cast<const double *>(parent + 0x48), py += *reinterpret_cast<const double *>(parent + 0x50);
        m = sdfMul(sdfMul(sdfMul(m, sdfTranslate(-px, -py, -pz)), sdfVector(sublayer)), sdfTranslate(px, py, pz));
    }
    uint64_t flags = *reinterpret_cast<const uint64_t *>(layer + 0x28);
    SdfMat pre = sdfTranslate(-*reinterpret_cast<const double *>(layer + 0x48), -*reinterpret_cast<const double *>(layer + 0x50), 0);
    if (flags & (1ull << 48)) {   // x flipped: x to width - x
        SdfMat flip = sdfIdentity();
        flip.m[0] = -1, flip.m[12] = *reinterpret_cast<const double *>(layer + 0x58);
        pre = sdfMul(pre, flip);
    }
    if (flags & (1ull << 44)) {   // y flipped
        SdfMat flip = sdfIdentity();
        flip.m[5] = -1, flip.m[13] = *reinterpret_cast<const double *>(layer + 0x60);
        pre = sdfMul(pre, flip);
    }
    return sdfMul(pre, m);
}

// A layer node's space to the update's, as LayerNode::MapGeometry::map with no target: each node's matrix, or else its translation,
// up the parents; a node above the first whose layer has flags 0x900 adds nothing.
static SdfMat sdfToRoot(const char *node)
{
    SdfMat acc = sdfIdentity();
    unsigned depth = 0;
    for (const char *n = node; n && depth < 256; n = *reinterpret_cast<const char *const *>(n + 0x58), depth++) {
        const char *layer = *reinterpret_cast<const char *const *>(n + 0x20);
        if (n != node && layer && (*reinterpret_cast<const uint32_t *>(layer + 0xc) & 0x900))
            continue;
        SdfMat step;
        if (const double *matrix = *reinterpret_cast<const double *const *>(n + 0x38))
            memcpy(step.m, matrix, sizeof step.m);
        else
            step = sdfTranslate(*reinterpret_cast<const double *>(n + 0x40), *reinterpret_cast<const double *>(n + 0x48),
                                *reinterpret_cast<const double *>(n + 0x50));
        acc = sdfMul(acc, step);
    }
    return acc;
}

struct SdfTile {
    CGRect rect;     // the update's space
    double corner;
};
struct SdfWalk {
    bool tried;
    unsigned layers, above, elements, drawn, hidden, subtraction, empty, visited;   // above: SDFLayers walked above them
    const char *fail;   // why the union platter stays (null: the tiles)
    double ms;
};
static constexpr unsigned kSdfDepth = 12, kSdfVisits = 512, kSdfTiles = 48;

static int sdfType(const char *layer)   // its subclass's type, or -1
{
    const char *ext = *reinterpret_cast<const char *const *>(layer + 0x88);
    const char *subclass = ext ? *reinterpret_cast<const char *const *>(ext) : nullptr;
    return subclass ? *reinterpret_cast<const uint8_t *>(subclass + 0xc) : -1;
}

static void sdfElement(const char *layer, const char *ext, const SdfMat &toRoot, SdfWalk &walk, std::vector<SdfTile> &tiles)
{
    const char *element = *reinterpret_cast<const char *const *>(ext);
    walk.elements++;
    if (*reinterpret_cast<const uint8_t *>(element + 0x10)) {   // mode contents: its shape an image
        walk.fail = "contents mode";
        return;
    }
    if (*reinterpret_cast<const uint8_t *>(element + 0x11)) {   // operation subtraction: it cuts into the others, left out
        walk.subtraction++;
        return;
    }
    double x = *reinterpret_cast<const double *>(layer + 0x48), y = *reinterpret_cast<const double *>(layer + 0x50);
    double w = *reinterpret_cast<const double *>(layer + 0x58), h = *reinterpret_cast<const double *>(layer + 0x60);
    if (!(w >= 1 && h >= 1 && w < 1e5 && h < 1e5 && fabs(x) < 1e6 && fabs(y) < 1e6)) {
        walk.empty++;
        return;
    }
    float radius = *reinterpret_cast<const float *>(ext + 0x100);
    double corner = std::isfinite(radius) && radius > 0 ? radius : 0;
    if (const char *radii = *reinterpret_cast<const char *const *>(ext + 0x48)) {   // per corner: one radius, or not read
        const double *r = reinterpret_cast<const double *>(radii + 0x18);
        bool same = *reinterpret_cast<const uint32_t *>(radii + 0x10) >= 8 && std::isfinite(r[0]);
        for (int i = 1; i < 8 && same; i++)
            same = fabs(r[i] - r[0]) <= 0.5;
        if (!same) {
            walk.fail = "uneven corner radii";
            return;
        }
        corner = std::max(r[0], 0.0);
    }
    unsigned masked = (*reinterpret_cast<const uint64_t *>(layer + 0x28) >> 16) & 0xf;
    if (!masked)
        corner = 0;
    else if (masked != 0xf && corner > 0) {
        walk.fail = "masked corners";
        return;
    }
    double px[4], py[4];
    const double cx[4] = {x, x + w, x, x + w}, cy[4] = {y, y, y + h, y + h};
    for (int i = 0; i < 4; i++)
        if (!sdfApply(toRoot, cx[i], cy[i], &px[i], &py[i])) {
            walk.fail = "projected";
            return;
        }
    double e1x = px[1] - px[0], e1y = py[1] - py[0], e2x = px[2] - px[0], e2y = py[2] - py[0];
    double l1 = hypot(e1x, e1y), l2 = hypot(e2x, e2y), t1 = 0.5 + 0.01 * l1, t2 = 0.5 + 0.01 * l2;
    if (fabs(px[3] - px[0] - e1x - e2x) > t1 + t2 || fabs(py[3] - py[0] - e1y - e2y) > t1 + t2) {   // not a parallelogram
        walk.fail = "projected";
        return;
    }
    if (!((fabs(e1y) <= t1 && fabs(e2x) <= t2) || (fabs(e1x) <= t1 && fabs(e2y) <= t2))) {
        walk.fail = "rotated";
        return;
    }
    double x0 = std::min({px[0], px[1], px[2], px[3]}), x1 = std::max({px[0], px[1], px[2], px[3]});
    double y0 = std::min({py[0], py[1], py[2], py[3]}), y1 = std::max({py[0], py[1], py[2], py[3]});
    if (x1 - x0 < 1 || y1 - y0 < 1 || x0 < -1e5 || y0 < -1e5 || x1 > 1e5 || y1 > 1e5) {   // no area, or far off any screen
        walk.empty++;
        return;
    }
    if (tiles.size() == kSdfTiles) {
        walk.fail = "more than 48 tiles";
        return;
    }
    corner = std::min({std::min(corner, std::min(w, h) / 2) * std::min(l1 / w, l2 / h), (x1 - x0) / 2, (y1 - y0) / 2});
    tiles.push_back({CGRectMake(x0, y0, x1 - x0, y1 - y0), corner});
    walk.drawn++;
}

static void sdfVisit(const char *parent, const SdfMat &parentToRoot, unsigned depth, SdfWalk &walk, std::vector<SdfTile> &tiles)
{
    const char *list = *reinterpret_cast<const char *const *>(parent + 0x70);
    if (!list)
        return;
    bool single = *reinterpret_cast<const uint32_t *>(parent + 0xc) & 0x2000;
    uint32_t n = single ? 1 : *reinterpret_cast<const uint32_t *>(list + 0x10);
    for (uint32_t i = 0; i < n && !walk.fail; i++) {
        const char *layer = single ? list : reinterpret_cast<const char *const *>(list + 0x18)[i];
        if (!layer)
            continue;
        if (++walk.visited > kSdfVisits) {
            walk.fail = "more than 512 layers";
            return;
        }
        const char *ext = *reinterpret_cast<const char *const *>(layer + 0x88);
        bool element = sdfType(layer) == 0x32;
        if ((*reinterpret_cast<const uint8_t *>(layer + 0x2d) & 8) || !*reinterpret_cast<const uint8_t *>(layer + 0x24)) {
            walk.hidden += element;   // hidden, or no opacity: not drawn, nor what it holds
            continue;
        }
        SdfMat toRoot = sdfMul(sdfFrame(layer, parent), parentToRoot);
        if (element)
            sdfElement(layer, ext, toRoot, walk, tiles);
        else if (depth + 1 < kSdfDepth)
            sdfVisit(layer, toRoot, depth + 1, walk, tiles);
    }
}

// The tiles of an entry's backdrop layers, in the update's space; none (and why) when the union platter stays.
static SdfWalk sdfTiles(const OwnLayer &entry, std::vector<SdfTile> &tiles)
{
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    SdfWalk walk = {};
    walk.tried = true;
    tiles.clear();
    if (entry.nodesOver)
        walk.fail = "more than 4 merged";
    for (unsigned i = 0; i < entry.nodeCount && !walk.fail; i++) {
        const char *node = entry.nodes[i];
        const char *layer = node ? *reinterpret_cast<const char *const *>(node + 0x20) : nullptr;
        if (!layer)
            continue;
        walk.layers++;
        sdfVisit(layer, sdfToRoot(node), 0, walk, tiles);
    }
    // None below them: the elements may lie beside a backdrop layer, in an SDFLayer holding it (its layer node's parent, or that
    // one's), each such SDFLayer walked once.
    const char *holders[4];
    bool below = walk.elements;
    for (unsigned i = 0; i < entry.nodeCount && !below && !walk.fail; i++) {
        const char *up = entry.nodes[i];
        for (unsigned level = 0; up && level < 2; level++) {
            up = *reinterpret_cast<const char *const *>(up + 0x58);
            const char *layer = up ? *reinterpret_cast<const char *const *>(up + 0x20) : nullptr;
            if (!layer || sdfType(layer) != 0x33)
                continue;
            if (walk.above < 4 && std::find(holders, holders + walk.above, layer) == holders + walk.above) {
                holders[walk.above++] = layer;
                sdfVisit(layer, sdfToRoot(up), 0, walk, tiles);
            }
            break;
        }
    }
    if (!walk.fail && !walk.drawn)
        walk.fail = walk.elements ? "none drawn" : "no element";
    if (walk.fail)
        tiles.clear();
    walk.ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e6;
    return walk;
}

static_assert(sizeof(BackdropEntry) == 0x60, "CARenderUpdateGetAllBackdropLayerInfo's entry");
static uint64_t (*gAllBackdropInfo)(const void *update, BackdropEntry *entries);
static bool gOwnBlur, gOwnFlip;
static float gOwnCorner = 24, gOwnTint = 0.18f, gOwnSaturation = 1.25f;
struct OwnStats {
    unsigned entries, blurred, cached, covered;   // on screen: blurred, from the cache, or left (the window covers it)
    unsigned inWindow, under;                     // skipped: no windowServerAware layer, a blur under a glass entry
    double ms;                                    // walk + blur + measure: own blur's time, its log left out
    double walkMs, blurMs, measureMs, logMs;      // the info, list and platters; the blurs (cache too); the points before and
                                                  // after the render; glasslog's lines (header of 6.)
    unsigned tiles;                               // sdftiles: tiles drawn (their entries are in entries)
    unsigned flat;                                // skipped: a blur of radius 0 (header of 6.)
};
struct OwnCache {        // the glass colours of one platter's part, kept while what lies below it is the same
    uint32_t window;
    long x0, y0, x1, y1; // the part, in screen pixels
    uint64_t key;        // FNV-1a of the downscaled source and the parameters
    uint64_t used;
    std::vector<uint32_t> colours;
};
static std::mutex gOwnLock;
static OwnCache gOwnCache[8];
static OwnCache gOwnTileCache[32];   // sdftiles' own
static uint64_t gOwnUse;

struct OwnShape {        // a platter's rounded rect in screen pixels: centre, half sizes less the corner, corner
    float mx, my, hx, hy, corner;
    OwnShape(long x0, long y0, long x1, long y1) : OwnShape(x0, y0, x1, y1, gOwnCorner) {}
    OwnShape(long x0, long y0, long x1, long y1, float wanted)
    {
        mx = (x0 + x1) / 2.0f, my = (y0 + y1) / 2.0f;
        corner = std::min({wanted, (x1 - x0) / 2.0f, (y1 - y0) / 2.0f});
        hx = (x1 - x0) / 2.0f - corner, hy = (y1 - y0) / 2.0f - corner;
    }
    float distance(float px, float py) const   // signed, to its edge (negative inside)
    {
        float qx = fabsf(px - mx) - hx, qy = fabsf(py - my) - hy;
        float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
        return (ox > 0 || oy > 0 ? sqrtf(ox * ox + oy * oy) : std::max(qx, qy)) - corner;
    }
};

// Whether the window covers a platter (header of 6.): points of it before the render and after.
struct OwnPoint {
    int32_t x, y;        // screen
    uint32_t before;     // what lay there before the render: own blur's glass, or the fill where it left the platter
};
struct OwnProbe {        // one platter's points: points[first, first + count)
    uint64_t key;
    long x0, y0, x1, y1; // the platter, screen pixels (for the log)
    unsigned first, count;
};
struct OwnSamples {
    std::vector<OwnProbe> probes;
    std::vector<OwnPoint> points;
};
struct OwnSeen {         // per window and entry, kept across composites
    uint32_t window;
    uint64_t key;
    uint8_t covered, streak;   // covered: two measures in a row found it covered (streak)
    uint64_t ns;               // the last measure
};
static OwnSeen gOwnSeen[64];   // under gOwnLock

static bool ownCovered(uint32_t window, uint64_t key)
{
    std::lock_guard<std::mutex> hold(gOwnLock);
    for (const OwnSeen &seen : gOwnSeen)
        if (seen.window == window && seen.key == key)
            return seen.covered;
    return false;
}

// Up to about 256 points of a platter, 4 pixels or more inside its edge (past the rim), within the rect rendered, with what lies
// there now; none if fewer than 16.
static void ownSample(OwnSamples &samples, uint64_t key, const uint8_t *pixels, size_t rowBytes, long left, long top, long width,
                      long height, long x0, long y0, long x1, long y1)
{
    long ix0 = std::max(x0, left), iy0 = std::max(y0, top), ix1 = std::min(x1, left + width), iy1 = std::min(y1, top + height);
    if (ix1 - ix0 < 8 || iy1 - iy0 < 8)
        return;
    long step = std::max(4L, long(ceil(sqrt(double(ix1 - ix0) * double(iy1 - iy0) / 256))));
    OwnShape shape(x0, y0, x1, y1);
    OwnProbe probe = {key, x0, y0, x1, y1, unsigned(samples.points.size()), 0};
    for (long y = iy0 + step / 2; y < iy1; y += step)
        for (long x = ix0 + step / 2; x < ix1; x += step)
            if (shape.distance(x + 0.5f, y + 0.5f) < -4) {
                samples.points.push_back({int32_t(x), int32_t(y),
                                          *reinterpret_cast<const uint32_t *>(pixels + (y - top) * rowBytes + (x - left) * 4)});
                probe.count++;
            }
    if (probe.count >= 16)
        samples.probes.push_back(probe);
    else
        samples.points.resize(probe.first);
}

// After the render, per platter sampled: points within 2 a channel of what lay there are untouched, where the window lets the
// platter show (counted where what lay there is neither near white nor near black, which a window's own white or black would
// match by chance: gp13's wallpaper and the tint make bright platters); where it draws, a translucent window still follows what
// lay below: the slope of luma after against before (when before varies: a variance of 25 or more). Covered: under 5% untouched
// and a slope under 0.25; two such measures in a row and ownBlur leaves the entry; one that is not, and it blurs it again.
static void ownMeasure(uint32_t window, const OwnSamples &samples, const uint8_t *pixels, size_t rowBytes, long left, long top)
{
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    auto luma = [](uint32_t c) { return 0.0722 * (c & 0xff) + 0.7152 * (c >> 8 & 0xff) + 0.2126 * (c >> 16 & 0xff); };   // B, G, R
    for (const OwnProbe &probe : samples.probes) {
        unsigned same = 0, plain = 0;
        double sb = 0, sa = 0, sbb = 0, sba = 0;
        for (unsigned k = probe.first; k < probe.first + probe.count; k++) {
            const OwnPoint &point = samples.points[k];
            uint32_t after = *reinterpret_cast<const uint32_t *>(pixels + (point.y - top) * rowBytes + (point.x - left) * 4);
            int diff = 0, low = 255, high = 0;
            for (int c = 0; c < 3; c++) {
                int was = point.before >> (8 * c) & 0xff;
                diff = std::max(diff, abs(int(after >> (8 * c) & 0xff) - was)), low = std::min(low, was), high = std::max(high, was);
            }
            bool telling = low < 245 && high > 8;
            plain += telling, same += telling && diff <= 2;
            double b = luma(point.before), a = luma(after);
            sb += b, sa += a, sbb += b * b, sba += b * a;
        }
        double n = probe.count, mb = sb / n, variance = sbb / n - mb * mb;
        double slope = variance >= 25 ? (sba / n - mb * (sa / n)) / variance : 0, untouched = plain >= 16 ? double(same) / plain : 0;
        int verdict = untouched >= 0.05 ? 0 : variance < 25 ? -1 : slope >= 0.25 ? 0 : 1;   // shows, cannot tell, covered
        if (verdict < 0)
            continue;
        bool was, covered;
        {
            std::lock_guard<std::mutex> hold(gOwnLock);
            OwnSeen *slot = nullptr;
            for (OwnSeen &seen : gOwnSeen)
                if (seen.window == window && seen.key == probe.key)
                    slot = &seen;
            if (!slot) {
                slot = &gOwnSeen[0];
                for (OwnSeen &seen : gOwnSeen)
                    if (seen.ns < slot->ns)
                        slot = &seen;
                *slot = {window, probe.key, 0, 0, now};
            }
            was = slot->covered;
            slot->streak = verdict ? uint8_t(std::min(slot->streak + 1, 255)) : 0;
            slot->covered = slot->streak >= 2;
            slot->ns = now;
            covered = slot->covered;
        }
        if (gGlassLog && was != covered)
            fprintf(stderr, "AVFSoftMetal: %s: glass: own blur window %u platter %ld,%ld %ldx%ld %s (untouched %.0f%%, slope %.2f%s)\n",
                    getprogname(), window, probe.x0, probe.y0, probe.x1 - probe.x0, probe.y1 - probe.y0,
                    covered ? "covered by the window: left from now" : "shows again: blurred", untouched * 100, slope,
                    variance < 25 ? ", below too even" : "");
    }
}

// How a platter's glass looks: its corner, tint and saturation, its light edge (the mix toward white within 1.5 and 3 pixels of
// the edge), the blur's radius, and the cache it keeps (own blur's platters, or sdftiles' tiles).
struct OwnStyle {
    float corner, tint, saturation, rim, rimInner;
    double radius;
    OwnCache *cache;
    size_t slots;
};
struct OwnGlass {        // one platter's glass colours, over the part of it within the rect rendered
    long x0, y0, x1, y1, wx0, wy0, wx1, wy1;
    float corner;
    bool blurred;        // false: taken from the cache
    std::vector<uint32_t> colours;
};

// The glass of one backdrop from pixels (BGRA, opaque: the fill), which hold the screen rect left, top, width by height; x0..x1,
// y0..y1 is the platter in screen pixels, and part of it lies within the rect.
static void ownGlass(const uint8_t *pixels, size_t rowBytes, long left, long top, long width, long height, long x0, long y0, long x1,
                     long y1, const OwnStyle &style, uint32_t window, bool cache, OwnGlass &out)
{
    long wx0 = std::max(x0, left), wy0 = std::max(y0, top), wx1 = std::min(x1, left + width), wy1 = std::min(y1, top + height);
    out.x0 = x0, out.y0 = y0, out.x1 = x1, out.y1 = y1, out.wx0 = wx0, out.wy0 = wy0, out.wx1 = wx1, out.wy1 = wy1;
    out.corner = style.corner, out.blurred = true;
    double r = style.radius >= 1 && style.radius <= 96 ? style.radius : 24;
    long f = r >= 8 ? 4 : 2, reach = long(ceil(r));
    long sx0 = std::max(x0 - reach, left), sy0 = std::max(y0 - reach, top);   // what the blur reads: the platter and its reach
    long sx1 = std::min(x1 + reach, left + width), sy1 = std::min(y1 + reach, top + height);
    long sw = (sx1 - sx0 + f - 1) / f, sh = (sy1 - sy0 + f - 1) / f;
    std::vector<float> small(size_t(sw * sh * 3)), spare(small.size());
    uint64_t key = 14695981039346656037ull;
    for (long j = 0; j < sh; j++)
        for (long i = 0; i < sw; i++) {
            unsigned sum[3] = {}, n = 0;
            for (long y = sy0 + j * f; y < std::min(sy0 + (j + 1) * f, sy1); y++)
                for (long x = sx0 + i * f; x < std::min(sx0 + (i + 1) * f, sx1); x++, n++) {
                    const uint8_t *p = pixels + (y - top) * rowBytes + (x - left) * 4;
                    sum[0] += p[0], sum[1] += p[1], sum[2] += p[2];
                }
            for (int c = 0; c < 3; c++) {
                small[size_t((j * sw + i) * 3 + c)] = n ? float(sum[c]) / n : 0;
                key = (key ^ (n ? sum[c] / n : 0)) * 1099511628211ull;
            }
        }
    uint64_t values[] = {uint64_t(x0), uint64_t(y0), uint64_t(x1), uint64_t(y1), uint64_t(wx0), uint64_t(wy0), uint64_t(wx1),
                         uint64_t(wy1), uint64_t(r * 16), uint64_t(style.corner * 16), uint64_t(style.tint * 1024),
                         uint64_t(style.saturation * 1024), uint64_t(style.rim * 1024), uint64_t(style.rimInner * 1024)};
    for (uint64_t value : values)
        key = (key ^ value) * 1099511628211ull;
    std::vector<uint32_t> &colours = out.colours;
    if (cache) {
        std::lock_guard<std::mutex> hold(gOwnLock);
        for (size_t k = 0; k < style.slots; k++) {
            OwnCache &entry = style.cache[k];
            if (entry.window == window && entry.key == key && entry.x0 == wx0 && entry.y0 == wy0 && entry.x1 == wx1 && entry.y1 == wy1) {
                colours = entry.colours, entry.used = ++gOwnUse, out.blurred = false;
                break;
            }
        }
    }
    if (!out.blurred)
        return;
    OwnShape shape(x0, y0, x1, y1, style.corner);
    auto byte = [](float value) { return uint32_t(value <= 0 ? 0 : value >= 255 ? 255 : value + 0.5f); };
    long b = std::max(1L, lround(r / f - 0.5));   // three box passes of 2b + 1: a gaussian of sigma about r / f
    for (int pass = 0; pass < 3; pass++)
        for (int axis = 0; axis < 2; axis++) {
            long n = axis ? sh : sw, lines = axis ? sw : sh;
            for (long line = 0; line < lines; line++)
                for (int c = 0; c < 3; c++) {
                    auto at = [&](long k) -> size_t {
                        k = std::min(std::max(k, 0L), n - 1);
                        return size_t(((axis ? k * sw + line : line * sw + k)) * 3 + c);
                    };
                    float sum = 0;
                    for (long k = -b; k <= b; k++)
                        sum += small[at(k)];
                    for (long k = 0; k < n; k++) {
                        spare[at(k)] = sum / float(2 * b + 1);
                        sum += small[at(k + b + 1)] - small[at(k - b)];
                    }
                }
            small.swap(spare);
        }
    colours.resize(size_t((wx1 - wx0) * (wy1 - wy0)));
    float tint = style.tint, saturation = style.saturation;
    for (long y = wy0; y < wy1; y++) {
        float v = (y - sy0 + 0.5f) / f - 0.5f;   // bilinear in the small image
        long j0 = std::min(std::max(long(floorf(v)), 0L), sh - 1), j1 = std::min(j0 + 1, sh - 1);
        float fv = std::min(std::max(v - j0, 0.0f), 1.0f);
        const float *row0 = &small[size_t(j0 * sw * 3)], *row1 = &small[size_t(j1 * sw * 3)];
        uint32_t *line = &colours[size_t((y - wy0) * (wx1 - wx0))];
        for (long x = wx0; x < wx1; x++) {
            float u = (x - sx0 + 0.5f) / f - 0.5f;
            long i0 = std::min(std::max(long(floorf(u)), 0L), sw - 1), i1 = std::min(i0 + 1, sw - 1);
            float fu = std::min(std::max(u - i0, 0.0f), 1.0f), rgb[3];
            for (int c = 0; c < 3; c++)
                rgb[c] = (row0[i0 * 3 + c] * (1 - fu) + row0[i1 * 3 + c] * fu) * (1 - fv) +
                         (row1[i0 * 3 + c] * (1 - fu) + row1[i1 * 3 + c] * fu) * fv;
            float luma = 0.0722f * rgb[0] + 0.7152f * rgb[1] + 0.2126f * rgb[2];   // B, G, R
            float d = shape.distance(x + 0.5f, y + 0.5f), rim = d > -1.5f ? style.rim : d > -3 ? style.rimInner : 0;   // a light edge
            uint32_t colour = 0xff000000;
            for (int c = 0; c < 3; c++) {
                float value = (luma + (rgb[c] - luma) * saturation) * (1 - tint) + 255 * tint;
                colour |= byte(value * (1 - rim) + 255 * rim) << (8 * c);
            }
            line[x - wx0] = colour;
        }
    }
    if (cache && colours.size() <= 512 * 1024) {
        std::lock_guard<std::mutex> hold(gOwnLock);
        OwnCache *slot = &style.cache[0];
        for (size_t k = 0; k < style.slots; k++)
            if (style.cache[k].used < slot->used)
                slot = &style.cache[k];
        slot->window = window, slot->x0 = wx0, slot->y0 = wy0, slot->x1 = wx1, slot->y1 = wy1, slot->key = key;
        slot->used = ++gOwnUse, slot->colours = colours;
    }
}

// The glass drawn over pixels, its rounded edge mixed with what lies there.
static void ownComposite(uint8_t *pixels, size_t rowBytes, long left, long top, const OwnGlass &glass)
{
    OwnShape shape(glass.x0, glass.y0, glass.x1, glass.y1, glass.corner);
    auto byte = [](float value) { return uint32_t(value <= 0 ? 0 : value >= 255 ? 255 : value + 0.5f); };
    for (long y = glass.wy0; y < glass.wy1; y++) {
        auto *line = reinterpret_cast<uint32_t *>(pixels + (y - top) * rowBytes);
        const uint32_t *glassRow = &glass.colours[size_t((y - glass.wy0) * (glass.wx1 - glass.wx0))];
        for (long x = glass.wx0; x < glass.wx1; x++) {
            float cover = std::min(std::max(0.5f - shape.distance(x + 0.5f, y + 0.5f), 0.0f), 1.0f);
            if (cover <= 0)
                continue;
            uint32_t colour = glassRow[x - glass.wx0], below = line[x - left], out = 0xff000000;
            if (cover >= 1)
                out = colour;
            else
                for (int c = 0; c < 3; c++)
                    out |= byte(((below >> (8 * c)) & 0xff) * (1 - cover) + ((colour >> (8 * c)) & 0xff) * cover) << (8 * c);
            line[x - left] = out;
        }
    }
}

// The glass of one backdrop over pixels: own blur's platter. True if it blurred (false: taken from the cache).
static bool ownBlurOne(uint8_t *pixels, size_t rowBytes, long left, long top, long width, long height, long x0, long y0, long x1,
                       long y1, double radius, uint32_t window, bool cache)
{
    OwnStyle style = {gOwnCorner, gOwnTint, gOwnSaturation, 0.35f, 0.12f, radius, gOwnCache, 8};
    OwnGlass glass;
    ownGlass(pixels, rowBytes, left, top, width, height, x0, y0, x1, y1, style, window, cache, glass);
    ownComposite(pixels, rowBytes, left, top, glass);
    return glass.blurred;
}

struct OwnTile {         // a tile in screen pixels
    long x0, y0, x1, y1;
    float corner;
};

// sdftiles: an entry's tiles, each tile's glass from what lies below them all, then all drawn. True if one blurred; drawn counts
// the tiles within the rect rendered.
static bool ownTiles(uint8_t *pixels, size_t rowBytes, long left, long top, long width, long height, const std::vector<OwnTile> &tiles,
                     uint32_t window, bool cache, unsigned *drawn)
{
    std::vector<OwnGlass> glass;
    glass.reserve(tiles.size());
    for (const OwnTile &tile : tiles) {
        if (tile.x1 <= left || tile.y1 <= top || tile.x0 >= left + width || tile.y0 >= top + height)
            continue;
        OwnStyle style = {tile.corner, gTileTint, gOwnSaturation, gTileRim, gTileRim / 3, gTileBlur, gOwnTileCache, 32};
        glass.emplace_back();
        ownGlass(pixels, rowBytes, left, top, width, height, tile.x0, tile.y0, tile.x1, tile.y1, style, window, cache, glass.back());
    }
    bool blurred = false;
    for (const OwnGlass &one : glass) {
        ownComposite(pixels, rowBytes, left, top, one);
        blurred |= one.blurred;
    }
    *drawn = unsigned(glass.size());
    return blurred;
}

// layerlog (header of 6.): what a glass window's layers carry.
static bool gLayerLog;
static constexpr unsigned kLayerLines = 100, kLayerVisits = 512, kLayerDepth = 32;
struct LayerDump {
    uint32_t window;
    const int32_t *bounds;   // as ownBlur's
    bool down;
    unsigned visited, printed, more;
    unsigned nodes, hosted;  // layer nodes walked; those whose layer the walk had not reached (a hosted context's root)
    std::set<const char *> seen;   // the layers walked
};

static bool layerLogDue(uint32_t window)   // its first composite, then at most every 2 s, 8 times a window
{
    static std::mutex lock;
    static struct { uint32_t window; uint64_t ns; unsigned times; } slots[8];
    std::lock_guard<std::mutex> hold(lock);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    auto *slot = &slots[0];
    bool own = false;
    for (auto &entry : slots)
        if (entry.window == window) {
            slot = &entry, own = true;
            break;
        }
    if (!own) {
        for (auto &entry : slots)
            if (entry.ns < slot->ns)
                slot = &entry;
        *slot = {window, 0, 0};
    }
    if (slot->times >= 8 || (slot->times && now - slot->ns < 2000000000ull))
        return false;
    slot->ns = now, slot->times++;
    return true;
}

static void layerAtoms(const char *array, char *out, size_t size)   // a TypedArray<Filter>'s type atoms (0xffff at most), 3; "-" none
{
    snprintf(out, size, "-");
    uint32_t n = array ? *reinterpret_cast<const uint32_t *>(array + 0x10) : 0;
    size_t used = 0;
    for (uint32_t i = 0; i < n && i < 3; i++) {
        const char *filter = reinterpret_cast<const char *const *>(array + 0x18)[i];
        int k = snprintf(out + used, size - used, "%s%#x", i ? "," : "", filter ? std::min(*reinterpret_cast<const uint32_t *>(filter + 0x28), 0xffffu) : 0u);
        if (k < 0 || used + k >= size)
            break;
        used += k;
    }
    if (n > 3 && used + 1 < size)
        out[used] = '+', out[used + 1] = 0;
}

static void layerVisit(const char *layer, const char *parent, const SdfMat &parentToRoot, unsigned depth, LayerDump &dump)
{
    if (++dump.visited > kLayerVisits)
        return;
    dump.seen.insert(layer);
    SdfMat toRoot = parent ? sdfMul(sdfFrame(layer, parent), parentToRoot) : parentToRoot;
    const char *ext = *reinterpret_cast<const char *const *>(layer + 0x88);
    const char *contents = *reinterpret_cast<const char *const *>(layer + 0x68);
    const char *compositing = ext ? *reinterpret_cast<const char *const *>(ext + 0x58) : nullptr;
    const char *filters = ext ? *reinterpret_cast<const char *const *>(ext + 0x60) : nullptr;
    const char *background = ext ? *reinterpret_cast<const char *const *>(ext + 0x68) : nullptr;
    unsigned opacity = *reinterpret_cast<const uint8_t *>(layer + 0x24);
    bool hidden = *reinterpret_cast<const uint8_t *>(layer + 0x2d) & 8;
    if (contents || compositing || filters || background || hidden || !opacity) {
        if (dump.printed < kLayerLines) {
            double x = *reinterpret_cast<const double *>(layer + 0x48), y = *reinterpret_cast<const double *>(layer + 0x50);
            double w = *reinterpret_cast<const double *>(layer + 0x58), h = *reinterpret_cast<const double *>(layer + 0x60);
            double minX = 1e18, minY = 1e18, maxX = -1e18, maxY = -1e18;
            bool mapped = std::isfinite(x) && std::isfinite(y) && std::isfinite(w) && std::isfinite(h);
            const double cx[4] = {x, x + w, x, x + w}, cy[4] = {y, y, y + h, y + h};
            for (int i = 0; i < 4 && mapped; i++) {
                double px, py;
                mapped = sdfApply(toRoot, cx[i], cy[i], &px, &py) && fabs(px) < 1e6 && fabs(py) < 1e6;
                minX = std::min(minX, px), maxX = std::max(maxX, px), minY = std::min(minY, py), maxY = std::max(maxY, py);
            }
            long x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            if (mapped) {
                x0 = lround(dump.bounds[0] + minX), x1 = lround(dump.bounds[0] + maxX);
                y0 = dump.down ? lround(dump.bounds[2] + minY) : lround(dump.bounds[3] + 1 - maxY);
                y1 = y0 + lround(maxY - minY);
            }
            char contentsText[8] = "-", compositingText[16] = "-", filterText[40], backgroundText[40];
            if (contents)
                snprintf(contentsText, sizeof contentsText, "%#x", *reinterpret_cast<const uint8_t *>(contents + 0xc));
            if (compositing)
                snprintf(compositingText, sizeof compositingText, "%#x", std::min(*reinterpret_cast<const uint32_t *>(compositing + 0x28),
                                                                                  0xffffu));
            layerAtoms(filters, filterText, sizeof filterText);
            layerAtoms(background, backgroundText, sizeof backgroundText);
            fprintf(stderr, "AVFSoftMetal: %s: layers window %u: %u d%u %ld,%ld %ldx%ld%s op %u%s sub %d cont %s comp %s filt %s bg %s\n",
                    getprogname(), dump.window, dump.visited, depth, x0, y0, x1 - x0, y1 - y0, mapped ? "" : "?", opacity,
                    hidden ? " hidden" : "", sdfType(layer), contentsText, compositingText, filterText, backgroundText);
            dump.printed++;
        } else {
            dump.more++;
        }
    }
    const char *list = *reinterpret_cast<const char *const *>(layer + 0x70);
    if (!list || depth + 1 >= kLayerDepth)
        return;
    bool single = *reinterpret_cast<const uint32_t *>(layer + 0xc) & 0x2000;
    uint32_t n = single ? 1 : *reinterpret_cast<const uint32_t *>(list + 0x10);
    for (uint32_t i = 0; i < n && dump.visited < kLayerVisits; i++)
        if (const char *child = single ? list : reinterpret_cast<const char *const *>(list + 0x18)[i])
            layerVisit(child, layer, toRoot, depth + 1, dump);
}

// The layer nodes under node, depth first (cpu-speed: the layerlog follow-up). gp24o's Control Center walked 5 layers: the window's
// own layer tree (its sublayers) ends at the layer that hosts Control Center's context, whose layers are another tree. The
// update's layer nodes span both (the backdrop's node sat 9 nodes below the top): LayerNode keeps its sublayer nodes in a list
// headed in the node itself, as LayerNode::hit_test_sublayers_ walks it. A node whose layer the
// walk has not reached starts a layer walk of its own (a hosted context's root), placed by the node (sdfToRoot).
static void layerNodes(const char *node, unsigned depth, LayerDump &dump)
{
    if (++dump.nodes > kLayerVisits)
        return;
    const char *layer = *reinterpret_cast<const char *const *>(node + 0x20);
    if (layer && !dump.seen.count(layer) && dump.visited < kLayerVisits) {
        dump.hosted++;
        layerVisit(layer, nullptr, sdfToRoot(node), depth, dump);
    }
    if (depth + 1 >= kLayerDepth)
        return;
    const char *head = node + 0x60;
    for (const char *child = *reinterpret_cast<const char *const *>(node + 0x68); child && child != head && dump.nodes < kLayerVisits;
         child = *reinterpret_cast<const char *const *>(child + 8))
        layerNodes(child, depth + 1, dump);
}

// The window's layers from the root above node (the topmost layer node with a layer), as layerVisit prints them, then those of the
// contexts it hosts (layerNodes).
static void layerLog(const char *node, uint32_t window, const int32_t *bounds, bool down)
{
    const char *top = nullptr;
    unsigned depth = 0;
    for (const char *n = node; n && depth < 256; n = *reinterpret_cast<const char *const *>(n + 0x58), depth++)
        if (*reinterpret_cast<const char *const *>(n + 0x20))
            top = n;
    if (!top)
        return;
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    LayerDump dump = {window, bounds, down, 0, 0, 0, 0, 0, {}};
    layerVisit(*reinterpret_cast<const char *const *>(top + 0x20), nullptr, sdfToRoot(top), 0, dump);
    layerNodes(top, 0, dump);
    fprintf(stderr, "AVFSoftMetal: %s: layers window %u: %u walked (%u nodes up), %u printed, %u more%s; %u nodes, %u hosted; %.1f ms\n",
            getprogname(), window, std::min(dump.visited, kLayerVisits), depth, dump.printed, dump.more,
            dump.visited > kLayerVisits ? ", more than 512 layers" : "", std::min(dump.nodes, kLayerVisits), dump.hosted,
            (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e6);
}

// ownblur over pixels (BGRA, the screen rect left, top, width by height) before CA renders the window onto them (header of 6.).
// bounds: the layer source's (x, max x, y, max y, inclusive), which with flipped gives the update's space. With samples (the glass
// render's; the probe passes none): the cache, the entries the window covers left alone, and their points kept for ownMeasure.
static OwnStats ownBlur(const void *update, const int32_t *bounds, bool flipped, uint8_t *pixels, size_t rowBytes, long left, long top,
                        long width, long height, uint32_t window, OwnSamples *samples)
{
    OwnStats stats = {};
    uint32_t count = std::max(backdropLayers(update), gWSAwareBackdrops ? gWSAwareBackdrops(update) : 0u);
    if (!gOwnBlur || !gAllBackdropInfo || !count || count > 200)
        return stats;
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    auto since = [](uint64_t from) { return (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / 1e6; };
    std::vector<BackdropEntry> entries(count + 16);   // zeroed; it writes one per backdrop layer at most (one per group), unbounded
    size_t found = std::min<uint64_t>(gAllBackdropInfo(update, entries.data()), count + 16);
    std::vector<OwnLayer> layers(found);
    bool walked = gOwnWalk && found && ownWalk(update, layers.data(), found) == found;   // else the platters are the bounds
    struct Platter {
        bool bounded, fits;   // fits: the platter is the layer's rect (ownPlatter), not the bounds
        CGRect rect;          // the update's space
        double scale, grown;
        const char *skip;     // why it is left
        uint64_t key;         // the entry, kept while its bounds are (a window that moves keeps them)
    };
    std::vector<Platter> platters(found);
    std::vector<SdfWalk> walks(gSdfTiles ? found : 0);   // sdftiles
    std::vector<std::vector<SdfTile>> tiles(gSdfTiles ? found : 0);
    uint64_t all = 14695981039346656037ull;   // the window's entries: when they change, glasslog prints them
    for (size_t i = 0; i < found; i++) {
        const BackdropEntry &entry = entries[i];
        const CGRect &b = entry.bounds;
        Platter &platter = platters[i];
        platter = {false, false, b, 1, 0, nullptr, 14695981039346656037ull};
        for (uint64_t value : {uint64_t(window), uint64_t(lround(b.origin.x)), uint64_t(lround(b.origin.y)),
                               uint64_t(lround(b.size.width)), uint64_t(lround(b.size.height)), entry.flags})
            platter.key = (platter.key ^ value) * 1099511628211ull;
        all = (all ^ platter.key) * 1099511628211ull;
        if (!(b.size.width >= 4 && b.size.height >= 4 && b.size.width <= 8192 && b.size.height <= 8192) || (walked && !layers[i].bounded))
            continue;   // no bounds (flags alone)
        platter.bounded = true;
        if (gOwnAll)
            continue;
        if (walked)
            platter.fits = ownPlatter(entry, layers[i], &platter.rect, &platter.scale, &platter.grown);
        if (!(entry.flags & 1) && !entry.merged)   // no windowServerAware layer in it, first or merged
            platter.skip = "in-window";
        if (gSdfTiles && walked && !platter.skip && (entry.flags & 8)) {   // a glass entry: its SDF elements as tiles
            walks[i] = sdfTiles(layers[i], tiles[i]);
            uint64_t seen = (14695981039346656037ull ^ walks[i].drawn ^ (uint64_t(walks[i].elements) << 16)) * 1099511628211ull;
            for (const SdfTile &tile : tiles[i])
                for (double value : {tile.rect.origin.x, tile.rect.origin.y, tile.rect.size.width, tile.rect.size.height, tile.corner})
                    seen = (seen ^ uint64_t(llround(value))) * 1099511628211ull;
            all = (all ^ seen) * 1099511628211ull;   // the log tells when they change
        }
    }
    auto mostly = [](const CGRect &a, const CGRect &b) {   // at least 90% of a in b (a platter springing past b: header of 6.)
        double w = std::min(a.origin.x + a.size.width, b.origin.x + b.size.width) - std::max(a.origin.x, b.origin.x);
        double h = std::min(a.origin.y + a.size.height, b.origin.y + b.size.height) - std::max(a.origin.y, b.origin.y);
        return w > 0 && h > 0 && w * h >= 0.9 * a.size.width * a.size.height;
    };
    for (size_t i = 0; i < found && !gOwnAll; i++) {   // a blur that most of a later glass entry over it lies in: under that glass
        for (size_t j = i + 1; j < found && platters[i].bounded && !platters[i].skip && !(entries[i].flags & 8); j++)
            if (platters[j].bounded && (entries[j].flags & 0xa) == 0xa && mostly(platters[j].rect, entries[i].bounds))
                platters[i].skip = "under glass";
        if (platters[i].bounded && !platters[i].skip && (entries[i].flags & 0xc) == 4 && entries[i].radius < 1 &&
            entries[i].maxRadius < 1)
            platters[i].skip = "radius 0";   // a blur of nothing: CA draws the backdrop as it is
    }
    if (gLayerLog && samples)   // layerlog: a window whose glass entry is 3 tiles or more
        for (size_t i = 0; i < tiles.size(); i++)
            if (tiles[i].size() >= 3 && layers[i].nodeCount && layers[i].nodes[0] && layerLogDue(window)) {
                layerLog(layers[i].nodes[0], window, bounds, flipped != gOwnFlip);
                break;
            }
    // glasslog: a window's entries when they change, at most once a second, and every 30 s (gp15: every composite, at 5 to 10 ms a
    // line of the guest console). Its own slot, or the one longest unused.
    static std::mutex lock;
    static struct { uint32_t window; uint64_t ns, entries; } told[16];
    bool tell = false;
    if (gGlassLog && found) {
        std::lock_guard<std::mutex> hold(lock);
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto *slot = &told[0];
        bool own = false;
        for (auto &entry : told)
            if (entry.window == window)
                slot = &entry, own = true;
        if (!own)
            for (auto &entry : told)
                if (entry.ns < slot->ns)
                    slot = &entry;
        uint64_t age = now - slot->ns;
        tell = !own || (slot->entries != all && age >= 1000000000ull) || age >= 30000000000ull;
        if (tell)
            *slot = {window, now, all};
    }
    bool down = flipped != gOwnFlip;   // the update's y goes down from the window's top
    auto screen = [&](const CGRect &c, long *x0, long *y0, long *x1, long *y1) {
        *x0 = lround(bounds[0] + c.origin.x), *x1 = lround(bounds[0] + c.origin.x + c.size.width);
        *y0 = down ? lround(bounds[2] + c.origin.y) : lround(bounds[3] + 1 - c.origin.y - c.size.height);
        *y1 = *y0 + lround(c.size.height);
    };
    for (size_t i = 0; i < found; i++) {
        const BackdropEntry &entry = entries[i];
        const Platter &platter = platters[i];
        if (!platter.bounded)
            continue;
        const CGRect &b = entry.bounds;
        long bx0, by0, bx1, by1, x0, y0, x1, y1;
        screen(b, &bx0, &by0, &bx1, &by1);
        screen(platter.rect, &x0, &y0, &x1, &y1);
        bool covered = !platter.skip && samples && !gOwnAll && ownCovered(window, platter.key);
        bool outside = x1 <= left || y1 <= top || x0 >= left + width || y0 >= top + height;
        if (tell && i < 8) {   // two lines, each under the console's 200 bytes
            uint64_t logged = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            fprintf(stderr, "AVFSoftMetal: %s: glass: own blur window %u entry %zu: bounds %.0f,%.0f %.0fx%.0f radius %.1f/%.1f flags "
                    "%#llx (%s%s%s)\n", getprogname(), window, i, b.origin.x, b.origin.y, b.size.width, b.size.height, entry.radius,
                    entry.maxRadius, (unsigned long long)entry.flags, entry.flags & 8 ? "glass" : entry.flags & 4 ? "blur" : "other filter",
                    entry.flags & 1 ? ", WindowServer-aware" : entry.merged ? ", WindowServer-aware merged in" : ", in-window",
                    entry.flags & 2 ? ", over an earlier entry" : "");
            fprintf(stderr, "AVFSoftMetal: %s: glass: own blur window %u entry %zu: screen %ld,%ld %ldx%ld, platter %ld,%ld %ldx%ld (margin "
                    "%.1f scale %.2f grown %.1f merged %llu%s): %s%s\n", getprogname(), window, i, bx0, by0, bx1 - bx0, by1 - by0, x0, y0,
                    x1 - x0, y1 - y0, walked ? layers[i].margin : 0.0, platter.scale, platter.grown, (unsigned long long)entry.merged,
                    gOwnAll ? ", ownblurall" : !walked ? ", no list" : !platter.fits ? ", at the bounds" : "",
                    platter.skip ? "left: " : covered ? "left: covered" : outside ? "outside the redraw" : "drawn",
                    platter.skip ? platter.skip : "");
            if (i < walks.size() && walks[i].tried) {   // sdftiles: the walk, then the first tiles on screen
                const SdfWalk &walk = walks[i];
                fprintf(stderr, "AVFSoftMetal: %s: glass: own blur window %u entry %zu: sdf: %u+%u layers, %u elements: %u drawn, %u hidden, "
                        "%u cut, %u empty; %s%s%s (%.3f ms)\n", getprogname(), window, i, walk.layers, walk.above, walk.elements, walk.drawn,
                        walk.hidden, walk.subtraction, walk.empty, walk.fail ? "platter kept (" : "tiles", walk.fail ? walk.fail : "",
                        walk.fail ? ")" : "", walk.ms);
                char line[112] = "";   // within the console's 200 bytes
                size_t used = 0, k = 0;
                for (; k < tiles[i].size() && k < 4; k++) {
                    long tx0, ty0, tx1, ty1;
                    screen(tiles[i][k].rect, &tx0, &ty0, &tx1, &ty1);
                    int n = snprintf(line + used, sizeof line - used, "%s%ld,%ld %ldx%ld r%.0f", k ? ", " : "", tx0, ty0, tx1 - tx0, ty1 - ty0,
                                     tiles[i][k].corner);
                    if (n < 0 || used + n >= sizeof line) {
                        line[used] = 0;
                        break;
                    }
                    used += n;
                }
                if (k)
                    fprintf(stderr, "AVFSoftMetal: %s: glass: own blur window %u entry %zu: tiles %s%s\n", getprogname(), window, i, line,
                            tiles[i].size() > k ? " ..." : "");
            }
            stats.logMs += since(logged);
        }
        if (platter.skip) {
            platter.skip[0] == 'i' ? stats.inWindow++ : platter.skip[0] == 'r' ? stats.flat++ : stats.under++;
            continue;
        }
        if (outside)
            continue;
        stats.entries++;
        uint64_t blurred = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        std::vector<OwnTile> onScreen;   // sdftiles: its tiles in screen pixels, in place of the platter
        if (i < tiles.size())
            for (const SdfTile &tile : tiles[i]) {
                long tx0, ty0, tx1, ty1;
                screen(tile.rect, &tx0, &ty0, &tx1, &ty1);
                onScreen.push_back({tx0, ty0, tx1, ty1, float(tile.corner)});
            }
        unsigned drawn = 0;
        if (covered)
            stats.covered++;
        else if (!onScreen.empty() ? ownTiles(pixels, rowBytes, left, top, width, height, onScreen, window, samples != nullptr, &drawn)
                                   : ownBlurOne(pixels, rowBytes, left, top, width, height, x0, y0, x1, y1, entry.radius, window,
                                                samples != nullptr))
            stats.blurred++;
        else
            stats.cached++;
        stats.tiles += drawn;
        uint64_t sampled = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        stats.blurMs += (sampled - blurred) / 1e6;
        if (samples && !gOwnAll) {
            ownSample(*samples, platter.key, pixels, rowBytes, left, top, width, height, x0, y0, x1, y1);
            stats.measureMs += since(sampled);
        }
    }
    double total = since(start);
    stats.ms = total - stats.logMs;
    stats.walkMs = std::max(stats.ms - stats.blurMs - stats.measureMs, 0.0);
    return stats;
}

// backdropfillauto: windows glassprobe found glass in, until a probe finds none (or 5 minutes without one: a window gone).
struct GlassAuto {
    uint32_t window;
    uint64_t until;
};
static GlassAuto gGlassAutoSet[8];
static std::mutex gGlassAutoLock;

static bool glassAutoHas(uint32_t window)
{
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    std::lock_guard<std::mutex> hold(gGlassAutoLock);
    for (const GlassAuto &entry : gGlassAutoSet)
        if (entry.window == window && entry.until > now)
            return true;
    return false;
}

static void glassAutoMark(uint32_t window, bool glass)
{
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    std::lock_guard<std::mutex> hold(gGlassAutoLock);
    GlassAuto *slot = &gGlassAutoSet[0];
    for (GlassAuto &entry : gGlassAutoSet)
        if (entry.window == window) {
            slot = &entry;
            break;
        } else if (entry.until < slot->until) {
            slot = &entry;
        }
    if (glass)
        *slot = {window, now + 300000000000ull};
    else if (slot->window == window)
        *slot = {};
}
static float gSubstitute[4] = {0.75f, 0.75f, 0.75f, 1.0f};
static void (*gSetSubstituteColor)(void *renderer, float r, float g, float b, float a);   // CARenderOGLSetBackdropSubstituteColor

struct GlassBelow {   // what lies below one glass window, kept across composites
    uint32_t window;
    IOSurfaceRef surface;
    uint64_t used;    // the last composite that used it
};
static GlassBelow gBelow[kGlassWindows];

struct Glass {        // a glass window of the composite running
    const void *layerKit, *update;
    uint32_t window, backdrops;
    long left, top, right, bottom;   // the screen pixels rendered (right and bottom exclusive)
    IOSurfaceRef below;
    long originX, originY;   // the screen position of below's first pixel: the framebuffer's, or with glassclip the rect's
    uint8_t state;    // 0 not rendered, 1 being rendered, 2 rendered, 3 left to CA
    uint8_t *pixels;
    size_t rowBytes;
    long format;
    unsigned fetches, served, ca;
    double belowMs, renderMs;
    double fillMs, caMs;      // of the render: the copy of the fill, CA's render onto it (own blur's in own)
    uint64_t wall;            // when the composite came to the window (its fill drawn): the time of day, in ms (UTC)
    double nextMs = -1;       // CA's next time for its update, after the update's own time (-1: none; animation watch)
    uint32_t flags;   // the window's feature flags (| 0x80, as the fetch)
    bool probed;      // taken by backdropfillauto (no backdrop layers)
    uint32_t ws;      // its WindowServer-aware backdrop layers
    bool invalidated; // and glassBegin invalidated them
    bool globalClear; // the render took CA's clear out of the global feature flags
    bool direct;      // rendered onto the fill through a current surface (backdropsurface)
    OwnStats own;     // ownblur onto its fill
    OwnSamples samples;   // its platters' points, measured after the render (ownMeasure)
};
static Glass gGlass[kGlassWindows];
static unsigned gGlassCount, gGlassReaders;   // readers: threads rendering into or copying from a Glass's pixels
static bool gGlassArmed;
static std::mutex gGlassLock;
static std::condition_variable gGlassDone;
static long gGlassDestX, gGlassDestY;   // the screen position of the framebuffer's first pixel (from the destination)
static bool gGlassClip;   // glassclip (cpu-speed): each nested pass composites only the rect its glass window reads (glassBegin)

// The speed log's (header of 6.): why a window's fetches went to CA, and per display composite the windows with glass
// glassBegin left to CA (gGlassLock) and the time CA took per window (gCAWindowLock), both cleared by speedEnd.
enum : uint8_t { kCAWhyMemo, kCAWhyMemoOff, kCAWhyBackdrops, kCAWhyGlassDeclined, kCAWhyOver, kCAWhyGrouped };
static const char *const kCAWhyText[] = {"memo's", "memo off", "backdrop layers, not filled", "its glass render declined",
                                         "over the glass windows", "in a group"};
static constexpr unsigned kNotFilledMost = 16;
struct NotFilled {
    unsigned count, glass, over, grouped;   // glass: the glass windows taken
    uint32_t window[kNotFilledMost];
    uint8_t why[kNotFilledMost];
};
static NotFilled gNotFilled;
struct CAWindowTime {
    uint32_t window, fetches;   // window 0: the windows past the table's end
    uint64_t ns;
    uint8_t why;                // of its first fetch to CA
};
static constexpr unsigned kCAWindowsMost = 16;
static std::mutex gCAWindowLock;
static CAWindowTime gCAWindows[kCAWindowsMost];
static unsigned gCAWindowCount;
static thread_local bool tGlassDeclined;   // glassServe found the fetch's window among the glass windows and left the fetch to CA

static uint8_t caWhy(const FetchCall &call, uint32_t window)
{
    if (tGlassDeclined)
        return kCAWhyGlassDeclined;
    {
        std::lock_guard<std::mutex> hold(gGlassLock);
        for (unsigned i = 0; i < gNotFilled.count; i++)
            if (gNotFilled.window[i] == window)
                return gNotFilled.why[i];
    }
    return call.backdrops ? kCAWhyBackdrops : gMemoOn ? kCAWhyMemo : kCAWhyMemoOff;
}

static void caWindowCount(const FetchCall &call, uint32_t window, uint64_t ns)
{
    uint8_t why = caWhy(call, window);
    std::lock_guard<std::mutex> hold(gCAWindowLock);
    CAWindowTime *slot = nullptr;
    for (unsigned i = 0; i < gCAWindowCount && !slot; i++)
        if (gCAWindows[i].window == window)
            slot = &gCAWindows[i];
    if (!slot && gCAWindowCount < kCAWindowsMost - 1)
        slot = &gCAWindows[gCAWindowCount++], *slot = {window, 0, 0, why};
    if (!slot) {   // the last slot: the rest together
        slot = &gCAWindows[kCAWindowsMost - 1];
        if (gCAWindowCount < kCAWindowsMost)
            gCAWindowCount = kCAWindowsMost, *slot = {0, 0, 0, why};
    }
    slot->fetches++, slot->ns += ns;
}

// After a slow composite's lines: the window whose CA fetches took the most thread-ms, why, and of how many windows CA rendered
// (the table's last slot counts the rest as one); under 200 bytes.
static void caWindowLine(uint64_t serial)
{
    CAWindowTime most = {};
    unsigned windows;
    {
        std::lock_guard<std::mutex> hold(gCAWindowLock);
        windows = gCAWindowCount;
        for (unsigned i = 0; i < gCAWindowCount; i++)
            if (gCAWindows[i].ns > most.ns)
                most = gCAWindows[i];
    }
    NotFilled notFilled;
    {
        std::lock_guard<std::mutex> hold(gGlassLock);
        notFilled = gNotFilled;
    }
    if (!most.fetches)
        return;
    fprintf(stderr, "AVFSoftMetal: %s: speed: #%llu: CA most: window %u, %u fetches %.0f ms (%s) of %u; %u glass, %u over, %u grouped\n",
            getprogname(), (unsigned long long)serial, most.window, most.fetches, std::min(most.ns / 1e6, 999999.0),
            kCAWhyText[most.why], windows, notFilled.glass, notFilled.over, notFilled.grouped);
}

static void caWindowsClear()
{
    {
        std::lock_guard<std::mutex> hold(gCAWindowLock);
        gCAWindowCount = 0;
    }
    std::lock_guard<std::mutex> hold(gGlassLock);
    gNotFilled = NotFilled();
}

static bool glassLogLine()
{
    static std::atomic<uint64_t> second;
    static std::atomic<int> lines;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000;
    if (second.exchange(now) != now)
        lines = 0;
    return lines++ < 20;
}

// The built-in defaults (header of 6.). A flag's file, under gFlagDir.
static const char *gFlagDir = "/var/db";

static FILE *flagOpen(const char *name)
{
    char path[160];
    snprintf(path, sizeof path, "%s/AVFSoftMetal.%s", gFlagDir, name);
    return fopen(path, "r");
}

static bool flagFile(const char *name)
{
    char path[160];
    snprintf(path, sizeof path, "%s/AVFSoftMetal.%s", gFlagDir, name);
    return !access(path, F_OK);
}

static bool defaultsOff() { return flagFile("nodefaults"); }

static bool flagOrDefault(const char *name)   // its file, or on unless no<name> or nodefaults
{
    char off[64];
    snprintf(off, sizeof off, "no%s", name);
    return flagFile(name) || (!flagFile(off) && !defaultsOff());
}

static bool wsBackdropsWanted(bool surface)   // invalidate the WindowServer-aware backdrops (glassInvalidateWS)? Not by default
{
    return flagFile("wsbackdrops") || (defaultsOff() && surface && !flagFile("nowsbackdrops"));
}

// The animation watch (header of 6.). CA times are CACurrentMediaTime's seconds (mach absolute time, as
// CLOCK_UPTIME_RAW).
static bool gAnimWatch;
static double (*gUpdateNextTime)(const void *update);   // CARenderUpdateGetNextTime
static double (*gUpdateTime)(const void *update);       // CARenderUpdateGetTime
static double (*gMediaTime)();                          // CACurrentMediaTime
static constexpr double kNoNext = 1e300;
struct AnimNow {   // the composite running: its earliest next time, and the windows that have one
    uint64_t serial;
    double next, time;
    uint32_t window, windows[8];
    unsigned count;
};
struct AnimLatest {   // the last composite with a next time
    uint64_t serial, dueNs;   // CLOCK_UPTIME_RAW
    uint32_t window;
    double aheadMs;
};
static std::mutex gAnimLock;
static AnimNow gAnimNow;
static AnimLatest gAnimLatest;
static bool gAnimArmed;
static uint64_t gAnimSaid;   // the last stall line (at most one in 2 s)
static thread_local const void *tAnimUpdate;
static thread_local uint64_t tAnimSerial;

static double animNext(const void *update, double *time)   // CA's next time (kNoNext: none) and the update's own
{
    *time = gUpdateTime ? gUpdateTime(update) : 0;
    double next = gUpdateNextTime ? gUpdateNextTime(update) : kNoNext;
    return std::isfinite(next) && next > *time - 60 && next < *time + 3600 ? next : kNoNext;   // more than an hour off: none
}

static double animAhead(const void *update)   // ms from the update's time to CA's next time; -1 if none
{
    if (!gAnimWatch || !update)
        return -1;
    double time, next = animNext(update, &time);
    return next >= kNoNext ? -1 : std::max(next - time, 0.0) * 1000;
}

static void animNote(void *update, uint32_t window)
{
    uint64_t serial = gCompositeSerial.load(std::memory_order_relaxed);
    if (!gAnimWatch || !update || (update == tAnimUpdate && serial == tAnimSerial))   // once per thread, update and composite
        return;
    tAnimUpdate = update, tAnimSerial = serial;
    double time, next = animNext(update, &time);
    if (next >= kNoNext)
        return;
    std::lock_guard<std::mutex> hold(gAnimLock);
    if (gAnimNow.serial != serial)
        gAnimNow = {serial, kNoNext, 0, 0, {}, 0};
    bool known = false;
    for (unsigned i = 0; i < gAnimNow.count; i++)
        known |= gAnimNow.windows[i] == window;
    if (!known && gAnimNow.count < 8)
        gAnimNow.windows[gAnimNow.count++] = window;
    if (next < gAnimNow.next)
        gAnimNow.next = next, gAnimNow.time = time, gAnimNow.window = window;
}

static void animArm(uint64_t atNs);

static void animFire()
{
    AnimLatest latest;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    {
        std::lock_guard<std::mutex> hold(gAnimLock);
        latest = gAnimLatest;
        if (gComposites.load(std::memory_order_relaxed) != latest.serial || !latest.serial) {   // composites after it
            gAnimArmed = false;
            return;
        }
        if (now < latest.dueNs + 150000000ull) {   // a later composite moved the time
            animArm(latest.dueNs + 150000000ull);
            return;
        }
        gAnimArmed = false;
        gAnimLatest.serial = 0;   // said once
        if (now - gAnimSaid < 2000000000ull)
            return;
        gAnimSaid = now;
    }
    fprintf(stderr, "AVFSoftMetal: %s: anim: no composite since #%llu: window %u wanted its next frame %.0f ms after it, %.0f ms ago\n",
            getprogname(), (unsigned long long)latest.serial, latest.window, latest.aheadMs, (now - latest.dueNs) / 1e6);
}

static void animArm(uint64_t atNs)   // gAnimLock held
{
    gAnimArmed = true;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(atNs > now ? atNs - now : 0)),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ animFire(); });
}

static void animEnd(uint64_t serial)   // after each composite
{
    if (!gAnimWatch)
        return;
    AnimNow anim;
    {
        std::lock_guard<std::mutex> hold(gAnimLock);
        anim = gAnimNow;
        if (anim.serial != serial || anim.next >= kNoNext)
            return;
        double now = gMediaTime ? gMediaTime() : anim.time;
        uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        gAnimLatest = {serial, nowNs + uint64_t(std::max(anim.next - now, 0.0) * 1e9), anim.window, (anim.next - anim.time) * 1000};
        if (!gAnimArmed)
            animArm(gAnimLatest.dueNs + 150000000ull);
    }
    if (gGlassLog && glassLogLine()) {
        char windows[64] = "";
        for (unsigned i = 0, used = 0; i < anim.count && used + 12 < sizeof windows; i++)
            used += snprintf(windows + used, sizeof windows - used, "%s%u", i ? " " : "", anim.windows[i]);
        fprintf(stderr, "AVFSoftMetal: %s: anim: composite #%llu: window %u's next frame %.0f ms after its update; windows with one: %s\n",
                getprogname(), (unsigned long long)serial, anim.window, (anim.next - anim.time) * 1000, windows);
    }
}

// rendersample (header of 6.).
static unsigned gSampleMs;   // 0: off; else report renders that took at least this
static constexpr unsigned kSampleSlots = 8, kSamples = 400, kSampleDepth = 14;
// Whether a slow render worked or stood still (avf/docs/reports/glass-parity-summary.md): gp20o's slow renders had most of their
// samples at one pc. Taken at the first sample and after the render: the render thread's CPU time, the task's faults and page-ins,
// the system's decompressions and swap-ins (HOST_VM_INFO64), and all CPUs' ticks (PROCESSOR_CPU_LOAD_INFO). A thread that ran the
// whole time worked, or stood on a vCPU the host did not run; one that did not ran short of CPUs (the CPUs busy) or waited (idle),
// on page-ins and decompressions if those rose.
struct SampleCounters {
    uint64_t cpuUs;                     // the thread's user and system time
    uint64_t taskUs;                    // the task's, all its threads (speedlog)
    uint64_t faults, pageins;           // the task's
    uint64_t decompressions, swapins;   // the system's
    uint64_t busy, ticks;               // all CPUs' ticks: not idle, all
    unsigned cpus;
};
struct SampleSlot {
    std::atomic<int> state;   // 0 free, 1 a render running, 2 being sampled, 3 being taken
    mach_port_t thread;
    uintptr_t stackLow, stackHigh;
    uint64_t start;
    uint32_t window;
    unsigned count;
    bool counted;             // counters holds the first sample's (at countedNs)
    uint64_t countedNs;
    SampleCounters counters;
    uint8_t depth[kSamples];
    uintptr_t frames[kSamples][kSampleDepth];
};
static SampleSlot *gSampleSlots;
static dispatch_semaphore_t gSampleWake;
static std::atomic<unsigned> gSampleRunning{0};

static uintptr_t sampleStrip(uintptr_t value)
{
    return reinterpret_cast<uintptr_t>(ptrauth_strip(reinterpret_cast<void *>(value), ptrauth_key_asia));
}

static void sampleOne(SampleSlot &slot)   // the slot's thread is in a render; nothing here locks or allocates while it is suspended
{
    if (thread_suspend(slot.thread) != KERN_SUCCESS)
        return;
    arm_thread_state64_t state;
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(slot.thread, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&state), &count) == KERN_SUCCESS) {
        uintptr_t *out = slot.frames[slot.count];
        unsigned n = 0;
#if __has_feature(ptrauth_calls)
        out[n++] = sampleStrip(reinterpret_cast<uintptr_t>(state.__opaque_pc));
        out[n++] = sampleStrip(reinterpret_cast<uintptr_t>(state.__opaque_lr));
        uintptr_t fp = sampleStrip(reinterpret_cast<uintptr_t>(state.__opaque_fp));
#else
        out[n++] = state.__pc, out[n++] = state.__lr;
        uintptr_t fp = state.__fp;
#endif
        while (n < kSampleDepth && fp >= slot.stackLow && fp + 16 <= slot.stackHigh && !(fp & 7)) {   // the frame records
            auto *record = reinterpret_cast<const uintptr_t *>(fp);
            uintptr_t up = record[0];
            out[n++] = sampleStrip(record[1]);
            if (up <= fp)
                break;
            fp = up;
        }
        slot.depth[slot.count++] = uint8_t(n);
    }
    thread_resume(slot.thread);
}

static void sampleCount(mach_port_t thread, SampleCounters &out)   // not while a thread is suspended: it allocates (kernel memory)
{
    out = {};
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(thread, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count) == KERN_SUCCESS)
        out.cpuUs = uint64_t(info.user_time.seconds + info.system_time.seconds) * 1000000 + uint64_t(info.user_time.microseconds) +
                    uint64_t(info.system_time.microseconds);
    struct rusage use;
    if (!getrusage(RUSAGE_SELF, &use))
        out.taskUs = uint64_t(use.ru_utime.tv_sec + use.ru_stime.tv_sec) * 1000000 + uint64_t(use.ru_utime.tv_usec) +
                     uint64_t(use.ru_stime.tv_usec);
    task_events_info_data_t events;
    count = TASK_EVENTS_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_EVENTS_INFO, reinterpret_cast<task_info_t>(&events), &count) == KERN_SUCCESS)
        out.faults = uint32_t(events.faults), out.pageins = uint32_t(events.pageins);
    static mach_port_t host = mach_host_self();
    vm_statistics64_data_t vm;
    count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) == KERN_SUCCESS)
        out.decompressions = vm.decompressions, out.swapins = vm.swapins;
    natural_t cpus = 0;
    processor_info_array_t load = nullptr;
    mach_msg_type_number_t loadCount = 0;
    if (host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &cpus, &load, &loadCount) == KERN_SUCCESS) {
        auto *ticks = reinterpret_cast<const processor_cpu_load_info_data_t *>(load);
        for (natural_t i = 0; i < cpus; i++)
            for (int state = 0; state < CPU_STATE_MAX; state++) {
                out.ticks += ticks[i].cpu_ticks[state];
                if (state != CPU_STATE_IDLE)
                    out.busy += ticks[i].cpu_ticks[state];
            }
        out.cpus = cpus;
        vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(load), loadCount * sizeof(integer_t));
    }
}

static void *sampler(void *)
{
    pthread_setname_np("AVFSoftMetal render sampler");
    for (;;) {
        if (!gSampleRunning.load(std::memory_order_acquire)) {
            dispatch_semaphore_wait(gSampleWake, DISPATCH_TIME_FOREVER);
            continue;
        }
        usleep(2000);
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned i = 0; i < kSampleSlots; i++) {
            SampleSlot &slot = gSampleSlots[i];
            int running = 1;
            if (slot.state.load(std::memory_order_acquire) != 1 || now - slot.start < 10000000ull || slot.count >= kSamples ||
                !slot.state.compare_exchange_strong(running, 2, std::memory_order_acq_rel))
                continue;
            sampleOne(slot);
            if (!slot.counted && slot.count) {   // the thread runs again
                sampleCount(slot.thread, slot.counters);
                slot.countedNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), slot.counted = true;
            }
            slot.state.store(1, std::memory_order_release);
        }
    }
    return nullptr;
}

static SampleSlot *sampleBegin(uint32_t window)   // null: no free slot
{
    for (unsigned i = 0; i < kSampleSlots; i++) {
        SampleSlot &slot = gSampleSlots[i];
        int free = 0;
        if (!slot.state.compare_exchange_strong(free, 3, std::memory_order_acq_rel))
            continue;
        pthread_t self = pthread_self();
        slot.thread = pthread_mach_thread_np(self);
        slot.stackHigh = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self));
        slot.stackLow = slot.stackHigh - pthread_get_stacksize_np(self);
        slot.start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        slot.window = window, slot.count = 0, slot.counted = false;
        slot.state.store(1, std::memory_order_release);
        if (gSampleRunning.fetch_add(1, std::memory_order_acq_rel) == 0)
            dispatch_semaphore_signal(gSampleWake);
        return &slot;
    }
    return nullptr;
}

static void sampleAddress(char *line, size_t size, size_t *used, uintptr_t address, const char *join)
{
    if (*used + 24 >= size)
        return;
    bool cached = gCacheStart && address >= gCacheStart && address - gCacheStart < gCacheLength;
    *used += snprintf(line + *used, size - *used, "%s%s%lx", *used ? join : "", cached ? "" : "*",
                      (unsigned long)(cached ? address - gCacheStart + kCacheBase : address));
}

template <typename Key> static std::vector<std::pair<Key, unsigned>> sampleTally(std::vector<Key> keys)   // most first
{
    std::sort(keys.begin(), keys.end());
    std::vector<std::pair<Key, unsigned>> counts;
    for (const Key &key : keys)
        if (!counts.empty() && counts.back().first == key)
            counts.back().second++;
        else
            counts.push_back({key, 1});
    std::stable_sort(counts.begin(), counts.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    return counts;
}

// Where a slow render's samples were, and how much its thread ran (lines under 195 bytes).
static void sampleReport(const SampleSlot &slot, double ms, const SampleCounters &after, uint64_t endNs)
{
    static std::atomic<uint64_t> said{0};   // at most one report a second; the next one counts the others
    static std::atomic<unsigned> skipped{0};
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), last = said.load(std::memory_order_relaxed);
    if (now - last < 1000000000ull || !said.compare_exchange_strong(last, now)) {
        skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const char *name = getprogname();
    unsigned n = slot.count;
    using Chain = std::array<uintptr_t, 4>;
    std::vector<Chain> chains;   // the pc and its callers, a repeated address (the lr, saved again) once
    std::vector<uintptr_t> callers;   // each caller once a sample
    for (unsigned i = 0; i < n; i++) {
        const uintptr_t *frames = slot.frames[i];
        Chain chain{};
        for (unsigned k = 0, used = 0; k < slot.depth[i] && used < 4; k++)
            if (!used || chain[used - 1] != frames[k])
                chain[used++] = frames[k];
        chains.push_back(chain);
        for (unsigned k = 1; k < slot.depth[i]; k++) {
            bool seen = false;
            for (unsigned j = 1; j < k && !seen; j++)
                seen = frames[j] == frames[k];
            if (!seen)
                callers.push_back(frames[k]);
        }
    }
    auto top = sampleTally(chains);
    auto stack = sampleTally(callers);
    fprintf(stderr, "AVFSoftMetal: %s: render sample: window %u, %u samples in %.0f ms (%u slow renders not reported); "
            "* outside the cache\n", name, slot.window, n, ms, skipped.exchange(0, std::memory_order_relaxed));
    if (slot.counted) {   // since the first sample (above); counts capped at 999999 for the line's length
        const SampleCounters &a = slot.counters, &b = after;
        uint64_t ticks = b.ticks - a.ticks;
        auto capped = [](uint64_t from, uint64_t to) { return (unsigned long long)std::min<uint64_t>(to - from, 999999); };
        fprintf(stderr, "AVFSoftMetal: %s: render sample: window %u: thread ran %.0f of %.0f ms, %u CPUs %.0f%% busy; task %llu faults, "
                "%llu page-ins; system %llu decompressions, %llu swap-ins\n", name, slot.window, (b.cpuUs - a.cpuUs) / 1e3,
                (endNs - slot.countedNs) / 1e6, b.cpus, ticks ? 100.0 * double(b.busy - a.busy) / double(ticks) : 0.0,
                capped(a.faults, b.faults), capped(a.pageins, b.pageins), capped(a.decompressions, b.decompressions),
                capped(a.swapins, b.swapins));
    }
    char line[200];
    for (size_t i = 0; i < top.size() && i < 4; i++) {   // the commonest stacks: pc < caller < its caller
        size_t used = 0;
        for (uintptr_t address : top[i].first)
            if (address)
                sampleAddress(line, sizeof line, &used, address, " < ");
        fprintf(stderr, "AVFSoftMetal: %s: render sample: window %u: %u at %s\n", name, slot.window, top[i].second, line);
    }
    size_t next = 0;   // the callers below the ones in (nearly) every sample: where the time went
    for (int part = 0; part < 2; part++) {
        size_t used = 0;
        while (next < stack.size() && used < 100) {
            auto [address, count] = stack[next++];
            if (count * 20 >= n * 19)
                continue;
            if (used + 32 >= sizeof line)
                break;
            used += snprintf(line + used, sizeof line - used, "%s%u ", used ? ", " : "", count);
            size_t mark = used;
            sampleAddress(line, sizeof line, &mark, address, "");
            used = mark;
        }
        if (used)
            fprintf(stderr, "AVFSoftMetal: %s: render sample: window %u: callers %s\n", name, slot.window, line);
    }
}

static void sampleEnd(SampleSlot *slot)
{
    int expected = 1;
    while (!slot->state.compare_exchange_weak(expected, 3, std::memory_order_acq_rel))   // the sampler may hold it (state 2)
        expected = 1;
    gSampleRunning.fetch_sub(1, std::memory_order_acq_rel);
    uint64_t endNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    double ms = (endNs - slot->start) / 1e6;
    if (ms >= gSampleMs && slot->count) {
        SampleCounters after = {};
        if (slot->counted)
            sampleCount(slot->thread, after);
        sampleReport(*slot, ms, after, endNs);
    }
    slot->state.store(0, std::memory_order_release);
}

static void sampleInstall(unsigned ms)
{
    static std::once_flag once;
    std::call_once(once, [ms] {
        gSampleSlots = new (std::nothrow) SampleSlot[kSampleSlots]();
        gSampleWake = dispatch_semaphore_create(0);
        pthread_t thread;
        if (gSampleSlots && gSampleWake && !pthread_create(&thread, nullptr, sampler, nullptr)) {
            pthread_detach(thread);
            gSampleMs = ms;
        }
    });
}

static void caRender(void *renderer, void *update)
{
    SampleSlot *slot = gSampleMs ? sampleBegin(tRenderWindow) : nullptr;
    gRenderNext(renderer, update);
    if (slot)
        sampleEnd(slot);
}

static void glassFlags()
{
    if (flagOrDefault("backdropfill")) {
        gGlassFill = true;
        if (FILE *file = flagOpen("backdropfill")) {
            long margin;
            if (fscanf(file, "%ld", &margin) == 1)
                gGlassMargin = margin < 0 ? 0 : margin > 128 ? 128 : margin;
            fclose(file);
        }
    }
    gGlassClip = flagOrDefault("glassclip");
    gGlassWindows = kGlassWindows;   // gp32-faults: up to 8 (Control Center made a fifth); glasswindows N takes fewer
    if (FILE *file = flagOpen("glasswindows")) {
        unsigned most;
        if (fscanf(file, "%u", &most) == 1 && most >= 1)
            gGlassWindows = std::min(most, kGlassWindows);
        fclose(file);
    }
    gGlassSwap = !access("/var/db/AVFSoftMetal.backdropfillswap", F_OK);
    gGlassLog = !access("/var/db/AVFSoftMetal.glasslog", F_OK);
    gGlassProbe = !access("/var/db/AVFSoftMetal.glassprobe", F_OK);
    gGlassClear = !access("/var/db/AVFSoftMetal.backdropclear", F_OK);
    gGlassAuto = gGlassFill && !access("/var/db/AVFSoftMetal.backdropfillauto", F_OK);
    gGlassProbeAll = !access("/var/db/AVFSoftMetal.glassprobeall", F_OK);
    gGlassList = !access("/var/db/AVFSoftMetal.glasslist", F_OK);
    gWSAwareBackdrops = reinterpret_cast<uint32_t (*)(const void *)>(dlsym(RTLD_DEFAULT, "CARenderUpdateGetWindowServerAwareBackdropCount"));
    gGlassSurface = gGlassFill && flagOrDefault("backdropsurface") && glassSurfaceInstall();
    if (flagOrDefault("cabackdrops") && !gGlassVisit) {   // once: the slot stays pointed at avfSWRendererP
        gGlassVisit = glassVisitInstall();
        fprintf(stderr, "AVFSoftMetal: %s: glass: CA backdrops %s\n", getprogname(), gGlassVisit ?
                "drawn by CA (cabackdrops: render_background takes its backdrop visitor, not the grey)" :
                "failed (not the QuartzCore it knows: still grey)");
    }
    if (flagOrDefault("capool") && !gPoolOn) {   // once (gp32-faults): the slots stay pointed at the pool
        gPoolOn = poolInstall();
        fprintf(stderr, "AVFSoftMetal: %s: glass: CA pool %s\n", getprogname(), gPoolOn ?
                "on (capool: CA's surface buffers kept, 96 MB idle at most, 5 s each)" : "failed (not the QuartzCore it knows)");
    }
    if (!access("/var/db/AVFSoftMetal.cainplace", F_OK) && !gGlassInPlace) {   // once, as cabackdrops
        gGlassInPlace = glassInPlaceInstall();
        fprintf(stderr, "AVFSoftMetal: %s: glass: CA in-place backdrops %s\n", getprogname(), gGlassInPlace ?
                "on (cainplace: SWContext says yes to in place for the backdrop visitors)" : !gGlassVisit ?
                "off (cainplace needs cabackdrops)" : "failed (not the QuartzCore it knows)");
    }
    if (!access("/var/db/AVFSoftMetal.cacapture", F_OK) && !gGlassCapture) {   // once, as cabackdrops
        gGlassCapture = glassCaptureInstall();
        fprintf(stderr, "AVFSoftMetal: %s: glass: CA captures %s\n", getprogname(), gGlassCapture ?
                "on (cacapture: capture_backdrop runs on the CPU path)" : !gGlassVisit ? "off (cacapture needs cabackdrops)" :
                "failed (not the QuartzCore it knows)");
    }
    if (flagOrDefault("ownblur")) {
        if (FILE *file = flagOpen("ownblur")) {
            float corner, tint, saturation;
            int read = fscanf(file, "%f %f %f", &corner, &tint, &saturation);
            if (read >= 1 && corner >= 0 && corner <= 200)
                gOwnCorner = corner;
            if (read >= 2 && tint >= 0 && tint <= 1)
                gOwnTint = tint;
            if (read >= 3 && saturation >= 0 && saturation <= 4)
                gOwnSaturation = saturation;
            fclose(file);
        }
        gOwnBlur = true;
    }
    gOwnFlip = !access("/var/db/AVFSoftMetal.ownblurflip", F_OK);
    gSdfTiles = flagOrDefault("sdftiles");   // a built-in default since gp28 (it passed gp22o and gp24); nosdftiles turns it off
    if (FILE *file = flagOpen("sdftiles")) {   // header of 6.
        float tint, blur, rim;
        int read = fscanf(file, "%f %f %f", &tint, &blur, &rim);
        if (read >= 1 && tint >= 0 && tint <= 1)
            gTileTint = tint;
        if (read >= 2 && blur >= 1 && blur <= 96)
            gTileBlur = blur;
        if (read >= 3 && rim >= 0 && rim <= 1)
            gTileRim = rim;
        fclose(file);
    }
    gOwnAll = !access("/var/db/AVFSoftMetal.ownblurall", F_OK);
    gLayerLog = !access("/var/db/AVFSoftMetal.layerlog", F_OK);   // header of 6.
    static bool walkChecked;
    if (gOwnBlur && !walkChecked)
        walkChecked = true, gOwnWalk = ownWalkInstall();
    gAllBackdropInfo = reinterpret_cast<uint64_t (*)(const void *, BackdropEntry *)>(dlsym(RTLD_DEFAULT,
                                                                                          "CARenderUpdateGetAllBackdropLayerInfo"));
    gGlassWS = gGlassFill && wsBackdropsWanted(gGlassSurface);
    gAnimWatch = gGlassLog || flagFile("animwatch");
    gUpdateNextTime = reinterpret_cast<double (*)(const void *)>(dlsym(RTLD_DEFAULT, "CARenderUpdateGetNextTime"));
    gUpdateTime = reinterpret_cast<double (*)(const void *)>(dlsym(RTLD_DEFAULT, "CARenderUpdateGetTime"));
    gMediaTime = reinterpret_cast<double (*)()>(dlsym(RTLD_DEFAULT, "CACurrentMediaTime"));
    gAnimWatch = gAnimWatch && gUpdateNextTime && gUpdateTime && gMediaTime;
    if (FILE *file = flagOpen("rendersample")) {
        long ms = 100;
        if (fscanf(file, "%ld", &ms) != 1)
            ms = 100;
        fclose(file);
        sampleInstall(unsigned(ms < 20 ? 20 : ms > 60000 ? 60000 : ms));
    }
    gInvalidateBackdrops = reinterpret_cast<void (*)(void *, const void *)>(dlsym(RTLD_DEFAULT, "CARenderUpdateInvalidateBackdrops"));
    gRegionCreateWithRect = reinterpret_cast<const void *(*)(CGRect)>(dlsym(RTLD_DEFAULT, "CGRegionCreateWithRect"));
    gGlobalFeatureFlags = reinterpret_cast<uint32_t (*)()>(dlsym(RTLD_DEFAULT, "CARenderGetGlobalFeatureFlags"));
    gSetGlobalFeatureFlags = reinterpret_cast<void (*)(uint32_t)>(dlsym(RTLD_DEFAULT, "CARenderSetGlobalFeatureFlags"));
    if (FILE *file = fopen("/var/db/AVFSoftMetal.substitute", "r")) {
        float color[4];
        gGlassSubstitute = true;
        if (fscanf(file, "%f %f %f %f", &color[0], &color[1], &color[2], &color[3]) == 4)
            memcpy(gSubstitute, color, sizeof color);
        fclose(file);
    }
    gSetSubstituteColor = reinterpret_cast<void (*)(void *, float, float, float, float)>(
        dlsym(RTLD_DEFAULT, "CARenderOGLSetBackdropSubstituteColor"));
    gGlassSubstitute = gGlassSubstitute && gSetSubstituteColor;
}

// The surface below a glass window: its own, kept across composites, or a new one in place of the one used least recently (its
// pixels are set by glassBegin each time). Never one this composite uses already. Composite thread only.
static IOSurfaceRef glassBelow(uint32_t window, IOSurfaceRef frame, uint64_t serial)
{
    size_t width = IOSurfaceGetWidth(frame), height = IOSurfaceGetHeight(frame), rowBytes = IOSurfaceGetBytesPerRow(frame);
    GlassBelow *slot = nullptr;
    for (GlassBelow &below : gBelow)
        if (below.surface && below.window == window)
            slot = &below;
    if (slot && slot->used != serial && IOSurfaceGetWidth(slot->surface) == width && IOSurfaceGetHeight(slot->surface) == height &&
        IOSurfaceGetBytesPerRow(slot->surface) == rowBytes) {
        slot->used = serial;
        return slot->surface;
    }
    if (slot && slot->used == serial)
        return nullptr;
    if (!slot)
        for (GlassBelow &below : gBelow) {
            if (below.surface && below.used == serial)
                continue;
            if (!slot || !below.surface || (slot->surface && below.used < slot->used))
                slot = &below;
        }
    if (!slot)
        return nullptr;
    if (slot->surface)
        CFRelease(slot->surface);
    *slot = {window, nullptr, serial};
    NSDictionary *properties = @{(id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height), (id)kIOSurfaceBytesPerElement: @4,
                                 (id)kIOSurfaceBytesPerRow: @(rowBytes), (id)kIOSurfaceAllocSize: @(rowBytes * height),
                                 (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    if (!surface)
        return nullptr;
    slot->surface = surface;
    return surface;
}

// A window backdropfill takes: its update has backdrop layers, or (backdropfillauto) glassprobe found glass in it lately (probed).
static bool glassUpdate(const char *source, const char **layerKit, const void **update, bool *probed = nullptr)
{
    *layerKit = *reinterpret_cast<const char *const *>(source + 0x48);
    *update = *layerKit ? *reinterpret_cast<const void *const *>(*layerKit + 0x10) : nullptr;
    if (probed)
        *probed = false;
    const char *window = *update ? *reinterpret_cast<const char *const *>(*layerKit) : nullptr;
    if (!window)
        return false;
    if (backdropLayers(*update))
        return true;
    bool found = gGlassAuto && glassAutoHas(*reinterpret_cast<const uint32_t *>(window));
    if (probed)
        *probed = found;
    return found;
}

// The rect of the framebuffer (carried: the screen as it is) into a glass window's surface below, whose first pixel is the screen's
// originX, originY (header of 6.; glassclip), and opaque black into the part it redraws if fill.
static void glassCopyFrame(IOSurfaceRef below, IOSurfaceRef frame, long left, long top, long right, long bottom, bool fill, long x0,
                           long y0, long x1, long y1, long originX, long originY)
{
    if (IOSurfaceLock(below, 0, nullptr) != kIOReturnSuccess)
        return;
    auto *to = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(below));
    size_t rowBytes = IOSurfaceGetBytesPerRow(below);
    if (IOSurfaceLock(frame, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
        auto *from = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(frame));
        size_t frameRowBytes = IOSurfaceGetBytesPerRow(frame);
        for (long row = top; row < bottom; row++)
            memcpy(to + (row - originY) * rowBytes + (left - originX) * 4,
                   from + (row - gGlassDestY) * frameRowBytes + (left - gGlassDestX) * 4, (right - left) * 4);
        IOSurfaceUnlock(frame, kIOSurfaceLockReadOnly, nullptr);
    }
    if (fill)
        for (long row = std::max(y0, top); row < std::min(y1, bottom); row++) {
            auto *line = reinterpret_cast<uint32_t *>(to + (row - originY) * rowBytes);
            for (long column = std::max(x0, left); column < std::min(x1, right); column++)
                line[column - originX] = 0xff000000;
        }
    IOSurfaceUnlock(below, 0, nullptr);
}

// glasslist (header of 6.): the composite's list, top first, if it differs from the last 8 logged; at most 2 lists a second.
static void glassList(const void *layers, uint64_t serial)
{
    CGRect (*boundsOf)(const void *) = gRegionBounds ? gRegionBounds : gDragRegionBounds;
    auto walk = [layers](auto &&visit) {   // a group's (0x1e) entries after it (its children, as layer_tile_traverse walks them)
        for (auto *source = static_cast<const char *>(layers); source; source = *reinterpret_cast<const char *const *>(source)) {
            visit(source, 0);
            if (*reinterpret_cast<const int32_t *>(source + 0x180) == 0x1e)
                for (auto *child = *reinterpret_cast<const char *const *>(source + 0x10); child;
                     child = *reinterpret_cast<const char *const *>(child))
                    visit(child, 1);
        }
    };
    auto windowOf = [](const char *source, const char **layerKit, const void **update, bool *probed) -> const char * {
        *layerKit = nullptr, *update = nullptr, *probed = false;
        if (*reinterpret_cast<const int32_t *>(source + 0x180) == 0x1e)
            return nullptr;
        glassUpdate(source, layerKit, update, probed);
        return *update ? *reinterpret_cast<const char *const *>(*layerKit) : nullptr;
    };
    uint64_t hash = 14695981039346656037ull;   // FNV-1a over type, window and bounds of each entry
    unsigned count = 0;
    walk([&](const char *source, int depth) {
        auto *bounds = reinterpret_cast<const int32_t *>(source + 0x50);
        const char *layerKit;
        const void *update;
        bool probed;
        const char *window = windowOf(source, &layerKit, &update, &probed);
        uint64_t values[] = {uint64_t(depth), uint32_t(*reinterpret_cast<const int32_t *>(source + 0x180)),
                             window ? *reinterpret_cast<const uint32_t *>(window) : 0u, uint32_t(bounds[0]), uint32_t(bounds[1]),
                             uint32_t(bounds[2]), uint32_t(bounds[3])};
        for (uint64_t value : values)
            hash = (hash ^ value) * 1099511628211ull;
        count++;
    });
    static uint64_t logged[8], second;
    static unsigned next;
    static int lists;
    for (uint64_t seen : logged)
        if (seen == hash)
            return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000;
    if (second != now)
        second = now, lists = 0;
    if (lists++ >= 2)
        return;
    logged[next++ % 8] = hash;
    fprintf(stderr, "AVFSoftMetal: %s: glass list #%llu: %u entries, top first\n", getprogname(), (unsigned long long)serial, count);
    unsigned index = 0;
    walk([&](const char *source, int depth) {
        auto *bounds = reinterpret_cast<const int32_t *>(source + 0x50);   // x, max x, y, max y (inclusive)
        char redrawn[48] = "-", about[192] = "", legacy[48] = "";
        if (uint32_t radius = *reinterpret_cast<const uint32_t *>(source + 0x290))   // the radius process_legacy_blur put there
            snprintf(legacy, sizeof legacy, " legacy blur %u", radius);
        const void *region = *reinterpret_cast<const void *const *>(source + 0x1a8);
        if (region && boundsOf) {
            CGRect shape = boundsOf(region);
            if (shape.size.width > 0 && shape.size.height > 0)
                snprintf(redrawn, sizeof redrawn, "%.0f,%.0f %.0fx%.0f", shape.origin.x, shape.origin.y, shape.size.width,
                         shape.size.height);
        }
        const char *layerKit;
        const void *update;
        bool probed;
        if (const char *window = windowOf(source, &layerKit, &update, &probed)) {
            uint32_t backdrops = backdropLayers(update);
            snprintf(about, sizeof about, " window %u backdrops %u (WindowServer-aware %u) flags %#x window blur %u%s",
                     *reinterpret_cast<const uint32_t *>(window), backdrops, gWSAwareBackdrops ? gWSAwareBackdrops(update) : 0,
                     *reinterpret_cast<const uint32_t *>(layerKit + 0x18), *reinterpret_cast<const uint32_t *>(window + 0x7b0),
                     depth || !gGlassFill ? "" : probed ? ", filled (probed)" : backdrops ? ", filled" : "");
        }
        fprintf(stderr, "AVFSoftMetal: %s: glass list #%llu %s%u: type %#x bounds %d,%d %dx%d redrawn %s%s%s\n", getprogname(),
                (unsigned long long)serial, depth ? "    " : "", index++, *reinterpret_cast<const int32_t *>(source + 0x180), bounds[0],
                bounds[2], bounds[1] - bounds[0] + 1, bounds[3] - bounds[2] + 1, redrawn, legacy, about);
    });
}

// The glass windows of a display composite's list (top first), at most gGlassWindows, into glass; the windows with glass past
// them and those in groups into notFilled, with why (header of 6.: gp32-faults). A group counts once in grouped.
static unsigned glassPick(const void *layers, const char *glass[kGlassWindows], NotFilled &notFilled)
{
    unsigned count = 0;
    notFilled = NotFilled();
    auto leave = [&notFilled](const char *layerKit, uint8_t why) {
        if (notFilled.count < kNotFilledMost)
            notFilled.window[notFilled.count] = **reinterpret_cast<const uint32_t *const *>(layerKit), notFilled.why[notFilled.count++] = why;
    };
    for (const char *source = static_cast<const char *>(layers); source; source = *reinterpret_cast<const char *const *>(source)) {
        const char *layerKit;
        const void *update;
        if (*reinterpret_cast<const int32_t *>(source + 0x180) == 0x1e) {   // a group: its children (as layer_tile_traverse walks them)
            bool counted = false;
            for (const char *child = *reinterpret_cast<const char *const *>(source + 0x10); child;
                 child = *reinterpret_cast<const char *const *>(child))
                if (*reinterpret_cast<const int32_t *>(child + 0x180) != 0x1e && glassUpdate(child, &layerKit, &update)) {
                    notFilled.grouped += !counted, counted = true;
                    leave(layerKit, kCAWhyGrouped);
                }
            continue;
        }
        if (!glassUpdate(source, &layerKit, &update))
            continue;
        if (count == gGlassWindows)
            notFilled.over++, leave(layerKit, kCAWhyOver);
        else
            glass[count++] = source;
    }
    notFilled.glass = count;
    return count;
}

// Before a display composite: the layers below each glass window into its surface, bottom first (header of 6.). The nested passes.
// glassclip (cpu-speed): a nested pass composited every layer below the glass window over the whole frame, though the window reads
// only its rect (its redrawn part and the margin): with the four glass windows of a Safari scene, four full-frame passes before the
// main one (avf/docs/reports/glass-parity-summary.md). Now the destination's rect (x0, y0, x1, y1, max exclusive) is the glass
// rect for the nested pass, and set back after it. CompositeLayersToDestination checks only that the rect is not inverted;
// layer_tile_walk cuts its blit entries inside that rect, and layer_blit_entry addresses the destination from the rect's corner.
// So the pass draws the rect alone, with the rect's corner at the surface's first pixel: glassCopyFrame writes the framebuffer's
// rect there and glassRender reads it from there (originX, originY). What lands in the rect is what the full pass put there. Only
// for a destination of scale 1 (0 also means 1, as layer_tile_walk reads it), as the rest of 6.
//   /var/db/AVFSoftMetal.noglassclip: full-frame nested passes, as before.
static unsigned glassBegin(void *compositor, void *layers, void *destination, IOSurfaceRef frame, uint64_t options, uint64_t serial)
{
    if (gGlassList)
        glassList(layers, serial);
    if (!gGlassFill || !gMemoInstalled || !gRegionBounds)
        return 0;
    {
        std::lock_guard<std::mutex> hold(gMemoLock);
        if (!gMemoActive)   // composites overlap
            return 0;
    }
    auto *dest = static_cast<char *>(destination);
    auto *rect = reinterpret_cast<const int32_t *>(dest + 0x2c);   // x0, y0, x1, y1 (max exclusive)
    long width = long(IOSurfaceGetWidth(frame)), height = long(IOSurfaceGetHeight(frame));
    OSType format = IOSurfaceGetPixelFormat(frame);
    static bool told;
    if (gGlassLog && !told) {
        told = true;
        fprintf(stderr, "AVFSoftMetal: %s: backdrop fill: destination %d,%d to %d,%d format %d scale %.2f, framebuffer %ldx%ld '%c%c%c%c', "
                "margin %ld%s, CA global feature flags %#x\n", getprogname(), rect[0], rect[1], rect[2], rect[3],
                *reinterpret_cast<const int32_t *>(dest + 0x44), *reinterpret_cast<const float *>(dest + 0x68), width, height,
                char(format >> 24), char(format >> 16), char(format >> 8), char(format), gGlassMargin,
                gGlassSwap ? ", red and blue swapped" : "", gGlobalFeatureFlags ? gGlobalFeatureFlags() : 0);
    }
    if (format != 'BGRA' || IOSurfaceGetPlaneCount(frame) || rect[2] < rect[0] || rect[3] < rect[1])
        return 0;
    gGlassDestX = rect[0], gGlassDestY = rect[1];
    float scale = *reinterpret_cast<const float *>(dest + 0x68);
    bool clip = gGlassClip && (scale == 0 || scale == 1);
    unsigned passes = 0;
    const char *glass[kGlassWindows];
    NotFilled notFilled;   // the speed log's (gp32-faults): the windows with glass this composite leaves to CA, and why
    unsigned count = glassPick(layers, glass, notFilled);
    {
        std::lock_guard<std::mutex> hold(gGlassLock);
        gNotFilled = notFilled;
    }
    if (gGlassLog && (notFilled.grouped || notFilled.over) && glassLogLine())
        fprintf(stderr, "AVFSoftMetal: %s: glass composite #%llu: %u groups with glass and %u glass windows over %u not filled\n",
                getprogname(), (unsigned long long)serial, notFilled.grouped, notFilled.over, gGlassWindows);
    for (unsigned i = count; i-- > 0;) {
        const char *source = glass[i], *layerKit;
        const void *update;
        bool probed;
        glassUpdate(source, &layerKit, &update, &probed);
        const void *region = *reinterpret_cast<const void *const *>(source + 0x1a8);
        if (!region)
            continue;
        auto *bounds = reinterpret_cast<const int32_t *>(source + 0x50);   // x, max x, y, max y (inclusive)
        CGRect shape = gRegionBounds(region);
        double x0 = fmax(bounds[0], floor(shape.origin.x)), x1 = fmin(bounds[1] + 1.0, ceil(shape.origin.x + shape.size.width));
        double y0 = fmax(bounds[2], floor(shape.origin.y)), y1 = fmin(bounds[3] + 1.0, ceil(shape.origin.y + shape.size.height));
        if (x1 <= x0 || y1 <= y0)   // not redrawn
            continue;
        long left = std::max(long(x0) - gGlassMargin, gGlassDestX), top = std::max(long(y0) - gGlassMargin, gGlassDestY);
        long right = std::min(long(x1) + gGlassMargin, gGlassDestX + width), bottom = std::min(long(y1) + gGlassMargin, gGlassDestY + height);
        uint32_t window = **reinterpret_cast<const uint32_t *const *>(layerKit);
        IOSurfaceRef below = right > left && bottom > top ? glassBelow(window, frame, serial) : nullptr;
        if (!below)
            continue;
        // Its WindowServer-aware backdrops, over the rect rendered in the update's space (as glassRender's), before
        // CompositeLayersToDestination's AddedAllContexts, as SkyLight's Metal path does (header of 6.).
        bool flipped = layerKit[0x18] & 1;   // as the fetch takes it
        long ux = left - bounds[0], uy = flipped ? top - bounds[2] : bounds[3] + 1 - bottom;
        // With backdropsurface, only a window glassRender can put onto its fill (4 bytes a pixel): one CA renders into its own
        // surface would capture that surface's zeros (gp6: Control Center's glyphs).
        bool onto = !gGlassSurface || ((*reinterpret_cast<const uint64_t *>(source + 0x248) >> 8) & 0xff) == 4;
        bool invalidated = onto && glassInvalidateWS(update, ux, uy, right - left, bottom - top);
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const char *next = *reinterpret_cast<const char *const *>(source);
        long originX = next && clip ? left : gGlassDestX, originY = next && clip ? top : gGlassDestY;
        glassCopyFrame(below, frame, left, top, right, bottom, !next, long(x0), long(y0), long(x1), long(y1), originX, originY);
        if (next) {
            auto *slot = reinterpret_cast<IOSurfaceRef *>(dest + kDestinationSurface);
            auto *area = reinterpret_cast<int32_t *>(dest + 0x2c);
            IOSurfaceRef saved = *slot;
            int32_t savedArea[4] = {area[0], area[1], area[2], area[3]};
            *slot = below;
            if (clip)
                area[0] = int32_t(left), area[1] = int32_t(top), area[2] = int32_t(right), area[3] = int32_t(bottom);
            gComposite(compositor, const_cast<char *>(next), destination, options);
            memcpy(area, savedArea, sizeof savedArea);
            *slot = saved;
            passes++;
        }
        std::lock_guard<std::mutex> hold(gGlassLock);
        Glass &entry = gGlass[gGlassCount++];
        entry = Glass();
        entry.layerKit = layerKit, entry.update = update, entry.window = window, entry.backdrops = backdropLayers(update);
        entry.left = left, entry.top = top, entry.right = right, entry.bottom = bottom, entry.below = below;
        entry.originX = originX, entry.originY = originY;
        entry.flags = *reinterpret_cast<const uint32_t *>(layerKit + 0x18) | 0x80, entry.probed = probed;
        entry.ws = gWSAwareBackdrops ? gWSAwareBackdrops(update) : 0, entry.invalidated = invalidated;
        entry.belowMs = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e6;
        struct timespec wall;
        clock_gettime(CLOCK_REALTIME, &wall);
        entry.wall = uint64_t(wall.tv_sec) * 1000 + uint64_t(wall.tv_nsec) / 1000000;
        entry.nextMs = animAhead(update);
        gGlassArmed = true;
    }
    return passes;
}

static void glassEnd(uint64_t serial)
{
    std::unique_lock<std::mutex> hold(gGlassLock);
    if (!gGlassCount)
        return;
    static uint64_t counted;   // glasslog: what CA's backdrop path did, every 5 seconds
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (gGlassLog && gGlassVisit && now - counted > 5000000000ull) {
        counted = now;
        fprintf(stderr, "AVFSoftMetal: %s: glass: CA backdrops so far: %u to the visitor, in place %u (render), %u (prepare), "
                "%u to capture_backdrop%s\n", getprogname(), __atomic_load_n(&avfVisitCount, __ATOMIC_RELAXED), gInPlaceRender.load(),
                gInPlacePrepare.load(), __atomic_load_n(&avfCaptureCount, __ATOMIC_RELAXED), gGlassCapture ? "" : " (cacapture off)");
    }
    gGlassArmed = false;
    while (gGlassReaders)   // a fetch of an overlapping composite
        gGlassDone.wait(hold);
    for (unsigned i = 0; i < gGlassCount; i++) {
        Glass &glass = gGlass[i];
        if (gGlassLog && glassLogLine()) {   // two lines, as the probe's (glassProbe)
            char next[24] = "";   // the animation watch: CA's next frame for this window, after its update (15 bytes at most)
            if (glass.nextMs >= 0)
                snprintf(next, sizeof next, glass.nextMs < 9999.5 ? ", next +%.0f ms" : ", next >9999 ms", glass.nextMs);
            time_t seconds = time_t(glass.wall / 1000);   // when the composite came to it (UTC), to line up with snapshots
            struct tm utc = {};
            gmtime_r(&seconds, &utc);
            fprintf(stderr, "AVFSoftMetal: %s: glass composite #%llu window %u%s%s: %ld,%ld %ldx%ld at %02d:%02d:%02d.%03u, below %.1f "
                    "ms, render %.1f ms (fill %.1f, CA %.1f)%s%s\n", getprogname(), (unsigned long long)serial, glass.window,
                    glass.direct ? " (direct)" : "", glass.probed ? " (probed)" : "", glass.left, glass.top, glass.right - glass.left,
                    glass.bottom - glass.top, utc.tm_hour, utc.tm_min, utc.tm_sec, unsigned(glass.wall % 1000), glass.belowMs,
                    glass.renderMs, glass.fillMs, glass.caMs, glass.state == 3 ? " (not rendered)" : glass.state ? "" : " (no fetch)",
                    next);
            fprintf(stderr, "AVFSoftMetal: %s: glass composite #%llu window %u: %u fetches, %u served, %u to CA; backdrops %u, "
                    "WindowServer-aware %u%s; format %#lx, flags %#x%s%s\n", getprogname(), (unsigned long long)serial, glass.window,
                    glass.fetches, glass.served, glass.ca, glass.backdrops, glass.ws, glass.invalidated ? " (invalidated)" : "",
                    glass.format, glass.flags, !(glass.flags & kFeatureClear) ? "" : gGlassClear || !gSetFeatureFlags ?
                    ", CA's clear kept" : ", CA's clear out", glass.globalClear ? ", global clear out" : "");
            char logText[24] = "";
            if (glass.own.logMs > 0)
                snprintf(logText, sizeof logText, "; log %.0f ms", glass.own.logMs);
            if (glass.own.entries || glass.own.inWindow || glass.own.under || glass.own.flat)   // radius 0 with under glass
                fprintf(stderr, "AVFSoftMetal: %s: glass composite #%llu window %u: own blur: %u blurred, %u cached, %u covered; left "
                        "%u in-window, %u under glass; %.2f ms (walk %.2f blur %.2f measure %.2f%s)\n", getprogname(),
                        (unsigned long long)serial, glass.window, glass.own.blurred, glass.own.cached,
                        glass.own.covered, glass.own.inWindow, glass.own.under + glass.own.flat, glass.own.ms, glass.own.walkMs,
                        glass.own.blurMs, glass.own.measureMs, logText);
        }
        free(glass.pixels);
        glass = Glass();
    }
    gGlassCount = 0;
}

// speedlog (cpu-speed): once a second, a line of the display composites since the last one: their count and time, the slowest, the
// time before the main pass (glassBegin: the nested passes of 6.) and the passes, and where their fetches went (CA renders, served
// from a memo with the memos' CA renders of tiles, served from a glass render with those renders); and a line for each display
// composite over 100 ms, 10 a second. Display composites run on one thread.
// gp28 A/B: each of those lines is followed by one of the time behind it (speedSplit): the slow composite's number, or the period's
// wall clock (to place it among the host's phases); the thread-ms of the fetches' CA renders, of the memos' tile renders (with the
// memos' pixels, rendered/served: a thin fetch costs whole tiles) and of the glass renders; then rendersample's counters over the
// same wall time: WindowServer's CPU time (all its threads), the guest's CPUs and how busy they were, WindowServer's faults and
// page-ins, and the system's decompressions/swap-ins ("vm"). A composite that works has cpu near its time or above (blit threads);
// one that waits has cpu far under it: with the CPUs busy, other processes had them; with page-ins or decompressions, paging; with
// neither, a lock or I/O. The guest has no steal time: time the host takes from a vCPU counts for the thread it ran, so a composite
// with cpu near its time but its renders' thread-ms per render many times an earlier one's ran on slower vCPUs (host load, throttling).
static SampleCounters gSpeedStart;

static void speedMark()
{
    sampleCount(pthread_mach_thread_np(pthread_self()), gSpeedStart);
}

static void speedSplit(const char *tag, const SpeedFetches &from, const SpeedFetches &to, const SampleCounters &a,
                       const SampleCounters &b)
{
    // Every number capped at 6 digits (a period can span an idle hour), so the line stays under 200 bytes.
    auto capped = [](uint64_t first, uint64_t last) { return (unsigned long long)std::min<uint64_t>(last - first, 999999); };
    auto ms = [](uint64_t first, uint64_t last, double unit) { return std::min((last - first) / unit, 999999.0); };
    auto mpx = [](uint64_t first, uint64_t last) { return std::min((last - first) / 1e6, 9999.9); };
    uint64_t ticks = b.ticks - a.ticks;
    fprintf(stderr, "AVFSoftMetal: %s: speed: %s: CA %.0f, memo %.0f (%.1f/%.1f Mpx), glass %.0f thread-ms; cpu %.0f ms, %u CPUs %.0f%%; "
            "faults %llu, page-ins %llu, vm %llu/%llu\n", getprogname(), tag, ms(from.caNs, to.caNs, 1e6), ms(from.memoNs, to.memoNs, 1e6),
            mpx(from.memoPx, to.memoPx), mpx(from.servedPx, to.servedPx), ms(from.glassNs, to.glassNs, 1e6), ms(a.taskUs, b.taskUs, 1e3),
            b.cpus, ticks ? 100.0 * double(b.busy - a.busy) / double(ticks) : 0.0, capped(a.faults, b.faults), capped(a.pageins, b.pageins),
            capped(a.decompressions, b.decompressions), capped(a.swapins, b.swapins));
    if (gPoolOn && (to.poolReused != from.poolReused || to.poolNew != from.poolNew || to.poolPassed != from.poolPassed ||
                    to.poolTrimmed != from.poolTrimmed))   // capool (header of 6.: gp32-faults)
        fprintf(stderr, "AVFSoftMetal: %s: speed: %s: CA pool %llu reused, %llu new, %llu passed on; %.1f MB unmapped idle, %.1f MB "
                "idle now\n", getprogname(), tag, capped(from.poolReused, to.poolReused), capped(from.poolNew, to.poolNew),
                capped(from.poolPassed, to.poolPassed), std::min((to.poolTrimmed - from.poolTrimmed) / 1048576.0, 99999.9),
                gPoolIdleBytes.load(std::memory_order_relaxed) / 1048576.0);
}

static void speedEnd(uint64_t serial, uint64_t startNs, uint64_t mainNs, uint64_t endNs, unsigned passes, const SpeedFetches &before)
{
    if (!gSpeedLog)
        return;
    static uint64_t periodNs, count, totalNs, belowNs, slowestNs, slowest, passCount, slowSecond;
    static SpeedFetches period;
    static SampleCounters periodCounters;
    static int slowLines;
    SpeedFetches after = speedFetches();
    SampleCounters counters = {};   // taken for a line only (speedSplit)
    bool counted = false;
    auto count_ = [&counters, &counted]() -> const SampleCounters & {
        if (!counted)
            sampleCount(pthread_mach_thread_np(pthread_self()), counters), counted = true;
        return counters;
    };
    if (!periodNs)
        periodNs = startNs, period = before, periodCounters = gSpeedStart;
    uint64_t ns = endNs - startNs;
    count++, totalNs += ns, belowNs += mainNs - startNs, passCount += passes;
    if (ns > slowestNs)
        slowestNs = ns, slowest = serial;
    const char *name = getprogname();
    if (ns > 100000000ull) {
        if (slowSecond != endNs / 1000000000ull)
            slowSecond = endNs / 1000000000ull, slowLines = 0;
        if (slowLines++ < 10)
            fprintf(stderr, "AVFSoftMetal: %s: speed: composite #%llu %.1f ms: below %.1f ms (%u passes), main %.1f ms; to CA %u, "
                    "memo %u (%u renders), glass %u (%u renders)\n", name, (unsigned long long)serial, ns / 1e6,
                    (mainNs - startNs) / 1e6, passes, (endNs - mainNs) / 1e6, after.ca - before.ca, after.memo - before.memo,
                    after.memoRenders - before.memoRenders, after.glass - before.glass, after.glassRenders - before.glassRenders);
        if (slowLines <= 10) {
            char tag[24];
            snprintf(tag, sizeof tag, "#%llu", (unsigned long long)serial);
            speedSplit(tag, before, after, gSpeedStart, count_());
            caWindowLine(serial);   // gp32-faults: whose fetches CA took the time of
        }
    }
    caWindowsClear();
    if (endNs - periodNs < 1000000000ull)
        return;
    fprintf(stderr, "AVFSoftMetal: %s: speed: %.1f s: %llu composites %.0f ms (max %.0f #%llu), below %.0f ms, %llu passes; to CA "
            "%u, memo %u (%u renders), glass %u (%u renders)\n", name, (endNs - periodNs) / 1e9, (unsigned long long)count,
            totalNs / 1e6, slowestNs / 1e6, (unsigned long long)slowest, belowNs / 1e6, (unsigned long long)passCount,
            after.ca - period.ca, after.memo - period.memo, after.memoRenders - period.memoRenders, after.glass - period.glass,
            after.glassRenders - period.glassRenders);
    struct timespec now;
    struct tm local;
    clock_gettime(CLOCK_REALTIME, &now);
    localtime_r(&now.tv_sec, &local);
    char tag[24];
    snprintf(tag, sizeof tag, "at %02d:%02d:%02d.%d", local.tm_hour, local.tm_min, local.tm_sec, int(now.tv_nsec / 100000000));
    speedSplit(tag, period, after, periodCounters, count_());
    periodNs = count = totalNs = belowNs = slowestNs = slowest = passCount = 0;
}

// The window's redrawn part plus the margin, rendered onto what lies below it; null if this fetch's window cannot be (header of 6.).
static uint8_t *glassRender(Glass &glass, const FetchCall &call, void *update, size_t *rowBytesOut)
{
    size_t bpp = (*reinterpret_cast<const uint64_t *>(call.source + 0x248) >> 8) & 0xff;   // layer_format: bytes per pixel
    if (bpp != 4 || call.scale != 1 || call.shiftX || call.shiftY || call.data2 || call.rowBytes2)
        return nullptr;
    long width = glass.right - glass.left, height = glass.bottom - glass.top;
    size_t rowBytes = (width * 4 + 63) & ~size_t(63);
    auto *pixels = static_cast<uint8_t *>(malloc(rowBytes * height));
    if (!pixels)
        return nullptr;
    uint64_t filled = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (IOSurfaceLock(glass.below, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
        free(pixels);
        return nullptr;
    }
    auto *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(glass.below));
    size_t belowRowBytes = IOSurfaceGetBytesPerRow(glass.below);
    for (long row = 0; row < height; row++) {
        auto *from = reinterpret_cast<const uint32_t *>(base + (glass.top - glass.originY + row) * belowRowBytes) + (glass.left - glass.originX);
        auto *to = reinterpret_cast<uint32_t *>(pixels + row * rowBytes);
        if (gGlassSwap)
            for (long i = 0; i < width; i++)
                to[i] = (from[i] & 0x0000ff00) | (from[i] >> 16 & 0xff) | (from[i] & 0xff) << 16 | 0xff000000;
        else
            for (long i = 0; i < width; i++)
                to[i] = from[i] | 0xff000000;   // opaque
    }
    IOSurfaceUnlock(glass.below, kIOSurfaceLockReadOnly, nullptr);
    glass.fillMs = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - filled) / 1e6;
    auto *bounds = reinterpret_cast<const int32_t *>(call.source + 0x50);
    if (gOwnBlur)   // the glass of its backdrops onto the fill, before CA draws the window over it (header of 6.)
        glass.own = ownBlur(update, bounds, call.flipped, pixels, rowBytes, glass.left, glass.top, width, height, glass.window,
                            &glass.samples);
    long x = glass.left - bounds[0], y = call.flipped ? glass.top - bounds[2] : bounds[3] + 1 - glass.bottom;   // update space (memoFind)
    CGRect rect = {{double(x), double(y)}, {double(width), double(height)}};
    gSetUpdateRect(call.renderer, &rect);   // the scale stays the one this fetch set for the same window
    gSetDestination(call.renderer, pixels, rowBytes, reinterpret_cast<void *>(call.format), nullptr, 0, x, y, int(width), int(height));
    bool noClear = !gGlassClear && gSetFeatureFlags && (glass.flags & kFeatureClear);   // onto the fill below (header of 6.)
    if (noClear)
        gSetFeatureFlags(call.renderer, glass.flags & ~kFeatureClear);
    bool globalClear = glassGlobalClearOff();   // and out of the global flags, which the render ORs in (header of 6.)
    // Onto the fill itself with backdropsurface (opaque, so the blend takes it as it is); else CA renders into its own surface and
    // replaces these pixels with it (header of 6.), which the blend then puts over the layers below.
    uint64_t rendered = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    bool direct = glassRenderOnto(call.renderer, update, pixels, rowBytes, x, y, width, height, call.flipped);
    glass.caMs = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - rendered) / 1e6;
    if (globalClear)
        glassGlobalClearBack();
    if (!glass.samples.probes.empty()) {   // does the window cover what own blur put there (header of 6.)
        uint64_t measured = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        ownMeasure(glass.window, glass.samples, pixels, rowBytes, glass.left, glass.top);
        double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - measured) / 1e6;
        glass.own.ms += ms, glass.own.measureMs += ms;
    }
    glass.globalClear = globalClear, glass.direct = direct;   // the Glass is this fetch's alone while state is 1
    if (noClear)
        gSetFeatureFlags(call.renderer, glass.flags);   // as the fetch set them (it may still go to CA)
    gSetUpdateRect(call.renderer, &call.rect);       // and the fetch's own rect and destination
    gSetDestination(call.renderer, call.data, call.rowBytes, reinterpret_cast<void *>(call.format), nullptr, 0, call.x, call.y,
                    call.width, call.height);
    *rowBytesOut = rowBytes;
    return pixels;
}

// Fills the fetch's destination from its glass window's render; false: render as before.
static bool glassServe(const FetchCall &call, void *update)
{
    if (!call.source)
        return false;
    std::unique_lock<std::mutex> hold(gGlassLock);
    if (!gGlassArmed)
        return false;
    Glass *found = nullptr;
    for (unsigned i = 0; i < gGlassCount; i++)
        if (gGlass[i].layerKit == call.layerKit && gGlass[i].update == update)
            found = &gGlass[i];
    if (!found)
        return false;
    Glass &glass = *found;
    glass.fetches++;
    if (glass.state == 0) {
        glass.state = 1;
        glass.format = call.format;
        gGlassReaders++;
        hold.unlock();
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        size_t rowBytes = 0;
        uint8_t *pixels = glassRender(glass, call, update, &rowBytes);
        uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        double ms = ns / 1e6;
        if (gSpeedLog)
            gSpeedGlassNs.fetch_add(ns, std::memory_order_relaxed);
        hold.lock();
        gGlassReaders--;
        glass.pixels = pixels, glass.rowBytes = rowBytes, glass.renderMs = ms;
        glass.state = pixels ? 2 : 3;
        if (pixels)
            gSpeedGlassRenders.fetch_add(1, std::memory_order_relaxed);
        gGlassDone.notify_all();
    }
    while (glass.state == 1)
        gGlassDone.wait(hold);
    tGlassDeclined = true;   // the speed log's, unless served below
    if (!gGlassArmed || glass.layerKit != call.layerKit || glass.update != update)   // ended (or another composite's) meanwhile
        return false;
    auto *bounds = reinterpret_cast<const int32_t *>(call.source + 0x50);
    long x = bounds[0] + call.x, y = call.flipped ? bounds[2] + call.y : bounds[3] + 1 - call.y - call.height;   // screen, top row
    if (glass.state != 2 || call.data2 || call.rowBytes2 || call.shiftX || call.shiftY || call.scale != 1 || call.format != glass.format ||
        x < glass.left || y < glass.top || x + call.width > glass.right || y + call.height > glass.bottom) {
        glass.ca++;
        return false;
    }
    tGlassDeclined = false;
    gGlassReaders++;
    hold.unlock();
    const uint8_t *from = glass.pixels + (y - glass.top) * glass.rowBytes + (x - glass.left) * 4;
    for (int row = 0; row < call.height; row++)
        memcpy(static_cast<uint8_t *>(call.data) + row * call.rowBytes, from + row * glass.rowBytes, call.width * 4);
    hold.lock();
    gGlassReaders--;
    glass.served++;
    gGlassDone.notify_all();
    return true;
}

// glassprobe (header of 6.): the fetch's renderer renders the window's redrawn part without CA's clear (the window's flags and the
// global flags less 0x400, its WindowServer-aware backdrops invalidated before each render) onto opaque black, opaque white and a
// checkerboard of the two; the fetch's own flags, rect and destination are set back. backdropfillauto takes a window without
// backdrop layers with glass in 256 pixels or 1% of the part probed.
static void glassProbe(const FetchCall &call, void *update)
{
    const char *window = *reinterpret_cast<char *const *>(call.layerKit);
    const void *region = call.source ? *reinterpret_cast<const void *const *>(call.source + 0x1a8) : nullptr;
    if (!window || !region || !gRegionBounds || !gSetFeatureFlags || call.data2 || call.rowBytes2 || call.scale != 1 || call.shiftX ||
        call.shiftY)
        return;
    uint32_t backdrops = backdropLayers(update);
    size_t bpp = (*reinterpret_cast<const uint64_t *>(call.source + 0x248) >> 8) & 0xff;
    if ((backdrops ? !gGlassProbe && !gGlassProbeAll : !gGlassProbeAll && !gGlassAuto) || (bpp != 4 && bpp != 8))
        return;
    auto *bounds = reinterpret_cast<const int32_t *>(call.source + 0x50);
    CGRect shape = gRegionBounds(region);
    long x0 = std::max(long(bounds[0]), long(floor(shape.origin.x))), x1 = std::min(bounds[1] + 1L, long(ceil(shape.origin.x + shape.size.width)));
    long y0 = std::max(long(bounds[2]), long(floor(shape.origin.y))), y1 = std::min(bounds[3] + 1L, long(ceil(shape.origin.y + shape.size.height)));
    long width = x1 - x0, height = y1 - y0;
    if (width < 64 || height < 64 || width * height > 1280L * 800)
        return;
    uint32_t id = *reinterpret_cast<const uint32_t *>(window);
    {
        static std::mutex lock;
        static struct { uint32_t id; uint64_t ns; } probed[32];
        static unsigned next;
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        std::lock_guard<std::mutex> hold(lock);
        auto *slot = &probed[next % 32];
        bool seen = false;
        for (auto &entry : probed)
            if (entry.id == id)
                slot = &entry, seen = true;
        if (seen && now - slot->ns < 5000000000ull)
            return;
        next += !seen;
        *slot = {id, now};
    }
    uint32_t flags = *reinterpret_cast<const uint32_t *>(call.layerKit + 0x18) | 0x80;   // as _CGLayerKitFetch
    size_t rowBytes = width * bpp, size = rowBytes * height;
    uint8_t *pixels[3] = {};   // black, white, checkerboard
    for (uint8_t *&buffer : pixels)
        buffer = static_cast<uint8_t *>(malloc(size));
    uint64_t blackPixel = bpp == 4 ? 0xff000000ull : 0x3c00000000000000ull;   // 8 bytes: half floats, alpha last (1.0 = 0x3c00)
    uint64_t whitePixel = bpp == 4 ? 0xffffffffull : 0x3c003c003c003c00ull, zeroPixel = 0;
    if (pixels[0] && pixels[1] && pixels[2]) {
        for (long row = 0; row < height; row++)
            for (long column = 0; column < width; column++) {
                size_t at = row * rowBytes + column * bpp;
                memcpy(pixels[0] + at, &blackPixel, bpp), memcpy(pixels[1] + at, &whitePixel, bpp);
                memcpy(pixels[2] + at, ((column >> 3) ^ (row >> 3)) & 1 ? &whitePixel : &blackPixel, bpp);
            }
        long x = x0 - bounds[0], y = call.flipped ? y0 - bounds[2] : bounds[3] + 1 - y1;   // update space (memoFind)
        CGRect rect = {{double(x), double(y)}, {double(width), double(height)}};
        bool invalidated = false, direct = false, globalClear = glassGlobalClearOff();
        gSetFeatureFlags(call.renderer, flags & ~kFeatureClear);
        for (int k = 0; k < 3; k++) {
            if (!gGlassSurface || bpp == 4)   // as glassBegin: never a capture of CA's zeroed surface with backdropsurface
                invalidated |= glassInvalidateWS(update, x, y, width, height);   // each render captures over its own fill
            gSetUpdateRect(call.renderer, &rect);
            gSetDestination(call.renderer, pixels[k], rowBytes, reinterpret_cast<void *>(call.format), nullptr, 0, x, y, int(width),
                            int(height));
            if (bpp == 4) {   // as glassRender, so that backdropsurface's glass shows here, and ownblur's over its own fill
                if (gOwnBlur)
                    ownBlur(update, bounds, call.flipped, pixels[k], rowBytes, x0, y0, width, height, id, nullptr);
                direct |= glassRenderOnto(call.renderer, update, pixels[k], rowBytes, x, y, width, height, call.flipped);
            } else
                caRender(call.renderer, update);
        }
        if (globalClear)
            glassGlobalClearBack();
        gSetFeatureFlags(call.renderer, flags);
        gSetUpdateRect(call.renderer, &call.rect);
        gSetDestination(call.renderer, call.data, call.rowBytes, reinterpret_cast<void *>(call.format), nullptr, 0, call.x, call.y,
                        call.width, call.height);
        auto near = [bpp](const uint8_t *a, const uint8_t *b) {   // 8 bits: within 2 a channel; half floats: the same
            if (bpp != 4)
                return !memcmp(a, b, bpp);
            for (int i = 0; i < 4; i++)
                if (abs(int(a[i]) - int(b[i])) > 2)
                    return false;
            return true;
        };
        enum { kZeroed, kNotDrawn, kOpaque, kTranslucent, kGlass, kKinds };
        unsigned long grey = 0;   // opaque pixels of exactly CA's software backdrop grey (header of 6.: 0.5, 0.5, 0.5, 1.0)
        struct { unsigned long count; long left, top, right, bottom; } kinds[kKinds] = {};
        auto add = [&kinds](int k, long column, long row) {
            auto &kind = kinds[k];
            if (!kind.count++)
                kind.left = kind.right = column, kind.top = kind.bottom = row;
            kind.left = std::min(kind.left, column), kind.right = std::max(kind.right, column);
            kind.top = std::min(kind.top, row), kind.bottom = std::max(kind.bottom, row);
        };
        for (long row = 0; row < height; row++)
            for (long column = 0; column < width; column++) {
                size_t at = row * rowBytes + column * bpp;
                const uint8_t *b = pixels[0] + at, *w = pixels[1] + at, *c = pixels[2] + at;
                if (!memcmp(b, &zeroPixel, bpp) && !memcmp(w, &zeroPixel, bpp))
                    add(kZeroed, column, row);
                else if (!memcmp(b, &blackPixel, bpp) && !memcmp(w, &whitePixel, bpp))
                    add(kNotDrawn, column, row);
                else if (near(b, w)) {
                    add(kOpaque, column, row);
                    uint16_t h[4];   // 8 bytes: half floats 0.5 (0x3800), alpha 1.0
                    if (bpp == 4 ? abs(int(b[0]) - 0x80) <= 2 && abs(int(b[1]) - 0x80) <= 2 && abs(int(b[2]) - 0x80) <= 2 && b[3] == 0xff :
                                   (memcpy(h, b, 8), h[0] == 0x3800 && h[1] == 0x3800 && h[2] == 0x3800 && h[3] == 0x3c00))
                        grey++;
                } else
                    add(near(c, ((column >> 3) ^ (row >> 3)) & 1 ? w : b) ? kTranslucent : kGlass, column, row);
            }
        char box[kKinds][32];   // x,y wxh of each class, - for none
        for (int k = 0; k < kKinds; k++)
            if (kinds[k].count)
                snprintf(box[k], sizeof box[k], "%ld,%ld %ldx%ld", x0 + kinds[k].left, y0 + kinds[k].top, kinds[k].right - kinds[k].left + 1,
                         kinds[k].bottom - kinds[k].top + 1);
            else
                snprintf(box[k], sizeof box[k], "-");
        bool taken = gGlassAuto && !backdrops && kinds[kGlass].count >= std::max(256ul, (unsigned long)(width * height / 100));
        if (gGlassAuto && !backdrops)
            glassAutoMark(id, taken);
        // Four short lines, the counts first: the kernel console cuts a long one (gp6 lost all past "opaque").
        const char *name = getprogname();
        fprintf(stderr, "AVFSoftMetal: %s: glass probe window %u: zeroed %lu, not drawn %lu, opaque %lu, translucent %lu, glass %lu, "
                "grey %lu%s\n", name, id, kinds[kZeroed].count, kinds[kNotDrawn].count, kinds[kOpaque].count, kinds[kTranslucent].count,
                kinds[kGlass].count, grey, direct ? " (direct)" : "");
        fprintf(stderr, "AVFSoftMetal: %s: glass probe window %u at %ld,%ld %ldx%ld: backdrops %u, WindowServer-aware %u%s, flags %#x%s, "
                "fill %02x, format %#lx, bpp %zu%s\n", name, id, x0, y0, width, height, backdrops,
                gWSAwareBackdrops ? gWSAwareBackdrops(update) : 0, invalidated ? " (invalidated)" : "", flags,
                globalClear ? " (global clear out)" : "", call.fill, call.format, bpp, taken ? "; backdropfill takes it" : "");
        fprintf(stderr, "AVFSoftMetal: %s: glass probe window %u bounds: zeroed %s, not drawn %s, opaque %s\n", name, id, box[kZeroed],
                box[kNotDrawn], box[kOpaque]);
        fprintf(stderr, "AVFSoftMetal: %s: glass probe window %u bounds: translucent %s, glass %s\n", name, id, box[kTranslucent],
                box[kGlass]);
    }
    for (uint8_t *buffer : pixels)
        free(buffer);
}

// A fetch's pixels, once avfMemoRender knows the render is a fetch's: from its window's snapshot (5.), glass render (6.) or memo
// (4.), else CA's.
static void fetchRender(const FetchCall &call, void *renderer, void *update)
{
    bool probe = gGlassProbe || gGlassProbeAll || gGlassAuto;   // after the fetch's pixels when they do not come from CA here
    tGlassDeclined = false;
    if (call.snap == kSnapDraw && snapDraw(call)) {
        if (probe)
            glassProbe(call, update);
        return;
    }
    if (gGlassFill && glassServe(call, update)) {   // after the render it was served from (header of 6.)
        gSpeedGlassServed.fetch_add(1, std::memory_order_relaxed);
        if (probe)
            glassProbe(call, update);
        if (call.snap == kSnapKeep)
            snapKeep(call);
        return;
    }
    if (probe)
        glassProbe(call, update);
    if ((gMemoOn || gMemoLog) && memoServe(call, update)) {
        gSpeedMemoServed.fetch_add(1, std::memory_order_relaxed);
    } else {
        uint64_t start = gSpeedLog ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
        caRender(renderer, update);
        gSpeedCA.fetch_add(1, std::memory_order_relaxed);
        if (start) {
            uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
            gSpeedCANs.fetch_add(ns, std::memory_order_relaxed);
            caWindowCount(call, tRenderWindow, ns);   // gp32-faults: whose fetches CA took, and why
        }
    }
    if (call.snap == kSnapKeep)
        snapKeep(call);
}

static void avfMemoRender(void *renderer, void *update)
{
    if (gRemoteCompositing.load(std::memory_order_relaxed))
        return gRenderNext(renderer, update);
    auto from = reinterpret_cast<uintptr_t>(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address));
    FetchCall call = tCall;
    tCall.renderer = nullptr;
    if (from != gFetch + kAfterRender || call.renderer != renderer || !call.destination)
        return gRenderNext(renderer, update);
    tRenderWindow = call.layerKit ? **reinterpret_cast<const uint32_t *const *>(call.layerKit) : 0;
    animNote(update, tRenderWindow);
    if (gGlassSubstitute)   // 6.
        gSetSubstituteColor(renderer, gSubstitute[0], gSubstitute[1], gSubstitute[2], gSubstitute[3]);
    fetchRender(call, renderer, update);
}

static intptr_t gMemoSlide;
static bool gMemoReady;   // the drag-fix wrappers the memo records fetches in are in place

static void installMemo(intptr_t slide)
{
    gMemoOn = flagOrDefault("memo");   // cpu-speed: a built-in default
    gMemoLog = !access("/var/db/AVFSoftMetal.memolog", F_OK);
    gMemoNoGlass = !flagFile("memoglass") || flagFile("memonoglass");
    gSpeedLog = flagFile("speedlog");
    glassFlags();
    if (!gMemoOn && !gMemoLog && !gDragFreeze && !gGlassFill && !gGlassProbe && !gGlassProbeAll && !gGlassSubstitute)
        return;
    // fetchRecord relies on these: layer_blit_entry stores each layer's record (the source first), keeps the record in a register
    // across its call of the fetch, and _CGLayerKitFetch saves that register and its frame where fetchRecord reads them.
    void *blit = reinterpret_cast<void *>(kBlitEntry + slide), *fetch = reinterpret_cast<void *>(gFetch);
    if (!access("/var/db/AVFSoftMetal.roi", F_OK) || !gComposite || !readable(kBlitEntry + slide, kAfterBlitFetch) ||
        !codeIs(blit, 0x160, {0xa9003dae}) || !codeIs(blit, 0x338, {0x8b0812bb}) || !codeIs(blit, 0x3a4, {0xf9400360}) ||
        !codeIs(blit, 0x3d0, {0xd63f091f}) || !readable(gFetch, 0x1ac) || !codeIs(fetch, 0x4, {0xd102c3ff}) ||
        !codeIs(fetch, 0xc, {0xa9056ffc}) || !codeIs(fetch, 0x20, {0xa90a7bfd, 0x910283fd}) || !codeIs(fetch, 0x1a4, {0xaa1b03e0, 0x95596392})) {
        fprintf(stderr, "AVFSoftMetal: %s: memo and snapshots: not installed (the ROI hook, no composite hook, or not the SkyLight of "
                "macOS 27.2)\n", getprogname());
        return;
    }
    gBlitFetchReturn = kBlitEntry + kAfterBlitFetch + slide;
    gRegionBounds = reinterpret_cast<CGRect (*)(const void *)>(dlsym(RTLD_DEFAULT, "CGRegionGetBoundingBox"));
    gMemoInstalled = redirectSkyLightCall("CARenderOGLRender", (void *)avfMemoRender, (void **)&gRenderNext);
    gSnapOn = gMemoInstalled && gDragFreeze;
    fprintf(stderr, "AVFSoftMetal: %s: memo %s%s, tiles of %ld rows by %ld columns or more, region bounds %s, tiles from %s, windows "
            "with backdrops %s; speed log %s\n", getprogname(), gMemoInstalled ? (gMemoOn ? "on" : "off") : "failed",
            gMemoLog ? " (logging)" : "", kMemoBand, kMemoTile, gRegionBounds ? "found" : "not found",
            gMemoZero ? "zero (memozero)" : "their fetches' fill", !gBackdropLayerCount ? "not known" : gMemoNoGlass ? "left to CA" :
            "memoized (memoglass)", gSpeedLog ? "on" : "off");
    fprintf(stderr, "AVFSoftMetal: %s: snapshots %s\n", getprogname(),
            gSnapOn ? gSnapAnyFill ? "on (windows with backdrop layers are drawn from them while displaced), any fill (snapanyfill)"
                               : "on (windows with backdrop layers are drawn from them while displaced)"
                    : gDragFreeze ? "failed" : "off");
    if (gGlassFill || gGlassProbe || gGlassProbeAll || gGlassSubstitute || gGlassLog) {
        if (!gMemoInstalled)
            gGlassFill = gGlassProbe = gGlassProbeAll = gGlassAuto = gGlassSubstitute = gGlassSurface = gGlassWS = false;
        char substitute[64] = "off";
        if (gGlassSubstitute)
            snprintf(substitute, sizeof substitute, "%.2f %.2f %.2f %.2f", gSubstitute[0], gSubstitute[1], gSubstitute[2], gSubstitute[3]);
        fprintf(stderr, "AVFSoftMetal: %s: glass: built-in defaults %s; animation watch %s, render sampler %s\n", getprogname(),
                defaultsOff() ? "off (nodefaults)" : "on (backdropfill cabackdrops backdropsurface ownblur memo glassclip sdftiles capool; "
                "no<flag>: off)",
                gAnimWatch ? "on" : "off", gSampleMs ? "on" : "off");
        fprintf(stderr, "AVFSoftMetal: %s: glass: backdrop fill %s (margin %ld, %u windows%s, %s%s), substitute colour %s, probe %s%s%s\n",
                getprogname(), gGlassFill ? gRegionBounds ? gGlassClip ? "on, nested passes clipped (glassclip)" : "on" :
                "failed (no region bounds)" : "off", gGlassMargin, gGlassWindows,
                gGlassSwap ? ", red and blue swapped" : "", gGlassClear ? "CA's clear kept" : gSetFeatureFlags ? "without CA's clear" :
                "CA's clear kept (no CARenderOGLSetFeatureFlags)", gGlassAuto ? ", probed windows too" : "", substitute,
                gGlassProbeAll ? "every window" : gGlassProbe && gGlassAuto ? "every window" : gGlassProbe ? "windows with backdrop layers" :
                gGlassAuto ? "windows without backdrop layers" : "off", gGlassLog ? ", logging" : "",
                gGlassList ? ", window list" : "");
        if (gGlassFill || gGlassProbe || gGlassProbeAll) {   // header of 6.
            uint32_t global = gGlobalFeatureFlags ? gGlobalFeatureFlags() : 0;
            fprintf(stderr, "AVFSoftMetal: %s: glass: CA global feature flags %s%#x (%s)\n", getprogname(),
                    gGlobalFeatureFlags ? "" : "unknown ", global, !(global & kFeatureClear) ? "no clear" : gGlassClear ?
                    "clear, kept (backdropclear)" : gSetGlobalFeatureFlags ? "clear, taken out for the glass renders" : "clear, kept (no setter)");
            bool asked = flagOrDefault("backdropsurface");
            fprintf(stderr, "AVFSoftMetal: %s: glass: backdrop surface %s, WindowServer-aware backdrops %s\n", getprogname(),
                    gGlassSurface ? "on" : !asked ? "off" : !gGlassFill ? "off (no backdropfill)" : "failed (not the QuartzCore it knows)",
                    !gGlassFill ? "left alone (no backdropfill)" : !gGlassWS ? "left alone (no wsbackdrops)" :
                    !gInvalidateBackdrops || !gRegionCreateWithRect || !gWSAwareBackdrops ?
                    "left alone (QuartzCore functions not found)" : gGlassSurface ? "invalidated for the glass windows" :
                    "invalidated for the glass windows (wsbackdrops)");
            fprintf(stderr, "AVFSoftMetal: %s: glass: own blur %s (corner %.0f, tint %.2f, saturation %.2f%s; %s)\n", getprogname(),
                    !gOwnBlur ? "off" : !gGlassFill ? "off (no backdropfill)" : !gAllBackdropInfo ? "failed (no backdrop layer info)" :
                    "on", gOwnCorner, gOwnTint, gOwnSaturation, gOwnFlip ? ", y flipped" : "", gOwnAll ?
                    "every entry at its bounds (ownblurall)" : gOwnWalk ? "platters from the backdrop list; in-window, under-glass and "
                    "covered entries left" : "platters at the bounds (backdrop list unknown); in-window, under-glass, covered left");
            if (gSdfTiles)
                fprintf(stderr, "AVFSoftMetal: %s: glass: sdf tiles %s (tint %.2f, blur %.0f, rim %.2f)\n", getprogname(),
                        !gOwnBlur || !gGlassFill ? "off (no own blur)" : !gOwnWalk ? "off (needs the backdrop list)" : gOwnAll ?
                        "off (ownblurall)" : "on: a glass entry's SDF elements drawn as tiles, else its platter", gTileTint, gTileBlur,
                        gTileRim);
            if (gLayerLog)
                fprintf(stderr, "AVFSoftMetal: %s: glass: layer log %s\n", getprogname(), gSdfTiles && gOwnBlur && gOwnWalk ?
                        "on (a window of 3 tiles or more: its layers' contents and filters)" : "off (needs sdftiles)");
        }
    }
}

__attribute__((constructor)) static void fixDragOrigin()
{
    if (strcmp(getprogname(), "WindowServer"))
        return;
    gDragCorrect = access("/var/db/AVFSoftMetal.nodragfix", F_OK) != 0;
    gDragLog = !access("/var/db/AVFSoftMetal.draglog", F_OK);
    gDragLogFetch = !access("/var/db/AVFSoftMetal.draglogfetch", F_OK);
    if (!gDragCorrect && !gDragLog && !gDragLogFetch && access("/var/db/AVFSoftMetal.memo", F_OK) && access("/var/db/AVFSoftMetal.memolog", F_OK) &&
        !flagOrDefault("backdropfill") && access("/var/db/AVFSoftMetal.glassprobe", F_OK) &&
        access("/var/db/AVFSoftMetal.glassprobeall", F_OK) && access("/var/db/AVFSoftMetal.glasslist", F_OK) &&
        access("/var/db/AVFSoftMetal.substitute", F_OK))   // 6. needs the wrappers too
        return;
    bool found;
    intptr_t slide = skyLightSlide(&found);
    void *fetch = reinterpret_cast<void *>(kLayerKitFetch + slide);
    void *layerGen = reinterpret_cast<void *>(kLayerGenCABacked + slide);
    if (!found || !readable(kLayerKitFetch + slide, 0x1a4) || !readable(kLayerGenCABacked + slide, 0x368) ||
        !readable(kSetSystemTransform + slide, 0x84) ||
        !codeIs(fetch, 0x38, {0xf940241c}) ||                                         // the layerkit struct (x28, the thunk)
        !codeIs(fetch, 0x90, {0x1e21cc08}) ||                                         // the scale (s8, the thunk)
        !codeIs(fetch, 0xa4, {0x3940638a, 0x3700014a}) ||                             // flipped: layerKit[0x18] & 1
        !codeIs(fetch, 0x150, {0x910063e1, 0xaa1b03e0, 0x955963d6, 0x1e22c100}) ||    // its CARenderOGLSetUpdateRect call
        !codeIs(fetch, 0x194, {0xaa1803e6, 0xaa1903e7, 0x955963f9, 0xf9400b81}) ||    // its CARenderSoftwareSetDestination call, then the update
        !codeIs(layerGen, 0x214, {0xa9007c14}) ||                                     // the layerkit struct starts with the window
        !codeIs(layerGen, 0x360, {0xfd428680, 0xfd428a81}) ||                         // origin4a8 (windowField 0x508, 0x510)
        !codeIs(reinterpret_cast<void *>(kSetSystemTransform + slide), 0x80, {0x911aa268})) {   // origin528: the inverse it keeps
        fprintf(stderr, "AVFSoftMetal: %s: drag fix: not the SkyLight of macOS 27.2\n", getprogname());
        return;
    }
    void *isDragging = reinterpret_cast<void *>(kPKGWindowIsDragging + slide);
    if (readable(kPKGWindowIsDragging + slide, 0x30) && codeIs(isDragging, 0, {0xb0343f88, 0xf9433108, 0xb4000248, 0xd503237f}) &&
        codeIs(isDragging, 0x2c, {0xb9400014}))
        gWindowIsDragging = reinterpret_cast<bool (*)(const void *)>(
            ptrauth_sign_unauthenticated(isDragging, ptrauth_key_function_pointer, 0));
    gFetch = reinterpret_cast<uintptr_t>(fetch);
    // The probe (above) needs the source layer (layer_blit_entry's record, as 4.) and the fetch's destination format, which
    // _CGLayerKitFetch takes from a table by the source's type (gFormatTable; the type test is dragProbe's).
    void *blit = reinterpret_cast<void *>(kBlitEntry + slide);
    if (readable(kBlitEntry + slide, kAfterBlitFetch) && codeIs(blit, 0x160, {0xa9003dae}) && codeIs(blit, 0x338, {0x8b0812bb}) &&
        codeIs(blit, 0x3a4, {0xf9400360}) && codeIs(blit, 0x3d0, {0xd63f091f}) && codeIs(fetch, 0x4, {0xd102c3ff}) &&
        codeIs(fetch, 0xc, {0xa9056ffc}) && codeIs(fetch, 0x20, {0xa90a7bfd, 0x910283fd}))
        gBlitFetchReturn = kBlitEntry + kAfterBlitFetch + slide;
    if (codeIs(fetch, 0x44, {0xb9418008, 0x51001108, 0x7100211f}) && codeIs(fetch, 0x54, {0x528028a9}) &&
        codeIs(fetch, 0x7c, {0xb00010c9, 0x9110c129}) && codeIs(fetch, 0xe0, {0xf8685928}) && readable(0x182c3d430 + slide, 9 * 8))
        gFormatTable = reinterpret_cast<const uint64_t *>(0x182c3d430 + slide);
    gSetScale = reinterpret_cast<void (*)(void *, double)>(dlsym(RTLD_DEFAULT, "CARenderOGLSetScale"));
    gSetFeatureFlags = reinterpret_cast<void (*)(void *, uint32_t)>(dlsym(RTLD_DEFAULT, "CARenderOGLSetFeatureFlags"));
    gProbeRender = reinterpret_cast<RenderFn>(dlsym(RTLD_DEFAULT, "CARenderOGLRender"));
    gDragRegionBounds = reinterpret_cast<CGRect (*)(const void *)>(dlsym(RTLD_DEFAULT, "CGRegionGetBoundingBox"));
    gBackdropLayerCount = reinterpret_cast<uint32_t (*)(const void *)>(dlsym(RTLD_DEFAULT, "CARenderUpdateGetBackdropLayerCount"));
    gMemoZero = !access("/var/db/AVFSoftMetal.memozero", F_OK);
    gProbeGlass = !access("/var/db/AVFSoftMetal.probeglass", F_OK);
    gDragProbe = access("/var/db/AVFSoftMetal.nodragprobe", F_OK) && access("/var/db/AVFSoftMetal.roi", F_OK) && gBlitFetchReturn &&
                 gFormatTable && gSetScale && gSetFeatureFlags && gProbeRender;
    gDropShift = access("/var/db/AVFSoftMetal.nodropshift", F_OK) != 0;
    gDragGlassNoShift = !access("/var/db/AVFSoftMetal.dragglassnoshift", F_OK);
    gDragFreeze = gDragCorrect && gBackdropLayerCount && gBlitFetchReturn && access("/var/db/AVFSoftMetal.nodragfreeze", F_OK);
    gSnapAnyFill = !access("/var/db/AVFSoftMetal.snapanyfill", F_OK);
    // The settle (header of 3.): CGXWindowByID, CGXInvalidateDisplayShape (its third argument the region) and
    // CGXScheduleUpdateAllDisplays (its third the reason, a CFString), their code checked; the last two take a null connection.
    constexpr uintptr_t kWindowByID = 0x1829fd304, kInvalidateDisplayShape = 0x182785608, kScheduleUpdateAllDisplays = 0x18291ff44;
    void *byID = reinterpret_cast<void *>(kWindowByID + slide), *invalidate = reinterpret_cast<void *>(kInvalidateDisplayShape + slide);
    void *schedule = reinterpret_cast<void *>(kScheduleUpdateAllDisplays + slide);
    gRegionCreateWithRect = reinterpret_cast<const void *(*)(CGRect)>(dlsym(RTLD_DEFAULT, "CGRegionCreateWithRect"));
    gRegionUnion = reinterpret_cast<const void *(*)(const void *, const void *)>(dlsym(RTLD_DEFAULT, "CGRegionCreateUnionWithRegion"));
    if (gDragCorrect && gWindowIsDragging && gRegionCreateWithRect && gRegionUnion && access("/var/db/AVFSoftMetal.nodragsettle", F_OK) &&
        readable(kWindowByID + slide, 4) && readable(kInvalidateDisplayShape + slide, 0x2c) && readable(kScheduleUpdateAllDisplays + slide, 0x24) &&
        codeIs(byID, 0, {0x17ffe211}) && codeIs(invalidate, 0, {0xd503237f, 0xa9bb67fa}) &&
        codeIs(invalidate, 0x1c, {0xaa0203f5, 0xaa0103f4, 0xaa0003f3, 0xaa0203e0}) && codeIs(schedule, 0, {0xd503237f}) &&
        codeIs(schedule, 0x18, {0xaa0203f5, 0xaa0103f3, 0xaa0003f4})) {
        gWindowByID = reinterpret_cast<const char *(*)(uint32_t)>(ptrauth_sign_unauthenticated(byID, ptrauth_key_function_pointer, 0));
        gInvalidateDisplayShape = reinterpret_cast<void (*)(void *, void *, const void *)>(
            ptrauth_sign_unauthenticated(invalidate, ptrauth_key_function_pointer, 0));
        gScheduleUpdateAllDisplays = reinterpret_cast<void (*)(void *, uint32_t, CFStringRef)>(
            ptrauth_sign_unauthenticated(schedule, ptrauth_key_function_pointer, 0));
        gDragSettle = true;
    }
    if (redirectSkyLightCall("CARenderOGLSetUpdateRect", (void *)avfDragSetUpdateRectThunk, (void **)&gSetUpdateRect) &&
        redirectSkyLightCall("CARenderSoftwareSetDestination", (void *)avfDragSetDestination, (void **)&gSetDestination))
        gMemoSlide = slide, gMemoReady = true;   // installed by wrapCompositorSW (below, a later constructor): it needs gComposite
    fprintf(stderr, "AVFSoftMetal: %s: drag fix %s%s (shift origin4a8 - origin528), PKGWindowIsDragging %s, probe %s%s, after the drop %s, "
            "settle %s%s\n", getprogname(), gDragCorrect ? "on" : "off", gDragLog ? " (logging)" : "", gWindowIsDragging ? "found" : "not found",
            gDragProbe ? "on" : "off", gDragProbe && !gProbeGlass ? " (not windows with backdrops)" : "",
            gDropShift && gDragProbe ? "a shift the probe confirms" : "no shift", gDragSettle ? "on" : "off",
            gDragGlassNoShift ? ", windows with backdrops never shifted (dragglassnoshift)" : "");
}

// 2. Window shadows. With the CPU compositor every window had a dark block of its own size and shape beside and above it, black
// where nothing was drawn beneath (no wallpaper yet): its legacy shadow, drawn flat (no blur) and out of place; CompositorSW's
// shadow-mask methods (CreateShadowFromMask, CreateShadowFromLayers) were not even called for it. WindowServer's debug option
// 0x4000 turns window shadows off: CGXWindowIsShadowed answers no, and nothing
// else in macOS 27.2's SkyLight reads that bit. Clients may not set it (CGSSetDebugOptions: kCGErrorInvalidConnection), so it is set
// here, in WindowServer, at start and again before each composite (in case WindowServer sets its debug options later).
// /var/db/AVFSoftMetal.shadows (any content) keeps the shadows.
static constexpr uint32_t kDebugNoShadows = 0x4000;
static volatile uint32_t *gDebugOptions;

// _CGSDebugOptionFlags_: by name, or through the GOT slot CGXWindowIsShadowed reads it from (at macOS 27.2's shared cache
// addresses plus the slide, once its code is checked).
static volatile uint32_t *findDebugOptions()
{
    if (void *symbol = dlsym(RTLD_DEFAULT, "_CGSDebugOptionFlags_"))
        return static_cast<volatile uint32_t *>(symbol);
    bool found;
    intptr_t slide = skyLightSlide(&found);
    uintptr_t isShadowed = 0x18275b04c + slide, got = 0x1e015ce78 + slide;
    if (!found || !readable(isShadowed, 16) || !readable(got, 8) ||
        !codeIs(reinterpret_cast<void *>(isShadowed), 0, {0xb02ed008, 0xf9473d08, 0x39400508, 0x37300208}))
        return nullptr;
    return *reinterpret_cast<volatile uint32_t **>(got);
}

static void noShadows()
{
    if (gDebugOptions && !(*gDebugOptions & kDebugNoShadows))
        *gDebugOptions |= kDebugNoShadows;
}

__attribute__((constructor)) static void wrapCompositorSW()
{
    if (strcmp(getprogname(), "WindowServer"))
        return;
    if (access("/var/db/AVFSoftMetal.shadows", F_OK)) {
        gDebugOptions = findDebugOptions();
        noShadows();
        fprintf(stderr, "AVFSoftMetal: %s: window shadows %s\n", getprogname(),
                gDebugOptions ? "off (debug option 0x4000)" : "left on: _CGSDebugOptionFlags_ not found");
    }
    // CompositeLayersToDestination: its start, and its reads of the destination's type and surface (kDestinationType,
    // kDestinationSurface)
    if (access("/var/db/AVFSoftMetal.nocarry", F_OK)) {
        gComposite = reinterpret_cast<CompositeFn>(hookCompositorSW(
            "CompositeLayersToDestination", 0x90, 0x397c, 0x182b116c4,
            {{0, {0xd503237f, 0xd10203ff}}, {0x58, {0xb9401276, 0x71000adf}}, {0x84, {0xf9404e75}}}, (void *)compositeOntoLastFrame));
        if (gComposite) {
            // The two callers (above): their options argument (2 or 0), then the virtual call.
            bool found;
            intptr_t slide = skyLightSlide(&found);
            void *display = reinterpret_cast<void *>(0x182ab5800 + slide), *capture = reinterpret_cast<void *>(0x1827adb10 + slide);
            if (readable(0x182ab5800 + slide, 12) && readable(0x1827adb10 + slide, 12) &&
                codeIs(display, 0, {0x52800043, 0xf2e72f90, 0xd73f0910}) && codeIs(capture, 0, {0xd2800003, 0xf2e72f90, 0xd73f0910})) {
                gDisplayComposite = 0x182ab580c + slide;
                gCaptureComposite = 0x1827adb1c + slide;
            }
            gCarryLog = !access("/var/db/AVFSoftMetal.carrylog", F_OK);
            fprintf(stderr, "AVFSoftMetal: %s: carry only into display framebuffers: %s%s\n", getprogname(),
                    gDisplayComposite ? "yes" : "no (SkyLight's callers not found)", gCarryLog ? ", logging" : "");
            // FillSurface: its start, and where it keeps the surface and the colour
            gFill = reinterpret_cast<FillFn>(hookCompositorSW("FillSurface", 0xd0, 0x742f, 0x182b12700,
                                                              {{0, {0xd503237f, 0xd10283ff}}, {0x50, {0xaa0103f3, 0x3d8003e4}}},
                                                              (void *)fillOntoLastFrame));
            // CopySurface: its start, and where it keeps the destination and the source
            gCopy = reinterpret_cast<CopyFn>(hookCompositorSW("CopySurface", 0xe8, 0xc62b, 0x182b129a4,
                                                              {{0, {0xd503237f, 0x6db83bef}}, {0x2c, {0xaa0303f3}}, {0x54, {0xaa0103f4}}},
                                                              (void *)copyOntoLastFrame));
        }
    }
    // The capture format (after copyOntoLastFrame): CreateCaptureSurface's start, and its format argument passed on to
    // CaptureSurface's constructor and to WSIOSurfaceCreateWithFormat. On without the carry too: it fixes an abort.
    gCaptureLog = flagFile("capturelog");
    bool slideFound;
    gCaptureSlide = skyLightSlide(&slideFound);   // to name a surface's caller in the log
    if (!flagFile("nocapturebgra"))
        gCreateCapture = reinterpret_cast<CreateCaptureFn>(hookCompositorSW(
            "CreateCaptureSurface", 0xa0, 0x9425, 0x182b11c4c,
            {{0, {0xd503237f, 0x6db933ed}}, {0x30, {0xaa0303f4}}, {0x80, {0xaa1403e3}}, {0xfc, {0xaa1403e2}}},
            (void *)createCaptureSurfaceBGRA));
    else
        fprintf(stderr, "AVFSoftMetal: %s: CompositorSW::CreateCaptureSurface left alone (nocapturebgra)\n", getprogname());
    if (gMemoReady)
        installMemo(gMemoSlide);
}

__attribute__((constructor)) static void makeDeviceClass()
{
    Class base = objc_getClass("_MTLDevice");
    if (!base) {
        fprintf(stderr, "AVFSoftMetal: %s: no _MTLDevice class\n", getprogname());
        return;
    }
    Class cls = objc_allocateClassPair(base, "AVFSoftMetalSWDevice", 0);
    struct { SEL sel; IMP imp; const char *types; } own[] = {
        {@selector(name), (IMP)deviceName, "@16@0:8"},
        {@selector(registryID), (IMP)registryID, "Q16@0:8"},
        {sel_registerName("acceleratorPort"), (IMP)acceleratorPort, "I16@0:8"},
        {sel_registerName("_setAcceleratorService:"), (IMP)setAcceleratorService, "v24@0:8@16"},
        {sel_registerName("acceleratorService"), (IMP)acceleratorService, "@16@0:8"},
        {sel_registerName("_setDeviceWrapper:"), (IMP)setDeviceWrapper, "v24@0:8@16"},
        {sel_registerName("_deviceWrapper"), (IMP)deviceWrapper, "@16@0:8"},
        {sel_registerName("isLowPower"), (IMP)no, "B16@0:8"},
        {sel_registerName("isHeadless"), (IMP)no, "B16@0:8"},
        {sel_registerName("isRemovable"), (IMP)no, "B16@0:8"},
        {sel_registerName("hasUnifiedMemory"), (IMP)yes, "B16@0:8"},
        {sel_registerName("supportsFamily:"), (IMP)yes, "B24@0:8q16"},
        {sel_registerName("supportsFeatureSet:"), (IMP)yes, "B24@0:8Q16"},
        {sel_registerName("recommendedMaxWorkingSetSize"), (IMP)workingSet, "Q16@0:8"},
    };
    for (auto &m : own)
        class_addMethod(cls, m.sel, m.imp, m.types);
    // MTLAddDevice asserts that the device conforms to MTLDevice and to MTLDeviceSPI (which inherits MTLDevice); _MTLDevice itself
    // declares neither (Apple's device classes do, e.g. AGXG16GDevice). Methods of both that nothing implements become stubs.
    for (const char *name : {"MTLDeviceSPI", "MTLDevice"}) {
        if (Protocol *protocol = objc_getProtocol(name)) {
            class_addProtocol(cls, protocol);
            addProtocolStubs(cls, protocol);
        } else
            fprintf(stderr, "AVFSoftMetal: %s: no %s protocol\n", getprogname(), name);
    }
    class_addMethod(object_getClass(cls), @selector(resolveInstanceMethod:), (IMP)resolveInstanceMethod, "B24@0:8:16");
    objc_registerClassPair(cls);
    gDeviceClass = cls;
}

#ifndef AVF_SOFT_METAL_TEST
// Whether the boot arguments have name=VALUE with VALUE other than 0.
static bool bootArgumentOn(const char *name)
{
    char args[1024] = "";
    size_t size = sizeof args - 1;
    if (sysctlbyname("kern.bootargs", args, &size, nullptr, 0))
        return false;
    args[size < sizeof args ? size : sizeof args - 1] = 0;
    const size_t n = strlen(name);
    char *save = nullptr;
    for (char *word = strtok_r(args, " \t", &save); word; word = strtok_r(nullptr, " \t", &save))
        if (!strncmp(word, name, n) && word[n] == '=')
            return strcmp(word + n + 1, "0") != 0;
    return false;
}

// WS2 part 5 (avf/docs/reports/gpu-app-renderer.md, "WS2 part 5"): whether the boot arguments have avf-gpu-ws with a value other
// than 0 (make-avf-boot.py adds avf-gpu-ws=2 to a boot disk with the GPU bundle), which makes WindowServer ask AVFRemoteMetal
// without a flag.
static bool bootArgumentWindowServerGPU()
{
    return bootArgumentOn("avf-gpu-ws");
}

static const char kRemoteBundle[] = "/Library/GPUBundles/AVFRemoteMetal.bundle";

// The apps' Metal device (avf/docs/reports/gpu-app-renderer.md, "The apps' Metal device"): with the boot argument avf-gpu-apps not 0,
// whether AVFRemoteMetal's list, its bundle's Resources/apps.txt (a process's name first on a line, # a comment), names this
// process. A sandboxed app can read the bundle (it is where its Metal plugin lives) but not /var/db, where the flags are.
// AVFRemoteMetalSystemDevice reads the same line for the ports and the wait. Read once per process, and only with the boot
// argument.
static bool remoteAppListed()
{
    if (!bootArgumentOn("avf-gpu-apps"))
        return false;
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/Contents/Resources/apps.txt", kRemoteBundle);
    FILE *file = fopen(path, "r");
    if (!file) {   // an app's stderr goes nowhere: this goes to the unified log (log show), once per process
        os_log(OS_LOG_DEFAULT, "AVFSoftMetal: %{public}s: avf-gpu-apps is set, but the apps' list %{public}s cannot be read: %{public}s",
               getprogname(), path, strerror(errno));
        return false;
    }
    const char *name = getprogname();
    const size_t n = strlen(name);
    char line[256];
    bool found = false;
    while (!found && fgets(line, sizeof line, file)) {
        const char *at = line + strspn(line, " \t");
        found = *at != '#' && !strncmp(at, name, n) && (!at[n] || strchr(" \t\r\n#", at[n]));
    }
    fclose(file);
    return found;
}

@implementation AVFSoftMetalDevice
- (id)initWithAcceleratorPort:(io_service_t)port
{
    // IOGPUMetalDevice's initializer is not called (it opens the accelerator, which refuses), and this object is kept rather than
    // freed: -[IOGPUMetalDevice dealloc] would tear down what that initializer never made.
    static NSMutableArray *kept;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ kept = [NSMutableArray array]; });
    @synchronized(kept) {
        [kept addObject:self];
    }
    // GPU phase 1c (avf/docs/reports/gpu-app-renderer.md): a process with a flag /var/db/AVFRemoteMetal.NAME (NAME its getprogname)
    // gets the remote device, and so does (the apps' Metal device) one that AVFRemoteMetal's apps.txt names when the boot arguments
    // have avf-gpu-apps (remoteAppListed). AVFRemoteMetalSystemDevice reads the flag's or the list's port and wait, and refuses
    // WindowServer too. A process with neither pays one access() (and with avf-gpu-apps a read of the list) and loads nothing.
    char flag[PATH_MAX];
    snprintf(flag, sizeof flag, "/var/db/AVFRemoteMetal.%s", getprogname());
    if (strcmp(getprogname(), "WindowServer") && (!access(flag, R_OK) || remoteAppListed())) {
        static const char kRemote[] = "/Library/GPUBundles/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal";
        void *remote = dlopen(kRemote, RTLD_NOW | RTLD_LOCAL);
        auto make = remote ? (id (*)(uint64_t))dlsym(remote, "AVFRemoteMetalSystemDevice") : nullptr;
        uint64_t registry = 0;
        IORegistryEntryGetRegistryEntryID(port, &registry);
        if (id device = make ? make(registry) : nil)
            return device;
        if (!remote) {
            const char *why = dlerror();
            fprintf(stderr, "AVFSoftMetal: %s: %s\n", getprogname(), why);
            os_log(OS_LOG_DEFAULT, "AVFSoftMetal: %{public}s: %{public}s", getprogname(), why ? why : "dlopen failed");
        }
    }
    // WindowServer milestone 1 (avf/docs/reports/gpu-app-renderer.md): with the flag /var/db/AVFRemoteMetal.WindowServer, or (WS2
    // part 5, the default) the boot argument avf-gpu-ws not 0, AVFRemoteMetal decides by the boot argument avf-gpu-ws and the
    // flag (off, or the port, gate and trial; without one its defaults). avf-gpu-ws=1 or 2 answers the remote device once its
    // gate passes, and SkyLight composites with Metal; anything else, a flag saying off, a failed gate or a crash guard left from
    // the last WindowServer answers nil (avf-gpu-ws=dry: a dry run on a thread of its own), and WindowServer gets the device
    // below as before. Without the flag and the boot argument nothing is loaded; without the bundle, dlopen says why and
    // AVFSoftMetal composites.
    if (!strcmp(getprogname(), "WindowServer") && (!access(flag, R_OK) || bootArgumentWindowServerGPU())) {
        static const char kRemote[] = "/Library/GPUBundles/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal";
        void *remote = dlopen(kRemote, RTLD_NOW | RTLD_LOCAL);
        auto windowServer = remote ? (id (*)(uint64_t))dlsym(remote, "AVFRemoteMetalWindowServer") : nullptr;
        uint64_t registry = 0;
        IORegistryEntryGetRegistryEntryID(port, &registry);
        if (id device = windowServer ? windowServer(registry) : nil) {
            gRemoteCompositing = true;
            fprintf(stderr, "AVFSoftMetal: WindowServer: AVFRemoteMetal's device composites (CompositorMetal); the CPU compositor's "
                    "hooks stay and pass SkyLight's CoreAnimation calls through\n");
            return device;
        }
        if (!windowServer)
            fprintf(stderr, "AVFSoftMetal: WindowServer: no AVFRemoteMetalWindowServer: %s\n", remote ? "not in the bundle" : dlerror());
    }
    if (!gDeviceClass)
        return nil;
    // Only WindowServer gets the device: it composites on the CPU once it sees port 0. Other processes would render with it
    // (RenderBox in SecurityAgent called -newBufferWithBytes:length:options:, got nil and crashed); with no Metal device at all
    // they draw on the CPU. AVF_SOFT_METAL_ALL=1 in a process's environment gives it the device anyway.
    const char *all = getenv("AVF_SOFT_METAL_ALL");
    if (strcmp(getprogname(), "WindowServer") && !(all && *all == '1')) {
        static std::once_flag said;
        std::call_once(said, [] { fprintf(stderr, "AVFSoftMetal: %s: no device outside WindowServer\n", getprogname()); });
        return nil;
    }
    IORegistryEntryGetRegistryEntryID(port, &gRegistryID);
    id device = [[(Class)gDeviceClass alloc] init];
    fprintf(stderr, "AVFSoftMetal: %s: device for accelerator %#llx: %s\n", getprogname(), (unsigned long long)gRegistryID,
            device ? "registered, acceleratorPort 0 (software compositing)" : "init failed");
    return device;
}
@end
#endif
