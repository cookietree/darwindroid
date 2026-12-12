/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DarwinDroidAudio: the macOS guest's sound devices, "Tablet Audio" and "Tablet Microphone", an AudioServerPlugIn (CoreAudio's user-space
 * driver API, written from the public AudioServerPlugIn.h and AudioHardwareBase.h) that coreaudiod loads from
 * /Library/Audio/Plug-Ins/HAL/DarwinDroidAudio.driver. Tablet Audio's one output stream (48 kHz, stereo, float32) goes over a stream socket
 * to the DarwinDroid app, which plays it on the tablet's current output (speaker, or the Bluetooth headphones paired to the tablet).
 * Tablet Microphone's one input stream (48 kHz, mono, float32) comes back over the same socket from the tablet's microphone, which
 * the app opens only while macOS runs input IO. See avf/docs/reports/audio-bluetooth.md, audio-mic.md and ../ddaudio-wire.h.
 *
 * - Objects: the plug-in (1), the output device (2), its output stream (3), a volume control (4) and a mute control (5), the
 *   microphone device (6) and its input stream (7). Volume and mute are applied here, to the samples, and kept in the host's storage
 *   across restarts. The microphone is a device of its own so that its StartIO and StopIO mean exactly "someone records": a device's
 *   IO starts as a whole, and with an input stream on Tablet Audio every sound played would open the tablet's microphone.
 * - Clock: each device runs at 48 kHz on the guest's mach_absolute_time (one clock domain); the app absorbs the difference to the
 *   tablet's output clock, and ddaudio-mic.h the difference to its capture clock.
 * - IO: the host's real-time thread mixes, and WriteMix copies the mix as one wire record into a lock-free ring (ddaudio-ring.h),
 *   or drops it when no app is connected or the ring is full; it never blocks. A sender thread sends the ring's bytes.
 * - Input: a reader thread per session takes the app's records; MIC_PCM goes into ddaudio-mic.h's ring, from which ReadInput takes
 *   resampled frames (silence when no app records). StartIO and StopIO of the microphone device become MIC 1 and MIC 0 to the app.
 * - Transport: the sender listens on AF_VSOCK port 5200 (Info.plist DarwinDroidAudioPort) and the app connects. If the host's sandbox refuses
 *   AF_VSOCK (EPERM: the sandbox's system-socket operation), it connects to ddaudio-relay on 127.0.0.1:5200 over TCP instead
 *   (AudioServerPlugIn_Network), which listens on vsock for it. One connection is one session; after it ends the sender waits again.
 * - Latency: the app reports how long its buffer and Android's output hold a frame (UXA_LATENCY); a change of more than 10 ms
 *   becomes the device's latency through the host's configuration change (so players keep sound and picture in step).
 *
 * Log lines start with "DarwinDroidAudio:" (stderr, which the guest's console shows as "fd2: pid N ...", and os_log).
 *
 * Built with -DDDAUDIO_TCP for the Mac's host test (avf/audio/test): AF_INET on 127.0.0.1 instead of AF_VSOCK, ports and the relay
 * from the environment, and DarwinDroidAudio_TestState for the harness. */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/semaphore.h>
#include <mach/thread_policy.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <os/log.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#ifndef DDAUDIO_TCP
#include <sys/vsock.h>
#endif
#include "../ddaudio-wire.h"
#include "ddaudio-mic.h"
#include "ddaudio-ring.h"

#define EXPORT __attribute__((visibility("default")))

enum {
    kObjectPlugIn = kAudioObjectPlugInObject,
    kObjectDevice = 2,
    kObjectStream = 3,
    kObjectVolume = 4,
    kObjectMute = 5,
    kObjectMic = 6,
    kObjectMicStream = 7,
};

#define DEVICE_UID "dev.darwindroid.audio.output"
#define MIC_UID "dev.darwindroid.audio.input"
#define MODEL_UID "dev.darwindroid.audio"
#define PERIOD_FRAMES 16384u            /* zero-time-stamp period (the host's minimum is 10923) */
#define RING_BYTES (1u << 18)           /* 256 KiB: about 0.68 s of sound at 384000 bytes a second */
#define DB_MIN (-64.0f)
#define DEFAULT_VOLUME 0.75f
#define DEFAULT_LATENCY_FRAMES 2400u    /* 50 ms until the app says */
#define LATENCY_STEP_FRAMES 480u        /* report changes of more than 10 ms */
#define LATENCY_CHANGE 1                /* our configuration-change action: the latency */
#define CLOCK_DOMAIN 0x44444163u        /* 'DDAc': both devices count the same mach_absolute_time, so they never drift apart */
#define MIC_RING_FRAMES (1u << 15)      /* 0.68 s: the largest target (200 ms) + 100 ms + a record, with room */
#define MIC_TARGET_FRAMES 1920u         /* 40 ms held before input flows; grows while records come late (ddaudio-mic.h) */
#define MIC_APP_FRAMES 960u             /* about 20 ms in Android's capture path before a frame is sent (the app reads 10 ms at a time) */
#define MIC_LATENCY_FRAMES (MIC_TARGET_FRAMES + MIC_APP_FRAMES)
/* A custom property of both devices, a CFString of counters for ddaudio-ctl ('uxst'). */
#define kDarwinDroidPropertyStatus 0x75787374u

/* ---- log ---- */

static os_log_t ux_os_log;

static void ux_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void ux_log(const char *format, ...) {
    char line[512];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    fprintf(stderr, "DarwinDroidAudio: %s\n", line);
    if (ux_os_log) os_log(ux_os_log, "DarwinDroidAudio: %{public}s", line);
}

/* ---- state ---- */

enum transport { T_DIRECT, T_RELAY };

static struct {
    _Atomic uint32_t refs;
    AudioServerPlugInHostRef host;
    pthread_mutex_t mu;                 /* the properties below that the IO thread does not read */
    float volume;                       /* scalar 0..1 */
    bool mute;
    bool stream_active;
    uint32_t latency;                   /* frames, reported as the device's output latency */
    uint32_t pending_latency;           /* for PerformDeviceConfigurationChange */
    uint32_t io_clients;
    /* read by the IO thread */
    _Atomic float gain;                 /* volume^2, 0 when muted */
    _Atomic uint64_t anchor;            /* mach_absolute_time of sample time 0 */
    double ticks_per_frame;
    uint64_t ticks_per_second;
    /* the session */
    struct ux_ring ring;
    uint8_t ring_data[RING_BYTES];
    semaphore_t wake;
    _Atomic int streaming;              /* an app is connected and has said HELLO: WriteMix fills the ring */
    _Atomic uint32_t io_generation;     /* +1 at each IO start and stop */
    _Atomic int io_running;
    _Atomic uint64_t end_sample;        /* the sample time after the last frame put into the ring */
    _Atomic uint64_t drops, dropped_frames, sessions, bytes_sent;
    /* the microphone */
    uint32_t mic_clients;               /* under mu */
    bool mic_stream_active;             /* under mu */
    _Atomic uint64_t mic_anchor;        /* mach_absolute_time of the microphone's sample time 0 */
    _Atomic int mic_running;            /* input IO runs: the reader fills the ring, the sender tells the app */
    _Atomic int app_input;              /* this session's app said UXA_APP_INPUT */
    _Atomic int mic_app_state;          /* UXA_MIC_*, as the app last said */
    _Atomic int reader_done;            /* the session's reader thread saw the end of the connection */
    _Atomic int session_over;           /* the sender ended the session: the reader leaves */
    _Atomic uint64_t mic_starts, mic_records, mic_refused;
    /* What the HAL asks of the microphone device's IO (gp56: the ring was never read on the tablet): calls of DoIOOperation, those
     * that read the ring, WillDoIOOperation and GetZeroTimeStamp calls, and the last operation and stream DoIOOperation got. */
    _Atomic uint64_t mic_io_calls, mic_io_reads, mic_will_calls, mic_zero_calls, mic_begin_calls, mic_active_sets;
    _Atomic uint32_t mic_io_last_op, mic_io_last_stream, mic_will_ops, mic_will_yes, mic_active_last;
    _Atomic uint64_t out_read_calls;    /* ReadInput asked of the output device: a mix-up of the two devices */
    struct ux_mic mic;
    float mic_data[MIC_RING_FRAMES];
    int port, relay_port;
    enum transport transport;
    int listener;
    bool started;
    pthread_t sender;
} g = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .volume = DEFAULT_VOLUME,
    .stream_active = true,
    .mic_stream_active = true,
    .latency = DEFAULT_LATENCY_FRAMES,
    .listener = -1,
};

static float gain_for(float volume, bool mute) { return mute ? 0.0f : volume * volume; }

static float volume_to_db(float scalar) {
    if (scalar <= 0.0f) return DB_MIN;
    float db = 40.0f * log10f(scalar);   /* the gain is scalar^2 */
    return db < DB_MIN ? DB_MIN : db > 0.0f ? 0.0f : db;
}

static float db_to_volume(float db) {
    if (db < DB_MIN) db = DB_MIN;
    if (db > 0.0f) db = 0.0f;
    return powf(10.0f, db / 40.0f);
}

/* ---- persistent settings (the host's storage) ---- */

static void store_float(CFStringRef key, float value) {
    if (!g.host) return;
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberFloat32Type, &value);
    if (n) {
        g.host->WriteToStorage(g.host, key, n);
        CFRelease(n);
    }
}

static bool load_float(CFStringRef key, float *value) {
    CFPropertyListRef data = NULL;
    if (!g.host || g.host->CopyFromStorage(g.host, key, &data) != 0 || !data) return false;
    bool ok = CFGetTypeID(data) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)data, kCFNumberFloat32Type, value);
    CFRelease(data);
    return ok;
}

static void notify(AudioObjectID object, AudioObjectPropertySelector selector) {
    if (!g.host) return;
    AudioObjectPropertyAddress address = {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    g.host->PropertiesChanged(g.host, object, 1, &address);
}

/* ---- the stream's format ---- */

static bool is_device(AudioObjectID object) { return object == kObjectDevice || object == kObjectMic; }

/* True for the microphone device and its stream. */
static bool is_input(AudioObjectID object) { return object == kObjectMic || object == kObjectMicStream; }

static AudioStreamBasicDescription stream_format(AudioObjectID stream) {
    UInt32 channels = is_input(stream) ? UXA_MIC_CHANNELS : UXA_CHANNELS;
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof f);
    f.mSampleRate = UXA_RATE;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = channels * 4;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = channels * 4;
    f.mChannelsPerFrame = channels;
    f.mBitsPerChannel = 32;
    return f;
}

static bool same_format(AudioObjectID stream, const AudioStreamBasicDescription *f) {
    AudioStreamBasicDescription ours = stream_format(stream);
    return f->mSampleRate == ours.mSampleRate && f->mFormatID == ours.mFormatID && f->mFormatFlags == ours.mFormatFlags &&
           f->mBytesPerFrame == ours.mBytesPerFrame && f->mChannelsPerFrame == ours.mChannelsPerFrame &&
           f->mBitsPerChannel == ours.mBitsPerChannel;
}

/* ---- the sender: transport and session ---- */

static void realtime_thread(const char *who) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double per_ms = 1e6 * tb.denom / tb.numer;
    thread_time_constraint_policy_data_t policy = {
        .period = (uint32_t)(10 * per_ms), .computation = (uint32_t)(1 * per_ms), .constraint = (uint32_t)(5 * per_ms),
        .preemptible = 1,
    };
    kern_return_t kr = thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                                         (thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (kr != KERN_SUCCESS) ux_log("%s: no real-time policy (%d), staying at the default priority", who, kr);
}

static bool send_all(int fd, const void *data, size_t length) {
    const uint8_t *p = data;
    while (length) {
        ssize_t n = send(fd, p, length, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        length -= (size_t)n;
        atomic_fetch_add(&g.bytes_sent, (uint64_t)n);
    }
    return true;
}

static bool recv_all(int fd, void *data, size_t length) {
    uint8_t *p = data;
    while (length) {
        ssize_t n = recv(fd, p, length, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        length -= (size_t)n;
    }
    return true;
}

static bool send_record(int fd, uint32_t type, uint64_t value, const void *payload, uint32_t length) {
    struct uxa_header h = {type, length, value};
    return send_all(fd, &h, sizeof h) && (!length || send_all(fd, payload, length));
}

/* Sends everything in the ring: false when the socket failed. */
static bool drain(int fd) {
    for (;;) {
        const uint8_t *p1, *p2;
        uint64_t n1, n2;
        if (!ux_ring_peek(&g.ring, &p1, &n1, &p2, &n2)) return true;
        struct iovec iov[2] = {{(void *)p1, (size_t)n1}, {(void *)p2, (size_t)n2}};
        ssize_t n = writev(fd, iov, n2 ? 2 : 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        ux_ring_consume(&g.ring, (uint64_t)n);
        atomic_fetch_add(&g.bytes_sent, (uint64_t)n);
    }
}

static uint64_t sample_time_now(void) {
    uint64_t anchor = atomic_load(&g.anchor), now = mach_absolute_time();
    return now > anchor ? (uint64_t)((double)(now - anchor) / g.ticks_per_frame) : 0;
}

static int env_int(const char *name, int fallback) {
#ifdef DDAUDIO_TCP
    const char *v = getenv(name);
    return v && *v ? atoi(v) : fallback;
#else
    (void)name;
    return fallback;
#endif
}

static int listen_direct(int port) {
#ifdef DDAUDIO_TCP
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_len = sizeof a, .sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#else
    int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_vm a = {.svm_len = sizeof a, .svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_ANY, .svm_port = (unsigned)port};
#endif
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 1) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

static int connect_relay(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a = {.sin_len = sizeof a, .sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

/* The next session's socket: blocks in accept (direct) or tries the relay once; -1 to try again in a second. */
static int next_connection(void) {
    static time_t last_complaint;
    if (g.transport == T_DIRECT) {
        if (g.listener < 0) {
            g.listener = listen_direct(g.port);
            if (g.listener < 0) {
                int e = errno;
                if ((e == EPERM || e == EACCES) && !env_int("DDAUDIO_TEST_NO_RELAY", 0)) {
                    g.transport = T_RELAY;
                    ux_log("AF_VSOCK refused by the sandbox (%s): using ddaudio-relay on 127.0.0.1:%d", strerror(e), g.relay_port);
                    return -1;
                }
                if (time(NULL) - last_complaint >= 60) {
                    last_complaint = time(NULL);
                    ux_log("cannot listen on port %d: %s (trying again every second)", g.port, strerror(e));
                }
                return -1;
            }
#ifdef DDAUDIO_TCP
            ux_log("listening on TCP port %d for the app (host test)", g.port);
#else
            ux_log("listening on vsock port %d for the app", g.port);
#endif
        }
        int fd = accept(g.listener, NULL, NULL);
        if (fd < 0 && errno != EINTR) ux_log("accept: %s", strerror(errno));
        return fd;
    }
    int fd = connect_relay(g.relay_port);
    if (fd < 0 && time(NULL) - last_complaint >= 60) {
        last_complaint = time(NULL);
        ux_log("ddaudio-relay not reachable on 127.0.0.1:%d: %s (trying again every second; is dev.darwindroid.audio-relay loaded?)",
               g.relay_port, strerror(errno));
    }
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    return fd;
}

static void app_latency(uint64_t value) {
    uint32_t frames = value > 10u * UXA_RATE ? 10u * UXA_RATE : (uint32_t)value;
    pthread_mutex_lock(&g.mu);
    uint32_t now = g.latency;
    bool change = frames > now + LATENCY_STEP_FRAMES || frames + LATENCY_STEP_FRAMES < now;
    if (change) g.pending_latency = frames;
    pthread_mutex_unlock(&g.mu);
    if (change && g.host) {
        ux_log("app latency %.1f ms (was %.1f ms): asking the host to reconfigure", frames * 1000.0 / UXA_RATE, now * 1000.0 / UXA_RATE);
        g.host->RequestDeviceConfigurationChange(g.host, kObjectDevice, LATENCY_CHANGE, NULL);
    }
}

static const char *mic_state_name(int state) {
    switch (state) {
        case UXA_MIC_CLOSED: return "closed";
        case UXA_MIC_RECORDING: return "recording";
        case UXA_MIC_NO_PERMISSION: return "no RECORD_AUDIO permission on the tablet";
        case UXA_MIC_FAILED: return "the tablet's microphone failed to open";
        case UXA_MIC_OFF: return "turned off in the app (mic=0)";
        default: return "?";
    }
}

/* recv_all for the reader: the socket has a one-second receive timeout, at which it looks whether the session is over, so that
 * the sender's join never depends on shutdown() waking a blocked recv. */
static bool reader_recv(int fd, void *data, size_t length) {
    uint8_t *p = data;
    while (length) {
        ssize_t n = recv(fd, p, length, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (atomic_load(&g.session_over)) return false;
            continue;
        }
        if (n <= 0) return false;
        p += n;
        length -= (size_t)n;
    }
    return true;
}

/* The app's records for as long as the connection lasts, on a thread of their own so that the microphone's frames reach the ring
 * as they arrive, whatever the sender is doing. */
static void *reader_main(void *arg) {
    int fd = (int)(intptr_t)arg;
    static float samples[UXA_MIC_MAX_FRAMES * UXA_MIC_CHANNELS];
    pthread_setname_np("DarwinDroidAudio reader");
    realtime_thread("reader");
    for (;;) {
        struct uxa_header h;
        if (!reader_recv(fd, &h, sizeof h)) break;
        if (h.type == UXA_MIC_PCM && h.length <= sizeof samples && h.length % UXA_MIC_FRAME_BYTES == 0) {
            if (!reader_recv(fd, samples, h.length)) break;
            atomic_fetch_add_explicit(&g.mic_records, 1, memory_order_relaxed);
            /* After input IO stopped the app's last records are still on their way: not for the next recording. */
            if (atomic_load(&g.mic_running)) ux_mic_put(&g.mic, h.value, samples, h.length / UXA_MIC_FRAME_BYTES);
            else atomic_fetch_add_explicit(&g.mic_refused, 1, memory_order_relaxed);
            continue;
        }
        if (h.length > UXA_MAX_PAYLOAD) {
            ux_log("the app sent a record of %u bytes (type %08x): ending the session", h.length, h.type);
            break;
        }
        bool ok = true;
        for (uint32_t skip = h.length; skip && ok;) {   /* no other record of the app has a payload we read */
            uint8_t waste[256];
            uint32_t n = skip > sizeof waste ? (uint32_t)sizeof waste : skip;
            ok = reader_recv(fd, waste, n);
            skip -= n;
        }
        if (!ok) break;
        if (h.type == UXA_LATENCY) {
            app_latency(h.value);
        } else if (h.type == UXA_MIC_STATE) {
            int state = (int)h.value, before = atomic_exchange(&g.mic_app_state, state);
            if (state == UXA_MIC_RECORDING) ux_mic_new_capture(&g.mic);
            if (state != before) ux_log("microphone: the app says: %s", mic_state_name(state));
        }
    }
    atomic_store(&g.reader_done, 1);
    semaphore_signal(g.wake);
    return NULL;
}

static void session(int fd) {
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    if (g.transport == T_DIRECT) {   /* the app answers at once; through the relay it may connect much later */
        struct timeval tv = {10, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    }
    struct timeval send_limit = {3, 0};   /* an app that stops reading ends the session instead of holding the sender */
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_limit, sizeof send_limit);
    struct uxa_hello hello = {UXA_VERSION, UXA_RATE, UXA_CHANNELS, UXA_FORMAT_F32, UXA_HELLO_INPUT, PERIOD_FRAMES, UXA_MIC_CHANNELS, 0};
    if (g.transport == T_RELAY) hello.flags |= UXA_HELLO_RELAY;
    if (atomic_load(&g.io_running)) hello.flags |= UXA_HELLO_RUNNING;
    if (!send_record(fd, UXA_HELLO, g.ticks_per_second, &hello, sizeof hello)) return;
    struct uxa_header h;
    struct uxa_app_hello app = {0, 0};
    if (!recv_all(fd, &h, sizeof h) || h.type != UXA_APP_HELLO || h.length < sizeof app || h.length > 256 ||
        !recv_all(fd, &app, sizeof app)) {
        ux_log("no HELLO from the app: ending the session");
        return;
    }
    for (uint32_t skip = h.length - (uint32_t)sizeof app; skip; skip--) {
        uint8_t b;
        if (!recv_all(fd, &b, 1)) return;
    }
    struct timeval reader_wait = {1, 0};   /* reader_recv */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &reader_wait, sizeof reader_wait);
    uint64_t session_number = atomic_fetch_add(&g.sessions, 1) + 1;
    uint64_t sent0 = atomic_load(&g.bytes_sent), drops0 = atomic_load(&g.drops), t0 = mach_absolute_time();
    bool input = (app.flags & UXA_APP_INPUT) != 0;
    ux_log("session %llu: app connected (protocol %u, %s)%s", (unsigned long long)session_number, app.version,
           input ? "with the microphone" : "no microphone: an older app", g.transport == T_RELAY ? " through the relay" : "");

    ux_ring_discard(&g.ring);
    uint32_t generation = atomic_load(&g.io_generation);
    int mic_told = 0;
    uint64_t mic0 = atomic_load(&g.mic_records);
    atomic_store(&g.reader_done, 0);
    atomic_store(&g.session_over, 0);
    atomic_store(&g.mic_app_state, UXA_MIC_CLOSED);
    atomic_store(&g.app_input, input);
    pthread_t reader;
    if (pthread_create(&reader, NULL, reader_main, (void *)(intptr_t)fd) != 0) {
        ux_log("session %llu: no reader thread: %s", (unsigned long long)session_number, strerror(errno));
        atomic_store(&g.app_input, 0);
        return;
    }
    bool ok = true;
    if (atomic_load(&g.io_running)) ok = send_record(fd, UXA_START, sample_time_now(), NULL, 0);
    atomic_store(&g.streaming, 1);
    while (ok && !atomic_load(&g.reader_done)) {
        int mic_want = input && atomic_load(&g.mic_running);
        if (mic_want != mic_told) {
            mic_told = mic_want;
            if (!send_record(fd, UXA_MIC, (uint64_t)mic_want, NULL, 0)) break;
        }
        mach_timespec_t wait = {0, 50 * 1000 * 1000};
        semaphore_timedwait(g.wake, wait);
        uint32_t now = atomic_load(&g.io_generation);
        if (now != generation) {
            generation = now;
            if (atomic_load(&g.io_running)) {
                ok = send_record(fd, UXA_START, sample_time_now(), NULL, 0) && drain(fd);
            } else {
                ok = drain(fd) && send_record(fd, UXA_STOP, atomic_load(&g.end_sample), NULL, 0);
            }
        } else {
            ok = drain(fd);
        }
    }
    atomic_store(&g.streaming, 0);
    atomic_store(&g.app_input, 0);
    atomic_store(&g.session_over, 1);
    shutdown(fd, SHUT_RDWR);   /* ends the reader's recv at once (or its timeout does within a second) */
    pthread_join(reader, NULL);
    atomic_store(&g.mic_app_state, UXA_MIC_CLOSED);
    double seconds = (double)(mach_absolute_time() - t0) / (double)g.ticks_per_second;
    ux_log("session %llu: ended after %.1f s, %llu bytes sent, %llu records dropped, %llu microphone records",
           (unsigned long long)session_number, seconds, (unsigned long long)(atomic_load(&g.bytes_sent) - sent0),
           (unsigned long long)(atomic_load(&g.drops) - drops0), (unsigned long long)(atomic_load(&g.mic_records) - mic0));
}

static void *sender_main(void *unused) {
    (void)unused;
    pthread_setname_np("DarwinDroidAudio sender");
    realtime_thread("sender");
    for (;;) {
        int fd = next_connection();
        if (fd < 0) {
            sleep(1);
            continue;
        }
        session(fd);
        close(fd);
    }
    return NULL;
}

/* ---- plug-in interface: basics ---- */

static AudioServerPlugInDriverInterface driver_vtable;
static AudioServerPlugInDriverInterface *driver_vtable_pointer = &driver_vtable;
static AudioServerPlugInDriverRef driver_ref = &driver_vtable_pointer;

static HRESULT QueryInterface(void *driver, REFIID uuid, LPVOID *out) {
    if (driver != driver_ref || !out) return kAudioHardwareIllegalOperationError;
    CFUUIDRef asked = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    if (!asked) return kAudioHardwareIllegalOperationError;
    bool ours = CFEqual(asked, IUnknownUUID) || CFEqual(asked, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(asked);
    if (!ours) {
        *out = NULL;
        return E_NOINTERFACE;
    }
    atomic_fetch_add(&g.refs, 1);
    *out = driver_ref;
    return S_OK;
}

static ULONG AddRef(void *driver) {
    if (driver != driver_ref) return 0;
    return atomic_fetch_add(&g.refs, 1) + 1;
}

static ULONG Release(void *driver) {
    if (driver != driver_ref) return 0;
    uint32_t refs = atomic_load(&g.refs);
    while (refs && !atomic_compare_exchange_weak(&g.refs, &refs, refs - 1)) {
    }
    return refs ? refs - 1 : 0;
}

static OSStatus Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
    if (driver != driver_ref) return kAudioHardwareBadObjectError;
    g.host = host;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    g.ticks_per_second = (uint64_t)(1e9 * tb.denom / tb.numer);
    g.ticks_per_frame = (double)g.ticks_per_second / UXA_RATE;
    float v;
    pthread_mutex_lock(&g.mu);
    if (load_float(CFSTR("volume"), &v) && v >= 0.0f && v <= 1.0f) g.volume = v;
    if (load_float(CFSTR("mute"), &v)) g.mute = v != 0.0f;
    atomic_store(&g.gain, gain_for(g.volume, g.mute));
    pthread_mutex_unlock(&g.mu);

    int port = UXA_PORT;
    CFBundleRef bundle = CFBundleGetBundleWithIdentifier(CFSTR(MODEL_UID));
    CFTypeRef configured = bundle ? CFBundleGetValueForInfoDictionaryKey(bundle, CFSTR("DarwinDroidAudioPort")) : NULL;
    if (configured && CFGetTypeID(configured) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)configured, kCFNumberIntType, &port);
    g.port = env_int("DDAUDIO_TEST_PORT", port);
    g.relay_port = env_int("DDAUDIO_TEST_RELAY_PORT", port);
    g.transport = env_int("DDAUDIO_TEST_FORCE_RELAY", 0) ? T_RELAY : T_DIRECT;

    if (!g.started) {
        ux_ring_init(&g.ring, g.ring_data, RING_BYTES);
        ux_mic_init(&g.mic, g.mic_data, MIC_RING_FRAMES, UXA_RATE, MIC_TARGET_FRAMES);
        if (semaphore_create(mach_task_self(), &g.wake, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) return kAudioHardwareUnspecifiedError;
        if (pthread_create(&g.sender, NULL, sender_main, NULL) != 0) return kAudioHardwareUnspecifiedError;
        g.started = true;
    }
    ux_log("Tablet Audio ready: 48000 Hz stereo float32, port %d, volume %.2f%s, pid %d", g.port, g.volume, g.mute ? " (muted)" : "",
           getpid());
    ux_log("Tablet Microphone ready: 48000 Hz mono float32, latency %u frames, the tablet's microphone opens while input IO runs",
           MIC_LATENCY_FRAMES);
    return 0;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef driver, CFDictionaryRef description, const AudioServerPlugInClientInfo *client,
                             AudioObjectID *out) {
    (void)driver, (void)description, (void)client, (void)out;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus DestroyDevice(AudioServerPlugInDriverRef driver, AudioObjectID device) {
    (void)driver, (void)device;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus AddDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device, const AudioServerPlugInClientInfo *client) {
    (void)client;
    return driver != driver_ref || !is_device(device) ? kAudioHardwareBadObjectError : 0;
}

static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device, const AudioServerPlugInClientInfo *client) {
    (void)client;
    return driver != driver_ref || !is_device(device) ? kAudioHardwareBadObjectError : 0;
}

static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action, void *info) {
    (void)action, (void)info;
    if (driver != driver_ref || !is_device(device)) return kAudioHardwareBadObjectError;
    if (device == kObjectMic) return 0;   /* we never ask for one: its latency is fixed, so a recording is never interrupted */
    pthread_mutex_lock(&g.mu);
    if (g.pending_latency) {
        g.latency = g.pending_latency;
        g.pending_latency = 0;
    }
    uint32_t latency = g.latency;
    pthread_mutex_unlock(&g.mu);
    ux_log("device latency now %u frames (%.1f ms)", latency, latency * 1000.0 / UXA_RATE);
    return 0;
}

static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action, void *info) {
    (void)action, (void)info;
    if (driver != driver_ref || !is_device(device)) return kAudioHardwareBadObjectError;
    if (device == kObjectMic) return 0;
    pthread_mutex_lock(&g.mu);
    g.pending_latency = 0;
    pthread_mutex_unlock(&g.mu);
    return 0;
}

/* ---- properties ---- */

static AudioClassID class_of(AudioObjectID object) {
    switch (object) {
        case kObjectPlugIn: return kAudioPlugInClassID;
        case kObjectDevice:
        case kObjectMic:
            return kAudioDeviceClassID;
        case kObjectStream:
        case kObjectMicStream:
            return kAudioStreamClassID;
        case kObjectVolume: return kAudioVolumeControlClassID;
        case kObjectMute: return kAudioMuteControlClassID;
        default: return 0;
    }
}

static AudioClassID base_class_of(AudioObjectID object) {
    switch (object) {
        case kObjectVolume: return kAudioLevelControlClassID;
        case kObjectMute: return kAudioBooleanControlClassID;
        default: return kAudioObjectClassID;
    }
}

static bool class_matches(AudioObjectID object, UInt32 qualifier_size, const void *qualifier) {
    if (!qualifier || qualifier_size < sizeof(AudioClassID)) return true;
    const AudioClassID *classes = qualifier;
    for (UInt32 i = 0; i < qualifier_size / sizeof(AudioClassID); i++) {
        if (classes[i] == class_of(object) || classes[i] == base_class_of(object) || classes[i] == kAudioObjectClassID) return true;
    }
    return false;
}

static Boolean has_common(AudioObjectPropertySelector selector) {
    switch (selector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
            return true;
        default:
            return false;
    }
}

static Boolean HasProperty(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client, const AudioObjectPropertyAddress *a) {
    (void)client;
    if (driver != driver_ref || !a) return false;
    switch (object) {
        case kObjectPlugIn:
            switch (a->mSelector) {
                case kAudioObjectPropertyManufacturer:
                case kAudioPlugInPropertyDeviceList:
                case kAudioPlugInPropertyTranslateUIDToDevice:
                case kAudioPlugInPropertyResourceBundle:
                    return true;
                default:
                    return has_common(a->mSelector);
            }
        case kObjectDevice:
        case kObjectMic:
            switch (a->mSelector) {
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyManufacturer:
                case kAudioDevicePropertyDeviceUID:
                case kAudioDevicePropertyModelUID:
                case kAudioDevicePropertyTransportType:
                case kAudioDevicePropertyRelatedDevices:
                case kAudioDevicePropertyClockDomain:
                case kAudioDevicePropertyDeviceIsAlive:
                case kAudioDevicePropertyDeviceIsRunning:
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                case kAudioDevicePropertyLatency:
                case kAudioDevicePropertyStreams:
                case kAudioObjectPropertyControlList:
                case kAudioDevicePropertySafetyOffset:
                case kAudioDevicePropertyNominalSampleRate:
                case kAudioDevicePropertyAvailableNominalSampleRates:
                case kAudioDevicePropertyIsHidden:
                case kAudioDevicePropertyZeroTimeStampPeriod:
                case kAudioDevicePropertyClockIsStable:
                case kAudioDevicePropertyConfigurationApplication:
                case kAudioObjectPropertyCustomPropertyInfoList:
                case kDarwinDroidPropertyStatus:
                    return true;
                case kAudioDevicePropertyPreferredChannelsForStereo:
                case kAudioDevicePropertyPreferredChannelLayout:
                    return a->mScope != (object == kObjectMic ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput);
                default:
                    return has_common(a->mSelector);
            }
        case kObjectStream:
        case kObjectMicStream:
            switch (a->mSelector) {
                case kAudioStreamPropertyIsActive:
                case kAudioStreamPropertyDirection:
                case kAudioStreamPropertyTerminalType:
                case kAudioStreamPropertyStartingChannel:
                case kAudioStreamPropertyLatency:
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat:
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats:
                    return true;
                default:
                    return has_common(a->mSelector);
            }
        case kObjectVolume:
            switch (a->mSelector) {
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioLevelControlPropertyScalarValue:
                case kAudioLevelControlPropertyDecibelValue:
                case kAudioLevelControlPropertyDecibelRange:
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                    return true;
                default:
                    return has_common(a->mSelector);
            }
        case kObjectMute:
            switch (a->mSelector) {
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioBooleanControlPropertyValue:
                    return true;
                default:
                    return has_common(a->mSelector);
            }
        default:
            return false;
    }
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                   const AudioObjectPropertyAddress *a, Boolean *out) {
    if (driver != driver_ref || !a || !out) return kAudioHardwareIllegalOperationError;
    if (!HasProperty(driver, object, client, a)) return kAudioHardwareUnknownPropertyError;
    switch (object) {
        case kObjectStream:
        case kObjectMicStream:
            *out = a->mSelector == kAudioStreamPropertyIsActive || a->mSelector == kAudioStreamPropertyVirtualFormat ||
                   a->mSelector == kAudioStreamPropertyPhysicalFormat;
            break;
        case kObjectVolume:
            *out = a->mSelector == kAudioLevelControlPropertyScalarValue || a->mSelector == kAudioLevelControlPropertyDecibelValue;
            break;
        case kObjectMute:
            *out = a->mSelector == kAudioBooleanControlPropertyValue;
            break;
        default:
            *out = false;
            break;
    }
    return 0;
}

/* The objects the device owns in a scope, filtered by the qualifier's classes; returns how many went into out (up to max). */
static UInt32 device_objects(AudioObjectID device, AudioObjectPropertyScope scope, UInt32 qsize, const void *q, AudioObjectID *out,
                             UInt32 max) {
    static const AudioObjectID output[] = {kObjectStream, kObjectVolume, kObjectMute}, input[] = {kObjectMicStream};
    const AudioObjectID *all = device == kObjectMic ? input : output;
    size_t count = device == kObjectMic ? 1 : 3;
    UInt32 n = 0;
    if (scope == (device == kObjectMic ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput)) return 0;
    for (size_t i = 0; i < count; i++) {
        if (!class_matches(all[i], qsize, q)) continue;
        if (out && n < max) out[n] = all[i];
        n++;
    }
    return n;
}

static UInt32 layout_size(AudioObjectID device) {
    return (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + (device == kObjectMic ? 1 : 2) * sizeof(AudioChannelDescription));
}

/* The devices of the plug-in that match the qualifier's classes, up to max. */
static UInt32 plugin_devices(UInt32 qsize, const void *q, AudioObjectID *out, UInt32 max) {
    static const AudioObjectID all[] = {kObjectDevice, kObjectMic};
    UInt32 n = 0;
    for (size_t i = 0; i < 2; i++) {
        if (!class_matches(all[i], qsize, q)) continue;
        if (out && n < max) out[n] = all[i];
        n++;
    }
    return n;
}

/* The stream of a device in a scope (the global scope has it too), or none. */
static AudioObjectID device_stream(AudioObjectID device, AudioObjectPropertyScope scope) {
    if (device == kObjectMic) return scope == kAudioObjectPropertyScopeOutput ? kAudioObjectUnknown : kObjectMicStream;
    return scope == kAudioObjectPropertyScopeInput ? kAudioObjectUnknown : kObjectStream;
}

/* The counters ddaudio-ctl shows, as the value of kDarwinDroidPropertyStatus. */
static CFStringRef status_string(AudioObjectID device) {
    char text[1024];
    if (device == kObjectMic) {
        struct ux_mic *m = &g.mic;
        uint32_t target = atomic_load(&m->target_now);
        snprintf(text, sizeof text,
                 "input IO %s (%llu starts), app %s, tablet microphone: %s; fill %.1f ms (target %.1f: %llu up, %llu down), ratio %+d ppm; "
                 "frames in %llu, out %llu, silence out %llu; underruns %llu, dropped %llu, overflowed %llu, gaps %llu frames, jumps %llu, "
                 "late records %llu; HAL: will-do %llu (operations 0x%x, yes 0x%x), zero time stamps %llu, begin %llu, IO calls %llu (reads %llu, "
                 "last operation %u, stream %u), stream active set %llu (last %u), output device asked to read %llu",
                 atomic_load(&g.mic_running) ? "running" : "stopped", (unsigned long long)atomic_load(&g.mic_starts),
                 !atomic_load(&g.streaming) ? "not connected" : atomic_load(&g.app_input) ? "connected" : "connected without microphone support",
                 mic_state_name(atomic_load(&g.mic_app_state)), ux_mic_fill(m) * 1000.0 / UXA_RATE, target * 1000.0 / UXA_RATE,
                 (unsigned long long)atomic_load(&m->raises), (unsigned long long)atomic_load(&m->lowers), (int)atomic_load(&m->ratio_ppm),
                 (unsigned long long)atomic_load(&m->frames_in), (unsigned long long)atomic_load(&m->frames_out),
                 (unsigned long long)atomic_load(&m->silent_out), (unsigned long long)atomic_load(&m->underruns),
                 (unsigned long long)atomic_load(&m->dropped), (unsigned long long)atomic_load(&m->overflowed),
                 (unsigned long long)atomic_load(&m->gap_frames), (unsigned long long)atomic_load(&m->jumps),
                 (unsigned long long)atomic_load(&g.mic_refused), (unsigned long long)atomic_load(&g.mic_will_calls),
                 (unsigned)atomic_load(&g.mic_will_ops), (unsigned)atomic_load(&g.mic_will_yes),
                 (unsigned long long)atomic_load(&g.mic_zero_calls), (unsigned long long)atomic_load(&g.mic_begin_calls),
                 (unsigned long long)atomic_load(&g.mic_io_calls), (unsigned long long)atomic_load(&g.mic_io_reads),
                 (unsigned)atomic_load(&g.mic_io_last_op), (unsigned)atomic_load(&g.mic_io_last_stream),
                 (unsigned long long)atomic_load(&g.mic_active_sets), (unsigned)atomic_load(&g.mic_active_last),
                 (unsigned long long)atomic_load(&g.out_read_calls));
    } else {
        snprintf(text, sizeof text, "output IO %s, app %s%s, sessions %llu, bytes sent %llu, records dropped %llu (%llu frames)",
                 atomic_load(&g.io_running) ? "running" : "stopped", atomic_load(&g.streaming) ? "connected" : "not connected",
                 g.transport == T_RELAY ? " through the relay" : "", (unsigned long long)atomic_load(&g.sessions),
                 (unsigned long long)atomic_load(&g.bytes_sent), (unsigned long long)atomic_load(&g.drops),
                 (unsigned long long)atomic_load(&g.dropped_frames));
    }
    return CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8);
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                    const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, UInt32 *out) {
    if (driver != driver_ref || !a || !out) return kAudioHardwareIllegalOperationError;
    if (!HasProperty(driver, object, client, a)) return kAudioHardwareUnknownPropertyError;
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
            *out = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyOwner:
            *out = sizeof(AudioObjectID);
            return 0;
        case kAudioObjectPropertyOwnedObjects:
            *out = (UInt32)sizeof(AudioObjectID) *
                   (object == kObjectPlugIn ? plugin_devices(qsize, q, NULL, 0)
                    : is_device(object) ? device_objects(object, a->mScope, qsize, q, NULL, 0) : 0);
            return 0;
        default:
            break;
    }
    switch (object) {
        case kObjectPlugIn:
            switch (a->mSelector) {
                case kAudioObjectPropertyManufacturer:
                case kAudioPlugInPropertyResourceBundle:
                    *out = sizeof(CFStringRef);
                    return 0;
                case kAudioPlugInPropertyDeviceList:
                    *out = 2 * sizeof(AudioObjectID);
                    return 0;
                case kAudioPlugInPropertyTranslateUIDToDevice:
                    *out = sizeof(AudioObjectID);
                    return 0;
            }
            break;
        case kObjectDevice:
        case kObjectMic:
            switch (a->mSelector) {
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyManufacturer:
                case kAudioDevicePropertyDeviceUID:
                case kAudioDevicePropertyModelUID:
                case kAudioDevicePropertyConfigurationApplication:
                case kDarwinDroidPropertyStatus:
                    *out = sizeof(CFStringRef);
                    return 0;
                case kAudioObjectPropertyCustomPropertyInfoList:
                    *out = sizeof(AudioServerPlugInCustomPropertyInfo);
                    return 0;
                case kAudioDevicePropertyTransportType:
                case kAudioDevicePropertyClockDomain:
                case kAudioDevicePropertyDeviceIsAlive:
                case kAudioDevicePropertyDeviceIsRunning:
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                case kAudioDevicePropertyLatency:
                case kAudioDevicePropertySafetyOffset:
                case kAudioDevicePropertyIsHidden:
                case kAudioDevicePropertyZeroTimeStampPeriod:
                case kAudioDevicePropertyClockIsStable:
                    *out = sizeof(UInt32);
                    return 0;
                case kAudioDevicePropertyRelatedDevices:
                    *out = sizeof(AudioObjectID);
                    return 0;
                case kAudioDevicePropertyStreams:
                    *out = device_stream(object, a->mScope) == kAudioObjectUnknown ? 0 : sizeof(AudioObjectID);
                    return 0;
                case kAudioObjectPropertyControlList:
                    *out = object == kObjectMic ? 0 : 2 * sizeof(AudioObjectID);
                    return 0;
                case kAudioDevicePropertyNominalSampleRate:
                    *out = sizeof(Float64);
                    return 0;
                case kAudioDevicePropertyAvailableNominalSampleRates:
                    *out = sizeof(AudioValueRange);
                    return 0;
                case kAudioDevicePropertyPreferredChannelsForStereo:
                    *out = 2 * sizeof(UInt32);
                    return 0;
                case kAudioDevicePropertyPreferredChannelLayout:
                    *out = layout_size(object);
                    return 0;
            }
            break;
        case kObjectStream:
        case kObjectMicStream:
            switch (a->mSelector) {
                case kAudioStreamPropertyIsActive:
                case kAudioStreamPropertyDirection:
                case kAudioStreamPropertyTerminalType:
                case kAudioStreamPropertyStartingChannel:
                case kAudioStreamPropertyLatency:
                    *out = sizeof(UInt32);
                    return 0;
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat:
                    *out = sizeof(AudioStreamBasicDescription);
                    return 0;
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats:
                    *out = sizeof(AudioStreamRangedDescription);
                    return 0;
            }
            break;
        case kObjectVolume:
            switch (a->mSelector) {
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                    *out = sizeof(UInt32);
                    return 0;
                case kAudioLevelControlPropertyScalarValue:
                case kAudioLevelControlPropertyDecibelValue:
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                    *out = sizeof(Float32);
                    return 0;
                case kAudioLevelControlPropertyDecibelRange:
                    *out = sizeof(AudioValueRange);
                    return 0;
            }
            break;
        case kObjectMute:
            switch (a->mSelector) {
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioBooleanControlPropertyValue:
                    *out = sizeof(UInt32);
                    return 0;
            }
            break;
    }
    return kAudioHardwareUnknownPropertyError;
}

#define NEED(type)                                                          \
    do {                                                                    \
        if (size < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
        *out_size = sizeof(type);                                           \
    } while (0)
#define PUT(type, value)                \
    do {                                \
        NEED(type);                     \
        *(type *)out = (type)(value);   \
        return 0;                       \
    } while (0)

static OSStatus GetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, UInt32 size, UInt32 *out_size,
                                void *out) {
    if (driver != driver_ref || !a || !out_size || !out) return kAudioHardwareIllegalOperationError;
    if (!HasProperty(driver, object, client, a)) return kAudioHardwareUnknownPropertyError;
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, base_class_of(object));
        case kAudioObjectPropertyClass: PUT(AudioClassID, class_of(object));
        case kAudioObjectPropertyOwner:
            PUT(AudioObjectID, object == kObjectPlugIn ? kAudioObjectUnknown : is_device(object) ? kObjectPlugIn
                               : object == kObjectMicStream ? kObjectMic : kObjectDevice);
        case kAudioObjectPropertyOwnedObjects: {
            UInt32 max = size / (UInt32)sizeof(AudioObjectID), n = 0;
            AudioObjectID *ids = out;
            if (object == kObjectPlugIn) n = plugin_devices(qsize, q, ids, max);
            else if (is_device(object)) n = device_objects(object, a->mScope, qsize, q, ids, max);
            if (n > max) n = max;
            *out_size = n * (UInt32)sizeof(AudioObjectID);
            return 0;
        }
        default:
            break;
    }
    switch (object) {
        case kObjectPlugIn:
            switch (a->mSelector) {
                case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("DarwinDroid"));
                case kAudioPlugInPropertyResourceBundle: PUT(CFStringRef, CFSTR(""));
                case kAudioPlugInPropertyDeviceList: {
                    UInt32 max = size / (UInt32)sizeof(AudioObjectID), n = plugin_devices(0, NULL, out, max);
                    *out_size = (n > max ? max : n) * (UInt32)sizeof(AudioObjectID);
                    return 0;
                }
                case kAudioPlugInPropertyTranslateUIDToDevice: {
                    if (qsize != sizeof(CFStringRef) || !q) return kAudioHardwareBadPropertySizeError;
                    CFStringRef uid = *(const CFStringRef *)q;
                    bool string = uid && CFGetTypeID(uid) == CFStringGetTypeID();
                    PUT(AudioObjectID, string && CFStringCompare(uid, CFSTR(DEVICE_UID), 0) == kCFCompareEqualTo ? kObjectDevice
                                       : string && CFStringCompare(uid, CFSTR(MIC_UID), 0) == kCFCompareEqualTo ? kObjectMic
                                       : kAudioObjectUnknown);
                }
            }
            break;
        case kObjectDevice:
        case kObjectMic:
            switch (a->mSelector) {
                case kAudioObjectPropertyName: PUT(CFStringRef, object == kObjectMic ? CFSTR("Tablet Microphone") : CFSTR("Tablet Audio"));
                case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("DarwinDroid"));
                case kAudioDevicePropertyDeviceUID: PUT(CFStringRef, object == kObjectMic ? CFSTR(MIC_UID) : CFSTR(DEVICE_UID));
                case kDarwinDroidPropertyStatus: {
                    NEED(CFStringRef);
                    *(CFStringRef *)out = status_string(object);   /* the caller releases it */
                    return 0;
                }
                case kAudioObjectPropertyCustomPropertyInfoList: {
                    if (size < sizeof(AudioServerPlugInCustomPropertyInfo)) {
                        *out_size = 0;
                        return 0;
                    }
                    AudioServerPlugInCustomPropertyInfo info = {kDarwinDroidPropertyStatus, kAudioServerPlugInCustomPropertyDataTypeCFString,
                                                                kAudioServerPlugInCustomPropertyDataTypeNone};
                    memcpy(out, &info, sizeof info);
                    *out_size = sizeof info;
                    return 0;
                }
                case kAudioDevicePropertyModelUID: PUT(CFStringRef, CFSTR(MODEL_UID));
                case kAudioDevicePropertyConfigurationApplication: PUT(CFStringRef, CFSTR("com.apple.audio.AudioMIDISetup"));
                case kAudioDevicePropertyTransportType: PUT(UInt32, kAudioDeviceTransportTypeVirtual);
                case kAudioDevicePropertyRelatedDevices: PUT(AudioObjectID, object);
                case kAudioDevicePropertyClockDomain: PUT(UInt32, CLOCK_DOMAIN);
                case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, 1);
                case kAudioDevicePropertyDeviceIsRunning:
                    PUT(UInt32, atomic_load(object == kObjectMic ? &g.mic_running : &g.io_running) ? 1 : 0);
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                    if (object == kObjectMic) PUT(UInt32, a->mScope == kAudioObjectPropertyScopeOutput ? 0 : 1);
                    PUT(UInt32, a->mScope == kAudioObjectPropertyScopeInput ? 0 : 1);
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:   /* alerts: an output's business */
                    PUT(UInt32, object == kObjectMic || a->mScope == kAudioObjectPropertyScopeInput ? 0 : 1);
                case kAudioDevicePropertyLatency: {
                    if (object == kObjectMic) PUT(UInt32, a->mScope == kAudioObjectPropertyScopeOutput ? 0 : MIC_LATENCY_FRAMES);
                    pthread_mutex_lock(&g.mu);
                    UInt32 latency = a->mScope == kAudioObjectPropertyScopeInput ? 0 : g.latency;
                    pthread_mutex_unlock(&g.mu);
                    PUT(UInt32, latency);
                }
                /* 0 for the microphone too: ReadInput is answered from the ring at the moment of the call, not from hardware that
                 * needs a margin after the time stamp; what the ring holds is in the latency. */
                case kAudioDevicePropertySafetyOffset: PUT(UInt32, 0);
                case kAudioDevicePropertyIsHidden: PUT(UInt32, 0);
                case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, PERIOD_FRAMES);
                case kAudioDevicePropertyClockIsStable: PUT(UInt32, 1);
                case kAudioDevicePropertyStreams:
                    if (device_stream(object, a->mScope) == kAudioObjectUnknown || size < sizeof(AudioObjectID)) {
                        *out_size = 0;
                        return 0;
                    }
                    PUT(AudioObjectID, device_stream(object, a->mScope));
                case kAudioObjectPropertyControlList: {
                    AudioObjectID *ids = out;
                    UInt32 n = 0;
                    if (object == kObjectDevice && size >= sizeof(AudioObjectID)) ids[n++] = kObjectVolume;
                    if (object == kObjectDevice && size >= 2 * sizeof(AudioObjectID)) ids[n++] = kObjectMute;
                    *out_size = n * (UInt32)sizeof(AudioObjectID);
                    return 0;
                }
                case kAudioDevicePropertyNominalSampleRate: PUT(Float64, UXA_RATE);
                case kAudioDevicePropertyAvailableNominalSampleRates: {
                    NEED(AudioValueRange);
                    AudioValueRange r = {UXA_RATE, UXA_RATE};
                    memcpy(out, &r, sizeof r);
                    return 0;
                }
                case kAudioDevicePropertyPreferredChannelsForStereo: {
                    if (size < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                    ((UInt32 *)out)[0] = 1;
                    ((UInt32 *)out)[1] = object == kObjectMic ? 1 : 2;
                    *out_size = 2 * sizeof(UInt32);
                    return 0;
                }
                case kAudioDevicePropertyPreferredChannelLayout: {
                    if (size < layout_size(object)) return kAudioHardwareBadPropertySizeError;
                    AudioChannelLayout *layout = out;
                    memset(layout, 0, layout_size(object));
                    layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
                    if (object == kObjectMic) {
                        layout->mNumberChannelDescriptions = 1;
                        layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
                    } else {
                        layout->mNumberChannelDescriptions = 2;
                        layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
                        layout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
                    }
                    *out_size = layout_size(object);
                    return 0;
                }
            }
            break;
        case kObjectStream:
        case kObjectMicStream:
            switch (a->mSelector) {
                case kAudioStreamPropertyIsActive: {
                    pthread_mutex_lock(&g.mu);
                    UInt32 active = object == kObjectMicStream ? g.mic_stream_active : g.stream_active;
                    pthread_mutex_unlock(&g.mu);
                    PUT(UInt32, active);
                }
                case kAudioStreamPropertyDirection: PUT(UInt32, object == kObjectMicStream ? 1 : 0);   /* 0: output, 1: input */
                case kAudioStreamPropertyTerminalType:
                    PUT(UInt32, object == kObjectMicStream ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
                case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1);
                case kAudioStreamPropertyLatency: PUT(UInt32, 0);
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat: {
                    NEED(AudioStreamBasicDescription);
                    AudioStreamBasicDescription f = stream_format(object);
                    memcpy(out, &f, sizeof f);
                    return 0;
                }
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats: {
                    if (size < sizeof(AudioStreamRangedDescription)) {
                        *out_size = 0;
                        return 0;
                    }
                    AudioStreamRangedDescription r;
                    memset(&r, 0, sizeof r);
                    r.mFormat = stream_format(object);
                    r.mSampleRateRange.mMinimum = r.mSampleRateRange.mMaximum = UXA_RATE;
                    memcpy(out, &r, sizeof r);
                    *out_size = sizeof r;
                    return 0;
                }
            }
            break;
        case kObjectVolume:
            switch (a->mSelector) {
                case kAudioControlPropertyScope: PUT(UInt32, kAudioObjectPropertyScopeOutput);
                case kAudioControlPropertyElement: PUT(UInt32, kAudioObjectPropertyElementMain);
                case kAudioLevelControlPropertyScalarValue: {
                    pthread_mutex_lock(&g.mu);
                    Float32 v = g.volume;
                    pthread_mutex_unlock(&g.mu);
                    PUT(Float32, v);
                }
                case kAudioLevelControlPropertyDecibelValue: {
                    pthread_mutex_lock(&g.mu);
                    Float32 v = volume_to_db(g.volume);
                    pthread_mutex_unlock(&g.mu);
                    PUT(Float32, v);
                }
                case kAudioLevelControlPropertyDecibelRange: {
                    NEED(AudioValueRange);
                    AudioValueRange r = {DB_MIN, 0.0};
                    memcpy(out, &r, sizeof r);
                    return 0;
                }
                case kAudioLevelControlPropertyConvertScalarToDecibels: {   /* the value to convert comes in out */
                    NEED(Float32);
                    Float32 v = *(Float32 *)out;
                    *(Float32 *)out = volume_to_db(v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v);
                    return 0;
                }
                case kAudioLevelControlPropertyConvertDecibelsToScalar: {
                    NEED(Float32);
                    *(Float32 *)out = db_to_volume(*(Float32 *)out);
                    return 0;
                }
            }
            break;
        case kObjectMute:
            switch (a->mSelector) {
                case kAudioControlPropertyScope: PUT(UInt32, kAudioObjectPropertyScopeOutput);
                case kAudioControlPropertyElement: PUT(UInt32, kAudioObjectPropertyElementMain);
                case kAudioBooleanControlPropertyValue: {
                    pthread_mutex_lock(&g.mu);
                    UInt32 v = g.mute;
                    pthread_mutex_unlock(&g.mu);
                    PUT(UInt32, v);
                }
            }
            break;
    }
    return kAudioHardwareUnknownPropertyError;
}

static void set_volume(float v) {
    pthread_mutex_lock(&g.mu);
    bool changed = v != g.volume;
    g.volume = v;
    atomic_store(&g.gain, gain_for(g.volume, g.mute));
    pthread_mutex_unlock(&g.mu);
    if (!changed) return;
    store_float(CFSTR("volume"), v);
    AudioObjectPropertyAddress both[2] = {
        {kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
    };
    if (g.host) g.host->PropertiesChanged(g.host, kObjectVolume, 2, both);
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress *a, UInt32 qsize, const void *q, UInt32 size, const void *data) {
    (void)qsize, (void)q;
    if (driver != driver_ref || !a || !data) return kAudioHardwareIllegalOperationError;
    Boolean settable = false;
    OSStatus status = IsPropertySettable(driver, object, client, a, &settable);
    if (status) return status;
    if (!settable) return kAudioHardwareUnsupportedOperationError;
    switch (object) {
        case kObjectStream:
        case kObjectMicStream:
            if (a->mSelector == kAudioStreamPropertyIsActive) {
                if (size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                pthread_mutex_lock(&g.mu);
                bool *active = object == kObjectMicStream ? &g.mic_stream_active : &g.stream_active;
                if (object == kObjectMicStream) {
                    atomic_fetch_add_explicit(&g.mic_active_sets, 1, memory_order_relaxed);
                    atomic_store_explicit(&g.mic_active_last, *(const UInt32 *)data != 0, memory_order_relaxed);
                }
                bool changed = *active != (*(const UInt32 *)data != 0);
                *active = *(const UInt32 *)data != 0;
                pthread_mutex_unlock(&g.mu);
                if (changed) notify(object, kAudioStreamPropertyIsActive);
                return 0;
            }
            if (size < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
            return same_format(object, data) ? 0 : kAudioDeviceUnsupportedFormatError;
        case kObjectVolume: {
            if (size < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            Float32 v = *(const Float32 *)data;
            if (isnan(v)) return kAudioHardwareIllegalOperationError;
            if (a->mSelector == kAudioLevelControlPropertyDecibelValue) {
                set_volume(db_to_volume(v));
            } else {
                set_volume(v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v);
            }
            return 0;
        }
        case kObjectMute: {
            if (size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            bool mute = *(const UInt32 *)data != 0;
            pthread_mutex_lock(&g.mu);
            bool changed = mute != g.mute;
            g.mute = mute;
            atomic_store(&g.gain, gain_for(g.volume, g.mute));
            pthread_mutex_unlock(&g.mu);
            if (changed) {
                store_float(CFSTR("mute"), mute ? 1.0f : 0.0f);
                notify(kObjectMute, kAudioBooleanControlPropertyValue);
            }
            return 0;
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

/* ---- IO ---- */

static OSStatus StartIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
    (void)client;
    if (driver != driver_ref || !is_device(device)) return kAudioHardwareBadObjectError;
    if (device == kObjectMic) {
        pthread_mutex_lock(&g.mu);
        bool first = g.mic_clients++ == 0;
        if (first) {
            atomic_store(&g.mic_anchor, mach_absolute_time());
            ux_mic_restart(&g.mic);
            atomic_store(&g.mic_running, 1);
            atomic_fetch_add(&g.mic_starts, 1);
            semaphore_signal(g.wake);
        }
        pthread_mutex_unlock(&g.mu);
        if (first) {
            ux_log("microphone: input IO started%s", atomic_load(&g.app_input) ? ": asking the app for the tablet's microphone"
                   : atomic_load(&g.streaming) ? ", but the connected app has no microphone support: silence"
                   : ", but no app is connected: silence until one is");
        }
        return 0;
    }
    pthread_mutex_lock(&g.mu);
    if (g.io_clients++ == 0) {
        atomic_store(&g.anchor, mach_absolute_time());
        atomic_store(&g.end_sample, 0);
        atomic_store(&g.io_running, 1);
        atomic_fetch_add(&g.io_generation, 1);
        semaphore_signal(g.wake);
    }
    pthread_mutex_unlock(&g.mu);
    return 0;
}

static OSStatus StopIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
    (void)client;
    if (driver != driver_ref || !is_device(device)) return kAudioHardwareBadObjectError;
    if (device == kObjectMic) {
        pthread_mutex_lock(&g.mu);
        bool last = g.mic_clients && --g.mic_clients == 0;
        if (last) {
            atomic_store(&g.mic_running, 0);
            semaphore_signal(g.wake);
        }
        pthread_mutex_unlock(&g.mu);
        if (last) {
            CFStringRef status = status_string(kObjectMic);
            char text[640] = "";
            if (status) {
                CFStringGetCString(status, text, sizeof text, kCFStringEncodingUTF8);
                CFRelease(status);
            }
            ux_log("microphone: %s", text);
        }
        return 0;
    }
    pthread_mutex_lock(&g.mu);
    if (g.io_clients && --g.io_clients == 0) {
        atomic_store(&g.io_running, 0);
        atomic_fetch_add(&g.io_generation, 1);
        semaphore_signal(g.wake);
    }
    pthread_mutex_unlock(&g.mu);
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, Float64 *sample_time,
                                 UInt64 *host_time, UInt64 *seed) {
    (void)client;
    if (driver != driver_ref || !is_device(device)) return kAudioHardwareBadObjectError;
    if (device == kObjectMic) atomic_fetch_add_explicit(&g.mic_zero_calls, 1, memory_order_relaxed);
    uint64_t anchor = atomic_load(device == kObjectMic ? &g.mic_anchor : &g.anchor), now = mach_absolute_time();
    double ticks_per_period = g.ticks_per_frame * PERIOD_FRAMES;
    uint64_t periods = now > anchor ? (uint64_t)((double)(now - anchor) / ticks_per_period) : 0;
    *sample_time = (Float64)periods * PERIOD_FRAMES;
    *host_time = anchor + (uint64_t)((double)periods * ticks_per_period);
    *seed = 1;
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, UInt32 operation,
                                  Boolean *will_do, Boolean *in_place) {
    (void)client;
    if (driver != driver_ref || !is_device(device)) return kAudioHardwareBadObjectError;
    bool yes = operation == (device == kObjectMic ? kAudioServerPlugInIOOperationReadInput : kAudioServerPlugInIOOperationWriteMix);
    if (device == kObjectMic) {
        atomic_fetch_add_explicit(&g.mic_will_calls, 1, memory_order_relaxed);
        if (operation < 32) {
            atomic_fetch_or_explicit(&g.mic_will_ops, 1u << operation, memory_order_relaxed);
            if (yes) atomic_fetch_or_explicit(&g.mic_will_yes, 1u << operation, memory_order_relaxed);
        }
    }
    if (will_do) *will_do = yes;
    if (in_place) *in_place = true;
    return 0;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, UInt32 operation,
                                 UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle) {
    (void)client, (void)operation, (void)frames, (void)cycle;
    if (device == kObjectMic) atomic_fetch_add_explicit(&g.mic_begin_calls, 1, memory_order_relaxed);
    return driver != driver_ref || !is_device(device) ? kAudioHardwareBadObjectError : 0;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, UInt32 operation,
                               UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle) {
    (void)client, (void)operation, (void)frames, (void)cycle;
    return driver != driver_ref || !is_device(device) ? kAudioHardwareBadObjectError : 0;
}

/* On the real-time thread. ReadInput of the microphone: the next frames from its ring, following the tablet's capture clock, or
 * silence. WriteMix: the mix, with the volume ramped from the last cycle's gain, into the ring as one PCM record. */
static OSStatus DoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream, UInt32 client,
                              UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *main_buffer,
                              void *secondary) {
    (void)client, (void)secondary;
    static float last_gain = -1.0f;
    if (driver != driver_ref || !is_device(device)) return kAudioHardwareBadObjectError;
    if (device == kObjectMic) {
        atomic_fetch_add_explicit(&g.mic_io_calls, 1, memory_order_relaxed);
        atomic_store_explicit(&g.mic_io_last_op, operation, memory_order_relaxed);
        atomic_store_explicit(&g.mic_io_last_stream, stream, memory_order_relaxed);
        if (operation == kAudioServerPlugInIOOperationReadInput && stream == kObjectMicStream && main_buffer && frames) {
            atomic_fetch_add_explicit(&g.mic_io_reads, 1, memory_order_relaxed);
            ux_mic_pull(&g.mic, main_buffer, frames);
        }
        return 0;
    }
    if (operation == kAudioServerPlugInIOOperationReadInput) atomic_fetch_add_explicit(&g.out_read_calls, 1, memory_order_relaxed);
    if (operation != kAudioServerPlugInIOOperationWriteMix || stream != kObjectStream || !main_buffer || !cycle || !frames) return 0;
    if (!atomic_load_explicit(&g.streaming, memory_order_acquire)) return 0;
    if (frames > UXA_MAX_FRAMES) frames = UXA_MAX_FRAMES;
    double t = cycle->mOutputTime.mSampleTime;
    uint64_t sample_time = t > 0 ? (uint64_t)(t + 0.5) : 0;
    uint32_t bytes = frames * UXA_FRAME_BYTES;
    uint64_t w;
    if (!ux_ring_reserve(&g.ring, sizeof(struct uxa_header) + bytes, &w)) {
        atomic_fetch_add_explicit(&g.drops, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g.dropped_frames, frames, memory_order_relaxed);
        semaphore_signal(g.wake);
        return 0;
    }
    struct uxa_header h = {UXA_PCM, bytes, sample_time};
    ux_ring_put(&g.ring, &w, &h, sizeof h);
    float gain = atomic_load_explicit(&g.gain, memory_order_relaxed);
    if (last_gain < 0.0f) last_gain = gain;
    const float *in = main_buffer;
    if (gain == 1.0f && last_gain == 1.0f) {
        ux_ring_put(&g.ring, &w, in, bytes);
    } else {
        float chunk[256 * UXA_CHANNELS];
        float step = (gain - last_gain) / (float)frames, now = last_gain;
        for (uint32_t done = 0; done < frames;) {
            uint32_t n = frames - done > 256 ? 256 : frames - done;
            for (uint32_t i = 0; i < n; i++, now += step) {
                for (uint32_t c = 0; c < UXA_CHANNELS; c++) chunk[i * UXA_CHANNELS + c] = in[(done + i) * UXA_CHANNELS + c] * now;
            }
            ux_ring_put(&g.ring, &w, chunk, n * UXA_FRAME_BYTES);
            done += n;
        }
    }
    last_gain = gain;
    ux_ring_commit(&g.ring, w);
    atomic_store_explicit(&g.end_sample, sample_time + frames, memory_order_relaxed);
    semaphore_signal(g.wake);
    return 0;
}

/* ---- the factory ---- */

static AudioServerPlugInDriverInterface driver_vtable = {
    NULL,
    QueryInterface,
    AddRef,
    Release,
    Initialize,
    CreateDevice,
    DestroyDevice,
    AddDeviceClient,
    RemoveDeviceClient,
    PerformDeviceConfigurationChange,
    AbortDeviceConfigurationChange,
    HasProperty,
    IsPropertySettable,
    GetPropertyDataSize,
    GetPropertyData,
    SetPropertyData,
    StartIO,
    StopIO,
    GetZeroTimeStamp,
    WillDoIOOperation,
    BeginIOOperation,
    DoIOOperation,
    EndIOOperation,
};

/* Named in Info.plist's CFPlugInFactories. */
EXPORT void *DarwinDroidAudio_Create(CFAllocatorRef allocator, CFUUIDRef type);
EXPORT void *DarwinDroidAudio_Create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    if (!ux_os_log) ux_os_log = os_log_create("dev.darwindroid.audio", "plugin");
    atomic_fetch_add(&g.refs, 1);
    return driver_ref;
}

#ifdef DDAUDIO_TCP
/* For avf/audio/test/hal-harness.c: streaming, sessions, records dropped, frames dropped, bytes sent, transport (1 relay); then the
 * microphone: the app takes MIC, its state, records, frames in, frames out, underruns, dropped, overflowed, target, late records. */
EXPORT void DarwinDroidAudio_TestState(uint64_t out[16]);
EXPORT void DarwinDroidAudio_TestState(uint64_t out[16]) {
    out[0] = (uint64_t)atomic_load(&g.streaming);
    out[1] = atomic_load(&g.sessions);
    out[2] = atomic_load(&g.drops);
    out[3] = atomic_load(&g.dropped_frames);
    out[4] = atomic_load(&g.bytes_sent);
    out[5] = g.transport == T_RELAY;
    out[6] = (uint64_t)atomic_load(&g.app_input);
    out[7] = (uint64_t)atomic_load(&g.mic_app_state);
    out[8] = atomic_load(&g.mic_records);
    out[9] = atomic_load(&g.mic.frames_in);
    out[10] = atomic_load(&g.mic.frames_out);
    out[11] = atomic_load(&g.mic.underruns);
    out[12] = atomic_load(&g.mic.dropped);
    out[13] = atomic_load(&g.mic.overflowed);
    out[14] = atomic_load(&g.mic.target_now);
    out[15] = atomic_load(&g.mic_refused);
}
#endif
