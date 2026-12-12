/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddaudio-mic.h: the buffer between the tablet's microphone and the HAL's input IO, for the plug-in (DarwinDroidAudio.c). The app records at
 * the tablet's capture clock and its records arrive in bursts; the HAL reads at the guest's sample clock, on a real-time thread that
 * must not block. So: a single-producer single-consumer ring of mono float frames without locks, read through a resampler that
 * follows the fill level.
 *
 * - The producer (the plug-in's reader thread) puts whole records, or counts them as overflowed when the ring is full. A record that
 *   starts later than the last one ended (the app lost frames) is preceded by as much silence, up to 100 ms, so time is kept.
 * - The consumer (the IO thread) waits until `target` frames are there, then reads at the ratio 1 + (smoothed fill - target) / 480000,
 *   at most +-0.5%, with cubic interpolation: 1 ms above the target is 100 ppm faster, a loop of about 10 s, as the app's playback
 *   buffer does the other way (AudioPeer.Jitter). Above target + 100 ms it drops the oldest frames down to the target (overrun); when
 *   the ring runs dry it gives silence and waits for the target again (underrun).
 * - The target adapts: +20 ms at each underrun, up to 200 ms; -10 ms after 60 s without one, down to the one asked for.
 * - ux_mic_restart (any thread) makes the consumer start over at its next pull, dropping what is there: input IO started.
 *
 * Positions count frames from the start and never wrap (64 bits). Counters are relaxed atomics, for the status line. */
#ifndef DDAUDIO_MIC_H
#define DDAUDIO_MIC_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define UX_MIC_RATIO_DIVISOR 480000.0
#define UX_MIC_RATIO_LIMIT 0.005

struct ux_mic {
    _Atomic uint64_t written;       /* by the producer: frames published */
    _Atomic uint64_t read;          /* by the consumer: frames consumed */
    _Atomic uint32_t epoch;         /* +1 to start over */
    float *data;
    uint64_t size, mask;            /* frames; size is a power of two */
    uint32_t rate, base, max_target, excess, max_gap, raise, lower;
    /* the consumer's */
    uint32_t seen_epoch, target;
    bool flowing;
    double fraction, smoothed, ratio;
    float previous;                 /* the frame before `read` */
    uint64_t calm;                  /* frames given since the last underrun or change of the target */
    /* the producer's */
    uint64_t expected;
    bool have_expected;
    /* counters */
    _Atomic uint64_t frames_in, frames_out, silent_out, underruns, dropped, overflowed, gap_frames, jumps, raises, lowers;
    _Atomic uint32_t target_now;
    _Atomic int32_t ratio_ppm;
};

/* data has size frames, size a power of two of at least target's maximum (200 ms) + 100 ms + the largest record. */
static inline void ux_mic_init(struct ux_mic *m, float *data, uint64_t size, uint32_t rate, uint32_t target) {
    memset(m, 0, sizeof *m);
    m->data = data;
    m->size = size;
    m->mask = size - 1;
    m->rate = rate;
    m->base = target < 64 ? 64 : target;
    m->max_target = rate / 5 > m->base ? rate / 5 : m->base;
    m->excess = rate / 10;
    m->max_gap = rate / 10;
    m->raise = rate / 50;
    m->lower = rate / 100;
    m->target = m->base;
    m->smoothed = m->base;
    m->ratio = 1;
    atomic_init(&m->target_now, m->base);
}

static inline void ux_mic_restart(struct ux_mic *m) {
    atomic_fetch_add_explicit(&m->epoch, 1, memory_order_release);
}

static inline uint64_t ux_mic_fill(struct ux_mic *m) {
    uint64_t read = atomic_load_explicit(&m->read, memory_order_acquire);
    uint64_t written = atomic_load_explicit(&m->written, memory_order_acquire);
    return written > read ? written - read : 0;
}

/* ---- producer ---- */

/* The app opened its microphone anew: its positions start again from 0. */
static inline void ux_mic_new_capture(struct ux_mic *m) {
    m->have_expected = false;
}

/* One record of `frames` frames that the app captured at `position`. */
static inline void ux_mic_put(struct ux_mic *m, uint64_t position, const float *samples, uint32_t frames) {
    uint64_t written = atomic_load_explicit(&m->written, memory_order_relaxed);
    uint64_t read = atomic_load_explicit(&m->read, memory_order_acquire);
    uint64_t room = m->size - (written - read), gap = 0;
    if (m->have_expected && position != m->expected) {
        if (position > m->expected && position - m->expected <= m->max_gap) {
            gap = position - m->expected;
        } else {
            atomic_fetch_add_explicit(&m->jumps, 1, memory_order_relaxed);
        }
    }
    m->expected = position + frames;
    m->have_expected = true;
    if (gap + frames > room) {
        atomic_fetch_add_explicit(&m->overflowed, frames, memory_order_relaxed);
        return;
    }
    for (uint64_t i = 0; i < gap; i++) m->data[(written + i) & m->mask] = 0.0f;
    written += gap;
    uint64_t at = written & m->mask, first = m->size - at;
    if (first > frames) first = frames;
    memcpy(m->data + at, samples, (size_t)first * sizeof(float));
    memcpy(m->data, samples + first, (size_t)(frames - first) * sizeof(float));
    atomic_store_explicit(&m->written, written + frames, memory_order_release);
    if (gap) atomic_fetch_add_explicit(&m->gap_frames, gap, memory_order_relaxed);
    atomic_fetch_add_explicit(&m->frames_in, frames, memory_order_relaxed);
}

/* ---- consumer ---- */

/* Fills out with `frames` frames: the microphone, or silence while waiting for the target. Returns the frames of sound in it. */
static inline uint32_t ux_mic_pull(struct ux_mic *m, float *out, uint32_t frames) {
    uint64_t written = atomic_load_explicit(&m->written, memory_order_acquire);
    uint64_t read = atomic_load_explicit(&m->read, memory_order_relaxed);
    uint32_t epoch = atomic_load_explicit(&m->epoch, memory_order_acquire), made = 0;
    if (epoch != m->seen_epoch) {
        m->seen_epoch = epoch;
        read = written;
        m->flowing = false;
        m->fraction = 0;
        m->previous = 0;
    }
    if (!m->flowing && written - read >= m->target) {
        m->flowing = true;
        m->smoothed = m->target;
    }
    if (m->flowing) {
        uint64_t fill = written - read;
        if (fill > (uint64_t)m->target + m->excess) {   /* far behind: catch up at once rather than over seconds */
            uint64_t skip = fill - m->target;
            m->previous = m->data[(read + skip - 1) & m->mask];
            read += skip;
            fill = m->target;
            m->fraction = 0;
            m->smoothed = m->target;
            atomic_fetch_add_explicit(&m->dropped, skip, memory_order_relaxed);
        }
        double alpha = frames / (0.5 * m->rate);
        m->smoothed += ((double)fill - m->smoothed) * (alpha > 1 ? 1 : alpha);
        double ratio = 1 + (m->smoothed - m->target) / UX_MIC_RATIO_DIVISOR;
        m->ratio = ratio < 1 - UX_MIC_RATIO_LIMIT ? 1 - UX_MIC_RATIO_LIMIT : ratio > 1 + UX_MIC_RATIO_LIMIT ? 1 + UX_MIC_RATIO_LIMIT : ratio;
        while (made < frames) {
            if (written - read < 3) {   /* p1 and p2 must be there */
                m->flowing = false;
                m->calm = 0;
                atomic_fetch_add_explicit(&m->underruns, 1, memory_order_relaxed);
                if (m->target < m->max_target) {
                    m->target = m->target + m->raise > m->max_target ? m->max_target : m->target + m->raise;
                    atomic_fetch_add_explicit(&m->raises, 1, memory_order_relaxed);
                }
                break;
            }
            float f = (float)m->fraction, pm1 = m->previous, p0 = m->data[read & m->mask], p1 = m->data[(read + 1) & m->mask],
                  p2 = m->data[(read + 2) & m->mask];
            /* Catmull-Rom between p0 and p1. */
            out[made++] = p0 + 0.5f * f * (p1 - pm1 + f * (2 * pm1 - 5 * p0 + 4 * p1 - p2 + f * (3 * (p0 - p1) + p2 - pm1)));
            m->fraction += m->ratio;
            while (m->fraction >= 1) {
                m->fraction -= 1;
                m->previous = m->data[read & m->mask];
                read++;
            }
        }
        m->calm += made;
        if (m->calm >= 60ull * m->rate && m->target > m->base) {
            m->target = m->target > m->base + m->lower ? m->target - m->lower : m->base;
            m->calm = 0;
            atomic_fetch_add_explicit(&m->lowers, 1, memory_order_relaxed);
        }
    }
    if (made < frames) memset(out + made, 0, (size_t)(frames - made) * sizeof(float));
    atomic_store_explicit(&m->read, read, memory_order_release);
    atomic_fetch_add_explicit(&m->frames_out, made, memory_order_relaxed);
    atomic_fetch_add_explicit(&m->silent_out, frames - made, memory_order_relaxed);
    atomic_store_explicit(&m->target_now, m->target, memory_order_relaxed);
    atomic_store_explicit(&m->ratio_ppm, (int32_t)((m->ratio - 1) * 1e6), memory_order_relaxed);
    return made;
}

#endif
