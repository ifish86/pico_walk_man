/* Framebuffer, font and dirty-page tracking. */
#include <string.h>

#include "ssd1306_fb.h"
#include "test_util.h"

/* Count set pixels, so a drawing primitive can be checked by area as well as
 * by sampling corners. */
static int ink(const ssd1306_fb_t *fb) {
    int n = 0;
    for (int i = 0; i < SSD1306_FB_BYTES; i++) {
        for (int b = 0; b < 8; b++) {
            if (fb->data[i] & (1u << b)) {
                n++;
            }
        }
    }
    return n;
}

static bool px(const ssd1306_fb_t *fb, int x, int y) {
    if (x < 0 || x >= SSD1306_WIDTH || y < 0 || y >= SSD1306_HEIGHT) {
        return false;
    }
    return (fb->data[(y >> 3) * SSD1306_WIDTH + x] >> (y & 7)) & 1u;
}

static void test_layout_is_page_major(void) {
    ssd1306_fb_t fb;
    memset(&fb, 0, sizeof(fb));

    /* The bit/byte mapping is the one thing that, if wrong, produces a
     * display that looks plausible but is sliced into eight-row bands. Pin
     * it down explicitly rather than only through the drawing code. */
    ssd1306_fb_pixel(&fb, 0, 0, true);
    CHECK_EQ(fb.data[0], 0x01);
    ssd1306_fb_pixel(&fb, 0, 7, true);
    CHECK_EQ(fb.data[0], 0x81);
    ssd1306_fb_pixel(&fb, 0, 8, true);
    CHECK_EQ(fb.data[SSD1306_WIDTH], 0x01);
    ssd1306_fb_pixel(&fb, 127, 31, true);
    CHECK_EQ(fb.data[3 * SSD1306_WIDTH + 127], 0x80);
    CHECK_EQ(ink(&fb), 4);

    /* And clearing a pixel leaves its neighbours in the same byte alone. */
    ssd1306_fb_pixel(&fb, 0, 0, false);
    CHECK_EQ(fb.data[0], 0x80);
}

static void test_clipping(void) {
    ssd1306_fb_t fb;
    memset(&fb, 0, sizeof(fb));

    /* Every primitive clips: the UI computes positions from string widths and
     * track numbers, so an overlong field must truncate at the panel edge
     * rather than write past the buffer. */
    ssd1306_fb_pixel(&fb, -1, 0, true);
    ssd1306_fb_pixel(&fb, 0, -1, true);
    ssd1306_fb_pixel(&fb, SSD1306_WIDTH, 0, true);
    ssd1306_fb_pixel(&fb, 0, SSD1306_HEIGHT, true);
    ssd1306_fb_pixel(&fb, 1000000, 1000000, true);
    ssd1306_fb_pixel(&fb, -1000000, -1000000, true);
    CHECK_EQ(ink(&fb), 0);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0u);

    /* A line that starts off-panel keeps the part that is on it. */
    ssd1306_fb_hline(&fb, -10, 4, 20, true);
    CHECK_EQ(ink(&fb), 10);
    CHECK(px(&fb, 0, 4));
    CHECK(px(&fb, 9, 4));
    CHECK(!px(&fb, 10, 4));

    memset(&fb, 0, sizeof(fb));
    ssd1306_fb_hline(&fb, 120, 4, 20, true);
    CHECK_EQ(ink(&fb), 8);

    /* A rectangle wider than the panel. */
    memset(&fb, 0, sizeof(fb));
    ssd1306_fb_fill_rect(&fb, -5, -5, 200, 200, true);
    CHECK_EQ(ink(&fb), SSD1306_WIDTH * SSD1306_HEIGHT);
}

static void test_rect_is_an_outline(void) {
    ssd1306_fb_t fb;
    memset(&fb, 0, sizeof(fb));

    ssd1306_fb_rect(&fb, 2, 2, 10, 6, true);
    /* 2 * 10 + 2 * 6 - 4 corners counted twice = 28. */
    CHECK_EQ(ink(&fb), 28);
    CHECK(px(&fb, 2, 2));
    CHECK(px(&fb, 11, 7));
    CHECK(!px(&fb, 3, 3)); /* hollow */

    /* Degenerate sizes draw nothing rather than one stray line. */
    memset(&fb, 0, sizeof(fb));
    ssd1306_fb_rect(&fb, 2, 2, 0, 6, true);
    ssd1306_fb_rect(&fb, 2, 2, 10, 0, true);
    ssd1306_fb_rect(&fb, 2, 2, -4, -4, true);
    CHECK_EQ(ink(&fb), 0);
}

static void test_dirty_is_derived_from_a_shadow(void) {
    ssd1306_fb_t fb;
    memset(&fb, 0, sizeof(fb));

    /* A zeroed framebuffer matches its own shadow, so nothing is pending. */
    CHECK_EQ(ssd1306_fb_next_dirty(&fb), -1);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0u);

    /* Which is why the driver must force a full send after initialising the
     * panel: the panel is blank and the framebuffer is blank, but the driver
     * has no way to know that without being told. */
    ssd1306_fb_all_dirty(&fb);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0x0Fu);
    for (unsigned p = 0; p < SSD1306_PAGES; p++) {
        ssd1306_fb_page_clean(&fb, p);
    }
    CHECK_EQ(ssd1306_fb_next_dirty(&fb), -1);

    /* A write that changes nothing marks nothing. */
    ssd1306_fb_pixel(&fb, 0, 0, false);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0u);

    ssd1306_fb_pixel(&fb, 0, 0, true);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0x01u);
    /* Only the touched page. */
    ssd1306_fb_pixel(&fb, 5, 20, true);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0x05u);

    /* next_dirty is the lowest, and cleaning advances it. */
    CHECK_EQ(ssd1306_fb_next_dirty(&fb), 0);
    ssd1306_fb_page_clean(&fb, 0);
    CHECK_EQ(ssd1306_fb_next_dirty(&fb), 2);
    ssd1306_fb_page_clean(&fb, 2);
    CHECK_EQ(ssd1306_fb_next_dirty(&fb), -1);

    /* Undoing a change makes the page clean again without the driver doing
     * anything, because the mask is a comparison and not a latch. That is the
     * property that lets ui_render() clear and redraw from scratch. */
    ssd1306_fb_pixel(&fb, 0, 0, false);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0x01u);
    ssd1306_fb_pixel(&fb, 0, 0, true);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0x00u);

    /* A clear-then-redraw of identical content is free. */
    ssd1306_fb_text(&fb, 0, 0, "PLAYING", 1);
    for (unsigned p = 0; p < SSD1306_PAGES; p++) {
        ssd1306_fb_page_clean(&fb, p);
    }
    ssd1306_fb_clear(&fb);
    ssd1306_fb_pixel(&fb, 0, 0, true);
    ssd1306_fb_pixel(&fb, 5, 20, true);
    ssd1306_fb_text(&fb, 0, 0, "PLAYING", 1);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0u);

    /* Out-of-range page numbers are ignored, not folded onto a real page. */
    ssd1306_fb_all_dirty(&fb);
    ssd1306_fb_page_clean(&fb, 99);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0x0Fu);

    /* And a forced page stays dirty even though the contents match. */
    memset(&fb, 0, sizeof(fb));
    fb.force = 0x04;
    CHECK_EQ(ssd1306_fb_next_dirty(&fb), 2);
    ssd1306_fb_page_clean(&fb, 2);
    CHECK_EQ(ssd1306_fb_next_dirty(&fb), -1);
}

static void test_text_metrics(void) {
    CHECK_EQ(ssd1306_text_width("", 1), 0);
    CHECK_EQ(ssd1306_text_width(NULL, 1), 0);
    /* One glyph is 5 wide: the inter-glyph gap is not part of the ink, which
     * is what right-alignment needs. */
    CHECK_EQ(ssd1306_text_width("A", 1), 5);
    CHECK_EQ(ssd1306_text_width("AB", 1), 11);
    CHECK_EQ(ssd1306_text_width("01:24", 1), 29);
    CHECK_EQ(ssd1306_text_width("01:24", 2), 58);
    /* 21 glyphs is the most that fits across the panel at scale 1. */
    CHECK_EQ(ssd1306_text_width("123456789012345678901", 1), 125);
    CHECK(ssd1306_text_width("1234567890123456789012", 1) > SSD1306_WIDTH);
    CHECK_EQ(ssd1306_text_width("A", 0), 0); /* a bad scale draws nothing */
}

static void test_text_rendering(void) {
    ssd1306_fb_t fb;
    memset(&fb, 0, sizeof(fb));

    /* 'I' is 0x00 0x41 0x7F 0x41 0x00: a 7-tall stem with serifs. Checking
     * one real glyph bit for bit catches a transposed font table, which is
     * otherwise only visible as unreadable text on hardware. */
    ssd1306_fb_text(&fb, 0, 0, "I", 1);
    CHECK_EQ(fb.data[0], 0x00);
    CHECK_EQ(fb.data[1], 0x41);
    CHECK_EQ(fb.data[2], 0x7F);
    CHECK_EQ(fb.data[3], 0x41);
    CHECK_EQ(fb.data[4], 0x00);

    /* Advance is 6 px, so the next glyph starts at column 6. */
    memset(&fb, 0, sizeof(fb));
    CHECK_EQ(ssd1306_fb_text(&fb, 0, 0, "II", 1), 12);
    CHECK_EQ(fb.data[8], 0x7F);

    /* Lowercase folds to uppercase, so both render identically. */
    ssd1306_fb_t lower, upper;
    memset(&lower, 0, sizeof(lower));
    memset(&upper, 0, sizeof(upper));
    ssd1306_fb_text(&lower, 0, 0, "playing", 1);
    ssd1306_fb_text(&upper, 0, 0, "PLAYING", 1);
    CHECK_EQ(memcmp(lower.data, upper.data, SSD1306_FB_BYTES), 0);
    CHECK(ink(&upper) > 0);

    /* Out-of-range characters leave a gap and still advance, so a stray byte
     * cannot shift the rest of the line or read past the font table. */
    ssd1306_fb_t weird;
    memset(&weird, 0, sizeof(weird));
    CHECK_EQ(ssd1306_fb_text(&weird, 0, 0, "\x01~\x7f", 1), 18);
    CHECK_EQ(ink(&weird), 0);

    /* Scale 2 puts four pixels where there was one. */
    ssd1306_fb_t one, two;
    memset(&one, 0, sizeof(one));
    memset(&two, 0, sizeof(two));
    ssd1306_fb_text(&one, 0, 0, "8", 1);
    ssd1306_fb_text(&two, 0, 0, "8", 2);
    CHECK_EQ(ink(&two), 4 * ink(&one));

    /* NULL is a no-op, not a crash: the drive field is a pointer that is
     * allowed to be absent. */
    memset(&fb, 0, sizeof(fb));
    CHECK_EQ(ssd1306_fb_text(&fb, 7, 0, NULL, 1), 7);
    CHECK_EQ(ink(&fb), 0);
}

static void test_right_alignment(void) {
    ssd1306_fb_t fb;
    memset(&fb, 0, sizeof(fb));

    /* Alignment is by glyph CELL, not by ink. '1' has a blank fifth column,
     * so its ink stops one short of the cell edge -- and that is the correct
     * behaviour: aligning ink instead would make "TRK 11" and "TRK 18" sit at
     * different x positions and jitter as the track changed. '8' fills its
     * fifth column, so it is the glyph to use to check the cell edge. */
    ssd1306_fb_text_right(&fb, SSD1306_WIDTH, 0, "TRK 18", 1);
    int rightmost = -1;
    for (int x = 0; x < SSD1306_WIDTH; x++) {
        for (int y = 0; y < 8; y++) {
            if (px(&fb, x, y)) {
                rightmost = x;
            }
        }
    }
    CHECK_EQ(rightmost, SSD1306_WIDTH - 1);

    /* The property that matters: equal-length strings land on the same cell
     * grid whatever their glyphs. */
    ssd1306_fb_t a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    CHECK_EQ(ssd1306_fb_text_right(&a, SSD1306_WIDTH, 0, "TRK 11", 1),
             ssd1306_fb_text_right(&b, SSD1306_WIDTH, 0, "TRK 18", 1));

    /* One more glyph moves the field exactly one cell left. */
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    int x1 = ssd1306_fb_text_right(&a, SSD1306_WIDTH, 0, "TRK 8", 1)
             - ssd1306_text_width("TRK 8", 1);
    int x2 = ssd1306_fb_text_right(&b, SSD1306_WIDTH, 0, "TRK 18", 1)
             - ssd1306_text_width("TRK 18", 1);
    CHECK_EQ(x1 - x2, SSD1306_ADVANCE);

    /* A field too wide to fit truncates on the left, off-panel, rather than
     * wrapping or corrupting the row below. */
    memset(&fb, 0, sizeof(fb));
    ssd1306_fb_text_right(&fb, 20, 0, "A VERY LONG FIELD INDEED", 1);
    for (int x = 20; x < SSD1306_WIDTH; x++) {
        CHECK(!px(&fb, x, 0));
    }
    for (int x = 0; x < SSD1306_WIDTH; x++) {
        CHECK(!px(&fb, x, 8)); /* nothing leaked into the next page */
    }
}

static void test_row_str(void) {
    ssd1306_fb_t fb;
    memset(&fb, 0, sizeof(fb));
    char row[SSD1306_WIDTH + 1];

    ssd1306_fb_row_str(&fb, 0, row, sizeof(row));
    CHECK_EQ((int)strlen(row), SSD1306_WIDTH);
    CHECK_EQ(row[0], '.');

    ssd1306_fb_pixel(&fb, 3, 5, true);
    ssd1306_fb_row_str(&fb, 5, row, sizeof(row));
    CHECK_EQ(row[3], '#');
    CHECK_EQ(row[2], '.');

    /* A short buffer truncates and still terminates. */
    char small[5];
    ssd1306_fb_row_str(&fb, 5, small, sizeof(small));
    CHECK_EQ((int)strlen(small), 4);
    CHECK_EQ(small[3], '#');

    /* Off-panel rows read as blank rather than past the buffer. */
    ssd1306_fb_row_str(&fb, -1, row, sizeof(row));
    CHECK_EQ(row[3], '.');
    ssd1306_fb_row_str(&fb, SSD1306_HEIGHT, row, sizeof(row));
    CHECK_EQ(row[3], '.');

    /* Zero-length is a no-op that writes nothing at all. */
    char guard[2] = {'x', 'y'};
    ssd1306_fb_row_str(&fb, 0, guard, 0);
    CHECK_EQ(guard[0], 'x');
}

static void test_every_glyph_is_in_range(void) {
    /* The font covers 0x20..0x5F. Render the whole range and check that no
     * glyph puts ink outside its own 5x7 cell -- which is what a byte with
     * bit 7 set would do, and bit 7 is the row that does not exist. */
    for (unsigned char c = 0x20; c <= 0x5F; c++) {
        ssd1306_fb_t fb;
        memset(&fb, 0, sizeof(fb));
        char s[2] = {(char)c, '\0'};
        ssd1306_fb_text(&fb, 0, 0, s, 1);
        bool spill = false;
        for (int x = 0; x < SSD1306_WIDTH; x++) {
            for (int y = 0; y < SSD1306_HEIGHT; y++) {
                if (px(&fb, x, y) && (x >= SSD1306_GLYPH_W || y >= SSD1306_GLYPH_H)) {
                    spill = true;
                }
            }
        }
        CHECK(!spill);
    }
    /* And space is the only one in that range that draws nothing, so a
     * missing row in the table shows up as an unexpectedly blank glyph. */
    int blanks = 0;
    for (unsigned char c = 0x20; c <= 0x5F; c++) {
        ssd1306_fb_t fb;
        memset(&fb, 0, sizeof(fb));
        char s[2] = {(char)c, '\0'};
        ssd1306_fb_text(&fb, 0, 0, s, 1);
        if (ink(&fb) == 0) {
            blanks++;
        }
    }
    CHECK_EQ(blanks, 1);
}

int main(void) {
    test_layout_is_page_major();
    test_clipping();
    test_rect_is_an_outline();
    test_dirty_is_derived_from_a_shadow();
    test_text_metrics();
    test_text_rendering();
    test_right_alignment();
    test_row_str();
    test_every_glyph_is_in_range();
    TEST_REPORT("ssd1306_fb");
}
