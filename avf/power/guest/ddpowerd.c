/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * ddpowerd: the tablet's battery as the Mac's (avf/docs/reports/battery.md).
 *
 * A root launchd daemon (dev.darwindroid.ddpowerd). It listens on an AF_VSOCK port for the DarwinDroid app, which sends the tablet's battery
 * and screen state (avf/power/ddpower-wire.h), and gives the battery to macOS, so the menu bar's battery, System Settings >
 * Battery, pmset -g batt and every app that asks IOPSCopyPowerSourcesInfo see the tablet's charge. The VM has no battery device and
 * AVF gives it none to add.
 *
 * Where the battery goes:
 *   - the kernel power source of avf/kext/AVFBattery (class AVFBatterySource), when the boot disk has it: ddpowerd writes its
 *     IOPM keys with IORegistryEntrySetCFProperties. powerd takes it for the Mac's own battery, so unplugging the tablet makes the
 *     Mac run "on battery" (Battery settings, Low Power on battery, the menu bar's discharging icon).
 *   - otherwise IOKit's user-space power-source calls (IOPSCreatePowerSource, the way UPS and accessory daemons add theirs). powerd
 *     lists that battery but keeps the Mac on "AC Power" whatever it says, and Control Center lost its battery icon at the switch to
 *     discharging (gp61, 2026-12-10). Kept for boot disks without the driver.
 *
 * Beside that, two switches, each a file read again at every change (so they turn on and off without a restart):
 *   /var/db/ddpowerd.lowpower  "off": leave macOS's Low Power Mode alone. Otherwise it follows Android's Battery Saver
 *                               (pmset -a lowpowermode), which slows macOS's background work the way the tablet slows its own.
 *   /var/db/ddpowerd.display   "on": the Mac's display sleeps when the tablet's screen has been off for DISPLAY_OFF_DELAY_S and
 *                               wakes when it comes back, so WindowServer stops drawing for nobody. Off until measured on the tablet.
 *   /var/db/ddpowerd.lease     "off": leave the drivers alone. Otherwise, while the tablet's screen is off, three leases are renewed
 *                               every second (sysctl, LEASE_MS each), and the two standby ones ended when the screen comes back:
 *                               - debug.avf_display_lease (avf/kext/AVFDisplayLink): the boot framebuffer is copied twice a second
 *                                 instead of thirty times. gp56 found that copy (4 MiB of uncached memory, about 5 ms each) the largest
 *                                 of an idle guest's work with the screen off (AVFDisplayLink's thread 23 % of a CPU; the VM 88 % of
 *                                 one of the tablet's cores), for a picture nobody sees. WindowServer renews it too while the app
 *                                 shows the display, so it is only left to run out.
 *                               - debug.avf_input_standby (AVFInput): an idle poll every 100 ms instead of 4 ms (no input can come).
 *                               - debug.avf_vsock_standby (AVFVsock): an idle poll loop sleeps up to 16 ms instead of 2 ms.
 *
 *   ddpowerd [-p PORT] [-t] [-n] [-v]
 *     -p  the vsock port (default UXP_PORT)          -t  listen on 127.0.0.1 TCP instead (a test on any Mac)
 *     -n  publish the battery only, change no setting  -v  log every record
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/vsock.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ddpower-wire.h"

/* IOKit's power-source calls for processes that are not drivers: exported by IOKit.framework, declared in IOKitUser's
 * IOPowerSourcesPrivate.h (open source), which the SDK leaves out. */
typedef struct OpaqueIOPSPowerSourceID *IOPSPowerSourceID;
IOReturn IOPSCreatePowerSource(IOPSPowerSourceID *outPS);
IOReturn IOPSSetPowerSourceDetails(IOPSPowerSourceID whichPS, CFDictionaryRef details);
IOReturn IOPSReleasePowerSource(IOPSPowerSourceID whichPS);

#define LOWPOWER_SWITCH "/var/db/ddpowerd.lowpower"
#define LEASE_SWITCH "/var/db/ddpowerd.lease"
#define LEASE_MS 3000               /* renewed every second: a missed second or two keeps it */
#define DISPLAY_SWITCH "/var/db/ddpowerd.display"
#define DISPLAY_OFF_DELAY_S 10      /* a glance at the lock screen or a quick power-button press should not blank the Mac */
#define CURRENT_WEIGHT 0.25         /* of a new current reading in the running average behind the time to empty */

static struct {
    unsigned port;
    int tcp, hands_off, verbose;
    IOPSPowerSourceID source;
    io_service_t kernel_source;     /* AVFBatterySource, 0 when the boot disk has no AVFBattery */
    int kernel_failed;              /* its last write failed (said once) */
    struct uxp_battery last;
    int have_last;
    double current_avg_ua;          /* of the discharge, positive; 0 until known */
    time_t unplugged_at;            /* with the level then, for a time to empty without a current reading */
    int unplugged_level;
    int lowpower;                   /* what we last set: -1 unknown */
    int screen_on;                  /* -1 unknown */
    time_t screen_off_at;
    int display_asleep;             /* we put it to sleep */
    time_t leased_at;               /* the last renewal of AVFDisplayLink's lease, 0 when not leasing */
    int lease_failed;               /* bits of LEASES said to have failed (once each) */
} G = {.port = UXP_PORT, .lowpower = -1, .screen_on = -1};

static void say(const char *format, ...)
{
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%F %T", localtime(&now));
    fprintf(stderr, "%s ddpowerd: ", stamp);
    va_list ap;
    va_start(ap, format);
    vfprintf(stderr, format, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* The first word of a switch file, or "" when it is missing. */
static void read_switch(const char *path, char *out, size_t size)
{
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    if (fscanf(f, "%15s", out) != 1)
        out[0] = 0;
    fclose(f);
    (void)size;
}

static int run(const char *const argv[])
{
    extern char **environ;
    pid_t pid;
    int status = -1, error = posix_spawn(&pid, argv[0], NULL, NULL, (char *const *)argv, environ);
    if (error) {
        say("%s: %s", argv[0], strerror(error));
        return -1;
    }
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void put_int(CFMutableDictionaryRef d, CFStringRef key, int value)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &value);
    CFDictionarySetValue(d, key, n);
    CFRelease(n);
}

/* Minutes to empty while discharging, or -1. The current gives it at once; a level drop since unplugging is the fallback (Android
 * reports neither current nor charge on some tablets). Never 0 while there is charge left: powerd takes 0 for "about to die". */
static int minutes_to_empty(const struct uxp_battery *b, int discharging)
{
    if (!discharging)
        return -1;
    if (G.current_avg_ua > 1000 && b->charge_uah > 0) {
        double m = b->charge_uah / G.current_avg_ua * 60;
        return m < 1 ? 1 : m > 6000 ? 6000 : (int)m;
    }
    time_t now = time(NULL);
    int dropped = G.unplugged_level - b->level;
    if (G.unplugged_at && dropped >= 2 && now - G.unplugged_at >= 300) {
        double per_minute = dropped / ((now - G.unplugged_at) / 60.0);
        double m = b->level / per_minute;
        return m < 1 ? 1 : m > 6000 ? 6000 : (int)m;
    }
    return -1;
}

static void put_bool(CFMutableDictionaryRef d, const char *key, int value)
{
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingASCII);
    CFDictionarySetValue(d, k, value ? kCFBooleanTrue : kCFBooleanFalse);
    CFRelease(k);
}

static void put_number(CFMutableDictionaryRef d, const char *key, int value)
{
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingASCII);
    put_int(d, k, value);
    CFRelease(k);
}

/* AVFBattery's power source, looked up until found (the driver starts before launchd's daemons, so normally at once). */
static io_service_t kernel_source(void)
{
    if (!G.kernel_source) {
        G.kernel_source = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AVFBatterySource"));
        if (G.kernel_source)
            say("the battery goes to AVFBattery's kernel power source");
    }
    return G.kernel_source;
}

/* The battery as a Mac's battery reports it (keys of IOKit/pwr_mgt/IOPM.h; AVFBattery takes only those): percent capacities as on
 * Apple silicon Macs, minutes, mA, mV, hundredths of a degree. 65535 minutes means "still calculating", as battery gauges say it. */
static int publish_kernel(const struct uxp_battery *b, int plugged, int charging, int charged, int discharging)
{
    io_service_t ks = kernel_source();
    if (!ks)
        return 0;
    if (G.source) {   /* the user-space battery from before the driver was found */
        IOPSReleasePowerSource(G.source);
        G.source = NULL;
    }
    int empty = minutes_to_empty(b, discharging);
    int full = charging && b->time_to_full_s > 0 ? (b->time_to_full_s + 59) / 60 : -1;
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    put_bool(d, "BatteryInstalled", b->present);
    put_bool(d, "ExternalConnected", plugged);
    put_bool(d, "ExternalChargeCapable", plugged);
    put_bool(d, "IsCharging", charging);
    put_bool(d, "FullyCharged", charged);
    put_number(d, "CurrentCapacity", b->level > 100 ? 100 : b->level);
    put_number(d, "MaxCapacity", 100);
    put_number(d, "AvgTimeToEmpty", empty > 0 ? empty : 65535);
    put_number(d, "InstantTimeToEmpty", empty > 0 ? empty : 65535);
    put_number(d, "AvgTimeToFull", full > 0 ? full : 65535);
    put_number(d, "TimeRemaining", discharging ? (empty > 0 ? empty : 65535) : charging ? (full > 0 ? full : 65535) : 0);
    if (b->current_ua != INT32_MIN) {
        put_number(d, "Amperage", b->current_ua / 1000);
        put_number(d, "InstantAmperage", b->current_ua / 1000);
    }
    if (b->voltage_mv)
        put_number(d, "Voltage", b->voltage_mv);
    if (b->cycle_count >= 0)
        put_number(d, "CycleCount", b->cycle_count);
    put_number(d, "Temperature", b->temperature_dc * 10);
    kern_return_t r = IORegistryEntrySetCFProperties(ks, d);
    CFRelease(d);
    if (r != KERN_SUCCESS) {
        if (!G.kernel_failed)
            say("AVFBattery refused the battery: %#x", r);
        G.kernel_failed = 1;
        return 1;   /* still the kernel's battery: a second battery from user space would only confuse powerd */
    }
    if (G.kernel_failed)
        say("AVFBattery took the battery again");
    G.kernel_failed = 0;
    return 1;
}

static void publish(const struct uxp_battery *b)
{
    int plugged = b->plugged != 0;
    int charging = b->status == UXP_STATUS_CHARGING;
    int charged = b->status == UXP_STATUS_FULL || (plugged && b->level >= 100);
    int discharging = !plugged;

    if (discharging && b->current_ua != INT32_MIN && b->current_ua < 0) {
        double now = -(double)b->current_ua;
        G.current_avg_ua = G.current_avg_ua > 0 ? G.current_avg_ua * (1 - CURRENT_WEIGHT) + now * CURRENT_WEIGHT : now;
    }
    if (!discharging) {
        G.current_avg_ua = 0;
        G.unplugged_at = 0;
    } else if (!G.unplugged_at) {
        G.unplugged_at = time(NULL);
        G.unplugged_level = b->level;
    }

    if (publish_kernel(b, plugged, charging, charged, discharging))
        return;
    if (!b->present) {
        if (G.source) {
            IOPSReleasePowerSource(G.source);
            G.source = NULL;
            say("the tablet reports no battery: battery withdrawn");
        }
        return;
    }
    if (!G.source) {
        IOReturn r = IOPSCreatePowerSource(&G.source);
        if (r != kIOReturnSuccess) {
            G.source = NULL;
            say("IOPSCreatePowerSource: %#x", r);
            return;
        }
    }
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    /* A Mac's own battery is named so; some readers look for that name rather than at the type. */
    CFDictionarySetValue(d, CFSTR(kIOPSNameKey), CFSTR("InternalBattery-0"));
    CFDictionarySetValue(d, CFSTR(kIOPSTypeKey), CFSTR(kIOPSInternalBatteryType));
    CFDictionarySetValue(d, CFSTR(kIOPSTransportTypeKey), CFSTR(kIOPSInternalType));
    CFDictionarySetValue(d, CFSTR(kIOPSPowerSourceStateKey), plugged ? CFSTR(kIOPSACPowerValue) : CFSTR(kIOPSBatteryPowerValue));
    CFDictionarySetValue(d, CFSTR(kIOPSIsPresentKey), kCFBooleanTrue);
    CFDictionarySetValue(d, CFSTR(kIOPSIsChargingKey), charging ? kCFBooleanTrue : kCFBooleanFalse);
    if (charged)
        CFDictionarySetValue(d, CFSTR(kIOPSIsChargedKey), kCFBooleanTrue);
    put_int(d, CFSTR(kIOPSCurrentCapacityKey), b->level > 100 ? 100 : b->level);
    put_int(d, CFSTR(kIOPSMaxCapacityKey), 100);
    put_int(d, CFSTR(kIOPSTimeToEmptyKey), minutes_to_empty(b, discharging));
    put_int(d, CFSTR(kIOPSTimeToFullChargeKey),
            charging && b->time_to_full_s > 0 ? (b->time_to_full_s + 59) / 60 : charging ? -1 : 0);
    if (b->voltage_mv)
        put_int(d, CFSTR(kIOPSVoltageKey), b->voltage_mv);
    if (b->current_ua != INT32_MIN)
        put_int(d, CFSTR(kIOPSCurrentKey), b->current_ua / 1000);
    CFDictionarySetValue(d, CFSTR(kIOPSBatteryHealthKey),
                         b->health == UXP_HEALTH_DEAD || b->health == UXP_HEALTH_FAILURE ? CFSTR(kIOPSPoorValue)
                         : b->health == UXP_HEALTH_OVERHEAT || b->health == UXP_HEALTH_COLD ||
                                 b->health == UXP_HEALTH_OVER_VOLTAGE ? CFSTR(kIOPSFairValue)
                                                                      : CFSTR(kIOPSGoodValue));
    IOReturn r = IOPSSetPowerSourceDetails(G.source, d);
    CFRelease(d);
    if (r != kIOReturnSuccess)
        say("IOPSSetPowerSourceDetails: %#x", r);
}

static void follow_battery_saver(int on)
{
    char value[16];
    read_switch(LOWPOWER_SWITCH, value, sizeof value);
    if (G.hands_off || !strcmp(value, "off") || on == G.lowpower)
        return;
    const char *argv[] = {"/usr/bin/pmset", "-a", "lowpowermode", on ? "1" : "0", NULL};
    int status = run(argv);
    say("Battery Saver %s: pmset lowpowermode %s (exit %d)", on ? "on" : "off", argv[3], status);
    G.lowpower = status == 0 ? on : -1;
}

static int display_follows(void)
{
    char value[16];
    read_switch(DISPLAY_SWITCH, value, sizeof value);
    return !G.hands_off && !strcmp(value, "on");
}

static void wake_display(const char *why)
{
    IOPMAssertionID id = kIOPMNullAssertionID;
    IOReturn r = IOPMAssertionDeclareUserActivity(CFSTR("the tablet's screen is on"), kIOPMUserActiveLocal, &id);
    say("display wakes (%s): %#x", why, r);
    G.display_asleep = 0;
}

static void screen(const struct uxp_screen *s)
{
    int on = s->interactive != 0;
    if (on == G.screen_on)
        return;
    G.screen_on = on;
    say("the tablet's screen is %s", on ? "on" : "off");
    if (on) {
        G.screen_off_at = 0;
        if (G.display_asleep)
            wake_display("the tablet's screen came on");
    } else {
        G.screen_off_at = time(NULL);
    }
}

/* The drivers' leases while the tablet's screen is off (see the top). A driver without its sysctl (before gp48 or gp56) is said once. */
static const char *const LEASES[] = {"debug.avf_display_lease", "debug.avf_input_standby", "debug.avf_vsock_standby"};

static int set_lease(unsigned i, int ms)
{
    if (!sysctlbyname(LEASES[i], NULL, NULL, &ms, sizeof ms))
        return 0;
    if (!(G.lease_failed & (1 << i)))
        say("%s: %s (a driver without it)", LEASES[i], strerror(errno));
    G.lease_failed |= 1 << i;
    return -1;
}

static void lease(void)
{
    char value[16];
    time_t now = time(NULL);
    if (G.screen_on != 0 || G.hands_off) {
        if (G.leased_at) {
            /* The display's lease runs out by itself (WindowServer may hold it); input and vsock are back to speed at once. */
            set_lease(1, 0);
            set_lease(2, 0);
            say("the tablet's screen is on: the drivers' standby ended");
            G.leased_at = 0;
        }
        return;
    }
    if (G.leased_at == now)
        return;
    read_switch(LEASE_SWITCH, value, sizeof value);
    if (!strcmp(value, "off"))
        return;
    int held = 0;
    for (unsigned i = 0; i < sizeof LEASES / sizeof *LEASES; i++)
        held += set_lease(i, LEASE_MS) == 0;
    if (!G.leased_at && held)
        say("the tablet's screen is off: %d of 3 drivers leased (slow)", held);
    G.leased_at = held ? now : 0;
}

/* Called about once a second: AVFDisplayLink's lease, and the delayed half of the display following the tablet's screen. */
static void tick(void)
{
    lease();
    if (G.screen_on || !G.screen_off_at || G.display_asleep || time(NULL) - G.screen_off_at < DISPLAY_OFF_DELAY_S)
        return;
    G.screen_off_at = 0;
    if (!display_follows())
        return;
    const char *argv[] = {"/usr/bin/pmset", "displaysleepnow", NULL};
    int status = run(argv);
    say("the tablet's screen is off: pmset displaysleepnow (exit %d)", status);
    G.display_asleep = status == 0;
}

static void battery(const struct uxp_battery *b)
{
    int changed = !G.have_last || b->present != G.last.present || b->level != G.last.level || b->status != G.last.status ||
                  b->plugged != G.last.plugged || b->power_save != G.last.power_save || b->health != G.last.health;
    if (changed || G.verbose)
        say("battery %u%% status %u plugged %#x health %u saver %u, %.1f C, %u mV, %d uA, %d uAh, full in %d s, %d cycles",
            b->level, b->status, b->plugged, b->health, b->power_save, b->temperature_dc / 10.0, b->voltage_mv, b->current_ua,
            b->charge_uah, b->time_to_full_s, b->cycle_count);
    publish(b);
    if (!G.have_last || b->power_save != G.last.power_save)
        follow_battery_saver(b->power_save != 0);
    G.last = *b;
    G.have_last = 1;
}

/* Reads exactly N bytes, ticking while it waits. 0: done, -1: closed or failed. */
static int read_full(int fd, void *buffer, size_t n)
{
    char *p = buffer;
    while (n) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int k = poll(&pfd, 1, 1000);
        tick();
        if (k < 0 && errno != EINTR)
            return -1;
        if (k <= 0)
            continue;
        ssize_t got = read(fd, p, n);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            return -1;
        p += got;
        n -= (size_t)got;
    }
    return 0;
}

static void session(int fd)
{
    static unsigned char record[UXP_MAX_RECORD];
    struct uxp_header h;
    struct uxp_hello hello = {0};
    if (read_full(fd, &h, sizeof h) || h.type != UXP_HELLO || h.length < sizeof hello || h.length > UXP_MAX_RECORD ||
        read_full(fd, record, h.length)) {
        say("no hello from the app");
        return;
    }
    memcpy(&hello, record, sizeof hello);
    if (hello.magic != UXP_MAGIC) {
        say("bad hello %#x", hello.magic);
        return;
    }
    say("the app connected (version %u)", hello.version);
    unsigned long records = 0;
    for (;;) {
        if (read_full(fd, &h, sizeof h))
            break;
        if (h.length > UXP_MAX_RECORD) {
            say("record of %u bytes: too long, closing", h.length);
            break;
        }
        if (read_full(fd, record, h.length))
            break;
        records++;
        if (h.type == UXP_BATTERY) {
            struct uxp_battery b;
            memset(&b, 0, sizeof b);
            b.current_ua = INT32_MIN;
            b.charge_uah = b.time_to_full_s = b.cycle_count = -1;
            memcpy(&b, record, h.length < sizeof b ? h.length : sizeof b);
            battery(&b);
        } else if (h.type == UXP_SCREEN) {
            struct uxp_screen s = {0};
            memcpy(&s, record, h.length < sizeof s ? h.length : sizeof s);
            screen(&s);
        } else if (G.verbose) {
            say("record type %u (%u bytes) skipped", h.type, h.length);
        }
    }
    say("the app went away after %lu records", records);
    /* The battery stays as last reported (the app comes back with a new session). A display we put to sleep comes back: nothing
     * would wake it otherwise. */
    if (G.display_asleep)
        wake_display("the app went away");
    G.screen_on = -1;
    G.screen_off_at = 0;
}

static int listen_socket(void)
{
    int s;
    if (G.tcp) {
        s = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in a = {.sin_len = sizeof a, .sin_family = AF_INET, .sin_port = htons((uint16_t)G.port),
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 1))
            return -1;
    } else {
        s = socket(AF_VSOCK, SOCK_STREAM, 0);
        struct sockaddr_vm a = {.svm_len = sizeof a, .svm_family = AF_VSOCK, .svm_port = G.port, .svm_cid = VMADDR_CID_ANY};
        if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 1))
            return -1;
    }
    return s;
}

int main(int argc, char **argv)
{
    int c;
    while ((c = getopt(argc, argv, "p:tnv")) != -1) {
        if (c == 'p')
            G.port = (unsigned)strtoul(optarg, NULL, 10);
        else if (c == 't')
            G.tcp = 1;
        else if (c == 'n')
            G.hands_off = 1;
        else if (c == 'v')
            G.verbose = 1;
        else {
            fprintf(stderr, "usage: ddpowerd [-p PORT] [-t] [-n] [-v]\n");
            return 2;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stderr, NULL, _IOLBF, 0);
    int s = listen_socket();
    if (s < 0) {
        say("listen on %s port %u: %s", G.tcp ? "TCP" : "vsock", G.port, strerror(errno));
        return 1;
    }
    say("listening on %s port %u", G.tcp ? "127.0.0.1 TCP" : "vsock", G.port);
    for (;;) {
        struct pollfd pfd = {.fd = s, .events = POLLIN};
        int k = poll(&pfd, 1, 1000);
        tick();
        if (k <= 0)
            continue;
        int fd = accept(s, NULL, NULL);
        if (fd < 0)
            continue;
        session(fd);
        close(fd);
    }
}
