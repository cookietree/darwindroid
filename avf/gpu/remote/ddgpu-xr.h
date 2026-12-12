/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Apple's extended-range (XR) pixel formats as Metal lays out their bytes, for both halves of the remote GPU: the guest's nmb-remote.c
 * (WS1 part 8, "extended range": textures held as RGBA16Float in the app, their CPU copies converted in the guest) and the app's
 * ddgpu.c (gp42: textures over a buffer's bytes in these formats, such as a CAMetalLayer's drawables and WindowServer's imports of
 * them, held as an RGBA16Float stand-in and converted where the GPU's bytes and the buffer's meet). libnmb has none of these formats.
 *
 * The layouts, as a Mac's Metal stores them (WS1 part 8 measured them; gp42 again in a CAMetalLayer's 'w30r' and 'w40a' surfaces):
 *   q = round(v * 510 + 384) to nearest even, clamped to 0-1023, for a value v (-0.752941 to 1.250980);
 *   BGRA10_XR (552) and its sRGB twin (553): four 16-bit words B, G, R, A with q in their top 10 bits, the low 6 bits 0 (alpha
 *     extended too); IOSurface 'w40a', 8 bytes an element;
 *   BGR10_XR (554) and its sRGB twin (555): one 32-bit word, B in bits 0-9, G 10-19, R 20-29, the top two set (no alpha: 1);
 *     IOSurface 'w30r', 4 bytes an element;
 *   RGB10A8_2P_XR10 (550) and its sRGB twin (551): a colour word as BGR10_XR's with its top two bits clear, and alpha in a plane of
 *     its own (not in these bytes);
 *   the sRGB twins encode R, G and B with sRGB's curve, extended to negative values by symmetry; alpha stays linear. A shader sees
 *   the value an XR texel encodes, decoded for an sRGB twin, so an RGBA16Float stand-in holds the decoded (linear) value. */
#ifndef DDGPU_XR_H
#define DDGPU_XR_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum {
    UG_FMT_RGBA16F = 115, UG_FMT_RGB10A8_2P_XR10 = 550, UG_FMT_RGB10A8_2P_XR10_SRGB = 551, UG_FMT_BGRA10_XR = 552,
    UG_FMT_BGRA10_XR_SRGB = 553, UG_FMT_BGR10_XR = 554, UG_FMT_BGR10_XR_SRGB = 555
};
static inline bool ug_xr_format(uint64_t f) { return f >= UG_FMT_RGB10A8_2P_XR10 && f <= UG_FMT_BGR10_XR_SRGB; }
static inline bool ug_xr_opaque(uint64_t f) { return f == UG_FMT_BGR10_XR || f == UG_FMT_BGR10_XR_SRGB; }
static inline bool ug_xr_planes(uint64_t f) { return f == UG_FMT_RGB10A8_2P_XR10 || f == UG_FMT_RGB10A8_2P_XR10_SRGB; }
static inline bool ug_xr_srgb(uint64_t f) {
    return f == UG_FMT_BGRA10_XR_SRGB || f == UG_FMT_BGR10_XR_SRGB || f == UG_FMT_RGB10A8_2P_XR10_SRGB;
}
/* The bytes of a texel in memory and in a CPU copy: a two-plane format's colour word alone (its alpha plane is not copied). */
static inline uint64_t ug_xr_texel(uint64_t f) { return ug_xr_opaque(f) || ug_xr_planes(f) ? 4 : 8; }

/* IEEE half precision, rounded to nearest even. */
static inline uint16_t ug_half_of(float f) {
    uint32_t x;
    memcpy(&x, &f, sizeof x);
    const uint32_t sign = x >> 16 & 0x8000, e = x >> 23 & 0xff;
    uint32_t m = x & 0x7fffff;
    if (e == 0xff) return (uint16_t)(sign | 0x7c00 | (m ? 0x200 : 0));
    const int32_t he = (int32_t)e - 127 + 15;
    if (he >= 31) return (uint16_t)(sign | 0x7c00);
    if (he <= 0) {   // a subnormal half: m (with its leading one) shifted down
        if (he < -10) return (uint16_t)sign;
        m |= 0x800000;
        const uint32_t shift = (uint32_t)(14 - he), h = m >> shift, rest = m & ((1u << shift) - 1), halfway = 1u << (shift - 1);
        return (uint16_t)(sign | (h + (rest > halfway || (rest == halfway && (h & 1)))));
    }
    const uint32_t h = (uint32_t)he << 10 | m >> 13, rest = m & 0x1fff;
    return (uint16_t)(sign | (h + (rest > 0x1000 || (rest == 0x1000 && (h & 1)))));   // a carry into the exponent is right
}
static inline float ug_float_of_half(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000) << 16, e = h >> 10 & 31, m = h & 1023, x;
    if (e == 31) x = sign | 0x7f800000 | m << 13;
    else if (e) x = sign | (e + 112) << 23 | m << 13;
    else if (!m) x = sign;
    else {   // subnormal: normalise
        e = 113;
        while (!(m & 1024)) m <<= 1, e--;
        x = sign | e << 23 | (m & 1023) << 13;
    }
    float f;
    memcpy(&f, &x, sizeof f);
    return f;
}
static inline float ug_xr_value(uint32_t q) { return ((float)q - 384.0f) / 510.0f; }
static inline uint32_t ug_xr_code(float v) {
    const float q = v * 510.0f + 384.0f;
    return !(q > 0.0f) ? 0 : q >= 1023.0f ? 1023 : (uint32_t)lrintf(q);
}
static inline float ug_srgb_to_linear(float s) {
    const float a = fabsf(s);
    return copysignf(a <= 0.04045f ? a / 12.92f : powf((a + 0.055f) / 1.055f, 2.4f), s);
}
static inline float ug_linear_to_srgb(float l) {
    const float a = fabsf(l);
    return copysignf(a <= 0.0031308f ? a * 12.92f : 1.055f * powf(a, 1 / 2.4f) - 0.055f, l);
}
/* One texel in format f (Metal's bytes, little endian) as RGBA16Float (halves R, G, B, A), and back. A two-plane format's alpha is
 * not in its bytes: out[3] is left as it is, and in[3] is not used; BGR10_XR's alpha is 1. */
static inline void ug_xr_to_half(uint64_t f, const uint8_t *in, uint16_t out[4]) {
    float v[4];
    if (ug_xr_opaque(f) || ug_xr_planes(f)) {
        uint32_t w;
        memcpy(&w, in, sizeof w);
        v[2] = ug_xr_value(w & 1023), v[1] = ug_xr_value(w >> 10 & 1023), v[0] = ug_xr_value(w >> 20 & 1023), v[3] = 1.0f;
    } else {
        uint16_t w[4];
        memcpy(w, in, sizeof w);
        v[2] = ug_xr_value(w[0] >> 6u), v[1] = ug_xr_value(w[1] >> 6u), v[0] = ug_xr_value(w[2] >> 6u), v[3] = ug_xr_value(w[3] >> 6u);
    }
    for (int c = 0; c < (ug_xr_planes(f) ? 3 : 4); c++) out[c] = ug_half_of(c < 3 && ug_xr_srgb(f) ? ug_srgb_to_linear(v[c]) : v[c]);
}
static inline void ug_half_to_xr(uint64_t f, const uint16_t in[4], uint8_t *out) {
    uint32_t q[4];
    for (int c = 0; c < 4; c++) {
        const float v = ug_float_of_half(in[c]);
        q[c] = ug_xr_code(c < 3 && ug_xr_srgb(f) ? ug_linear_to_srgb(v) : v);
    }
    if (ug_xr_opaque(f) || ug_xr_planes(f)) {   // the top two bits: BGR10_XR's are set, a two-plane colour word's clear (as Metal writes them)
        const uint32_t w = q[2] | q[1] << 10 | q[0] << 20 | (ug_xr_planes(f) ? 0u : 3u << 30);
        memcpy(out, &w, sizeof w);
    } else {
        const uint16_t w[4] = {(uint16_t)(q[2] << 6), (uint16_t)(q[1] << 6), (uint16_t)(q[0] << 6), (uint16_t)(q[3] << 6)};
        memcpy(out, w, sizeof w);
    }
}
#endif
