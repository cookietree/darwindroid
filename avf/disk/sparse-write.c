// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// sparse-write FILE: copy standard input to a new FILE, leaving each all-zero 64 KiB block as a hole, then set FILE's size and
// sync it. Android's toybox dd lists conv=sparse in its help but rejects it ("bad conv=sparse"), and the macOS disk is a 48 GiB
// file of which about 20 GiB holds data; written densely it would take all 48 GiB of /data.
// sparse-write -p FILE: apply a patch (avf/disk/make-avf-patch.py: "AVFPATCH", the size, then offset/length/bytes records up to one
// of length 0) from standard input to the existing FILE. Static aarch64 build for the device (avf/vm/run.sh disk and patch):
//
//   aarch64-linux-gnu-gcc -static -O2 -o sparse-write sparse-write.c
//   gzip -dc macos.img.gz | ./sparse-write macos.img.new
//   gzip -dc stage.patch.gz | ./sparse-write -p macos.img.new
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { BLOCK = 1 << 16 };
static unsigned char buffer[BLOCK];
static const unsigned char zero[BLOCK];

// Exactly LENGTH bytes from standard input, or -1 (error or early end).
static int take(void *into, size_t length)
{
  for (size_t have = 0; have < length;) {
    ssize_t got = read(0, (unsigned char *)into + have, length - have);
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) return -1;
    have += (size_t)got;
  }
  return 0;
}

static int put(int fd, const unsigned char *data, size_t length, off_t at)
{
  for (size_t done = 0; done < length;) {
    ssize_t put = pwrite(fd, data + done, length - done, at + (off_t)done);
    if (put < 0 && errno == EINTR) continue;
    if (put <= 0) return -1;
    done += (size_t)put;
  }
  return 0;
}

static int patch(const char *path)
{
  int fd = open(path, O_WRONLY);
  if (fd < 0) { perror(path); return 1; }
  unsigned char header[16], record[12];
  uint64_t size, offset, records = 0, bytes = 0;
  uint32_t length;
  if (take(header, sizeof header) || memcmp(header, "AVFPATCH", 8)) { fprintf(stderr, "not an AVFPATCH stream\n"); return 1; }
  memcpy(&size, header + 8, 8);
  for (;;) {
    if (take(record, sizeof record)) { fprintf(stderr, "patch ends early\n"); return 1; }
    memcpy(&offset, record, 8);
    memcpy(&length, record + 8, 4);
    if (!length) break;
    if (offset + length > size) { fprintf(stderr, "record past the end\n"); return 1; }
    for (uint32_t done = 0; done < length;) {
      size_t part = length - done < BLOCK ? length - done : BLOCK;
      if (take(buffer, part)) { fprintf(stderr, "patch ends early\n"); return 1; }
      if (put(fd, buffer, part, (off_t)(offset + done))) { perror("write"); return 1; }
      done += (uint32_t)part;
    }
    records++;
    bytes += length;
  }
  if (ftruncate(fd, (off_t)size) || fsync(fd) || close(fd)) { perror(path); return 1; }
  printf("%s: %llu records, %llu bytes patched\n", path, (unsigned long long)records, (unsigned long long)bytes);
  return 0;
}

int main(int argc, char **argv)
{
  if (argc == 3 && !strcmp(argv[1], "-p")) return patch(argv[2]);
  if (argc != 2) {
    fprintf(stderr, "usage: %s FILE < data\n       %s -p FILE < patch\n", argv[0], argv[0]);
    return 2;
  }
  int fd = open(argv[1], O_WRONLY | O_CREAT | O_EXCL, 0666);
  if (fd < 0) {
    perror(argv[1]);
    return 1;
  }
  off_t at = 0, written = 0;
  for (;;) {
    size_t have = 0;
    while (have < BLOCK) {   // a full block from the pipe, however the reads come
      ssize_t got = read(0, buffer + have, BLOCK - have);
      if (got < 0 && errno == EINTR) continue;
      if (got < 0) { perror("read"); return 1; }
      if (got == 0) break;
      have += (size_t)got;
    }
    if (!have) break;
    if (memcmp(buffer, zero, have)) {
      if (put(fd, buffer, have, at)) { perror("write"); return 1; }
      written += (off_t)have;
    }
    at += (off_t)have;
    if (have < BLOCK) break;
  }
  if (ftruncate(fd, at) || fsync(fd) || close(fd)) {
    perror(argv[1]);
    return 1;
  }
  printf("%s: %lld bytes, %lld written\n", argv[1], (long long)at, (long long)written);
  return 0;
}
