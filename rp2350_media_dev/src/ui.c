#include "ui.h"

#include <stdio.h>
#include <string.h>

#include "cd_msf.h"

/*
 * Layout, 128 x 32, four 8-row pages:
 *
 *   y  0..13   elapsed time, scale 2 (58 px)   |  y  0..6   "TRK  3"  right
 *                                              |  y  8..14  "OF  11"  right
 *   y 17..23   phase word, left                |            drive / alert, right
 *   y 25..31   buffer bar, full width
 *
 * The big time is left-aligned because its width is fixed; everything on the
 * right is right-aligned to the panel edge so a two-digit track number grows
 * leftwards into empty space instead of off the screen.
 */
#define BIG_SCALE 2
#define ROW_TRACK 0
#define ROW_COUNT 8
#define ROW_STATE 17
#define BAR_Y 25
#define BAR_H 7

const char *ui_phase_word(ui_phase_t phase) {
    switch (phase) {
        case UI_NO_DRIVE: return "NO DRIVE";
        case UI_NO_DISC:  return "NO DISC";
        case UI_READING:  return "READING";
        case UI_NO_AUDIO: return "NO AUDIO";
        case UI_STOPPED:  return "STOPPED";
        case UI_BUFFERING:return "BUFFERING";
        case UI_PLAYING:  return "PLAYING";
        case UI_PAUSED:   return "PAUSED";
        default:          return "?";
    }
}

/* A centred headline with a smaller line under it, for the phases where there
 * is no track and no time to show and a big legible message is the whole
 * point. */
static void message_screen(ssd1306_fb_t *fb, const char *big, const char *small) {
    int w = ssd1306_text_width(big, BIG_SCALE);
    ssd1306_fb_text(fb, (SSD1306_WIDTH - w) / 2, 2, big, BIG_SCALE);
    if (small != NULL) {
        int sw = ssd1306_text_width(small, 1);
        ssd1306_fb_text(fb, (SSD1306_WIDTH - sw) / 2, 22, small, 1);
    }
}

/* Outlined bar with a proportional fill. The outline is drawn whatever the
 * level, so an empty buffer still reads as "empty bar" rather than as a blank
 * row that might mean the display has died. */
static void draw_bar(ssd1306_fb_t *fb, uint16_t permille) {
    ssd1306_fb_rect(fb, 0, BAR_Y, SSD1306_WIDTH, BAR_H, true);
    if (permille > 1000u) {
        permille = 1000u;
    }
    /* Interior is 126 px wide; round so that 1000 fills it exactly and
     * anything above zero shows at least nothing-to-one pixel honestly. */
    int inner = SSD1306_WIDTH - 2;
    int filled = (int)(((uint32_t)permille * (uint32_t)inner) / 1000u);
    if (filled > 0) {
        ssd1306_fb_fill_rect(fb, 1, BAR_Y + 1, filled, BAR_H - 2, true);
    }
}

void ui_render(ssd1306_fb_t *fb, const ui_status_t *st) {
    ssd1306_fb_clear(fb);

    if (st == NULL) {
        message_screen(fb, "NO DRIVE", "PLUG IN A USB DRIVE");
        return;
    }

    switch (st->phase) {
        case UI_NO_DRIVE:
            message_screen(fb, "NO DRIVE", "PLUG IN A USB DRIVE");
            return;
        case UI_NO_DISC:
            message_screen(fb, "NO DISC", "INSERT AN AUDIO CD");
            return;
        case UI_READING:
            message_screen(fb, "READING", "READING THE TOC");
            return;
        case UI_NO_AUDIO:
            message_screen(fb, "NO AUDIO", "NO PLAYABLE TRACK");
            return;
        default:
            break;
    }

    /* Stopped, buffering, playing and paused all share one layout. Keeping
     * them identical is deliberate: the track count and the buffer level are
     * worth seeing while stopped, and a layout that jumps around as the
     * transport changes state is harder to read than one that does not. */
    /* cd_format_mmss() is %02u:%02u on a uint32_t sector count, so nine
     * characters at the arithmetic worst case even though a CD caps at
     * 79:57. Sized for the worst case so the formats cannot truncate. */
    char buf[20];
    char len[12];

    cd_format_mmss(st->elapsed_sectors, buf, sizeof(buf));
    ssd1306_fb_text(fb, 0, 0, buf, BIG_SCALE);

    snprintf(buf, sizeof(buf), "TRK %2u", (unsigned)st->track);
    ssd1306_fb_text_right(fb, SSD1306_WIDTH, ROW_TRACK, buf, 1);

    /* The second line is the track length while there is one, and the disc's
     * track count otherwise -- a stopped disc has no current track length,
     * and "OF 11" is the more useful thing to show in that space. */
    if (st->length_sectors > 0) {
        cd_format_mmss(st->length_sectors, len, sizeof(len));
        snprintf(buf, sizeof(buf), "OF %s", len);
    } else {
        snprintf(buf, sizeof(buf), "OF %2u", (unsigned)st->track_count);
    }
    ssd1306_fb_text_right(fb, SSD1306_WIDTH, ROW_COUNT, buf, 1);

    /*
     * Underruns displace the drive state, because an underrun is the one
     * thing on this screen worth interrupting for. Decided before the left of
     * this row, because whatever goes there has to fit beside it.
     *
     * `buf` is finished with by now -- the two right-aligned fields above are
     * already drawn -- so the underrun text can borrow it.
     */
    const char *right = NULL;
    if (st->underruns > 0) {
        unsigned long long u = st->underruns;
        if (u > 99999ull) {
            u = 99999ull; /* the field is five digits; a bigger number would
                           * push the '!' off the panel */
        }
        snprintf(buf, sizeof(buf), "!%llu", u);
        right = buf;
    } else if (st->drive != NULL) {
        right = st->drive;
    }

    /*
     * The left of this row is the track title when there is one and the
     * transport is playing, and the phase word otherwise.
     *
     * Replacing the word is the point: "PLAYING" next to a clock that is
     * visibly counting says nothing, while every other phase -- BUFFERING,
     * PAUSED, NO DISC -- is the only place that information appears at all.
     * So the title takes the space, and only where the space was being
     * wasted.
     */
    const char *left = ui_phase_word(st->phase);
    if (st->phase == UI_PLAYING && st->title != NULL && st->title[0] != '\0') {
        left = st->title;
    }

    /*
     * Truncate rather than overlap. The right field is placed from the panel
     * edge, so a long title would be drawn straight through it and leave both
     * unreadable; clipping at the panel edge, which the framebuffer does for
     * free, is not enough. One glyph cell of gap between them.
     */
    char trimmed[SSD1306_WIDTH / SSD1306_ADVANCE + 1u];
    size_t room = sizeof(trimmed) - 1u;
    size_t taken = (right != NULL) ? strlen(right) + 1u : 0u;
    size_t avail = (room > taken) ? room - taken : 0u;
    if (strlen(left) > avail) {
        memcpy(trimmed, left, avail);
        trimmed[avail] = '\0';
        left = trimmed;
    }
    ssd1306_fb_text(fb, 0, ROW_STATE, left, 1);

    if (right != NULL) {
        ssd1306_fb_text_right(fb, SSD1306_WIDTH, ROW_STATE, right, 1);
    }

    draw_bar(fb, st->ring_permille);
}
