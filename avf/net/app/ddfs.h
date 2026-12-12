/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddfs: the tablet's shared storage for the macOS guest (avf/docs/reports/tablet-files.md). An NFSv3 server (RFC 1813: NFS version 3
 * and MOUNT version 3, over TCP with record marking, AUTH_SYS) on this host's 127.0.0.1; the NAT (ddnet.c) puts it at the guest's
 * 10.0.2.2:2049 (UN_FILES_PORT), and the guest mounts it at /Volumes/Tablet. Portable C, so the desktop tests mount it with the Mac's
 * own NFS client. */
#ifndef DDFS_H
#define DDFS_H

#include <stddef.h>
#include <stdint.h>

struct ddfs_config {
    const char *root;     /* the exported directory: the app's /storage/emulated/0 */
    const char *shadow;   /* where macOS's ._* (AppleDouble) and .DS_Store files go instead of root: an app-private directory */
    void (*log)(void *ctx, const char *line);
    void *ctx;
};

/* Starts the server once per process (it keeps its file handles for the process's life, across the NAT's sessions); later calls
 * only return its port. The port is in network order, 0 when the server could not start. */
uint16_t ddfs_start(const struct ddfs_config *config);
uint16_t ddfs_port(void);

/* Whether the app may use the storage now (Android: All files access). While not, MOUNT answers "access denied" and why is logged. */
void ddfs_allow(int allowed, const char *why);

/* A path relative to the exported root ("Download/a.pdf"), checked (no "..", inside the root, exists): its absolute path in out.
 * Returns 0 or a negative errno. */
int ddfs_path(const char *relative, char *out, size_t size);

/* One line of counters for the statistics. */
void ddfs_stats(char *line, size_t size);

#endif
