/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* hal-harness: plays coreaudiod's part for a host build of DarwinDroidAudio.driver (-DDDAUDIO_TCP, run-host-test.sh), so the plug-in's code
 * runs on the Mac without root. It loads the bundle the way the HAL's driver host does (CFPlugIn: the factory for the AudioServerPlugIn
 * type, then the driver interface), gives it a host (PropertiesChanged, storage, configuration changes), checks the object model
 * (classes, owners, names, UID lookup, stream format, scopes, controls, volume in scalar and dB, bad sizes, unknown properties), and
 * then runs IO in real time: WriteMix every 512 frames with a 1 kHz tone, sin on the left and cos on the right, at sample-time phase,
 * so the receiver (AudioPeerTest.java, the app's AudioPeer) can check every frame.
 *
 * Timeline once the app has connected: StartIO; 2 s at volume 1; volume 0.5 (gain 0.25) for 1 s; mute 0.5 s; unmute; one skipped
 * cycle (a 512-frame gap); the app's LATENCY makes the plug-in ask for a configuration change, which this host carries out as the HAL
 * does (StopIO, PerformDeviceConfigurationChange, StartIO); at 5 s StopIO, 0.5 s silence, StartIO; then it waits for the app to
 * reconnect (a second session), runs 1 s more, stops and exits.
 *
 * The microphone ("Tablet Microphone", device 6) runs beside it: StartIO at 0.4 s, ReadInput of 512 frames every cycle, StopIO at
 * 4.3 s, StartIO again at 4.6 s and on through the second session. The app's side (AudioPeerTest) sends a 1 kHz tone from a clock
 * 300 ppm fast while the plug-in asks for it. Checked: every frame given is the tone without a break (a sine's recurrence), silence
 * is only silence, the app heard MIC 1, 0, 1 (its state comes back), nothing arrives while input IO is stopped beyond the last
 * records on their way, the output's reconfiguration does not disturb the input, and the second session's app is asked at once.
 * The half second without any IO cycle at 5 s, while the app keeps sending, is the overrun case: the plug-in must drop that half
 * second in one piece (one break in the tone) and go on from its target.
 * With HARNESS_OLD_APP=1 the app is one from before the microphone: the plug-in must not ask it and gives silence.
 *
 *   hal-harness BUNDLE      (environment: DDAUDIO_TEST_PORT, DDAUDIO_TEST_RELAY_PORT, DDAUDIO_TEST_FORCE_RELAY, as the plug-in reads)
 * Exit 0 and "hal-harness: PASS" when every check holds. */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { PLUGIN = kAudioObjectPlugInObject, DEVICE = 2, STREAM = 3, VOLUME = 4, MUTE = 5, MIC = 6, MIC_STREAM = 7 };
#define STATUS_PROPERTY 0x75787374u   /* 'uxst' */
#define FRAMES 512u
#define RATE 48000.0

static int failures;
#define CHECK(c, ...)                                                    \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "hal-harness: FAILED %s: ", #c);             \
            fprintf(stderr, __VA_ARGS__);                                \
            fprintf(stderr, "\n");                                       \
            failures++;                                                  \
        }                                                                \
    } while (0)

/* ---- the host ---- */

static CFMutableDictionaryRef storage;
static _Atomic int changes_requested;
static int properties_changed;
static AudioObjectPropertySelector last_changed[4];

static OSStatus host_properties_changed(AudioServerPlugInHostRef h, AudioObjectID o, UInt32 n, const AudioObjectPropertyAddress *a) {
    (void)h, (void)o;
    properties_changed++;
    for (UInt32 i = 0; i < n && i < 4; i++) last_changed[i] = a[i].mSelector;
    return 0;
}

static OSStatus host_copy(AudioServerPlugInHostRef h, CFStringRef key, CFPropertyListRef *out) {
    (void)h;
    CFPropertyListRef v = CFDictionaryGetValue(storage, key);
    *out = v ? CFRetain(v) : NULL;
    return 0;
}

static OSStatus host_write(AudioServerPlugInHostRef h, CFStringRef key, CFPropertyListRef data) {
    (void)h;
    CFDictionarySetValue(storage, key, data);
    return 0;
}

static OSStatus host_delete(AudioServerPlugInHostRef h, CFStringRef key) {
    (void)h;
    CFDictionaryRemoveValue(storage, key);
    return 0;
}

static OSStatus host_request(AudioServerPlugInHostRef h, AudioObjectID device, UInt64 action, void *info) {
    (void)h, (void)action, (void)info;
    if (device == DEVICE) atomic_store(&changes_requested, 1);
    return 0;
}

static const AudioServerPlugInHostInterface host_interface = {host_properties_changed, host_copy, host_write, host_delete,
                                                              host_request};

/* ---- property helpers ---- */

static AudioServerPlugInDriverRef drv;

static AudioObjectPropertyAddress addr(AudioObjectPropertySelector s, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress a = {s, scope, kAudioObjectPropertyElementMain};
    return a;
}

static OSStatus get(AudioObjectID o, AudioObjectPropertySelector s, AudioObjectPropertyScope scope, UInt32 qsize, const void *q,
                    UInt32 size, UInt32 *out_size, void *out) {
    AudioObjectPropertyAddress a = addr(s, scope);
    if (!(*drv)->HasProperty(drv, o, 0, &a)) return kAudioHardwareUnknownPropertyError;
    UInt32 want = 0;
    OSStatus e = (*drv)->GetPropertyDataSize(drv, o, 0, &a, qsize, q, &want);
    if (e) return e;
    CHECK(want <= size || size == 0, "object %u '%.4s': size %u > %u", o, (char *)&s, want, size);
    UInt32 got = 0;
    e = (*drv)->GetPropertyData(drv, o, 0, &a, qsize, q, size, &got, out);
    if (!e) CHECK(got == want || (size < want && got <= size), "object %u '%.4s': %u bytes, size said %u", o, (char *)&s, got, want);
    if (out_size) *out_size = got;
    return e;
}

static UInt32 get_u32(AudioObjectID o, AudioObjectPropertySelector s, AudioObjectPropertyScope scope) {
    UInt32 v = 0xdeadbeef;
    OSStatus e = get(o, s, scope, 0, NULL, sizeof v, NULL, &v);
    CHECK(e == 0, "object %u '%.4s': %d", o, (char *)&s, (int)e);
    return v;
}

static Float32 get_f32(AudioObjectID o, AudioObjectPropertySelector s) {
    Float32 v = NAN;
    OSStatus e = get(o, s, kAudioObjectPropertyScopeGlobal, 0, NULL, sizeof v, NULL, &v);
    CHECK(e == 0, "object %u '%.4s': %d", o, (char *)&s, (int)e);
    return v;
}

static void check_string(AudioObjectID o, AudioObjectPropertySelector s, const char *want) {
    CFStringRef v = NULL;
    OSStatus e = get(o, s, kAudioObjectPropertyScopeGlobal, 0, NULL, sizeof v, NULL, &v);
    char text[128] = "";
    if (!e && v) CFStringGetCString(v, text, sizeof text, kCFStringEncodingUTF8);
    CHECK(e == 0 && !strcmp(text, want), "object %u '%.4s' = \"%s\", want \"%s\"", o, (char *)&s, text, want);
    if (v) CFRelease(v);
}

static OSStatus set(AudioObjectID o, AudioObjectPropertySelector s, UInt32 size, const void *data) {
    AudioObjectPropertyAddress a = addr(s, kAudioObjectPropertyScopeGlobal);
    return (*drv)->SetPropertyData(drv, o, 0, &a, 0, NULL, size, data);
}

static void list(AudioObjectID o, AudioObjectPropertySelector s, AudioObjectPropertyScope scope, UInt32 qsize, const void *q,
                 const AudioObjectID *want, UInt32 n) {
    AudioObjectID ids[8] = {0};
    UInt32 got = 0;
    OSStatus e = get(o, s, scope, qsize, q, sizeof ids, &got, ids);
    CHECK(e == 0 && got == n * sizeof(AudioObjectID) && (n == 0 || !memcmp(ids, want, got)), "object %u '%.4s' scope '%.4s': %u ids", o,
          (char *)&s, (char *)&scope, got / 4);
}

static void check_status(AudioObjectID device, const char *starts_with) {
    CFStringRef v = NULL;
    OSStatus e = get(device, STATUS_PROPERTY, kAudioObjectPropertyScopeGlobal, 0, NULL, sizeof v, NULL, &v);
    char text[700] = "";
    if (!e && v) CFStringGetCString(v, text, sizeof text, kCFStringEncodingUTF8);
    CHECK(e == 0 && !strncmp(text, starts_with, strlen(starts_with)), "device %u status \"%s\"", device, text);
    printf("hal-harness: device %u status: %s\n", device, text);
    if (v) CFRelease(v);
}

/* "Tablet Microphone": a device of its own with one mono input stream and no controls. */
static void microphone_model(void) {
    const AudioObjectPropertyScope G = kAudioObjectPropertyScopeGlobal, I = kAudioObjectPropertyScopeInput,
                                   O = kAudioObjectPropertyScopeOutput;
    CHECK(get_u32(MIC, kAudioObjectPropertyClass, G) == kAudioDeviceClassID, "microphone class");
    CHECK(get_u32(MIC, kAudioObjectPropertyOwner, G) == PLUGIN, "microphone owner");
    check_string(MIC, kAudioObjectPropertyName, "Tablet Microphone");
    check_string(MIC, kAudioDevicePropertyDeviceUID, "dev.darwindroid.audio.input");
    check_string(MIC, kAudioDevicePropertyModelUID, "dev.darwindroid.audio");
    CHECK(get_u32(MIC, kAudioDevicePropertyTransportType, G) == kAudioDeviceTransportTypeVirtual, "microphone transport");
    CHECK(get_u32(MIC, kAudioDevicePropertyDeviceIsRunning, G) == 0, "microphone not running yet");
    CHECK(get_u32(MIC, kAudioDevicePropertyDeviceCanBeDefaultDevice, I) == 1, "a default input");
    CHECK(get_u32(MIC, kAudioDevicePropertyDeviceCanBeDefaultDevice, O) == 0, "not a default output");
    CHECK(get_u32(MIC, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, I) == 0, "not a system device");
    CHECK(get_u32(MIC, kAudioDevicePropertyLatency, I) == 2880, "input latency");
    CHECK(get_u32(MIC, kAudioDevicePropertyLatency, O) == 0, "no output latency");
    CHECK(get_u32(MIC, kAudioDevicePropertySafetyOffset, I) == 0, "input safety offset");
    CHECK(get_u32(MIC, kAudioDevicePropertyZeroTimeStampPeriod, G) >= 10923, "microphone period");
    UInt32 domain = get_u32(MIC, kAudioDevicePropertyClockDomain, G);
    CHECK(domain != 0 && domain == get_u32(DEVICE, kAudioDevicePropertyClockDomain, G), "one clock domain for both devices");
    CHECK(get_u32(MIC, kAudioDevicePropertyRelatedDevices, G) == MIC, "related devices");
    const AudioObjectID streams[] = {MIC_STREAM};
    list(MIC, kAudioDevicePropertyStreams, I, 0, NULL, streams, 1);
    list(MIC, kAudioDevicePropertyStreams, G, 0, NULL, streams, 1);
    list(MIC, kAudioDevicePropertyStreams, O, 0, NULL, NULL, 0);
    list(MIC, kAudioObjectPropertyControlList, G, 0, NULL, NULL, 0);
    list(MIC, kAudioObjectPropertyOwnedObjects, G, 0, NULL, streams, 1);
    list(MIC, kAudioObjectPropertyOwnedObjects, O, 0, NULL, NULL, 0);
    Float64 rate = 0;
    CHECK(get(MIC, kAudioDevicePropertyNominalSampleRate, G, 0, NULL, sizeof rate, NULL, &rate) == 0 && rate == RATE, "microphone rate");
    uint8_t layout[256];
    UInt32 got = 0, pair[2] = {0, 0};
    CHECK(get(MIC, kAudioDevicePropertyPreferredChannelLayout, I, 0, NULL, sizeof layout, &got, layout) == 0 &&
          ((AudioChannelLayout *)layout)->mNumberChannelDescriptions == 1 &&
          ((AudioChannelLayout *)layout)->mChannelDescriptions[0].mChannelLabel == kAudioChannelLabel_Mono, "mono layout");
    CHECK(get(MIC, kAudioDevicePropertyPreferredChannelsForStereo, I, 0, NULL, sizeof pair, NULL, pair) == 0 && pair[0] == 1 &&
          pair[1] == 1, "the one channel for both sides");
    AudioObjectPropertyAddress a = addr(kAudioDevicePropertyPreferredChannelLayout, O);
    CHECK(!(*drv)->HasProperty(drv, MIC, 0, &a), "no output layout on the microphone");
    AudioServerPlugInCustomPropertyInfo custom[2];
    CHECK(get(MIC, kAudioObjectPropertyCustomPropertyInfoList, G, 0, NULL, sizeof custom, &got, custom) == 0 && got == sizeof custom[0] &&
          custom[0].mSelector == STATUS_PROPERTY && custom[0].mPropertyDataType == kAudioServerPlugInCustomPropertyDataTypeCFString &&
          custom[0].mQualifierDataType == kAudioServerPlugInCustomPropertyDataTypeNone, "the status property is declared");
    check_status(MIC, "input IO stopped");
    check_status(DEVICE, "output IO stopped");
    /* stream */
    CHECK(get_u32(MIC_STREAM, kAudioObjectPropertyClass, G) == kAudioStreamClassID, "microphone stream class");
    CHECK(get_u32(MIC_STREAM, kAudioObjectPropertyOwner, G) == MIC, "microphone stream owner");
    CHECK(get_u32(STREAM, kAudioObjectPropertyOwner, G) == DEVICE, "output stream owner");
    CHECK(get_u32(MIC_STREAM, kAudioStreamPropertyDirection, G) == 1, "input direction");
    CHECK(get_u32(MIC_STREAM, kAudioStreamPropertyTerminalType, G) == kAudioStreamTerminalTypeMicrophone, "terminal type");
    CHECK(get_u32(MIC_STREAM, kAudioStreamPropertyStartingChannel, G) == 1, "microphone starting channel");
    CHECK(get_u32(MIC_STREAM, kAudioStreamPropertyIsActive, G) == 1, "microphone stream active");
    AudioStreamBasicDescription f;
    CHECK(get(MIC_STREAM, kAudioStreamPropertyVirtualFormat, G, 0, NULL, sizeof f, NULL, &f) == 0 && f.mSampleRate == RATE &&
          f.mFormatID == kAudioFormatLinearPCM && (f.mFormatFlags & kAudioFormatFlagIsFloat) && f.mChannelsPerFrame == 1 &&
          f.mBytesPerFrame == 4 && f.mBitsPerChannel == 32, "microphone format");
    AudioStreamRangedDescription formats[2];
    CHECK(get(MIC_STREAM, kAudioStreamPropertyAvailableVirtualFormats, G, 0, NULL, sizeof formats, &got, formats) == 0 &&
          got == sizeof(AudioStreamRangedDescription) && formats[0].mFormat.mChannelsPerFrame == 1, "microphone formats");
    CHECK(set(MIC_STREAM, kAudioStreamPropertyVirtualFormat, sizeof f, &f) == 0, "set the microphone's own format");
    AudioStreamBasicDescription stereo = f;
    stereo.mChannelsPerFrame = 2;
    stereo.mBytesPerFrame = stereo.mBytesPerPacket = 8;
    CHECK(set(MIC_STREAM, kAudioStreamPropertyVirtualFormat, sizeof stereo, &stereo) == kAudioDeviceUnsupportedFormatError,
          "refuse stereo on the microphone");
    CHECK(set(STREAM, kAudioStreamPropertyVirtualFormat, sizeof f, &f) == kAudioDeviceUnsupportedFormatError, "refuse mono on the output");
    UInt32 zero = 0, one = 1;
    CHECK(set(MIC_STREAM, kAudioStreamPropertyIsActive, sizeof zero, &zero) == 0 &&
          get_u32(MIC_STREAM, kAudioStreamPropertyIsActive, G) == 0 && get_u32(STREAM, kAudioStreamPropertyIsActive, G) == 1,
          "the microphone stream's own active flag");
    CHECK(set(MIC_STREAM, kAudioStreamPropertyIsActive, sizeof one, &one) == 0, "active again");
    AudioServerPlugInClientInfo client;
    memset(&client, 0, sizeof client);
    client.mClientID = 1;
    CHECK((*drv)->AddDeviceClient(drv, MIC, &client) == 0 && (*drv)->RemoveDeviceClient(drv, MIC, &client) == 0, "microphone clients");
    CHECK((*drv)->AddDeviceClient(drv, MIC_STREAM, &client) == kAudioHardwareBadObjectError, "a stream is no device");
}

static void object_model(void) {
    const AudioObjectPropertyScope G = kAudioObjectPropertyScopeGlobal, I = kAudioObjectPropertyScopeInput,
                                   O = kAudioObjectPropertyScopeOutput;
    /* plug-in */
    CHECK(get_u32(PLUGIN, kAudioObjectPropertyClass, G) == kAudioPlugInClassID, "plug-in class");
    CHECK(get_u32(PLUGIN, kAudioObjectPropertyOwner, G) == kAudioObjectUnknown, "plug-in owner");
    check_string(PLUGIN, kAudioObjectPropertyManufacturer, "DarwinDroid");
    const AudioObjectID dev[] = {DEVICE, MIC};
    list(PLUGIN, kAudioPlugInPropertyDeviceList, G, 0, NULL, dev, 2);
    list(PLUGIN, kAudioObjectPropertyOwnedObjects, G, 0, NULL, dev, 2);
    AudioClassID only_devices = kAudioDeviceClassID, only_controls = kAudioMuteControlClassID;
    list(PLUGIN, kAudioObjectPropertyOwnedObjects, G, sizeof only_devices, &only_devices, dev, 2);
    list(PLUGIN, kAudioObjectPropertyOwnedObjects, G, sizeof only_controls, &only_controls, NULL, 0);
    AudioObjectID one_id = 0;
    UInt32 one_size = 0;
    AudioObjectPropertyAddress device_list = addr(kAudioPlugInPropertyDeviceList, G);
    CHECK((*drv)->GetPropertyData(drv, PLUGIN, 0, &device_list, 0, NULL, sizeof one_id, &one_size, &one_id) == 0 &&
          one_size == sizeof one_id && one_id == DEVICE, "a device list cut to one id");
    CFStringRef uid = CFSTR("dev.darwindroid.audio.output"), other = CFSTR("not.this"), mic_uid = CFSTR("dev.darwindroid.audio.input");
    AudioObjectID found = 0;
    CHECK(get(PLUGIN, kAudioPlugInPropertyTranslateUIDToDevice, G, sizeof mic_uid, &mic_uid, sizeof found, NULL, &found) == 0 &&
          found == MIC, "microphone UID lookup: %u", found);
    CHECK(get(PLUGIN, kAudioPlugInPropertyTranslateUIDToDevice, G, sizeof uid, &uid, sizeof found, NULL, &found) == 0 &&
          found == DEVICE, "UID lookup: %u", found);
    CHECK(get(PLUGIN, kAudioPlugInPropertyTranslateUIDToDevice, G, sizeof other, &other, sizeof found, NULL, &found) == 0 &&
          found == kAudioObjectUnknown, "unknown UID lookup: %u", found);
    /* device */
    CHECK(get_u32(DEVICE, kAudioObjectPropertyClass, G) == kAudioDeviceClassID, "device class");
    CHECK(get_u32(DEVICE, kAudioObjectPropertyBaseClass, G) == kAudioObjectClassID, "device base class");
    CHECK(get_u32(DEVICE, kAudioObjectPropertyOwner, G) == PLUGIN, "device owner");
    check_string(DEVICE, kAudioObjectPropertyName, "Tablet Audio");
    check_string(DEVICE, kAudioDevicePropertyDeviceUID, "dev.darwindroid.audio.output");
    check_string(DEVICE, kAudioDevicePropertyModelUID, "dev.darwindroid.audio");
    CHECK(get_u32(DEVICE, kAudioDevicePropertyTransportType, G) == kAudioDeviceTransportTypeVirtual, "transport");
    CHECK(get_u32(DEVICE, kAudioDevicePropertyDeviceIsAlive, G) == 1, "alive");
    CHECK(get_u32(DEVICE, kAudioDevicePropertyDeviceIsRunning, G) == 0, "not running yet");
    CHECK(get_u32(DEVICE, kAudioDevicePropertyDeviceCanBeDefaultDevice, O) == 1, "default output");
    CHECK(get_u32(DEVICE, kAudioDevicePropertyDeviceCanBeDefaultDevice, I) == 0, "not a default input");
    CHECK(get_u32(DEVICE, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, O) == 1, "system output");
    CHECK(get_u32(DEVICE, kAudioDevicePropertyZeroTimeStampPeriod, G) >= 10923, "period");
    CHECK(get_u32(DEVICE, kAudioDevicePropertyLatency, O) == 2400, "default latency");
    const AudioObjectID streams[] = {STREAM}, controls[] = {VOLUME, MUTE}, owned[] = {STREAM, VOLUME, MUTE};
    list(DEVICE, kAudioDevicePropertyStreams, O, 0, NULL, streams, 1);
    list(DEVICE, kAudioDevicePropertyStreams, I, 0, NULL, NULL, 0);
    list(DEVICE, kAudioObjectPropertyControlList, G, 0, NULL, controls, 2);
    list(DEVICE, kAudioObjectPropertyOwnedObjects, G, 0, NULL, owned, 3);
    list(DEVICE, kAudioObjectPropertyOwnedObjects, I, 0, NULL, NULL, 0);
    AudioClassID only_streams = kAudioStreamClassID, only_levels = kAudioLevelControlClassID;
    list(DEVICE, kAudioObjectPropertyOwnedObjects, G, sizeof only_streams, &only_streams, streams, 1);
    const AudioObjectID volume_only[] = {VOLUME};
    list(DEVICE, kAudioObjectPropertyOwnedObjects, G, sizeof only_levels, &only_levels, volume_only, 1);
    Float64 rate = 0;
    CHECK(get(DEVICE, kAudioDevicePropertyNominalSampleRate, G, 0, NULL, sizeof rate, NULL, &rate) == 0 && rate == RATE, "rate");
    AudioValueRange rates[2];
    UInt32 got = 0;
    CHECK(get(DEVICE, kAudioDevicePropertyAvailableNominalSampleRates, G, 0, NULL, sizeof rates, &got, rates) == 0 &&
          got == sizeof(AudioValueRange) && rates[0].mMinimum == RATE, "rates");
    UInt32 stereo[2] = {0, 0};
    CHECK(get(DEVICE, kAudioDevicePropertyPreferredChannelsForStereo, O, 0, NULL, sizeof stereo, NULL, stereo) == 0 &&
          stereo[0] == 1 && stereo[1] == 2, "stereo pair");
    uint8_t layout[256];
    CHECK(get(DEVICE, kAudioDevicePropertyPreferredChannelLayout, O, 0, NULL, sizeof layout, &got, layout) == 0 &&
          ((AudioChannelLayout *)layout)->mNumberChannelDescriptions == 2, "layout");
    UInt32 tiny = 0;
    AudioObjectPropertyAddress a = addr(kAudioDevicePropertyNominalSampleRate, G);
    CHECK((*drv)->GetPropertyData(drv, DEVICE, 0, &a, 0, NULL, 2, &tiny, layout) == kAudioHardwareBadPropertySizeError, "short buffer");
    a = addr('zzzz', G);
    CHECK(!(*drv)->HasProperty(drv, DEVICE, 0, &a), "unknown property");
    CHECK((*drv)->GetPropertyData(drv, DEVICE, 0, &a, 0, NULL, 4, &tiny, layout) == kAudioHardwareUnknownPropertyError, "unknown get");
    CHECK(!(*drv)->HasProperty(drv, 99, 0, &a), "unknown object");
    Boolean settable = true;
    a = addr(kAudioDevicePropertyNominalSampleRate, G);
    CHECK((*drv)->IsPropertySettable(drv, DEVICE, 0, &a, &settable) == 0 && !settable, "rate not settable");
    /* stream */
    CHECK(get_u32(STREAM, kAudioObjectPropertyClass, G) == kAudioStreamClassID, "stream class");
    CHECK(get_u32(STREAM, kAudioObjectPropertyOwner, G) == DEVICE, "stream owner");
    CHECK(get_u32(STREAM, kAudioStreamPropertyDirection, G) == 0, "output direction");
    CHECK(get_u32(STREAM, kAudioStreamPropertyStartingChannel, G) == 1, "starting channel");
    CHECK(get_u32(STREAM, kAudioStreamPropertyIsActive, G) == 1, "active");
    AudioStreamBasicDescription f;
    CHECK(get(STREAM, kAudioStreamPropertyVirtualFormat, G, 0, NULL, sizeof f, NULL, &f) == 0 && f.mSampleRate == RATE &&
          f.mFormatID == kAudioFormatLinearPCM && (f.mFormatFlags & kAudioFormatFlagIsFloat) && f.mChannelsPerFrame == 2 &&
          f.mBytesPerFrame == 8 && f.mBitsPerChannel == 32, "virtual format");
    AudioStreamRangedDescription formats[2];
    CHECK(get(STREAM, kAudioStreamPropertyAvailablePhysicalFormats, G, 0, NULL, sizeof formats, &got, formats) == 0 &&
          got == sizeof(AudioStreamRangedDescription), "available formats");
    CHECK(set(STREAM, kAudioStreamPropertyPhysicalFormat, sizeof f, &f) == 0, "set the same format");
    AudioStreamBasicDescription g44 = f;
    g44.mSampleRate = 44100;
    CHECK(set(STREAM, kAudioStreamPropertyPhysicalFormat, sizeof g44, &g44) == kAudioDeviceUnsupportedFormatError, "refuse 44.1k");
    /* volume: stored 0.9 is what Initialize found */
    CHECK(get_u32(VOLUME, kAudioObjectPropertyClass, G) == kAudioVolumeControlClassID, "volume class");
    CHECK(get_u32(VOLUME, kAudioObjectPropertyBaseClass, G) == kAudioLevelControlClassID, "volume base class");
    CHECK(get_u32(VOLUME, kAudioControlPropertyScope, G) == kAudioObjectPropertyScopeOutput, "volume scope");
    CHECK(fabsf(get_f32(VOLUME, kAudioLevelControlPropertyScalarValue) - 0.9f) < 1e-6, "volume restored from storage");
    int before = properties_changed;
    Float32 half = 0.5f;
    CHECK(set(VOLUME, kAudioLevelControlPropertyScalarValue, sizeof half, &half) == 0, "set volume");
    CHECK(fabsf(get_f32(VOLUME, kAudioLevelControlPropertyScalarValue) - 0.5f) < 1e-6, "volume 0.5");
    Float32 db = get_f32(VOLUME, kAudioLevelControlPropertyDecibelValue);
    CHECK(fabsf(db - 40 * log10f(0.5f)) < 0.01f, "volume dB %.2f", db);
    CHECK(properties_changed == before + 1 && last_changed[0] == kAudioLevelControlPropertyScalarValue &&
          last_changed[1] == kAudioLevelControlPropertyDecibelValue, "volume change notified");
    Float32 conv = 0.5f;
    CHECK(get(VOLUME, kAudioLevelControlPropertyConvertScalarToDecibels, G, 0, NULL, sizeof conv, NULL, &conv) == 0 &&
          fabsf(conv - db) < 1e-4, "scalar to dB");
    CHECK(get(VOLUME, kAudioLevelControlPropertyConvertDecibelsToScalar, G, 0, NULL, sizeof conv, NULL, &conv) == 0 &&
          fabsf(conv - 0.5f) < 1e-4, "dB to scalar");
    Float32 minus6 = -6.0f;
    CHECK(set(VOLUME, kAudioLevelControlPropertyDecibelValue, sizeof minus6, &minus6) == 0 &&
          fabsf(get_f32(VOLUME, kAudioLevelControlPropertyDecibelValue) + 6.0f) < 0.01f, "set dB");
    AudioValueRange range;
    CHECK(get(VOLUME, kAudioLevelControlPropertyDecibelRange, G, 0, NULL, sizeof range, NULL, &range) == 0 && range.mMaximum == 0 &&
          range.mMinimum < -40, "dB range");
    CFNumberRef stored = CFDictionaryGetValue(storage, CFSTR("volume"));
    Float32 sv = 0;
    CHECK(stored && CFNumberGetValue(stored, kCFNumberFloat32Type, &sv) && fabsf(sv - 0.7079f) < 0.001f, "volume stored: %.4f", sv);
    /* mute */
    CHECK(get_u32(MUTE, kAudioObjectPropertyClass, G) == kAudioMuteControlClassID, "mute class");
    UInt32 one = 1, zero = 0;
    CHECK(set(MUTE, kAudioBooleanControlPropertyValue, sizeof one, &one) == 0 &&
          get_u32(MUTE, kAudioBooleanControlPropertyValue, G) == 1, "mute");
    CHECK(set(MUTE, kAudioBooleanControlPropertyValue, sizeof zero, &zero) == 0 &&
          get_u32(MUTE, kAudioBooleanControlPropertyValue, G) == 0, "unmute");
    Float32 full = 1.0f;
    CHECK(set(VOLUME, kAudioLevelControlPropertyScalarValue, sizeof full, &full) == 0, "volume 1 for the IO test");
    microphone_model();
    printf("hal-harness: object model checked (%d failures)\n", failures);
}

/* ---- IO ---- */

typedef void (*test_state_fn)(uint64_t out[16]);
static test_state_fn test_state;
static uint64_t state_now(int i) {
    uint64_t s[16];
    test_state(s);
    return s[i];
}

static double ticks_per_second;
static uint64_t cycle_counter;

static void sleep_until(uint64_t deadline) {
    for (;;) {
        uint64_t now = mach_absolute_time();
        if (now >= deadline) return;
        usleep((useconds_t)((double)(deadline - now) / ticks_per_second * 1e6));
    }
}

/* One IO cycle: the zero time stamp, then WriteMix of FRAMES frames at sample_time. */
static void io_cycle(uint64_t sample_time) {
    Float64 zs = 0;
    UInt64 zh = 0, seed = 0;
    CHECK((*drv)->GetZeroTimeStamp(drv, DEVICE, 0, &zs, &zh, &seed) == 0 && fmod(zs, 16384) == 0 && zh <= mach_absolute_time(),
          "zero time stamp %.0f", zs);
    Boolean will = false, in_place = false;
    (*drv)->WillDoIOOperation(drv, DEVICE, 0, kAudioServerPlugInIOOperationWriteMix, &will, &in_place);
    CHECK(will && in_place, "WriteMix");
    Boolean other = true;
    (*drv)->WillDoIOOperation(drv, DEVICE, 0, kAudioServerPlugInIOOperationReadInput, &other, &in_place);
    CHECK(!other, "no ReadInput");
    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof info);
    info.mIOCycleCounter = ++cycle_counter;
    info.mNominalIOBufferFrameSize = FRAMES;
    info.mOutputTime.mSampleTime = (Float64)sample_time;
    info.mOutputTime.mFlags = kAudioTimeStampSampleTimeValid;
    float buffer[FRAMES * 2];
    for (uint32_t i = 0; i < FRAMES; i++) {
        double phase = 2 * M_PI * 1000.0 * (double)((sample_time + i) % 48000) / RATE;
        buffer[2 * i] = (float)(0.5 * sin(phase));
        buffer[2 * i + 1] = (float)(0.5 * cos(phase));
    }
    (*drv)->BeginIOOperation(drv, DEVICE, 0, kAudioServerPlugInIOOperationWriteMix, FRAMES, &info);
    (*drv)->DoIOOperation(drv, DEVICE, STREAM, 0, kAudioServerPlugInIOOperationWriteMix, FRAMES, &info, buffer, NULL);
    (*drv)->EndIOOperation(drv, DEVICE, 0, kAudioServerPlugInIOOperationWriteMix, FRAMES, &info);
}

/* ---- the microphone's IO ---- */

static bool old_app;
static struct {
    bool running;
    uint64_t sample, sound, silence, stray, clicks, cycles;
    double worst;
    float x1, x2;
    int run;
} mic;

static void mic_start(void) {
    CHECK((*drv)->StartIO(drv, MIC, 1) == 0, "microphone StartIO");
    CHECK(get_u32(MIC, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal) == 1, "microphone running");
    mic.running = true;
    mic.sample = 0;
    mic.run = 0;
}

static void mic_stop(void) {
    CHECK((*drv)->StopIO(drv, MIC, 1) == 0, "microphone StopIO");
    CHECK(get_u32(MIC, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal) == 0, "microphone stopped");
    mic.running = false;
}

/* One input cycle: ReadInput of FRAMES frames, each of which must continue the 1 kHz tone or be silence. */
static void mic_cycle(void) {
    if (!mic.running) return;
    const double two_cos = 2 * cos(2 * M_PI * 1000.0 / RATE);
    Float64 zs = 0;
    UInt64 zh = 0, seed = 0;
    CHECK((*drv)->GetZeroTimeStamp(drv, MIC, 0, &zs, &zh, &seed) == 0 && fmod(zs, 16384) == 0 && zh <= mach_absolute_time(),
          "microphone zero time stamp %.0f", zs);
    Boolean will = false, in_place = false, other = true;
    (*drv)->WillDoIOOperation(drv, MIC, 0, kAudioServerPlugInIOOperationReadInput, &will, &in_place);
    (*drv)->WillDoIOOperation(drv, MIC, 0, kAudioServerPlugInIOOperationWriteMix, &other, &in_place);
    CHECK(will && in_place && !other, "ReadInput only");
    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof info);
    info.mIOCycleCounter = ++mic.cycles;
    info.mNominalIOBufferFrameSize = FRAMES;
    info.mInputTime.mSampleTime = (Float64)mic.sample;
    info.mInputTime.mFlags = kAudioTimeStampSampleTimeValid;
    float buffer[FRAMES];
    for (uint32_t i = 0; i < FRAMES; i++) buffer[i] = 9.0f;
    uint64_t before = state_now(10);
    (*drv)->BeginIOOperation(drv, MIC, 0, kAudioServerPlugInIOOperationReadInput, FRAMES, &info);
    CHECK((*drv)->DoIOOperation(drv, MIC, MIC_STREAM, 0, kAudioServerPlugInIOOperationReadInput, FRAMES, &info, buffer, NULL) == 0,
          "ReadInput");
    (*drv)->EndIOOperation(drv, MIC, 0, kAudioServerPlugInIOOperationReadInput, FRAMES, &info);
    uint64_t made = state_now(10) - before;   /* the frames of sound at the front; the rest must be silence */
    for (uint32_t i = 0; i < FRAMES; i++) {
        if (i >= made) {
            if (buffer[i] != 0.0f) mic.stray++;
            mic.silence++;
            mic.run = 0;
            continue;
        }
        if (mic.run >= 2) {
            double e = fabs(buffer[i] - two_cos * mic.x1 + mic.x2);
            if (e > mic.worst) mic.worst = e;
            if (e > 0.004) mic.clicks++;
        }
        if (fabsf(buffer[i]) > 0.51f) mic.stray++;
        mic.x2 = mic.x1;
        mic.x1 = buffer[i];
        mic.run++;
        mic.sound++;
    }
    mic.sample += FRAMES;
}

static bool wait_for(int index, uint64_t at_least, double seconds) {
    for (double t = 0; t < seconds; t += 0.05) {
        if (state_now(index) >= at_least) return true;
        usleep(50000);
    }
    return false;
}

static void io_timeline(void) {
    const double cycle_s = FRAMES / RATE;
    uint64_t period = (uint64_t)(cycle_s * ticks_per_second), next = mach_absolute_time();
    uint64_t sample = 0;
    bool reconfigured = false;
    CHECK((*drv)->StartIO(drv, DEVICE, 1) == 0, "StartIO");
    CHECK(get_u32(DEVICE, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal) == 1, "running");
    uint64_t mic_first = 0, underruns_first = 0, late = 0;
    for (int c = 0; c < 470; c++) {
        if (c == 38 || c == 431) mic_start();           /* 0.4 s; again at 4.6 s */
        if (c == 100) underruns_first = state_now(11);  /* priming is over */
        if (c == 300 && !old_app) {
            CHECK(state_now(6) == 1 && state_now(7) == 1, "the app records: offered %llu, state %llu",
                  (unsigned long long)state_now(6), (unsigned long long)state_now(7));
        }
        if (c == 403) {                                 /* 4.3 s */
            CHECK(state_now(11) == underruns_first, "no input underrun between 1 s and 4.3 s: %llu",
                  (unsigned long long)(state_now(11) - underruns_first));
            mic_stop();
            mic_first = mic.sound;
            late = state_now(15);
        }
        if (c == 429 && !old_app) {
            CHECK(state_now(7) == 0, "the app closed its microphone after StopIO: state %llu", (unsigned long long)state_now(7));
            CHECK(state_now(15) - late <= 12, "only the last records on their way came after StopIO: %llu",
                  (unsigned long long)(state_now(15) - late));
            uint64_t records = state_now(8);
            usleep(20000);
            CHECK(state_now(8) == records, "no microphone records while input IO is stopped");
        }
        if (c == 188) {
            Float32 v = 0.5f;
            set(VOLUME, kAudioLevelControlPropertyScalarValue, sizeof v, &v);
        }
        if (c == 282 || c == 329) {
            UInt32 m = c == 282;
            set(MUTE, kAudioBooleanControlPropertyValue, sizeof m, &m);
        }
        if (c == 376) sample += FRAMES;   /* a skipped cycle */
        if (atomic_exchange(&changes_requested, 0)) {   /* as the HAL: stop, change, start again */
            (*drv)->StopIO(drv, DEVICE, 1);
            CHECK((*drv)->PerformDeviceConfigurationChange(drv, DEVICE, 1, NULL) == 0, "perform");
            (*drv)->StartIO(drv, DEVICE, 1);
            sample = 0;
            reconfigured = true;
        }
        io_cycle(sample);
        mic_cycle();
        sample += FRAMES;
        next += period;
        sleep_until(next);
    }
    if (old_app) {
        CHECK(state_now(6) == 0 && state_now(8) == 0 && mic.sound == 0 && mic.silence > 100000,
              "an app without the microphone is not asked and input is silence: %llu records, %llu frames of sound",
              (unsigned long long)state_now(8), (unsigned long long)mic.sound);
    } else {
        CHECK(mic_first > 3 * 48000, "3.8 s of input IO gave %.2f s of the tablet's tone", (double)mic_first / RATE);
    }
    CHECK(mic.clicks == 0 && mic.stray == 0, "the input is the unbroken tone or silence: %llu breaks (worst %.5f), %llu stray samples",
          (unsigned long long)mic.clicks, mic.worst, (unsigned long long)mic.stray);
    UInt32 latency = get_u32(DEVICE, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput);
    CHECK(reconfigured && latency == 4800, "the app's latency became the device's: reconfigured %d, %u frames", reconfigured, latency);
    (*drv)->StopIO(drv, DEVICE, 1);
    CHECK(get_u32(DEVICE, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal) == 0, "stopped");
    CHECK(get_u32(MIC, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal) == 1, "the microphone runs on");
    uint64_t dropped_before = state_now(12);
    usleep(500000);   /* no ReadInput either, and the app records on: half a second too much */
    mic_cycle();
    if (!old_app) {
        uint64_t dropped = state_now(12) - dropped_before;
        CHECK(dropped > 20000 && dropped < 28000 && state_now(13) == 0, "half a second without input cycles is dropped at once: %llu frames",
              (unsigned long long)dropped);
    }
    (*drv)->StartIO(drv, DEVICE, 1);
    sample = 0;
    next = mach_absolute_time();
    printf("hal-harness: first session done; waiting for the app to connect again\n");
    uint64_t deadline = mach_absolute_time() + (uint64_t)(30 * ticks_per_second);
    int after = -1;
    uint64_t mic_before = 0;
    for (;;) {
        if (after < 0 && state_now(1) >= 2 && state_now(0)) {
            after = 0;
            mic_before = mic.sound;
        }
        if (after >= 0 && ++after > 94) break;
        if (mach_absolute_time() > deadline) {
            CHECK(false, "the app did not connect a second time");
            break;
        }
        io_cycle(sample);
        mic_cycle();
        sample += FRAMES;
        next += period;
        sleep_until(next);
    }
    if (!old_app) {
        CHECK(mic.sound - mic_before > 48000 / 2, "the second session's app was asked for the microphone at once: %.2f s of tone",
              (double)(mic.sound - mic_before) / RATE);
    }
    /* The drop is one break in the tone, which the recurrence sees in the two frames after it. */
    CHECK(mic.clicks <= 2 && mic.stray == 0, "the input stayed whole but for the drop: %llu breaks, %llu stray samples",
          (unsigned long long)mic.clicks, (unsigned long long)mic.stray);
    check_status(MIC, "input IO running");
    mic_stop();
    (*drv)->StopIO(drv, DEVICE, 1);
    usleep(500000);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: hal-harness DarwinDroidAudio.driver\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    old_app = getenv("HARNESS_OLD_APP") && atoi(getenv("HARNESS_OLD_APP"));
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    ticks_per_second = 1e9 * tb.denom / tb.numer;
    storage = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    Float32 stored_volume = 0.9f;
    CFNumberRef sv = CFNumberCreate(NULL, kCFNumberFloat32Type, &stored_volume);
    CFDictionarySetValue(storage, CFSTR("volume"), sv);
    CFRelease(sv);

    /* as the driver host: the bundle's factory for the AudioServerPlugIn type, then the driver interface */
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)argv[1], (CFIndex)strlen(argv[1]), true);
    CFPlugInRef plugin = CFPlugInCreate(NULL, url);
    if (!plugin) {
        fprintf(stderr, "hal-harness: %s is not a CFPlugIn bundle\n", argv[1]);
        return 1;
    }
    CFArrayRef factories = CFPlugInFindFactoriesForPlugInTypeInPlugIn(kAudioServerPlugInTypeUUID, plugin);
    if (!factories || CFArrayGetCount(factories) != 1) {
        fprintf(stderr, "hal-harness: no AudioServerPlugIn factory in Info.plist\n");
        return 1;
    }
    CFUUIDRef factory = CFArrayGetValueAtIndex(factories, 0);
    void *instance = CFPlugInInstanceCreate(NULL, factory, kAudioServerPlugInTypeUUID);
    if (!instance) {
        fprintf(stderr, "hal-harness: the factory made nothing\n");
        return 1;
    }
    IUnknownVTbl **unknown = instance;
    void *iface = NULL;
    CHECK((*unknown)->QueryInterface(unknown, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID), &iface) == S_OK && iface,
          "driver interface");
    void *nothing = (void *)1;
    CFUUIDRef stranger = CFUUIDGetConstantUUIDWithBytes(NULL, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16);
    CHECK((*unknown)->QueryInterface(unknown, CFUUIDGetUUIDBytes(stranger), &nothing) == E_NOINTERFACE && !nothing,
          "other interfaces refused");
    (*unknown)->Release(unknown);
    drv = iface;
    test_state = (test_state_fn)CFBundleGetFunctionPointerForName(CFPlugInGetBundle(plugin), CFSTR("DarwinDroidAudio_TestState"));
    if (!test_state) {
        fprintf(stderr, "hal-harness: DarwinDroidAudio_TestState missing: build the plug-in with -DDDAUDIO_TCP\n");
        return 1;
    }
    AudioServerPlugInHostRef host = &host_interface;
    CHECK((*drv)->Initialize(drv, host) == 0, "Initialize");

    object_model();
    printf("hal-harness: waiting for the app\n");
    if (!wait_for(0, 1, 30)) {
        CHECK(false, "no app connected within 30 s");
    } else {
        printf("hal-harness: app connected; IO for about 6 s\n");
        io_timeline();
    }
    uint64_t s[16];
    test_state(s);
    printf("hal-harness: sessions %llu, records dropped %llu (%llu frames), %llu bytes sent, transport %s\n",
           (unsigned long long)s[1], (unsigned long long)s[2], (unsigned long long)s[3], (unsigned long long)s[4],
           s[5] ? "relay" : "direct");
    printf("hal-harness: microphone: %llu records, %llu frames in, %llu out (%.2f s of tone read, %.2f s of silence), underruns %llu, "
           "dropped %llu, overflowed %llu, target %.1f ms, late records %llu, worst sine error %.5f\n", (unsigned long long)s[8],
           (unsigned long long)s[9], (unsigned long long)s[10], (double)mic.sound / RATE, (double)mic.silence / RATE,
           (unsigned long long)s[11], (unsigned long long)s[12], (unsigned long long)s[13], (double)s[14] / 48,
           (unsigned long long)s[15], mic.worst);
    CHECK(s[13] == 0, "no microphone record overflowed");
    CHECK(s[1] == 2, "two sessions, not %llu", (unsigned long long)s[1]);
    CHECK(s[2] == 0, "no records dropped");
    printf("hal-harness: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
