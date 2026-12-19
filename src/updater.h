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
#include <stddef.h>
#include <stdint.h>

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

// The last run asked for bus-update mode (src/bus_update.c). Call before
// bus_init() and before updater_boot_check(), which clears the request.
bool updater_bus_requested(void);

// Restart into update mode: over Wi-Fi, or over the bus (src/bus_update.c).
// The caller stops the radio first.
void updater_restart_into(bool bus) __attribute__((noreturn));

// The receiver is working (first readings): keep a freshly updated image
// (rollback, sdkconfig.defaults). Cheap after the first call.
void updater_mark_valid(void);

// Update mode. Expects bus_init() done and the USB console driver installed.
// Never returns: it restarts into the receiver when done, cancelled or idle.
void updater_main(void) __attribute__((noreturn));

// ---- Shared with bus-update mode (src/bus_update.c) ----

// Start of an image (its first block): NULL if it is this firmware's
// application image, else why not.
const char *updater_check_image(const uint8_t *b, size_t n, size_t total);
// INFO byte 10 in update mode (datasheet 9.1).
enum { UPD_WAITING = 0, UPD_CONNECTED = 1, UPD_RECEIVING = 2, UPD_VERIFYING = 3, UPD_DONE = 4, UPD_ERROR = 0xFF };
// INFO (block 0) in update mode, 16 bytes; progress 0-1000. RAM only.
size_t updater_info_block(uint8_t *b, uint8_t state, uint16_t progress);
// CRC-16/CCITT-FALSE, as the receiver's blocks (datasheet 8). RAM only.
uint16_t updater_crc16(const uint8_t *p, size_t n);
