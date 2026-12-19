// SPDX-License-Identifier: GPL-3.0-only
//
// Firmware update over the 3-wire bus: see bus_update.h and datasheet 7.6.
// The owner's own code (nothing from C5VRX / esp-sdr).
//
// Two sides share the state below:
//   - the SPI interrupt (on_write, build_block) takes the host's control and
//     data writes and answers status reads. It also runs while flash is
//     being written (bus_init(true)), so everything it touches is in RAM:
//     no const tables, no strings, no switch (jump tables land in flash).
//   - the task does the slow work, one job at a time: check and write a
//     block, or verify the finished image.
// Ownership: while s_job is set the task owns the update and the interrupt
// only notes an ABORT (s_abort). While it is clear the interrupt owns it.

#include "bus_update.h"
#include "dlboot.h"
#include "regs.h"
#include "rssi_out.h"
#include "rx5808_bus.h"
#include "updater.h"

#include <stdio.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define BLOCK_BYTES  4096u
#define BLOCK_WORDS  (BLOCK_BYTES / 2u)
#define DONE_HOLD_US 1500000           // report "done" this long, then restart

// Control register 0x0D, D19-D16.
enum { OP_SIZE_LO = 1, OP_SIZE_HI = 2, OP_CRC_LO = 3, OP_CRC_HI = 4, OP_BLOCK_START = 5, OP_BLOCK_COMMIT = 6,
       OP_FINISH = 7, OP_ABORT = 8 };
// Status byte 1.
enum { ST_SETUP = 0, ST_READY = 1, ST_WRITING = 2, ST_REJECTED = 3, ST_VERIFYING = 4, ST_DONE = 5, ST_FAILED = 6 };
// Status byte 2.
enum { E_NONE = 0, E_SIZE = 1, E_BEGIN = 2, E_WRITE = 3, E_BLOCK = 4, E_IMAGE_CRC = 5, E_IMAGE = 6 };

typedef enum { JOB_NONE, JOB_BLOCK, JOB_FINISH } job_t;
typedef enum { BLK_NONE, BLK_OPEN, BLK_SKIP } blk_t;   // SKIP: an index already written

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint8_t s_state = ST_SETUP, s_error = E_NONE;
static volatile job_t s_job;
static volatile bool s_abort;           // ABORT arrived while the task had a job
static volatile bool s_touched;         // a 0x0C/0x0D write arrived (idle timeout)
static uint8_t s_seen;                  // which of ops 1-4 arrived (bits 0-3)
static uint32_t s_size, s_crc, s_written, s_max_size;
static blk_t s_blk;
static uint32_t s_words;                // data words of the open block (may exceed BLOCK_WORDS)
static uint16_t s_block_crc;
static union {
    uint16_t w[BLOCK_WORDS];
    uint8_t b[BLOCK_BYTES];
} s_buf __attribute__((aligned(4)));

// Task only.
static const esp_partition_t *s_part;
static esp_ota_handle_t s_ota;
static bool s_ota_open;

// --------------------------------------------------------- interrupt side

static IRAM_ATTR void reset_update(void)
{
    s_state = ST_SETUP;
    s_error = E_NONE;
    s_seen = 0;
    s_size = s_crc = s_written = 0;
    s_blk = BLK_NONE;
    s_words = 0;
    s_abort = false;
}

static IRAM_ATTR void reject_block(void)
{
    s_blk = BLK_NONE;
    s_state = ST_REJECTED;
    s_error = E_BLOCK;
}

static IRAM_ATTR void control(uint32_t op, uint32_t v)
{
    if (op == OP_ABORT) {
        if (s_state == ST_DONE) return;                 // the new firmware is already selected
        if (s_job != JOB_NONE) s_abort = true;
        else reset_update();
        return;
    }
    if (s_job != JOB_NONE) return;                      // writing or verifying: ignored
    if (s_state == ST_SETUP) {
        if (op == OP_SIZE_LO) s_size = (s_size & 0xffff0000u) | v;
        else if (op == OP_SIZE_HI) s_size = (s_size & 0xffffu) | (v << 16);
        else if (op == OP_CRC_LO) s_crc = (s_crc & 0xffff0000u) | v;
        else if (op == OP_CRC_HI) s_crc = (s_crc & 0xffffu) | (v << 16);
        else return;
        s_seen |= (uint8_t)(1u << (op - OP_SIZE_LO));
        if (s_seen != 0xfu) return;
        if (s_size == 0 || s_size > s_max_size) {
            s_state = ST_FAILED;
            s_error = E_SIZE;
        } else {
            s_state = ST_READY;
        }
        return;
    }
    if (s_state != ST_READY && s_state != ST_REJECTED) return;
    if (op == OP_BLOCK_START) {
        const uint32_t next = (s_written + BLOCK_BYTES - 1u) / BLOCK_BYTES;
        if (v > next || (v == next && s_written >= s_size)) { reject_block(); return; }
        s_blk = v < next ? BLK_SKIP : BLK_OPEN;
        s_words = 0;
        s_state = ST_READY;
        s_error = E_NONE;
    } else if (op == OP_BLOCK_COMMIT) {
        if (s_blk == BLK_NONE) { reject_block(); return; }   // its BLOCK_START was lost
        const bool skip = s_blk == BLK_SKIP;
        s_blk = BLK_NONE;
        if (skip) return;
        s_block_crc = (uint16_t)v;
        s_state = ST_WRITING;
        s_job = JOB_BLOCK;
    } else if (op == OP_FINISH) {
        if (s_written != s_size) { reject_block(); return; }
        s_blk = BLK_NONE;
        s_error = E_NONE;
        s_state = ST_VERIFYING;
        s_job = JOB_FINISH;
    }
}

// Writes to 0x0C and 0x0D, from regs_write() in the SPI interrupt.
static IRAM_ATTR void on_write(uint32_t addr, uint32_t data)
{
    s_touched = true;
    const uint32_t op = data >> 16, v = data & 0xffffu;
    portENTER_CRITICAL_SAFE(&s_mux);
    if (addr == REG_UPDATE_CTRL) {
        control(op, v);
    } else if (op == 0 && s_job == JOB_NONE && s_blk == BLK_OPEN) {
        if (s_words < BLOCK_WORDS) s_buf.w[s_words] = (uint16_t)v;
        if (s_words <= BLOCK_WORDS) s_words++;          // one past the end = too long
    }
    portEXIT_CRITICAL_SAFE(&s_mux);
}

static IRAM_ATTR uint8_t info_state(void)
{
    if (s_state == ST_SETUP) return UPD_WAITING;
    if (s_state == ST_VERIFYING) return UPD_VERIFYING;
    if (s_state == ST_DONE) return UPD_DONE;
    if (s_state == ST_FAILED) return UPD_ERROR;
    return UPD_RECEIVING;
}

// Block builder (SPI interrupt): INFO, and Block 4 = the update's status.
static IRAM_ATTR size_t build_block(uint32_t select, uint8_t *b)
{
    const uint32_t block = select & READ_BLOCK_MASK;
    if (block == 0) {
        // The image is at most one 3 MB slot, so * 1000 fits 32 bits.
        return updater_info_block(b, info_state(), s_size ? (uint16_t)(s_written * 1000u / s_size) : 0);
    }
    if (block != 4) return 0;
    const uint32_t written = s_written, next = (written + BLOCK_BYTES - 1u) / BLOCK_BYTES;
    size_t i = 0;
    b[i++] = 0xC5;
    b[i++] = s_state;
    b[i++] = s_error;
    b[i++] = 0;
    b[i++] = (uint8_t)written;
    b[i++] = (uint8_t)(written >> 8);
    b[i++] = (uint8_t)(written >> 16);
    b[i++] = (uint8_t)(written >> 24);
    b[i++] = (uint8_t)next;
    b[i++] = (uint8_t)(next >> 8);
    b[i++] = 0;
    b[i++] = 0;
    b[i++] = 0;
    b[i++] = 0;
    const uint16_t c = updater_crc16(b, i);
    b[i++] = (uint8_t)c;
    b[i++] = (uint8_t)(c >> 8);
    return i;
}

// -------------------------------------------------------------- task side

// End the current job. An ABORT that arrived meanwhile wins.
static void job_done(uint8_t state, uint8_t error, uint32_t written)
{
    portENTER_CRITICAL(&s_mux);
    if (s_abort && state != ST_DONE) {
        reset_update();
    } else {
        s_written = written;
        s_error = error;
        s_state = state;
    }
    s_job = JOB_NONE;
    portEXIT_CRITICAL(&s_mux);
}

static void close_ota(void)
{
    if (s_ota_open) (void)esp_ota_abort(s_ota);
    s_ota_open = false;
}

static void fail(uint8_t error, const char *why)
{
    printf("ERR bus update: %s\n", why);
    close_ota();
    job_done(ST_FAILED, error, s_written);
}

static void write_block(void)
{
    const uint32_t at = s_written, left = s_size - at;
    const uint32_t len = left < BLOCK_BYTES ? left : BLOCK_BYTES;
    if (s_words != (len + 1u) / 2u || updater_crc16(s_buf.b, len) != s_block_crc) {
        printf("ERR bus update: block %lu rejected (%lu words, %lu expected)\n", (unsigned long)(at / BLOCK_BYTES),
               (unsigned long)s_words, (unsigned long)((len + 1u) / 2u));
        job_done(ST_REJECTED, E_BLOCK, at);
        return;
    }
    if (at == 0) {
        close_ota();                                   // left over from an aborted update
        const char *why = updater_check_image(s_buf.b, len, s_size);
        if (why) { fail(E_IMAGE, why); return; }
        // A fresh image still on probation (rollback) can't start an update.
        updater_mark_valid();
        if (esp_ota_begin(s_part, OTA_WITH_SEQUENTIAL_WRITES, &s_ota) != ESP_OK) {
            fail(E_BEGIN, "could not start writing");
            return;
        }
        s_ota_open = true;
        printf("OK bus update: receiving %lu bytes into %s\n", (unsigned long)s_size, s_part->label);
    }
    const esp_err_t err = esp_ota_write(s_ota, s_buf.b, len);
    if (err != ESP_OK) { fail(E_WRITE, esp_err_to_name(err)); return; }
    job_done(ST_READY, E_NONE, at + len);
}

static void finish(void)
{
    // What is in flash, against the CRC-32 the host announced.
    uint32_t crc = 0;
    for (uint32_t at = 0; at < s_size; at += BLOCK_BYTES) {
        const uint32_t n = s_size - at < BLOCK_BYTES ? s_size - at : BLOCK_BYTES;
        if (esp_partition_read(s_part, at, s_buf.b, n) != ESP_OK) { fail(E_WRITE, "reading back failed"); return; }
        crc = esp_rom_crc32_le(crc, s_buf.b, n);
    }
    if (crc != s_crc) { fail(E_IMAGE_CRC, "image CRC-32 mismatch"); return; }
    esp_err_t err = esp_ota_end(s_ota);                // frees the handle in every case
    s_ota_open = false;
    if (err != ESP_OK) { fail(E_IMAGE, esp_err_to_name(err)); return; }
    if (s_abort) { job_done(ST_SETUP, E_NONE, 0); return; }
    err = esp_ota_set_boot_partition(s_part);
    if (err != ESP_OK) { fail(err == ESP_ERR_OTA_VALIDATE_FAILED ? E_IMAGE : E_WRITE, esp_err_to_name(err)); return; }
    job_done(ST_DONE, E_NONE, s_size);
    printf("OK bus update: done, restarting into the new firmware\n");
}

static void leave(const char *why) __attribute__((noreturn));
static void leave(const char *why)
{
    printf("OK bus-update mode: %s, restarting into the receiver\n", why);
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(20));
    esp_restart();
}

static void print_status(void)
{
    bus_stats_t st;
    bus_stats(&st, false);
    printf("OK bus-update state=%u error=%u written=%lu size=%lu words=%lu slot=%s frames=%lu short=%lu overruns=%lu\n",
           s_state, s_error, (unsigned long)s_written, (unsigned long)s_size, (unsigned long)s_words,
           esp_ota_get_running_partition()->label, (unsigned long)st.frames, (unsigned long)st.short_frames,
           (unsigned long)st.overruns);
}

static void update_task(void *arg)
{
    (void)arg;
    int64_t last_write = esp_timer_get_time(), restart_at = 0;
    for (;;) {
        if (s_job == JOB_BLOCK) write_block();
        else if (s_job == JOB_FINISH) finish();
        const int64_t now = esp_timer_get_time();
        if (s_state == ST_DONE) {
            if (!restart_at) restart_at = now + DONE_HOLD_US;
            else if (now >= restart_at) leave("update done");
        }
        // Console once per ms (CLAUDE.md): B = ROM loader, C = leave, ? = status.
        uint8_t buf[16];
        const int n = usb_serial_jtag_read_bytes(buf, sizeof buf, 0);
        for (int i = 0; i < n; ++i) {
            if (buf[i] == DLBOOT_KEY) dlboot_reboot();
            if (buf[i] == 'C' && s_state != ST_DONE) leave("cancelled from the console");
            if (buf[i] == '?') print_status();
        }
        if (regs_take_update_request() == UPDATE_LEAVE && s_state != ST_DONE) leave("cancelled by the host");
        if (s_touched) {
            s_touched = false;
            last_write = now;
        }
        if (s_state != ST_DONE && now - last_write > (int64_t)BUS_UPDATE_TIMEOUT_S * 1000000)
            leave("no update writes for 60 s");
        vTaskDelay(1);
    }
}

void bus_update_main(void)
{
    s_part = esp_ota_get_next_update_partition(NULL);
    s_max_size = s_part ? s_part->size : 0;            // no slot: every size is refused (error 1)
    bus_set_block_builder(build_block, 0);
    regs_set_update_cb(on_write);
    if (rssi_out_init() == ESP_OK) rssi_out_set(0);    // the RX5808 no-signal level
    printf("OK bus-update mode (firmware %s)\n", esp_app_get_description()->version);
    printf("OK bus filters %u\n", bus_filters(7u));
    // Its own task: esp_ota_end() needs more stack than the main task has.
    if (xTaskCreate(update_task, "busupdate", 8192, NULL, 2, NULL) != pdPASS) leave("out of memory");
    for (;;) vTaskDelay(portMAX_DELAY);
}
