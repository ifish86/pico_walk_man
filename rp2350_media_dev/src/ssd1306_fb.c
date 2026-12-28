#include "ssd1306_fb.h"

#include "font5x7.h"

#include <string.h>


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

int ssd1306_text_width(const char *s, int scale) {
    return font5x7_text_width(s, scale);
}

static void draw_glyph(ssd1306_fb_t *fb, int x, int y, const uint8_t *g,
                       int scale) {
    for (int col = 0; col < SSD1306_GLYPH_W; col++) {
        uint8_t bits = g[col];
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
        const uint8_t *g = font5x7_glyph(*s);
        if (g != NULL) {
            draw_glyph(fb, x, y, g, scale);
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
