/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ring-test: guest/ddaudio-ring.h on the host. First the edge cases on one thread (exact fit, full, wrap inside a record, peek's two
 * segments, discard), then two threads for two seconds: a producer that writes wire-shaped records of random sizes (a header with a
 * sequence number and length, then bytes derived from both) or drops them when the ring is full, and a consumer that reads the byte
 * stream in random-sized pieces, as a socket would take it, and checks every record.
 *
 * Then guest/ddaudio-mic.h, the microphone's buffer: its edge cases (gap, jump, overrun, overflow, underrun, restart); a minute of
 * simulated time at three clock differences between the tablet's capture clock and the guest's (-500, 0, +500 ppm) with up to 8 ms
 * of arrival jitter, where the read ratio must settle on the difference with no underrun, drop or click in a 1 kHz tone; two minutes
 * of an app that stalls 30 to 90 ms twice a second, where the target must grow; and two threads for two seconds.
 * Exit 0 and "ring-test: PASS" when all hold. */
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../guest/ddaudio-mic.h"
#include "../guest/ddaudio-ring.h"

static int failures;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "ring-test: %s:%d: %s\n", __FILE__, __LINE__, #c); \
            failures++;                                                  \
        }                                                                \
    } while (0)

static uint64_t rng = 0x9e3779b97f4a7c15u;
static uint64_t next_random(uint64_t *s) {
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

static void single_thread(void) {
    uint8_t data[64];
    struct ux_ring r;
    ux_ring_init(&r, data, sizeof data);
    uint64_t w;
    const uint8_t *p1, *p2;
    uint64_t n1, n2;
    CHECK(ux_ring_peek(&r, &p1, &n1, &p2, &n2) == 0);
    CHECK(!ux_ring_reserve(&r, 65, &w));
    uint8_t src[64];
    for (int i = 0; i < 64; i++) src[i] = (uint8_t)i;
    CHECK(ux_ring_reserve(&r, 64, &w));                 /* exactly full */
    ux_ring_put(&r, &w, src, 64);
    ux_ring_commit(&r, w);
    CHECK(!ux_ring_reserve(&r, 1, &w));
    CHECK(ux_ring_peek(&r, &p1, &n1, &p2, &n2) == 64 && n1 == 64 && n2 == 0 && !memcmp(p1, src, 64));
    ux_ring_consume(&r, 40);
    CHECK(ux_ring_reserve(&r, 40, &w));                 /* head at 64 (offset 0): the readable bytes now wrap */
    ux_ring_put(&r, &w, src, 40);
    ux_ring_commit(&r, w);
    CHECK(ux_ring_peek(&r, &p1, &n1, &p2, &n2) == 64 && n1 == 24 && n2 == 40);
    CHECK(!memcmp(p1, src + 40, 24) && !memcmp(p2, src, 40));
    ux_ring_consume(&r, 30);                             /* tail at 70: offset 6 */
    CHECK(ux_ring_reserve(&r, 30, &w));                 /* head at 104 (offset 40): 24 to the end, 6 wrapped */
    ux_ring_put(&r, &w, src + 10, 30);
    ux_ring_commit(&r, w);
    CHECK(ux_ring_peek(&r, &p1, &n1, &p2, &n2) == 64 && n1 == 58 && n2 == 6);
    CHECK(!memcmp(p1 + 34, src + 10, 24) && !memcmp(p2, src + 34, 6));
    ux_ring_discard(&r);
    CHECK(ux_ring_peek(&r, &p1, &n1, &p2, &n2) == 0);
    CHECK(ux_ring_reserve(&r, 64, &w));
}

/* ---- two threads ---- */

#define RING (1u << 14)
static uint8_t ring_data[RING];
static struct ux_ring ring;
static _Atomic int done;
static _Atomic uint64_t produced, dropped;

struct rec { uint32_t seq, length; };

static uint8_t pattern(uint32_t seq, uint32_t i) { return (uint8_t)(seq * 31u + i * 7u + (i >> 8)); }

static void *producer(void *unused) {
    (void)unused;
    uint64_t s = 12345;
    uint8_t body[3000];
    uint32_t seq = 0;
    while (!atomic_load(&done)) {
        uint32_t length = (uint32_t)(next_random(&s) % sizeof body);
        for (uint32_t i = 0; i < length; i++) body[i] = pattern(seq, i);
        struct rec h = {seq, length};
        uint64_t w;
        if (!ux_ring_reserve(&ring, sizeof h + length, &w)) {
            atomic_fetch_add(&dropped, 1);   /* the IO thread drops a record it has no room for: the stream stays whole */
            continue;
        }
        ux_ring_put(&ring, &w, &h, sizeof h);
        /* in two pieces, as the plug-in puts a scaled record */
        ux_ring_put(&ring, &w, body, length / 2);
        ux_ring_put(&ring, &w, body + length / 2, length - length / 2);
        ux_ring_commit(&ring, w);
        seq++;
        atomic_store(&produced, seq);
    }
    return NULL;
}

static void consumer(double seconds) {
    uint64_t s = 777;
    uint8_t stream[8192 + sizeof(struct rec) + 3000];
    size_t have = 0;
    uint32_t expect_min = 0, records = 0;
    uint64_t bytes = 0;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((double)(t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9 > seconds) break;
        const uint8_t *p1, *p2;
        uint64_t n1, n2;
        uint64_t n = ux_ring_peek(&ring, &p1, &n1, &p2, &n2);
        uint64_t take = n ? 1 + next_random(&s) % (n < 8192 ? n : 8192) : 0;   /* a socket takes what it takes */
        if (take > sizeof stream - have) take = sizeof stream - have;
        uint64_t a = take < n1 ? take : n1;
        memcpy(stream + have, p1, a);
        memcpy(stream + have + a, p2, take - a);
        ux_ring_consume(&ring, take);
        have += take;
        bytes += take;
        for (;;) {
            struct rec h;
            if (have < sizeof h) break;
            memcpy(&h, stream, sizeof h);
            if (h.length > 3000 || h.seq < expect_min) {
                CHECK(h.length <= 3000 && h.seq >= expect_min);
                return;
            }
            if (have < sizeof h + h.length) break;
            for (uint32_t i = 0; i < h.length; i++) {
                if (stream[sizeof h + i] != pattern(h.seq, i)) {
                    CHECK(!"record bytes");
                    return;
                }
            }
            expect_min = h.seq + 1;
            records++;
            memmove(stream, stream + sizeof h + h.length, have - sizeof h - h.length);
            have -= sizeof h + h.length;
        }
    }
    printf("ring-test: %u records (%.1f MiB) checked across threads, %llu dropped when full, %llu produced\n", records,
           bytes / 1048576.0, (unsigned long long)atomic_load(&dropped), (unsigned long long)atomic_load(&produced));
    CHECK(records > 1000);
}

/* ---- the microphone's buffer ---- */

#define MIC_FRAMES (1u << 15)
static float mic_data[MIC_FRAMES];
static struct ux_mic mic;

static float mic_tone(uint64_t frame) { return (float)(0.5 * sin(2 * M_PI * 1000.0 * (double)(frame % 48000) / 48000.0)); }

static void mic_record(uint64_t position, uint32_t frames) {
    float samples[4096];
    for (uint32_t i = 0; i < frames; i++) samples[i] = mic_tone(position + i);
    ux_mic_put(&mic, position, samples, frames);
}

static void mic_edges(void) {
    float out[512];
    ux_mic_init(&mic, mic_data, MIC_FRAMES, 48000, 1920);
    CHECK(ux_mic_pull(&mic, out, 512) == 0 && out[0] == 0.0f && out[511] == 0.0f);   /* nothing yet: silence */
    mic_record(0, 480);
    mic_record(960, 480);                                /* the app lost 480 frames: silence keeps the time */
    CHECK(atomic_load(&mic.gap_frames) == 480 && ux_mic_fill(&mic) == 1440);
    CHECK(ux_mic_pull(&mic, out, 512) == 0);            /* below the target */
    mic_record(0, 480);                                  /* backwards: taken as it comes */
    CHECK(atomic_load(&mic.jumps) == 1 && ux_mic_fill(&mic) == 1920);
    CHECK(ux_mic_pull(&mic, out, 512) == 512);          /* the target is there: sound */
    CHECK(atomic_load(&mic.underruns) == 0 && ux_mic_fill(&mic) >= 1920 - 515 && ux_mic_fill(&mic) <= 1920 - 509);
    for (int i = 0; i < 20; i++) mic_record(480 + 480 * (uint64_t)i, 480);   /* 200 ms at once: more than target + 100 ms */
    CHECK(ux_mic_pull(&mic, out, 512) == 512 && atomic_load(&mic.dropped) > 0 && ux_mic_fill(&mic) <= 1920);
    uint64_t in = atomic_load(&mic.frames_in);
    for (int i = 0; i < 80; i++) mic_record(20000 + 480 * (uint64_t)i, 480);   /* nobody reads: the ring fills, the rest is refused */
    CHECK(atomic_load(&mic.overflowed) > 0 && ux_mic_fill(&mic) <= MIC_FRAMES);
    CHECK(atomic_load(&mic.frames_in) - in + atomic_load(&mic.overflowed) == 80 * 480);
    ux_mic_restart(&mic);                                /* input IO starts anew: what is there is old */
    CHECK(ux_mic_pull(&mic, out, 512) == 0 && ux_mic_fill(&mic) == 0);
    uint64_t jumps = atomic_load(&mic.jumps);
    ux_mic_new_capture(&mic);
    mic_record(0, 1920);
    CHECK(atomic_load(&mic.jumps) == jumps);            /* a new capture starts from 0 without counting as a jump */
    uint32_t made = 0, pulls = 0;
    for (; pulls < 8 && atomic_load(&mic.underruns) == 0; pulls++) made += ux_mic_pull(&mic, out, 512);
    CHECK(atomic_load(&mic.underruns) == 1 && made >= 1910 && made <= 1920);   /* ran dry: counted once */
    CHECK(atomic_load(&mic.target_now) == 1920 + 960 && atomic_load(&mic.raises) == 1);
    CHECK(ux_mic_pull(&mic, out, 512) == 0 && atomic_load(&mic.underruns) == 1);
}

static double uniform(uint64_t *s) { return (double)(next_random(s) >> 11) / 9007199254740992.0; }

/* A minute (or `seconds`) of simulated time: records of 480 frames at the tablet's clock (drift relative to the guest's), late by
 * up to `jitter` seconds and, with `stalls`, held back 30 to 90 ms about twice a second; the guest pulls 512 frames at its clock. */
static void mic_simulate(double drift, double jitter, bool stalls, double seconds) {
    uint64_t s = 99;
    float out[512];
    ux_mic_init(&mic, mic_data, MIC_FRAMES, 48000, 1920);
    double arrival = 0, next_pull = 0.002, stall_end = -1, ratio_sum = 0, worst = 0;
    uint64_t k = 0, position = 0, underruns_at_start = 0, underruns_at_half = 0, min_fill = UINT64_MAX, max_fill = 0;
    int ratio_count = 0, clicks = 0, run = 0;
    bool sounding = false, half = false;
    float x1 = 0, x2 = 0;
    const double two_cos = 2 * cos(2 * M_PI * 1000.0 / 48000.0);
    for (;;) {
        double nominal = (double)k * 480 / (48000.0 * (1 + drift));
        double due = nominal + uniform(&s) * jitter;
        if (due < arrival) due = arrival;
        if (stalls) {
            if (nominal >= stall_end && uniform(&s) < 480 / 48000.0 / 0.5) stall_end = nominal + 0.03 + uniform(&s) * 0.06;
            if (nominal < stall_end && due < stall_end) due = stall_end;
        }
        if (due > seconds && next_pull > seconds) break;
        if (due <= next_pull) {
            mic_record(position, 480);
            position += 480;
            arrival = due;
            k++;
            continue;
        }
        uint32_t made = ux_mic_pull(&mic, out, 512);
        if (made == 512 && !sounding) {
            sounding = true;
            underruns_at_start = atomic_load(&mic.underruns);
        }
        /* A sine obeys x[n] = 2 cos(w) x[n-1] - x[n-2]; a dropped or repeated frame breaks it, a 0.5% change of rate hardly does. */
        for (uint32_t i = 0; i < 512; i++) {
            if (i >= made) {
                run = 0;
                continue;
            }
            if (run >= 2) {
                double e = fabs(out[i] - two_cos * x1 + x2);
                if (e > worst) worst = e;
                if (e > 0.004) clicks++;
            }
            x2 = x1;
            x1 = out[i];
            run++;
        }
        if (next_pull > 5) {
            uint64_t fill = ux_mic_fill(&mic);
            if (fill < min_fill) min_fill = fill;
            if (fill > max_fill) max_fill = fill;
        }
        if (next_pull > seconds / 2) {
            if (!half) {
                half = true;
                underruns_at_half = atomic_load(&mic.underruns);
            }
            ratio_sum += mic.ratio;
            ratio_count++;
        }
        next_pull += 512 / 48000.0;
    }
    double ratio = ratio_sum / ratio_count;
    uint64_t underruns = atomic_load(&mic.underruns), dropped = atomic_load(&mic.dropped);
    printf("ring-test: mic %s%+.0f ppm: ratio %+.0f ppm, fill %.1f..%.1f ms, target %.1f ms (%llu up), underruns %llu (%llu in the second "
           "half), dropped %llu, overflowed %llu, clicks %d, worst sine error %.5f\n", stalls ? "stalling app, " : "", drift * 1e6,
           (ratio - 1) * 1e6, (double)min_fill / 48, (double)max_fill / 48, atomic_load(&mic.target_now) / 48.0,
           (unsigned long long)atomic_load(&mic.raises), (unsigned long long)underruns, (unsigned long long)(underruns - underruns_at_half),
           (unsigned long long)dropped, (unsigned long long)atomic_load(&mic.overflowed), clicks, worst);
    CHECK(sounding && atomic_load(&mic.overflowed) == 0);
    if (stalls) {
        CHECK(atomic_load(&mic.raises) > 0 && atomic_load(&mic.target_now) > 1920);   /* stalls raise the target */
        CHECK(atomic_load(&mic.target_now) <= 9600);
        CHECK(underruns - underruns_at_half <= 2);                                     /* once raised, they rarely run it dry */
        CHECK(dropped == 0);
    } else {
        CHECK(underruns == underruns_at_start);            /* none once sound flows */
        CHECK(dropped == 0 && clicks == 0);
        CHECK(fabs((ratio - 1) - drift) < 150e-6);         /* the read ratio follows the tablet's clock */
        CHECK(min_fill > 100 && max_fill < 1920 + 4800);
    }
}

static void *mic_producer(void *unused) {
    (void)unused;
    uint64_t position = 0;
    while (!atomic_load(&done)) {
        mic_record(position, 480);
        position += 480;
        usleep(500);
    }
    return NULL;
}

/* Two threads at twenty times real time: every frame given must be a frame of the tone (or silence), and the counts must add up. */
static void mic_threads(void) {
    ux_mic_init(&mic, mic_data, MIC_FRAMES, 48000, 1920);
    atomic_store(&done, 0);
    pthread_t t;
    pthread_create(&t, NULL, mic_producer, NULL);
    float out[512];
    uint64_t sound = 0, bad = 0;
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0;; i++) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((double)(now.tv_sec - t0.tv_sec) + (now.tv_nsec - t0.tv_nsec) / 1e9 > 2.0) break;
        if (i == 1000) ux_mic_restart(&mic);
        sound += ux_mic_pull(&mic, out, 512);
        for (int k = 0; k < 512; k++) bad += !(fabsf(out[k]) <= 0.6f);
        usleep(530);
    }
    atomic_store(&done, 1);
    pthread_join(t, NULL);
    printf("ring-test: mic across threads: %llu frames in, %llu out, underruns %llu, dropped %llu, overflowed %llu\n",
           (unsigned long long)atomic_load(&mic.frames_in), (unsigned long long)atomic_load(&mic.frames_out),
           (unsigned long long)atomic_load(&mic.underruns), (unsigned long long)atomic_load(&mic.dropped),
           (unsigned long long)atomic_load(&mic.overflowed));
    CHECK(sound > 48000 && sound == atomic_load(&mic.frames_out) && bad == 0);
}

int main(void) {
    single_thread();
    ux_ring_init(&ring, ring_data, RING);
    pthread_t t;
    pthread_create(&t, NULL, producer, NULL);
    consumer(2.0);
    atomic_store(&done, 1);
    pthread_join(t, NULL);
    (void)rng;
    mic_edges();
    mic_simulate(-500e-6, 0.008, false, 60);
    mic_simulate(0, 0.008, false, 60);
    mic_simulate(500e-6, 0.008, false, 60);
    mic_simulate(100e-6, 0.003, true, 120);
    mic_threads();
    printf("ring-test: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
