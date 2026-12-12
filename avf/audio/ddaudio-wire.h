/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddaudio-wire.h: the guest's sound over one stream socket to the DarwinDroid app (avf/docs/reports/audio-bluetooth.md).
 *
 * The guest's HAL plug-in (guest/DarwinDroidAudio.c) listens on AF_VSOCK port UXA_PORT and the app connects (AVF lets an app connect only),
 * or, when the plug-in's sandbox refuses AF_VSOCK, guest/ddaudio-relay.c listens there and pipes the bytes to the plug-in's TCP
 * connection on 127.0.0.1:UXA_PORT. Either way one connection is one session and carries the same records.
 *
 * Every record is a 16-byte header, little-endian, then `length` bytes:
 *
 *     u32 type     UXA_TAG('U','X','A',x), the four bytes as they appear on the wire
 *     u32 length   bytes after the header (at most UXA_MAX_PAYLOAD)
 *     u64 value    per type, below
 *
 * Session: guest HELLO, app HELLO (only then does the guest send sound), then the guest's START, PCM..., STOP as macOS starts and
 * stops its IO, and the app's LATENCY whenever its playback latency changes. Either side ends the session by closing; the app connects
 * again, the guest listens (or reconnects to the relay) again.
 *
 * The microphone (avf/docs/reports/audio-mic.md) rides the same session the other way: the guest's MIC 1 when macOS starts input IO
 * on "Tablet Microphone", the app's MIC_STATE and MIC_PCM... while it records, the guest's MIC 0 when input IO stops. It is an
 * extension by capability flags, not by version: both HELLOs still say version 1, because a side built before the microphone
 * refuses any other version. The guest says UXA_HELLO_INPUT, the app UXA_APP_INPUT; the guest sends MIC only to an app that said
 * so, and the app sends MIC_STATE and MIC_PCM only to a guest that said so (an older guest ends the session on any record from
 * the app longer than 240 bytes). So an old app with a new guest, or a new app with an old guest, plays sound as before.
 *
 * The app's Java mirror of this file is avf/app/src/dev/darwindroid/app/AudioPeer.java.
 */
#ifndef DDAUDIO_WIRE_H
#define DDAUDIO_WIRE_H

#include <stdint.h>

#define UXA_PORT 5200            /* vsock port (and the relay's 127.0.0.1 TCP port); GPU 5100 */
#define UXA_VERSION 1
#define UXA_RATE 48000
#define UXA_CHANNELS 2
#define UXA_FORMAT_F32 1          /* IEEE float32, interleaved, little-endian: what the HAL mixes in, no conversion */
#define UXA_FRAME_BYTES (UXA_CHANNELS * 4)
#define UXA_MAX_FRAMES 16384      /* largest PCM record: the HAL's IO buffer is at most this */
#define UXA_MAX_PAYLOAD (UXA_MAX_FRAMES * UXA_FRAME_BYTES)
#define UXA_MIC_CHANNELS 1        /* the microphone: mono float32 at UXA_RATE, what Android's voice capture gives */
#define UXA_MIC_FRAME_BYTES (UXA_MIC_CHANNELS * 4)
#define UXA_MIC_MAX_FRAMES 4096   /* largest MIC_PCM record (the app sends 480, 10 ms) */

#define UXA_TAG(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

enum {
    /* guest -> app. value: the guest's mach_absolute_time ticks per second. payload: struct uxa_hello. */
    UXA_HELLO = UXA_TAG('U', 'X', 'A', 'H'),
    /* app -> guest. value 0. payload: struct uxa_app_hello. The guest sends sound only after this. */
    UXA_APP_HELLO = UXA_TAG('U', 'X', 'A', 'h'),
    /* guest -> app. value: the sample time of the first frame to come. No payload. macOS started IO (or the session started while it
     * runs): the app starts buffering anew. */
    UXA_START = UXA_TAG('U', 'X', 'A', 'S'),
    /* guest -> app. value: the sample time after the last frame sent. No payload. macOS stopped IO: the app plays out what it has. */
    UXA_STOP = UXA_TAG('U', 'X', 'A', 'X'),
    /* guest -> app. value: the device sample time of the first frame. payload: frames * UXA_FRAME_BYTES, the device's volume and mute
     * applied. Frames follow each other in sample time; a jump means the guest dropped some (the app fills the gap with silence). */
    UXA_PCM = UXA_TAG('U', 'X', 'A', 'P'),
    /* app -> guest. value: frames between a frame's arrival in the app and its sound leaving the tablet (jitter buffer + Android's
     * output, Bluetooth included where Android reports it). No payload. The plug-in reports it as the device's latency. */
    UXA_LATENCY = UXA_TAG('U', 'X', 'A', 'L'),
    /* guest -> app, only when the app said UXA_APP_INPUT. value 1: macOS started input IO (or the session started while it runs),
     * open the tablet's microphone; value 0: input IO stopped, close it. No payload. */
    UXA_MIC = UXA_TAG('U', 'X', 'A', 'i'),
    /* app -> guest, only when the guest said UXA_HELLO_INPUT. value: the frames captured before this record's first one, counted
     * from 0 each time the microphone opens. payload: frames * UXA_MIC_FRAME_BYTES, at most UXA_MIC_MAX_FRAMES frames. A jump
     * forward means the app lost frames (the guest keeps the time with silence, up to 100 ms). The tablet's capture clock is the
     * app's; the guest follows it (guest/ddaudio-mic.h). */
    UXA_MIC_PCM = UXA_TAG('U', 'X', 'A', 'I'),
    /* app -> guest, only when the guest said UXA_HELLO_INPUT. value: UXA_MIC_*, the state of the tablet's microphone after a MIC
     * record. No payload. For the guest's log and ddaudio-ctl; UXA_MIC_RECORDING also says that MIC_PCM starts again from 0. */
    UXA_MIC_STATE = UXA_TAG('U', 'X', 'A', 'M'),
};

enum {
    UXA_MIC_CLOSED = 0,
    UXA_MIC_RECORDING = 1,
    UXA_MIC_NO_PERMISSION = 2,   /* Android's RECORD_AUDIO is not granted (the app asks the user and records once it is) */
    UXA_MIC_FAILED = 3,          /* AudioRecord could not be opened or stopped delivering (the app tries again) */
    UXA_MIC_OFF = 4,             /* the user turned the microphone off in the app (intent extra mic=0) */
};

struct uxa_header {
    uint32_t type;
    uint32_t length;
    uint64_t value;
};
_Static_assert(sizeof(struct uxa_header) == 16, "uxa_header");

struct uxa_hello {
    uint32_t version;         /* UXA_VERSION */
    uint32_t rate;            /* UXA_RATE */
    uint16_t channels;        /* UXA_CHANNELS */
    uint16_t format;          /* UXA_FORMAT_F32 */
    uint32_t flags;           /* UXA_HELLO_* */
    uint32_t period_frames;   /* the device's zero-time-stamp period */
    uint16_t input_channels;  /* UXA_MIC_CHANNELS with UXA_HELLO_INPUT; 0 from a guest without the microphone */
    uint16_t reserved;
};
_Static_assert(sizeof(struct uxa_hello) == 24, "uxa_hello");

enum {
    UXA_HELLO_RELAY = 1,      /* the guest's side came through ddaudio-relay (the plug-in's sandbox refused AF_VSOCK) */
    UXA_HELLO_RUNNING = 2,    /* macOS's IO was running when the session started (a START follows at once) */
    UXA_HELLO_INPUT = 4,      /* the guest has the microphone device and takes MIC_STATE and MIC_PCM */
};

struct uxa_app_hello {
    uint32_t version;         /* UXA_VERSION */
    uint32_t flags;           /* UXA_APP_* */
};

enum {
    UXA_APP_INPUT = 1,        /* the app can record: the guest may send MIC */
};
_Static_assert(sizeof(struct uxa_app_hello) == 8, "uxa_app_hello");

#endif
