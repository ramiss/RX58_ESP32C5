// SPDX-License-Identifier: GPL-3.0-only
// Firmware update over Wi-Fi (README "Updating over Wi-Fi", datasheet 7.5).
//
// Update mode is a separate boot: the receiver's radio setup (src/rf_min.c)
// and a Wi-Fi access point can't share the radio, so a request restarts the
// C5 and the next boot runs updater_main() instead of the receiver. It brings
// up the access point RX58-XXXX (WPA2, UPDATER_PASSWORD) with a page at
// http://192.168.4.1 that takes the release's RX58_ESP32C5-firmware.bin.
//
// This file and updater.c are the owner's own code (nothing from C5VRX /
// esp-sdr), so they may be reused in the owner's MIT hosts.
#pragma once

#include <stdbool.h>

#define UPDATER_PASSWORD   "rx58update"
#define UPDATER_TIMEOUT_S  600        // no upload for 10 min: back to the receiver
#define UPDATER_QUICK_BOOTS 4         // this many boots, each within...
#define UPDATER_QUICK_BOOT_S 5        // ...this many seconds of the last: update mode

// Normal boot, after bus_init(): true if this boot should run update mode,
// either because the last run asked for it (updater_restart_into) or because
// this is the UPDATER_QUICK_BOOTS-th power-on/reset in quick succession
// (4, not 3: a USB-powered receiver gets replugged by accident). Counts
// boots in NVS; a background task clears the count after
// UPDATER_QUICK_BOOT_S seconds. (Not the BOOT button: GPIO28 is an I/Q
// capture lane.)
bool updater_boot_check(void);

// Restart into update mode. The caller stops the radio first.
void updater_restart_into(void) __attribute__((noreturn));

// The receiver is working (first readings): keep a freshly updated image
// (rollback, sdkconfig.defaults). Cheap after the first call.
void updater_mark_valid(void);

// Update mode. Expects bus_init() done and the USB console driver installed.
// Never returns: it restarts into the receiver when done, cancelled or idle.
void updater_main(void) __attribute__((noreturn));
