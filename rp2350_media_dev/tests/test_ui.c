/*
 * The screen layout. Run with -v to print every screen as ASCII art, which is
 * how the layout gets reviewed without a 22 mm panel in front of you.
 */
#include <string.h>

#include "test_util.h"
#include "cd_msf.h"
#include "ui.h"

static int verbose;

static void show(const char *what, const ssd1306_fb_t *fb) {
    if (!verbose) {
        return;
    }
    char row[SSD1306_WIDTH + 1];
    printf("\n%s\n+", what);
    for (int i = 0; i < SSD1306_WIDTH; i++) {
        printf("-");
    }
    printf("+\n");
    for (int y = 0; y < SSD1306_HEIGHT; y++) {
        ssd1306_fb_row_str(fb, y, row, sizeof(row));
        printf("|%s|\n", row);
    }
    printf("+");
    for (int i = 0; i < SSD1306_WIDTH; i++) {
        printf("-");
    }
    printf("+\n");
}

/* Stand in for the driver having sent every page. */
static void clean(ssd1306_fb_t *fb) {
    for (unsigned p = 0; p < SSD1306_PAGES; p++) {
        ssd1306_fb_page_clean(fb, p);
    }
}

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

/* Ink in a half-open row band, for checking that a field landed in the band
 * it was supposed to and nothing else did. */
static int ink_rows(const ssd1306_fb_t *fb, int y0, int y1) {
    int n = 0;
    for (int y = y0; y < y1; y++) {
        for (int x = 0; x < SSD1306_WIDTH; x++) {
            if ((fb->data[(y >> 3) * SSD1306_WIDTH + x] >> (y & 7)) & 1u) {
                n++;
            }
        }
    }
    return n;
}

static ui_status_t playing_status(void) {
    ui_status_t st = {0};
    st.phase = UI_PLAYING;
    st.track = 3;
    st.track_count = 11;
    st.elapsed_sectors = 84 * CD_SECTORS_PER_SECOND; /* 01:24 */
    st.length_sectors = 338 * CD_SECTORS_PER_SECOND; /* 05:38 */
    st.ring_permille = 640;
    st.drive = "idle";
    return st;
}

static void test_the_message_screens(void) {
    ssd1306_fb_t fb;
    const ui_phase_t phases[] = {UI_NO_DRIVE, UI_NO_DISC, UI_READING, UI_NO_AUDIO};
    const char *names[] = {"no drive", "no disc", "reading", "no audio"};

    for (unsigned i = 0; i < 4; i++) {
        ui_status_t st = {0};
        st.phase = phases[i];
        ui_render(&fb, &st);
        show(names[i], &fb);
        /* A headline and a subtitle, and nothing in the bar rows: a message
         * screen must not show a buffer bar, because there is no buffer. */
        CHECK(ink(&fb) > 100);
        CHECK(ink_rows(&fb, 2, 16) > 0);  /* the big headline */
        CHECK(ink_rows(&fb, 22, 29) > 0); /* the subtitle */
        CHECK_EQ(ink_rows(&fb, 30, 32), 0);
        /* Nothing runs off either edge. */
        for (int y = 0; y < SSD1306_HEIGHT; y++) {
            CHECK(((fb.data[(y >> 3) * SSD1306_WIDTH] >> (y & 7)) & 1u) == 0);
        }
    }

    /* A NULL status is the no-drive screen, not a crash: the display is
     * brought up before the first disc poll has run. */
    ssd1306_fb_t null_fb, nodrive_fb;
    ui_status_t st = {0};
    st.phase = UI_NO_DRIVE;
    ui_render(&null_fb, NULL);
    ui_render(&nodrive_fb, &st);
    CHECK_EQ(memcmp(null_fb.data, nodrive_fb.data, SSD1306_FB_BYTES), 0);
}

static void test_the_playing_screen(void) {
    ssd1306_fb_t fb;
    ui_status_t st = playing_status();
    ui_render(&fb, &st);
    show("playing, track 3 of 11, 64% buffer", &fb);

    /* Every field is in its own band. */
    CHECK(ink_rows(&fb, 0, 14) > 0);  /* big time + track/length */
    CHECK(ink_rows(&fb, 17, 24) > 0); /* phase word + drive */
    CHECK(ink_rows(&fb, 25, 32) > 0); /* bar */
    /* Row 24 is the gap between the state line and the bar, and row 15 and 16
     * are the gap above it. Blank gaps are what makes 32 rows readable. */
    CHECK_EQ(ink_rows(&fb, 15, 17), 0);
    CHECK_EQ(ink_rows(&fb, 24, 25), 0);

    /* The big time must not collide with the right-hand column: the two are
     * drawn in the same rows from opposite edges, so this is the one overlap
     * the layout can actually suffer. 01:24 at scale 2 is 58 px; the widest
     * right field is "OF 05:38" at 47, so the gap is 23 px. */
    int big = ssd1306_text_width("01:24", 2);
    int right = ssd1306_text_width("OF 05:38", 1);
    CHECK_EQ(big, 58);
    CHECK_EQ(right, 47);
    CHECK(big + right < SSD1306_WIDTH);
    /* And the column between them is empty in the rendered frame. */
    for (int x = big; x < SSD1306_WIDTH - right; x++) {
        for (int y = 0; y < 16; y++) {
            CHECK(((fb.data[(y >> 3) * SSD1306_WIDTH + x] >> (y & 7)) & 1u) == 0);
        }
    }
}

static void test_the_bar(void) {
    ssd1306_fb_t fb;
    ui_status_t st = playing_status();

    /* Empty still draws the outline, so an empty buffer reads as "empty"
     * rather than as a dead display. */
    st.ring_permille = 0;
    ui_render(&fb, &st);
    show("bar at 0%", &fb);
    int outline = ink_rows(&fb, 25, 32);
    CHECK(outline > 0);

    /* Full fills the interior: 126 x 5 inside a 128 x 7 outline. */
    st.ring_permille = 1000;
    ui_render(&fb, &st);
    show("bar at 100%", &fb);
    CHECK_EQ(ink_rows(&fb, 25, 32), outline + 126 * 5);

    /* Half is half the interior, to the pixel. */
    st.ring_permille = 500;
    ui_render(&fb, &st);
    CHECK_EQ(ink_rows(&fb, 25, 32), outline + 63 * 5);

    /* Out-of-range input clamps instead of overflowing the row. */
    st.ring_permille = 60000;
    ui_render(&fb, &st);
    CHECK_EQ(ink_rows(&fb, 25, 32), outline + 126 * 5);

    /* A level too small to light one column shows the outline only, rather
     * than rounding up to a pixel that is not there. */
    st.ring_permille = 1;
    ui_render(&fb, &st);
    CHECK_EQ(ink_rows(&fb, 25, 32), outline);
}

static void test_underruns_displace_the_drive_state(void) {
    ssd1306_fb_t quiet, loud;
    ui_status_t st = playing_status();

    ui_render(&quiet, &st);
    st.underruns = 1600;
    ui_render(&loud, &st);
    show("playing with 1600 underruns", &loud);
    CHECK(memcmp(quiet.data, loud.data, SSD1306_FB_BYTES) != 0);

    /* A five-digit count still fits; a wider one is clamped so the '!' cannot
     * be pushed off the panel. "!99999" is 6 glyphs = 35 px. */
    st.underruns = 99999;
    ssd1306_fb_t five;
    ui_render(&five, &st);
    st.underruns = 123456789ull;
    ssd1306_fb_t huge;
    ui_render(&huge, &st);
    show("underruns clamped", &huge);
    CHECK_EQ(memcmp(five.data, huge.data, SSD1306_FB_BYTES), 0);
    CHECK(ssd1306_text_width("!99999", 1) < SSD1306_WIDTH / 2);

    /* With no underruns and no drive string, the field is simply absent. */
    st.underruns = 0;
    st.drive = NULL;
    ssd1306_fb_t bare;
    ui_render(&bare, &st);
    CHECK(ink_rows(&bare, 17, 24) < ink_rows(&quiet, 17, 24));
}

static void test_the_transport_phases_share_one_layout(void) {
    ssd1306_fb_t fb;
    ui_status_t st = playing_status();
    const ui_phase_t phases[] = {UI_STOPPED, UI_BUFFERING, UI_PLAYING, UI_PAUSED};
    const char *names[] = {"stopped", "buffering", "playing", "paused"};

    for (unsigned i = 0; i < 4; i++) {
        st.phase = phases[i];
        ui_render(&fb, &st);
        show(names[i], &fb);
        /* Same bands occupied in every transport state: the layout must not
         * jump around as the transport changes. */
        CHECK(ink_rows(&fb, 0, 14) > 0);
        CHECK(ink_rows(&fb, 17, 24) > 0);
        CHECK(ink_rows(&fb, 25, 32) > 0);
        CHECK_EQ(ink_rows(&fb, 24, 25), 0);
    }
}

static void test_the_widest_fields_still_fit(void) {
    ssd1306_fb_t fb;
    ui_status_t st = playing_status();

    /* A two-digit track on a 99-track disc, at 99:59, with a five-digit
     * underrun count: every field at its widest at once. */
    st.track = 99;
    st.track_count = 99;
    st.elapsed_sectors = (99 * 60 + 59) * CD_SECTORS_PER_SECOND;
    st.length_sectors = (99 * 60 + 59) * CD_SECTORS_PER_SECOND;
    st.ring_permille = 1000;
    st.underruns = 99999;
    st.drive = "STALL";
    ui_render(&fb, &st);
    show("every field at its widest", &fb);

    /* Column 0 of the top band belongs to the big time; the right-hand
     * column must not have grown into it. */
    CHECK(ink_rows(&fb, 0, 14) > 0);
    int big = ssd1306_text_width("99:59", 2);
    int right = ssd1306_text_width("OF 99:59", 1);
    CHECK(big + right < SSD1306_WIDTH);
    for (int x = big; x < SSD1306_WIDTH - right; x++) {
        for (int y = 0; y < 16; y++) {
            CHECK(((fb.data[(y >> 3) * SSD1306_WIDTH + x] >> (y & 7)) & 1u) == 0);
        }
    }
    /* And the state line's two fields do not meet. */
    int state_w = ssd1306_text_width("BUFFERING", 1);
    CHECK(state_w + ssd1306_text_width("!99999", 1) < SSD1306_WIDTH);
}

static void test_stopped_shows_the_track_count(void) {
    ssd1306_fb_t with_len, without;
    ui_status_t st = playing_status();
    st.phase = UI_STOPPED;

    ui_render(&with_len, &st);
    /* With no current track length -- a stopped disc -- the second line falls
     * back to the disc's track count, so that space is never blank. */
    st.length_sectors = 0;
    ui_render(&without, &st);
    show("stopped, no track length", &without);
    CHECK(memcmp(with_len.data, without.data, SSD1306_FB_BYTES) != 0);
    CHECK(ink_rows(&without, 8, 15) > 0);
}

static void test_rendering_is_idempotent(void) {
    ssd1306_fb_t fb;
    ui_status_t st = playing_status();

    /* The property the dirty tracking exists for: rendering the same status
     * twice marks nothing dirty the second time, so an unchanged screen
     * costs no I2C. */
    memset(&fb, 0, sizeof(fb));
    ui_render(&fb, &st);
    CHECK(ssd1306_fb_dirty_mask(&fb) != 0u);
    clean(&fb);
    ui_render(&fb, &st);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0u);

    /* One second of elapsed time dirties only the pages the big digits live
     * in -- pages 0 and 1 -- and leaves the state line and bar alone. */
    st.elapsed_sectors += CD_SECTORS_PER_SECOND;
    ui_render(&fb, &st);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0x03u);

    /* A buffer change that moves the bar dirties only page 3. */
    clean(&fb);
    st.ring_permille = 700;
    ui_render(&fb, &st);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0x08u);

    /* A sub-pixel buffer change dirties nothing at all. */
    clean(&fb);
    st.ring_permille = 701;
    ui_render(&fb, &st);
    CHECK_EQ(ssd1306_fb_dirty_mask(&fb), 0x00u);
}

static void test_phase_words(void) {
    /* Every phase has a word, none is NULL, and none is wider than the state
     * field can hold next to a five-digit underrun count. */
    for (int p = UI_NO_DRIVE; p <= UI_PAUSED; p++) {
        const char *w = ui_phase_word((ui_phase_t)p);
        CHECK(w != NULL);
        CHECK(w[0] != '\0');
        CHECK(ssd1306_text_width(w, 1) + ssd1306_text_width("!99999", 1)
              < SSD1306_WIDTH);
    }
    CHECK_STR_EQ(ui_phase_word(UI_PLAYING), "PLAYING");
    CHECK_STR_EQ(ui_phase_word((ui_phase_t)999), "?");
}

/* --- CD-Text titles ----------------------------------------------------- */

/*
 * Column occupancy of the whole state row (y 17..23), as '#' and '.'.
 *
 * Every row of the band, not one scanline: a single row can be blank for
 * every glyph in a word, which would make an "is the ink the same" assertion
 * pass without looking at anything.
 */
static void state_band(const ssd1306_fb_t *fb, char *out) {
    char row[SSD1306_WIDTH + 1];
    for (unsigned x = 0; x < SSD1306_WIDTH; x++) {
        out[x] = '.';
    }
    out[SSD1306_WIDTH] = '\0';
    for (int y = 17; y <= 23; y++) {
        ssd1306_fb_row_str(fb, y, row, sizeof(row));
        for (unsigned x = 0; x < SSD1306_WIDTH; x++) {
            if (row[x] == '#') {
                out[x] = '#';
            }
        }
    }
}

static void test_title_replaces_the_phase_word(void) {
    ssd1306_fb_t fb;
    char word[SSD1306_WIDTH + 1], titled[SSD1306_WIDTH + 1];
    char back[SSD1306_WIDTH + 1];

    ui_status_t st = playing_status();
    ui_render(&fb, &st);
    state_band(&fb, word);

    st.title = "Stein um Stein";
    ui_render(&fb, &st);
    state_band(&fb, titled);
    show("title", &fb);

    /* The row changed, so the title really did take the space. */
    CHECK(strcmp(word, titled) != 0);

    /* It starts at the left edge: 'S' has ink in its first column. */
    CHECK_EQ(titled[0], '#');

    /* 14 characters at a 6-pixel pitch reach x=83, and the drive field is
     * still on the right, so the row carries both. */
    CHECK_EQ(titled[13u * SSD1306_ADVANCE + 2u], '#');

    /* An empty or absent title falls back to the phase word, byte for byte. */
    st.title = "";
    ui_render(&fb, &st);
    state_band(&fb, back);
    CHECK_STR_EQ(back, word);

    st.title = NULL;
    ui_render(&fb, &st);
    state_band(&fb, back);
    CHECK_STR_EQ(back, word);
}

static void test_title_only_while_playing(void) {
    /* Every other phase is the only place its word appears, so a title must
     * not displace it. */
    static const ui_phase_t others[] = {
        UI_NO_DRIVE, UI_NO_DISC, UI_READING, UI_NO_AUDIO,
        UI_STOPPED, UI_BUFFERING, UI_PAUSED,
    };
    for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        ssd1306_fb_t fb;
        char without[SSD1306_WIDTH + 1], with[SSD1306_WIDTH + 1];

        ui_status_t st = playing_status();
        st.phase = others[i];
        ui_render(&fb, &st);
        state_band(&fb, without);

        st.title = "Dalai Lama";
        ui_render(&fb, &st);
        state_band(&fb, with);

        CHECK_STR_EQ(with, without);
    }
}

static void test_a_long_title_does_not_overlap_the_right_field(void) {
    ssd1306_fb_t fb;
    char drive_only[SSD1306_WIDTH + 1], with_title[SSD1306_WIDTH + 1];

    ui_status_t st = playing_status();
    st.drive = "BLOCKED";
    ui_render(&fb, &st);
    state_band(&fb, drive_only);

    st.title = "A Title Much Longer Than The Panel Is Wide";
    ui_render(&fb, &st);
    state_band(&fb, with_title);
    show("long title", &fb);

    /*
     * "BLOCKED" is 7 characters, plus one cell of gap, leaves 13 for the
     * title -- so from x = 13 * 6 = 78 the row belongs to the right field and
     * must be untouched. Clipping at the panel edge, which the framebuffer
     * does for free, would not have been enough: the title would have been
     * drawn straight through the drive word.
     */
    const unsigned right_start = 13u * SSD1306_ADVANCE;
    for (unsigned x = right_start; x < SSD1306_WIDTH; x++) {
        CHECK_EQ(with_title[x], drive_only[x]);
    }

    /* The truncated title is still there to the left. */
    bool ink_left = false;
    for (unsigned x = 0; x < right_start; x++) {
        if (with_title[x] == '#') { ink_left = true; }
    }
    CHECK(ink_left);

    /* With no right-hand field the title gets the whole row. */
    st.drive = NULL;
    st.underruns = 0;
    ui_render(&fb, &st);
    char full[SSD1306_WIDTH + 1];
    state_band(&fb, full);
    bool ink_far_right = false;
    for (unsigned x = right_start; x < SSD1306_WIDTH; x++) {
        if (full[x] == '#') { ink_far_right = true; }
    }
    CHECK(ink_far_right);
}

static void test_underruns_still_win_the_right_field(void) {
    /* An underrun must still displace the drive word with a title competing
     * for the same row, and the title must shrink to fit the wider field. */
    ssd1306_fb_t fb;
    char alert[SSD1306_WIDTH + 1], quiet[SSD1306_WIDTH + 1];

    ui_status_t st = playing_status();
    st.drive = "read";
    st.title = "A Title Much Longer Than The Panel Is Wide";

    ui_render(&fb, &st);
    state_band(&fb, quiet);

    st.underruns = 99999;
    ui_render(&fb, &st);
    state_band(&fb, alert);
    CHECK(strcmp(alert, quiet) != 0);

    /* "!99999" is 6 characters, so the title is cut at 14 cells and columns
     * from 14 * 6 = 84 are the alert's. */
    const unsigned right_start = 14u * SSD1306_ADVANCE;
    bool ink = false;
    for (unsigned x = right_start; x < SSD1306_WIDTH; x++) {
        if (alert[x] == '#') { ink = true; }
    }
    CHECK(ink);
}

int main(int argc, char **argv) {
    verbose = (argc > 1 && strcmp(argv[1], "-v") == 0);
    test_the_message_screens();
    test_the_playing_screen();
    test_the_bar();
    test_underruns_displace_the_drive_state();
    test_the_transport_phases_share_one_layout();
    test_the_widest_fields_still_fit();
    test_stopped_shows_the_track_count();
    test_rendering_is_idempotent();
    test_phase_words();
    test_title_replaces_the_phase_word();
    test_title_only_while_playing();
    test_a_long_title_does_not_overlap_the_right_field();
    test_underruns_still_win_the_right_field();
    TEST_REPORT("ui");
}
