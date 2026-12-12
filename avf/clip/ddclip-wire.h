/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddclip-wire.h: the clipboard shared between the macOS guest and the DarwinDroid app, over one stream socket
 * (avf/docs/reports/clipboard.md).
 *
 * ddclipd (guest/ddclipd.m), started in the user's login session by its LaunchDaemon, listens on AF_VSOCK port UXC_PORT and the app connects
 * (AVF lets an app connect only). One connection is one session; a new connection replaces the one before it.
 *
 * Every record is a 16-byte header, little-endian, then `length` bytes:
 *
 *     u32 type     UXC_TAG('U','X','C',x), the four bytes as they appear on the wire
 *     u32 length   bytes after the header (at most UXC_MAX_PAYLOAD; a longer one ends the session)
 *     u32 format   CLIP: what the bytes are, UXC_FMT_*; otherwise 0
 *     u32 flags    CLIP: UXC_CLIP_*; otherwise 0
 *
 * Session: guest HELLO, app HELLO, then CLIP records either way whenever that side's clipboard changes. A clip is one or more CLIP
 * records in a row, one per format, the same content in each (a copied picture with its address, say): every record but the last
 * has UXC_CLIP_MORE, and the receiver replaces its clipboard when the last has arrived. A side sends only the formats the other's
 * HELLO names, and never sends back a clip it has just received (the guest goes by the pasteboard's change count, the app by a hash
 * of the content). A record of an unknown type or format is skipped. Either side ends the session by closing.
 *
 * The app's Java mirror of this file is avf/app/src/dev/darwindroid/app/ClipPeer.java.
 */
#ifndef DDCLIP_WIRE_H
#define DDCLIP_WIRE_H

#include <stdint.h>

#define UXC_PORT 5410            /* vsock port; audio 5200, network 5300, GPU 5100.. */
#define UXC_VERSION 1
#define UXC_MAX_PAYLOAD (16u << 20)   /* one record's bytes; a bigger text or picture is not sent (and logged, by length only) */

#define UXC_TAG(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

enum {
    /* guest -> app, first. payload: struct uxc_hello. */
    UXC_HELLO = UXC_TAG('U', 'X', 'C', 'H'),
    /* app -> guest, the answer. payload: struct uxc_hello. The guest sends clips only after this. */
    UXC_APP_HELLO = UXC_TAG('U', 'X', 'C', 'h'),
    /* either way. format: UXC_FMT_*, flags: UXC_CLIP_*, payload: the content in that format (never empty). */
    UXC_CLIP = UXC_TAG('U', 'X', 'C', 'C'),
};

/* A CLIP record's format: a small number for a MIME type. */
enum {
    UXC_FMT_TEXT = 1,         /* text/plain; charset=utf-8 (no terminator, no byte order mark) */
    UXC_FMT_PNG = 2,          /* image/png */
};
#define UXC_FMT_BIT(format) (1u << (format))   /* in uxc_hello.formats */

enum {
    UXC_CLIP_MORE = 1,        /* the next record is the same clip in another format */
    UXC_CLIP_SENSITIVE = 2,   /* a password or the like: the receiver marks its copy as not to be shown or kept in a history
                                 (macOS: org.nspasteboard.ConcealedType, Android: ClipDescription.EXTRA_IS_SENSITIVE). The same on
                                 every record of a clip. */
};

struct uxc_header {
    uint32_t type;
    uint32_t length;
    uint32_t format;
    uint32_t flags;
};
_Static_assert(sizeof(struct uxc_header) == 16, "uxc_header");

/* The payload of HELLO and APP_HELLO. A longer one (a later version's) is read up to here. */
struct uxc_hello {
    uint32_t version;         /* UXC_VERSION; a side that sees another version closes */
    uint32_t flags;           /* UXC_HELLO_* */
    uint32_t max_payload;     /* the largest record this side takes (UXC_MAX_PAYLOAD) */
    uint32_t formats;         /* UXC_FMT_BIT() of every format this side takes and sends */
};
_Static_assert(sizeof(struct uxc_hello) == 16, "uxc_hello");

enum {
    /* guest HELLO: the pasteboard changed while no app was connected and that clip follows the app's HELLO, so the app does not
     * send its own clipboard at the start of this session (the two would only swap). */
    UXC_HELLO_PENDING = 1,
};

#endif
