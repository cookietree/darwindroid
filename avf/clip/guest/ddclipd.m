/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddclipd: the guest's end of the clipboard shared with the tablet (avf/docs/reports/clipboard.md, ../ddclip-wire.h).
 *
 * The pasteboard belongs to the login session, so the program that touches it runs there, as the user. launchd starts it from a
 * LaunchDaemon (/Library/LaunchDaemons/dev.darwindroid.ddclipd.plist, installed by ../stage-guest.py) in two steps:
 *
 *   - ddclipd -s (root): waits for a user at the console (the owner of /dev/console) and starts ddclipd -u UID in that user's
 *     session with launchctl asuser; stops it again when the user logs out or another one takes the console.
 *   - ddclipd -u UID: leaves root for that user, then does the work below.
 *
 * Not a LaunchAgent: macOS showed "ddclipd can run in the background" for the agent at every login of every boot, while a daemon's
 * notice comes once. The session's copy listens on AF_VSOCK port 5410, where the DarwinDroid app connects, and then
 *
 *   - looks at the general pasteboard's change count every 300 ms and sends what was copied (text, and a picture as PNG);
 *   - puts what the app sends (the tablet's clipboard) on the pasteboard.
 *
 * What it puts there itself it does not send back: it remembers the change count its own write left. While no app is connected it
 * sleeps in poll() without a timeout; a copy made meanwhile goes out when the app connects.
 *
 * Nothing of the clipboard's content is ever logged, only formats and lengths. Lines go to stderr (the daemon's log file, which the
 * session copy inherits).
 *
 *   ddclipd [-s | -u UID] [-p PORT] [-i MS] [-b NAME]
 *     -s  the daemon: one ddclipd -u per console user (the other options are passed on)
 *     -u  become the user UID first (from -s; launchctl asuser already gave the process that user's session)
 *     -p  the port, default 5410
 *     -i  how often to look at the change count, default 300 ms
 *     -b  a named pasteboard instead of the general one (the host test: it must not touch the user's clipboard)
 *
 * Built with -DDDCLIP_TCP for the Mac's host test: the listener is TCP on 127.0.0.1 instead of vsock.
 *
 * Writes to the vsock follow ddnetd's rules (avf/net/guest/ddnetd.c): pieces of at most 64 KiB and at most the socket's room,
 * because AVFVsock refuses a send it cannot queue (ENOBUFS) and XNU then fails a write of which a first part already went. */
#import <AppKit/AppKit.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <libproc.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifndef DDCLIP_TCP
#include <sys/vsock.h>
#endif
#include "../ddclip-wire.h"

#define FORMATS (UXC_FMT_BIT(UXC_FMT_TEXT) | UXC_FMT_BIT(UXC_FMT_PNG))
#define WRITE_PIECE (64u << 10)
#define HELLO_TIMEOUT_MS 5000
/* From noticing a new change count to reading the pasteboard: a program that copies clears the pasteboard (the count changes) and
 * only then writes its data (the count stays), so a read at once can find it empty and the copy would never be sent. */
#define SETTLE_MS 100
/* More than two clips of the largest size waiting for a slow app: the next copy is not queued. */
#define OUT_LIMIT ((size_t)5 * UXC_MAX_PAYLOAD)
/* A TIFF this large is not converted to PNG (uncompressed pictures are several times their PNG). */
#define TIFF_LIMIT ((size_t)16 * UXC_MAX_PAYLOAD)

/* nspasteboard.org's markers, which password managers and text expanders set. */
static NSString *const kConcealed = @"org.nspasteboard.ConcealedType";
static NSString *const kTransient = @"org.nspasteboard.TransientType";

@interface UXCClip : NSObject
@property(nonatomic, strong) NSData *text;   /* UTF-8 */
@property(nonatomic, strong) NSData *png;
@property(nonatomic) BOOL sensitive;
@end
@implementation UXCClip
@end

static NSPasteboard *board;
static NSInteger seen;              /* the change count already handled: sent, or left by our own write */
static int conn = -1;
static bool hello_seen;
static uint32_t peer_formats, peer_max;
static UXCClip *pending;            /* copied while no app was connected: goes out after the app's HELLO */
static UXCClip *incoming;           /* the records of a clip so far, until one without UXC_CLIP_MORE */
static uint8_t *out;
static size_t out_cap, out_start, out_end;
static struct uxc_header in_header;
static size_t in_have;              /* of the header, then of the body */
static uint8_t *in_body;
static size_t lowat;
static uint64_t retry_at_ms;
static unsigned retry_wait_ms;
static uint64_t clips_out, clips_in;

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    char stamp[32];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
    va_list ap;
    va_start(ap, format);
    fprintf(stderr, "ddclipd %s: ", stamp);
    vfprintf(stderr, format, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static int listen_app(int port) {
#ifdef DDCLIP_TCP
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
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 2) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

/* ---- the pasteboard ---- */

/* What is on the pasteboard now, in the formats of the wire; nil when there is nothing to send. */
static UXCClip *read_board(void) {
    NSArray<NSPasteboardType> *types = board.types;
    if (!types.count) return nil;
    if ([types containsObject:kTransient]) {   /* a text expander's passing content: its owner puts the old content back */
        say("the pasteboard's content is marked transient: not sent");
        return nil;
    }
    UXCClip *clip = [UXCClip new];
    clip.sensitive = [types containsObject:kConcealed];
    NSData *text = [[board stringForType:NSPasteboardTypeString] dataUsingEncoding:NSUTF8StringEncoding];
    if (text.length > UXC_MAX_PAYLOAD) {
        say("text of %lu bytes is over the limit (%u): not sent", (unsigned long)text.length, UXC_MAX_PAYLOAD);
        text = nil;
    }
    if (text.length) clip.text = text;
    /* A copied file brings its icon as a picture, which nobody means to paste. */
    if (![types containsObject:NSPasteboardTypeFileURL]) {
        NSData *png = [board dataForType:NSPasteboardTypePNG];
        if (!png.length) {
            NSData *tiff = [board dataForType:NSPasteboardTypeTIFF];
            if (tiff.length > TIFF_LIMIT) {
                say("a TIFF picture of %lu bytes is too large to convert: not sent", (unsigned long)tiff.length);
            } else if (tiff.length) {
                png = [[NSBitmapImageRep imageRepWithData:tiff] representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                if (!png.length) say("a TIFF picture of %lu bytes did not convert to PNG: not sent", (unsigned long)tiff.length);
            }
        }
        if (png.length > UXC_MAX_PAYLOAD) {
            say("a picture of %lu bytes (PNG) is over the limit (%u): not sent", (unsigned long)png.length, UXC_MAX_PAYLOAD);
            png = nil;
        }
        if (png.length) clip.png = png;
    }
    return clip.text || clip.png ? clip : nil;
}

static bool is_png(NSData *data) {
    static const uint8_t magic[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    return data.length > sizeof magic && !memcmp(data.bytes, magic, sizeof magic);
}

/* The tablet's clip onto the pasteboard. */
static void write_board(UXCClip *clip) {
    NSString *string = clip.text ? [[NSString alloc] initWithData:clip.text encoding:NSUTF8StringEncoding] : nil;
    if (clip.text && !string) say("from the app: text of %lu bytes is not UTF-8: dropped", (unsigned long)clip.text.length);
    NSData *png = clip.png;
    NSBitmapImageRep *picture = png && is_png(png) ? [NSBitmapImageRep imageRepWithData:png] : nil;
    if (png && !picture) {
        say("from the app: a picture of %lu bytes is not a PNG this can read: dropped", (unsigned long)png.length);
        png = nil;
    }
    if (!string.length && !png) return;
    [board clearContents];
    BOOL ok = YES;
    if (string.length) ok = [board setString:string forType:NSPasteboardTypeString] && ok;
    if (png) {
        ok = [board setData:png forType:NSPasteboardTypePNG] && ok;
        /* Older AppKit programs paste pictures only as TIFF. */
        NSData *tiff = [picture TIFFRepresentationUsingCompression:NSTIFFCompressionLZW factor:0];
        if (tiff) [board setData:tiff forType:NSPasteboardTypeTIFF];
    }
    if (clip.sensitive) [board setString:@"" forType:kConcealed];
    seen = board.changeCount;   /* ours: not to be sent back */
    clips_in++;
    say("from the app: clip %llu: text %lu bytes, PNG %lu bytes%s%s", (unsigned long long)clips_in,
        (unsigned long)(string.length ? clip.text.length : 0), (unsigned long)png.length, clip.sensitive ? ", sensitive" : "",
        ok ? "" : " (the pasteboard refused it)");
}

/* ---- the connection ---- */

static bool queue_record(uint32_t type, uint32_t format, uint32_t flags, const void *bytes, size_t n) {
    size_t need = sizeof(struct uxc_header) + n;
    if (out_start == out_end) out_start = out_end = 0;
    if (out_cap - out_end < need) {
        if (out_start) memmove(out, out + out_start, out_end - out_start);
        out_end -= out_start;
        out_start = 0;
        if (out_cap - out_end < need) {
            size_t cap = out_end + need;
            uint8_t *grown = realloc(out, cap);
            if (!grown) return false;
            out = grown;
            out_cap = cap;
        }
    }
    struct uxc_header h = {.type = type, .length = (uint32_t)n, .format = format, .flags = flags};
    memcpy(out + out_end, &h, sizeof h);
    if (n) memcpy(out + out_end + sizeof h, bytes, n);
    out_end += need;
    return true;
}

static void queue_clip(UXCClip *clip) {
    NSData *text = (peer_formats & UXC_FMT_BIT(UXC_FMT_TEXT)) && clip.text.length <= peer_max ? clip.text : nil;
    NSData *png = (peer_formats & UXC_FMT_BIT(UXC_FMT_PNG)) && clip.png.length <= peer_max ? clip.png : nil;
    if (!text && !png) return;
    if (out_end - out_start + text.length + png.length > OUT_LIMIT) {
        say("to the app: %lu bytes still wait to be sent: this clip (text %lu, PNG %lu bytes) is not sent",
            (unsigned long)(out_end - out_start), (unsigned long)text.length, (unsigned long)png.length);
        return;
    }
    uint32_t flags = clip.sensitive ? UXC_CLIP_SENSITIVE : 0;
    bool ok = true;
    if (text) ok = queue_record(UXC_CLIP, UXC_FMT_TEXT, flags | (png ? UXC_CLIP_MORE : 0), text.bytes, text.length);
    /* (were the text queued and the picture not, the text's MORE would join the next clip to it: but then memory is gone anyway) */
    if (png && ok) ok = queue_record(UXC_CLIP, UXC_FMT_PNG, flags, png.bytes, png.length);
    if (!ok) {
        say("to the app: no memory for a clip (text %lu, PNG %lu bytes)", (unsigned long)text.length, (unsigned long)png.length);
        return;
    }
    clips_out++;
    say("to the app: clip %llu: text %lu bytes, PNG %lu bytes%s", (unsigned long long)clips_out, (unsigned long)text.length,
        (unsigned long)png.length, clip.sensitive ? ", sensitive" : "");
}

#ifndef DDCLIP_TCP
/* What the next write surely takes as one send: XNU's vsock keeps SO_SNDBUF at the peer's credit. 0 when the socket does not say. */
static size_t send_room(void) {
    int space = 0;
    socklen_t length = sizeof space;
    if (getsockopt(conn, SOL_SOCKET, SO_SNDBUF, &space, &length) || space < 0) return 0;
    return (size_t)space;
}
#endif

/* Sends what is queued, as far as the socket takes it. Returns false when the connection failed. */
static bool flush_out(void) {
    while (out_end > out_start) {
        if (retry_at_ms && now_ms() < retry_at_ms) return true;
        size_t n = out_end - out_start;
        if (n > WRITE_PIECE) n = WRITE_PIECE;
#ifndef DDCLIP_TCP
        size_t room = send_room();
        if (n > room) n = room > lowat ? room : lowat < n ? lowat : n;
#endif
        ssize_t k = write(conn, out + out_start, n);
        if (k > 0) {
            out_start += (size_t)k;
            retry_at_ms = 0;
            retry_wait_ms = 0;
            continue;
        }
        if (k < 0 && errno == EINTR) continue;
        if (k < 0 && errno == EAGAIN) return true;   /* poll reports when there is room */
        if (k < 0 && errno == ENOBUFS) {             /* nothing of the piece went: again after a short wait */
            retry_wait_ms = !retry_wait_ms ? 1 : retry_wait_ms >= 16 ? 16 : retry_wait_ms * 2;
            retry_at_ms = now_ms() + retry_wait_ms;
            return true;
        }
        return false;
    }
    if (out_cap > (1u << 20)) {   /* a large clip went: its memory back */
        free(out);
        out = NULL;
        out_cap = 0;
    }
    out_start = out_end = 0;
    return true;
}

/* A complete record: in_header and in_body (which this takes over). Returns why the session must end, or NULL. */
static const char *handle_record(void) {
    NSData *body = in_header.length ? [NSData dataWithBytesNoCopy:in_body length:in_header.length freeWhenDone:YES] : nil;
    in_body = NULL;
    if (in_header.type == UXC_APP_HELLO) {
        struct uxc_hello hello;
        if (body.length < sizeof hello) return "a short HELLO from the app";
        memcpy(&hello, body.bytes, sizeof hello);
        if (hello.version != UXC_VERSION) {
            say("the app speaks protocol %u, this speaks %u", hello.version, UXC_VERSION);
            return "another protocol version";
        }
        hello_seen = true;
        peer_formats = hello.formats;
        peer_max = hello.max_payload < UXC_MAX_PAYLOAD ? hello.max_payload : UXC_MAX_PAYLOAD;
        say("the app connected: protocol %u, formats 0x%x, at most %u bytes a record", hello.version, peer_formats, peer_max);
        if (pending) queue_clip(pending);
        pending = nil;
        return NULL;
    }
    if (in_header.type != UXC_CLIP) return NULL;   /* a later version's record */
    if (!hello_seen) return "a clip before the app's HELLO";
    if (!incoming) incoming = [UXCClip new];
    if (in_header.flags & UXC_CLIP_SENSITIVE) incoming.sensitive = YES;
    if (in_header.format == UXC_FMT_TEXT) incoming.text = body;
    else if (in_header.format == UXC_FMT_PNG) incoming.png = body;
    if (in_header.flags & UXC_CLIP_MORE) return NULL;
    UXCClip *clip = incoming;
    incoming = nil;
    write_board(clip);
    return NULL;
}

/* Reads what has arrived. Returns why the session must end, or NULL. */
static const char *read_in(void) {
    for (int rounds = 0; rounds < 64; rounds++) {   /* then back to the loop: the pasteboard is looked at in between */
        bool in_head = in_have < sizeof in_header;
        uint8_t *to = in_head ? (uint8_t *)&in_header + in_have : in_body + (in_have - sizeof in_header);
        size_t want = in_head ? sizeof in_header - in_have : sizeof in_header + in_header.length - in_have;
        ssize_t k = read(conn, to, want);
        if (k == 0) return "the app closed the connection";
        if (k < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) return NULL;
            return strerror(errno);
        }
        in_have += (size_t)k;
        if (in_have < sizeof in_header) continue;
        if (in_have == sizeof in_header && in_head) {
            if (in_header.length > UXC_MAX_PAYLOAD) {
                say("from the app: a record of %u bytes is over the limit (%u): refused", in_header.length, UXC_MAX_PAYLOAD);
                return "a record over the size limit";
            }
            if (in_header.length) {
                in_body = malloc(in_header.length);
                if (!in_body) return "no memory for a record";
                continue;
            }
        }
        if (in_have < sizeof in_header + in_header.length) continue;
        in_have = 0;
        const char *why = handle_record();
        if (why) return why;
    }
    return NULL;
}

/* One connection, until it ends. *next: a connection that arrived meanwhile and takes this one's place, else -1. */
static const char *session(int listener, int interval_ms, int *next) {
    *next = -1;
    hello_seen = false;
    peer_formats = 0;
    peer_max = UXC_MAX_PAYLOAD;
    incoming = nil;
    out_start = out_end = in_have = 0;
    retry_at_ms = 0;
    retry_wait_ms = 0;
    fcntl(conn, F_SETFL, fcntl(conn, F_GETFL) | O_NONBLOCK);
    int one = 1;
    setsockopt(conn, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    int low = 0;
    socklen_t low_length = sizeof low;
    lowat = !getsockopt(conn, SOL_SOCKET, SO_SNDLOWAT, &low, &low_length) && low > 0 ? (size_t)low : 512;
    if (lowat > WRITE_PIECE) lowat = WRITE_PIECE;

    /* What was copied while nobody was connected, read now so that the HELLO can say whether a clip follows. */
    pending = nil;
    NSInteger count = board.changeCount;
    if (count != seen) {
        seen = count;
        pending = read_board();
    }
    struct uxc_hello hello = {.version = UXC_VERSION, .flags = pending ? UXC_HELLO_PENDING : 0, .max_payload = UXC_MAX_PAYLOAD,
                              .formats = FORMATS};
    if (!queue_record(UXC_HELLO, 0, 0, &hello, sizeof hello)) return "no memory";
    uint64_t started = now_ms(), next_look = started + (uint64_t)interval_ms, read_at = 0;
    bool settling = false;
    NSInteger noticed = seen;
    for (;;) {
        @autoreleasepool {
            if (!flush_out()) return "the connection failed";
            uint64_t now = now_ms();
            bool waiting = retry_at_ms != 0;
            struct pollfd p[2] = {{conn, (short)(POLLIN | (out_end > out_start && !waiting ? POLLOUT : 0)), 0}, {listener, POLLIN, 0}};
            uint64_t wake = next_look > now ? next_look - now : 0;
            uint64_t settle = read_at > now ? read_at - now : 0;
            if (settling && settle < wake) wake = settle;
            uint64_t retry = retry_at_ms > now ? retry_at_ms - now : 0;
            if (waiting && retry < wake) wake = retry;
            int n = poll(p, 2, (int)wake);
            if (n < 0 && errno != EINTR) return strerror(errno);
            if (n > 0 && p[1].revents) {
                int c = accept(listener, NULL, NULL);
                if (c >= 0) {
                    *next = c;
                    return "a new connection takes its place";
                }
            }
            if (n > 0 && p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                const char *why = read_in();
                if (why) return why;
            }
            now = now_ms();
            if (retry_at_ms && now >= retry_at_ms) retry_at_ms = 0;
            if (now >= next_look) {
                next_look = now + (uint64_t)interval_ms;
                if (!hello_seen) {
                    if (now - started > HELLO_TIMEOUT_MS) return "no HELLO from the app";
                    continue;
                }
                count = board.changeCount;
                if (count != seen && !(settling && count == noticed)) {
                    noticed = count;
                    settling = true;
                    read_at = now + SETTLE_MS;
                }
            }
            if (!settling || now < read_at) continue;
            count = board.changeCount;
            if (count == seen) {   /* the app's clip replaced it meanwhile */
                settling = false;
            } else if (count != noticed) {
                noticed = count;
                read_at = now + SETTLE_MS;
            } else {
                settling = false;
                seen = count;
                UXCClip *clip = read_board();
                if (clip) queue_clip(clip);
            }
        }
    }
}

/* ---- the daemon (-s) ---- */

/* The user at the console: the owner of /dev/console, which loginwindow gives to the user who logs in and takes back (root) at
 * logout. System accounts (below 500, e.g. Setup Assistant's _mbsetupuser) get no copy. */
static uid_t console_user(void) {
    struct stat st;
    if (stat("/dev/console", &st) != 0 || st.st_uid < 500) return 0;
    return st.st_uid;
}

/* Every other process running this executable: the session copies, including one an earlier daemon left (launchd restarts the
 * daemon, not the copy, whose parent is launchctl or this daemon). */
static int others(const char *self, pid_t *pids, int max) {
    int n = proc_listallpids(NULL, 0);
    if (n <= 0) return 0;
    pid_t *all = calloc((size_t)n + 64, sizeof *all);
    if (!all) return 0;
    n = proc_listallpids(all, (int)(((size_t)n + 64) * sizeof *all));
    int found = 0;
    char path[PROC_PIDPATHINFO_MAXSIZE];
    for (int i = 0; i < n && found < max; i++) {
        if (all[i] <= 0 || all[i] == getpid()) continue;
        if (proc_pidpath(all[i], path, sizeof path) > 0 && strcmp(path, self) == 0) pids[found++] = all[i];
    }
    free(all);
    return found;
}

/* Stops the session copies: SIGTERM, then SIGKILL for one still there after 3 s. */
static void stop_others(const char *self) {
    pid_t pids[16];
    int n = others(self, pids, 16);
    if (n == 0) return;
    for (int i = 0; i < n; i++) kill(pids[i], SIGTERM);
    for (int round = 0; round < 30; round++) {
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        if (others(self, pids, 16) == 0) return;
        usleep(100 * 1000);
    }
    n = others(self, pids, 16);
    for (int i = 0; i < n; i++) kill(pids[i], SIGKILL);
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    say("stopped %d session cop%s with SIGKILL", n, n == 1 ? "y" : "ies");
}

/* Whether the user's desktop is up: their Dock runs. loginwindow hands /dev/console to the user before the user's GUI launchd
 * domain is there, and a copy that launchctl asuser starts in that moment keeps a bootstrap without the pasteboard server: it
 * reads a pasteboard nobody writes (seen on the tablet, 2026-12-10: copies at login sent nothing until the copy was restarted). */
static bool desktop_up(uid_t uid) {
    int n = proc_listallpids(NULL, 0);
    if (n <= 0) return false;
    pid_t *all = calloc((size_t)n + 64, sizeof *all);
    if (!all) return false;
    n = proc_listallpids(all, (int)(((size_t)n + 64) * sizeof *all));
    static const char dock[] = "/Dock.app/Contents/MacOS/Dock";
    bool up = false;
    char path[PROC_PIDPATHINFO_MAXSIZE];
    for (int i = 0; i < n && !up; i++) {
        struct proc_bsdshortinfo info;
        if (all[i] <= 0 || proc_pidinfo(all[i], PROC_PIDT_SHORTBSDINFO, 0, &info, sizeof info) != sizeof info) continue;
        if (info.pbsi_uid != uid) continue;
        int len = proc_pidpath(all[i], path, sizeof path);
        if (len >= (int)sizeof dock - 1 && strcmp(path + len - (sizeof dock - 1), dock) == 0) up = true;
    }
    free(all);
    return up;
}

static volatile sig_atomic_t stopping;
static void on_stop(int sig) {
    (void)sig;
    stopping = 1;
}

/* Looks at the console's owner every 2 s (one stat; the copy itself is what wakes for the clipboard). A copy that ends is started
 * again after 5 s at the soonest, as launchd's ThrottleInterval did for the agent. */
static int supervise(int port, int interval_ms, const char *name) {
    char self[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(getpid(), self, sizeof self) <= 0) {
        say("cannot find my own path: %s", strerror(errno));
        return 1;
    }
    struct sigaction sa = {.sa_handler = on_stop};
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    stop_others(self);
    say("daemon: starting a copy in the session of each user at the console");
    pid_t child = -1;
    uid_t running = 0, waiting = 0;
    uint64_t started = 0;
    while (!stopping) {
        int status;
        pid_t done;
        while ((done = waitpid(-1, &status, WNOHANG)) > 0) {
            if (done != child) continue;
            say("the copy for uid %u ended (%s %d)", (unsigned)running, WIFEXITED(status) ? "exit" : "signal",
                WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
            child = -1;
        }
        uid_t uid = console_user();
        if (running && uid != running) {
            say("uid %u left the console", (unsigned)running);
            stop_others(self);
            child = -1;
            running = 0;
        }
        if (child < 0 && running) {
            /* launchctl ended: the copy ended with it, or launchctl did not wait for it. Only a copy that is really gone is
             * started again. */
            pid_t pids[1];
            if (others(self, pids, 1) == 0) running = 0;
        }
        if (uid && !running && !desktop_up(uid)) {
            if (waiting != uid) say("uid %u is at the console: waiting for their desktop (Dock) before starting a copy", (unsigned)uid);
            waiting = uid;
            uid = 0;
        }
        if (uid && waiting == uid) {
            /* Dock is the first thing the GUI domain starts, not the last: give the domain a moment more. */
            waiting = 0;
            started = now_ms() - 3000;
        }
        if (uid && !running && now_ms() - started >= 5000) {
            char user[16], ports[16], every[16];
            snprintf(user, sizeof user, "%u", (unsigned)uid);
            snprintf(ports, sizeof ports, "%d", port);
            snprintf(every, sizeof every, "%d", interval_ms);
            stop_others(self);
            child = fork();
            if (child == 0) {
                setsid();
                if (name) execl("/bin/launchctl", "launchctl", "asuser", user, self, "-u", user, "-p", ports, "-i", every, "-b", name,
                                (char *)NULL);
                else execl("/bin/launchctl", "launchctl", "asuser", user, self, "-u", user, "-p", ports, "-i", every, (char *)NULL);
                _exit(127);
            }
            if (child < 0) {
                say("fork: %s", strerror(errno));
            } else {
                running = uid;
                say("started a copy in the session of uid %u", (unsigned)uid);
            }
            started = now_ms();
        }
        sleep(2);
    }
    stop_others(self);
    say("daemon stopped");
    return 0;
}

/* -u: the session copy leaves root for the console user (launchctl asuser keeps the caller's uid). */
static int become(uid_t uid) {
    if (getuid() == uid && geteuid() == uid) return 0;
    struct passwd *pw = getpwuid(uid);
    if (!pw) {
        say("no user with uid %u", (unsigned)uid);
        return -1;
    }
    if (initgroups(pw->pw_name, (int)pw->pw_gid) != 0 || setgid(pw->pw_gid) != 0 || setuid(uid) != 0) {
        say("cannot become uid %u: %s", (unsigned)uid, strerror(errno));
        return -1;
    }
    setenv("HOME", pw->pw_dir, 1);
    setenv("USER", pw->pw_name, 1);
    setenv("LOGNAME", pw->pw_name, 1);
    return 0;
}

int main(int argc, char **argv) {
    int port = UXC_PORT, interval_ms = 300, c;
    const char *name = NULL;
    bool daemon_mode = false;
    long user = -1;
    while ((c = getopt(argc, argv, "p:i:b:su:")) != -1) {
        if (c == 'p') port = atoi(optarg);
        else if (c == 'i') interval_ms = atoi(optarg);
        else if (c == 'b') name = optarg;
        else if (c == 's') daemon_mode = true;
        else if (c == 'u') user = strtol(optarg, NULL, 10);
        else {
            fprintf(stderr, "usage: ddclipd [-s | -u UID] [-p PORT] [-i MS] [-b NAME]\n");
            return 2;
        }
    }
    if (interval_ms < 20) interval_ms = 20;
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (daemon_mode) return supervise(port, interval_ms, name);
    if (user >= 0 && become((uid_t)user) != 0) return 1;
    @autoreleasepool {
        board = name ? [NSPasteboard pasteboardWithName:@(name)] : NSPasteboard.generalPasteboard;
        /* What is there when the agent starts is not news (after a restart of the agent it may have been sent already). */
        seen = board.changeCount;
    }
    int listener = listen_app(port);
    if (listener < 0) {
        say("cannot listen on port %d: %s", port, strerror(errno));
        return 1;   /* launchd starts it again (ThrottleInterval) */
    }
#ifdef DDCLIP_TCP
    say("waiting for the app on 127.0.0.1:%d (TCP, host test), pasteboard %s", port, name ? name : "general");
#else
    say("waiting for the app on vsock port %d, pasteboard %s, change count every %d ms", port, name ? name : "general", interval_ms);
#endif
    int next = -1;
    for (unsigned long sessions = 1;; sessions++) {
        if (next >= 0) {
            conn = next;
        } else {
            conn = accept(listener, NULL, NULL);   /* no timeout: nothing runs while no app is connected */
            if (conn < 0) {
                if (errno != EINTR && errno != ECONNABORTED) sleep(1);
                sessions--;
                continue;
            }
        }
        uint64_t t0 = now_ms(), out0 = clips_out, in0 = clips_in;
        const char *why;
        @autoreleasepool {
            why = session(listener, interval_ms, &next);
            pending = nil;
            incoming = nil;
        }
        free(in_body);
        in_body = NULL;
        /* A clip that did not go out whole is news again for the next connection. */
        if (out_end > out_start) seen = -1;
        close(conn);
        conn = -1;
        say("session %lu ended after %llu s (%s): %llu clips to the app, %llu from it", sessions,
            (unsigned long long)((now_ms() - t0) / 1000u), why, (unsigned long long)(clips_out - out0),
            (unsigned long long)(clips_in - in0));
    }
}
