/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <android/native_window.h>
#include <jni.h>
ANativeWindow *ANativeWindow_fromSurface(JNIEnv *, jobject surface);
