/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* For the host test: the ANativeWindow calls libddgpu.so makes (host-serve.c implements them). */
#pragma once
#include <stdint.h>
typedef struct ANativeWindow ANativeWindow;
typedef struct ARect {
    int32_t left, top, right, bottom;
} ARect;
typedef struct ANativeWindow_Buffer {
    int32_t width, height, stride, format;
    void *bits;
    uint32_t reserved[6];
} ANativeWindow_Buffer;
enum { WINDOW_FORMAT_RGBA_8888 = 1, WINDOW_FORMAT_RGBX_8888 = 2 };   /* the NDK's values */
void ANativeWindow_release(ANativeWindow *);
int32_t ANativeWindow_setBuffersGeometry(ANativeWindow *, int32_t width, int32_t height, int32_t format);
int32_t ANativeWindow_lock(ANativeWindow *, ANativeWindow_Buffer *, ARect *);
int32_t ANativeWindow_unlockAndPost(ANativeWindow *);
