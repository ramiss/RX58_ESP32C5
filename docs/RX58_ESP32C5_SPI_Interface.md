# RX58_ESP32C5 SPI Interface

**Datasheet for hosts of the ESP32-C5 RX5808 replacement receiver**

Version 0.12 (draft), 2026-12-19. This document is licensed under
[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/): anyone may
implement this interface in host software under any license, including MIT.
The receiver firmware itself is GPL-3.0-only and is a separate work.

> **This is the one reference for host developers.** Everything a host
> needs is here: wiring, bus timing, registers, the extension, readout
> blocks, units, a checklist of the mistakes hosts have actually made
> (12.6), how to debug a host from the receiver's console (12.7), and the
> host setups it has been tested with (12.8). The README only summarises it.
>
> **Status.** Matches firmware 0.12 and is bench-tested against 0.11 (13
> lists what was verified when). The bus firmware update (7.6) is new in 0.12
> and bench-tested, including a power cycle halfway. Values still marked **[TBV]** are not yet
> measured and may change in version 1.0. Legacy behaviour follows the
> Richwave RTC6715 / RX5808 that existing hosts rely on.

---

## Contents

1. [Overview](#1-overview)
2. [Pins and electrical](#2-pins-and-electrical)
3. [Bus protocol](#3-bus-protocol)
4. [RX5808 registers (legacy)](#4-rx5808-registers-legacy)
5. [Register read-back](#5-register-read-back)
6. [Compatibility summary](#6-compatibility-summary)
7. [Extension: the EXT register](#7-extension-the-ext-register)
8. [Extension: fast readout](#8-extension-fast-readout)
9. [Readout blocks](#9-readout-blocks)
10. [RSSI output and units](#10-rssi-output-and-units)
11. [Timing summary](#11-timing-summary)
12. [Host integration guide](#12-host-integration-guide)
13. [Revision history](#13-revision-history)

---

## 1. Overview

The RX58_ESP32C5 is a Seeed XIAO ESP32-C5 running receiver firmware that makes
it behave like an RX5808 5.8 GHz FPV receiver module. A host that already
drives an RX5808 over its 3-wire bus and reads its analog RSSI pin works
without changes.

The receiver has four modes:

| Mode | What it does | RSSI pin | Video pin |
|---|---|---|---|
| **RX5808 mode** (default) | Receives one channel continuously, like an RX5808, with full-range RSSI (thousands of readings per second) | That channel | Blanked |
| **Video mode** (extension) | Receives one channel with composite video out | That channel, reduced accuracy [TBV] | Composite video (CVBS) |
| **Multi-channel mode** (extension) | Hops between up to 8 channels, about 1000 readings per second on each | One selected channel | Blanked |
| **Band-scan mode** (extension) | Sweeps a frequency range on its own (5181-5945 MHz in 2 MHz bins by default) and keeps each bin's peak and mean for the host to read as a spectrum (9.4) | No-signal level | Blanked |

Video and full-range RSSI cannot share the C5's capture hardware, so video
is its own mode. Lap-timing hosts need no video and use RX5808 mode; goggle
and video-diversity hosts select video mode (7.2).

Every power-on starts in RX5808 mode. A host that wants another mode
requests it as soon as it has found the receiver; the switch happens in
place, without a restart, and the host confirms it by reading INFO
(7.4). RX5808, multi-channel and band-scan mode switch within about 10 ms.

Multi-channel mode is time-multiplexed, not simultaneous: the receiver sees
one channel at a time and visits each in turn, roughly every millisecond.
The host reads every channel's **peak RSSI and the time of that peak** over
the same 3 wires (sections 8-9), so one host can time up to 8 pilots.

Hosts that never use the extension see a plain RX5808. Every extension frame
uses a register address the RTC6715 marks as reserved, so legacy hosts never
send one by accident.

---

## 2. Pins and electrical

### 2.1 Pins

| RX5808 pin | Function | XIAO ESP32-C5 pad (GPIO) | Direction |
|---|---|---|---|
| CH1 | SPI DATA | D10 (GPIO10) | Bidirectional |
| CH2 | SPI SELECT (latch enable, active low) | D8 (GPIO8) | Input |
| CH3 | SPI CLOCK | D1 (GPIO0) | Input |
| RSSI | Analog RSSI | D0 (GPIO1), PWM through an RC filter | Output |
| VIDEO | Composite video | 6-resistor ladder on D3-D9 | Output |
| A6.5M | Audio | Not provided | - |
| +5V | Supply | XIAO 5V pin | - |
| GND | Ground | XIAO GND | - |

The RX5808 module needs the "SPI_EN mod" to use its bus; the C5 is always in
SPI mode.

### 2.2 Electrical

| Parameter | Value |
|---|---|
| Supply | 5 V on the XIAO 5V pin (USB-C may power it instead) |
| Supply current | [TBV] (Wi-Fi receive-only; expected below 150 mA) |
| Logic levels | **3.3 V.** The C5's pins are **not 5 V tolerant.** Hosts with 5 V logic (Arduino Uno/Nano/Mega nodes) need a level shifter on all three bus lines. 3.3 V hosts (ESP32, STM32, RP2040) connect directly. |
| DATA | Driven by the host for writes; driven by the C5 only during read frames while its SELECT is low. A **330 Ω series resistor** in the DATA line is recommended to limit current if host and C5 ever drive at once. |
| SELECT, CLOCK | Inputs. Keep them defined at power-up (host pin driven, or 10 kΩ pull-up on SELECT). |
| RSSI output | About 0.4 V (no signal) to 1.19 V on a real RX5808's curve, full scale 1.32 V, source impedance about 1.6 kΩ (section 10) |
| Antenna | The XIAO ESP32-C5's antenna on its U.FL socket gives RX5808 sensitivity. Without it the receiver is 30-40 dB less sensitive, which lap timers may use on purpose (10.3). |
| Video | About 1 Vpp into 75 Ω (from the C5VRX resistor ladder) [TBV] |

### 2.3 Shared bus

Several receivers may share DATA and CLOCK, each with its own SELECT (as
RotorHazard's 8-node boards do). A receiver ignores CLOCK and DATA while its
SELECT is high and never drives DATA unless its own SELECT is low.

---

## 3. Bus protocol

### 3.1 Frame

A frame is SELECT going low, at least 25 CLOCK pulses, and SELECT going high.
Bits are sent **LSB first** and sampled on the **rising** edge of CLOCK.

| Bits on the wire | Field |
|---|---|
| 1-4 | Register address A0, A1, A2, A3 |
| 5 | R/W: **1 = write**, 0 = read |
| 6-25 | Data D0 ... D19 |

```
SELECT ‾‾‾‾\_______________________________________________/‾‾‾‾
CLOCK  _____/‾\_/‾\_/‾\_/‾\_/‾\_/‾\_ ... _/‾\_/‾\_______________
DATA   ======A0==A1==A2==A3==RW==D0== ... =D18=D19=============
             ^ sampled on each rising edge          ^ latched on SELECT rising
```

- **Writes take effect when SELECT rises.**
- **Extra clocks** after the 25th are ignored, so hosts that send 32-clock
  (4-byte) frames work.
- **Every bit, including D19, must be held after its rising edge** (3.3).
  Hardware SPI hosts: send 32 clocks, not a 25-bit transfer.
- **Frames of fewer than 25 clocks** are discarded.
- **A frame of all ones** (25 or more 1 bits) is ignored: it is what an
  undriven bus reads through a pull-up, not a command. (As a write it
  would be 0x0F = 0xFFFFF; hosts reset with 0x0F = 0.)
- **CLOCK idles low** (SPI mode 0). DATA may change while CLOCK is low.

### 3.2 Bus speed

| | Minimum | Maximum |
|---|---|---|
| Write frames | any (the C5 has no timeout) | 4 MHz |
| Legacy read frames (section 5): address and R/W bits | 40 µs per bit | - |
| Legacy read frames: data bits | CLOCK low 10 µs, high 5 µs | - |
| Fast readout frames (section 8) | - | 4 MHz |
| Time between frames (SELECT high) | 10 µs | - |

Existing hosts range from about 1.1 kbit/s (FPVRaceOne, RotorHazard) to
4 MHz hardware SPI; all are within range for writes, provided they meet
the edge timing in 3.3.

### 3.3 Edge timing (all frames)

The C5 receives frames with an SPI slave peripheral, behind short input
glitch filters, so it samples each bit a little **after** the CLOCK rising
edge. DATA must still be valid then.

| | Requirement | Tested |
|---|---|---|
| DATA setup before CLOCK rises | >= 125 ns | 125 ns (4 MHz, DATA changed on the falling edge) |
| DATA hold after CLOCK rises | >= 125 ns: **change DATA only while CLOCK is low** | 125 ns |
| CLOCK high / low | >= 125 ns each (4 MHz) | 125 ns |
| Last CLOCK fall to SELECT rise | >= 125 ns | 125 ns to 1 µs |
| SELECT high between frames | >= 10 µs | 10 µs |

**Hardware SPI masters: send 32 clocks per write frame, never 25.** At
the end of a transfer an SPI master may let DATA go (to idle or high
impedance) right at the last clock edge, so the last bit has no hold time.
In a 25-clock frame that bit is D19. An ESP32-C6 SPI master doing 25-bit
transfers lost D19 on every frame: READ_SELECT (0xB0000) arrived as a write
of 0 to SLOT3 (0x30000), so no readout ever started. With 32 clocks the
last 7 clocks are padding, which the C5 ignores (3.1), and D19 is held like
every other bit. The frame word is unchanged: bits 25-31 = 0.

Bit-banged hosts that set DATA while CLOCK is low and hold it through the
high phase meet this table at any speed up to 4 MHz.

---

## 4. RX5808 registers (legacy)

All registers are 20 bits. Writes to them are stored and read back as written
(section 5), whether or not the C5 acts on them.

| Addr | RTC6715 name | Default | C5 behaviour |
|---|---|---|---|
| 0x00 | Synthesizer A (R counter) | 0x00008 | **Used.** R in the frequency formula; 8 for an 8 MHz reference. |
| 0x01 | Synthesizer B (N, A) | 0x02A05 (5865 MHz) | **Used.** Tunes the receiver (4.1). |
| 0x02 | Synthesizer C | 0xDB643 | Stored only |
| 0x03 | Synthesizer D | 0x03980 | Stored only |
| 0x04 | VCO switch-cap control | 0x1E1CE | Stored only |
| 0x05 | DFC control | 0x7E1D2 | Stored only |
| 0x06 | 6 MHz audio demodulator | 0x82408 | Stored only |
| 0x07 | 6.5 MHz audio demodulator | 0x82408 | Stored only |
| 0x08 | Receiver control 1 | 0x03F40 | Stored only |
| 0x09 | Receiver control 2 | 0xB2018 | Stored only |
| 0x0A | Power-down control | 0x10C13 | **Used** (4.2) |
| 0x0B-0x0D | Reserved | 0 | Stored only (0x0C and 0x0D carry the image in bus-update mode, 7.6) |
| 0x0E | Reserved in the RTC6715 | - | **EXT register** (section 7); read = identify |
| 0x0F | State | 0 | **Write = reset/wake** (4.3) |

Defaults are the RTC6715 datasheet's binary rows.

### 4.1 Tuning (0x01)

```
tf = (f_MHz - 479) / 2          (integer division)
N  = tf / 32,  A = tf % 32
register 0x01 = (N << 7) | A
```

The C5 decodes the register back to a frequency and tunes to it:

```
f_MHz = 2 * (N * 32 + A) * (8 / R) + 479      (R from register 0x00, default 8)
```

As on a real RX5808 the step is 2 MHz: an even frequency lands 1 MHz low
(5658 tunes 5657). That is well inside the channel bandwidth.

| Range | Behaviour |
|---|---|
| 5645-5945 MHz (all FPV bands except L) | Tuned and verified |
| 5180-5644 MHz | Tuned (real signals seen there in band scans); outside FPV use. Level assumed flat within a few dB; not verified with a VTX |
| Outside 5180-5945 MHz | Stored; the receiver stays on its previous frequency |

**Worked example, 5658 MHz (RaceBand R1):** tf = 2589, N = 80, A = 29,
register = 0x0281D. On the wire, in order:

```
A0..A3 = 1 0 0 0      (address 0x1)
R/W    = 1            (write)
D0..D19= 1 0 1 1 1 0 0 0 0 0 0 1 0 1 0 0 0 0 0 0
```

RSSI is valid within **35 ms** of the frame ending (SELECT rising); hosts
already wait at least that long. (Measured: the first reading after a
retune is already valid, about 0.35 ms later.)

### 4.2 Power-down (0x0A)

| Value written | Effect |
|---|---|
| 0xFFFFF (all ones) | Power down: RSSI pin at about 0 V, video blanked |
| Anything else (0x10C13 default, 0xD0DF3, 0xD55F3, 0xF2FFF, ...) | Receiver on, video on |

Only the all-ones value powers down. The per-bit meanings are not
documented reliably and hosts disagree: Chorus RF Laptimer reads RSSI after
writing 0xF2FFF, which sets mixer and IF power-down bits, so decoding
individual bits would break working hosts. The video power-down bits
(18 PD_VAMP, 19 PD_VCLAMP) are ignored by default, because RSSI-only hosts
set them and goggle hosts must not lose video; an option may honour them
later.

### 4.3 Reset (0x0F)

Writing 0x0F (any data, hosts use 0) resets every register to its default,
leaves power-down, and keeps the current frequency until 0x01 is written.
Legacy hosts write 0x0F to wake from power-down.

---

## 5. Register read-back

A real RX5808 does not answer reads. The RX58_ESP32C5 does, using the
RTC6715 read protocol, so hosts can verify tuning (RotorHazard's
`TEST_RX_REGISTER`) and detect the C5 (section 7.3).

### 5.1 Read frame

1. SELECT low.
2. Send the address A0-A3 and R/W = **0** on rising edges, as for a write.
   **Each of these 5 bits must take at least 40 µs** (25 kbit/s); the C5 uses
   this to tell a read from a fast write.
3. After the R/W bit, the host releases DATA (input with pull-up) while
   CLOCK is low.
4. The C5 drives D0 **only once the host has released DATA**, and D0 is
   valid within 5 µs of that release. (If D0 is 0 the C5 may drive it
   earlier: the host is already holding the line low after sending R/W = 0,
   so the two never disagree.) Each following bit is valid within 5 µs of
   each following falling edge of CLOCK.
5. The host samples DATA while CLOCK is low, at least 10 µs after the
   falling edge, then raises CLOCK and holds it high at least 5 µs. It
   reads 20 bits (fewer is allowed).
6. SELECT high. The C5 releases DATA within 5 µs.
7. The host resumes driving DATA no sooner than 10 µs after SELECT rises.

RotorHazard's timing meets this: 900 µs per address bit, release of DATA
about 300 µs after the R/W bit, then 10 µs per clock phase.

```
SELECT ‾‾\____________________________________________________/‾‾‾
CLOCK  ___/‾\_/‾\_/‾\_/‾\_/‾\______/‾‾\____/‾‾\__ ... __/‾‾\_______
DATA   ==A0==A1==A2==A3==R/W=0==>|-D0------|-D1----- ... -D19-|  (released)
       host drives (>= 40 us/bit)   C5 drives, changing after each falling edge
```

### 5.2 What a read returns

| Register | Returns |
|---|---|
| 0x00-0x0D | The stored value (as last written, or the default) |
| 0x0E | Identify word (section 7.3) |
| 0x0F | 0x00000 |

**Example:** after tuning 5658 MHz, a read of 0x01 returns 0x0281D.

---

## 6. Compatibility summary

| RX5808 / RTC6715 function | RX58_ESP32C5 | Notes / alternative |
|---|---|---|
| Tuning via 0x01 | Yes | 5645-5945 MHz verified; 2 MHz step like the RX5808 |
| R counter 0x00 | Yes | |
| Power-down 0x0A = 0xFFFFF | Yes | |
| Reset/wake via 0x0F | Yes | |
| Analog RSSI pin | Yes | PWM + RC; curve matched to two real modules, with about 4 dB more headroom (10.1) |
| RSSI valid after tune | Yes, within 35 ms | Measured ~0.35 ms |
| Register read-back | **Yes (better than the original)** | Real modules never answer |
| Composite video | Yes (video mode, selected with EXT MODE = 2) | 6-bit; image quality below an RX5808 at long range [TBV]. Not in the default RX5808 mode |
| Video off via PD_VAMP / PD_VCLAMP | Ignored by default | RSSI-only hosts set these bits; honouring them would blank goggle hosts' video |
| Audio output (A6.5M) | **No** | No pin or audio decoder. Possible on a future custom board. |
| Synthesizer/VCO/DFC/audio/receiver tuning registers 0x02-0x09 | Stored only | Different radio; these have no meaning on the C5 |
| RSSI squelch, IF/video gain registers | No | Use the EXT GAIN register (7.2) instead |
| Parallel channel select (no SPI_EN mod) | Optional, off by default | Selects band E from the CH1-3 levels. Enabled in the receiver's settings; it can't be auto-detected because an idle SPI bus looks like a valid channel code. |
| 5 V logic | **No** | Level shifter needed; see 2.2 |
| Multiple channels at once | **Extension** | Multi-channel mode (sections 7-9) |

---

## 7. Extension: the EXT register

### 7.1 EXT write (address 0x0E)

An EXT write is a normal write frame to address 0x0E. Its 20 data bits hold
a sub-register number and a 16-bit value:

| Data bits | Field |
|---|---|
| D19-D16 | Sub-register (0-15) |
| D15-D0 | Value |

### 7.2 Sub-registers

| Sub | Name | Value | Meaning |
|---|---|---|---|
| 0x0 | MODE | 0-3 | 0 = RX5808 mode, 1 = multi-channel mode, 2 = video mode, 3 = band-scan mode (9.4). The receiver switches in place, without restarting, keeping every register, slot and scan setting: **between RX5808, multi-channel and band-scan mode within 10 ms** (measured under 1 ms for RX5808 <-> multi-channel); into or out of video mode up to 2 s [TBV]. During the switch the RSSI pin holds its floor level and INFO reports the switch (9.1); the switch is confirmed when INFO reports the new mode with no switch in progress (7.4). Writing the mode already in use does nothing. **Every power-on starts in RX5808 mode** (7.4). |
| 0x1-0x8 | SLOT1_MHZ ... SLOT8_MHZ | 0 or 5180-5945 | Frequency of slot *n* in MHz (exact, no 2 MHz step); 0 = slot off. Takes effect at the next hop cycle. Moving an active slot to another frequency clears that slot's peak, latest reading and smoothing history: the first PEAKS interval after the write contains only readings at the new frequency (9.2). |
| 0x9 | RSSI_PIN_SLOT | 1-8 | The slot whose RSSI drives the analog pin in multi-channel mode. Default 1. |
| 0xA | GAIN | 0, or 1-83 | 0 = firmware default (51). 1-83 forces that receiver gain index. Lower values avoid overload with a quad very close to the receiver. |
| 0xB | READ_SELECT | 0-4, 0x80 + n, or 0x83 + page × 256 | *n*: snapshot block *n* for the next frame, which must be its readout frame (section 8). 0x80 + *n*: re-arm the last snapshot for one more readout frame, without taking a new one (a retry that keeps a PEAKS interval intact). Block 3 is paged: 0x83 + (page << 8) arms that page of the same snapshot (9.4). |
| 0xC | OPTIONS | bit field | Bit 0: smoothing (median of 3, 1 = on, default on). Others reserved, write 0. |
| 0xD | UPDATE | 0xB007, 0xB108 or 0 | 0xB007: restart into Wi-Fi firmware update mode (7.5). 0xB108: restart into bus-update mode (7.6). 0, in either update mode: leave it (restart into RX5808 mode). Other values are ignored, so a stray write can't start an update. |
| 0xE | SCAN | parameter | Band-scan setting: D15-D12 = parameter, D11-D0 = value (table below). |
| 0xF | NOP | any | Does nothing |

In multi-channel mode, a legacy 0x01 write sets the frequency of the
RSSI_PIN_SLOT slot, so the RSSI pin keeps following the host's tuning.

**SCAN parameters** (sub 0xE). Frequencies are written as MHz - 5000.
Values out of range are ignored. They can be written in any mode and are
kept across mode switches; power-on restores the defaults.

| Parameter (D15-D12) | Name | Value (D11-D0) | Default |
|---|---|---|---|
| 0 | START | first bin, MHz - 5000: 180-945 | 181 (5181 MHz) |
| 1 | END | last bin, MHz - 5000: 180-945 | 945 (5945 MHz) |
| 2 | STEP | bin spacing in MHz: 1-16 | 2 |
| 3-15 | Reserved | | |

The bins are START, START + STEP, ... up to END, rounded down onto that
grid (an END below START gives one bin). That is at most 766 bins (1 MHz
steps); the default is 383. Any change takes effect at once: the sweep
starts again from START, the current interval is emptied, and the next
Block 3 snapshot reports it as missed (9.4).

**Example: scan 5645-5945 MHz in 4 MHz steps.** Data = 0xE0000 |
(0 << 12) | 645, then 0xE0000 | (1 << 12) | 945, then 0xE0000 | (2 << 12) | 4.

**Example: enter multi-channel mode.** Address 0xE, write, data 0x00001:

```
A0..A3 = 0 1 1 1      R/W = 1
D0..D19= 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0   0 0 0 0   (D16-D19 = sub 0)
```

**Example: slot 3 = 5732 MHz (R3).** Data = (3 << 16) | 5732 = 0x31664.

### 7.3 Identify

A read of register 0x0E (section 5) returns:

| Bits | Value |
|---|---|
| D19-D12 | 0xC5 (identify byte) |
| D11-D8 | Protocol major version (0) |
| D7-D0 | Protocol minor version (12 for this document) |

So version 0.12 returns **0xC500C** (0.11 returned 0xC500B). Match the
identify byte (`(value >> 12) == 0xC5`), not the whole word, and check the
version only for the features it adds. A real RX5808 does not drive DATA; with
a pull-up the host reads 0xFFFFF, and without one an undefined value that
won't match. Hosts should only use the extension after a matching identify.

### 7.4 Mode at power-on and mode switching

**Every power-on starts in RX5808 mode**, with every setting at its
default: the RTC6715 registers (section 4), GAIN, OPTIONS, READ_SELECT,
the slots (slot 1 follows register 0x01, slots 2-8 off, RSSI_PIN_SLOT
1) and the SCAN parameters. Nothing is kept across power cycles, so a
receiver moved from one host to another always starts as a plain RX5808,
and legacy hosts never see another mode.

Mode switches happen in place, without a restart. RX5808, multi-channel
and band-scan mode share the same receiver path, so switching between them
is quick (within 10 ms; measured under 1 ms); video mode uses different hardware and
takes longer (up to 2 s [TBV]). A 0x0F reset write (section 4.3) does not
change the mode.

**At start-up, a host that uses the extension:**

1. Detects the C5 (section 12.1).
2. Writes MODE with the mode it wants (skip for RX5808 mode, the
   power-on mode).
3. Confirms the switch: reads INFO (block 0, section 9.1) until byte 6
   reports the requested mode and flags bit 1 (switch in progress) is
   clear. For multi-channel mode this is expected within 10 ms (usually the
   first INFO read already shows it);
   give up after 2 s and treat the receiver as a plain RX5808.
4. Writes its mode's settings (slots, RSSI_PIN_SLOT, GAIN) as needed. Slot
   writes may also come before the MODE write; they are kept by the
   switch.

**If the receiver restarts** (power glitch, brown-out), it comes back in
RX5808 mode. A host in another mode notices this in the PEAKS block (the
sequence number starts again: the first snapshot after power-on is 1) or by
reading INFO, and repeats steps 2-4.

### 7.5 Firmware update mode

The receiver's firmware can be updated over Wi-Fi without unplugging it. (A
host that can fetch the image itself may use the bus instead: 7.6.)
In **update mode** the C5 stops receiving and runs a Wi-Fi access point
instead:

| | |
|---|---|
| Network | `RX58-XXXX` (XXXX = end of the C5's MAC address), 2.4 GHz |
| Password | `rx58update` (WPA2) |
| Page | http://192.168.4.1 (phones usually open it by themselves) |
| File | the release's `RX58_ESP32C5-firmware.bin` (not the merged image) |

The page checks the file, writes it to the other of the two firmware slots
and restarts into it. If the new firmware fails before its first RSSI
readings, the C5 goes back to the previous one on its next restart.

**Entering update mode:**

- **Host:** EXT UPDATE = 0xB007 (7.2). The C5 restarts into update mode
  (about 1 s).
- **Legacy hosts:** power the receiver on (or press the XIAO's RESET
  button) four times in a row, each time within 5 s of the last. A
  brown-out or crash restart doesn't count.

**Leaving it:** after a successful update (restart into the new firmware),
from the page, with EXT UPDATE = 0 from the host, or by itself after 10
minutes without an upload. In every case the C5 restarts into RX5808 mode
as at power-on (7.4).

**The bus in update mode:** register writes are stored and reads answer as
usual, and the identify read works. INFO (block 0) reports mode 4 (update),
flags bit 1 set (RSSI not valid), the update's state in byte 10 and its
progress in bytes 12-13 (9.1). The other blocks are empty: their readout
reads as all ones and fails the CRC. The analog RSSI pin holds the
no-signal level (about 0.37 V).

**A host that offers updates:**

1. Check INFO capability bit 4 (update) after detecting the C5 (12.1).
2. Write EXT UPDATE = 0xB007. Tell the user the network name prefix and
   password.
3. Read INFO every second or so. Within a few seconds it reports mode 4;
   show the state and progress. (Update mode is reported in INFO only;
   it can't be selected with MODE.)
4. When INFO reports state 4 (done), or the C5 stops answering and comes
   back in RX5808 mode, read the new firmware version from INFO and apply
   the host's mode and settings again (7.4).

### 7.6 Firmware update over the bus

A host that has the image itself (for example, received over Bluetooth) can
write it to the C5 over the same 3 wires, with no Wi-Fi. Available when INFO
capability bit 6 is set (firmware 0.12 and later). The image is the
release's `RX58_ESP32C5-firmware.bin`, not the merged image.

**Entering:** EXT UPDATE = 0xB108. The C5 restarts into **bus-update mode**
(0.6 s). INFO then reports mode 4, and block 4 below becomes
readable. Block 4 tells the two update modes apart: in Wi-Fi update mode
(7.5) it reads all ones. To go from one to the other, leave first.

**Leaving:** EXT UPDATE = 0, or no write to 0x0C or 0x0D for 60 s (status
reads don't count). The C5 restarts into RX5808 mode with its old firmware.
Once state 5 is reached the new firmware is selected, and both are ignored.

**Registers.** They act only in bus-update mode. In every other mode 0x0C and
0x0D just store what is written, so a stray write can't change the flash.

*Control*, address 0x0D: D19-D16 = op, D15-D0 = value.

| Op | Name | Value | Accepted in state |
|---|---|---|---|
| 1 | SIZE_LO | image size in bytes, bits 0-15 | 0 |
| 2 | SIZE_HI | image size, bits 16-31 | 0 |
| 3 | CRC_LO | image CRC-32, bits 0-15 | 0 |
| 4 | CRC_HI | image CRC-32, bits 16-31 | 0 |
| 5 | BLOCK_START | block index, from 0 | 1, 3 |
| 6 | BLOCK_COMMIT | CRC-16 of the block's bytes | 1, 3 |
| 7 | FINISH | 0 | 1, 3 |
| 8 | ABORT | 0 | all but 5 |

Any op in another state is ignored. Ops 1-4 may come in any order; the C5
checks the size once it has all four. The CRC-32 is the IEEE one, as zlib's
`crc32()` (`123456789` gives 0xCBF43926). The CRC-16 is that of section 8.

*Data*, address 0x0C: D15-D0 = the next two image bytes, the first one in
D7-D0. D19-D16 = 0; words with other values there are ignored.

**Blocks** are 4096 bytes (2048 data words). The last one is shorter:
size - index × 4096 bytes. If that is odd, the high byte of the last data
word is ignored. The CRC-16 covers the real bytes only.

**Status: block 4 (16 bytes)**, read with READ_SELECT = 4 (section 8):

| Offset | Size | Field |
|---|---|---|
| 0 | 1 | 0xC5 |
| 1 | 1 | State (below) |
| 2 | 1 | Error (below) |
| 3 | 1 | 0 |
| 4 | 4 | Bytes written to flash |
| 8 | 2 | Next expected block index (after the last block: the number of blocks) |
| 10 | 4 | 0 |
| 14 | 2 | CRC-16 |

| State | Meaning | What the host does |
|---|---|---|
| 0 | Waiting for size and CRC-32 | Ops 1-4 |
| 1 | Ready for a block | Send the next expected block, or FINISH after the last |
| 2 | Writing flash | Only status reads until the state changes |
| 3 | Last block (or FINISH) rejected, nothing written | Send the next expected block again |
| 4 | Verifying the image | Only status reads |
| 5 | Done: the new firmware is selected. Held for 1.5 s, then the C5 restarts | Wait for the restart |
| 6 | Failed | ABORT to start over, or leave |

| Error | Meaning |
|---|---|
| 0 | None |
| 1 | Size zero, or larger than the firmware slot (3 MB) |
| 2 | Could not start writing flash |
| 3 | Flash write or read error |
| 4 | Block rejected: CRC-16, number of data words, index past the expected one, no BLOCK_START, or FINISH before the last block |
| 5 | The image in flash doesn't match the CRC-32 |
| 6 | Not a valid image: other chip, other project, merged image, or damaged |
| 7 | Reserved (timeout). Never reported: a timeout restarts the C5 |

**Sequence:**

1. Check INFO capability bit 6. Write EXT UPDATE = 0xB108. Wait about 1 s,
   then read INFO until it reports mode 4 and block 4 until it reports state 0.
2. Write ops 1-4. Read the status: state 1, or 6 with error 1.
3. For each block: BLOCK_START (index), the data words in order,
   BLOCK_COMMIT (CRC-16). Then read the status every few ms until the state
   is no longer 2. The block is in flash when the next expected index has
   advanced. On state 3, or if the index has not advanced, send the block
   again from BLOCK_START.
4. After the last block, FINISH. The C5 reads the image back and checks its
   CRC-32 and its built-in hash. Read the status until state 5 (or 6).
5. The C5 restarts into the new firmware, in RX5808 mode. Read the firmware
   version from INFO and apply the host's mode and settings again (7.4).

**Retries are safe.** A block whose index was already written is accepted and
ignored, without an error. A lost BLOCK_START, data word or BLOCK_COMMIT can
only cause a rejected or unfinished block, never a wrong one.

**ABORT** drops the update and returns to state 0. While flash is being
written or verified it takes effect when that step ends, so read the status
until state 0.

**Flash writes and the bus.** In this mode the C5 handles the bus from RAM and
answers status reads while it writes flash (bench: 17,408 reads during flash
writes, none failed). If a status read does fail its CRC, repeat it. Send
nothing else in states 2 and 4: control and data writes other than ABORT are
ignored.

**Frame gap: keep SELECT high for at least 20 µs between the frames of a
block.** A long stream needs more than the 10 µs of section 3. On the bench
every block arrived at 15 µs and above, at 1 and 4 MHz; at 10-12 µs frames
were lost and nearly every block was rejected.

**If it goes wrong,** the old firmware stays: it is replaced as the one to
start only after the whole image has been verified. A power cycle before
state 5 starts the old firmware. After an update, a new firmware that fails
before its first RSSI readings is dropped at the next restart, as with the
Wi-Fi update (7.5).

**INFO in bus-update mode:** mode 4 and flags bit 1 set, as in 7.5. Byte 10 is
0 waiting for size and CRC, 2 receiving, 3 verifying, 4 done, 0xFF failed
(1 is not used); bytes 12-13 are the progress. The RSSI pin holds the
no-signal level.

**Timing** (measured at 1 MHz with 20 µs gaps, a 1.03 MB image of 252 blocks):

| | Value |
|---|---|
| EXT UPDATE = 0xB108 to state 0 | 0.6 s |
| Sending one block (2050 frames of 32 clocks) | 111 ms |
| BLOCK_COMMIT to state 1 (4 KB flash erase and write) | 68 ms, worst 78 ms. Flash slows with age: allow 1 s |
| FINISH to state 5 | 0.7 s |
| Whole image, bus and flash time | about 45 s |

---

## 8. Extension: fast readout

Fast readout moves a block of data from the C5 to the host at any speed up
to 4 MHz, using the C5's SPI hardware. It takes two frames:

1. **Request.** An EXT write of READ_SELECT = *n* (section 7.2). When SELECT
   rises, the C5 takes a snapshot of block *n*. For the PEAKS block this also
   starts a new peak interval (9.2).
2. **Wait** at least **50 µs**.
3. **Readout frame: the very next frame.** The C5 cannot tell a readout
   frame from a write when SELECT falls, so it treats the frame right after
   a request as the readout. Send nothing else in between (on a shared bus,
   other modules' frames with this receiver's SELECT high don't count).
   1. The host sets DATA as input with pull-up and takes SELECT low.
   2. It waits at least **20 µs**, then sends 8 × L clocks (L = block
      length in bytes).
   3. The C5 drives DATA throughout. Bit 0 of byte 0 is valid before the
      first rising edge, and each next bit follows the next falling edge.
   4. The host samples on each rising edge.
   5. SELECT high. The C5 releases DATA within 5 µs.
4. The host may drive DATA again **10 µs** after SELECT rises.

A host may stop early (fewer clocks) or clock past the end; bits past the
end read as 1. A block is at most 64 bytes, one SPI transfer of the C5's
hardware without DMA.

**Retry:** a request arms exactly one readout frame. To read the same
snapshot again (for example after a CRC error), send READ_SELECT = 0x80 + *n*
and another readout frame: the C5 sends the same bytes without taking a new
snapshot, so a PEAKS interval is not reset by the retry.

**Paged blocks** (Block 3, 9.4) are longer than one frame. READ_SELECT = 3
takes the snapshot and arms page 0; READ_SELECT = 0x83 + (page << 8) arms
another page of the same snapshot, and is also its retry.

```
         request (write, READ_SELECT=1)        readout frame
SELECT ‾\________________________/‾‾‾ >=50us ‾\__ >=20us __________________/‾‾
CLOCK  _/‾\_/‾\ ... _/‾\_/‾\_________________________/‾\_/‾\_/‾\ ... /‾\____
DATA   ==host drives 25 bits====  (host input) ======b0===b1==b2 ... ==== (C5)
```

Byte order: blocks are little-endian, and each byte is sent LSB first, so
the whole block is one LSB-first bit stream. Every block ends with a
**CRC-16/CCITT-FALSE** (polynomial 0x1021, initial value 0xFFFF, no
reflection, no final XOR), sent little-endian, over all the bytes before
it. Test vector: the 9 ASCII bytes `123456789` give 0x29B1. A host must
discard a block whose CRC does not match, and may read it again (see above).

---

## 9. Readout blocks

### 9.1 Block 0: INFO (16 bytes)

| Offset | Size | Field |
|---|---|---|
| 0 | 1 | 0xC5 (identify) |
| 1 | 1 | Protocol major version |
| 2 | 1 | Protocol minor version |
| 3 | 1 | Capabilities: bit 0 video, bit 1 multi-channel, bit 2 fast readout, bit 3 legacy read-back, bit 4 firmware update over Wi-Fi (7.5), bit 5 band scan (9.4), bit 6 firmware update over the bus (7.6) |
| 4 | 2 | Firmware version (major × 256 + minor) |
| 6 | 1 | Current mode (0 RX5808, 1 multi-channel, 2 video, 3 band scan, 4 update). 0 after every power-on (7.4). |
| 7 | 1 | Flags: bit 0 powered down, bit 1 tuning or mode switch in progress (RSSI not valid; always set in update mode), bit 2 receiver overload seen since the last INFO read |
| 8 | 2 | RX5808 and video mode: tuned frequency in MHz. Multi-channel mode: RSSI-pin slot's frequency. Band-scan mode: the first bin's frequency (START). Update mode: 0. |
| 10 | 1 | Active slot mask (bit *n*-1 = slot *n* on). Band-scan mode: Block 3 page count. Update mode: the update's state: 0 waiting for a phone/PC to join, 1 joined, 2 receiving the file, 3 checking it, 4 done (restarting into the new firmware), 0xFF last upload failed (waiting for another) |
| 11 | 1 | Gain index in use (update mode: 0) |
| 12 | 2 | Readings per second per active slot (multi-channel), or block-power rate (RX5808 mode). Band-scan mode: bin readings per second (pass time = bins / this). Update mode: upload progress, 0-1000 (tenths of a percent) |
| 14 | 2 | CRC-16 |

### 9.2 Block 1: PEAKS (10 + 6 × n + 2 bytes)

Each request starts a new **peak interval**. The block reports, for each
active slot, the highest RSSI seen in the interval just ended, how long
before the snapshot it occurred, and the latest reading.

| Offset | Size | Field |
|---|---|---|
| 0 | 2 | Sequence number, +1 per PEAKS snapshot (starts again from 1 after a receiver restart) |
| 2 | 4 | `snap_us`: the C5's microsecond clock at the snapshot (for gap and continuity checks) |
| 6 | 1 | Slot mask: which slots follow, in ascending order |
| 7 | 1 | Valid mask: bit *n*-1 set = slot *n* had at least one reading in the interval |
| 8 | 1 | Clipped mask: bit *n*-1 set = slot *n* was overloaded (clipped) in the interval |
| 9 | 1 | Flags: bit 0 readings were missed in this interval (mode switch or retune; see "Retunes" below) |
| 10 + 6k | 2 | Slot *k*: peak RSSI (section 10.2), 0 if no reading |
| 12 + 6k | 2 | Slot *k*: `age_us`, time from the first reading equal to the peak to the snapshot; 0xFFFF = 65.5 ms or more |
| 14 + 6k | 2 | Slot *k*: latest RSSI |
| 10 + 6n | 2 | CRC-16 |

8 slots = 60 bytes = 480 clocks, about 0.5 ms at 1 MHz (2 ms at 250 kHz,
measured). The layout fits the 64-byte block limit (section 8).

The snapshot is taken when the request frame's SELECT rises, so the peak
happened `age_us` before that moment on the host's own clock. No clock
synchronisation is needed (section 12.3).

In RX5808 mode the block has one slot (mask 0x01) carrying the tuned
channel's peak over the interval.

**Retunes (multi-channel mode).** When a SLOTn write (or a legacy 0x01
write that moves the RSSI-pin slot) gives an active slot a new frequency,
that slot's peak, latest reading and smoothing history are cleared where the
new frequency takes effect, and flags bit 0 is set for that interval.
Guarantee: **the first PEAKS interval after a SLOTn write contains only
readings at the new frequency.** If the snapshot comes before the receiver
has applied the write, the slot is reported with no reading (valid bit
clear, peak 0) and flags bit 0 set. Other slots are not touched. (Firmware
before 0.11 kept the old peak; hosts that must also support it can drop the
first interval after a retune.)

### 9.3 Block 2: REGS (50 bytes)

Registers 0x00-0x0F as 16 × 3 bytes, little-endian, the 20-bit value in
the low bits, followed by the CRC-16.

### 9.4 Block 3: SCAN (band-scan mode, 64-byte pages)

In band-scan mode (MODE = 3) the receiver sweeps the SCAN range (7.2) on
its own, bin after bin, and starts again at START after END. For each bin
it keeps the **peak** and the **mean** of every reading in the current
**interval**. Each READ_SELECT = 3 request ends the interval (the
snapshot) and starts a new one, the same way PEAKS does (9.2). The host
then reads the snapshot page by page:

- **READ_SELECT = 3:** take the snapshot, arm page 0.
- **READ_SELECT = 0x83 + (page << 8):** arm that page of the same snapshot.
  This is also the retry after a CRC error, for page 0 too. The interval
  keeps running meanwhile, so reading the pages never loses readings.

Outside band-scan mode, and for a page past the last, the readout reads as
0xFF bytes (CRC fails).

**Page layout** (always 64 bytes):

| Offset | Size | Field |
|---|---|---|
| 0 | 2 | Sequence number, +1 per snapshot (1 = the first after entering band-scan mode) |
| 2 | 1 | Page number |
| 3 | 1 | Page count (pages = ceil(bins / 26); 383 bins = 15 pages) |
| 4 | 2 | Frequency of this page's first bin, MHz |
| 6 | 1 | STEP, MHz |
| 7 | 1 | Bins on this page (26, fewer on the last page) |
| 8 | 1 | Complete passes over the whole range in this interval (stops at 255) |
| 9 | 1 | Flags: bit 0 readings were missed (the range or mode changed in this interval, so not every bin covers it all), bit 1 a reading somewhere in the interval clipped even at the lowest retry gain (see "Strong signals" below), bit 2 first snapshot since band-scan mode was entered |
| 10 + 2k | 1 | Bin *k*: peak |
| 11 + 2k | 1 | Bin *k*: mean |
| 62 | 2 | CRC-16 over bytes 0-61 |

Bin *k* of page *p* is at frequency START + (26 × *p* + *k*) × STEP. Bins past
the last (on the last page) read 0.

**Bin values:** 0.25 dB per count, input-referred like section 10.2:
`dBFS = -55 + count / 4` (count 1-255; **0 = no reading in the interval**).
The noise floor reads about **count 10-20** (about -52 dB on this scale)
with the narrow bins below. A strong signal tops out at 255 (+8.75 dB),
just under where the receiver clips at the default gain (+9 dB, 10.2).
The mean is taken over the dB
values, the peak is the highest single reading. Readings are not smoothed
(one bin is revisited only once per pass). Measured: floor count 13-15
(about -51.5 dB); a VTX on 5732 MHz read within 1.5 dB of the RSSI meter.
Verified with a VTX across 5665-5905 MHz (each channel the strongest bin
within 1 MHz, 41-52 dB above the floor); below that the scan shows real
signals and the level is assumed flat within a few dB.

**What one bin measures.** Each reading is one snapshot: the receiver tunes
10 MHz below the bin, takes 512 samples at 80 MS/s (6.4 µs), and measures
the power in a 32-point Hann-window DFT bin at the bin frequency:

- **Noise bandwidth about 3.75 MHz, about 5 MHz wide at -6 dB**, with
  nulls 5 MHz either side. At the default 2 MHz step neighbouring bins
  overlap a little, so a narrow carrier shows in 2-3 bins. A 20 MHz-wide
  analog FPV signal spans about 10 bins.
- **A steady carrier reads the same level as on the RSSI meter (10.2).**
  Wide signals and the noise floor read about 6 dB lower, because the RSSI
  meter's bin is 4 times wider (15 MHz).
- The other image of the mixer (20 MHz below the bin) is rejected by about
  38 dB, so a very strong transmitter showed a weak echo 20 MHz above it
  in firmware 0.11. From 0.11.1 the scan removes it (see below).

**Strong signals (firmware 0.11.1).** A snapshot is tens of MHz wide, so a
close transmitter tens of MHz away from a bin is still inside that bin's
snapshot. If it overloads the receiver (samples clip), the distortion
puts false energy into the bin. Firmware 0.11 showed this as a one-sided
hump around a close VTX, ending in a cliff 20-30 MHz above it, with a
notch 10 MHz below it. From 0.11.1 a bin whose snapshot clipped is measured
again at a lower gain, 15 steps (about 15 dB) at a time, down to gain index
21 at most three times, and the last reading is kept. Readings stay
input-referred (10.2), so the level does not change with the retry gain.
Only band-scan mode does this; RX5808 and multi-channel readings are not
affected. Flags bit 1 is set only when a bin still clipped at the lowest
retry gain: those bins may still read high.

**Image echo (firmware 0.11.1).** A bin that shows a signal (about 4 dB
over the floor) is measured again with the receiver tuned 10 MHz *above*
it when the bins about 20 MHz below it read at least 25 dB higher in the
same pass, or lie below START. Tuned above, the image falls 20 MHz above
the bin instead; a real signal reads the same either way, an echo only one
way, so the lower reading is kept.

Each retry or recheck adds about one bin time (0.156 ms), and only bins
near a strong signal get them, so a pass is a little slower only while one
is present. **[TBV]** on the bench with a close VTX.

**Timing** (11): 0.156 ms per bin (6,400 bins/s measured), so a 383-bin
pass takes 60 ms. INFO bytes 12-13 give bin readings per second. A host that polls at
least one pass apart sees every bin in every snapshot (passes ≥ 1). Faster
polls are allowed; bins the sweep hasn't reached yet read 0.

---

## 10. RSSI output and units

### 10.1 Analog pin

- **Generation:** a PWM output filtered by two RC stages.
- **Curve:** matched to real RX5808 modules (measured side by side,
  2026-10-18): linear in dB, about **0.4 V with no signal**, about
  **15 mV/dB**, about **1.08 V where an RX5808 saturates**. The receiver
  keeps resolving about 4 dB beyond that, up to about **1.19 V** where it
  clips. RX5808 modules differ from each other by up to about 150 mV; the
  receiver sits within that spread.
- **Full scale:** 1.32 V (filter at 100 % duty).
- **Gain-independent:** the curve is referred to the receiver input, so EXT
  GAIN (7.1) does not shift it.
- **Response:** about 0.5 ms (10-90 %); ripple below the host ADC's own
  noise, so a host that takes the peak of fast ADC frames (FPVRaceOne) is
  not biased.
- **Never perfectly flat:** a live receiver always shows a little movement,
  so host "dead receiver" checks behave as with an RX5808.
- **During a tune or mode switch:** the pin holds the floor level until the
  new reading is valid.
- **In power-down:** about 0 V.
- **Source impedance:** about 1.6 kΩ. A 100 kΩ load (FPVRaceOne's
  pull-down) costs about 1.6 %.

### 10.2 Digital RSSI units

| Property | Value |
|---|---|
| Type | Unsigned 16-bit |
| Resolution | **1/16 dB** per count |
| Zero point | 0 = no reading |
| Scale | 16 × (level + 100), level in dB referred to the receiver input (the receiver's dBFS at gain index 60) |
| Typical values | no signal about 864 (−46); the receiver clips about 1,744 (+9) at the default gain |
| Usable span | about 50 dB above the noise floor (measured, default gain) |
| Mapping to absolute power | Not calibrated in dBm |
| Band scan (9.4) | u8 counts on the same input-referred scale: level = −55 + count / 4 |

Readings are comparable between slots of the same receiver and mode. The
firmware compensates for its own gain (about 1.0 dB per gain index,
measured), so a reading does not jump when EXT GAIN changes; at low gains
(below about 51) the noise floor rises slightly because sensitivity drops.
Hosts should calibrate enter/exit thresholds per receiver, as they do for an
RX5808.

### 10.3 Antenna and lap timing

The antenna sets how far out the receiver responds; firmware and settings
are the same either way (default gain 51).

| | With the antenna | Without the antenna |
|---|---|---|
| Sensitivity | Like an RX5808 | 30-40 dB lower |
| Range at 25 mW (bench) | Like an RX5808 | Responds within about 2-3 ft (0.6-0.9 m) |
| RSSI pin, 25 mW quad at 24 in / 6 in / 2 in | 1.06-1.19 V (clips within about 5 cm) | 0.50 / 0.70 / 0.77 V |
| RSSI pin, 600 mW quad at 10 ft / 24 in / 6 in / 2 in | 1.19 V (clips across most of a room) | 0.65 / 0.82 / 0.98 / 0.94 V |
| RSSI pin, no signal | about 0.4 V | about 0.37 V |

- **With the antenna** the pin follows an RX5808 (10.1). An RX5808 at race
  power saturates metres before the gate (about 1.08 V); the receiver
  resolves about 4 dB further.
- **Without the antenna** a quad registers only near the gate and the RSSI
  is still rising as it passes (it did not clip at 600 mW, even at 2 in),
  so the maximum marks the pass rather than the start of a plateau, and
  distant quads stay at the floor. An RX5808 lap timer without an antenna
  (FPVRaceOne) was saturated from 12 in at 25 mW and from 10 ft at 600 mW.
  Hosts must calibrate lower thresholds (smaller swing; larger at higher
  VTX power), and at 25 mW the gate must bring quads within about 2 ft of
  the receiver.
- **A second quad close by** (with the antenna): a 20 MHz digital VTX
  4 in from the receiver, 52 MHz from the timed channel, lowered the timed
  quad's reading by about 2 dB in multi-channel mode and by under 1.5 dB in
  RX5808 mode (an RX5808 beside it: about 1.3 dB); on a distant channel,
  nothing. The other slots' floors rose about 2 dB while it was that close.

Values are bench measurements (2026-10-18 and 2026-10-23); distances
depend on VTX power, orientation and gate geometry.

---

## 11. Timing summary

| Event | Time |
|---|---|
| Power-on to accepting bus frames | <= 150 ms (measured 51 ms). Frames that arrive while the radio is still starting are kept and applied once it is up. |
| Power-on to valid RSSI | <= 1.5 s [TBV] |
| Gap between frames (SELECT high) | >= 10 µs |
| Tune (0x01 write) to valid RSSI | <= 35 ms (measured ~0.35 ms) |
| Legacy read: address/R/W bit time | >= 40 µs per bit |
| Legacy read: data bits, CLOCK low / high | >= 10 µs / >= 5 µs |
| Legacy read: C5 drives each bit after CLOCK falls | <= 5 µs |
| Fast readout: request to readout frame | >= 50 µs |
| Fast readout: SELECT low to first clock | >= 20 µs |
| C5 releases DATA after SELECT rises | <= 5 µs |
| Host drives DATA after a read frame | >= 10 µs after SELECT rises |
| MODE switch, RX5808 <-> multi-channel (in place) | <= 10 ms (measured 0.03-0.8 ms) |
| MODE switch into or out of video mode (in place) | <= 2 s [TBV] |
| RX5808 mode: readings per second | about 4,900 |
| Multi-channel: readings per slot (8 slots) | about 1,050 per second (measured 1,035-1,095) |
| Multi-channel: time between readings of one slot | about 1 ms, at most 2 ms (measured worst ~1.1 ms) |
| MODE switch into or out of band-scan mode (in place) | <= 10 ms [TBV] |
| Band scan: time per bin | 0.156 ms (6,400 bins/s measured: retune, 512-sample snapshot, fine meter) |
| Band scan: one pass, defaults (383 bins) | 60 ms (measured 59.8 ms) |
| Band scan: full readout, 15 pages | 7 ms at 4 MHz, 13 ms at 1 MHz (measured, request frames included); about 35 ms at 250 kHz |
| Max bus clock | 4 MHz (writes and fast readout) |
| DATA setup / hold around CLOCK rising | >= 125 ns each; hardware SPI: 32-clock write frames (3.3) |

---

## 12. Host integration guide

### 12.1 Detecting the C5

1. Write register 0x0F (reset) and 0x0A, as usual.
2. Read register 0x0E (section 5). **0xC5xxx** means an RX58_ESP32C5 with
   protocol version xxx. Anything else means a real RX5808 (or nothing) -
   carry on as before.
3. Optionally read block 0 (INFO) to learn capabilities and firmware version.
   Check the capability bits (9.1) before using a feature: bit 5 = band
   scan (0.11 and later), bit 4 = firmware update over Wi-Fi, bit 6 =
   firmware update over the bus (0.12 and later).

### 12.2 Single-pilot timing (unchanged hosts)

Nothing changes: tune with 0x01, wait 35 ms, read the analog RSSI pin.

### 12.3 Multi-pilot timing

1. Once the C5 is detected, write MODE = 1 and read INFO until it reports
   multi-channel mode with no switch in progress (expected within 10 ms;
   give up after 2 s). Every power-on starts in RX5808 mode (7.4).
2. Write SLOT1-SLOTn with the pilots' frequencies (before or after the
   MODE write).
3. Every **5-10 ms**: request PEAKS (READ_SELECT = 1), note the host time
   `t_req` when the request frame's SELECT rises, wait 50 µs, read
   10 + 6n + 2 bytes in the next frame, and check the CRC. On a CRC error,
   re-read the same snapshot with READ_SELECT = 0x81 (section 8).
4. For each valid slot, the peak happened at `t_req - age_us` on the host's
   own clock. Feed `(peak, t_req - age_us)` into the lap logic as one sample
   per poll. Because the C5 holds the peak over the whole interval, a pass
   between polls is never missed.

No clock synchronisation is needed: the age spans one poll interval, so
crystal drift between the two clocks (tens of ppm) adds well under 1 µs.
Use `snap_us` and the sequence number only to detect lost polls.

**FPVRaceOne notes:**
- Its DMA ADC path already reduces samples to a peak per frame. The PEAKS
  block is the digital equivalent, delivered per slot.
- Its lap logic stamps a lap at the first sample of the maximum; `age_us`
  is defined the same way (first reading equal to the peak).
- The per-slot clipped flag marks a pass where the receiver was overloaded
  and the peak may be a flat plateau; the first reading of a plateau is
  early by about half its length.
- Its bus pins (XIAO C6: DATA GPIO18, SEL GPIO1, CLK GPIO19) need no wiring
  change. DATA must switch to input with pull-up for read frames.
- At its current 300 µs clock phases a PEAKS readout takes about 0.3 s,
  far too slow. Use short clock phases for readout frames: the C5 accepts up to
  4 MHz, and a 2 µs phase (250 kHz) reads 8 slots in about 2 ms (measured).

### 12.4 RotorHazard

- RotorHazard's node firmware writes RX5808 frames and, from node API 36,
  verifies each tune by reading 0x01. The C5 answers, so the check passes.
- Nodes with 5 V logic (Arduino) need level shifting (2.2).
- RotorHazard's 8-node shared-bus board can carry up to 8 RX58_ESP32C5
  receivers.

### 12.5 Band scan (spectrum hosts)

1. Detect the C5 (12.1) and check capability bit 5 (band scan).
2. Optionally write the SCAN parameters (sub 0xE, 7.2): START, END, STEP.
   The defaults cover 5181-5945 MHz in 2 MHz steps (383 bins).
3. Write MODE = 3 and read INFO until it reports mode 3 with no switch in
   progress. INFO byte 10 gives the page count.
4. Every refresh (for example every 100-250 ms):
   - Request READ_SELECT = 3. This freezes everything measured since the
     last request and arms page 0. Wait 50 µs, then read 64 bytes.
   - Read pages 1 to page_count - 1 with READ_SELECT = 0x83 | (p << 8),
     one request and one 64-byte readout each.
   - On a CRC error, re-arm the same page with 0x83 | (p << 8) and read
     it again. The frozen snapshot doesn't change until the next
     READ_SELECT = 3.
   - Check that every page carries the same seq. A different seq means a
     page of a later snapshot: start over from READ_SELECT = 3.
5. Plot `peak` for occupancy (it holds short bursts and passing quads) and
   `mean` for a steadier trace. A bin of 0 has no reading yet. Skip it.
6. Flags: `missed` (bit 0) means the parameters or mode changed during the
   interval; drop that snapshot. `clipped` (bit 1) means some reading
   overloaded the receiver; the strongest peaks may read low.
   `passes` = 0 means the interval was shorter than one sweep: some bins
   are from the previous pass or empty, so poll more slowly.
7. To leave, write MODE = 0 (RX5808) or 1 (multi-channel). The SCAN
   parameters are kept until power-off.

While scanning, the RSSI pin holds the no-signal level and PEAKS (block 1)
reports no active slots (mask 0). Each bin is about 3.75 MHz wide (9.4),
so a 20 MHz analog VTX shows as a hump several bins wide with the carrier
on top, and a digital VTX shows as a flat plateau.

### 12.6 Host checklist (mistakes hosts have made)

Check a new host against this list before debugging anything else.

1. **Write frames: 32 clocks on hardware SPI, never 25** (3.3). With a
   25-bit transfer the master can let DATA go before the C5 samples D19.
   Symptom: every write to sub 0x8-0xF lands as sub 0x0-0x7, READ_SELECT
   becomes a SLOT3 write, and INFO always reads all ones.
2. **Change DATA only while CLOCK is low** and hold it through the high
   phase (3.3).
3. **3.3 V logic only.** 5 V hosts need level shifters (2.2).
4. **The readout is the very next frame after its request** (8). The C5
   treats whatever frame comes next as the readout and drives DATA during
   it, so a write sent in between is lost and both sides drive DATA (the
   330 Ω resistor in 2.2 limits the current). Wait >= 50 µs after the
   request's SELECT rise and >= 20 µs from SELECT low to the first clock.
5. **Release DATA after the request** (input, pull-up) and drive it again
   only >= 10 µs after the readout's SELECT rises. The C5 drives DATA only
   while the readout frame's SELECT is low.
6. **Check every CRC.** On an error, re-arm the same snapshot (0x80 + block;
   0x83 + page << 8 for band-scan pages). A fresh request would start a new
   interval and lose the old one.
7. **Every power-on starts in RX5808 mode.** Request your mode after
   detection, confirm it in INFO, and do it again whenever PEAKS seq
   restarts at 1 or INFO shows another mode (7.4).
8. **Update mode is INFO mode 4** (7.5; also the bus update, 7.6). The receiver gets there by EXT
   UPDATE or by four power-ons each within 5 s of the last, so a timer
   that is power-cycled quickly can put it there. MODE writes are ignored
   until it leaves by itself. Show the user that state; don't keep
   reconfiguring and reporting the receiver as dead.
9. **Retuning a slot** gives that slot a fresh interval from the next PEAKS
   on (9.2, firmware 0.11 and later). Older firmware needs a host-side
   guard.
10. **Match the identify byte only** (0xC5 in bits 19-12 of register 0x0E)
    and use the INFO capability bits (9.1) for features, not the version.

### 12.7 Debugging a host

The C5's USB console (115200 baud, USB Serial/JTAG) shows what the
receiver actually received. Open it with DTR and RTS low (asserting them
resets the chip), e.g. `pio device monitor --port COMx`, and send a
command letter followed by Enter:

| Command | Shows |
|---|---|
| `L` | Bus counters (`frames`, `writes`, `reads`, `requests`, `readouts`, `short`) and the last 16 frames as decoded: bit count, read/write, address, data |
| `?` | Current mode, frequency, slots, gain, options, scan range |
| `T` | Receiver statistics: readings/s, RSSI pin level, mode switches |

Compare the logged frames with what the host meant to send:

| Console shows | Likely cause |
|---|---|
| `frames` not rising | Wiring, power, SELECT never low, or 5 V logic |
| `short` rising | Frames under 25 clocks (SELECT rising early) |
| Data with a bit missing (e.g. 0x30000 for 0xB0000) | DATA hold time (3.3): use 32 clocks |
| `requests` rising, `readouts` not | Something sits between request and readout (8), or the readout comes too soon |
| `requests` = 0 and `bits=128 W addr=0xf` frames | The C5 never saw a READ_SELECT, so it takes the readout as a write |
| `readouts` rising, host CRC fails | Readout timing or clock too fast for the wiring; try 1 MHz |

### 12.8 Tested host setups

| Host | Bus implementation | Result |
|---|---|---|
| RX58_ESP32C5 bench host (XIAO C6, tools/spi_host) | Bit-banged; 25-clock legacy and 32-clock fast frames, 0.25-4 MHz | All C1/C2/scan checks (firmware 0.11) |
| FPVRaceOne (XIAO C6), unmodified | Bit-banged legacy frames, analog RSSI | Times laps (RX5808 mode) |
| FPVRacePlus (XIAO C6) | ESP32-C6 SPI master, 1 MHz, multi-channel | Works with 32-clock write frames; 25-clock frames fail (12.6, item 1) |

---

## 13. Revision history

| Version | Date | Changes |
|---|---|---|
| 0.9 | 2026-10-16 | First draft, written ahead of the firmware. |
| 0.9.1 | 2026-10-17 | Video moves out of RX5808 mode into its own video mode (EXT MODE = 2): bench tests showed video and full-range RSSI can't share the capture hardware. RX5808 mode's video pin is blanked. |
| 0.9.2 | 2026-10-17 | MODE kept across power cycles (superseded by 0.9.3). |
| 0.9.3 | 2026-10-17 | Mode switches happen in place, without a restart: RX5808 <-> multi-channel within 10 ms, video up to 2 s. Every power-on starts in RX5808 mode; nothing is kept across power cycles. Hosts request their mode once the C5 is detected and confirm the switch by reading INFO (7.4); after a receiver restart they request it again. Writing the current mode is a no-op. INFO mode byte lists video (2). |
| 0.9.4 | 2026-10-18 | From the first firmware (Phase C2): blocks are at most 64 bytes (one SPI transfer without DMA), so PEAKS is repacked to 10 + 6n + 2 bytes (60 for 8 slots): valid and clipped flags move into header masks, the per-slot reading count is dropped. The readout frame must be the frame right after its request; a retry re-arms the same snapshot with READ_SELECT = 0x80 + n (no longer "repeated readouts return the same bytes"). All-ones frames are ignored. |
| 0.9.5 | 2026-10-18 | Measured on the C2 firmware, these are no longer targets: 4 MHz bus clock for writes and fast readout, power-on to bus 51 ms, tune to valid RSSI ~0.35 ms, RX5808 <-> multi-channel switch under 1 ms, ~1,050 readings/s per slot with 8 slots (worst gap ~1.1 ms); RX5808 mode ~4,900 readings/s added. |
| 0.9.6 | 2026-10-18 | Device renamed from RX5808-C5 to RX58_ESP32C5; no interface change (the identify word stays 0xC5009). Credits updated. |
| 0.9.7 | 2026-10-18 | RSSI pin measured and matched to real RX5808 modules (10.1): ~0.4 V no signal, ~15 mV/dB, ~1.08 V at RX5808 saturation, ~1.19 V at the receiver's clip; full scale 1.32 V (filter R1 now 1.5 kΩ); source impedance ~1.6 kΩ. Antenna required (2.2). Default gain 51 (was 60). Digital RSSI (10.2) is now gain-compensated as already specified, referred to the input at gain index 60. |
| 0.9.8 | 2026-10-18 | Antenna and lap timing (10.3): the antenna is optional; without it the receiver responds within about 1-2 m at 25 mW, which lap timers may prefer. No interface change. |
| 0.9.9 | 2026-10-23 | 10.3 measured instead of computed: without the antenna the receiver responds within about 2-3 ft at 25 mW (0.50 V at 24 in, 0.77 V at 2 in) and does not clip at 600 mW (0.65 V at 10 ft, 0.98 V at 6 in). A second quad 4 in away on an adjacent channel costs the timed quad about 2 dB. No interface change. |
| 0.10 | 2026-12-15 | Firmware update over Wi-Fi (7.5): EXT UPDATE (sub 0xD), or three quick power-ons for legacy hosts. INFO: capability bit 4, mode 3 (update) with state and progress. Identify is now 0xC500A; hosts should match the 0xC5 byte only. |
| 0.11 | 2026-12-15 | Band-scan mode (EXT MODE = 3, 7.2): the C5 sweeps a range of 1 MHz-grid bins (default 5181-5945 MHz, 2 MHz steps) with a narrow 32-point meter (about 3.75 MHz per bin), set by the new SCAN parameter register (sub 0xE). Block 3 (9.4) returns per-bin peak and mean as 64-byte CRC'd pages; READ_SELECT carries a page number in bits 8-14 (section 8). Capability bit 5. Update mode moves to INFO mode 4 (it was 3 in 0.10), and the legacy-host trigger needs four quick power-ons instead of three (fewer accidental entries on USB-powered receivers). Multi-channel fix: a slot whose frequency changes starts empty, and the first PEAKS interval after the change holds only readings at the new frequency (9.2). Identify is now 0xC500B. |
| 0.11.2 | 2026-12-18 | Firmware 0.11.1, band-scan mode only (9.4, "Strong signals"): a bin whose snapshot clipped is measured again at lower gain (15 steps at a time, down to 21, at most three retries), removing the false hump, cliff and notch a close VTX caused. A bin that may be the mixer-image echo of a strong signal 20 MHz below it is measured again with the receiver tuned above it, and the lower reading kept. Flags bit 1 now means a bin still clipped at the lowest retry gain. RX5808 and multi-channel modes, the register map, block layouts and identify (0xC500B) are unchanged. |
| 0.12 | 2026-12-19 | Firmware update over the bus (7.6): EXT UPDATE = 0xB108, control register 0x0D and data register 0x0C (in bus-update mode only), status block 4, INFO capability bit 6. Everything else, including the Wi-Fi update, is unchanged. Identify is now 0xC500C. |
| 0.11.1 | 2026-12-17 | Documentation only, no firmware or interface change. New 3.3 edge timing: DATA setup and hold >= 125 ns around CLOCK rising, and hosts using an SPI peripheral must send 32-clock write frames (a 25-bit ESP32-C6 SPI transfer lost D19 on every frame, found with FPVRacePlus). New 12.6 host checklist, 12.7 debugging a host from the receiver's console, 12.8 tested host setups. This document is now the single host reference; the status note no longer says it predates the firmware. |

---

*RX5808 and RTC6715 behaviour follows the Richwave RTC6715 datasheet
(Rev V0.2) and the behaviour of existing hosts (FPVRaceOne, RotorHazard,
rx5808-pro-diversity, Chorus RF Laptimer). The receiver builds on
[C5VRX](https://github.com/Twotoz/C5VRX) by Twotoz and the C5VRX
contributors, and on the raw I/Q capture path first published by
[esp-sdr](https://github.com/ESPARGOS/esp-sdr) (ESPARGOS).*
