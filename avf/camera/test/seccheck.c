/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* seccheck: asks the Security framework about a running process what CoreMediaIO asks about a camera extension that registers
 * (avf/docs/reports/camera.md): is its code valid, and does its signature carry an entitlement. For run-host-test.sh, which points it
 * at a process signed by ../sign-entitlements.py.
 *
 *   seccheck PID ENTITLEMENT          exit 0 when the process is valid and has the entitlement set to true
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    int pid = atoi(argv[1]);
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &pid);
    CFDictionaryRef who = CFDictionaryCreate(NULL, (const void **)&kSecGuestAttributePid, (const void **)&number, 1,
                                             &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    SecCodeRef code = NULL;
    OSStatus status = SecCodeCopyGuestWithAttributes(NULL, who, kSecCSDefaultFlags, &code);
    if (status || !code) return printf("seccheck: no code object for pid %d (%d)\n", pid, (int)status), 1;
    status = SecCodeCheckValidity(code, kSecCSDefaultFlags, NULL);
    if (status) return printf("seccheck: not valid (%d)\n", (int)status), 1;
    CFDictionaryRef information = NULL;
    status = SecCodeCopySigningInformation(code, kSecCSSigningInformation, &information);
    if (status || !information) return printf("seccheck: no signing information (%d)\n", (int)status), 1;
    CFDictionaryRef entitlements = CFDictionaryGetValue(information, kSecCodeInfoEntitlementsDict);
    CFStringRef key = CFStringCreateWithCString(NULL, argv[2], kCFStringEncodingUTF8);
    if (!entitlements || CFDictionaryGetValue(entitlements, key) != kCFBooleanTrue) {
        return printf("seccheck: valid, but without %s\n", argv[2]), 1;
    }
    printf("seccheck: pid %d is valid and has %s\n", pid, argv[2]);
    return 0;
}
