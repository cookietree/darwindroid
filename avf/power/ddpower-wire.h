/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ddpower-wire.h: the tablet's battery and screen for the guest, over one AF_VSOCK stream (avf/docs/reports/battery.md).
 *
 * The guest daemon (guest/ddpowerd.c, a root LaunchDaemon) listens on UXP_PORT and the DarwinDroid app (GuestPower.java) connects, as for
 * the sound and the network: AVF lets an app connect only. The app speaks first and alone: a hello, then a record whenever the
 * tablet's state changes and every UXP_REFRESH_S seconds while the battery discharges (for the time remaining). Each record is a
 * header and LENGTH bytes; a reader takes the fields it knows from the front of a longer record and zeroes those missing from a
 * shorter one, so either side may grow a record without a new version. Little endian.
 */
#ifndef DDPOWER_WIRE_H
#define DDPOWER_WIRE_H

#include <stdint.h>

#define UXP_PORT 5400               /* GPU 5100-5116, audio 5200, network 5300, clipboard 5410 */
#define UXP_MAGIC 0x57505855u       /* "UXPW" */
#define UXP_VERSION 1
#define UXP_MAX_RECORD 4096
#define UXP_REFRESH_S 30

enum uxp_type {
    UXP_HELLO = 1,                  /* struct uxp_hello, first */
    UXP_BATTERY = 2,                /* struct uxp_battery */
    UXP_SCREEN = 3,                 /* struct uxp_screen */
};

enum uxp_status {                   /* android.os.BatteryManager.BATTERY_STATUS_* */
    UXP_STATUS_UNKNOWN = 1,
    UXP_STATUS_CHARGING = 2,
    UXP_STATUS_DISCHARGING = 3,
    UXP_STATUS_NOT_CHARGING = 4,    /* plugged in but held (Samsung's battery protection stops at 80 or 85 %) */
    UXP_STATUS_FULL = 5,
};

enum uxp_plugged {                  /* bits */
    UXP_PLUGGED_AC = 1,
    UXP_PLUGGED_USB = 2,
    UXP_PLUGGED_WIRELESS = 4,
    UXP_PLUGGED_DOCK = 8,
};

enum uxp_health {                   /* android.os.BatteryManager.BATTERY_HEALTH_* */
    UXP_HEALTH_UNKNOWN = 1,
    UXP_HEALTH_GOOD = 2,
    UXP_HEALTH_OVERHEAT = 3,
    UXP_HEALTH_DEAD = 4,
    UXP_HEALTH_OVER_VOLTAGE = 5,
    UXP_HEALTH_FAILURE = 6,
    UXP_HEALTH_COLD = 7,
};

struct uxp_header {
    uint32_t type;
    uint32_t length;                /* of what follows, at most UXP_MAX_RECORD */
};

struct uxp_hello {
    uint32_t magic;
    uint32_t version;
};

struct uxp_battery {
    uint8_t present;                /* 0: no battery (the guest then publishes none) */
    uint8_t level;                  /* 0..100 % */
    uint8_t status;                 /* enum uxp_status */
    uint8_t plugged;                /* enum uxp_plugged bits, 0 on battery */
    uint8_t health;                 /* enum uxp_health */
    uint8_t power_save;             /* Android's Battery Saver is on */
    uint8_t reserved[2];
    int16_t temperature_dc;         /* 0.1 degree Celsius */
    uint16_t voltage_mv;
    int32_t current_ua;             /* into the battery (+) or out of it (-), INT32_MIN when unknown */
    int32_t charge_uah;             /* what is left, -1 when unknown */
    int32_t time_to_full_s;         /* Android's estimate while charging, -1 when unknown */
    int32_t cycle_count;            /* -1 when unknown */
};

struct uxp_screen {
    uint8_t interactive;            /* the tablet's screen is on */
    uint8_t reserved[3];
};

#endif
