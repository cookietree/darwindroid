/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddaudio-ctl: the guest's sound devices from the console shell, through CoreAudio's client API (avf/docs/reports/audio-bluetooth.md,
 * audio-mic.md).
 *
 *   ddaudio-ctl                 every output and input device, which are the defaults, and the state and counters of "Tablet Audio"
 *                                and "Tablet Microphone" (DarwinDroidAudio.driver); exit 0 when Tablet Audio exists, 1 when coreaudiod has
 *                                not loaded it
 *   ddaudio-ctl default         make Tablet Audio the default output and the system (alert) output, and Tablet Microphone the
 *                                default input
 *   ddaudio-ctl volume 0..1     Tablet Audio's volume (macOS's output volume when it is the default)
 *   ddaudio-ctl mute 1|0        its mute
 *   ddaudio-ctl record [SEC]    run input IO on Tablet Microphone for SEC seconds (default 5) and print each second's peak and RMS
 *                                level: the tablet's microphone opens for that long. All zeros with the plug-in's "frames out" growing
 *                                means macOS (TCC) gave this process silence, not that the microphone is silent. */
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TABLET_UID "dev.darwindroid.audio.output"
#define MIC_UID "dev.darwindroid.audio.input"
#define STATUS_PROPERTY 0x75787374u   /* 'uxst': the plug-in's counters, a CFString (DarwinDroidAudio.c) */

static AudioObjectPropertyAddress addr(AudioObjectPropertySelector s, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress a = {s, scope, kAudioObjectPropertyElementMain};
    return a;
}

static OSStatus get(AudioObjectID o, AudioObjectPropertySelector s, AudioObjectPropertyScope scope, UInt32 size, void *out) {
    AudioObjectPropertyAddress a = addr(s, scope);
    return AudioObjectGetPropertyData(o, &a, 0, NULL, &size, out);
}

static UInt32 get_u32(AudioObjectID o, AudioObjectPropertySelector s, AudioObjectPropertyScope scope, UInt32 fallback) {
    UInt32 v = fallback;
    return get(o, s, scope, sizeof v, &v) == 0 ? v : fallback;
}

static void get_string(AudioObjectID o, AudioObjectPropertySelector s, char *out, size_t size) {
    CFStringRef str = NULL;
    snprintf(out, size, "?");
    if (get(o, s, kAudioObjectPropertyScopeGlobal, sizeof str, &str) == 0 && str) {
        CFStringGetCString(str, out, (CFIndex)size, kCFStringEncodingUTF8);
        CFRelease(str);
    }
}

static AudioObjectID device_for(CFStringRef uid) {
    AudioObjectPropertyAddress a = addr(kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal);
    AudioObjectID device = kAudioObjectUnknown;
    UInt32 size = sizeof device;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof uid, &uid, &size, &device) != 0) return kAudioObjectUnknown;
    return device;
}

static AudioObjectID tablet_device(void) { return device_for(CFSTR(TABLET_UID)); }

static void list_devices(const AudioObjectID *devices, UInt32 count, AudioObjectPropertyScope scope, const char *kind, AudioObjectID def,
                         AudioObjectID sys) {
    unsigned found = 0;
    for (UInt32 i = 0; i < count; i++) {
        AudioObjectPropertyAddress s = addr(kAudioDevicePropertyStreams, scope);
        UInt32 streams = 0;
        AudioObjectGetPropertyDataSize(devices[i], &s, 0, NULL, &streams);
        if (!streams) continue;
        char name[128], uid[128];
        get_string(devices[i], kAudioObjectPropertyName, name, sizeof name);
        get_string(devices[i], kAudioDevicePropertyDeviceUID, uid, sizeof uid);
        printf("%s %u: \"%s\" (%s)%s%s\n", kind, devices[i], name, uid, devices[i] == def ? " [default]" : "",
               devices[i] == sys ? " [system]" : "");
        found++;
    }
    if (!found) printf("no %s devices\n", kind);
}

static void print_counters(AudioObjectID device) {
    char text[700];
    get_string(device, STATUS_PROPERTY, text, sizeof text);
    printf("  %s\n", strcmp(text, "?") ? text : "(no counters: the plug-in's status property did not answer)");
}

static int status(void) {
    AudioObjectPropertyAddress a = addr(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &size) != 0) {
        printf("ddaudio-ctl: coreaudiod does not answer\n");
        return 1;
    }
    AudioObjectID *devices = malloc(size ? size : 1);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, devices);
    AudioObjectID def = get_u32(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, 0);
    AudioObjectID sys = get_u32(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultSystemOutputDevice, kAudioObjectPropertyScopeGlobal, 0);
    AudioObjectID input = get_u32(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, 0);
    list_devices(devices, size / (UInt32)sizeof *devices, kAudioObjectPropertyScopeOutput, "output", def, sys);
    list_devices(devices, size / (UInt32)sizeof *devices, kAudioObjectPropertyScopeInput, "input", input, kAudioObjectUnknown);
    free(devices);
    AudioObjectID tablet = tablet_device();
    if (tablet == kAudioObjectUnknown) {
        printf("Tablet Audio: missing (is /Library/Audio/Plug-Ins/HAL/DarwinDroidAudio.driver there, and in the trust cache?)\n");
        return 1;
    }
    Float32 volume = -1;
    get(tablet, kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, sizeof volume, &volume);
    Float64 rate = 0;
    get(tablet, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, sizeof rate, &rate);
    UInt32 latency = get_u32(tablet, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput, 0);
    printf("Tablet Audio: device %u, %s%s, running %u, %.0f Hz, volume %.2f, mute %u, latency %u frames (%.1f ms)\n", tablet,
           tablet == def ? "default" : "not default", tablet == sys ? ", system output" : "",
           get_u32(tablet, kAudioDevicePropertyDeviceIsRunningSomewhere, kAudioObjectPropertyScopeGlobal, 0), rate, volume,
           get_u32(tablet, kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, 0), latency, latency * 1000.0 / 48000);
    print_counters(tablet);
    AudioObjectID mic = device_for(CFSTR(MIC_UID));
    if (mic == kAudioObjectUnknown) {
        printf("Tablet Microphone: missing (a plug-in built before the microphone?)\n");
        return 0;
    }
    latency = get_u32(mic, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput, 0);
    get(mic, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, sizeof rate, &rate);
    printf("Tablet Microphone: device %u, %s, running %u, %.0f Hz, latency %u frames (%.1f ms)\n", mic,
           mic == input ? "default input" : "not the default input",
           get_u32(mic, kAudioDevicePropertyDeviceIsRunningSomewhere, kAudioObjectPropertyScopeGlobal, 0), rate, latency,
           latency * 1000.0 / 48000);
    print_counters(mic);
    return 0;
}

/* ---- record: input IO on Tablet Microphone, levels only ---- */

static _Atomic uint64_t rec_frames, rec_peak_bits, rec_square_bits;   /* doubles as bits: the IO thread adds, main reads and clears */

static OSStatus record_io(AudioObjectID device, const AudioTimeStamp *now, const AudioBufferList *in, const AudioTimeStamp *in_time,
                          AudioBufferList *out, const AudioTimeStamp *out_time, void *context) {
    (void)device, (void)now, (void)in_time, (void)out, (void)out_time, (void)context;
    double peak, squares;
    uint64_t bits = atomic_load(&rec_peak_bits), frames = 0;
    memcpy(&peak, &bits, sizeof peak);
    bits = atomic_load(&rec_square_bits);
    memcpy(&squares, &bits, sizeof squares);
    for (UInt32 b = 0; in && b < in->mNumberBuffers; b++) {
        const float *samples = in->mBuffers[b].mData;
        UInt32 n = in->mBuffers[b].mDataByteSize / (UInt32)sizeof(float);
        for (UInt32 i = 0; samples && i < n; i++) {
            double v = fabs((double)samples[i]);
            if (v > peak) peak = v;
            squares += v * v;
        }
        frames += n;
    }
    memcpy(&bits, &peak, sizeof bits);
    atomic_store(&rec_peak_bits, bits);
    memcpy(&bits, &squares, sizeof bits);
    atomic_store(&rec_square_bits, bits);
    atomic_fetch_add(&rec_frames, frames);
    return 0;
}

static int record(int seconds) {
    AudioObjectID mic = device_for(CFSTR(MIC_UID));
    if (mic == kAudioObjectUnknown) {
        printf("Tablet Microphone: missing\n");
        return 1;
    }
    AudioDeviceIOProcID proc = NULL;
    OSStatus e = AudioDeviceCreateIOProcID(mic, record_io, NULL, &proc);
    if (!e) e = AudioDeviceStart(mic, proc);
    if (e) {
        printf("ddaudio-ctl: input IO on Tablet Microphone failed: %d\n", (int)e);
        return 1;
    }
    printf("recording from Tablet Microphone for %d s (the tablet's microphone indicator should be on)\n", seconds);
    uint64_t total = 0;
    double loudest = 0;
    for (int s = 1; s <= seconds; s++) {
        sleep(1);
        uint64_t frames = atomic_exchange(&rec_frames, 0), bits = atomic_exchange(&rec_peak_bits, 0);
        double peak, squares;
        memcpy(&peak, &bits, sizeof peak);
        bits = atomic_exchange(&rec_square_bits, 0);
        memcpy(&squares, &bits, sizeof squares);
        double rms = frames ? sqrt(squares / (double)frames) : 0;
        printf("second %d: %llu frames, peak %.4f (%.1f dBFS), rms %.4f (%.1f dBFS)\n", s, (unsigned long long)frames, peak,
               peak > 0 ? 20 * log10(peak) : -120.0, rms, rms > 0 ? 20 * log10(rms) : -120.0);
        total += frames;
        if (peak > loudest) loudest = peak;
    }
    print_counters(mic);
    AudioDeviceStop(mic, proc);
    AudioDeviceDestroyIOProcID(mic, proc);
    printf("record: %llu frames in %d s, peak %.4f: %s\n", (unsigned long long)total, seconds, loudest,
           !total ? "no input IO" : loudest > 0 ? "sound" : "only silence");
    return total && loudest > 0 ? 0 : 1;
}

static int set(AudioObjectID o, AudioObjectPropertySelector s, AudioObjectPropertyScope scope, UInt32 size, const void *data,
               const char *what) {
    AudioObjectPropertyAddress a = addr(s, scope);
    OSStatus e = AudioObjectSetPropertyData(o, &a, 0, NULL, size, data);
    if (e) printf("ddaudio-ctl: %s failed: %d\n", what, (int)e);
    return e != 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return status();
    if (!strcmp(argv[1], "record") && argc <= 3) {
        int seconds = argc == 3 ? atoi(argv[2]) : 5;
        return record(seconds < 1 ? 1 : seconds > 600 ? 600 : seconds);
    }
    AudioObjectID tablet = tablet_device();
    if (tablet == kAudioObjectUnknown) {
        printf("Tablet Audio: missing\n");
        return 1;
    }
    int failed = 0;
    if (!strcmp(argv[1], "default")) {
        failed |= set(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
                      sizeof tablet, &tablet, "default output");
        failed |= set(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultSystemOutputDevice, kAudioObjectPropertyScopeGlobal,
                      sizeof tablet, &tablet, "system output");
        AudioObjectID mic = device_for(CFSTR(MIC_UID));
        if (mic != kAudioObjectUnknown) {
            failed |= set(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, sizeof mic,
                          &mic, "default input");
        }
    } else if (!strcmp(argv[1], "volume") && argc == 3) {
        Float32 v = strtof(argv[2], NULL);
        failed |= set(tablet, kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, sizeof v, &v, "volume");
    } else if (!strcmp(argv[1], "mute") && argc == 3) {
        UInt32 m = atoi(argv[2]) != 0;
        failed |= set(tablet, kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, sizeof m, &m, "mute");
    } else {
        fprintf(stderr, "usage: ddaudio-ctl [default | volume 0..1 | mute 1|0 | record [SECONDS]]\n");
        return 2;
    }
    return status() | failed;
}
