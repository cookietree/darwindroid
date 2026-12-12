/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* For the host test: logcat goes to stderr. */
#pragma once
#include <stdarg.h>
#include <stdio.h>
enum { ANDROID_LOG_INFO = 4, ANDROID_LOG_WARN = 5, ANDROID_LOG_ERROR = 6 };
static inline int __android_log_print(int priority, const char *tag, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    fprintf(stderr, "%s/%d: ", tag, priority);
    vfprintf(stderr, format, ap);
    fputc('\n', stderr);
    va_end(ap);
    return 0;
}
