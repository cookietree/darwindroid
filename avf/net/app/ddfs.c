/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddfs: see ddfs.h. The NFSv3 server that gives the macOS guest the tablet's shared storage at /Volumes/Tablet.
 *
 *   - Transport: TCP on 127.0.0.1 (an ephemeral port; the NAT maps the guest's 10.0.2.2:2049 to it), RPC record marking, one
 *     reader thread and WORKERS worker threads per connection, so the client's read-ahead and write-behind run in parallel. Replies
 *     go out in any order (the client matches them by xid). MOUNT v3 and NFS v3 share the port: mount_nfs -o port=2049,mountport=2049.
 *   - File handles: 16 bytes, a magic, a per-process boot number and a node number. Nodes are paths relative to the root, kept for the
 *     process's life (the VM lives as long as the app's process, the NAT's sessions come and go): the same path always has the same
 *     handle, a rename moves the node (and everything under it), a remove ends it (NFS3ERR_STALE afterwards). The root's handle never
 *     changes, so a mount survives everything but a reinstall. The node number is also the file id the client sees.
 *   - macOS's metadata files: names starting with "._" (AppleDouble: the extended attributes, which Android's storage does not keep)
 *     and .DS_Store live in a shadow tree (an app-private directory) at the same relative path instead of the tablet's storage, so
 *     the tablet's folders stay clean; directory listings of the tablet's folders leave such names out. A remove or rename of a
 *     directory takes its shadow along.
 *   - Attributes: what lstat says, with mode 0755/0644, the caller's own uid and gid (AUTH_SYS) as the owner, and the node number as
 *     the file id. Access checks are the storage's own: ACCESS grants everything, the system calls then succeed or fail. Mode and
 *     owner changes are accepted and ignored; size and times are applied.
 *   - Open files: a small cache of descriptors (FD_SLOTS), closed after FD_IDLE_MS without use, so a copy is one open and the media
 *     scanner (which runs on close on Android's storage) sees the file soon after the copy ends. WRITE is unstable unless asked
 *     otherwise; COMMIT syncs. The write verifier changes per process.
 *   - Directories: a listing is read once and kept DIR_KEEP_MS for the continuation calls (cookies are positions in it); any change
 *     through this server drops the kept listings. READDIRPLUS is supported (mount_nfs -o rdirplus). */
#define _GNU_SOURCE
#include "ddfs.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#define ATIM(s) ((s)->st_atimespec)
#define MTIM(s) ((s)->st_mtimespec)
#define CTIM(s) ((s)->st_ctimespec)
#define data_sync fsync
#define SEND_FLAGS 0
#else
#define ATIM(s) ((s)->st_atim)
#define MTIM(s) ((s)->st_mtim)
#define CTIM(s) ((s)->st_ctim)
#define data_sync fdatasync
#define SEND_FLAGS MSG_NOSIGNAL
#endif

enum { PROG_NFS = 100003, PROG_MOUNT = 100005 };
enum {
    NFS3_OK = 0, ERR_PERM = 1, ERR_NOENT = 2, ERR_IO = 5, ERR_NXIO = 6, ERR_ACCES = 13, ERR_EXIST = 17, ERR_XDEV = 18, ERR_NODEV = 19,
    ERR_NOTDIR = 20, ERR_ISDIR = 21, ERR_INVAL = 22, ERR_FBIG = 27, ERR_NOSPC = 28, ERR_ROFS = 30, ERR_MLINK = 31,
    ERR_NAMETOOLONG = 63, ERR_NOTEMPTY = 66, ERR_DQUOT = 69, ERR_STALE = 70, ERR_BADHANDLE = 10001, ERR_NOTSUPP = 10004,
    ERR_TOOSMALL = 10005, ERR_SERVERFAULT = 10006,
};
enum { NF3REG = 1, NF3DIR = 2, NF3LNK = 5 };
enum { ACCESS_READ = 1, ACCESS_LOOKUP = 2, ACCESS_MODIFY = 4, ACCESS_EXTEND = 8, ACCESS_DELETE = 16, ACCESS_EXECUTE = 32 };

#define MAX_RECORD (2u << 20)   /* a WRITE of IO_MAX and its arguments fits */
#define IO_MAX (1u << 20)       /* rtmax, wtmax */
#define IO_PREF (128u << 10)    /* rtpref, wtpref */
#define WORKERS 4
#define QUEUE_MAX 16
#define FD_SLOTS 32
#define FD_IDLE_MS 2000
#define DIR_SLOTS 4
#define DIR_KEEP_MS 10000
#define FH_SIZE 16
#define FH_MAGIC 0x55584631u    /* "UXF1" */
#define FSID 0x7461626cull
#define ROOT_ID 1
#define TOMB UINT64_MAX
#define LOG_BUDGET 40           /* error lines per minute */

struct node {
    char *rel;     /* NULL once removed */
};

static struct {
    pthread_mutex_t lock;   /* everything below but the descriptor and listing caches */
    bool started;
    char root[PATH_MAX], shadow[PATH_MAX];
    void (*log)(void *ctx, const char *line);
    void *ctx;
    uint16_t port;
    uint32_t boot;
    uint8_t verf[8];
    bool case_insensitive, allowed;
    char denied[160];
    struct node *nodes;     /* index: the node number; 0 unused, 1 the root */
    uint64_t n_nodes, cap_nodes;
    uint64_t *slots;        /* open addressing, relative path -> node number; 0 free, TOMB removed */
    size_t n_slots, used_slots;
    struct { uint64_t id; uint8_t verf[8]; } excl[16];   /* recent EXCLUSIVE creates, for a retransmitted one */
    unsigned excl_next;
    uint64_t calls, read_bytes, written_bytes, errors, mounts, connections, open_connections;
    unsigned log_budget;
    uint64_t log_period;
} F = {.lock = PTHREAD_MUTEX_INITIALIZER};

/* ---- small things ---- */

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void logf_(bool error, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void logf_(bool error, const char *fmt, ...) {
    if (!F.log) return;
    if (error) {
        pthread_mutex_lock(&F.lock);
        uint64_t now = now_ms();
        if (now - F.log_period > 60000) {
            F.log_period = now;
            F.log_budget = LOG_BUDGET;
        }
        bool ok = F.log_budget > 0;
        if (ok) F.log_budget--;
        pthread_mutex_unlock(&F.lock);
        if (!ok) return;
    }
    char line[768];
    int n = snprintf(line, sizeof line, "files: ");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    F.log(F.ctx, line);
}

static uint32_t nfs_error(int e) {
    switch (e) {
    case EPERM: return ERR_PERM;
    case ENOENT: return ERR_NOENT;
    case ENXIO: return ERR_NXIO;
    case EACCES: return ERR_ACCES;
    case EEXIST: return ERR_EXIST;
    case EXDEV: return ERR_XDEV;
    case ENODEV: return ERR_NODEV;
    case ENOTDIR: return ERR_NOTDIR;
    case EISDIR: return ERR_ISDIR;
    case EINVAL: return ERR_INVAL;
    case EFBIG: return ERR_FBIG;
    case ENOSPC: return ERR_NOSPC;
    case EROFS: return ERR_ROFS;
    case EMLINK: return ERR_MLINK;
    case ENAMETOOLONG: return ERR_NAMETOOLONG;
    case ENOTEMPTY: return ERR_NOTEMPTY;
    case EDQUOT: return ERR_DQUOT;
    case ESTALE: return ERR_STALE;
    case ENOTSUP: return ERR_NOTSUPP;
    default: return ERR_IO;
    }
}

/* A name of the shadow tree: macOS's per-file metadata. */
static bool hidden_name(const char *name) {
    return (name[0] == '.' && name[1] == '_') || !strcmp(name, ".DS_Store");
}

/* Whether any component of a relative path is a shadow name (then the whole path lives in the shadow tree). */
static bool rel_shadow(const char *rel) {
    for (const char *p = rel; *p;) {
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if ((n >= 2 && p[0] == '.' && p[1] == '_') || (n == 9 && !memcmp(p, ".DS_Store", 9))) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

static int join_path(char *out, size_t size, const char *base, const char *rel) {
    int n = rel[0] ? snprintf(out, size, "%s/%s", base, rel) : snprintf(out, size, "%s", base);
    return n < 0 || (size_t)n >= size ? -ENAMETOOLONG : 0;
}

static void mkdir_parents(const char *path, size_t keep) {   /* the directories above path, below its first keep bytes */
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + keep + 1; (s = strchr(s, '/')); s++) {
        *s = 0;
        mkdir(p, 0700);
        *s = '/';
    }
}

static void remove_tree(const char *path) {
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char c[PATH_MAX];
            if (snprintf(c, sizeof c, "%s/%s", path, e->d_name) >= (int)sizeof c) continue;
            struct stat st;
            if (!lstat(c, &st) && S_ISDIR(st.st_mode)) remove_tree(c);
            else unlink(c);
        }
        closedir(d);
    }
    rmdir(path);
}

/* ---- XDR ---- */

struct xr {
    const uint8_t *p;
    size_t n, i;
    bool bad;
};

static uint32_t g32(struct xr *r) {
    if (r->i + 4 > r->n) {
        r->bad = true;
        return 0;
    }
    const uint8_t *p = r->p + r->i;
    r->i += 4;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t g64(struct xr *r) {
    uint64_t h = g32(r);
    return h << 32 | g32(r);
}

static const uint8_t *gopaque(struct xr *r, uint32_t max, uint32_t *len) {
    uint32_t l = g32(r);
    size_t step = ((size_t)l + 3) & ~(size_t)3;
    if (r->bad || l > max || r->i + step > r->n) {
        r->bad = true;
        *len = 0;
        return NULL;
    }
    const uint8_t *p = r->p + r->i;
    r->i += step;
    *len = l;
    return p;
}

static void gskip(struct xr *r, size_t n) {
    if (r->i + n > r->n) r->bad = true;
    else r->i += n;
}

struct xw {
    uint8_t *p;
    size_t n, cap;
    bool oom;
};

static bool wroom(struct xw *w, size_t k) {
    if (w->n + k <= w->cap) return true;
    size_t c = w->cap ? w->cap : 1024;
    while (c < w->n + k) c *= 2;
    uint8_t *q = realloc(w->p, c);
    if (!q) {
        w->oom = true;
        return false;
    }
    w->p = q;
    w->cap = c;
    return true;
}

static void p32(struct xw *w, uint32_t v) {
    if (!wroom(w, 4)) return;
    uint8_t *p = w->p + w->n;
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
    w->n += 4;
}

static void p64(struct xw *w, uint64_t v) {
    p32(w, (uint32_t)(v >> 32));
    p32(w, (uint32_t)v);
}

static void popaque(struct xw *w, const void *d, uint32_t l) {
    p32(w, l);
    if (!wroom(w, (size_t)l + 3)) return;
    memcpy(w->p + w->n, d, l);
    w->n += l;
    while (w->n & 3) w->p[w->n++] = 0;
}

static void ptime(struct xw *w, struct timespec t) {
    p32(w, (uint32_t)t.tv_sec);
    p32(w, (uint32_t)t.tv_nsec);
}

/* ---- nodes ---- */

static uint64_t hash_rel(const char *rel) {
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)rel; *p; p++) h = (h ^ *p) * 1099511628211ull;
    return h;
}

static size_t slot_of(const char *rel) {   /* F.lock held: the slot holding rel, or the free slot to put it in */
    size_t mask = F.n_slots - 1, i = (size_t)hash_rel(rel) & mask, free_slot = SIZE_MAX;
    for (;;) {
        uint64_t v = F.slots[i];
        if (!v) return free_slot != SIZE_MAX ? free_slot : i;
        if (v == TOMB) {
            if (free_slot == SIZE_MAX) free_slot = i;
        } else if (!strcmp(F.nodes[v].rel, rel)) {
            return i;
        }
        i = (i + 1) & mask;
    }
}

static bool rehash(size_t size) {
    uint64_t *s = calloc(size, sizeof *s);
    if (!s) return false;
    free(F.slots);
    F.slots = s;
    F.n_slots = size;
    F.used_slots = 0;
    for (uint64_t id = 1; id < F.n_nodes; id++) {
        if (!F.nodes[id].rel) continue;
        F.slots[slot_of(F.nodes[id].rel)] = id;
        F.used_slots++;
    }
    return true;
}

static uint64_t node_get(const char *rel) {   /* F.lock held: the node of a relative path, made if new; 0 when out of memory */
    if ((F.used_slots + 1) * 2 > F.n_slots && !rehash(F.n_slots ? F.n_slots * 2 : 4096)) return 0;
    size_t i = slot_of(rel);
    if (F.slots[i] && F.slots[i] != TOMB) return F.slots[i];
    if (F.n_nodes >= F.cap_nodes) {
        uint64_t cap = F.cap_nodes ? F.cap_nodes * 2 : 4096;
        struct node *n = realloc(F.nodes, cap * sizeof *n);
        if (!n) return 0;
        F.nodes = n;
        F.cap_nodes = cap;
    }
    char *copy = strdup(rel);
    if (!copy) return 0;
    uint64_t id = F.n_nodes++;
    F.nodes[id].rel = copy;
    if (!F.slots[i]) F.used_slots++;
    F.slots[i] = id;
    return id;
}

static void node_unmap(uint64_t id) {   /* F.lock held */
    size_t i = slot_of(F.nodes[id].rel);
    if (F.slots[i] == id) F.slots[i] = TOMB;
}

static bool under(const char *rel, const char *top) {   /* rel is top or inside it */
    size_t n = strlen(top);
    if (!n) return true;
    return !strncmp(rel, top, n) && (rel[n] == 0 || rel[n] == '/');
}

static void fd_drop(uint64_t id);
static void dir_forget(void);

/* A remove: the node at rel and, for a directory, everything under it end. */
static void nodes_remove(const char *rel, bool tree) {
    pthread_mutex_lock(&F.lock);
    if (!tree) {
        size_t i = F.n_slots ? slot_of(rel) : 0;
        uint64_t id = F.n_slots ? F.slots[i] : 0;
        if (id && id != TOMB && id != ROOT_ID) {
            F.slots[i] = TOMB;
            free(F.nodes[id].rel);
            F.nodes[id].rel = NULL;
            pthread_mutex_unlock(&F.lock);
            fd_drop(id);
            return;
        }
        pthread_mutex_unlock(&F.lock);
        return;
    }
    for (uint64_t id = 2; id < F.n_nodes; id++) {
        char *r = F.nodes[id].rel;
        if (!r || !under(r, rel)) continue;
        node_unmap(id);
        free(r);
        F.nodes[id].rel = NULL;
        pthread_mutex_unlock(&F.lock);
        fd_drop(id);
        pthread_mutex_lock(&F.lock);
    }
    pthread_mutex_unlock(&F.lock);
}

/* A rename: the nodes at from and under it move to to (whatever was at to has been removed). */
static void nodes_move(const char *from, const char *to) {
    size_t fl = strlen(from);
    pthread_mutex_lock(&F.lock);
    for (uint64_t id = 2; id < F.n_nodes; id++) {
        char *r = F.nodes[id].rel;
        if (!r || !under(r, from)) continue;
        size_t nl = strlen(to) + strlen(r + fl) + 1;
        char *n = malloc(nl);
        if (!n) continue;
        snprintf(n, nl, "%s%s", to, r + fl);
        node_unmap(id);
        free(r);
        F.nodes[id].rel = n;
        size_t i = slot_of(n);
        if (F.slots[i] && F.slots[i] != TOMB) {   /* a node of the old target that was not removed: it ends */
            uint64_t old = F.slots[i];
            free(F.nodes[old].rel);
            F.nodes[old].rel = NULL;
        } else if (!F.slots[i]) {
            F.used_slots++;
        }
        F.slots[i] = id;
    }
    pthread_mutex_unlock(&F.lock);
}

/* ---- objects: a node, its relative path and where it is ---- */

struct obj {
    uint64_t id;          /* 0: no node yet (a name not looked up) */
    bool shadow;
    char rel[PATH_MAX];
    char path[PATH_MAX];
};

static int obj_set(struct obj *o, const char *rel) {
    if (strlen(rel) >= sizeof o->rel) return ERR_NAMETOOLONG;
    snprintf(o->rel, sizeof o->rel, "%s", rel);
    o->shadow = rel_shadow(rel);
    return join_path(o->path, sizeof o->path, o->shadow ? F.shadow : F.root, rel) ? ERR_NAMETOOLONG : 0;
}

static uint32_t obj_fh(struct xr *r, struct obj *o) {
    o->id = 0;
    o->shadow = false;
    o->rel[0] = o->path[0] = 0;
    uint32_t len;
    const uint8_t *h = gopaque(r, 64, &len);
    if (r->bad) return ERR_BADHANDLE;
    if (len != FH_SIZE) return ERR_BADHANDLE;
    struct xr x = {h, len, 0, false};
    if (g32(&x) != FH_MAGIC) return ERR_BADHANDLE;
    uint32_t boot = g32(&x);
    uint64_t id = g64(&x);
    if (id != ROOT_ID && boot != F.boot) return ERR_STALE;
    pthread_mutex_lock(&F.lock);
    uint32_t e = id && id < F.n_nodes && F.nodes[id].rel ? (uint32_t)obj_set(o, F.nodes[id].rel) : ERR_STALE;
    pthread_mutex_unlock(&F.lock);
    if (e) o->path[0] = 0;
    else o->id = id;
    return e;
}

static uint64_t obj_id(struct obj *o) {
    if (!o->id) {
        pthread_mutex_lock(&F.lock);
        o->id = node_get(o->rel);
        pthread_mutex_unlock(&F.lock);
    }
    return o->id;
}

static uint32_t obj_child(const struct obj *d, const uint8_t *name, uint32_t len, struct obj *o) {
    char n[256];
    if (len == 0) return ERR_NOENT;
    if (len > 255) return ERR_NAMETOOLONG;
    memcpy(n, name, len);
    n[len] = 0;
    if (memchr(n, '/', len) || strlen(n) != len) return ERR_INVAL;
    if (!strcmp(n, ".")) {
        *o = *d;
        return 0;
    }
    char rel[PATH_MAX];
    if (!strcmp(n, "..")) {
        snprintf(rel, sizeof rel, "%s", d->rel);
        char *s = strrchr(rel, '/');
        if (s) *s = 0;
        else rel[0] = 0;
    } else if (snprintf(rel, sizeof rel, d->rel[0] ? "%s/%s" : "%s%s", d->rel, n) >= (int)sizeof rel) {
        return ERR_NAMETOOLONG;
    }
    o->id = 0;
    return (uint32_t)obj_set(o, rel);
}

static bool is_name(const struct obj *o, const char *name) {   /* the object's last component */
    const char *s = strrchr(o->rel, '/');
    return !strcmp(s ? s + 1 : o->rel, name);
}

/* ---- open descriptors ---- */

static struct {
    pthread_mutex_t lock;
    struct { uint64_t id; int fd; bool writable, drop; int users; uint64_t used; } s[FD_SLOTS];
} D = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void fd_init(void) {
    for (int i = 0; i < FD_SLOTS; i++) D.s[i].fd = -1;
}

/* A descriptor of node id (path) that can write if asked; *slot is for fd_put. A negative errno on failure. */
static int fd_get(uint64_t id, const char *path, bool write, int *slot) {
    pthread_mutex_lock(&D.lock);
    for (int i = 0; i < FD_SLOTS; i++) {
        if (D.s[i].fd >= 0 && D.s[i].id == id && !D.s[i].drop && (D.s[i].writable || !write)) {
            D.s[i].users++;
            D.s[i].used = now_ms();
            pthread_mutex_unlock(&D.lock);
            *slot = i;
            return D.s[i].fd;
        }
    }
    pthread_mutex_unlock(&D.lock);
    int fd = open(path, (write ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0) return -errno;
    pthread_mutex_lock(&D.lock);
    int best = -1;
    for (int i = 0; i < FD_SLOTS; i++) {
        if (D.s[i].users) continue;
        if (D.s[i].fd < 0) {
            best = i;
            break;
        }
        if (best < 0 || D.s[i].used < D.s[best].used) best = i;
    }
    if (best >= 0) {
        if (D.s[best].fd >= 0) close(D.s[best].fd);
        D.s[best].id = id;
        D.s[best].fd = fd;
        D.s[best].writable = write;
        D.s[best].drop = false;
        D.s[best].users = 1;
        D.s[best].used = now_ms();
    }
    pthread_mutex_unlock(&D.lock);
    *slot = best;
    return fd;
}

static void fd_put(int slot, int fd) {
    if (slot < 0) {
        close(fd);
        return;
    }
    pthread_mutex_lock(&D.lock);
    if (--D.s[slot].users == 0 && D.s[slot].drop) {
        close(D.s[slot].fd);
        D.s[slot].fd = -1;
    }
    pthread_mutex_unlock(&D.lock);
}

static void fd_drop(uint64_t id) {   /* the node ended: its descriptors close (when the calls using them are done) */
    pthread_mutex_lock(&D.lock);
    for (int i = 0; i < FD_SLOTS; i++) {
        if (D.s[i].fd < 0 || D.s[i].id != id) continue;
        if (D.s[i].users) {
            D.s[i].drop = true;
        } else {
            close(D.s[i].fd);
            D.s[i].fd = -1;
        }
    }
    pthread_mutex_unlock(&D.lock);
}

static unsigned fd_reap(void) {   /* closes the idle ones; returns how many stay open */
    unsigned open_ = 0;
    uint64_t now = now_ms();
    pthread_mutex_lock(&D.lock);
    for (int i = 0; i < FD_SLOTS; i++) {
        if (D.s[i].fd < 0) continue;
        if (!D.s[i].users && now - D.s[i].used >= FD_IDLE_MS) {
            close(D.s[i].fd);
            D.s[i].fd = -1;
        } else {
            open_++;
        }
    }
    pthread_mutex_unlock(&D.lock);
    return open_;
}

/* ---- directory listings ---- */

static struct {
    pthread_mutex_t lock;
    struct { uint64_t id, at; uint32_t n; char **names; } s[DIR_SLOTS];
} L = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void dir_free(int i) {
    for (uint32_t k = 0; k < L.s[i].n; k++) free(L.s[i].names[k]);
    free(L.s[i].names);
    L.s[i].names = NULL;
    L.s[i].n = 0;
    L.s[i].id = 0;
}

static void dir_forget(void) {
    pthread_mutex_lock(&L.lock);
    for (int i = 0; i < DIR_SLOTS; i++) dir_free(i);
    pthread_mutex_unlock(&L.lock);
}

/* L.lock held: the listing of directory o (fresh when asked), its slot, or a negative errno. */
static int dir_list(const struct obj *o, bool fresh) {
    uint64_t now = now_ms();
    int slot = -1;
    for (int i = 0; i < DIR_SLOTS; i++) {
        if (L.s[i].id == o->id && L.s[i].names) {
            if (!fresh && now - L.s[i].at < DIR_KEEP_MS) return i;
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        slot = 0;
        for (int i = 0; i < DIR_SLOTS; i++) {
            if (!L.s[i].names) {
                slot = i;
                break;
            }
            if (L.s[i].at < L.s[slot].at) slot = i;
        }
    }
    dir_free(slot);
    DIR *d = opendir(o->path);
    if (!d) return -errno;
    uint32_t n = 0, cap = 64;
    char **names = malloc(cap * sizeof *names);
    struct dirent *e;
    while (names && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!o->shadow && hidden_name(e->d_name)) continue;   /* the shadow tree has the ones this server shows */
        if (n == cap) {
            char **m = realloc(names, (cap *= 2) * sizeof *names);
            if (!m) break;
            names = m;
        }
        if (!(names[n] = strdup(e->d_name))) break;
        n++;
    }
    closedir(d);
    if (!names) return -ENOMEM;
    L.s[slot].id = o->id;
    L.s[slot].at = now;
    L.s[slot].n = n;
    L.s[slot].names = names;
    return slot;
}

/* ---- attributes ---- */

struct call {
    uint32_t uid, gid;
};

static void put_fattr(struct xw *w, const struct stat *st, uint64_t id, const struct call *c) {
    uint32_t type = S_ISDIR(st->st_mode) ? NF3DIR : S_ISLNK(st->st_mode) ? NF3LNK : NF3REG;
    p32(w, type);
    p32(w, type == NF3DIR ? 0755 : 0644);
    p32(w, type == NF3DIR ? 2 : 1);
    p32(w, c->uid);
    p32(w, c->gid);
    p64(w, (uint64_t)st->st_size);
    p64(w, (uint64_t)st->st_blocks * 512);
    p32(w, 0);
    p32(w, 0);
    p64(w, FSID);
    p64(w, id);
    ptime(w, ATIM(st));
    ptime(w, MTIM(st));
    ptime(w, CTIM(st));
}

static bool put_post(struct xw *w, struct obj *o, const struct call *c, struct stat *out) {   /* post_op_attr */
    struct stat st;
    if (lstat(o->path, &st) || !obj_id(o)) {
        p32(w, 0);
        return false;
    }
    p32(w, 1);
    put_fattr(w, &st, o->id, c);
    if (out) *out = st;
    return true;
}

static void put_wcc(struct xw *w, struct obj *o, const struct call *c) {   /* wcc_data without the "before" part */
    p32(w, 0);
    put_post(w, o, c, NULL);
}

static void put_fh(struct xw *w, uint64_t id) {
    p32(w, FH_SIZE);
    p32(w, FH_MAGIC);
    p32(w, id == ROOT_ID ? 0 : F.boot);
    p64(w, id);
}

struct sattr {
    bool size;
    uint64_t length;
    uint32_t atime, mtime;   /* 0 don't change, 1 the server's time, 2 the given time */
    struct timespec at, mt;
};

static void get_sattr(struct xr *r, struct sattr *s) {
    if (g32(r)) g32(r);   /* mode: kept as the storage has it */
    if (g32(r)) g32(r);   /* uid */
    if (g32(r)) g32(r);   /* gid */
    if ((s->size = g32(r) != 0)) s->length = g64(r);
    if ((s->atime = g32(r)) == 2) {
        s->at.tv_sec = g32(r);
        s->at.tv_nsec = g32(r);
    }
    if ((s->mtime = g32(r)) == 2) {
        s->mt.tv_sec = g32(r);
        s->mt.tv_nsec = g32(r);
    }
}

static int apply_sattr(const char *path, const struct sattr *s) {
    if (s->size && truncate(path, (off_t)s->length)) return errno;
    if (s->atime || s->mtime) {
        struct timespec ts[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
        if (s->atime == 1) ts[0].tv_nsec = UTIME_NOW;
        if (s->atime == 2) ts[0] = s->at;
        if (s->mtime == 1) ts[1].tv_nsec = UTIME_NOW;
        if (s->mtime == 2) ts[1] = s->mt;
        utimensat(AT_FDCWD, path, ts, 0);   /* the storage may refuse: not an error for the client */
    }
    return 0;
}

static uint32_t fail(int e, const char *what, const struct obj *o) {
    uint32_t s = nfs_error(e);
    pthread_mutex_lock(&F.lock);
    F.errors++;
    pthread_mutex_unlock(&F.lock);
    if (e != ENOENT && e != EEXIST && e != ENOTEMPTY)
        logf_(true, "%s /%s: %s", what, o ? o->rel : "", strerror(e));
    return s;
}

/* ---- NFS procedures: each writes its result (status first) ---- */

static void nfs_getattr(struct xr *r, struct xw *w, const struct call *c) {
    struct obj o;
    uint32_t e = obj_fh(r, &o);
    struct stat st;
    if (!e && lstat(o.path, &st)) e = errno == ENOENT ? ERR_STALE : fail(errno, "getattr", &o);
    p32(w, e);
    if (!e) put_fattr(w, &st, o.id, c);
}

static void nfs_setattr(struct xr *r, struct xw *w, const struct call *c) {
    struct obj o;
    struct sattr s = {0};
    uint32_t e = obj_fh(r, &o);
    get_sattr(r, &s);
    if (g32(r)) gskip(r, 8);   /* the ctime guard: not checked */
    if (r->bad) return;
    if (!e) {
        int err = apply_sattr(o.path, &s);
        if (err) e = fail(err, "setattr", &o);
    }
    p32(w, e);
    if (e == ERR_BADHANDLE || e == ERR_STALE) {
        p32(w, 0);
        p32(w, 0);
    } else {
        put_wcc(w, &o, c);
    }
}

static void nfs_lookup(struct xr *r, struct xw *w, const struct call *c) {
    struct obj d, o;
    uint32_t len;
    uint32_t e = obj_fh(r, &d);
    const uint8_t *name = gopaque(r, 1024, &len);
    if (r->bad) return;
    struct stat st;
    if (!e) e = obj_child(&d, name, len, &o);
    if (!e && lstat(o.path, &st)) e = errno == ENOENT ? ERR_NOENT : fail(errno, "lookup", &o);
    p32(w, e);
    if (!e) {
        put_fh(w, obj_id(&o));
        p32(w, 1);
        put_fattr(w, &st, o.id, c);
    }
    if (e == ERR_BADHANDLE || e == ERR_STALE) p32(w, 0);
    else put_post(w, &d, c, NULL);
}

static void nfs_access(struct xr *r, struct xw *w, const struct call *c) {
    struct obj o;
    uint32_t e = obj_fh(r, &o), want = g32(r);
    if (r->bad) return;
    struct stat st;
    if (!e && lstat(o.path, &st)) e = errno == ENOENT ? ERR_STALE : fail(errno, "access", &o);
    p32(w, e);
    if (e) {
        p32(w, 0);
        return;
    }
    p32(w, 1);
    put_fattr(w, &st, o.id, c);
    uint32_t allow = ACCESS_READ | ACCESS_MODIFY | ACCESS_EXTEND | ACCESS_DELETE;
    if (S_ISDIR(st.st_mode)) allow |= ACCESS_LOOKUP | ACCESS_EXECUTE;
    p32(w, want & allow);
}

static void nfs_read(struct xr *r, struct xw *w, const struct call *c) {
    struct obj o;
    uint32_t e = obj_fh(r, &o);
    uint64_t offset = g64(r);
    uint32_t count = g32(r);
    if (r->bad) return;
    if (count > IO_MAX) count = IO_MAX;
    int slot = -1, fd = -1;
    struct stat st;
    bool have = false;
    if (!e) {
        fd = fd_get(o.id, o.path, false, &slot);
        if (fd < 0) e = -fd == ENOENT ? ERR_STALE : fail(-fd, "read", &o);
    }
    if (!e && (have = !fstat(fd, &st)) && S_ISDIR(st.st_mode)) {
        fd_put(slot, fd);
        e = ERR_ISDIR;
    }
    p32(w, e);
    if (e) {
        p32(w, 0);
        return;
    }
    p32(w, have);
    if (have) put_fattr(w, &st, o.id, c);
    size_t at = w->n;
    p32(w, 0);   /* count, then eof and the data */
    p32(w, 0);
    p32(w, 0);
    size_t got = 0;
    if (wroom(w, (size_t)count + 3)) {
        while (got < count) {
            ssize_t k = pread(fd, w->p + w->n + got, count - got, (off_t)(offset + got));
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            got += (size_t)k;
        }
    }
    fd_put(slot, fd);
    bool eof = got < count || (have && offset + got >= (uint64_t)st.st_size);
    w->n += got;
    while (w->n & 3) w->p[w->n++] = 0;
    struct xw head = {w->p + at, 0, 12, false};
    p32(&head, (uint32_t)got);
    p32(&head, eof);
    p32(&head, (uint32_t)got);
    pthread_mutex_lock(&F.lock);
    F.read_bytes += got;
    pthread_mutex_unlock(&F.lock);
}

static void nfs_write(struct xr *r, struct xw *w, const struct call *c) {
    struct obj o;
    uint32_t e = obj_fh(r, &o);
    uint64_t offset = g64(r);
    g32(r);   /* count: the data's own length counts */
    uint32_t stable = g32(r), len;
    const uint8_t *data = gopaque(r, IO_MAX, &len);
    if (r->bad) return;
    int slot = -1, fd = -1;
    if (!e) {
        fd = fd_get(o.id, o.path, true, &slot);
        if (fd < 0) e = -fd == ENOENT ? ERR_STALE : fail(-fd, "write", &o);
    }
    size_t done = 0;
    if (!e) {
        while (done < len) {
            ssize_t k = pwrite(fd, data + done, len - done, (off_t)(offset + done));
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) {
                e = fail(k < 0 ? errno : ENOSPC, "write", &o);
                break;
            }
            done += (size_t)k;
        }
        if (!e && stable && data_sync(fd)) e = fail(errno, "write (sync)", &o);
        fd_put(slot, fd);
    }
    p32(w, e);
    put_wcc(w, &o, c);
    if (e) return;
    p32(w, len);
    p32(w, stable ? 2 : 0);
    if (wroom(w, 8)) {
        memcpy(w->p + w->n, F.verf, 8);
        w->n += 8;
    }
    pthread_mutex_lock(&F.lock);
    F.written_bytes += len;
    pthread_mutex_unlock(&F.lock);
}

/* CREATE and MKDIR answer the same way: post_op_fh3, post_op_attr, the directory's wcc_data. */
static void put_made(struct xw *w, uint32_t e, struct obj *o, struct obj *d, const struct call *c) {
    p32(w, e);
    if (!e) {
        p32(w, 1);
        put_fh(w, obj_id(o));
        put_post(w, o, c, NULL);
    }
    put_wcc(w, d, c);
}

static void nfs_create(struct xr *r, struct xw *w, const struct call *c) {
    struct obj d, o;
    uint32_t len;
    uint32_t e = obj_fh(r, &d);
    const uint8_t *name = gopaque(r, 1024, &len);
    uint32_t how = g32(r);
    struct sattr s = {0};
    uint8_t verf[8] = {0};
    if (how == 2) {
        const uint8_t *v = r->i + 8 <= r->n ? r->p + r->i : NULL;
        gskip(r, 8);
        if (v) memcpy(verf, v, 8);
    } else {
        get_sattr(r, &s);
    }
    if (r->bad) return;
    if (!e) e = obj_child(&d, name, len, &o);
    if (!e && (is_name(&o, ".") || is_name(&o, "..") || !strcmp(o.rel, d.rel))) e = ERR_EXIST;
    if (!e) {
        if (o.shadow) mkdir_parents(o.path, strlen(F.shadow));
        int fd = open(o.path, O_CREAT | O_WRONLY | O_CLOEXEC | (how ? O_EXCL : 0), 0644);
        int err = fd < 0 ? errno : 0;
        if (err == EEXIST && how == 2) {   /* a retransmission of a create that worked? */
            bool again = false;
            pthread_mutex_lock(&F.lock);
            uint64_t id = node_get(o.rel);
            for (unsigned i = 0; i < 16; i++) again |= F.excl[i].id == id && !memcmp(F.excl[i].verf, verf, 8);
            pthread_mutex_unlock(&F.lock);
            if (again) {
                fd = open(o.path, O_WRONLY | O_CLOEXEC);
                err = fd < 0 ? errno : 0;
            }
        }
        if (fd < 0) {
            e = fail(err, "create", &o);
        } else {
            close(fd);
            if (how != 2) apply_sattr(o.path, &s);
            if (how == 2) {
                pthread_mutex_lock(&F.lock);
                unsigned i = F.excl_next++ % 16;
                F.excl[i].id = node_get(o.rel);
                memcpy(F.excl[i].verf, verf, 8);
                pthread_mutex_unlock(&F.lock);
            }
            dir_forget();
        }
    }
    put_made(w, e, &o, &d, c);
}

static void nfs_mkdir(struct xr *r, struct xw *w, const struct call *c) {
    struct obj d, o;
    uint32_t len;
    uint32_t e = obj_fh(r, &d);
    const uint8_t *name = gopaque(r, 1024, &len);
    struct sattr s = {0};
    get_sattr(r, &s);
    if (r->bad) return;
    if (!e) e = obj_child(&d, name, len, &o);
    if (!e && (is_name(&o, ".") || is_name(&o, "..") || !strcmp(o.rel, d.rel))) e = ERR_EXIST;
    if (!e) {
        if (o.shadow) mkdir_parents(o.path, strlen(F.shadow));
        if (mkdir(o.path, 0775)) e = fail(errno, "mkdir", &o);
        else dir_forget();
    }
    put_made(w, e, &o, &d, c);
}

/* READLINK (no symbolic links here: INVAL), SYMLINK, MKNOD and LINK (NOTSUPP): the first handle's attributes or wcc_data. */
static void nfs_unsupported(struct xr *r, struct xw *w, const struct call *c, uint32_t proc) {
    struct obj o;
    obj_fh(r, &o);
    p32(w, proc == 5 ? ERR_INVAL : ERR_NOTSUPP);
    if (proc == 5 || proc == 15) put_post(w, &o, c, NULL);
    else put_wcc(w, &o, c);
    if (proc == 15) {
        p32(w, 0);
        p32(w, 0);
    }
}

/* The shadow tree's directory for a tablet directory, renamed or removed along with it. */
static void shadow_follow(const struct obj *from, const struct obj *to) {
    if (from->shadow) return;
    char a[PATH_MAX], b[PATH_MAX];
    if (join_path(a, sizeof a, F.shadow, from->rel)) return;
    struct stat st;
    if (lstat(a, &st) || !S_ISDIR(st.st_mode)) return;
    if (!to) {
        remove_tree(a);
        return;
    }
    if (to->shadow || join_path(b, sizeof b, F.shadow, to->rel)) return;
    mkdir_parents(b, strlen(F.shadow));
    remove_tree(b);
    rename(a, b);
}

static void nfs_remove(struct xr *r, struct xw *w, const struct call *c, bool dir) {
    struct obj d, o;
    uint32_t len;
    uint32_t e = obj_fh(r, &d);
    const uint8_t *name = gopaque(r, 1024, &len);
    if (r->bad) return;
    if (!e) e = obj_child(&d, name, len, &o);
    if (!e && (is_name(&o, ".") || is_name(&o, "..") || !o.rel[0])) e = ERR_INVAL;
    if (!e) {
        if (dir ? rmdir(o.path) : unlink(o.path)) {
            e = fail(errno, dir ? "rmdir" : "remove", &o);
        } else {
            nodes_remove(o.rel, dir);
            if (dir) shadow_follow(&o, NULL);
            dir_forget();
        }
    }
    p32(w, e);
    put_wcc(w, &d, c);
}

static void nfs_rename(struct xr *r, struct xw *w, const struct call *c) {
    struct obj fd_, td, fo, to;
    uint32_t fl, tl;
    uint32_t e = obj_fh(r, &fd_);
    const uint8_t *fname = gopaque(r, 1024, &fl);
    uint32_t e2 = obj_fh(r, &td);
    const uint8_t *tname = gopaque(r, 1024, &tl);
    if (r->bad) return;
    if (!e) e = e2;
    if (!e) e = obj_child(&fd_, fname, fl, &fo);
    if (!e) e = obj_child(&td, tname, tl, &to);
    if (!e && (!fo.rel[0] || !to.rel[0] || is_name(&fo, "..") || is_name(&to, ".."))) e = ERR_INVAL;
    if (!e && fo.shadow != to.shadow) e = ERR_XDEV;   /* between the tablet's storage and the shadow tree */
    if (!e && strcmp(fo.rel, to.rel) && under(to.rel, fo.rel)) e = ERR_INVAL;   /* into itself */
    if (!e && strcmp(fo.rel, to.rel)) {
        struct stat st;
        bool was_dir = !lstat(fo.path, &st) && S_ISDIR(st.st_mode);
        bool replaced = !lstat(to.path, &st);
        bool replaced_dir = replaced && S_ISDIR(st.st_mode);
        if (rename(fo.path, to.path)) {
            e = fail(errno, "rename", &fo);
        } else {
            if (replaced) nodes_remove(to.rel, replaced_dir);
            nodes_move(fo.rel, to.rel);
            if (was_dir) shadow_follow(&fo, &to);
            dir_forget();
        }
    }
    p32(w, e);
    put_wcc(w, &fd_, c);
    put_wcc(w, &td, c);
}

static void nfs_readdir(struct xr *r, struct xw *w, const struct call *c, bool plus) {
    size_t start = w->n;
    struct obj d;
    uint32_t e = obj_fh(r, &d);
    uint64_t cookie = g64(r);
    gskip(r, 8);   /* cookieverf: listings are kept by position */
    uint32_t dircount = g32(r), maxcount = plus ? g32(r) : dircount;
    if (r->bad) return;
    if (maxcount > IO_MAX) maxcount = IO_MAX;
    struct stat st;
    if (!e && lstat(d.path, &st)) e = errno == ENOENT ? ERR_STALE : fail(errno, "readdir", &d);
    if (!e && !S_ISDIR(st.st_mode)) e = ERR_NOTDIR;
    pthread_mutex_lock(&L.lock);
    int slot = -1;
    if (!e) {
        slot = dir_list(&d, cookie == 0);
        if (slot < 0) e = fail(-slot, "readdir", &d);
    }
    p32(w, e);
    if (e) {
        pthread_mutex_unlock(&L.lock);
        p32(w, 0);
        return;
    }
    p32(w, 1);
    put_fattr(w, &st, d.id, c);
    p64(w, 0);   /* cookieverf */
    size_t used = 4 + 88 + 8 + 8, dirused = 0;
    uint32_t n = L.s[slot].n, total = n + 2, first = (uint32_t)(cookie < total ? cookie : total), k = first;
    bool full = false;
    for (; k < total; k++) {
        struct obj o;
        const char *name = k == 0 ? "." : k == 1 ? ".." : L.s[slot].names[k - 2];
        size_t nl = strlen(name), pad = (nl + 3) & ~(size_t)3;
        size_t need = 4 + 8 + 4 + pad + 8, needplus = need + (plus ? 4 + 84 + 4 + 4 + FH_SIZE : 0);
        if (used + needplus > maxcount || (plus && dirused + need > dircount)) {
            full = true;
            break;
        }
        if (obj_child(&d, (const uint8_t *)name, (uint32_t)nl, &o)) continue;
        if (!obj_id(&o)) continue;
        p32(w, 1);
        p64(w, o.id);
        popaque(w, name, (uint32_t)nl);
        p64(w, k + 1);
        if (plus) {
            put_post(w, &o, c, NULL);
            p32(w, 1);
            put_fh(w, o.id);
        }
        used += needplus;
        dirused += need;
    }
    pthread_mutex_unlock(&L.lock);
    if (full && k == first) {   /* not even one entry fits */
        w->n = start;
        p32(w, ERR_TOOSMALL);
        p32(w, 0);
        return;
    }
    p32(w, 0);
    p32(w, !full);
}

static void nfs_fsstat(struct xr *r, struct xw *w, const struct call *c) {
    struct obj o;
    uint32_t e = obj_fh(r, &o);
    struct statvfs v;
    if (!e && statvfs(o.path, &v)) e = fail(errno, "fsstat", &o);
    p32(w, e);
    if (e) {
        p32(w, 0);
        return;
    }
    put_post(w, &o, c, NULL);
    uint64_t f = v.f_frsize ? v.f_frsize : v.f_bsize;
    p64(w, (uint64_t)v.f_blocks * f);
    p64(w, (uint64_t)v.f_bfree * f);
    p64(w, (uint64_t)v.f_bavail * f);
    p64(w, v.f_files);
    p64(w, v.f_ffree);
    p64(w, v.f_favail);
    p32(w, 0);
}

static void nfs_fsinfo(struct xr *r, struct xw *w, const struct call *c) {
    struct obj o;
    uint32_t e = obj_fh(r, &o);
    p32(w, e);
    if (e) {
        p32(w, 0);
        return;
    }
    put_post(w, &o, c, NULL);
    p32(w, IO_MAX);
    p32(w, IO_PREF);
    p32(w, 4096);
    p32(w, IO_MAX);
    p32(w, IO_PREF);
    p32(w, 4096);
    p32(w, 65536);
    p64(w, INT64_MAX);
    p32(w, 0);
    p32(w, 1);
    p32(w, 0x18);   /* FSF3_HOMOGENEOUS | FSF3_CANSETTIME: no links, no symbolic links */
}

static void nfs_pathconf(struct xr *r, struct xw *w, const struct call *c) {
    struct obj o;
    uint32_t e = obj_fh(r, &o);
    p32(w, e);
    if (e) {
        p32(w, 0);
        return;
    }
    put_post(w, &o, c, NULL);
    p32(w, 1);
    p32(w, 255);
    p32(w, 1);
    p32(w, 1);
    p32(w, F.case_insensitive);
    p32(w, 1);
}

static void nfs_commit(struct xr *r, struct xw *w, const struct call *c) {
    struct obj o;
    uint32_t e = obj_fh(r, &o);
    gskip(r, 12);   /* offset, count: the whole file */
    if (r->bad) return;
    if (!e) {
        int slot = -1, fd = fd_get(o.id, o.path, false, &slot);
        if (fd < 0) {
            e = -fd == ENOENT ? ERR_STALE : fail(-fd, "commit", &o);
        } else {
            if (fsync(fd)) e = fail(errno, "commit", &o);
            fd_put(slot, fd);
        }
    }
    p32(w, e);
    put_wcc(w, &o, c);
    if (!e && wroom(w, 8)) {
        memcpy(w->p + w->n, F.verf, 8);
        w->n += 8;
    }
}

/* ---- MOUNT ---- */

static void mount_mnt(struct xr *r, struct xw *w, const struct call *c) {
    uint32_t len;
    const uint8_t *path = gopaque(r, 1024, &len);
    if (r->bad) return;
    char raw[1025], rel[PATH_MAX] = "";
    memcpy(raw, path, len);
    raw[len] = 0;
    uint32_t e = 0;
    size_t n = 0;
    for (char *save = NULL, *t = strtok_r(raw, "/", &save); t && !e; t = strtok_r(NULL, "/", &save)) {
        if (!strcmp(t, ".")) continue;
        if (!strcmp(t, "..")) e = ERR_ACCES;
        else n += (size_t)snprintf(rel + n, sizeof rel - n, n ? "/%s" : "%s", t);
        if (n >= sizeof rel) e = ERR_NAMETOOLONG;
    }
    struct obj o;
    if (!e) e = (uint32_t)obj_set(&o, rel);
    static uint64_t refusal_logged;   /* the guest asks again every 30 s: one line in 10 minutes (under F.lock) */
    pthread_mutex_lock(&F.lock);
    bool allowed = F.allowed, say = !refusal_logged || now_ms() - refusal_logged >= 600000;
    if (!allowed && say) refusal_logged = now_ms();
    if (allowed) refusal_logged = 0;
    char why[sizeof F.denied];
    snprintf(why, sizeof why, "%s", F.denied);
    pthread_mutex_unlock(&F.lock);
    struct stat st;
    if (!e && !allowed) {
        e = ERR_ACCES;
        if (say) logf_(false, "mount of /%s refused: %s", rel, why);
    }
    if (!e && (lstat(o.path, &st) || !S_ISDIR(st.st_mode))) e = errno == ENOENT ? ERR_NOENT : ERR_NOTDIR;
    if (!e && access(o.path, R_OK | X_OK)) e = fail(errno, "mount", &o);
    if (!e && !obj_id(&o)) e = ERR_SERVERFAULT;
    p32(w, e);
    if (e) return;
    put_fh(w, o.id);
    p32(w, 1);
    p32(w, 1);   /* AUTH_SYS */
    pthread_mutex_lock(&F.lock);
    F.mounts++;
    pthread_mutex_unlock(&F.lock);
    logf_(false, "mounted /%s (uid %u)", rel, c->uid);
}

static void mount_export(struct xw *w) {
    p32(w, 1);
    popaque(w, "/", 1);
    p32(w, 0);   /* no groups: everyone */
    p32(w, 0);
}

/* ---- RPC ---- */

struct conn {
    int fd;
    pthread_mutex_t lock, write_lock;
    pthread_cond_t cond;
    struct { uint8_t *p; uint32_t n; } q[QUEUE_MAX];
    unsigned head, count;
    bool done;
};

static bool send_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        ssize_t k = send(fd, p, n, SEND_FLAGS);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        p += k;
        n -= (size_t)k;
    }
    return true;
}

static void handle(struct conn *cn, const uint8_t *msg, size_t len) {
    struct xr r = {msg, len, 0, false};
    uint32_t xid = g32(&r), type = g32(&r), rpcvers = g32(&r), prog = g32(&r), vers = g32(&r), proc = g32(&r);
    struct call c = {65534, 65534};
    uint32_t flavor = g32(&r), clen;
    const uint8_t *cred = gopaque(&r, 400, &clen);
    if (flavor == 1 && cred) {   /* AUTH_SYS: stamp, machine name, uid, gid, gids */
        struct xr a = {cred, clen, 0, false};
        g32(&a);
        uint32_t ml;
        gopaque(&a, 255, &ml);
        uint32_t uid = g32(&a), gid = g32(&a);
        if (!a.bad) c = (struct call){uid, gid};
    }
    g32(&r);
    gopaque(&r, 400, &clen);   /* the verifier */
    if (r.bad || type != 0) return;
    struct xw w = {0};
    p32(&w, 0);   /* the record mark */
    p32(&w, xid);
    p32(&w, 1);
    if (rpcvers != 2) {
        p32(&w, 1);   /* MSG_DENIED, RPC_MISMATCH 2..2 */
        p32(&w, 0);
        p32(&w, 2);
        p32(&w, 2);
    } else {
        p32(&w, 0);   /* MSG_ACCEPTED, AUTH_NONE verifier */
        p32(&w, 0);
        p32(&w, 0);
        size_t head = w.n;
        p32(&w, 0);   /* SUCCESS */
        bool known = true;
        if (prog == PROG_NFS && vers == 3) {
            switch (proc) {
            case 0: break;
            case 1: nfs_getattr(&r, &w, &c); break;
            case 2: nfs_setattr(&r, &w, &c); break;
            case 3: nfs_lookup(&r, &w, &c); break;
            case 4: nfs_access(&r, &w, &c); break;
            case 5: nfs_unsupported(&r, &w, &c, proc); break;   /* READLINK: there are no symbolic links */
            case 6: nfs_read(&r, &w, &c); break;
            case 7: nfs_write(&r, &w, &c); break;
            case 8: nfs_create(&r, &w, &c); break;
            case 9: nfs_mkdir(&r, &w, &c); break;
            case 10: nfs_unsupported(&r, &w, &c, proc); break;   /* SYMLINK */
            case 11: nfs_unsupported(&r, &w, &c, proc); break;   /* MKNOD */
            case 12: nfs_remove(&r, &w, &c, false); break;
            case 13: nfs_remove(&r, &w, &c, true); break;
            case 14: nfs_rename(&r, &w, &c); break;
            case 15: nfs_unsupported(&r, &w, &c, proc); break;   /* LINK */
            case 16: nfs_readdir(&r, &w, &c, false); break;
            case 17: nfs_readdir(&r, &w, &c, true); break;
            case 18: nfs_fsstat(&r, &w, &c); break;
            case 19: nfs_fsinfo(&r, &w, &c); break;
            case 20: nfs_pathconf(&r, &w, &c); break;
            case 21: nfs_commit(&r, &w, &c); break;
            default: known = false;
            }
            if (!known) {
                w.n = head;
                p32(&w, 3);   /* PROC_UNAVAIL */
            }
        } else if (prog == PROG_MOUNT && vers == 3) {
            switch (proc) {
            case 0: case 3: case 4: break;   /* NULL, UMNT, UMNTALL */
            case 1: mount_mnt(&r, &w, &c); break;
            case 2: p32(&w, 0); break;   /* DUMP: no list kept */
            case 5: mount_export(&w); break;
            default:
                w.n = head;
                p32(&w, 3);
            }
        } else if (prog == PROG_NFS || prog == PROG_MOUNT) {
            w.n = head;
            p32(&w, 2);   /* PROG_MISMATCH 3..3 */
            p32(&w, 3);
            p32(&w, 3);
        } else {
            w.n = head;
            p32(&w, 1);   /* PROG_UNAVAIL */
        }
        if (r.bad) {
            w.n = head;
            p32(&w, 4);   /* GARBAGE_ARGS */
        }
        pthread_mutex_lock(&F.lock);
        F.calls++;
        pthread_mutex_unlock(&F.lock);
    }
    if (!w.oom && w.n >= 8) {
        uint32_t mark = 0x80000000u | (uint32_t)(w.n - 4);
        w.p[0] = (uint8_t)(mark >> 24);
        w.p[1] = (uint8_t)(mark >> 16);
        w.p[2] = (uint8_t)(mark >> 8);
        w.p[3] = (uint8_t)mark;
        pthread_mutex_lock(&cn->write_lock);
        if (!send_all(cn->fd, w.p, w.n)) shutdown(cn->fd, SHUT_RDWR);
        pthread_mutex_unlock(&cn->write_lock);
    }
    free(w.p);
}

static void *worker(void *arg) {
    struct conn *cn = arg;
    for (;;) {
        pthread_mutex_lock(&cn->lock);
        while (!cn->count && !cn->done) pthread_cond_wait(&cn->cond, &cn->lock);
        if (!cn->count) {
            pthread_mutex_unlock(&cn->lock);
            return NULL;
        }
        uint8_t *p = cn->q[cn->head].p;
        uint32_t n = cn->q[cn->head].n;
        cn->head = (cn->head + 1) % QUEUE_MAX;
        cn->count--;
        pthread_cond_broadcast(&cn->cond);
        pthread_mutex_unlock(&cn->lock);
        handle(cn, p, n);
        free(p);
    }
}

static bool read_all(int fd, void *p, size_t n) {
    uint8_t *b = p;
    while (n) {
        ssize_t k = recv(fd, b, n, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        b += k;
        n -= (size_t)k;
    }
    return true;
}

static void *connection(void *arg) {
    struct conn *cn = arg;
    pthread_t workers[WORKERS];
    int started = 0;
    for (; started < WORKERS; started++)
        if (pthread_create(&workers[started], NULL, worker, cn)) break;
    const char *why = "closed";
    uint64_t opened = now_ms();
    uint8_t *rec = NULL;
    size_t n = 0;
    while (started) {
        uint8_t m[4];
        if (!read_all(cn->fd, m, 4)) break;
        uint32_t mark = (uint32_t)m[0] << 24 | (uint32_t)m[1] << 16 | (uint32_t)m[2] << 8 | m[3], frag = mark & 0x7fffffffu;
        if (n + frag > MAX_RECORD) {
            why = "a record over 2 MiB";
            break;
        }
        uint8_t *q = realloc(rec, n + frag + 1);
        if (!q) {
            why = "out of memory";
            break;
        }
        rec = q;
        if (!read_all(cn->fd, rec + n, frag)) break;
        n += frag;
        if (!(mark & 0x80000000u)) continue;
        pthread_mutex_lock(&cn->lock);
        while (cn->count == QUEUE_MAX) pthread_cond_wait(&cn->cond, &cn->lock);
        cn->q[(cn->head + cn->count) % QUEUE_MAX].p = rec;
        cn->q[(cn->head + cn->count) % QUEUE_MAX].n = (uint32_t)n;
        cn->count++;
        pthread_cond_broadcast(&cn->cond);
        pthread_mutex_unlock(&cn->lock);
        rec = NULL;
        n = 0;
    }
    free(rec);
    pthread_mutex_lock(&cn->lock);
    cn->done = true;
    pthread_cond_broadcast(&cn->cond);
    pthread_mutex_unlock(&cn->lock);
    for (int i = 0; i < started; i++) pthread_join(workers[i], NULL);
    close(cn->fd);
    pthread_mutex_destroy(&cn->lock);
    pthread_mutex_destroy(&cn->write_lock);
    pthread_cond_destroy(&cn->cond);
    free(cn);
    pthread_mutex_lock(&F.lock);
    F.open_connections--;
    uint64_t calls = F.calls, rd = F.read_bytes, wr = F.written_bytes;
    pthread_mutex_unlock(&F.lock);
    /* (not the short ones: the guest's port probes and the mounts it retries while the app has no access) */
    if (strcmp(why, "closed") || now_ms() - opened >= 10000)
        logf_(false, "a connection %s (in all: %llu calls, %.1f MB read, %.1f MB written)", why, (unsigned long long)calls, rd / 1e6,
              wr / 1e6);
    return NULL;
}

static void *accept_loop(void *arg) {
    int lfd = (int)(intptr_t)arg;
    for (;;) {
        struct pollfd p = {.fd = lfd, .events = POLLIN};
        int k = poll(&p, 1, 1000);
        fd_reap();
        if (k <= 0) continue;
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) continue;
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        struct conn *cn = calloc(1, sizeof *cn);
        if (!cn) {
            close(fd);
            continue;
        }
        cn->fd = fd;
        pthread_mutex_init(&cn->lock, NULL);
        pthread_mutex_init(&cn->write_lock, NULL);
        pthread_cond_init(&cn->cond, NULL);
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_mutex_lock(&F.lock);
        F.connections++;
        F.open_connections++;
        pthread_mutex_unlock(&F.lock);
        if (pthread_create(&t, &at, connection, cn)) {
            pthread_mutex_lock(&F.lock);
            F.open_connections--;
            pthread_mutex_unlock(&F.lock);
            close(fd);
            free(cn);
        }
        pthread_attr_destroy(&at);
    }
    return NULL;
}

/* ---- the interface ---- */

static bool detect_case_insensitive(void) {   /* the same entry under its name in upper case */
    DIR *d = opendir(F.root);
    if (!d) return false;
    bool result = false;
    struct dirent *e;
    while ((e = readdir(d))) {
        char up[256], a[PATH_MAX], b[PATH_MAX];
        size_t n = strlen(e->d_name);
        bool changes = false;
        for (size_t i = 0; i <= n; i++) {
            char ch = e->d_name[i];
            up[i] = ch >= 'a' && ch <= 'z' ? (char)(ch - 32) : ch;
            changes |= up[i] != ch;
        }
        if (!changes || n >= sizeof up) continue;
        struct stat s1, s2;
        if (join_path(a, sizeof a, F.root, e->d_name) || join_path(b, sizeof b, F.root, up)) continue;
        if (lstat(a, &s1)) continue;
        result = !lstat(b, &s2) && s1.st_ino == s2.st_ino;
        break;
    }
    closedir(d);
    return result;
}

uint16_t ddfs_start(const struct ddfs_config *cfg) {
    pthread_mutex_lock(&F.lock);
    if (F.started) {
        uint16_t port = F.port;
        pthread_mutex_unlock(&F.lock);
        return port;
    }
    F.started = true;
    F.log = cfg->log;
    F.ctx = cfg->ctx;
    F.allowed = true;
    snprintf(F.root, sizeof F.root, "%s", cfg->root);
    snprintf(F.shadow, sizeof F.shadow, "%s", cfg->shadow);
    for (size_t n = strlen(F.root); n > 1 && F.root[n - 1] == '/'; n--) F.root[n - 1] = 0;
    for (size_t n = strlen(F.shadow); n > 1 && F.shadow[n - 1] == '/'; n--) F.shadow[n - 1] = 0;
    mkdir_parents(F.shadow, 0);
    mkdir(F.shadow, 0700);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    F.boot = ((uint32_t)tv.tv_sec ^ (uint32_t)tv.tv_usec << 12 ^ (uint32_t)getpid() << 20) | 1;
    for (int i = 0; i < 8; i++) F.verf[i] = (uint8_t)(F.boot >> (i % 4 * 8) ^ (uint32_t)tv.tv_usec >> i);
    F.n_nodes = 1;
    fd_init();
    bool ok = node_get("") == ROOT_ID;
    pthread_mutex_unlock(&F.lock);
    F.case_insensitive = detect_case_insensitive();

    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
#ifdef __APPLE__
    sa.sin_len = sizeof sa;
#endif
    socklen_t sl = sizeof sa;
    int fd = ok ? socket(AF_INET, SOCK_STREAM, 0) : -1;
    pthread_t t;
    if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof sa) || listen(fd, 8) || getsockname(fd, (struct sockaddr *)&sa, &sl) ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) || pthread_create(&t, NULL, accept_loop, (void *)(intptr_t)fd)) {
        logf_(false, "cannot start: %s", strerror(errno));
        if (fd >= 0) close(fd);
        return 0;
    }
    pthread_detach(t);
    pthread_mutex_lock(&F.lock);
    F.port = sa.sin_port;
    pthread_mutex_unlock(&F.lock);
    logf_(false, "NFSv3 server for %s on 127.0.0.1:%u (the guest's 10.0.2.2:2049), %s names, macOS metadata in %s", F.root,
          ntohs(sa.sin_port), F.case_insensitive ? "case-insensitive" : "case-sensitive", F.shadow);
    return sa.sin_port;
}

uint16_t ddfs_port(void) {
    pthread_mutex_lock(&F.lock);
    uint16_t p = F.port;
    pthread_mutex_unlock(&F.lock);
    return p;
}

void ddfs_allow(int allowed, const char *why) {
    pthread_mutex_lock(&F.lock);
    bool changed = F.allowed != (allowed != 0);
    F.allowed = allowed != 0;
    snprintf(F.denied, sizeof F.denied, "%s", why ? why : "");
    bool started = F.started;
    pthread_mutex_unlock(&F.lock);
    if (changed && started) logf_(false, "%s", allowed ? "access to the storage: granted" : why ? why : "access refused");
}

int ddfs_path(const char *relative, char *out, size_t size) {
    while (*relative == '/') relative++;
    if (!*relative) return -EINVAL;
    for (const char *p = relative; *p;) {   /* no "." or ".." components */
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if ((n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) return -EINVAL;
        if (!e) break;
        p = e + 1;
    }
    pthread_mutex_lock(&F.lock);
    bool ok = F.started && F.allowed;
    pthread_mutex_unlock(&F.lock);
    if (!ok) return -EACCES;
    if (rel_shadow(relative)) return -ENOENT;
    if (join_path(out, size, F.root, relative)) return -ENAMETOOLONG;
    struct stat st;
    if (stat(out, &st)) return -errno;
    return S_ISREG(st.st_mode) ? 0 : -EISDIR;
}

void ddfs_stats(char *line, size_t size) {
    unsigned open_ = fd_reap();
    pthread_mutex_lock(&F.lock);
    uint64_t live = 0;
    for (uint64_t id = 1; id < F.n_nodes; id++) live += F.nodes[id].rel != NULL;
    if (!F.started)
        snprintf(line, size, "files: off");
    else
        snprintf(line, size, "files: %s, %llu mounts, %llu connections (%llu open), %llu calls, %.1f MB read, %.1f MB written, "
                             "%llu errors, %llu handles, %u files open",
                 F.allowed ? "serving" : "no access", (unsigned long long)F.mounts, (unsigned long long)F.connections,
                 (unsigned long long)F.open_connections, (unsigned long long)F.calls, F.read_bytes / 1e6, F.written_bytes / 1e6,
                 (unsigned long long)F.errors, (unsigned long long)live, open_);
    pthread_mutex_unlock(&F.lock);
}
