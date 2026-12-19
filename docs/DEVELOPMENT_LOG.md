# Development log

How the RX58_ESP32C5 receiver was developed and verified, phase by phase:
bench results, dead ends and lessons. For using the receiver, see the
[README](../README.md) and the host datasheet
([RX58_ESP32C5_SPI_Interface.md](RX58_ESP32C5_SPI_Interface.md)).

## Phases

| Phase | What | State |
|---|---|---|
| A | Bench-test stock esp-sdr: channel coverage 5645-5945 MHz, gain/overload, snapshot rate | **Done 2026-10-09** (bench tool `tools/phase_a`, not published) |
| B0 | IQ loopback pad test (18-GPIO map on a bare XIAO) | **Done 2026-10-16**: all candidates pass, zero errors in a 9-min soak; the negative control fails as it must |
| B1 | SPI interface datasheet: legacy RX5808 emulation + multi-channel extension | **Done** (v0.9 draft 2026-10-16, now v0.9.9) |
| C3 | RSSI curve matched to real RX5808s | **Done 2026-10-18**: antenna required; gain 51; filter R1 1.5 kΩ |
| C4 | RF bench: R6 re-check, near/far, race power, no-antenna lap timing, soak | **Done 2026-10-23** (firmware 0.9, bench tool `tools/rf_steps`) |
| B2 | Multi-channel hop engine: up to 8 channels at ~1 kHz each | **Done 2026-10-17**: 1061 Hz per channel on R1-R8, max gap 1.1 ms (`-e hop`, bench tool `tools/phase_b`) |
| B3 | RX5808-mode RSSI -> PWM RSSI pin | **Done 2026-10-17** (mode without video): 10-bit snapshots, 4360 readings/s, tune-to-valid 0.35 ms |
| C1 | Legacy SPI slave: RX5808 frames at any speed, register read-back | **Done 2026-10-18**: 18/18 bench checks, RC filter checked, unmodified FPVRaceOne times laps |
| C2 | Extension: EXT register, in-place mode switch, peak-hold, fast readout | **Done 2026-10-18**: 29/29 bench checks incl. readout at 4 MHz |
| D | Video mode (C5VRX CVBS path) with gain-ranged 4-bit RSSI | On hold (user decision 2026-10-18: finish everything else first) |
| E | Firmware update over Wi-Fi (update mode, two OTA slots, rollback) | **Done 2026-12-15** (firmware 0.11): four quick USB power-ons enter update mode; AP, page, upload, restart into the new slot and C1 18/18 on it all work. Rollback of a broken image not exercised |
| F | Band scan for spectrum hosts (MODE 3, block 3 pages) + multi-channel slot-retune fix | **Done 2026-12-15** (firmware 0.11): C1 18/18, C2 37/37 incl. slot retune, scan 7/7, VTX verified 5665-5905 MHz |
| G | Firmware update over the 3-wire bus (no Wi-Fi) | **Done 2026-12-19** (firmware 0.12): 23/23, the 60 s timeout and a power cycle halfway |

Key decisions:
- **Modes (2026-10-17).** Video and full-range RSSI can't share the radio's
  capture engine (B3), so RX5808 mode has no video and video gets its own
  mode. One firmware image; every power-on starts in RX5808 mode; hosts
  switch modes over the bus, in place, without a restart (datasheet 7.4).
- **Fixed gain 60, AGC off** for lap timing (the vendor AGC flattens the
  peak).

## Phase A: stock esp-sdr (2026-10-09)

XIAO ESP32-C5, stock esp-sdr (rev e74f2a4), 10-bit captures, **no antenna**
(the lap-timer case), Mach 3 VTX. CSVs in `tools/phase_a/results/`.

- **Coverage: the whole FPV band.** R1-R8 all received (Report PASS; carrier
  25-44 dB). The synthesizer reaches E6/E7/E8 (5905/5925/5945): a VTX parked
  on R8 was found at the predicted offset with the C5 tuned to each, within
  0.01 MHz (`tunecheck`). The C5's frequency error is under ~20 kHz.
- **Fixed gain G = 60** (esp-sdr manual index, range 0-83). Noise floor
  -40 dBFS at 60; it rises a steady 2 dB per index above ~30 and sits at the
  ADC floor (~-56 dBFS) below. Gain 40 (esp-sdr's default) is effectively deaf.
- **Range: ~43 dB swing** at G = 60 with a 1000 mW VTX: -40 dBFS floor (far /
  off), smooth rise on approach, still a few dB above the floor at 12 ft.
- **Overload at contact range.** With the VTX touching the C5 the input
  clips (100%) at any useful gain: the front end saturates, so the in-band
  level stops tracking gain index. An RX5808 saturates close up too.
  FPVRaceOne stamps a lap at the FIRST sample of the highest value, so a
  clipped plateau biases the lap early by ~half its length.
- **Snapshot rate 22.7 readings/s** with stock esp-sdr, ~44x short of the
  >= 1000/s lap timing needs: the reason for the custom firmware.
- Quirks: the C5 delivers a mirrored spectrum; an internal spur sits at
  5920 MHz (148 x 40 MHz, +3.00 MHz on R8); one sweep showed a near-rail DC
  offset on R6 that the baseline did not repeat.

## Phase B0: IQ loopback pads (2026-10-16)

Video needs 18 GPIOs (8 IQ loopback lanes + 6 ladder + 3 SPI + 1 RSSI PWM)
and the XIAO has 11 header pins, so most IQ lanes must sit on pads that are
not on the header. An IQ loopback lane routes one MODEM_DIAG bit out of a pad
and reads it straight back into PARLIO RX through the same pad, at 40 MHz:
the pad needs no trace but must have **nothing external on it**.

What each non-header C5 pin connects to on the XIAO ESP32-C5 (Seeed's KiCad
board file, V1.1 251225; chip U6, QFN40):

| GPIO | Chip pin | On the XIAO board | As a loopback |
|---|---|---|---|
| 2, 3, 4, 5 | 11-14 | bare test pads TP7-TP4 (JTAG) | **Clean.** 3/4/5 already proven by C5VRX |
| 26 | 36 | 1 MΩ pull-down + battery-sense load switch enable (U3, a few pF) | OK (tested) |
| 27 | 37 | yellow user LED (D3) | OK (tested); the LED glows dimly |
| 28 | 38 | BOOT button, 10 kΩ pull-up, 15 pF, TP2 | OK (tested), unless BOOT is pressed while running |
| 6 | 15 | 100k/100k battery divider **+ 1 nF** to ground | **No.** Driving it at 40 MHz wedged the chip every time |
| 15 | 25 (SPICS1) | chip-select of the in-package 8 MB PSRAM | **No** |
| 13, 14 | 22, 23 | USB D-/D+ | No |
| 16-22 | 26-32 | external SPI flash (U5) | No |

Results (`-e padtest`, IDF 6.0.2):
- Every candidate passed with zero errors: GPIO2, 26, 27, 28 and both header
  lanes D2 (GPIO25) and D3 (GPIO7). Pattern test ~2M bits per pad at 20 and
  40 MHz; live MODEM_DIAG bits 4, 9 and 14, 6-12M samples each.
- **The negative control fails as it must:** a lane with its output switched
  off shows ~50% pattern errors and never toggles on the live signal.
- **Long soak** (60 s per step, 9 min): ~12M pattern bits per lane per rate,
  35-164M live samples per bit, zero errors and zero lost captures.
- So **GPIO2, 3, 4, 5, 26, 27, 28 + D2 are confirmed as IQ loopback lanes;
  the 18-GPIO map works on a bare XIAO.**
- Lessons: never drive GPIO6 as a loopback; the radio's dump writer fills
  SRAM 0x40830000-0x4083FFFF, so every firmware reserves that bank
  (`src/dlboot.c`).

## Phase B2: multi-channel hop engine (2026-10-17)

`src/hop_engine.c`, bench firmware `-e hop`, no antenna, VTX on R3, gain 60,
256-sample snapshots, LO 10 MHz below the pilot. The retune and trigger
sequences come from Espressif's own libphy/librftest (see the file header).

- **Rate: 1061 Hz per channel on all of R1-R8, worst gap 1.1 ms** over 60 s
  (63,655 cycles): no lost frames, CRC errors, failed snapshots or gain
  re-forces. Per slot 111.6 us: retune 62.6, snapshot 4.7, meter 44.2.
- **Retune options.** The full libphy sequence minus its 300 us wait takes
  98 us (815 Hz per channel). Skipping `phy_ckgen_5g_cal` and
  `phy_freq_mem_change_5g_` gives 62 us with no measurable cost: the default.
- **Settling: none needed.** All 56 ordered R-band pairs (incl. the R8->R1
  wrap) are within 1 dB of the 2 ms reading from the first 3.2 us window;
  the VTX channel's level does not depend on the channel hopped from.
- **Snapshot:** RF-dump at 80 MS/s confirmed (4096 words in 51.4 us), lands
  at 0x40830000, gain field = the forced index. Spectrum mirrored as in
  Phase A. **Image rejection ~38 dB.** The VTX's 6.5 MHz audio subcarriers
  are visible.
- **Levels:** floor -48 to -43 dBFS, reading noise 0.8 dB SD; VTX on R3 at
  -7 to -12 dBFS on the bench, ~35 dB above the floor.
- **Close VTX, other channels.** Waving the VTX around until R3 clipped did
  not disturb the other slots: 3 readings above floor + 6 dB in ~445,000,
  none while R3 was clipping.

## Phase B3: RX5808-mode RSSI (2026-10-17)

- **Why not the video path.** Three routes to RSSI alongside video were
  tested:
  - *The writer's 10-bit ring.* The continuous MODEM_DIAG writer's position
    is in `DUMP_PTR_MODE` bits 0-13 (a 16384-word ring at 80 MS/s), but with
    its bank-owner setting nothing reaches the dump bank, and with the
    snapshot setting (owner 2) a CPU read of the bank is a load access fault
    (panic, USB dead until replug).
  - *The 4-bit video lanes* (`src/capture_ring.c`, C5VRX's PARLIO RX ring on
    our pad map) work, but at a fixed gain one 4-bit step is already
    ~-30 dBFS, above the noise floor: empty channel to VTX was 15.5 dB
    (ultrafine), 14.7 (fine), 8.6 (coarse).
  - So RX5808 mode uses the B2 snapshots, without video.
- **Readings: 4360/s, worst gap 0.5 ms**, each the mean of 4 snapshots.
  Noise 0.39 dB SD per reading on an empty channel, 0.08 dB on the VTX.
- **Range: 28-33 dB** from empty channels to the VTX on the bench.
- **Tune-to-valid: 0.35 ms**, 80 of 80 retunes.
- Lesson: polling the USB driver (and the GDMA registers) in a tight loop
  left the USB dead with no panic; busy loops poll the console once per ms.

## Phase C1: legacy bus (2026-10-17/18)

Bus slave `src/rx5808_bus.c` + `src/regs.c`, driven by a XIAO ESP32-C6 test
host (`tools/spi_host`) on 10-15 cm jumpers. 18/18 checks, three runs:

- **Writes at every host speed:** FPVRaceOne's exact timing (300 us per
  phase), 250 kHz (ESP32 scanners), and 32-clock frames at 0.25, 1 and 4 MHz
  with DATA changing on CLOCK falling (hardware-SPI hosts).
- **Back-to-back frames: 10/10 with SELECT high only 1.5 or 3 us between
  frames** (the FPV Scanner ESP32 case). Needed: decoding each frame in the
  SPI slave driver's interrupt callback and re-queueing its transaction there.
- **RotorHazard-style read-back** of 0x01; identify word 0xC5009.
- **Power:** 0xF2FFF (Chorus RF Laptimer) keeps it on, 0xFFFFF powers down,
  0x0F wakes it. **Shared bus:** frames with SELECT high are ignored.
- **Boot:** bus up 51 ms after power-on, before the radio.
- **RSSI pin through the RC filter:** level within 4 mV of the design at
  every duty (0-1.03 V), settled within 50 ms; the residual spread at the
  host is its ADC's own noise. (First attempt used 220 uF / 100 uF by
  mistake: right levels after 2 s, but ~1000x too slow.)
- **Unmodified FPVRaceOne end-to-end (2026-10-18):** it tunes the C5, its
  calibration graph shows floor ~20-40, VTX ~100-107 and hand-over-antenna
  dips to ~45-50, and laps register.
- Lessons:
  - Hardware-SPI hosts glitch SELECT on bench wiring; the C5's 2-cycle pin
    glitch filters on all three lines fix it. A 250 ns flex filter also
    worked but its state went bad during operation.
  - Create/enable the filters after the radio starts: created before Wi-Fi
    starts, they blocked the pins.
  - A frame stuck with SELECT low once stalled the radio task and the
    console; the wait is now bounded.
  - Test host: the C6's SPI peripheral did not drive these pins and plain
    GPIO writes top out at ~0.8 MHz, so fast frames use dedicated GPIO.

## Phase C2: extension (2026-10-18)

`src/receiver.c` (RX5808 + multi-channel mode on the snapshot engine),
fast readout in `src/rx5808_bus.c`. `spi_host.py c2`: 29/29; the C1 suite
still 18/18 on the same firmware.

- **In-place mode switch applied in 29-770 us**, confirmed by one INFO
  readout. **Multi-channel: 1035-1095 readings/s per slot** (8 slots); the
  VTX slot ~30 dB above the other seven.
- **Fast readout at 1, 2 and 4 MHz: every CRC good.** PEAKS (8 slots,
  60 bytes) 120 us at 4 MHz while hopping; INFO 32 us.
- **Legacy reads while hopping:** 20/20 RotorHazard-timed reads.
- Lessons:
  - `hop_tune` masked interrupts for ~60 us; in multi-channel mode that
    delayed the SPI interrupt past the host's 50 us request-to-readout gap:
    empty readouts, and the all-ones readout bits arrived as a "0x0F reset"
    write. Now only the scheduler is held during a retune, and all-ones
    frames are ignored.
  - A block must fit 64 bytes (SPI slave without DMA): PEAKS was repacked.
  - The readout frame must follow its request directly; a SELECT glitch in
    between uses up the readout.
  - The INFO readings/s window must restart on a mode or slot change.
  - Snapshots pause only during a legacy read's data bits (not its ~5 ms
    address phase, which cost a 5.8 ms reading gap in the first soak).

## Phase C3: RSSI curve (2026-10-18)

Tool: `tools/rssi_curve/rssi_curve.py` (pairs the C5's readings with
reference receivers over the same 100-200 ms; raw streams kept), chart:
`tools/rssi_curve/plot_curve.py`. Mach 3 VTX on R3 (5732 MHz); the
receivers side by side, RX5808s aimed at the VTX. References: an
FPVRaceOne (C6 + RX5808, 100 kΩ RSSI pulldown, its USB `rssi/start`
stream) and an FPVScanner's C6 + RX5808 reflashed with the `tools/spi_host`
test host (RSSI pin read directly in mV). The C5's own RSSI pin read by the
bench test host.

- **Without the C5's antenna it can't follow an RX5808.** At 600 mW and
  25 mW alike, both RX5808s ran from floor to saturation while the C5 was
  still within 2 dB of its noise floor: the C5 on a bare U.FL socket is
  30-40 dB less sensitive. (An early 600 mW run looked closer only because
  the FPVRaceOne wasn't pointed at the VTX: its RX5808 sits over a ground
  plane and is directional.)
- **With the antenna the two match:** C5 floor and RX5808 floors coincide,
  and the RX5808 is linear in dB: ~396 mV (module A) / ~345 mV (module B)
  with no signal, ~15 mV/dB, saturating at ~1.08 V.
- **Gain vs headroom** (VTX at a fixed spot, 3 passes): the signal falls
  ~1.0 dB per gain index; the floor falls almost as fast down to ~51, then
  flattens into the ADC floor (~-57.5 dBFS below index 38). SNR: 40.1 dB at
  60, 39.2 at 54 and 51, 37.3 at 48, 34.3 at 45. Default gain now **51**:
  < 1 dB of sensitivity for ~9 dB of clip margin.
- **Curve** (`src/rssi_out.*`): mV = 370 + 15 x (level - floor),
  level = dBFS + (60 - gain), clamped 370-1,200 mV; filter R1 2.2 kΩ ->
  1.5 kΩ for a 1.32 V full scale (rc check: within 10 mV, 0-1.31 V).
- **Confirmation run** (5,896 pairs): the C5 pin sits within the two
  modules' spread from the floor up (e.g. 10 dB: 0.55 V vs 0.56 / 0.39 V;
  40 dB: 1.01 V vs 1.01 / 0.82 V), and keeps rising ~4 dB past the RX5808s'
  saturation to 1.19 V. The headroom measured smaller than the gain sweep's
  9 dB; the C5 clips at 0 dBFS within ~5 cm at 25 mW.
- **FPVRaceOne counts:** its DMA ADC path is ~9.6 mV per count (113 counts
  = 1,092 mV at saturation), not the 4.02 mV its polled-path scale implies.
- Lessons: the bare C6 + RX5808 rig dropped its USB when the module was
  powered: FPVRaceOne's 100 µF + 10 µF across the module's 5 V are needed.
  A 1.5 Ω resistor in place of 1.5 kΩ (R1) looked exactly like a missing
  divider. FPVScanner hardware takes our test host unchanged (same pins);
  its Arduino firmware entered the ROM loader with esptool's normal USB
  reset (the wedge is specific to our IDF 6.0.2 firmware).
- Gain compensation moved to where readings leave the meter
  (`receiver.c` input_level(), `RX_REF_GAIN` 60), so PEAKS, INFO, the RSSI
  pin and the bench stream are all input-referred, as datasheet 10.2
  specifies. Check (VTX off): the floor reads -46.1 / -46.6 / -45.9 at gains
  60 / 57 / 54 (was a 5.4 dB spread), -44.3 at 51, -43.4 at 48.

## Phase C4: RF bench (2026-10-23)

Firmware 0.9 (the first release, flashed with the released flasher), gain
51. Tool: `tools/rf_steps/rf_steps.py` (one recording per VTX position; the
C5's stream, its RSSI pin through the C6 test host, an FPVRaceOne's USB
RSSI). VTXs: a Mach 3 (analog) and a DJI O4 air unit (20 MHz digital). In
an office with Wi-Fi: readings at a fixed spot drift ~5 dB over minutes,
and moving a VTX 20 cm (8 in) changes a channel's level by up to 10-15 dB.

- **R6 offset (Phase A) closed.** VTX off, multi-channel R1-R8: R6 floor
  -44.6 to -44.9 dBFS over three power cycles, every channel within
  0.5 dB of its own reading per boot, no clipping. With a VTX at 3 m, R5
  led R6 by 10-15 dB at one spot and trailed it by 10 dB 20 cm (8 in)
  away: multipath, not the channel.
- **Near/far (with the antenna).** Far Mach 3 on R1 at ~-25 dBFS; the O4
  on its channel 2 (centred near 5710 MHz, 52 MHz above R1). Each step
  paired with an O4-off control at the same spot, because the person and
  the O4's body near the receiver moved R1 by up to 9 dB on their own.
  Multi-channel mode: the O4 costs R1 ~2 dB at 4 in, ~1 dB at 40 in, and
  lifts the floor of uncovered slots ~2 dB at 4 in; on its channel 6
  (lands on R7) it costs R1 nothing. RX5808 mode on R1 beside an
  FPVRaceOne: -0.7 dB (C5) and -1.3 dB (FPVRaceOne) at 12 in, about the
  same at 4 in. Gain 41 instead of 51 at 4 in removed the clipping on the
  O4's slots but not R1's loss, and raised the floor 7 dB: the overload is
  ahead of the gain stage, so the default stays 51.
- **The O4 in standby** (goggles linked, not armed) sent only short bursts
  (~1% duty) spread over 5710-5830 MHz; it transmitted continuously only
  after its power was set and the link came up, and fell back to bursts at
  times. Check a digital VTX is really transmitting (multi-channel scan)
  before reading a near/far step.
- **Race power (600 mW, with the antenna).** Walked from the receiver
  through a thick wall to 30 ft and back: the C5 clipped for roughly the
  nearest 60% of the path and read -6 to -2 dBFS (12-16 dB below clip) at
  30 ft; the FPVRaceOne saturated over the same stretch.
- **No antenna (lap timing).** 25 mW: floor from ~10 ft, 0.50 V at 24 in,
  0.63 V at 12 in, 0.70 V at 6 in, 0.77 V at 2 in (pin = curve within
  5 mV). 600 mW: 0.65 V at 10 ft, 0.82 V at 24 in, 0.98 V at 6 in, 0.94 V
  at 2 in, never clipped. The FPVRaceOne (an RX5808 with no antenna)
  still saw 25 mW to ~20 ft and was saturated from 12 in (25 mW) and from
  10 ft (600 mW). The 2026-10-18 README values for the antenna-less C5
  were computed and too optimistic (0.56 V at 1-2 m: measured, the floor).
- **60-minute soak** (`spi_host.py soak`, Mach 3 on R3 at 25 mW ~10 ft
  away, with the antenna; mode switch every 30 s, PEAKS at 4 MHz, INFO and
  legacy write/read-back): 45,981 polls, 0 CRC, sequence, INFO, mode or
  legacy errors, 0 restarts, 0 snapshot fails, no bus faults; worst
  reading gap 5.5 ms (the legacy-read pause), worst mode switch 0.94 ms.
  Flagged by the script but not receiver faults: 215 polls (0.5%) where the
  VTX slot was not on top or fell below -35 dBFS, in bursts (up to 37 in
  one minute) as the room's signal faded, and 29 replies lost by the C6
  test host's own console.

## Phase E: firmware update over Wi-Fi (2026-12-15)

Bench-tested 2026-12-15 on firmware 0.11: four quick USB power-ons start
update mode, a PC joins `RX58-XXXX` and loads the page, a 0.11 upload
completes, the receiver restarts into the other slot and passes C1 (18/18).
Not exercised: rollback of a broken image. Design (src/updater.c,
datasheet 7.5):

- **A separate boot.** The receiver's radio setup (promiscuous 5 GHz STA,
  dump writer, forced gain) and a SoftAP can't share the radio, so a request
  stops the dump writer and Wi-Fi, sets an RTC_NOINIT flag and restarts;
  the next boot runs update mode instead of the receiver. The bus stays up
  (INFO mode 4 with state and progress; it was mode 3 until 0.11 gave 3
  to the band scan); the RSSI pin holds the floor.
- **Triggers.** EXT UPDATE = 0xB007 (sub 0xD); console `W`; and for legacy
  hosts four power-on/RESET boots each within 5 s of the last, counted in
  NVS (three in 0.10; four from 0.11, user decision 2026-12-15, because a
  USB-powered receiver gets replugged by accident). **Not the BOOT
  button:** GPIO28 is an I/Q capture lane (capture_ring.c) driven by the
  radio while receiving, so it can't be read. Brown-out, panic and watchdog
  resets reset the count.
- **Flash layout.** Two 3 MB slots (ota_0, ota_1) + otadata; nvs shrank to
  16 KB. Boards on 0.9 need one USB flash. The merged image and pio uploads
  write ota_data_initial.bin, so USB flashing always boots ota_0.
- **Upload.** WPA2 AP `RX58-XXXX` / `rx58update` on 2.4 GHz ch 6, captive DNS,
  a page at 192.168.4.1 that POSTs the raw `RX58_ESP32C5-firmware.bin`.
  Checked before any flash write: image magic, chip ID ESP32-C5, app
  description magic and project name (catches the merged image, a
  bootloader and other projects). esp_ota_end checks the hash.
- **Rollback.** CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE; the receiver marks a
  new image valid at its first readings.
- **To check on the bench:** the receive-only Wi-Fi settings
  (static RX buffers 4, CERT_TEST, PLL_TRACK off) with a SoftAP; upload
  speed; the boot counter's 5 s NVS write while the radio runs (gap in
  readings?); phone captive-portal behaviour (Android, iOS).

## Phase F: band scan + slot-retune fix (2026-12-15)

The first host is FPV Scanner Plus (XIAO C6 BLE spectrum scanner). Design
(datasheet 7.2, 9.4, 12.5):

- **MODE 3 = band scan.** The receiver steps through START..END (1 MHz grid,
  default 5181-5945 in 2 MHz steps = 383 bins), retuning once per bin with
  the LO 10 MHz below, as in multi-channel mode. 16 bins per receiver step
  (~2.5 ms), so mode/param changes and the console still run every few ms.
- **Narrow meter.** The 8-tap Hann bin is ~15 MHz wide (fine for one pilot,
  but it would blur a spectrum to ~20 MHz). Scan bins use a 32-tap Hann DFT
  at the same ±fs/8 bin (`hop_measure_fine`): ~3.75 MHz noise bandwidth,
  +12.04 dB offset so a CW tone reads the same as the RSSI meter. 512
  samples per bin. The floor reads ~6 dB lower than RSSI.
- **Values.** u8 = (rssi16 - 720) / 4, i.e. -55 dB + count/4 on the 10.2
  scale; 0 = no reading. SCAN_OFFSET 720 comes from the measured RSSI floor
  (~864, C3/C4) minus 6 dB for the 4x narrower bin: floor ~count 12, clip
  ~255. The bench only confirms the floor lands at count 8-20; no new
  calibration campaign.
- **Accumulators.** Two sets of per-bin sum/peak/count with a generation tag,
  so freezing (READ_SELECT = 3) in the SPI ISR is a swap and a gen bump,
  no memset. Pages are built from the frozen set; READ_SELECT carries the
  page in bits 8-14 and a re-arm rebuilds the page (other blocks keep the
  old re-arm behaviour).
- **Slot-retune fix** (docs/PROMPT_slot_retune_reset.md): apply_changes
  clears only the retuned slot's peak and history at the hop boundary; PEAKS
  also reports a slot whose register frequency the radio hasn't applied yet
  as empty, with flags bit 0. Covered by the new 6c checks in `c2`.
- **Update mode** moves to INFO mode 4; capability bit 5 = band scan;
  identify 0xC500B.

Bench, 2026-12-15 (office, Mach3 VTX a few feet away, C6 test host):

- `test` 18/18, `c2` 37/37: no regressions; the six slot-retune checks
  (0-10 ms after the SLOTn write) all show the floor with flags bit 0.
- `scan` 7/7: 6,400 bins/s = 59.8 ms per 383-bin pass. Full readout of 15
  pages: wire 30.8 / 7.7 / 1.9 ms, C6 total 38 / 13 / 7 ms at 0.25 / 1 /
  4 MHz, no CRC retries. Floor count 13-15 (-51.5 dB). VTX on R3: scan
  1.0-2.0 dBFS vs RSSI meter -0.9-0.6 dBFS, within 1.5 dB (no tuning of
  SCAN_OFFSET needed). The C6's USB console dropped the first printed pages
  after 250 kHz reads: test-host issue, fixed there (`G 0` reprint).
- `scan-verify E3 R3 E6`: each the strongest bin within 1 MHz, 41-52 dB
  above the floor. **Verified with a VTX: 5665-5905 MHz**, the Mach3's
  selectable range (it skips E4 5645, E7 5925, E8 5945). Below 5665: tuning
  correct (office 5 GHz Wi-Fi shows at 5191-5231 and elsewhere), level
  assumed flat within a few dB (same measurement path at every frequency;
  5150-5850 is the C5's own Wi-Fi band). The level differences between
  channels (~6 dB per step) are within quad-handling variation (R3 read 1.0
  and -5.2 dBFS minutes apart).

## Host compatibility: FPVRacePlus and the 25th bit (2026-12-17)

FPVRacePlus (XIAO C6, SPI master at 1 MHz) never got past detection: the
receiver's bus log showed READ_SELECT 0xB0000 arriving as 0x30000 on every
frame. Its 25-bit SPI transfers lost D19: the master lets DATA go at the
end of a transfer, and the C5's SPI slave samples just after the rising
edge. Fixed in the host with 32-clock write frames.

Why it got through: the datasheet gave no hold time and even said 4 MHz
hardware SPI was in range, and every bench test used the bit-banged C6
host, which holds DATA through the high phase. Datasheet 0.11.1 adds edge
timing (3.3), a host checklist (12.6), console debugging (12.7) and the
tested host setups (12.8). A hardware-SPI host belongs in the bench suite
before the next interface change.

## Band scan: false hump around a close VTX (2026-12-18)

FPVScannerPlus showed a close VTX as a wide hump with a sharp cliff above
it, then (VTX moved) a notch about 10 MHz below it. The Dec-15 bench scan
had the same cliff (VTX on 5732: count 113 at 5753, 35 at 5755). Cause:
overload, not the VTX. Each bin's snapshot is tens of MHz wide; a clipping
carrier inside it spreads distortion into the bin until it leaves the
snapshot (the cliff). The notch is the bin where the carrier sits at fs/4
of the capture: I/Q clipping products land at (4k+1) times the carrier
offset, which all alias back onto fs/4, so none reach the bin.

Firmware 0.11.1: a clipped scan bin is measured again at lower gain (-15
per retry, floor 21, at most 3 retries), input-referred as usual. Only
scan mode: hop_read_bin() takes a one-reading gain and restores the
configured gain; RX5808 and multi-channel modes never call it. In the
app the VTX then looked realistic (R4, 2026-12-18), which uncovered the
mixer-image echo ~40 dB down, 20 MHz above it (rejection measured 38 dB).

Image fix, same version: a bin that shows something (count >= 30) and has
a 25 dB stronger reading 20 +-2 MHz below it in the same pass (or lies
within 20 MHz of START) is measured again with the LO 10 MHz above the bin
(meter tables for the opposite fs/8), and the lower reading counts. The
LO-above side had never been used before: check on the bench that a real
carrier reads the same both ways.

Also in 0.11.1: a Wi-Fi-updated image was confirmed (rollback cancelled)
only by RX5808 or multi-channel readings; one used only for band scan
would have rolled back at its next restart. Scan bins now count too.

## Firmware update over the bus (2026-12-19)

For FPV Scanner Plus, whose C6 gets the image over Bluetooth. Firmware 0.12,
datasheet 7.6, `src/bus_update.c`. Wi-Fi update mode is unchanged and stays
the fallback.

- **A separate boot,** like the Wi-Fi update (an RTC flag with its own
  value), so the receiver's path is untouched and nothing else uses the CPU.
- **The bus keeps running during flash writes.** By default ESP-IDF masks the
  SPI slave's interrupt while flash is busy. In this mode the bus is started
  with a flash-safe interrupt, and everything it calls is in RAM. Normal boots
  keep the old interrupt setting. Bench: 17,408 status reads answered during
  flash writes, none failed.
- **Lost frames in long streams.** The first bench run rejected most blocks:
  at 1 MHz with 15 us gaps about 5 of 2050 frames never arrived (none short or
  damaged). Raising the SPI interrupt to level 2, ahead of the tick and USB,
  fixed it from 15 us up. At 10-12 us frames are still lost, so the datasheet
  asks for 20 us. The earlier back-to-back test (10 frames) was too short to
  show this, and a PC simulation can't.
- **Glitch filters: the default (PLL) clock.** Wi-Fi never starts in this mode,
  and filters enabled before Wi-Fi once blocked the pins (C1), so the crystal
  clock was tried first: every 4 MHz readout failed. The PLL clock works here.
- **Found on the way:** `drive()` (legacy read-back) was linked into flash,
  though the GPIO interrupt runs during flash writes. A legacy read in the few
  ms of a flash write (boot counter, 5 s after power-on) could have crashed
  the receiver. Now in RAM.
- **Bench:** `spi_host.py bus-update` 23/23 (1 MHz, 20 us gaps): refusals,
  faulty blocks, abort, full 1.03 MB image with 0 retries into the other slot.
  111 ms to send a block, 68 ms to write it (worst 78), verify 0.7 s, so about
  45 s of bus and flash time. `--power-cycle`: unplugged after 126 of 252
  blocks, the C5 started the old firmware from its old slot.
- **On a PC:** `bus_update.c` and `regs.c` against a simulated flash and clock,
  for what the bench can't force (aborts during a write and a verify, flash
  write errors).

## Flashing: why uploads avoid esptool's USB reset (2026-10-16)

With ESP-IDF 6.0.2 firmware running, esptool's DTR/RTS reset of the USB
Serial/JTAG port wedges the XIAO's USB (writes time out) until it is
unplugged:

| Firmware running when esptool resets | Result |
|---|---|
| ROM loader (BOOT held at plug-in) | works, every time |
| Plain scaffold | wedged |
| Scaffold, CPU switched to the crystal | wedged |
| Scaffold with the interrupt-driven USB driver (as esp-sdr) | wedged |

esp-sdr (its own pinned IDF commit) does not wedge, so the cause is somewhere
in IDF 6.0.2's startup; it wasn't pinned down further. C5VRX avoids the reset
the same way we do: the firmware answers console key `B` (reboot into the ROM
loader), and `tools/pio_upload.py` flashes with no reset and starts the new
firmware with a watchdog reset (on the C6 test host: an LP watchdog armed by
hand, since esptool has none for the C6).

**Stuck console after a reset (fixed):** after the watchdog reset the XIAO
re-enumerates; if the app starts while the host still holds the USB bus in
reset, the serial IN FIFO can stay full for good (7 of 9 boots after
padtest). A guard task in `src/dlboot.c` re-issues the FIFO flush and then
resets the serial IN FIFO when it stays full while the host polls.

## Video notes (for Phase D)

C5VRX demonstrates composite video from a XIAO C5: MODEM_DIAG I/Q looped out
through GPIO pads into PARLIO RX (40 MS/s, Q4/I4) and a circular GDMA ring; a
BitScrambler demodulates it; PARLIO TX clocks it out to a 6-bit resistor
ladder (240 R .. 8.2 k) summed onto one VIDEO node.

- **RSSI in video mode** must use the same 4-bit samples (PARLIO RX has at
  most 8 lanes): ~15 dB at a fixed gain (B3), so video mode needs gain
  ranging: RSSI = measured power - current gain from a measured gain table
  (the noise floor rises a steady 2 dB per gain index above ~30).
- **Pins.** 8 IQ loopback pads (GPIO2-5, 26-28, D2) + 6 ladder (D3-D7, D9)
  + 3 SPI + 1 RSSI PWM = 18 GPIOs, no spare.
- **Quality.** C5VRX is not yet reliable at range; 6-bit output; ±180°
  phase-step ambiguity. No audio.

## Known risks

- The I/Q path and the PHY routines are undocumented. An Espressif PHY
  library update or chip revision can break them: the IDF version is pinned
  (6.0.2, libphy SHA-256 as C5VRX verifies).
- Close-range overload at the gate: with the antenna, 600 mW clips the
  receiver across most of a room (C4). Without it, nothing clipped on the
  bench. Near/far with one close digital quad cost ~2 dB (C4); several
  close quads at race power are still untested (track).
- The receiver takes over the radio: no Wi-Fi while receiving (Wi-Fi only
  in update mode, Phase E).
