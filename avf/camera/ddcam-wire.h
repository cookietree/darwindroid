/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddcam-wire.h: the tablet's camera for the guest, over one AF_VSOCK stream (avf/docs/reports/camera.md).
 *
 * The guest's camera extension (guest/DarwinDroidCamera.m, "Tablet Camera") listens on UXCAM_PORT and the DarwinDroid app (GuestCamera.java)
 * connects, as for the sound and the battery: AVF lets an app connect only. One connection is one session; a new connection replaces
 * the one before it.
 *
 * Each record is a header and LENGTH bytes, little endian. A reader takes the fields it knows from the front of a longer record and
 * zeroes those missing from a shorter one, and skips a record of a type it does not know, so either side may grow without a new
 * version. A record longer than UXCAM_MAX_RECORD ends the session.
 *
 * Session: the app says HELLO, the guest answers HELLO. From then on the guest sends OPEN when the first Mac app starts the camera's
 * stream (and right after its HELLO when one already runs) and CLOSE when the last one stops. The tablet's camera is open only
 * between the two, so Android's camera indicator is on exactly while a Mac app streams. After OPEN the app answers with one FORMAT:
 * status UXCAM_OK and what the frames will be, or why there will be none; it may send another later (the permission was granted,
 * another Android app took the camera). FRAME records follow an OK format. The app drops frames it cannot send in time (the newest
 * one wins), so the picture is late by at most one frame however slow the stream is.
 *
 * The app's Java mirror of this file is avf/app/src/dev/darwindroid/app/CameraPeer.java.
 */
#ifndef DDCAM_WIRE_H
#define DDCAM_WIRE_H

#include <stdint.h>

#define UXCAM_PORT 5420             /* GPU 5100-5116, audio 5200, network 5300, battery 5400, clipboard 5410 */
#define UXCAM_MAGIC 0x4d435855u     /* "UXCM" */
#define UXCAM_VERSION 1
#define UXCAM_MAX_RECORD (8u << 20) /* a 1920x1080 frame is 3 MiB */
#define UXCAM_MAX_SIDE 4096         /* width and height of a format */

enum uxcam_type {
    UXCAM_HELLO = 1,                /* struct uxcam_hello: the app first, then the guest */
    UXCAM_OPEN = 2,                 /* guest: struct uxcam_open */
    UXCAM_CLOSE = 3,                /* guest: nothing follows */
    UXCAM_FORMAT = 4,               /* app: struct uxcam_format */
    UXCAM_FRAME = 5,                /* app: struct uxcam_frame, then the picture */
};

enum uxcam_codec {                  /* bits in a hello, one value elsewhere */
    /* The Y plane, then the CbCr plane (Cb first), 8 bits, rows of exactly WIDTH bytes without padding: WIDTH * HEIGHT * 3 / 2
     * bytes, both sides even. Full range BT.601, which is what Android's cameras give; CoreVideo's '420f'. */
    UXCAM_NV12 = 1,
    UXCAM_JPEG = 2,                 /* reserved: one JPEG picture per frame (nobody sends it yet) */
};

enum uxcam_facing {                 /* bits in a hello, one value elsewhere */
    UXCAM_FRONT = 1,
    UXCAM_BACK = 2,
};

enum uxcam_status {
    UXCAM_OK = 0,                   /* frames follow */
    UXCAM_NO_PERMISSION = 1,        /* Android's CAMERA permission is not granted (the app has asked the user) */
    UXCAM_NO_CAMERA = 2,            /* the tablet has no camera, or none takes the size */
    UXCAM_BUSY = 3,                 /* the camera did not open or was taken away; the app tries again */
};

struct uxcam_header {
    uint32_t type;
    uint32_t length;                /* of what follows, at most UXCAM_MAX_RECORD */
};

struct uxcam_hello {
    uint32_t magic;
    uint32_t version;
    uint32_t cameras;               /* app: enum uxcam_facing bits the tablet has; guest: 0 */
    uint32_t codecs;                /* enum uxcam_codec bits this side makes (app) or takes (guest) */
};

struct uxcam_open {
    uint32_t width, height;
    uint32_t fps;
    uint32_t codec;                 /* enum uxcam_codec */
    uint32_t facing;                /* enum uxcam_facing, 0: the app chooses (its camera=front|back extra) */
};

struct uxcam_format {
    uint32_t status;                /* enum uxcam_status; the rest is as asked when not UXCAM_OK */
    uint32_t width, height;         /* always the size the guest asked for when UXCAM_OK: the app does not scale */
    uint32_t fps;
    uint32_t codec;
    uint32_t facing;                /* the camera that opened */
    uint32_t turned;                /* degrees the picture still needs turning clockwise to be upright: 0, or 90/270 on a device
                                       whose sensor is sideways (the app turns by 180 itself) */
};

struct uxcam_frame {
    uint64_t time_ns;               /* the sensor's time stamp (Android's clock; for jitter, the guest stamps frames itself) */
    uint32_t sequence;              /* counts the sensor's frames from the OPEN, so a gap is a frame the app dropped */
    uint32_t flags;                 /* 0 */
    /* then the picture: for UXCAM_NV12 exactly width * height * 3 / 2 bytes of the last FORMAT */
};

#endif
