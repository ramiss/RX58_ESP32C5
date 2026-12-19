// SPDX-License-Identifier: GPL-3.0-only
// RX5808 / RTC6715 register file and the EXT register state
// (docs/RX58_ESP32C5_SPI_Interface.md, sections 4 and 7).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define REG_SYNTH_A    0x0
#define REG_SYNTH_B    0x1
#define REG_POWER      0xA
#define REG_UPDATE_DATA 0xC          // bus-update mode only (section 7.6); else stored
#define REG_UPDATE_CTRL 0xD          // bus-update mode only (section 7.6); else stored
#define REG_EXT        0xE
#define REG_STATE      0xF

#define REGS_IDENTIFY  0xC500Cu      // 0xC5 + interface version 0.12 (section 7.3)
#define REGS_MIN_MHZ   5180u
#define REGS_MAX_MHZ   5945u
#define REGS_SLOTS     8

// EXT sub-registers (section 7.2).
#define EXT_MODE          0x0
#define EXT_SLOT1         0x1         // .. 0x8
#define EXT_RSSI_PIN_SLOT 0x9
#define EXT_GAIN          0xA
#define EXT_READ_SELECT   0xB
#define EXT_OPTIONS       0xC
#define EXT_UPDATE        0xD         // UPDATE_MAGIC / UPDATE_MAGIC_BUS = enter update mode, 0 = leave it
#define EXT_SCAN          0xE         // band-scan parameter: D15-D12 param, D11-D0 value
#define EXT_NOP           0xF

#define UPDATE_MAGIC      0xB007u     // over Wi-Fi (section 7.5)
#define UPDATE_MAGIC_BUS  0xB108u     // over the 3-wire bus (section 7.6)

// EXT SCAN parameters (section 7.2). Frequencies as MHz - 5000.
#define SCAN_P_START      0
#define SCAN_P_END        1
#define SCAN_P_STEP       2
#define SCAN_MHZ_BASE     5000u
#define SCAN_MIN_MHZ      5180u
#define SCAN_MAX_MHZ      5945u
#define SCAN_MAX_STEP     16u
#define SCAN_MAX_BINS     (SCAN_MAX_MHZ - SCAN_MIN_MHZ + 1u)   // 766 at a 1 MHz step

#define MODE_RX5808       0
#define MODE_MULTI        1
#define MODE_VIDEO        2
#define MODE_SCAN         3           // band-scan mode (section 9.4)
#define MODE_UPDATE       4           // INFO only: firmware update mode (section 7.5)

// INFO capability bits (section 9.1, byte 3).
#define CAP_VIDEO         0x01
#define CAP_MULTI         0x02
#define CAP_FAST_READ     0x04
#define CAP_READ_BACK     0x08
#define CAP_UPDATE        0x10        // EXT UPDATE (Wi-Fi firmware update)
#define CAP_SCAN          0x20        // band-scan mode, Block 3
#define CAP_BUS_UPDATE    0x40        // firmware update over the bus, Block 4

#define OPT_SMOOTHING     0x1         // median of 3, default on

// READ_SELECT value: block 0-4, | READ_REARM = re-arm the last snapshot,
// D15-D8 = page (paged blocks: Block 3). Block 4 exists in bus-update mode.
#define READ_REARM        0x80
#define READ_BLOCK_MASK   0x7f
#define READ_PAGE_SHIFT   8

typedef struct {
    uint8_t mode;                     // requested mode (MODE_*)
    uint16_t slot_mhz[REGS_SLOTS];    // 0 = slot off
    uint8_t pin_slot;                 // 1-8
    uint8_t gain;                     // 0 = firmware default
    uint8_t options;                  // OPT_*
    uint16_t scan_start, scan_end;    // MHz; scan_end is on the step grid
    uint8_t scan_step;                // MHz, 1-16
} ext_state_t;

void regs_reset(void);
// Store a write (any context, incl. ISRs). Returns true if it changes what
// the receiver should do (frequency, power, EXT state), see
// regs_take_changes(). EXT writes (address 0x0E) are decoded here; a
// READ_SELECT write calls the select callback (in the caller's context).
bool regs_write(uint32_t addr, uint32_t data);
// The read-back value (datasheet 5.2).
uint32_t regs_read(uint32_t addr);

// Called from regs_write() for READ_SELECT (in the SPI interrupt).
typedef void (*regs_select_cb_t)(uint32_t value);
void regs_set_select_cb(regs_select_cb_t cb);
// Bus-update mode only: called (in the SPI interrupt, possibly while flash is
// busy: RAM only) for writes to REG_UPDATE_DATA and REG_UPDATE_CTRL. Without
// a callback those registers are plain storage, as in every other mode.
typedef void (*regs_update_cb_t)(uint32_t addr, uint32_t data);
void regs_set_update_cb(regs_update_cb_t cb);
// esp_timer time of the last MODE write that changed the mode.
int64_t regs_mode_write_us(void);

// Decoded state for the radio task. regs_mhz() = 0 if register 0x01
// decodes to a frequency outside REGS_MIN_MHZ..REGS_MAX_MHZ.
uint32_t regs_mhz(void);
bool regs_powered_down(void);
void regs_ext(ext_state_t *out);
// True once after any write that changed the frequency, power or EXT state.
bool regs_take_changes(void);

// The last EXT UPDATE request, once: UPDATE_ENTER (value UPDATE_MAGIC),
// UPDATE_ENTER_BUS (UPDATE_MAGIC_BUS), UPDATE_LEAVE (value 0) or UPDATE_NONE.
// Other values are ignored.
#define UPDATE_NONE  0
#define UPDATE_ENTER 1
#define UPDATE_LEAVE 2
#define UPDATE_ENTER_BUS 3
int regs_take_update_request(void);

// RX5808 register 0x01 encoding, as hosts compute it.
uint32_t regs_encode_mhz(uint32_t mhz);
