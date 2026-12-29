/*
 * Shared board bring-up: the system clock and the PSRAM retune that must
 * follow it. Used by every milestone firmware so the sequence cannot drift
 * between them.
 */
#ifndef BOARD_INIT_H
#define BOARD_INIT_H

#include <stdbool.h>
#include <stdint.h>

/* Brings in the board header, and with it PICO_MEDIA_I2S_MODE. Needed
 * explicitly because i2s.c includes this header before pico/stdlib.h, and an
 * undefined macro in the #if below would silently evaluate to 0 -- which is
 * also MEDIA_I2S_MASTER_INTERNAL, so the wrong clock tree would be chosen
 * with no diagnostic. The guard makes that impossible instead of unlikely. */
#include "pico.h"

#ifndef PICO_MEDIA_I2S_MODE
#error "PICO_MEDIA_I2S_MODE is not defined -- is the board header reaching this translation unit?"
#endif

/*
 * The system clock, which depends on the I2S clocking mode because in master
 * mode the audio rate is divided down from it. See the mode comment in
 * boards/rp2350_media_dev.h.
 */
#if PICO_MEDIA_I2S_MODE == MEDIA_I2S_MASTER_EXTERNAL

/* 152.4096 MHz: VCO 1219.2768 MHz (22.5792 MHz x 54), post dividers 4 and 2.
 *
 * With an audio-family crystal on XIN, an integer PIO divider of 27 gives
 * fs = 152,409,600 / (27 x 128) = 44,100.000 Hz EXACTLY. The 63 ppm of mode 0
 * is entirely the gap between 152.4 and 152.4096 MHz, and 152.4096 is not
 * reachable from a 12 MHz crystal by any legal FBDIV/POSTDIV combination.
 *
 * Two things to know before fitting this crystal:
 *  - Set XOSC_HZ (in Hz) for the build, not XOSC_KHZ: 22.5792 MHz is not an
 *    integer number of kHz, so the SDK leaves XOSC_KHZ undefined on purpose.
 *  - pll_usb references the same crystal, and 48 MHz is not exactly reachable
 *    from 22.5792 MHz. The closest is 47.9808 MHz (FBDIV 34, post 4 and 4),
 *    400 ppm low. Full-speed USB allows 2500 ppm, so it should enumerate --
 *    but this is a USB host, so prove it on the bench before a board spin. */
#define MEDIA_SYS_CLOCK_VCO_HZ   (1219276800u)
#define MEDIA_SYS_CLOCK_POSTDIV1 4
#define MEDIA_SYS_CLOCK_POSTDIV2 2

#else

/* 152.4 MHz: VCO 1524 MHz (12 MHz x 127), post dividers 5 and 2.
 * Chosen so that an integer PIO divider of 27, at 2 cycles per BCLK, gives
 * BCLK 2.8222 MHz and fs 44,097.2 Hz (-63 ppm of 44.1 kHz). An integer
 * divider keeps BCLK free of fractional-divider jitter, which matters because
 * the PCM5102A recovers its clocks from BCK with no MCLK (its SCK pin is tied
 * to GND, selecting the internal PLL).
 * See docs/project_proposal.md section 7.
 *
 * In MEDIA_I2S_SLAVE mode nothing about the audio rate depends on this number
 * -- the codec's own crystal sets fs -- so it is kept only because every
 * other timing decision on the board was measured at it. It is free to move. */
#define MEDIA_SYS_CLOCK_VCO_HZ   (1524 * 1000000u)
#define MEDIA_SYS_CLOCK_POSTDIV1 5
#define MEDIA_SYS_CLOCK_POSTDIV2 2

#endif

#define MEDIA_SYS_CLOCK_HZ \
    (MEDIA_SYS_CLOCK_VCO_HZ / (MEDIA_SYS_CLOCK_POSTDIV1 * MEDIA_SYS_CLOCK_POSTDIV2))

/*
 * Raise the system clock to MEDIA_SYS_CLOCK_HZ and retune the PSRAM timing
 * for it. Returns true if PSRAM came back up.
 *
 * Call this first in main(), before stdio_init_all() -- the UART divisors come
 * from clk_peri, which set_sys_clock_pll() also reconfigures -- and before
 * launching core 1, because psram_reinitialize() goes through
 * flash_start_xip() and no flash or PSRAM access may be in flight.
 *
 * clk_usb comes from pll_usb and is untouched, so USB host operation is
 * unaffected by the clk_sys change.
 */
bool media_init_clock_and_psram(void);

/*
 * Bring the console up at whatever clock the SDK runtime left us at.
 *
 * Call this BEFORE media_init_clock_and_psram(), so the firmware can say it
 * is alive before touching the PLL or the PSRAM. Without it, a hang or fault
 * in either is completely silent, and silence is indistinguishable from "not
 * flashed", "wrong UART" or "SW5 is not set to UART" -- which wastes a lot of
 * time on hardware that cannot be single-stepped.
 */
void media_stdio_early(void);

/*
 * Recompute the UART divisor after the system clock has changed.
 *
 * set_sys_clock_pll() reconfigures clk_peri, which is what clocks the UART,
 * so a console brought up by media_stdio_early() is at the wrong baud rate
 * afterwards and prints garbage. Call this once, straight after
 * media_init_clock_and_psram().
 */
void media_stdio_resync(void);

/*
 * Decode POWMAN_CHIP_RESET into a short human-readable cause for the boot
 * banner, e.g. "power-on" or "BROWN-OUT".
 *
 * Worth printing on every target. An unexplained reset has looked like a
 * firmware hang since M2 -- it reappeared in M5, reproducibly, during the
 * drive's first spin-up, which is the moment of peak current draw. A
 * brown-out and a hard fault are indistinguishable from the console
 * otherwise, and they have completely different fixes: one is the power
 * supply, the other is the code.
 *
 * `raw` receives the register value, for the cases this does not name.
 */
const char *media_reset_cause(uint32_t *raw);

#endif
