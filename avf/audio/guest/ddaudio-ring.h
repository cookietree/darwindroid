/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddaudio-ring.h: a single-producer single-consumer byte ring without locks, for the HAL plug-in (DarwinDroidAudio.c). The producer is the
 * HAL's real-time IO thread, which must not block: it writes whole wire records (header and samples) or nothing, and publishes each
 * with one release store. The consumer is the plug-in's sender thread, which sends the bytes as they lie (two segments when they
 * wrap) and so keeps the record stream intact however the socket splits it. Only the consumer may discard (ux_ring_discard), by
 * moving its own index.
 *
 * Positions count bytes from the start and never wrap (64 bits); the offset into the buffer is position & mask. */
#ifndef DDAUDIO_RING_H
#define DDAUDIO_RING_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct ux_ring {
    _Atomic uint64_t head;       /* written by the producer: bytes published */
    _Atomic uint64_t tail;       /* written by the consumer: bytes consumed */
    uint64_t size, mask;         /* size: a power of two */
    uint8_t *data;
};

/* size must be a power of two; data has size bytes. */
static inline void ux_ring_init(struct ux_ring *r, uint8_t *data, uint64_t size) {
    atomic_init(&r->head, 0);
    atomic_init(&r->tail, 0);
    r->size = size;
    r->mask = size - 1;
    r->data = data;
}

/* ---- producer ---- */

/* A reservation of `need` bytes: false when they do not fit (the caller drops its record). *w is the write cursor for ux_ring_put. */
static inline bool ux_ring_reserve(struct ux_ring *r, uint64_t need, uint64_t *w) {
    uint64_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    if (need > r->size - (head - tail)) return false;
    *w = head;
    return true;
}

/* Copies len bytes at the cursor (inside a reservation), wrapping at the end of the buffer. */
static inline void ux_ring_put(struct ux_ring *r, uint64_t *w, const void *src, uint64_t len) {
    uint64_t at = *w & r->mask, first = r->size - at;
    if (first > len) first = len;
    memcpy(r->data + at, src, (size_t)first);
    memcpy(r->data, (const uint8_t *)src + first, (size_t)(len - first));
    *w += len;
}

/* Publishes everything put since the reservation. */
static inline void ux_ring_commit(struct ux_ring *r, uint64_t w) {
    atomic_store_explicit(&r->head, w, memory_order_release);
}

/* ---- consumer ---- */

/* The readable bytes as up to two segments (the second when they wrap); returns their total. */
static inline uint64_t ux_ring_peek(struct ux_ring *r, const uint8_t **p1, uint64_t *n1, const uint8_t **p2, uint64_t *n2) {
    uint64_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    uint64_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    uint64_t n = head - tail, at = tail & r->mask, first = r->size - at;
    if (first > n) first = n;
    *p1 = r->data + at;
    *n1 = first;
    *p2 = r->data;
    *n2 = n - first;
    return n;
}

static inline void ux_ring_consume(struct ux_ring *r, uint64_t n) {
    uint64_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    atomic_store_explicit(&r->tail, tail + n, memory_order_release);
}

/* Drops everything published so far (a new session must not start with an old one's sound). */
static inline void ux_ring_discard(struct ux_ring *r) {
    atomic_store_explicit(&r->tail, atomic_load_explicit(&r->head, memory_order_acquire), memory_order_release);
}

#endif
