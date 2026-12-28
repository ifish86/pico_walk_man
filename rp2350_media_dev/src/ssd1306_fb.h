/*
 * SSD1306 framebuffer, font and drawing primitives. Pure C -- no SDK
 * dependencies, host-testable.
 *
 * ---------------------------------------------------------------------------
 * Why the framebuffer tracks dirty pages
 * ---------------------------------------------------------------------------
 *
 * The panel is 128x32, so a full frame is 512 bytes. Over I2C at 400 kHz that
 * is 513 bytes x 9 bits / 400000 = 11.5 ms, and the display lives on core 0
 * next to TinyUSB and the ring producer. M6 measured 19% drive duty cycle and
 * refills at 5.6x real time, so an 11.5 ms stall is harmless -- but it is an
 * unbounded-looking block in a loop that has a real job, and it is avoidable.
 *
 * So the framebuffer keeps a second copy of itself: `data` is what should be
 * on screen, `sent` is what the panel was last given. A page is dirty when
 * the two differ. The driver sends at most one page (128 bytes, 2.9 ms) per
 * call. A steady second of playback changes only the elapsed-time digits,
 * which live in two pages: about 6 ms of I2C per second, and a screen that
 * has not changed costs nothing at all.
 *
 * The mask is DERIVED by comparison, not maintained by the write path, and
 * that is the whole point. `ui_render()` clears the framebuffer and redraws
 * it from scratch every time, so a mask updated on each write would mark
 * every inked page dirty on every render -- blanked by the clear, re-inked by
 * the draw -- and the optimisation would do nothing while appearing to work.
 * A derived mask cannot drift from the contents, and it lets the renderer
 * stay stateless.
 *
 * That makes the expensive part of the display a function of what actually
 * moved on screen rather than of the refresh rate, which is the property
 * worth having when the same core is feeding a CD player.
 *
 * ---------------------------------------------------------------------------
 * Memory layout
 * ---------------------------------------------------------------------------
 *
 * Horizontal addressing mode, which is what ssd1306.c configures: the byte at
 * data[page * 128 + x] holds eight vertically stacked pixels, bit b being row
 * page * 8 + b. So pixel (x, y) is bit (y & 7) of data[(y >> 3) * 128 + x].
 */
#ifndef SSD1306_FB_H
#define SSD1306_FB_H

#include <stdbool.h>
#include <stdint.h>

#include "font5x7.h"

#define SSD1306_WIDTH 128
#define SSD1306_HEIGHT 32
#define SSD1306_PAGES (SSD1306_HEIGHT / 8)
#define SSD1306_FB_BYTES (SSD1306_WIDTH * SSD1306_PAGES)

/* The font is shared with the SH1122 panel; these are aliases so existing
 * callers and tests keep working. */
#define SSD1306_GLYPH_W FONT5X7_W
#define SSD1306_GLYPH_H FONT5X7_H
#define SSD1306_ADVANCE FONT5X7_ADVANCE

typedef struct {
    uint8_t data[SSD1306_FB_BYTES]; /* what should be on screen */
    uint8_t sent[SSD1306_FB_BYTES]; /* what the panel was last given */
    uint8_t force; /* bit p: resend page p even if it compares equal */
} ssd1306_fb_t;

/* Blank `data`. Says nothing about what the panel holds. */
void ssd1306_fb_clear(ssd1306_fb_t *fb);

/*
 * Force every page to be resent. The driver calls this after initialising the
 * panel, because a freshly zeroed framebuffer compares equal to its own
 * shadow and would otherwise never send anything at all.
 */
void ssd1306_fb_all_dirty(ssd1306_fb_t *fb);

/* Lowest page that differs from what the panel holds, or -1 if none. */
int ssd1306_fb_next_dirty(const ssd1306_fb_t *fb);

/* Bit per dirty page. For the `screen` command and the tests. */
unsigned ssd1306_fb_dirty_mask(const ssd1306_fb_t *fb);

/* Called by the driver once a page has been sent, which is what makes the
 * shadow match the panel again. */
void ssd1306_fb_page_clean(ssd1306_fb_t *fb, unsigned page);

/* All of these clip to the panel, so negative and oversized arguments are
 * safe rather than undefined: the UI layer computes positions from track
 * numbers and string widths, and a long string should truncate, not corrupt
 * memory. */
void ssd1306_fb_pixel(ssd1306_fb_t *fb, int x, int y, bool on);
void ssd1306_fb_hline(ssd1306_fb_t *fb, int x, int y, int w, bool on);
void ssd1306_fb_vline(ssd1306_fb_t *fb, int x, int y, int h, bool on);
void ssd1306_fb_fill_rect(ssd1306_fb_t *fb, int x, int y, int w, int h, bool on);
/* Outline only, one pixel wide. */
void ssd1306_fb_rect(ssd1306_fb_t *fb, int x, int y, int w, int h, bool on);

/*
 * Text. The font covers ASCII 0x20..0x5F -- space, punctuation, digits and
 * uppercase -- which is the whole of what this UI draws. Lowercase is folded
 * to uppercase; anything else outside the range draws as a space, so an
 * unexpected character leaves a gap rather than reading past the table.
 *
 * `scale` is a whole-pixel multiplier: 1 gives 5x7 glyphs on a 6-pixel pitch,
 * 2 gives 10x14 on a 12-pixel pitch. Scaling is nearest-neighbour, which is
 * blocky but costs no font data; if the big digits read badly on the 0.91"
 * panel the upgrade is a hand-drawn 10x16 digit set, not a better scaler.
 *
 * Returns the x coordinate one pixel past the last glyph CELL drawn, so
 * callers can chain without recomputing widths.
 *
 * Widths and alignment are in whole glyph cells, not ink. '1' has a blank
 * fifth column, so a right-aligned "TRK 11" stops one pixel short of the
 * panel edge while "TRK 18" reaches it. That is deliberate: aligning ink
 * would move the field sideways as the digits changed.
 */
int ssd1306_text_width(const char *s, int scale);
int ssd1306_fb_text(ssd1306_fb_t *fb, int x, int y, const char *s, int scale);

/* Draws `s` so that it ends at x_right (exclusive). */
int ssd1306_fb_text_right(ssd1306_fb_t *fb, int x_right, int y, const char *s, int scale);

/*
 * One row of the framebuffer as '#' and '.', NUL terminated. Used by the host
 * tests to print the rendered screen, and by the `screen` console command to
 * dump it over UART -- which is the only way to check the layout when the
 * panel is not in front of you. Writes nothing if n is 0.
 */
void ssd1306_fb_row_str(const ssd1306_fb_t *fb, int y, char *buf, unsigned n);

#endif
