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

## Still unrecorded

- The core module's LED pin. Until it is known,
  `boards/rp2350_media_dev.h` defines no `PICO_DEFAULT_LED_PIN` and the M0
  firmware uses a UART heartbeat instead of a blink.
