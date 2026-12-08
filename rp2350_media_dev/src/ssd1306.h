/*
 * SSD1306 128x32 OLED on I2C1 (docs/project_proposal.md section 3: connector
 * J9, SDA GPIO2, SCL GPIO3; pull-ups come from the display module).
 *
 * This is the hardware half; the framebuffer, font and layout are pure and
 * live in ssd1306_fb.c and ui.c.
 *
 * ---------------------------------------------------------------------------
 * The display is optional, and that is a requirement, not a nicety
 * ---------------------------------------------------------------------------
 *
 * J9 is a header. The panel can be absent, miswired, or pulled off by a
 * Dupont lead mid-playback, and none of that may take down a CD player that
 * is holding 23 seconds of audio and feeding a DAC from the other core. So:
 *
 * - every transfer has a timeout, because without a module fitted there are
 *   no bus pull-ups at all and a floating or shorted bus must not block;
 * - consecutive failures disable the display and say so once, rather than
 *   spending milliseconds per frame failing forever;
 * - ssd1306_init() returning false is a normal outcome. The firmware prints
 *   what it found and carries on.
 */
#ifndef SSD1306_DRIVER_H
#define SSD1306_DRIVER_H

#include <stdbool.h>
#include <stdint.h>

#include "ssd1306_fb.h"

/* The two addresses an SSD1306 module can be strapped to. Both are probed:
 * docs/project_proposal.md open item 1 asks whether the M1 OLED footprint is
 * populated as well as J9, and they share I2C1 -- so reporting every address
 * that answers is how that question gets settled. */
#define SSD1306_ADDR_PRIMARY 0x3C
#define SSD1306_ADDR_SECONDARY 0x3D

/*
 * Bring up I2C1 and the panel. Call after the system clock is final, since
 * the I2C divisor is derived from it. Returns false when no panel answered,
 * in which case every other function here is a no-op.
 */
bool ssd1306_init(void);

/* The address in use, or 0 when there is no panel. */
uint8_t ssd1306_address(void);

/* Bitmask of addresses that answered the probe: bit 0 for 0x3C, bit 1 for
 * 0x3D. Two bits set means two displays on one bus. */
unsigned ssd1306_probed(void);

/*
 * Send at most one dirty page, so the caller blocks for about 2.9 ms rather
 * than the 11.5 ms a whole 128x32 frame costs at 400 kHz. Returns true if a
 * page was sent, so a caller that wants a whole frame out can spin on it.
 */
bool ssd1306_task(ssd1306_fb_t *fb);

/* Push every dirty page now, blocking. For the banner and the `screen`
 * command, where a torn frame would be worse than a few ms of stall. */
void ssd1306_flush(ssd1306_fb_t *fb);

/* Failed transfers since init, and whether the panel has been given up on. */
uint32_t ssd1306_errors(void);
bool ssd1306_present(void);

#endif
