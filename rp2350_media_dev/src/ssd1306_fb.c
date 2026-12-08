#include "ssd1306_fb.h"

#include <string.h>

/*
 * 5x7 font, ASCII 0x20..0x5F. Column major, one byte per column, bit 0 the
 * top row. The contiguous range is deliberate: the index is c - 0x20 with no
 * lookup table and no gaps to get wrong.
 */
#define FONT_FIRST 0x20
#define FONT_LAST 0x5F

static const uint8_t font5x7[FONT_LAST - FONT_FIRST + 1][SSD1306_GLYPH_W] = {
    {0x00, 0x00, 0x00, 0x00, 0x00}, /* space */
    {0x00, 0x00, 0x5F, 0x00, 0x00}, /* ! */
    {0x00, 0x07, 0x00, 0x07, 0x00}, /* " */
    {0x14, 0x7F, 0x14, 0x7F, 0x14}, /* # */
    {0x24, 0x2A, 0x7F, 0x2A, 0x12}, /* $ */
    {0x23, 0x13, 0x08, 0x64, 0x62}, /* % */
    {0x36, 0x49, 0x55, 0x22, 0x50}, /* & */
    {0x00, 0x05, 0x03, 0x00, 0x00}, /* ' */
    {0x00, 0x1C, 0x22, 0x41, 0x00}, /* ( */
    {0x00, 0x41, 0x22, 0x1C, 0x00}, /* ) */
    {0x14, 0x08, 0x3E, 0x08, 0x14}, /* * */
    {0x08, 0x08, 0x3E, 0x08, 0x08}, /* + */
    {0x00, 0x50, 0x30, 0x00, 0x00}, /* , */
    {0x08, 0x08, 0x08, 0x08, 0x08}, /* - */
    {0x00, 0x60, 0x60, 0x00, 0x00}, /* . */
    {0x20, 0x10, 0x08, 0x04, 0x02}, /* / */
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, /* 0 */
    {0x00, 0x42, 0x7F, 0x40, 0x00}, /* 1 */
    {0x42, 0x61, 0x51, 0x49, 0x46}, /* 2 */
    {0x21, 0x41, 0x45, 0x4B, 0x31}, /* 3 */
    {0x18, 0x14, 0x12, 0x7F, 0x10}, /* 4 */
    {0x27, 0x45, 0x45, 0x45, 0x39}, /* 5 */
    {0x3C, 0x4A, 0x49, 0x49, 0x30}, /* 6 */
    {0x01, 0x71, 0x09, 0x05, 0x03}, /* 7 */
    {0x36, 0x49, 0x49, 0x49, 0x36}, /* 8 */
    {0x06, 0x49, 0x49, 0x29, 0x1E}, /* 9 */
    {0x00, 0x36, 0x36, 0x00, 0x00}, /* : */
    {0x00, 0x56, 0x36, 0x00, 0x00}, /* ; */
    {0x08, 0x14, 0x22, 0x41, 0x00}, /* < */
    {0x14, 0x14, 0x14, 0x14, 0x14}, /* = */
    {0x00, 0x41, 0x22, 0x14, 0x08}, /* > */
    {0x02, 0x01, 0x51, 0x09, 0x06}, /* ? */
    {0x32, 0x49, 0x79, 0x41, 0x3E}, /* @ */
    {0x7E, 0x11, 0x11, 0x11, 0x7E}, /* A */
    {0x7F, 0x49, 0x49, 0x49, 0x36}, /* B */
    {0x3E, 0x41, 0x41, 0x41, 0x22}, /* C */
    {0x7F, 0x41, 0x41, 0x22, 0x1C}, /* D */
    {0x7F, 0x49, 0x49, 0x49, 0x41}, /* E */
    {0x7F, 0x09, 0x09, 0x09, 0x01}, /* F */
    {0x3E, 0x41, 0x49, 0x49, 0x7A}, /* G */
    {0x7F, 0x08, 0x08, 0x08, 0x7F}, /* H */
    {0x00, 0x41, 0x7F, 0x41, 0x00}, /* I */
    {0x20, 0x40, 0x41, 0x3F, 0x01}, /* J */
    {0x7F, 0x08, 0x14, 0x22, 0x41}, /* K */
    {0x7F, 0x40, 0x40, 0x40, 0x40}, /* L */
    {0x7F, 0x02, 0x0C, 0x02, 0x7F}, /* M */
    {0x7F, 0x04, 0x08, 0x10, 0x7F}, /* N */
    {0x3E, 0x41, 0x41, 0x41, 0x3E}, /* O */
    {0x7F, 0x09, 0x09, 0x09, 0x06}, /* P */
    {0x3E, 0x41, 0x51, 0x21, 0x5E}, /* Q */
    {0x7F, 0x09, 0x19, 0x29, 0x46}, /* R */
    {0x46, 0x49, 0x49, 0x49, 0x31}, /* S */
    {0x01, 0x01, 0x7F, 0x01, 0x01}, /* T */
    {0x3F, 0x40, 0x40, 0x40, 0x3F}, /* U */
    {0x1F, 0x20, 0x40, 0x20, 0x1F}, /* V */
    {0x7F, 0x20, 0x18, 0x20, 0x7F}, /* W */
    {0x63, 0x14, 0x08, 0x14, 0x63}, /* X */
    {0x07, 0x08, 0x70, 0x08, 0x07}, /* Y */
    {0x61, 0x51, 0x49, 0x45, 0x43}, /* Z */
    {0x00, 0x7F, 0x41, 0x41, 0x00}, /* [ */
    {0x02, 0x04, 0x08, 0x10, 0x20}, /* \ */
    {0x00, 0x41, 0x41, 0x7F, 0x00}, /* ] */
    {0x04, 0x02, 0x01, 0x02, 0x04}, /* ^ */
    {0x40, 0x40, 0x40, 0x40, 0x40}, /* _ */
};

/* --- dirty tracking ----------------------------------------------------- */

void ssd1306_fb_clear(ssd1306_fb_t *fb) {
    memset(fb->data, 0, sizeof(fb->data));
}

void ssd1306_fb_all_dirty(ssd1306_fb_t *fb) {
    fb->force = (uint8_t)((1u << SSD1306_PAGES) - 1u);
}

static bool page_dirty(const ssd1306_fb_t *fb, unsigned page) {
    if (fb->force & (1u << page)) {
        return true;
    }
    const uint8_t *off = &fb->data[page * SSD1306_WIDTH];
    const uint8_t *on = &fb->sent[page * SSD1306_WIDTH];
    return memcmp(off, on, SSD1306_WIDTH) != 0;
}

int ssd1306_fb_next_dirty(const ssd1306_fb_t *fb) {
    for (unsigned page = 0; page < SSD1306_PAGES; page++) {
        if (page_dirty(fb, page)) {
            return (int)page;
        }
    }
    return -1;
}

unsigned ssd1306_fb_dirty_mask(const ssd1306_fb_t *fb) {
    unsigned mask = 0;
    for (unsigned page = 0; page < SSD1306_PAGES; page++) {
        if (page_dirty(fb, page)) {
            mask |= 1u << page;
        }
    }
    return mask;
}

void ssd1306_fb_page_clean(ssd1306_fb_t *fb, unsigned page) {
    if (page >= SSD1306_PAGES) {
        return;
    }
    memcpy(&fb->sent[page * SSD1306_WIDTH], &fb->data[page * SSD1306_WIDTH], SSD1306_WIDTH);
    fb->force &= (uint8_t)~(1u << page);
}

/* --- primitives --------------------------------------------------------- */

void ssd1306_fb_pixel(ssd1306_fb_t *fb, int x, int y, bool on) {
    if (x < 0 || x >= SSD1306_WIDTH || y < 0 || y >= SSD1306_HEIGHT) {
        return;
    }
    uint8_t *p = &fb->data[((unsigned)y >> 3) * SSD1306_WIDTH + (unsigned)x];
    uint8_t bit = (uint8_t)(1u << ((unsigned)y & 7u));
    if (on) {
        *p |= bit;
    } else {
        *p &= (uint8_t)~bit;
    }
}

void ssd1306_fb_hline(ssd1306_fb_t *fb, int x, int y, int w, bool on) {
    for (int i = 0; i < w; i++) {
        ssd1306_fb_pixel(fb, x + i, y, on);
    }
}

void ssd1306_fb_vline(ssd1306_fb_t *fb, int x, int y, int h, bool on) {
    for (int i = 0; i < h; i++) {
        ssd1306_fb_pixel(fb, x, y + i, on);
    }
}

void ssd1306_fb_fill_rect(ssd1306_fb_t *fb, int x, int y, int w, int h, bool on) {
    for (int j = 0; j < h; j++) {
        ssd1306_fb_hline(fb, x, y + j, w, on);
    }
}

void ssd1306_fb_rect(ssd1306_fb_t *fb, int x, int y, int w, int h, bool on) {
    if (w <= 0 || h <= 0) {
        return;
    }
    ssd1306_fb_hline(fb, x, y, w, on);
    ssd1306_fb_hline(fb, x, y + h - 1, w, on);
    ssd1306_fb_vline(fb, x, y, h, on);
    ssd1306_fb_vline(fb, x + w - 1, y, h, on);
}

/* --- text --------------------------------------------------------------- */

/* Index into font5x7, or -1 for "draw nothing". */
static int glyph_index(char c) {
    unsigned char u = (unsigned char)c;
    if (u >= 'a' && u <= 'z') {
        u = (unsigned char)(u - 32); /* fold to uppercase */
    }
    if (u < FONT_FIRST || u > FONT_LAST) {
        return -1;
    }
    return (int)(u - FONT_FIRST);
}

int ssd1306_text_width(const char *s, int scale) {
    if (s == NULL || scale < 1) {
        return 0;
    }
    int n = (int)strlen(s);
    if (n == 0) {
        return 0;
    }
    /* n glyphs on an ADVANCE pitch, less the trailing inter-glyph gap: the
     * width of the ink, which is what right-alignment wants. */
    return (n * SSD1306_ADVANCE - 1) * scale;
}

static void draw_glyph(ssd1306_fb_t *fb, int x, int y, int gi, int scale) {
    for (int col = 0; col < SSD1306_GLYPH_W; col++) {
        uint8_t bits = font5x7[gi][col];
        for (int row = 0; row < SSD1306_GLYPH_H; row++) {
            if (!(bits & (1u << row))) {
                continue;
            }
            /* Nearest-neighbour: one font pixel becomes a scale x scale
             * block. */
            for (int dy = 0; dy < scale; dy++) {
                for (int dx = 0; dx < scale; dx++) {
                    ssd1306_fb_pixel(fb, x + col * scale + dx,
                                     y + row * scale + dy, true);
                }
            }
        }
    }
}

int ssd1306_fb_text(ssd1306_fb_t *fb, int x, int y, const char *s, int scale) {
    if (s == NULL || scale < 1) {
        return x;
    }
    for (; *s != '\0'; s++) {
        int gi = glyph_index(*s);
        if (gi >= 0) {
            draw_glyph(fb, x, y, gi, scale);
        }
        x += SSD1306_ADVANCE * scale;
    }
    return x;
}

int ssd1306_fb_text_right(ssd1306_fb_t *fb, int x_right, int y, const char *s,
                          int scale) {
    return ssd1306_fb_text(fb, x_right - ssd1306_text_width(s, scale), y, s, scale);
}

/* --- dump --------------------------------------------------------------- */

void ssd1306_fb_row_str(const ssd1306_fb_t *fb, int y, char *buf, unsigned n) {
    if (buf == NULL || n == 0) {
        return;
    }
    unsigned w = (n - 1 < SSD1306_WIDTH) ? n - 1 : SSD1306_WIDTH;
    for (unsigned x = 0; x < w; x++) {
        bool on = false;
        if (y >= 0 && y < SSD1306_HEIGHT) {
            unsigned page = (unsigned)y >> 3;
            on = (fb->data[page * SSD1306_WIDTH + x] >> ((unsigned)y & 7u)) & 1u;
        }
        buf[x] = on ? '#' : '.';
    }
    buf[w] = '\0';
}
