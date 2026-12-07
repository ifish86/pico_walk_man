# Hardware notes

Measured and confirmed facts about the board and the modules attached to it.
These are mirrored in `rp2350_media_dev/boards/rp2350_media_dev.h`, which is
the single source of truth for firmware; keep the two in step.

```c
#define PICO_PSRAM_CS_PIN 47
#define PICO_PSRAM_SIZE_BYTES (8 * 1024 * 1024)
#define PICO_USB_MUX 39
```

## PSRAM

AP Memory APS6404, 8 MiB, on QMI CS1 = **GPIO47**, mapped at 0x11000000.

Confirmed on hardware with `psram_cs_probe/`, which drives each of the four
XIP_CS1n-capable GPIOs (0, 8, 19, 47 on RP2350B) in turn and issues Read ID
(0x9F). GPIO47 answered with MFID `0x0d`, KGD `0x5d`, EID `0x53 0x33`; the
other three were silent. A marker test over the full 8 MiB passed.

Never configure GPIO47 for anything else. Never use J4 pin 26.

## I2S DAC: PCM5102A module

Hardware-controlled, **no I2C**. FLT, DEMP, XSMT and FMT are strapped on the
module, so there is no register setup to write.

| Module pin | Meaning | Connect to |
|---|---|---|
| VCC | 3.3 V supply | 3V3 |
| GND | ground | GND (J3 pin 12 or 13) |
| DIN | serial data in | **GPIO9** (J3 pin 11) |
| BCK | bit clock | **GPIO10** (J3 pin 14) |
| LRCK | word / frame clock | **GPIO11** (J3 pin 15) |
| SCK | **system clock (MCLK) input** | **GND** -- see below |

**SCK is not a serial clock.** It is the master clock input, and it must be
tied to GND. That selects the PCM5102A's internal PLL, which derives the
system clock from BCK, and it is what makes the 3-wire arrangement work.
Left floating the module typically outputs nothing or something unstable,
with everything else apparently wired correctly. Check continuity first:
some modules already ground SCK through a solder bridge or 0 ohm link on the
back, in which case leave it alone. SCK must be low at power-up.

Grounding SCK is also the only option open to us: a 256 fs MCLK is
11.2896 MHz, and 152.4 MHz / 11.2896 MHz = 13.4985, so there is no
jitter-free integer way to synthesise one from the system clock.

Consequences for firmware:

- BCK and LRCK must run continuously, outputting silence when there is
  nothing to play. If they stop, the PLL loses lock and has to resync, which
  causes pops and dropouts at track starts.
- BCK must be clean, which is why the system clock is chosen so that the PIO
  divider is an integer (see project_proposal.md section 7).
- LRCK must stay BCK + 1 so the PIO program can side-set both from a
  contiguous 2-bit side-set base.
- Nothing goes on I2C1 but the display, so there is no address clash.

## USB-A VBUS: insufficient as designed. Bodged.

**Measured: the test drive draws over 1 A at spin-up.** As designed, the
USB-A VBUS rail reaches the socket through a BAT20J Schottky with no current
limit, and the drive would not spin up.

A Schottky's forward drop grows with current, so at an amp or more the USB-A
rail sags well below the 4.4 V a port is required to provide. That alone is a
sufficient explanation for a drive that spins down and retries instead of
starting -- no firmware fault involved.

**Bodge in place:** a wire from the 3 A USB-C input's 5 V directly to USB-A
5 V, bypassing the Schottky. The drive now spins up.

Consequences of the bodge, which are worth keeping in mind:

- The USB-A rail now sits at roughly 5 V instead of about 4.6 V. Good.
- **The Schottky's reverse-current protection is gone**: the USB-C input rail
  and the USB-A VBUS rail are now tied together directly.
- **There is still no current limit, and now no series element either.** A
  short on the USB-A socket is a short straight across a 3 A supply, with
  nothing in between. Treat the USB-A connector as unprotected.
- The USB-C source now carries the drive's inrush on top of the whole board.
  A 3 A supply covers it, but a weaker one will brown out the RP2350 during
  spin-up rather than merely failing to start the drive.
- Extra bulk capacitance near the USB-A connector would soften the inrush, if
  this becomes a board revision rather than a bodge.

Note on the USB descriptor: the drive declares `bMaxPower = 1`, i.e. **2 mA**.
That field is in 2 mA units in a `uint8_t`, so 510 mA is the most any USB 2.0
device can declare -- a drive needing an amp physically cannot state its real
requirement there. The declared figure is advisory at best and in this case
is pure fiction. Do not use it to size a rail.

## Still unrecorded

- The core module's LED pin. Until it is known,
  `boards/rp2350_media_dev.h` defines no `PICO_DEFAULT_LED_PIN` and the M0
  firmware uses a UART heartbeat instead of a blink.
