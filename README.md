# Pico Walk Man

A USB CD player built on an RP2350B. It drives a USB optical drive as a host,
pulls raw CD-DA sectors over SCSI/MMC, buffers 46 seconds of them in external
PSRAM, and clocks them out over I2S to a PCM5102A DAC.

The buffer is the point. A real Discman reads ahead so that a bump does not
become a skip, and this does the same: the drive runs in bursts at roughly six
times real time, idles while the buffer drains, and playback continues from
RAM. A 30-second interruption of the drive is inaudible.

```
USB-A ──► TinyUSB host ──► SCSI READ CD ──► 8 MiB PSRAM ring ──► I2S ──► PCM5102A ──► line out
          (core 0)                           (46 s of audio)     (core 1)
```

Status: milestones M0–M8 complete. A 36-minute continuous play measured zero
underruns, a 17% drive duty cycle, and 44,096.4 Hz against the 44,097.2 Hz the
clock arithmetic predicts. CD-Text is decoded and shown on the display.

---

## Contents

- [What it does](#what-it-does)
- [Hardware](#hardware)
  - [Pinout](#pinout)
- [The I2S interface](#the-i2s-interface)
- [Software you need](#software-you-need)
- [Building](#building)
- [Running it](#running-it)
- [Source walkthrough](#source-walkthrough)
  - [High level](#high-level)
  - [The tree](#the-tree)
  - [Module by module](#module-by-module)
- [Tests](#tests)
- [Documentation](#documentation)

---

## What it does

- Enumerates a USB optical drive as a mass-storage device and talks raw
  SCSI/MMC to it: `TEST UNIT READY`, `REQUEST SENSE`, `READ TOC/PMA/ATIP`,
  `READ CD`.
- Reads the table of contents, and CD-Text from the lead-in when the disc has
  it.
- Plays a **span** — a contiguous LBA range from a chosen track to the end of
  the audio — so track transitions are gapless by construction rather than by
  code that runs at a boundary.
- Buffers 3499 sectors (46 s) in PSRAM with watermark hysteresis: fill below
  50%, stop at 95%.
- Outputs 16-bit stereo at 44.1 kHz through a PIO I2S transmitter fed by DMA.
- Survives a disc eject, a drive unplug, an unreadable sector and a wedged USB
  controller without a reset or a hang, naming the cause each time.
- Shows elapsed time, track, buffer fill and the CD-Text title on a 128×32
  OLED.
- Everything is driven from a UART console.

There are no buttons. The proposal calls them a stretch goal, and the player
state machine has the hook for them.

---

## Hardware

Custom board, "RP2350_Media_Dev". Full notes in [`docs/hardware.md`](docs/hardware.md);
every pin assignment lives in
[`rp2350_media_dev/boards/rp2350_media_dev.h`](rp2350_media_dev/boards/rp2350_media_dev.h),
never as a magic number in a source file.

| Part | Detail |
|---|---|
| MCU | RP2350B (`PICO_RP2350A 0`), running at 152.4 MHz |
| PSRAM | 8 MiB APS6404-class, QMI CS1 window, CS on **GPIO47** |
| Flash | 4 MiB W25Q080-compatible |
| DAC | PCM5102A module — DATA GPIO9, BCLK GPIO10, LRCLK GPIO11; see [The I2S interface](#the-i2s-interface) |
| Display | SSD1306 128×32 on I2C1 — SDA GPIO2, SCL GPIO3, address 0x3C (diagnostic) |
| Panel | SH1122 256×64, 16-grey, on SPI0 — SCK GPIO18, MOSI GPIO19, CS GPIO17, DC GPIO21, RES GPIO20 (product) |
| Buttons | 7 momentary on GPIO25–31 — play, seek−, seek+, stop, pause, prev, next; to GND, internal pull-ups |
| Console | UART0 — TX GPIO0, RX GPIO1, 115200 baud, via a debug probe |
| USB mux | GPIO39 selects the USB-A socket (host) over USB-C |
| Drive | tested with an ASUS SBC-06D2X-U |

### Pinout

RP2350B, 80-pin QFN, 48 GPIO. Every assignment below is a `#define` in
[`boards/rp2350_media_dev.h`](rp2350_media_dev/boards/rp2350_media_dev.h) —
change it there, never in a source file.

| GPIO | Signal | Peripheral | Direction | Notes |
|---|---|---|---|---|
| 0 | Console TX | UART0 | out | 115200 8N1, to the debug probe. Both SW5 switches must be set to UART |
| 1 | Console RX | UART0 | in | the only log sink: native USB is in host mode, so there is no USB serial |
| 2 | SDA | I2C1 | bidir | SSD1306 diagnostic display, address 0x3C. Pull-ups on the module |
| 3 | SCL | I2C1 | out | |
| 4–8 | — | | | free |
| 9 | I2S DATA | PIO | out | see [The I2S interface](#the-i2s-interface) |
| 10 | I2S BCLK | PIO | out | side-set bit 0 — **must be DATA + 1** |
| 11 | I2S LRCLK | PIO | out | side-set bit 1 — **must be BCLK + 1** |
| 12–15 | — | | | free |
| 16 | — | (SPI0 RX) | | deliberately unclaimed: 4-wire SPI has no reply path |
| 17 | Panel CS | GPIO | out | driven by hand, not hardware CS — it must hold across a whole burst |
| 18 | Panel SCK | SPI0 | out | 4 MHz ceiling (SH1122 tSCYC 250 ns min) |
| 19 | Panel MOSI | SPI0 | out | |
| 20 | Panel RESET | GPIO | out | 10 ms high / 10 ms low / 10 ms high at init |
| 21 | Panel DC | GPIO | out | the datasheet's A0; every module labels it DC |
| 22–24 | — | | | free |
| 25 | Button: play | GPIO | in | pull-up, switch to GND |
| 26 | Button: seek − | GPIO | in | |
| 27 | Button: seek + | GPIO | in | |
| 28 | Button: stop | GPIO | in | |
| 29 | Button: pause | GPIO | in | |
| 30 | Button: previous | GPIO | in | |
| 31 | Button: next | GPIO | in | the seven are contiguous from `PICO_MEDIA_BTN_BASE_PIN`, in `btn_id_t` order |
| 32–38 | — | | | free |
| 39 | USB port mux | GPIO | out | FSUSB42: low = USB-C device J1, high = USB-A host J2. 5k1 pulldown, so it must be driven high before `tuh_init()` |
| 40–46 | — | | | free; the RP2350B's ADC inputs live here |
| 47 | PSRAM CS | QMI CS1 | out | **never configure this for anything else, and never use J4 pin 26** |

Not GPIO: the native USB DP/DM pair is on dedicated pins, so the host port
costs no GPIO at all.

Twenty-one of forty-eight pins are spoken for. The free runs are **4–8**,
**12–16** (GPIO16 is SPI0's unused RX), **22–24**, **32–38** and **40–46**.
The runs matter because a replacement audio interface wants three or four
*adjacent* pins — see the constraint in
[Moving it to different pins](#moving-it-to-different-pins).

Two package notes. On the RP2350**B** the ADC is on GPIO40–47, so GPIO26–29
are ordinary digital pins and can take buttons; on an RP2350A they would not
be. And `PICO_RP2350A 0` in the board header is what selects the 48-GPIO
variant — building for the A variant silently moves everything above GPIO29
off the end of the chip.

### Three things that will bite you

**The system clock is 152.4 MHz, not 150.** It is chosen so the PIO clock
divides to an I2S frame rate of 44,097.2 Hz — 0.006% slow, which no ear
resolves. At 150 MHz the achievable rate is further out.

**The PCM5102A's SCK pin must be tied to GND.** The module then runs its
internal PLL from BCLK. Left floating it waits for a master clock that this
board never generates, and the output is silent with no other symptom.

**USB-A VBUS is bodged, and is not protected.** As designed, VBUS reached the
socket through a BAT20J Schottky with no current limit; the test drive pulls
over 1 A at spin-up, at which a Schottky's forward drop sags the rail below the
4.4 V a port must provide, and the drive would not start. A wire now runs from
the USB-C 5 V input directly to USB-A 5 V. That removes reverse-current
protection and leaves the socket with no series element — treat it as
unprotected, and expect a marginal supply to drop the drive occasionally. The
firmware reports it and recovers.

GPIO47 is the PSRAM chip select. Never configure it for anything else, and
never use J4 pin 26.

---

## The I2S interface

Everything about the audio output, in one place, because retargeting it to a
different DAC or digital interface means touching four files and one of them
is a PIO program.

### What is actually on the wire

Three signals, standard (Philips) I2S, with the board as clock master:

```
GPIO9   DATA    one bit per BCLK, MSB first, changing on the falling edge
GPIO10  BCLK    64 per frame — 32 per channel slot
GPIO11  LRCLK   low = left slot, high = right slot, one frame per cycle
```

Sixteen-bit samples sit in the **top half** of a 32-bit slot, followed by
sixteen zero bits (`cd_audio.h` packs them that way, so the PIO is a plain
32-bit shift with no padding loop). That is what "64 fs with 16-bit data"
means in practice, and the PCM5102A accepts 16, 24 or 32 bits at 32, 48 or
64 fs, so there is slack here.

The one-bit delay that distinguishes I2S from left-justified audio is why
LRCLK changes on the **last bit of the preceding slot** rather than at the
slot boundary. In [`i2s.pio`](rp2350_media_dev/src/i2s.pio) you can see it
happen: the `out` that emits the 32nd bit of a slot carries the side-set that
flips LRCLK, one BCLK ahead of the next slot's MSB. Get this wrong by one
BCLK and you get left-justified format — which many DACs also accept, with
the channels intact and a 6 dB level error, so it is a bug that hides.

No MCLK is generated. The PCM5102A module's SCK pin is tied to GND on the
board, which tells the chip to recover its clock from BCLK with its internal
PLL. **This is the single most consequential fact about the current
interface**, and it drives three decisions below.

### Where every number comes from

| Constant | Value | Lives in | Why |
|---|---|---|---|
| system clock | 152,400,000 Hz | `board_init.h` | chosen so the divider below is an integer |
| `MEDIA_I2S_CLKDIV` | 27 | `i2s.h` | PIO clock divider, **integer part only** |
| `MEDIA_I2S_PIO_CYCLES_PER_FRAME` | 128 | `i2s.h` | 2 PIO instructions per BCLK × 64 BCLK |
| `MEDIA_I2S_FS_MILLIHZ` | 44,097,222 | `i2s.h` | derived: 152.4e6 × 1000 ÷ (27 × 128) |
| `MEDIA_I2S_HALF_FRAMES` | 588 | `i2s.h` | one CD sector, 13.3 ms |

So the frame rate is **44,097.22 Hz, 63 ppm slow** — 0.28 s of drift across a
74-minute disc, which no ear resolves and no DAC minds. Measured on hardware
at 44,096.4 Hz over a 36-minute run, within 1 ppm of the arithmetic.

The reason it is not exact: a 256 fs master clock would be 11.2896 MHz, and
152.4 ÷ 11.2896 = 13.4985, not an integer. No system clock in the RP2350's
comfortable range makes 44.1 kHz come out exactly through an integer divider.

And the divider **must** stay integer — `sm_config_set_clkdiv_int_frac8(&c,
clkdiv_int, 0)`. The PIO's fractional divider works by stretching individual
cycles, which is period jitter on BCLK; with no MCLK, the PCM5102A's PLL is
locked to BCLK, so that jitter lands directly on the conversion clock. 63 ppm
of pitch error is inaudible. Modulated jitter on the DAC clock is not. This is
the trade the constant encodes, and it is the first thing to revisit when the
DAC has its own oscillator.

### How the plumbing hangs together

```
core 1 task  ──fills──►  half 0 / half 1 in SRAM  ◄──reads──  DMA ch A / ch B
                                                                   │
                                                              PIO TX FIFO
                                                                   │
                                                        PIO SM ──► DATA/BCLK/LRCLK
```

Two DMA channels chain to each other permanently, so the FIFO is never left
unarmed. That matters more than it looks: BCLK and LRCLK are **side-set**, so
they only advance while instructions issue, and a stalled `out` freezes both
clocks. With no MCLK the DAC then loses PLL lock and pops on resync. Repeating
13.3 ms of stale audio is the better failure, and `media_i2s_stats_t` counts it
(`late`) rather than hiding it.

A half buffer is exactly one CD sector of audio, so M5's consumer fills one
with a single `cd_ring_pop_i2s()` and no repacking.

### Choosing the clocking mode

`PICO_MEDIA_I2S_MODE` in the board header selects one of three topologies. It
is a compile-time choice because master and slave are different PIO programs,
not a direction bit — and because it changes the system clock.

| Mode | BCLK/LRCLK | Audio clock from | fs | `clk_sys` |
|---|---|---|---|---|
| `MEDIA_I2S_MASTER_INTERNAL` | we drive them | the 12 MHz crystal, via PLL | 44,097.22 Hz (−63 ppm) | 152.4 MHz, forced |
| `MEDIA_I2S_MASTER_EXTERNAL` | we drive them | a 22.5792 MHz crystal on **XIN** | exactly 44,100 Hz | 152.4096 MHz, forced |
| `MEDIA_I2S_SLAVE` | the codec drives them | the codec's own crystal | exactly 44,100 Hz | free |

**Mode 0** is what ships today, with the PCM5102A.

**Mode 1** needs the oscillator at the *crystal input*, not on a GPIO. PIO runs
from `clk_sys`, and the PLLs reference XOSC only — `pll_init()` computes
`ref_freq = XOSC_HZ / refdiv` — so a clock arriving on a GPIN pin can only
*become* `clk_sys` at its own frequency, which is far too slow to run this
firmware. With 22.5792 MHz on XIN the PLL settings in `board_init.h` give
152.4096 MHz, and the existing divider of 27 then yields exactly 44,100.000 Hz
with no PIO change at all. Two cautions are recorded next to those constants:
set `XOSC_HZ` in **Hz** (22.5792 MHz is not an integer number of kHz, so the
SDK deliberately leaves `XOSC_KHZ` undefined), and `pll_usb` references the
same crystal — 48 MHz is not exactly reachable from 22.5792 MHz, the closest
being 47.9808 MHz, 400 ppm low. Full-speed USB allows 2500 ppm, but this is a
USB host, so prove it on a bench before a board spin.

**Mode 2** is the Digi+ Pro wiring, and currently `#error`s as unimplemented:
`i2s.pio` still side-sets the clocks, and the codec needs a driver. Note what
slave mode does *not* need — an external clock into the PIO. The state machine
still runs at `clk_sys` and *samples* BCLK with `wait n gpio N`; at 152.4 MHz
that is 54 PIO cycles per BCLK period. Our response jitter stops mattering
entirely, because the codec latches on its own clock.

Everything else derives from the mode in `i2s.h` rather than being declared
twice: `MEDIA_I2S_CLOCKS_ARE_OUTPUTS`, `MEDIA_I2S_HAS_MCLK` (tested with
`defined(PICO_MEDIA_I2S_MCLK_PIN)`, never against 0 — GPIO0 is the console TX
here), and `MEDIA_I2S_FS_MILLIHZ`, which switches from a derivation to a
declaration about someone else's crystal. That last one is the quiet one: every
elapsed and remaining time on the panel reads through it.

The modes carry two static asserts, both shown to fail before being trusted:
the master-mode pin contiguity rule, and a sanity check that whatever `fs` the
mode produces is within 0.25% of 44.1 kHz.

### Moving it to different pins

The pins are named in three places and constrained in one:

1. `PICO_MEDIA_I2S_DATA_PIN` / `_BCLK_PIN` / `_LRCLK_PIN` in
   [`boards/rp2350_media_dev.h`](rp2350_media_dev/boards/rp2350_media_dev.h) —
   the only place to edit.
2. `media_i2s_program_init()` in [`i2s.pio`](rp2350_media_dev/src/i2s.pio)
   receives them as `data_pin` and `clock_pin_base`.
3. The header comment in `i2s.pio` names GPIO9/10/11 in prose; fix it so the
   next reader is not misled.

**The constraint: LRCLK must be BCLK + 1, and BCLK must be DATA + 1.** The
two clocks come from one contiguous 2-bit side-set base, and
`pio_sm_set_consecutive_pindirs(pio, sm, data_pin, 3, true)` sets all three
directions in one call starting at DATA. So the three signals must occupy
three consecutive GPIOs in the order DATA, BCLK, LRCLK. Free runs long enough
to take the trio: GPIO4–8, GPIO12–16, GPIO32–38 and GPIO40–46. Nothing else
in the firmware cares which pins they are.

### Moving it to a different interface

Four questions decide how much work it is, in increasing order of pain:

**1. Does it want standard I2S at 64 fs?** If yes, the PIO program is
unchanged. If it wants 32 fs, left-justified, or TDM, the program changes —
the slot loops and the side-set pattern are the format.

**2. Does it need an MCLK?** Most standalone DAC chips do. There is no MCLK
output today, and generating one that is phase-coherent with BCLK means either
a second PIO state machine running off the same clock or — better — giving the
DAC its own oscillator and making it the master. If a module can strap its
MCLK to ground and run off BCLK, as the PCM5102A does, take that option.

**3. Does it need register setup?** The PCM5102A module is hardware-strapped,
so there is no setup code at all. A chip configured over I2C or SPI needs a
driver, a reset sequence and an init-order dependency on the clocks — the
usual trap being a chip that wants a valid MCLK before it will answer.

**4. Who is the clock master?** This is the one that reshapes the firmware,
and it is the one to settle first.

### Retargeting to a HiFiBerry Digi+ Pro

Worth doing — it replaces the whole analogue question with S/PDIF out and, more
importantly, brings a real audio oscillator — but it is not a pin change. It
inverts the clock direction.

**The problem.** The Digi+ Pro carries two oscillators, 22.5792 MHz (the 44.1
kHz family) and 24.576 MHz (the 48 kHz family), and its WM8804 runs from
whichever one is enabled. The Raspberry Pi kernel driver indicates the board
is then the **I2S master**: it calls
`snd_soc_dai_set_sysclk(codec_dai, WM8804_TX_CLKSRC_PLL, sysclk,
SND_SOC_CLOCK_OUT)`, and the modern overlay attaches the Pi to
`&i2s_clk_consumer` — consumer, not provider. So BCLK and LRCLK are **outputs
from the HAT and inputs to our board**, which is the exact opposite of what
`i2s.pio` does. HiFiBerry's published pages do not state the direction either
way, so put a scope on pins 12 and 35 with the HAT powered and no driver
running before committing to a layout.

**Which means one of two paths:**

**(a) Become the I2S slave.** The right answer, and a real rewrite of
`i2s.pio`. The program stops side-setting the clocks and instead waits on
them: `wait 1 gpio N` takes an absolute pin number, so in slave mode the
contiguity constraint above disappears and the pins can go anywhere. Shift one
bit out per BCLK edge, and resynchronise the channel phase on each LRCLK
transition rather than counting frames. What you get in exchange is large: the
44.1 kHz becomes **exact**, generated by a crystal built for it, and the 63 ppm
error stops existing. The PSRAM ring already decouples the drive from the
output, so a consumer paced by an external clock changes nothing upstream —
the ring simply drains at the DAC's rate instead of ours. Note that
`MEDIA_I2S_FS_MILLIHZ` then becomes a *measurement of someone else's clock*
rather than a derivation from ours, and every elapsed-time display reads
through it, so it has to be re-derived from 22.5792 MHz ÷ 512.

**(b) Stay master and make the HAT a slave.** Leave both oscillator-enable
lines low, and configure the WM8804 over I2C to run its PLL off our incoming
BCLK — the topology of the non-Pro Digi+. This is a three-pin change plus an
I2C driver, and it works, but it discards the only reason to buy the Pro. Not
recommended except as a bring-up step: it is a good way to prove the data path
before taking on the slave-mode PIO rewrite.

**The connections**, as Broadcom GPIO and 40-pin header position, since the
HAT's own documentation speaks in those terms:

| HAT needs | Pi GPIO | Header pin | What our board must do |
|---|---|---|---|
| bit clock | 18 | 12 | path (a): **input**. Path (b): drive it |
| frame clock | 19 | 35 | path (a): **input**. Path (b): drive it |
| data to the HAT | 21 | 40 | output, always |
| data from the HAT | 20 | 38 | unused for playback |
| 44.1 kHz oscillator enable | 5 | 29 | drive high for 44.1 kHz; the Pi driver requests both as outputs and sets one |
| 48 kHz oscillator enable | 6 | 31 | leave low for CD audio |
| I2C SDA | 2 | 3 | WM8804 configuration |
| I2C SCL | 3 | 5 | |
| power | — | 2 or 4 (5 V), 1 or 17 (3.3 V), any GND | "directly powered from the Raspberry Pi", <0.3 W |

HiFiBerry's GPIO page states only that "GPIOs 18-21 (pins 12, 35, 38 and 40)
are used for the sound interface" and that "GPIOs 5 and 6 are used for the
clock circuit" without saying which is which; the signal names above come from
the standard Raspberry Pi I2S assignment and from the kernel overlay, which
maps `clock44-gpio = <&gpio 5 0>` and `clock48-gpio = <&gpio 6 0>`. The
oscillator-to-GPIO mapping is corroborated by users reading the board, not by
HiFiBerry documentation. **Meter it before you trust it.**

Also note that our board's I2C1 on GPIO2/3 already carries the diagnostic
SSD1306 at address 0x3C. HiFiBerry does not publish the WM8804's address on
this board, so scan the bus before assuming the two can share it. The HAT also
expects an ID EEPROM on the Pi's reserved GPIO0/GPIO1 — nothing here provides
one, and nothing here needs one.

---

## Software you need

### To build the firmware

| Thing | Notes |
|---|---|
| [Pico SDK](https://github.com/raspberrypi/pico-sdk) 2.x | RP2350 support and the `hardware_psram` driver are required |
| `arm-none-eabi-gcc` | the SDK's usual toolchain |
| CMake ≥ 3.13, Make or Ninja | |
| Python 3 | the SDK uses it during the build |

Debian or Ubuntu:

```bash
sudo apt install cmake gcc-arm-none-eabi libnewlib-arm-none-eabi \
                 libstdc++-arm-none-eabi-newlib build-essential python3 git
```

TinyUSB comes with the SDK in `lib/tinyusb`; nothing needs fetching
separately.

### To run the host tests

Just `gcc` and `make`. The pure modules have no SDK dependency at all, which
is the entire reason they are separate files.

### Useful but optional

| Tool | For |
|---|---|
| `picotool` | flashing over USB in BOOTSEL mode |
| OpenOCD + a debug probe | flashing and the UART console on one cable |
| `minicom`, `picocom` or `screen` | the console, 115200 8N1 |
| `libcdio-utils` (`cd-info`) | an independent reference for TOC and CD-Text |
| `cdparanoia` | reference rips for `tools/cdcmp.py` |

---

## Building

### Firmware

```bash
git clone https://github.com/ifish86/pico_walk_man.git
```

```bash
cd pico_walk_man/rp2350_media_dev && mkdir -p build && cd build
```

```bash
cmake -DPICO_SDK_PATH=/path/to/pico-sdk .. && make -j
```

`PICO_SDK_PATH` also has a default baked into `CMakeLists.txt`; the `-D` above
overrides it. Six `.uf2` files land in `build/`:

| Target | What it is for |
|---|---|
| `psram_test` | M0 — PSRAM fill, verify, throughput |
| `usb_enum` | M1 — enumerate the drive, dump descriptors |
| `toc_read` | M1 — read and parse the TOC |
| `sector_read` | M3 — `READ CD` into the ring, report MB/s and retries |
| `i2s_test` | M4 — test tones, frame-rate measurement, per-channel output |
| **`play`** | **the player** |

The build prints which USB host port it took:

```
-- TinyUSB host port: patched copy in external/tinyusb_epx (bulk on EPX)
```

To measure against the stock port instead, configure with
`-DMEDIA_TINYUSB_EPX_BULK=OFF`. See [the patch's
README](rp2350_media_dev/external/tinyusb_epx/README.md) for why it exists; in
short, the stock port puts bulk endpoints on interrupt slots and caps them at
64 kB/s, measured at 54.6 kB/s, against the 176.4 kB/s a CD needs.

If the SDK's copy of the two patched files ever changes, **the configure step
fails on purpose** with an MD5 mismatch rather than quietly building a stale
patch.

### Host tests

```bash
cd rp2350_media_dev/tests && make
```

One command, no framework, no network. Ends in `all host tests passed`.

### Flashing

```bash
picotool load -x rp2350_media_dev/build/play.uf2
```

Or hold BOOTSEL, plug in USB-C, and copy the `.uf2` to the mass-storage
device that appears.

---

## Running it

Open the console at 115200 8N1 and insert a disc. The drive spins up, the TOC
is read and printed, and CD-Text follows if the disc has any.

```
> help
  toc               list the tracks
  play [track]      play from a track (default: first audio, or resume)
  pause             silence the output, keep the buffer and the clocks
  stop              stop and empty the buffer
  next / prev       skip a track
  status            state, position, buffer fill
  stats             the full playback report
  chunk <n>         sectors per READ CD command (1..27)
  water <lo> <hi>   read-ahead watermarks, % of the ring
  badmax <n>        consecutive unreadable sectors tolerated (0 = no limit)
  stall <seconds>   stop reading, to prove the buffer carries playback
  mon               toggle the periodic status line
  screen            print what the OLED is showing, as text
  panel             print what the 256x64 display is showing
  buttons           show the transport buttons and their wiring
  c2 [on|off|retry] C2 error pointers: what the drive reports
  i2c [scan|recover] the I2C bus: state, who answers, unwedge it
  cdtext [raw]      show CD-Text; `raw` also lists the packs
  eject / close     open and close the tray
```

The tunables are console commands rather than constants on purpose: the right
chunk size, watermarks and damage tolerance are measurable facts about a
drive, not opinions. `stall 30` is the anti-skip demonstration — reading stops
for thirty seconds and the music does not.

`stats` is the instrument that mattered most during development:

```
--- playback report (disc removed) ---
  played        35:58 of audio (161872 sectors)
  ring          pushed 161872, drops 0, underruns 0
  i2s           95223660 frames out (2159.413 s), starved 0, late 0
  drive         10117 commands for 161872 sectors (16.0 per command)
                0 retries, 0 short, 0 silenced (worst run 0), 0 submits refused
  duty cycle    reading 381.2 s of 2159.4 s (17%) in 83 bursts
  epx           1 conflicts, 0 stale avail
  no underruns.
```

---

## Source walkthrough

### High level

Two cores, one buffer between them, and a strict rule about what may touch the
SDK.

**Core 0 reads. Core 1 plays.** Core 0 runs TinyUSB, the disc state machine,
the read policy, the console and the display. Core 1 does one thing: refill the
I2S DMA buffer from the ring, on time, every time. It never allocates, never
prints, and never waits on core 0.

**The ring is the interface.** A single-producer/single-consumer ring of 3499
sectors in PSRAM. The producer pushes whole sectors; the consumer pops them.
No locks — the indices are the synchronisation, and the arithmetic that makes
that safe is in a pure module with its own tests.

**Playback is a span, not a track.** `cd_player_span()` resolves the whole
contiguous LBA range before the first read is issued. The producer therefore
has no concept of a track boundary, which is why gapless transitions are a
property of the design rather than something that could be got wrong at the
boundary itself.

**Position comes from the consumer**, not the producer: `playing LBA =
span_start + ring.popped`. During an underrun the counter stalls while the
clock keeps running, so the display reports the position in the *audio*, which
is what a listener hears.

**Losing the disc stops the producer, not playback.** Tray opened, cable
pulled, endpoint wedged, stack restarted — all of them stop reading and let
the consumer finish the 44 seconds already in RAM, then end the span with the
cause named. The sectors in the ring have nothing further to do with the drive.

**Pure logic is physically separated from the SDK.** TOC parsing, MSF/LBA
conversion, CDB building, ring arithmetic, the watermark policy, the retry
policy, CD-Text decoding, the framebuffer and the screen layout are all in
files that include no SDK header, compiled on the host by `tests/` with plain
`gcc`. Hardware-dependent code is verified on the board. This is a rule from
the project proposal, and it is the reason 171,070 host checks can run in a
second.

### The tree

```
pico_walk_man/
├── README.md
├── docs/
│   ├── project_proposal.md     the spec: milestones, constraints, acceptance
│   ├── progress.md             the engineering log -- every measurement and defect
│   ├── hardware.md             board notes, bodges, things that will bite you
│   └── schematics/             KiCad sheets
├── tools/
│   └── cdcmp.py                compare a sector dump against a cdparanoia rip
├── psram_cs_probe/             standalone sketch that found the PSRAM CS pin
└── rp2350_media_dev/
    ├── CMakeLists.txt          six targets, and the host-port swap
    ├── pico_sdk_import.cmake
    ├── boards/
    │   └── rp2350_media_dev.h  every pin, the RP2350B variant, PSRAM size
    ├── external/tinyusb_epx/   patched USB host port + why, + MD5 of the original
    ├── tests/                  host tests, plain gcc, one `make`
    └── src/
        ├── ── pure logic, no SDK headers ──
        ├── cd_audio.c/.h       sector and frame geometry, silence
        ├── cd_msf.c/.h         MSF <-> LBA, mm:ss formatting
        ├── cd_cdb.c/.h         SCSI command descriptor blocks
        ├── cd_toc.c/.h         TOC response parsing
        ├── cd_sense.c/.h       SCSI sense keys -> media state
        ├── cd_text.c/.h        CD-Text packs -> strings
        ├── cd_read.c/.h        chunk planning, retry and give-up policy
        ├── cd_ring_math.c/.h   ring index arithmetic, watermark hysteresis
        ├── cd_player.c/.h      track selection, span resolution
        ├── cd_tone.c/.h        test-tone generator
        ├── cd_crc32.c/.h       checksum for dump verification
        ├── font5x7.c/.h        the 5x7 font, shared by both panels
        ├── ssd1306_fb.c/.h     128x32 1bpp framebuffer, dirty-page tracking
        ├── ui.c/.h             128x32 diagnostic layout
        ├── sh1122_fb.c/.h      256x64 4bpp framebuffer, dirty-band tracking
        ├── panel.c/.h          256x64 product layout
        ├── buttons.c/.h        debouncing and edge detection
        ├── cd_seek.c/.h        seek rate ramp and cursor arithmetic
        ├── cd_c2.c/.h          C2 error pointers: parsing and policy
        ├── i2c_dev.c/.h        I2C device lifecycle: find, configure, re-check
        ├── ── SDK-dependent ──
        ├── board_init.c/.h     clocks, PSRAM, the 152.4 MHz setup
        ├── cd_ring.c/.h        the PSRAM ring itself
        ├── i2s.c/.h, i2s.pio   PIO I2S transmitter, DMA double buffering
        ├── disc.c/.h           USB host, SCSI state machine, TOC and CD-Text
        ├── msc_atapi.c/.h      lets TinyUSB claim ATAPI-subclass drives
        ├── i2c_bus.c/.h        the shared I2C bus: pins, baud, recovery
        ├── ssd1306.c/.h        I2C transport for the small panel
        ├── sh1122.c/.h         SPI transport for the product panel
        ├── tusb_config.h       TinyUSB host configuration
        ├── ── one per firmware target ──
        ├── play.c              the player: transport, policy, console, display
        ├── main.c              psram_test
        ├── usb_enum.c          usb_enum
        ├── toc_read.c          toc_read
        ├── sector_read.c       sector_read
        └── i2s_test.c          i2s_test
```

### Module by module

#### Pure logic

**`cd_audio`** — the geometry everything else counts in. A CD sector is 2352
bytes, 588 stereo frames, 1/75 of a second. Also digital silence in the I2S
word layout.

**`cd_msf`** — minutes/seconds/frames to LBA and back, including the 2-second
pre-gap offset, and `mm:ss` formatting without `printf`.

**`cd_cdb`** — builds command descriptor blocks. Its header carries the
project's most expensive piece of knowledge: `READ CD` must never ask for more
than 27 sectors, because `msc_host.c` casts the transfer length to `uint16_t`
unchecked, so 28 sectors (65,856 bytes) silently transfers 320 and
desynchronises the endpoint with no error reported anywhere. Two
`_Static_assert`s make the ceiling impossible to raise by accident.

**`cd_toc`** — parses the `READ TOC` response into tracks with start LBAs,
lengths and audio/data flags. Lead-in addresses are negative, so `start_lba`
is signed.

**`cd_sense`** — maps sense key/ASC/ASCQ to a media state: ready, becoming
ready, tray open, absent. This is how an eject is noticed.

**`cd_text`** — decodes CD-Text. The format is 18-byte packs, and the payload
is *not* a string: items form one NUL-separated stream that runs through pack
boundaries, so a pack can hold the tail of one title, a NUL and the head of
the next. Its ID2 names only the track the pack *starts* in. Strings live in a
single arena referenced by offset, with offset 0 reserved as the empty string,
so an absent item needs no flag and no accessor returns NULL. Verified against
`cd-info` on a real disc, byte for byte.

**`cd_read`** — two policies. How many sectors to ask for next, bounded by the
track, the ring and the 27-sector ceiling; and what to do when a sector will
not read. The second is subtler than it looks: "retry, substitute silence,
move on" is right for a scratch and catastrophic for a *missing disc*, which
produces identical per-sector failures and would fill forty minutes with
silence. The run length is the discriminator, and it is settable from the
console because the right value is a fact about damaged discs that nobody
knows in advance.

**`cd_ring_math`** — ring index arithmetic and the watermark hysteresis, split
out from the ring so the tricky part can be tested exhaustively without
hardware.

**`cd_player`** — which track to play, and `cd_player_span()`, which turns a
track number into the contiguous LBA range to the end of the audio.

**`cd_tone`** — the test-tone generator. `cd_tone_fill_i2s_ch()` takes a
channel mask, because a tone in both channels is bit-identical in each and
therefore cannot detect a channel swap.

**`ssd1306_fb`** — framebuffer, 5×7 font, and dirty-page tracking. The dirty
mask is *derived* by comparing against a shadow of what the panel was last
sent, not maintained in the write path — a maintained mask reads all-dirty on
every frame, because the renderer clears and redraws.

**`ui`** — the screen layout, as a pure function from a status struct to a
framebuffer. Which is why the layout has tests, including one that proves a
long CD-Text title is truncated before it reaches the right-hand field rather
than drawn through it.

#### SDK-dependent

**`board_init`** — the 152.4 MHz clock setup and PSRAM initialisation, in that
order, before anything else runs.

**`cd_ring`** — the ring in PSRAM. Lock-free, single producer, single
consumer; the arithmetic is `cd_ring_math`'s.

**`i2c_dev`** — the lifecycle every configurable I2C device needs: probe,
configure, re-check on an interval, and decide when it has gone. Pure, so the
policy is host-tested against a fake bus that can be made to NAK, drift or
refuse its configuration on demand — the rule being that a health check nobody
has seen fail is not evidence. Three callbacks carry the device-specific part,
and `verify` is deliberately optional: the SSD1306 has nothing worth reading
back, so the strongest honest statement about it is that its address still
answers, which `i2c_dev_verifiable()` reports rather than implying the stronger
one. `i2c_dev_report()` exists so a driver's own hot path — a display page
write — feeds the same counters the periodic check uses, because two parallel
failure counts eventually disagree and look like a bus fault.

The state machine's one deliberate asymmetry: a device that stops answering
goes back to `ABSENT` and is re-probed, so a panel plugged in again comes back
without a reboot; a device that answers but will not take its configuration
goes to `FAILED` and stays there, because that is a wiring or register-map
fault and waiting fixes neither.

**`i2c_bus`** — one owner for the controller, the pins, the 400 kHz baud and
the 5 ms per-transfer timeout, plus an address scan and bus recovery. Bus
bring-up has to happen after the system clock is final, since the baud divisor
comes from `clk_peri` — the same trap `media_stdio_resync()` exists for.
`i2c_bus_recover()` drives nine clocks on SCL with SDA released and then a
STOP, for a device left holding SDA low mid-byte; without it that bus is
unrecoverable, because the controller cannot drive a START while the line is
held.

**`i2s` / `i2s.pio`** — a PIO program shifting out 32 bits per frame with the
one-bit I2S delay the PCM5102A expects, fed by two DMA buffers so core 1 fills
one while the other plays. [The I2S interface](#the-i2s-interface) covers the
signals, where each constant comes from, and what changing the DAC costs.

**`disc`** — TinyUSB host, the SCSI state machine, polling, the TOC and
CD-Text reads, and the recovery path. It also owns the controller's health: a
command abandoned on a timeout plus a refused submit is conclusive evidence
that the shared bulk endpoint is wedged, and the answer is to restart the host
stack, which is a software replug.

**`msc_atapi`** — forty lines that decide whether a given drive works at all.
TinyUSB's `msch_open()` claims a mass storage interface only at subclass
`0x06`, SCSI transparent; plenty of optical drives declare `0x02`
(SFF-8020i / MMC) instead, which is the same MMC command set over the same
Bulk-Only Transport. The build compiles the SDK's `msc_host.c` with
`-Dmsch_open=msch_open_scsi_only` and this file takes the name, handing the
SDK a patched *copy* of the descriptor for ATAPI drives and the original for
everything else. That is a work-around rather than a vendored file, which is
the rule `external/tinyusb_epx/README.md` sets.

**`font5x7`** — the font itself, lifted out of `ssd1306_fb` when the second
panel arrived. Two framebuffers of different depth and geometry want the same
glyphs, and a second copy of a 64-glyph table is a second thing to keep right.

**`sh1122_fb`** — the 256×64 framebuffer at 4 bits per pixel. One byte holds
two horizontally adjacent pixels, high nibble on the left, which is the one
detail that is silent when wrong: swap the nibbles and the panel still works
with every pixel pair exchanged, which looks like a blurry display rather than
a fault. It has its own test. Dirty tracking is by 8-row band rather than
page, since the SH1122 is row addressed and has no page.

**`panel`** — the product layout: the CD-Text title or `TRACK n`, a transport
symbol, the elapsed time at triple size, time remaining, a seek bar, the track
count and a buffer meter — plus a disc icon that turns while the drive is
actually reading and sits still in the gaps, and a lid symbol when the drive
reports its door open. Pure, like `ui`, and tested the same way: `./test_panel
-v` prints every screen as text, which is how the layout was reviewed before
the display was wired up.

**`sh1122`** — SPI transport, and the one place where this panel differs in
kind from the small one. Four-wire SPI has no reply path, so there is no
probe: an empty header, a shorted reset and a working display are
indistinguishable from the firmware's side. `sh1122_init()` therefore returns
void, nothing depends on the panel existing, and the `panel` console command
exists because dumping the framebuffer over UART is the only substitute for
asking the display whether it is there. The clock is 4 MHz because the
datasheet's tSCYC minimum of 250 ns says so, which makes a band 2 ms and a
whole frame 16.4 ms.

**`buttons`** — debouncing and edge detection, as a function from a raw
bitmask and a timestamp to events. Pure because the failure mode it guards
against — one spurious track skip an hour — needs a real switch, a real finger
and patience to reproduce, and is invisible in a log. The tests drive it with
contact patterns a finger cannot produce on demand: a 3 ms bounce burst, a
19 ms glitch that must be rejected, a 21 ms press that must not be, and a
counter wrap at 49 days.

The interval is in milliseconds rather than poll counts, deliberately: a shift
register or an integrator silently changes its debounce time when the main
loop's rate changes.

**`cd_c2`** — C2 error pointers, which are the drive telling us which bytes
its CIRC stage could not recover and had to interpolate over. Without them a
CRC-32 only proves we transported faithfully whatever the drive invented; with
them, "bit perfect" has per-byte evidence behind it. `READ CD` returns 294
bytes per sector, one bit per audio byte, MSB first — so sector byte 0 is bit
7 of C2 byte 0, which is the opposite of the usual habit and gets its own
test. The module counts flagged bytes, finds the longest consecutive run
(which is what separates one dropped sample from a hole), and keeps per-span
totals.

The capability check is not optional, and the reason is a trap in the standard
itself. MMC specifies that a drive *without* C2 support returns a zero-filled
block — byte for byte identical to a flawless sector. The command succeeds and
nothing is reported, so a player that skipped the check would display a perfect
error rate forever and mean nothing by it. The only honest answer comes from
Mode Page 2Ah byte 5 bit 4, read once per drive, and every malformed or missing
response is treated as "no C2" rather than guessed at. `cd_c2_stats_t` carries
the `supported` flag next to the counters on purpose: it should be awkward to
print one without the other.

The field order within a returned sector is the one thing MMC never states, so
it was measured rather than assumed: `dump` asks for C2 and strips it again
before the checksum, which makes the same range produce an identical crc32
with C2 on and off only if the audio really does come first. It does —
`d22a3ab9` either way at LBA 1000, with `bytes=37632` confirming the 294-byte
blocks were found and removed.

Asking for C2 costs 12.5% more bytes over USB, against a 17% duty cycle — which
is the point of the buffer. A 1x transport can generate C2 and do nothing with
it, because the samples are due at the DAC now; reading ahead into 23 seconds
of PSRAM leaves time to look again. Acting on the verdict is not in this change
— the data is counted and reported, not yet used to trigger a re-read.

**`cd_seek`** — the seek rate ramp and cursor arithmetic. Three discrete
tiers (8×, 32×, 128×) rather than a smooth curve, because a smooth ramp makes
a two-second nudge impossible — the rate is still accelerating as you let go.
It carries a fractional remainder in thousandths of a sector, which is not
fussiness: the buttons are polled every main-loop iteration, so the obvious
`rate * elapsed_ms / 1000` truncates to zero every time and the cursor never
moves at the slow tier while appearing to work at the fast one.

**`ssd1306`** — I2C transport. Sends at most one dirty page per main-loop
iteration, because a page is 2.9 ms of blocking I2C on the core that also
services USB.

**`play.c`** — the largest file, and the one that holds policy rather than
mechanism: the transport state machine, the producer loop, the watermark
decisions, the give-up watchdogs, the console, and the display task.

---

## Tests

```bash
cd rp2350_media_dev/tests && make
```

171,070 checks across fourteen suites, in about a second:

| Suite | Covers |
|---|---|
| `cd_msf` | every LBA in a disc's range, both directions |
| `cd_audio`, `cd_ring_math` | geometry and ring arithmetic, exhaustively |
| `cd_cdb`, `cd_toc`, `cd_sense` | command building and response parsing |
| `cd_read` | the chunk and retry policies, swept across every bound |
| `cd_tone` | the generator, including SNR and per-channel output |
| `cd_player` | track selection and span resolution |
| `cd_text` | a fixture reproducing a real disc, expectations from `cd-info` |
| `ssd1306_fb`, `ui` | drawing and layout, asserted against pixel columns |
| `buttons` | debouncing, against bounce bursts and glitches a finger cannot produce on demand |
| `cd_seek` | the seek rate ramp, cursor clamping, and the sub-millisecond accumulator |
| `cd_c2` | C2 bit order, run detection, and the capability check failing closed |
| `i2c_dev` | the device lifecycle against a bus that can be made to NAK, drift or refuse |
| `panel` | the 256x64 framebuffer and product layout; `./test_panel -v` prints every screen as text |
| `cd_crc32`, `cdcmp` | dump verification |

Two conventions are worth knowing before adding to them. Fixtures are not
allowed to be circular: `test_cd_text.c` builds its packs with an encoder that
computes ID2 the way a pressing plant does, asserts that the result reproduces
a captured pack byte for byte, and only then checks the decode against strings
that came from `cd-info`. And layout tests compare the ink in a whole row
band, not one scanline, because a single scanline can be blank for every glyph
in a word and let an assertion pass without looking at anything.

Hardware-dependent behaviour is not unit tested. It is measured on the board
and the measurement is written down in `docs/progress.md`.

---

## Documentation

| File | What is in it |
|---|---|
| [`docs/project_proposal.md`](docs/project_proposal.md) | the spec: architecture, milestones M0–M8, acceptance criteria, and the constraints the code is held to |
| [`docs/progress.md`](docs/progress.md) | the engineering log. Every hardware measurement, every defect and its diagnosis, and the reasoning behind each design decision, in the order it happened |
| [`docs/hardware.md`](docs/hardware.md) | board notes and the bodges |
| [`rp2350_media_dev/external/tinyusb_epx/README.md`](rp2350_media_dev/external/tinyusb_epx/README.md) | what was patched in the USB host port, why, and the rule for when vendoring is justified at all |

`progress.md` is the long one, and it is the honest record: the defects it
describes were found by hardware, not by inspection, and the entries say so.
