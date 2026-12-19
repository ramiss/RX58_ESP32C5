// SPDX-License-Identifier: GPL-3.0-only
//
// The receiver: one firmware, four modes (datasheet 7.4). RX5808 mode,
// multi-channel mode and band-scan mode all run on the hop engine's 10-bit
// RF-dump snapshots (src/hop_engine.c), so a switch between them is a change
// of what the next step measures: in place, no restart.
// Band-scan mode: one retune per bin from START to END, fine meter, peak and
// mean per bin over the host's interval (Block 3, section 9.4).
// Video mode (Phase D) is not built yet; INFO reports no video capability
// and a MODE = 2 request is ignored.
//
// RX5808 mode: one channel (register 0x01), no retune between readings;
//   each reading is the mean of N snapshots (default 4, ~4400 readings/s).
// Multi-channel mode: hop_cycle() over the active slots (~1 kHz each with 8).
//
// Every reading is referred to the input (input_level(): gain-independent),
// then goes through the optional median-of-3 (OPTIONS bit 0) into the slot's
// peak-hold; the RSSI-pin slot drives the PWM. A READ_SELECT
// request snapshots a block in the SPI interrupt (receiver_block()).

#include "receiver.h"
#include "hop_engine.h"
#include "rssi_out.h"
#include "rx5808_bus.h"

#include <string.h>

#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

// CAP_* bits: regs.h (shared with src/updater.c's INFO).
#define INFO_POWERED_DOWN 0x01
#define INFO_SWITCHING    0x02
#define INFO_OVERLOAD     0x04

static hop_config_t s_cfg = {
    .gain = RX_DEFAULT_GAIN,
    .skip = HOP_SKIP_CKGEN | HOP_SKIP_FREQMEM,   // README "Phase B2 results"
    .lo_side = -1,
    .mirrored = 1,
    .samples = 256,
};

static volatile uint8_t s_mode = MODE_RX5808;
static volatile bool s_powered_down;
static volatile uint16_t s_mhz;                  // RX5808 mode: tuned
static volatile uint8_t s_active_mask = 0x01;    // PEAKS / INFO slot mask
static volatile uint8_t s_pin_slot = 1;
static unsigned s_per_reading = 4;
static bool s_retune;                            // RX5808 mode: next step retunes
static int64_t s_tune_us;
static bool s_retuned;
static uint32_t s_switches, s_last_switch_us;
static volatile uint32_t s_rate;
static uint32_t s_rate_count;
static int64_t s_rate_t0;

// Per-slot peak-hold (section 9.2), shared with the SPI interrupt.
typedef struct {
    uint16_t peak, latest;
    int64_t peak_t;
    bool valid, clipped;
} peak_t;
static peak_t s_pk[REGS_SLOTS];
static volatile bool s_missed = true;            // readings missed since the last PEAKS (power-on)
static volatile bool s_overload;                 // clipping since the last INFO
static uint16_t s_pk_seq;
static portMUX_TYPE s_pk_mux = portMUX_INITIALIZER_UNLOCKED;

// Median-of-3 history per slot.
static uint16_t s_hist[REGS_SLOTS][3];
static uint8_t s_hist_n[REGS_SLOTS];
static bool s_smoothing = true;
// Multi-channel mode: the frequency each slot is measured at (applied by
// apply_changes()). A PEAKS snapshot compares it with the register file to
// spot a slot whose retune has not taken effect yet (section 9.2).
static volatile uint16_t s_applied_mhz[REGS_SLOTS];

// ---- Band scan (section 9.4) ---------------------------------------------
// One retune per bin, fine meter (3.75 MHz noise bandwidth), 512 samples.
// Two accumulator sets: the radio task fills the working one; a READ_SELECT
// = 3 request (SPI interrupt) freezes it and swaps. Instead of clearing a
// set in the interrupt, each bin carries the generation it was written in;
// bins from older generations read as "no reading".
#define SCAN_SAMPLES    512
#define SCAN_PER_STEP   16              // bins per receiver_step (~2.5 ms)
// 1/16 dB at count 0 (-55 dBFS input-referred). Derived from measured data,
// not guessed: the RSSI meter's floor is ~864 (-46, C3/C4); the fine bin is
// 1/4 as wide (3.75 vs 15 MHz ENBW), so its floor is 6 dB lower, ~768 ->
// count 12. The clip level, ~1744 (+9), lands at count 255. CW tones read
// the same on both meters (the +12.04 dB in RSSI_OFFSET_FINE).
#define SCAN_OFFSET     720
#define SCAN_HDR        10
#define SCAN_PAGE_BINS  26              // (64 - 10 - 2) / 2
#define SCAN_PAGE_LEN   64
#define SCAN_F_MISSED   0x01
#define SCAN_F_CLIPPED  0x02
#define SCAN_F_FIRST    0x04

typedef struct {
    uint32_t sum;                       // 1/16 dB
    uint16_t peak, n, gen;
} scan_acc_t;
static scan_acc_t s_scan_acc[2][SCAN_MAX_BINS];
// Working interval (task writes, ISR swaps; under s_pk_mux).
static uint8_t s_scan_work;             // working set index
static uint16_t s_scan_gen = 1;         // working set's generation
static uint16_t s_scan_start = 5181, s_scan_bins = 383;
static uint8_t s_scan_step = 2;
static uint16_t s_scan_passes;
static bool s_scan_clip, s_scan_missed = true, s_scan_first = true;
static unsigned s_scan_pos;             // next bin (task only)
static uint16_t s_scan_last[SCAN_MAX_BINS]; // this pass's readings, 0 = none (task only)
static uint16_t s_scan_seq;
// Frozen snapshot (ISR only, built on a request).
static struct {
    bool valid;
    uint8_t set, step, passes, flags;
    uint16_t gen, start, bins, seq;
} s_fz;

static void reset_slot_state(void)
{
    portENTER_CRITICAL(&s_pk_mux);
    memset(s_pk, 0, sizeof s_pk);
    s_missed = true;
    portEXIT_CRITICAL(&s_pk_mux);
    memset(s_hist_n, 0, sizeof s_hist_n);
}

// One slot moved to another frequency (multi-channel mode): drop its peak,
// latest reading and median history, flag the interval (section 9.2).
static void reset_one_slot(unsigned s)
{
    portENTER_CRITICAL(&s_pk_mux);
    memset(&s_pk[s], 0, sizeof s_pk[s]);
    s_missed = true;
    portEXIT_CRITICAL(&s_pk_mux);
    s_hist_n[s] = 0;
}

// New scan range/step, or entering scan mode: start the sweep again with an
// empty working interval.
static void scan_reset(const ext_state_t *e, bool entering)
{
    portENTER_CRITICAL(&s_pk_mux);
    s_scan_start = e->scan_start;
    s_scan_step = e->scan_step;
    s_scan_bins = (uint16_t)((e->scan_end - e->scan_start) / e->scan_step + 1u);
    if (s_scan_bins > SCAN_MAX_BINS) s_scan_bins = SCAN_MAX_BINS;
    s_scan_gen++;                       // older bins read as "no reading"
    if (!s_scan_gen) s_scan_gen = 1;
    s_scan_passes = 0;
    s_scan_clip = false;
    s_scan_missed = true;
    if (entering) {
        s_scan_first = true;
        s_scan_seq = 0;
        s_fz.valid = false;
    }
    portEXIT_CRITICAL(&s_pk_mux);
    s_scan_pos = 0;
    memset(s_scan_last, 0, sizeof s_scan_last);
}

static void scan_record(unsigned bin, uint16_t v, bool clip)
{
    portENTER_CRITICAL(&s_pk_mux);
    scan_acc_t *a = &s_scan_acc[s_scan_work][bin];
    if (a->gen != s_scan_gen) {
        a->gen = s_scan_gen;
        a->sum = 0;
        a->n = 0;
        a->peak = 0;
    }
    if (a->n < 0xffffu) {
        a->sum += v;
        a->n++;
    }
    if (v > a->peak) a->peak = v;
    if (clip) s_scan_clip = true;
    portEXIT_CRITICAL(&s_pk_mux);
}

// A meter reading (16 * (dBFS + 100) at gain g) referred to the input: as
// it would read at RX_REF_GAIN. 0 stays 0 ("no reading").
static uint16_t input_level_at(uint16_t raw, uint8_t g)
{
    if (!raw) return 0;
    const int32_t v = (int32_t)raw + 16 * ((int32_t)RX_REF_GAIN - (int32_t)g);
    return (uint16_t)(v < 1 ? 1 : v > 0xffff ? 0xffff : v);
}

static uint16_t input_level(uint16_t raw) { return input_level_at(raw, s_cfg.gain); }

static uint16_t smooth(unsigned slot, uint16_t v)
{
    if (!s_smoothing) return v;
    uint16_t *h = s_hist[slot];
    h[0] = h[1];
    h[1] = h[2];
    h[2] = v;
    if (s_hist_n[slot] < 3) { s_hist_n[slot]++; return v; }
    const uint16_t a = h[0], b = h[1], c = h[2];
    return a > b ? (b > c ? b : (a > c ? c : a)) : (a > c ? a : (b > c ? c : b));
}

static void record(unsigned slot, uint16_t rssi, uint8_t clip, int64_t t)
{
    portENTER_CRITICAL(&s_pk_mux);
    peak_t *p = &s_pk[slot];
    // age_us counts from the FIRST reading equal to the peak: replace only
    // on a strictly higher value.
    if (!p->valid || rssi > p->peak) { p->peak = rssi; p->peak_t = t; }
    p->latest = rssi;
    p->valid = true;
    if (clip) { p->clipped = true; s_overload = true; }
    portEXIT_CRITICAL(&s_pk_mux);
    if (slot == (unsigned)s_pin_slot - 1u || s_mode == MODE_RX5808) rssi_out_set(rssi);
    s_rate_count++;
}

static void tune(uint16_t mhz)
{
    hop_tune(hop_lo_mhz(mhz));
    s_tune_us = esp_timer_get_time();
    s_mhz = mhz;
    s_retuned = true;
}

// Bus changes -> receiver state. Runs at the start of every step.
static void apply_changes(void)
{
    bus_poll();
    if (!regs_take_changes() && !s_retune) return;
    ext_state_t e;
    regs_ext(&e);

    const bool down = regs_powered_down();
    if (down != s_powered_down) {
        s_powered_down = down;
        rssi_out_enable(!down);
    }
    s_smoothing = e.options & OPT_SMOOTHING;
    s_pin_slot = e.pin_slot;
    const uint8_t gain = e.gain ? e.gain : RX_DEFAULT_GAIN;

    // Video mode is not built yet: a MODE = 2 request leaves the mode as is.
    const uint8_t want = e.mode == MODE_VIDEO ? s_mode : e.mode;
    bool entered_scan = false;
    if (want != s_mode) {
        s_mode = want;
        reset_slot_state();
        s_retune = true;                         // RX5808 mode must retune after hopping
        s_switches++;
        s_last_switch_us = (uint32_t)(esp_timer_get_time() - regs_mode_write_us());
        if (s_mode == MODE_SCAN) {
            entered_scan = true;
            rssi_out_set(0);                     // the pin holds the no-signal level
        }
    }
    if (s_mode == MODE_SCAN) {
        const uint16_t bins = (uint16_t)((e.scan_end - e.scan_start) / e.scan_step + 1u);
        if (entered_scan || e.scan_start != s_scan_start || e.scan_step != s_scan_step || bins != s_scan_bins)
            scan_reset(&e, entered_scan);
    }

    hop_config_t c = s_cfg;
    c.gain = gain;
    uint8_t mask = 0;
    if (s_mode == MODE_MULTI) {
        for (int s = 0; s < REGS_SLOTS; ++s) {
            c.mhz[s] = e.slot_mhz[s];
            if (c.mhz[s]) mask |= 1u << s;
            // A slot moved from one frequency to another: this is the hop
            // boundary where the new one takes effect, so every reading
            // still in the slot is from the old frequency (section 9.2).
            if (c.mhz[s] && s_cfg.mhz[s] && c.mhz[s] != s_cfg.mhz[s]) reset_one_slot((unsigned)s);
        }
    } else {
        memset(c.mhz, 0, sizeof c.mhz);
        mask = s_mode == MODE_SCAN ? 0x00 : 0x01;
    }
    for (int s = 0; s < REGS_SLOTS; ++s) s_applied_mhz[s] = c.mhz[s];
    if (mask != s_active_mask || s_retune) {
        if (mask != s_active_mask) reset_slot_state();
        // Restart the readings/s window: one that straddles a mode or slot
        // change averages two different rates (INFO showed ~880/s per slot
        // for a receiver doing ~1050).
        s_rate_count = 0;
        s_rate_t0 = esp_timer_get_time();
    }
    s_active_mask = mask;
    s_cfg = c;
    hop_set_config(&s_cfg);

    if (s_mode == MODE_RX5808) {
        const uint32_t mhz = regs_mhz();
        if (mhz && (mhz != s_mhz || s_retune)) tune((uint16_t)mhz);
        if (!s_mhz) tune(5865u);
    }
    // Multi-channel mode retunes every slot each cycle anyway.
    s_retune = false;
}

static bool step_rx5808(rx_result_t *out)
{
    const bool reforced = hop_gain_check();
    uint32_t sum = 0, n = 0, clip = 0;
    uint16_t mn = 0xffff, mx = 0;
    bool failed = false;
    for (unsigned k = 0; k < s_per_reading; ++k) {
        // A snapshot masks interrupts for ~5 us; a slow bus frame may be a
        // read whose bits must follow CLOCK within 5 us, so wait it out
        // (bounded: bus_slow_frame_active() gives up on a stalled frame).
        while (bus_slow_frame_active()) {}
        if (!hop_capture(s_cfg.samples, NULL)) { failed = true; continue; }
        uint8_t c;
        const uint16_t r = input_level(hop_measure(0, s_cfg.samples, &c));
        sum += r;
        n++;
        clip += c;
        if (r < mn) mn = r;
        if (r > mx) mx = r;
    }
    const int64_t now = esp_timer_get_time();
    out->mode = MODE_RX5808;
    out->failed = failed;
    out->reforced = reforced;
    out->retuned = s_retuned;
    s_retuned = false;
    out->mhz = s_mhz;
    out->since_tune_us = (uint32_t)(now - s_tune_us);
    out->snaps = (uint8_t)n;
    out->n = 0;
    if (!n) return true;
    const uint16_t raw = (uint16_t)((sum + n / 2) / n);
    const uint16_t v = smooth(0, raw);
    record(0, v, clip > 0, now);
    out->n = 1;
    out->r[0].slot = 0;
    out->r[0].rssi = v;
    out->r[0].raw = raw;
    out->r[0].t_us = (uint16_t)(now - (int64_t)out->t0_us);
    out->r[0].clip = (uint8_t)(clip > 255 ? 255 : clip);
    out->r[0].mn = mn;
    out->r[0].mx = mx;
    return true;
}

static bool step_multi(rx_result_t *out)
{
    // Only snapshots mask interrupts (~5 us each; retunes hold just the
    // scheduler), so a legacy read's data bits are delayed by at most one
    // snapshot. Start the cycle with the bus idle anyway. Measured: 20/20
    // RotorHazard-timed reads during 8-slot hopping (2026-10-18).
    while (bus_slow_frame_active()) {}
    hop_reading_t r[REGS_SLOTS];
    uint8_t mask;
    uint32_t t0;
    const unsigned n = hop_cycle(r, &mask, &t0);
    // hop_cycle() reports 32-bit times; peak ages need the full clock.
    const int64_t now = esp_timer_get_time();
    const uint32_t now32 = (uint32_t)now;
    out->mode = MODE_MULTI;
    out->t0_us = t0;
    out->n = 0;
    if (!n) return false;
    unsigned k = 0;
    for (unsigned s = 0; s < REGS_SLOTS && k < n; ++s) {
        if (!(mask >> s & 1u)) continue;
        if (r[k].rssi) {
            r[k].rssi = input_level(r[k].rssi);
            const uint16_t v = smooth(s, r[k].rssi);
            const int64_t t = now - (int64_t)(uint32_t)(now32 - (t0 + r[k].t_us));
            record(s, v, r[k].clip, t);
            out->r[out->n].slot = (uint8_t)s;
            out->r[out->n].rssi = v;
            out->r[out->n].raw = r[k].rssi;
            out->r[out->n].t_us = r[k].t_us;
            out->r[out->n].clip = r[k].clip;
            out->n++;
        }
        ++k;
    }
    return true;
}

// One scan bin. A clipped snapshot means a strong signal somewhere in the
// 80 MHz capture overloaded the receiver; the distortion puts false energy
// into the bin (a one-sided hump with a cliff ~20-30 MHz above a close VTX,
// and a notch 10 MHz below it, where the products fold back onto the
// carrier). So a clipped bin is measured again at lower gain, down to
// SCAN_GAIN_MIN, and the last reading counts. Band scan only: the other
// modes never take this path. *gain_used: the gain of the returned reading.
#define SCAN_GAIN_STEP  15              // gain indices (~15 dB) per retry
#define SCAN_GAIN_MIN   21
#define SCAN_RETRIES    3
static void scan_read_bin(uint16_t mhz, hop_reading_t *r, uint8_t *gain_used)
{
    uint8_t g = s_cfg.gain;
    (void)hop_read_bin(mhz, SCAN_SAMPLES, true, 0, false, r);
    for (unsigned t = 0; t < SCAN_RETRIES && r->rssi && r->clip && g > SCAN_GAIN_MIN; ++t) {
        const uint8_t lower = g > SCAN_GAIN_MIN + SCAN_GAIN_STEP ? (uint8_t)(g - SCAN_GAIN_STEP) : SCAN_GAIN_MIN;
        hop_reading_t again;
        while (bus_slow_frame_active()) {}
        if (!hop_read_bin(mhz, SCAN_SAMPLES, true, lower, false, &again) || !again.rssi) break;
        *r = again;
        g = lower;
    }
    *gain_used = g;
}

// Image check. With the LO 10 MHz below the bin, a signal 20 MHz below the
// bin leaks in about 38 dB down: a close VTX shows an echo 20 MHz above
// itself. With the LO above the bin the image is 20 MHz above it instead, so
// a real signal reads the same both ways and an echo only one way: a bin
// that may be an echo is measured again with the LO flipped, and the lower
// reading counts. "May be": it shows something, and the bins around 20 MHz
// below it read at least SCAN_IMAGE_MARGIN higher in this pass (the sweep
// goes upward, so they are already measured), or lie below the range.
#define SCAN_IMAGE_SHOWS   (SCAN_OFFSET + 4 * 30)   // count 30, ~4 dB over the floor
#define SCAN_IMAGE_MARGIN  (25 * 16)                // 1/16 dB

// Highest reading this pass within 20 +-2 MHz below the bin; -1 if that is
// below the scan range (unknown).
static int32_t scan_image_source(unsigned bin)
{
    const int32_t step = s_scan_step;
    const int32_t off = (int32_t)bin * step - 20;   // image, MHz above START
    if (off < 0) return -1;
    int32_t jlo = off - 2 <= 0 ? 0 : (off - 2 + step - 1) / step;
    int32_t jhi = (off + 2) / step;
    if (jlo > jhi) jlo = jhi = (off + step / 2) / step;
    if (jhi >= (int32_t)bin) jhi = (int32_t)bin - 1;
    uint16_t m = 0;
    for (int32_t j = jlo; j <= jhi; ++j)
        if (s_scan_last[j] > m) m = s_scan_last[j];
    return m;
}

static uint16_t scan_image_check(unsigned bin, uint16_t mhz, uint16_t v, uint8_t g, uint8_t *clip)
{
    if (v < SCAN_IMAGE_SHOWS) return v;
    const int32_t src = scan_image_source(bin);
    if (src >= 0 && src < (int32_t)v + SCAN_IMAGE_MARGIN) return v;
    hop_reading_t f;
    while (bus_slow_frame_active()) {}
    if (!hop_read_bin(mhz, SCAN_SAMPLES, true, g, true, &f) || !f.rssi) return v;
    const uint16_t vf = input_level_at(f.rssi, g);
    if (vf >= v) return v;
    *clip = f.clip;
    return vf;
}

// Band scan: SCAN_PER_STEP bins of the sweep, then back to apply_changes()
// and the console. Readings go into the working interval (no smoothing:
// one bin's readings are a whole pass apart).
static bool step_scan(rx_result_t *out)
{
    out->mode = MODE_SCAN;
    out->n = 0;
    out->snaps = 0;                     // bins read (rx_bench: confirms a new image)
    for (unsigned k = 0; k < SCAN_PER_STEP; ++k) {
        // A snapshot masks interrupts for ~7 us: not during a slow read.
        while (bus_slow_frame_active()) {}
        const unsigned bin = s_scan_pos;
        hop_reading_t r;
        uint8_t g;
        const uint16_t mhz = (uint16_t)(s_scan_start + bin * s_scan_step);
        scan_read_bin(mhz, &r, &g);
        s_scan_last[bin] = 0;
        if (r.rssi) {
            const uint16_t v = scan_image_check(bin, mhz, input_level_at(r.rssi, g), g, &r.clip);
            s_scan_last[bin] = v;
            // Clipped now means: still clipped at the lowest retry gain.
            scan_record(bin, v, r.clip > 0);
            if (r.clip) s_overload = true;
            s_rate_count++;
            out->snaps++;
        }
        if (++s_scan_pos >= s_scan_bins) {
            s_scan_pos = 0;
            portENTER_CRITICAL(&s_pk_mux);
            if (s_scan_passes < 0xffffu) s_scan_passes++;
            portEXIT_CRITICAL(&s_pk_mux);
        }
    }
    return true;
}

bool receiver_step(rx_result_t *out)
{
    apply_changes();
    out->t0_us = (uint32_t)esp_timer_get_time();
    const bool ok = s_mode == MODE_MULTI ? step_multi(out)
                  : s_mode == MODE_SCAN  ? step_scan(out)
                                         : step_rx5808(out);
    const int64_t now = esp_timer_get_time();
    if (now - s_rate_t0 >= 1000000) {
        // Scan mode: bin readings per second (no slots).
        unsigned slots = s_mode == MODE_SCAN ? 1u : (unsigned)__builtin_popcount(s_active_mask);
        s_rate = slots ? s_rate_count / slots : 0;
        s_rate_count = 0;
        s_rate_t0 = now;
    }
    return ok;
}

// ---- Fast-readout blocks (section 9), built in the SPI interrupt --------

static IRAM_ATTR uint16_t crc16(const uint8_t *p, size_t n)
{
    // CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection, no xorout.
    uint16_t c = 0xffff;
    while (n--) {
        c ^= (uint16_t)(*p++) << 8;
        for (int b = 0; b < 8; ++b) c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
    }
    return c;
}

static IRAM_ATTR void put16(uint8_t *b, size_t *i, uint32_t v) { b[(*i)++] = (uint8_t)v; b[(*i)++] = (uint8_t)(v >> 8); }
static IRAM_ATTR void put32(uint8_t *b, size_t *i, uint32_t v) { put16(b, i, v); put16(b, i, v >> 16); }

static IRAM_ATTR size_t finish(uint8_t *b, size_t i)
{
    const uint16_t c = crc16(b, i);
    put16(b, &i, c);
    return i;
}

static IRAM_ATTR size_t block_info(uint8_t *b)
{
    ext_state_t e;
    regs_ext(&e);
    size_t i = 0;
    b[i++] = 0xC5;
    b[i++] = (REGS_IDENTIFY >> 8) & 0xfu;            // protocol major
    b[i++] = REGS_IDENTIFY & 0xffu;                  // protocol minor
    b[i++] = CAP_MULTI | CAP_FAST_READ | CAP_READ_BACK | CAP_UPDATE | CAP_SCAN | CAP_BUS_UPDATE;
    put16(b, &i, RX_FW_VERSION);
    b[i++] = s_mode;
    const bool switching = e.mode != s_mode && e.mode != MODE_VIDEO;
    b[i++] = (uint8_t)((s_powered_down ? INFO_POWERED_DOWN : 0) | (switching || s_retune ? INFO_SWITCHING : 0) |
                       (s_overload ? INFO_OVERLOAD : 0));
    s_overload = false;
    // Scan mode: the first bin's frequency and the page count.
    const uint16_t f = s_mode == MODE_MULTI ? e.slot_mhz[(s_pin_slot - 1u) & 7u]
                     : s_mode == MODE_SCAN  ? s_scan_start
                                            : s_mhz;
    put16(b, &i, f);
    b[i++] = s_mode == MODE_SCAN ? (uint8_t)((s_scan_bins + SCAN_PAGE_BINS - 1u) / SCAN_PAGE_BINS) : s_active_mask;
    b[i++] = s_cfg.gain;
    put16(b, &i, s_rate > 65535 ? 65535 : s_rate);
    return finish(b, i);
}

// PEAKS (section 9.2, 64-byte layout): seq u16, snap_us u32, slot mask,
// valid mask, clipped mask, flags; per active slot: peak, age_us, latest
// (u16 each); CRC-16. 8 slots = 60 bytes. Starts a new peak interval.
static IRAM_ATTR size_t block_peaks(uint8_t *b)
{
    size_t i = 0;
    const int64_t snap = esp_timer_get_time();
    const uint8_t mask = s_active_mask;
    put16(b, &i, ++s_pk_seq);
    put32(b, &i, (uint32_t)snap);
    const size_t at_masks = i;
    b[i++] = mask;
    b[i++] = 0;                                      // valid, filled below
    b[i++] = 0;                                      // clipped
    uint8_t valid = 0, clipped = 0;
    // A slot written to a new frequency that the radio task has not applied
    // yet (multi-channel mode) holds old-frequency readings only: report it
    // empty and flag the interval. apply_changes() clears it again at the
    // hop boundary, so nothing from the old frequency survives (9.2).
    ext_state_t e;
    regs_ext(&e);
    bool pending = false;
    portENTER_CRITICAL_ISR(&s_pk_mux);
    for (unsigned s = 0; s < REGS_SLOTS; ++s) {
        if (s_mode == MODE_MULTI && (mask >> s & 1u) && e.slot_mhz[s] != s_applied_mhz[s]) {
            peak_t *p = &s_pk[s];
            p->valid = false;
            p->clipped = false;
            p->peak = 0;
            p->latest = 0;
            pending = true;
        }
    }
    b[i++] = s_missed || pending ? 0x01 : 0x00;
    s_missed = false;
    for (unsigned s = 0; s < REGS_SLOTS; ++s) {
        if (!(mask >> s & 1u)) continue;
        peak_t *p = &s_pk[s];
        int64_t age = snap - p->peak_t;
        if (age < 0) age = 0;
        if (p->valid) valid |= 1u << s;
        if (p->clipped) clipped |= 1u << s;
        put16(b, &i, p->valid ? p->peak : 0);
        put16(b, &i, p->valid && age < 0xffff ? (uint32_t)age : 0xffffu);
        put16(b, &i, p->latest);
        p->valid = false;
        p->clipped = false;
        p->peak = 0;
    }
    portEXIT_CRITICAL_ISR(&s_pk_mux);
    b[at_masks + 1] = valid;
    b[at_masks + 2] = clipped;
    return finish(b, i);
}

static IRAM_ATTR size_t block_regs(uint8_t *b)
{
    size_t i = 0;
    for (uint32_t a = 0; a < 16; ++a) {
        const uint32_t v = regs_read(a);
        b[i++] = (uint8_t)v;
        b[i++] = (uint8_t)(v >> 8);
        b[i++] = (uint8_t)(v >> 16);
    }
    return finish(b, i);
}

// 1/16 dB -> scan count: 0.25 dB per count from SCAN_OFFSET, 1-255.
static IRAM_ATTR uint8_t scan_u8(uint32_t v16)
{
    if (v16 <= SCAN_OFFSET) return 1;
    const uint32_t c = (v16 - SCAN_OFFSET + 2u) / 4u;
    return c < 1 ? 1 : c > 255 ? 255 : (uint8_t)c;
}

// Freeze the working interval (READ_SELECT = 3) and start a new one.
static IRAM_ATTR void scan_freeze(void)
{
    portENTER_CRITICAL_ISR(&s_pk_mux);
    s_fz.valid = true;
    s_fz.set = s_scan_work;
    s_fz.gen = s_scan_gen;
    s_fz.start = s_scan_start;
    s_fz.bins = s_scan_bins;
    s_fz.step = s_scan_step;
    s_fz.passes = s_scan_passes > 255 ? 255 : (uint8_t)s_scan_passes;
    s_fz.flags = (uint8_t)((s_scan_missed ? SCAN_F_MISSED : 0) | (s_scan_clip ? SCAN_F_CLIPPED : 0) |
                           (s_scan_first ? SCAN_F_FIRST : 0));
    s_fz.seq = ++s_scan_seq;
    s_scan_work ^= 1u;
    if (++s_scan_gen == 0) s_scan_gen = 1;       // the new working set starts empty
    s_scan_passes = 0;
    s_scan_clip = false;
    s_scan_missed = false;
    s_scan_first = false;
    portEXIT_CRITICAL_ISR(&s_pk_mux);
}

// SCAN page (section 9.4, always 64 bytes): seq u16, page, page_count,
// first_bin_mhz u16, step_mhz, bins in page, passes, flags; 26 x (peak,
// mean); CRC-16. A new request (READ_SELECT = 3) freezes the interval and
// gives page 0; a re-arm (0x83 | page << 8) gives a page of the same one.
static IRAM_ATTR size_t block_scan(uint32_t select, uint8_t *b)
{
    if (s_mode != MODE_SCAN) return 0;
    if (!(select & READ_REARM)) scan_freeze();
    if (!s_fz.valid) return 0;
    const unsigned page = (select >> READ_PAGE_SHIFT) & 0xffu;
    const unsigned pages = (s_fz.bins + SCAN_PAGE_BINS - 1u) / SCAN_PAGE_BINS;
    if (page >= pages) return 0;
    const unsigned first = page * SCAN_PAGE_BINS;
    const unsigned nb = s_fz.bins - first < SCAN_PAGE_BINS ? s_fz.bins - first : SCAN_PAGE_BINS;
    size_t i = 0;
    put16(b, &i, s_fz.seq);
    b[i++] = (uint8_t)page;
    b[i++] = (uint8_t)pages;
    put16(b, &i, s_fz.start + first * s_fz.step);
    b[i++] = s_fz.step;
    b[i++] = (uint8_t)nb;
    b[i++] = s_fz.passes;
    b[i++] = s_fz.flags;
    // The frozen set is no longer written: the task fills the other one.
    const scan_acc_t *a = &s_scan_acc[s_fz.set][first];
    for (unsigned k = 0; k < SCAN_PAGE_BINS; ++k) {
        if (k < nb && a[k].gen == s_fz.gen && a[k].n) {
            b[i++] = scan_u8(a[k].peak);
            b[i++] = scan_u8((a[k].sum + a[k].n / 2u) / a[k].n);
        } else {
            b[i++] = 0;                              // no reading (or past the last bin)
            b[i++] = 0;
        }
    }
    return finish(b, i);                             // 10 + 52 + 2 = 64
}

static IRAM_ATTR size_t build_block(uint32_t select, uint8_t *buf)
{
    switch (select & READ_BLOCK_MASK) {
    case 0: return block_info(buf);
    case 1: return block_peaks(buf);
    case 2: return block_regs(buf);
    case 3: return block_scan(select, buf);
    default: return 0;                               // reads as 0xFF, CRC will not match
    }
}

esp_err_t receiver_init(void)
{
    bus_set_block_builder(build_block, 1u << 3);     // Block 3 is paged
    (void)regs_take_changes();
    s_powered_down = regs_powered_down();
    rssi_out_enable(!s_powered_down);
    s_retune = true;
    apply_changes();
    s_rate_t0 = esp_timer_get_time();
    return ESP_OK;
}

void receiver_set_per_reading(unsigned snapshots)
{
    if (snapshots >= 1 && snapshots <= 32) s_per_reading = snapshots;
}

unsigned receiver_per_reading(void) { return s_per_reading; }
uint8_t receiver_mode(void) { return s_mode; }
bool receiver_powered_down(void) { return s_powered_down; }
uint16_t receiver_mhz(void) { return s_mhz; }
uint32_t receiver_rate(void) { return s_rate; }
uint32_t receiver_switches(void) { return s_switches; }
uint32_t receiver_last_switch_us(void) { return s_last_switch_us; }
