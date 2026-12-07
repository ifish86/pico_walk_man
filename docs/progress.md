# Progress

One short note per milestone, newest last. See `docs/project_proposal.md` for
the plan and acceptance criteria.

## M0 -- Bring-up

Status: **builds and host tests pass; hardware run pending.**

### What exists

```
rp2350_media_dev/
  CMakeLists.txt            builds psram_test (PICO_BOARD=rp2350_media_dev)
  boards/rp2350_media_dev.h every pin assignment, RP2350B variant, PSRAM size
  src/cd_ring_math.[ch]     ring index arithmetic + watermark policy   (pure)
  src/cd_audio.[ch]         CD-DA sector -> I2S words                  (pure)
  src/cd_msf.[ch]           LBA/MSF arithmetic, mm:ss formatting       (pure)
  src/cd_ring.[ch]          the PSRAM ring itself (SDK)
  src/main.c                M0: clock, PSRAM retune, fill/verify/throughput
  tests/                    host unit tests for the pure modules
psram_cs_probe/             standalone tool that found the PSRAM CS pin
```

Build the firmware:

```
cd rp2350_media_dev && cmake -B build -S . -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```

Run the host tests (one command, plain gcc):

```
rp2350_media_dev/tests/run_tests.sh
```

Currently 3070 + 3548 + 154381 checks, all passing.

### Confirmed on hardware

PSRAM chip select is **GPIO47**, AP Memory APS6404, **8 MiB**. Found with
`psram_cs_probe/`, which drives each of the four XIP_CS1n-capable GPIOs (0, 8,
19, 47 on RP2350B) in turn and issues Read ID (0x9F). Response on GPIO47:
MFID `0x0d`, KGD `0x5d`, EID `0x53 0x33`. The other three pins were silent.
A marker test over the full 8 MiB passed, so the size is real and not an
aliasing artefact. Recorded in `docs/hardware.md`.

### Decisions taken during M0

**I2S word format: two words per frame.** Section 7 of the proposal left this
open. `cd_audio_sector_to_i2s()` emits one 32-bit word per channel, sample in
the top 16 bits and zeros below. Shifted out MSB-first that is exactly the
64 fs layout the PCM5102A wants -- 16 data bits then 16 zero bits per slot --
so the PIO program is a plain 32-bit `out` per channel with no zero-padding
loop and no `x` register burnt on a counter. The packed `(L << 16) | R`
alternative cannot work directly: one word can only fill a 32 fs frame, so
PIO would have to synthesise the padding. Cost is a doubled SRAM ping-pong
and 352.8 kB/s of DMA, which is nothing. This supersedes the "keep this
interface" note in section 4.

**The DAC is a PCM5102A, not a PCM5122.** Identified from the module's pin
header: VCC, GND, SCK, BCK, LRCK, DIN, and no I2C. A PCM5122 is a software-mode
part that must be configured over I2C, so a board with no SDA/SCL cannot be
one; the PCM5102A is hardware-strapped and needs no register setup. This
settles open item 1 of proposal section 11 and removes the I2C fallback from
section 7 -- nothing shares I2C1 with the display after all.

The important consequence is a wiring one: **the module's SCK pin is its
system clock (MCLK) input, not a serial clock, and must be tied to GND** to
select the internal PLL off BCK. Floating, these modules typically output
nothing while looking correctly wired. It is also the only option available:
a 256 fs MCLK is 11.2896 MHz and 152.4 / 11.2896 = 13.4985, so there is no
integer, jitter-free way to synthesise one. Pinout in `docs/hardware.md`.

**Ring depth lives in `cd_ring_math.h`.** `CD_RING_SECTORS` is geometry, so it
sits with the arithmetic where the host tests can use the real value instead
of a duplicated constant.

### Open items carried forward

1. **No LED pin known.** `docs/hardware.md` does not record the core module's
   LED. `boards/rp2350_media_dev.h` therefore defines no
   `PICO_DEFAULT_LED_PIN`, and `main.c` falls back to a UART heartbeat for the
   "blink" half of M0. Add the pin to the board header and the blink turns on
   with no other change.
2. **The hard-coded PSRAM path is not the one the probe exercised.** The probe
   used `PICO_AUTO_DETECT_PSRAM`, which calls
   `gpio_set_function(pin, GPIO_FUNC_XIP_CS1)` explicitly. With
   `PICO_PSRAM_CS_PIN` fixed in the board header and auto-detect off,
   `runtime_init_setup_psram()` only sets `flash_devinfo` and calls
   `psram_reinitialize()`; muxing the CS pad is left to the bootrom via
   `flash_start_xip()`. Expected to work, but it is a different code path and
   the M0 hardware run is what confirms it.
3. **M4 needs no DAC init code.** With the PCM5102A confirmed as
   hardware-strapped, M4 is purely PIO plus DMA plus the SCK-to-GND wiring
   check. Verify LRCK on a scope as section 7 asks; expect 44,097.2 Hz.
4. **152.4 MHz is new.** PSRAM has only been proven at the stock 150 MHz. At
   152.4 MHz `psram_configure_params()` picks divisor 2 (76.2 MHz QSPI) and a
   matching rxdelay. The M0 run re-tests this.
5. **Target 2x, not 4x, for M3.** Section 6 reads as though full-speed USB has
   lots of headroom over CD-DA. It does not: the hard ceiling for FS bulk is
   19 x 64 B x 1000 frames/s = 1.216 MB/s, and real TinyUSB BOT throughput
   usually lands 600-900 kB/s, so 4x (705.6 kB/s) sits inside the noise of
   that limit. The buffer does not need it -- at 2x the net fill rate is 1x,
   so the 46.6 s ring fills in about 47 s of wall time, which is ample
   anti-skip. Treat 4x as a bonus and do not let M3 block on it.

### What a human needs to do next

1. Set both SW5 switches to UART and attach the debug probe. Open the console
   at 115200 baud.
2. Flash `rp2350_media_dev/build/psram_test.uf2` (hold BOOTSEL, copy to the
   RPI-RP2350 drive). The picotool fetched by the build was compiled without
   USB support, so `picotool load` is not available here.
3. Expect a banner reporting `sys clock : 152400 kHz`, `PSRAM : available,
   8192 KiB, runtime CS GPIO47`, `PSRAM retune : ok`, then a pattern test over
   8040 KiB, a `cd_ring` smoke test, and `M0 PASS`.
4. Record the measured write and read kB/s here. Anything near 20-35 MB/s is
   in the expected range for quad PSRAM at 76.2 MHz through the XIP cache.
5. If `PSRAM retune` fails or the pattern test reports mismatches, that is
   open item 2 or 3 above, not a code bug to chase blindly -- say which line
   failed.
