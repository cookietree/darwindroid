/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The few JNI declarations libddgpu.so uses, for the host test (run-host-test.sh); the Android build uses the NDK's jni.h. */
#pragma once
#include <stdint.h>
typedef void *jobject;
typedef jobject jclass;
typedef jobject jstring;
typedef int32_t jint;
typedef uint8_t jboolean;
struct JNINativeInterface_;
typedef const struct JNINativeInterface_ *JNIEnv;
struct JNINativeInterface_ {
    const char *(*GetStringUTFChars)(JNIEnv *, jstring, jboolean *);
    void (*ReleaseStringUTFChars)(JNIEnv *, jstring, const char *);
    jstring (*NewStringUTF)(JNIEnv *, const char *);
};
#define JNIEXPORT __attribute__((visibility("default")))
#define JNICALL
