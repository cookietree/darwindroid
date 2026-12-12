/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* libddnet.so: the JNI side of dev.darwindroid.app.NetBridge (avf/app/src/dev/darwindroid/app/NetBridge.java). One session of the NAT
 * (ddnet.c) per call of serve, on the caller's thread, over the vsock stream NetBridge got from IVirtualMachine.connectVsock.
 * DNS goes to Android's resolver for the default network (android_res_nsend, API 29), so private DNS, the carrier's servers and
 * VPNs apply as they do for any app. Log lines go to logcat (tag DarwinDroidNet) and to a file NetBridge names (files/net.txt).
 *
 * The shared folder (ddfs.c, avf/docs/reports/tablet-files.md): serve names the tablet's storage and whether the app has All files
 * access; setFilesAccess changes the latter while the app runs. The guest's share requests (POST /share) come back to Java as
 * dev.darwindroid.app.TabletFiles.share(String[]) on the test service's thread, attached to the VM for the call. */
#define _GNU_SOURCE
#include "ddnet.h"
#include "ddfs.h"

#include <android/log.h>
#include <android/multinetwork.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TAG "DarwinDroidNet"
#define LOG_MAX (4 << 20)   /* files/net.txt starts again past this */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int control_write = -1;   /* the running session's control pipe */
static FILE *log_file;
static JavaVM *jvm;
static jclass files_class;        /* dev.darwindroid.app.TabletFiles (found in JNI_OnLoad: native threads see only the system classes) */
static jmethodID share_method;    /* static String share(String[] paths) */

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    jvm = vm;
    JNIEnv *env;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) return JNI_VERSION_1_6;
    jclass c = (*env)->FindClass(env, "dev/darwindroid/app/TabletFiles");
    if (c) {
        files_class = (*env)->NewGlobalRef(env, c);
        share_method = (*env)->GetStaticMethodID(env, c, "share", "([Ljava/lang/String;)Ljava/lang/String;");
    }
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    return JNI_VERSION_1_6;
}

static void log_line(void *ctx, const char *line) {
    (void)ctx;
    __android_log_print(ANDROID_LOG_INFO, TAG, "%s", line);
    if (!log_file) return;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    localtime_r(&tv.tv_sec, &tm);
    fprintf(log_file, "%04d-%02d-%02d %02d:%02d:%02d.%03d %s\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
            tm.tm_sec, (int)(tv.tv_usec / 1000), line);
    fflush(log_file);
}

static int dns_send(void *ctx, const uint8_t *query, size_t length) {
    (void)ctx;
    int fd = android_res_nsend(NETWORK_UNSPECIFIED, query, length, 0);
    return fd < 0 ? -1 : fd;   /* a negative errno on failure */
}

static int dns_result(void *ctx, int fd, uint8_t *answer, size_t capacity) {
    (void)ctx;
    int rcode = 0;
    int n = android_res_nresult(fd, &rcode, answer, capacity);   /* closes fd */
    return n < 0 ? -1 : n;
}

static void dns_cancel(void *ctx, int fd) {
    (void)ctx;
    android_res_cancel(fd);
}

/* POST /share from the guest: TabletFiles.share opens Quick Share (or the share sheet) on the files and says what it did. */
static int share(void *ctx, const char *const *paths, int count, char *reply, size_t size) {
    (void)ctx;
    snprintf(reply, size, "error: the app cannot share (no TabletFiles.share)");
    if (!jvm || !share_method) return -1;
    JNIEnv *env;
    bool attached = false;
    if ((*jvm)->GetEnv(jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*jvm)->AttachCurrentThread(jvm, &env, NULL) != JNI_OK) return -1;
        attached = true;
    }
    int rc = -1;
    jclass string_class = (*env)->FindClass(env, "java/lang/String");
    jobjectArray array = string_class ? (*env)->NewObjectArray(env, count, string_class, NULL) : NULL;
    for (int i = 0; array && i < count; i++) {
        jstring s = (*env)->NewStringUTF(env, paths[i]);
        if (!s) break;
        (*env)->SetObjectArrayElement(env, array, i, s);
        (*env)->DeleteLocalRef(env, s);
    }
    jstring answer = array && !(*env)->ExceptionCheck(env) ? (*env)->CallStaticObjectMethod(env, files_class, share_method, array) : NULL;
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        snprintf(reply, size, "error: TabletFiles.share threw an exception (see logcat)");
    } else if (answer) {
        const char *c = (*env)->GetStringUTFChars(env, answer, NULL);
        if (c) {
            snprintf(reply, size, "%s", c);
            rc = strncmp(c, "error", 5) ? 0 : -1;
            (*env)->ReleaseStringUTFChars(env, answer, c);
        }
    }
    if (attached) (*jvm)->DetachCurrentThread(jvm);
    else {
        if (answer) (*env)->DeleteLocalRef(env, answer);
        if (array) (*env)->DeleteLocalRef(env, array);
        if (string_class) (*env)->DeleteLocalRef(env, string_class);
    }
    return rc;
}

static char *copy_string(JNIEnv *env, jstring s, char *buf, size_t size) {
    buf[0] = 0;
    if (!s) return buf;
    const char *c = (*env)->GetStringUTFChars(env, s, NULL);
    if (c) {
        snprintf(buf, size, "%s", c);
        (*env)->ReleaseStringUTFChars(env, s, c);
    }
    return buf;
}

/* flags: 1 the gateway address is the tablet's 127.0.0.1 (for tests), 2 log every TCP segment. mtu 0: the default (16384).
 * files_root null: no shared folder; files_denied: why the storage cannot be used now (null: it can). */
JNIEXPORT jstring JNICALL Java_dev_darwindroid_app_NetBridge_serve(JNIEnv *env, jclass cls, jint fd, jstring log_path, jboolean up,
                                                            jstring network, jint flags, jint mtu, jstring files_root,
                                                            jstring files_shadow, jstring files_denied) {
    (void)cls;
    char path[512], name[32], summary[1536], root[512], shadow[512], denied[256];
    copy_string(env, log_path, path, sizeof path);
    copy_string(env, network, name, sizeof name);
    copy_string(env, files_root, root, sizeof root);
    copy_string(env, files_shadow, shadow, sizeof shadow);
    copy_string(env, files_denied, denied, sizeof denied);
    int pipe_fds[2];
    if (pipe2(pipe_fds, O_CLOEXEC)) return (*env)->NewStringUTF(env, "pipe failed");
    pthread_mutex_lock(&lock);
    if (control_write >= 0) {
        pthread_mutex_unlock(&lock);
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return (*env)->NewStringUTF(env, "a session is already running");
    }
    control_write = pipe_fds[1];
    struct stat st;
    if (path[0] && stat(path, &st) == 0 && st.st_size > LOG_MAX) unlink(path);
    log_file = path[0] ? fopen(path, "a") : NULL;
    pthread_mutex_unlock(&lock);

    struct ddnet_config cfg = {
        .mtu = (uint32_t)(mtu > 0 ? mtu : 0),
        .host_loopback = flags & 1,
        .debug = (flags & 2) != 0,
        .test_service = 1,   /* the guest's 10.0.2.2:8080 (ddnet-test, and POST /share) */
        .files_root = root[0] ? root : NULL,
        .files_shadow = shadow,
        .files_allowed = files_denied == NULL,
        .files_denied = denied,
        .share = share,
        .link_name = name,
        .link_up = up,
        .info = "ddnet 2 (android)",
        .dns_send = dns_send,
        .dns_result = dns_result,
        .dns_cancel = dns_cancel,
        .log = log_line,
    };
    ddnet_serve(fd, &cfg, pipe_fds[0], summary, sizeof summary);
    log_line(NULL, summary);

    pthread_mutex_lock(&lock);
    control_write = -1;
    close(pipe_fds[1]);
    if (log_file) fclose(log_file);
    log_file = NULL;
    pthread_mutex_unlock(&lock);
    close(pipe_fds[0]);
    return (*env)->NewStringUTF(env, summary);
}

/* The tablet's default network changed: the guest withdraws its service while it is down. */
JNIEXPORT void JNICALL Java_dev_darwindroid_app_NetBridge_setLink(JNIEnv *env, jclass cls, jboolean up, jstring network) {
    (void)cls;
    char name[32];
    copy_string(env, network, name, sizeof name);
    pthread_mutex_lock(&lock);
    if (control_write >= 0) ddnet_control_link(control_write, up, name);
    pthread_mutex_unlock(&lock);
}

/* All files access was granted or taken away (the app checks when it comes back to the front). */
JNIEXPORT void JNICALL Java_dev_darwindroid_app_NetBridge_setFilesAccess(JNIEnv *env, jclass cls, jstring denied) {
    (void)cls;
    char why[256];
    copy_string(env, denied, why, sizeof why);
    ddfs_allow(denied == NULL, why);
}

/* Ends the running session (serve returns). */
JNIEXPORT void JNICALL Java_dev_darwindroid_app_NetBridge_stopSession(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    pthread_mutex_lock(&lock);
    if (control_write >= 0) ddnet_control_stop(control_write);
    pthread_mutex_unlock(&lock);
}
