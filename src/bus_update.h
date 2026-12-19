// SPDX-License-Identifier: GPL-3.0-only
// Firmware update over the 3-wire bus (datasheet 7.6): the host writes the
// image block by block. No Wi-Fi and no radio. Like the Wi-Fi update
// (updater.h) it is a separate boot, entered with EXT UPDATE = 0xB108.
//
// The owner's own code (nothing from C5VRX / esp-sdr), as updater.c.
#pragma once

#define BUS_UPDATE_TIMEOUT_S 60       // no write to 0x0C/0x0D this long: back to the receiver

// Bus-update mode. Expects bus_init(true) done and the USB console driver
// installed. Never returns: it restarts into the receiver.
void bus_update_main(void) __attribute__((noreturn));
