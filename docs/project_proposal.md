# Project Proposal: USB CD Audio Player on RP2350_Media_Dev

## 1. Summary

Build firmware for the RP2350_Media_Dev board that plays audio CDs from a standard USB optical drive plugged into the board's USB-A port, and outputs the audio as I2S to an external DAC. PSRAM is used as a large read-ahead buffer so the drive can read in bursts and spin down between them (Discman-style anti-skip).

The firmware is written in C against the official Raspberry Pi Pico SDK (CMake), not Arduino or PlatformIO.

## 2. Goals

1. Detect a USB CD/DVD drive on the USB-A port and talk to it as a USB Mass Storage (Bulk-Only Transport) SCSI/MMC device.
2. Read the disc's table of contents and list the audio tracks.
3. Read CD-DA audio sectors with READ CD and buffer them in PSRAM.
4. Play them out as 44.1 kHz, 16-bit stereo I2S, glitch-free.
5. Basic transport: play, pause, stop, next, previous, seek within a track.
6. Show status (track, elapsed time, buffer level) on the 0.91" I2C OLED and on the UART console.

### Non-goals (for now)

- Data CDs, MP3/FLAC files, or filesystems of any kind.
- USB device mode features (the native USB port is used as a host).
- Wi-Fi and Bluetooth (the RM2 radio needs hardware bodges first; see section 9).

## 3. Hardware facts

| Item | Detail |
|---|---|
| MCU | RP2350B (48 GPIO) on a core module, 150 MHz default |
| PSRAM | AP Memory APS6404, 8 MiB, QMI CS1 on **GPIO47**, mapped at 0x11000000 (cached) |
| USB | Native RP2350 USB (full speed, 12 Mbit/s) through an FSUSB42 mux |
| USB mux select | **GPIO39**: low = USB-C device port (J1), high = USB-A host port (J2). 5k1 pulldown, so the default is USB-C |
| Debug | Second Pico running debugprobe firmware: SWD plus UART |
| Console UART | UART0, TX GPIO0, RX GPIO1, routed to the debug probe when both SW5 switches are set to UART |
| Display | I2C screen on connector J9, on I2C1: SDA GPIO2, SCL GPIO3. The M1 OLED footprint shares the same bus (pullups come from the display module) |
| USB-A VBUS | As designed: +5 V after a BAT20J Schottky (about 4.6 V), **no current limit**. **Insufficient** -- the test drive draws over 1 A at spin-up and would not start. **Bodged**: 3 A USB-C 5 V wired straight to USB-A 5 V, bypassing the Schottky. See `docs/hardware.md` |
| GPIO headers | J3 / J4 / J5 break out most GPIOs. J4 pin 26 is GPIO47 (PSRAM CS): never use it |
| I2S DAC | PCM5102A module, 3-wire (LRCK, BCK, DIN), no MCLK. Hardware mode, no I2C. Its **SCK pin is the master clock input and must be tied to GND** to select the internal PLL; it is not a serial clock |
| I2S pins | DATA **GPIO9** (J3 pin 11), BCLK **GPIO10** (J3 pin 14), LRCLK **GPIO11** (J3 pin 15), GND on J3 pins 12/13. LRCLK must stay BCLK + 1 for PIO side-set |
| Flash | Assume 4 MB |
| Test drive | Generic bus-powered USB DVD drive |

The board header `boards/rp2350_media_dev.h` already defines these, including `PICO_PSRAM_CS_PIN`, `PICO_PSRAM_SIZE_BYTES` and `PICO_USB_MUX`. The SDK's `hardware_psram` library initializes PSRAM at boot from those defines; this has been tested on hardware (ID check and memory test pass).

## 4. Existing code

```
rp2350_media_dev/
  CMakeLists.txt          builds psram_test against pico-sdk (PICO_BOARD=rp2350_media_dev)
  boards/rp2350_media_dev.h
  cd_ring.c / cd_ring.h   SPSC ring of 3500 raw CD sectors (2352 B each) in PSRAM
  main.c                  PSRAM fill / verify / throughput test
```

`cd_ring` is the intended handoff between the USB side and the audio side. `cd_ring_pop_i2s()` copies one sector to an SRAM buffer and swaps each 32-bit frame into (L << 16) | R for an MSB-first PIO I2S program. Keep this interface unless there is a clear reason to change it.

## 5. Architecture

```
Core 0                                        Core 1
------                                        ------
TinyUSB host (MSC, custom SCSI)               Audio engine
  READ TOC, READ CD, SET CD SPEED               cd_ring_pop_i2s() -> SRAM ping-pong
        |                                       DMA -> PIO TX FIFO -> I2S pins
        v                                       Underrun -> output silence, count it
  cd_ring (8 MB PSRAM)  ------------------->
Player state machine, UI (OLED, UART console)
```

Rules:

- **No DMA reads or writes on the PSRAM ring.** Only the CPUs touch it, through the cached alias. The XIP cache is shared by both cores, so this keeps coherency trivial.
- **The I2S DMA reads only from SRAM.** PSRAM and flash share the QMI, so flash access can stall PSRAM reads; the SRAM ping-pong (2 to 4 sectors, about 13 to 27 ms each) hides those stalls.
- **The audio path on core 1 runs from RAM** (`__not_in_flash_func`) and does not log in its hot path.
- **Changing the system clock** after boot requires `psram_configure_params()` then `psram_reinitialize()`, before core 1 is launched and with interrupts disabled.

### Buffering policy

- Read in bursts of 16 to 27 sectors per READ CD command.
- High watermark: ring about 95% full, then stop reading and let the drive idle (optionally spin down).
- Low watermark: about 50% (roughly 23 s left), then resume reading.
- At the end of a track, keep reading into the next track for gapless playback.

## 6. Technical notes for the USB side

- Use TinyUSB host from the SDK (`tinyusb_host`), with the RP2350 native USB controller. Drive `PICO_USB_MUX` high **before** `tuh_init()`.
- USB optical drives usually report interface class 0x08, subclass 0x06 (SCSI transparent), protocol 0x50 (BOT). Some report subclass 0x02 (MMC-5). TinyUSB's MSC host may reject 0x02; patch or wrap it if needed. **Done, 2026-12-20**: it does reject it, and a second drive on the desk declares 0x02. Wrapped, not patched, in `src/msc_atapi.c`.
- TinyUSB's MSC mount runs INQUIRY / TEST UNIT READY / READ CAPACITY. With an audio CD, or no disc, READ CAPACITY can fail or stall. The mount sequence may need to tolerate that, or be replaced with a custom sequence.
- Send custom commands with `tuh_msc_scsi_command()`.
- **READ TOC (0x43)**: format 0, MSF = 0 (LBA form). Parse track entries; the lead-out is track 0xAA. A track is audio when bit 2 of the control nibble is 0. Skip data tracks.
- **READ CD (0xBE)**:
  - byte 1 = 0x04 (expected sector type: CD-DA)
  - bytes 2 to 5 = starting LBA
  - bytes 6 to 8 = sector count
  - byte 9 = 0x10 (user data only)
  - byte 10 = 0 (no subchannel)
  - 2352 bytes per sector
- **SET CD SPEED (0xBB)**: request about 4x to reduce noise; fall back gracefully if unsupported.
- Handle check conditions with REQUEST SENSE: no medium, becoming ready, medium changed, unrecoverable read error.
- On a read error, retry a few times, then fill the sector with silence and move on. Log the LBA.
- Bandwidth: 1x CD-DA is 176.4 kB/s. Full speed USB bulk gives several times that, so 4x should be achievable; measure it.

## 7. Technical notes for the audio side

### DAC: PCM5102A, 3-wire

Confirmed as a PCM5102A, not a PCM5122. It is a hardware-controlled part with
**no I2C at all**: FLT, DEMP, XSMT and FMT are strapped on the module, so
there is no register setup to write and nothing shares I2C1 with the display.
Pinout and wiring are in `docs/hardware.md`.

- **The module's SCK pin is the system clock (MCLK) input, not a serial clock. Tie it to GND.** That selects the internal PLL, which derives the system clock from BCK. Left floating the module typically outputs nothing or something unstable while appearing correctly wired. Some modules already ground it through a solder bridge; check continuity first. SCK must be low at power-up.
- Grounding SCK is the only option open to us anyway: a 256 fs MCLK is 11.2896 MHz, and 152.4 MHz / 11.2896 MHz = 13.4985, so there is no jitter-free integer way to synthesise one.
- No MCLK is provided, so the PCM5102A derives its clocks from BCK with its PLL and BCK must be clean and continuous.
- Format: standard I2S (Philips), BCK = **64 fs** (32-bit slot per channel). Each 16-bit sample is sent MSB first in the top 16 bits of its slot, followed by 16 zero bits. The PCM5102A accepts 16-, 24- and 32-bit data at 32, 48 or 64 fs, so 64 fs with 16-bit samples is in spec.
- Keep BCK and LRCK running all the time, outputting silence when there is nothing to play. If they stop, the PLL loses lock and has to resync, which causes pops and dropouts at track starts.

### Clocking

- Run the system clock at **152.4 MHz**: VCO 1524 MHz (12 MHz x 127), post dividers 5 and 2, via `set_sys_clock_pll(1524000000, 5, 2)`.
- With a PIO program that uses 2 instructions per BCLK, an **integer** PIO divider of 27 gives BCLK = 2.8222 MHz and fs = 44,097.2 Hz (-63 ppm). This is inaudible, and because the drive is buffered the small rate error does not matter. An integer divider avoids fractional-divider jitter on BCLK, which the PCM5102A PLL would otherwise have to track.
- This was the closest integer solution near stock speed; the only other one under 200 MHz is 169.33 MHz.
- Change the clock early in `main()`, then call `psram_configure_params()` and `psram_reinitialize()`, all before launching core 1 and with interrupts disabled. Confirm the PSRAM self-test still passes at 152.4 MHz.
- Verify the actual LRCLK frequency with a scope or a PIO/PWM frequency counter and report it.

### PIO and DMA

- One PIO state machine: `out` to GPIO9 (DATA), side-set on GPIO10 (BCLK) and GPIO11 (LRCLK).
- Feed it from an SRAM ping-pong buffer using two chained DMA channels (or one channel re-armed from its IRQ), one interrupt per half-buffer.
- `cd_ring_pop_i2s()` already produces one 32-bit word per stereo frame as (L << 16) | R. Either:
  - have the PIO program emit 16 data bits plus 16 zero bits per channel from that packed word, or
  - change the pop function to emit two 32-bit words per frame (L << 16, R << 16) and keep the PIO program simple.
  Pick one and document it.
- Start with a 1 kHz test tone before connecting the ring buffer.
- Count underruns and expose the count on the console.

## 8. Milestones and acceptance criteria

Each milestone ends with a buildable firmware and a short note in `docs/progress.md`.

| # | Milestone | Done when |
|---|---|---|
| M0 | Bring-up | Blink and PSRAM test pass on hardware (**done**) |
| M1 | USB host enumeration | With the mux on USB-A, a connected drive prints VID/PID, class/subclass/protocol, and INQUIRY vendor/product on the console (**done**) |
| M2 | Disc and TOC (**done**) | Inserting an audio CD prints the track count and each track's start LBA and length in mm:ss. Removing and reinserting the disc is detected |
| M3 | Sector reading (**done**) | Reads a full track into the ring with READ CD. The console reports MB/s, retries, and errors. A host-side tool can compare a dump with a known rip |
| M4 | I2S output (**done**, criterion waived) | A 1 kHz sine plays cleanly through the DAC with zero underruns over 10 minutes. Superseded by a full CD playing through on the `play` firmware: ~48 minutes, both cores, USB in flight -- a strictly harder soak. See `docs/progress.md` |
| M5 | Playback (**done**) | A disc plays from the ring buffer through I2S with no audible glitches. Play, pause, stop, next, previous work from the UART console |
| M6 | Buffering policy (**done**) | Watermarks work, and the drive idles while the buffer drains. Gapless transitions between tracks. A short drive stall does not cause an underrun |
| M7 | UI (**done**) | The OLED shows track number, elapsed time, and buffer fill. The console has a `help` command |
| M8 | Robustness (**done**, one criterion waived) | Survives disc eject, drive unplug and replug, an unreadable sector, and an empty drive without a reset or a hang. Eject (both an idle gap and mid-read), unplug/replug, an empty drive and a wedged host controller are all met and recover without a reset. The unreadable sector is **not met**: it needs a deliberately damaged disc, and was waived by decision on 2026-12-08. The policy it would exercise is host-tested exhaustively. See `docs/progress.md` |

### Stretch goals

- CD-Text from READ TOC format 5.
- Drive spin-down control (START STOP UNIT).
- Compute the MusicBrainz / CDDB disc ID and print it (lookup later, once Wi-Fi works).
- Physical buttons on a header.

## 9. Known hardware issues (do not try to work around in firmware unless noted)

- **RM2 radio**: VDDIO, BT_ON, and nIRQ are only on header J6 and need bodge wires before Wi-Fi or Bluetooth will work. The 470 ohm series resistor on DO is missing. Leave the radio out of this project.
- **USB-A power**: **confirmed insufficient as designed, and bodged.** VBUS reached the socket through a BAT20J Schottky with no current limit. The test drive measures **over 1 A at spin-up** and would not start: a Schottky's forward drop grows with current, so at an amp the rail sags below the 4.4 V a port must provide. A wire now runs from the 3 A USB-C input's 5 V directly to USB-A 5 V, bypassing the Schottky, and the drive spins up. The bodge removes reverse-current protection and leaves the USB-A socket with no series element at all, so treat it as unprotected. Firmware must still report a disconnect on the console and recover cleanly when the drive comes back -- a marginal supply can still drop the drive mid-seek. Note the drive's own `bMaxPower` declares 2 mA, which is fiction; that field maxes out at 510 mA on USB 2.0 and cannot express an amp.
- **Display address clash**: the J9 screen and the M1 OLED footprint share I2C1. If both are fitted and both answer at 0x3C, only one can be used.
- **No ESD protection** on the USB data lines.
- With native USB in host mode there is no USB serial. **All logging goes to UART0** (debug probe).

## 10. Constraints for the coding agent

- Pico SDK 2.x, C11, CMake. No Arduino, no PlatformIO.
- Keep using `boards/rp2350_media_dev.h`. Add pins there, not as magic numbers.
- Never configure GPIO47 for anything; never use J4 pin 26.
- Keep the core split described in section 5.
- Put pure logic (TOC parsing, MSF/LBA conversion, CDB building, ring arithmetic, watermark policy) in files with no SDK dependencies, and unit-test it on the host with a plain `gcc` build (`tests/`, run with one command).
- Hardware-dependent code is verified on the board. When a step needs a human (flash, insert disc, listen), say exactly what to do and what output to expect.
- Small commits, one milestone at a time. Do not start the next milestone until the current one's acceptance criteria are met or explicitly waived.

## 11. Decisions and open items

Decided:

- I2S on GPIO9/10/11 (DIN/BCK/LRCK) to a PCM5102A, 3-wire, 64 fs, with the module's SCK tied to GND.
- Test drive: a generic bus-powered USB DVD drive. Print its VID/PID at M1 and record it in `docs/progress.md`.
- Flash: assume 4 MB.
- Controls: **none for the demo.** Use the UART console for transport commands. Leave a clean hook in the player state machine for buttons later.
- Display: the I2C screen on J9 (I2C1). Probe its address at boot and print it. Show track, elapsed time, and buffer fill.
- DAC: the module is a **PCM5102A**, hardware mode, no I2C setup needed. Its SCK pin is tied to GND for internal-PLL operation. This settles what was open item 1.
- I2S word format: two 32-bit words per frame, one per channel, sample in the top 16 bits. See section 7 and `docs/progress.md`.

Still open:

1. Is the M1 OLED footprint populated as well as J9? If yes, check for an address clash.
2. The core module's LED pin is not recorded, so M0's blink falls back to a UART heartbeat. Add it to the board header when known.
