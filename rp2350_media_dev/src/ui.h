/*
 * The player's screen: composes a 128x32 framebuffer from a status struct.
 * Pure C -- no SDK dependencies, host-testable.
 *
 * ---------------------------------------------------------------------------
 * Why the layout is a pure function
 * ---------------------------------------------------------------------------
 *
 * Everything that can go wrong with a 0.91" display goes wrong in the layout:
 * a string one character too long, a right-aligned field that runs off the
 * panel, a two-digit track number that overlaps the elapsed time. None of
 * that is visible from a serial log, and all of it is a nuisance to find by
 * squinting at a 22 mm screen.
 *
 * So `ui_render()` takes a plain struct and fills a framebuffer, with no I2C
 * and no clock anywhere in it. The host tests feed it every phase, a
 * two-digit track, a track at 99:59, and 0% and 100% buffers, and print the
 * result as ASCII art -- so the layout is reviewed before the panel is ever
 * wired up. The `screen` console command prints the same art over UART from
 * the running firmware.
 *
 * Times are in sectors, not seconds, so this shares cd_format_mmss() with
 * the console rather than introducing a second mm:ss formatter that could
 * round differently.
 */
#ifndef UI_H
#define UI_H

#include <stdint.h>

#include "ssd1306_fb.h"

typedef enum {
    UI_NO_DRIVE = 0, /* nothing plugged into the USB-A port */
    UI_NO_DISC,      /* a drive, but no disc in it */
    UI_READING,      /* spinning up / reading the TOC */
    UI_NO_AUDIO,     /* a disc with no playable audio track (a data disc) */
    UI_STOPPED,      /* an audio disc, idle */
    UI_BUFFERING,    /* prerolling before the first sample */
    UI_PLAYING,
    UI_PAUSED,
} ui_phase_t;

typedef struct {
    ui_phase_t phase;
    uint8_t track;           /* current track number, 0 when none */
    uint8_t track_count;     /* playable audio tracks on the disc */
    uint32_t elapsed_sectors; /* into the current track */
    uint32_t length_sectors;  /* of the current track */
    uint16_t ring_permille;  /* buffer fill, 0..1000 */
    uint64_t underruns;      /* 0 hides the alert field */
    const char *drive;       /* "idle"/"read"/"STALL", or NULL to omit */
    const char *title;       /* CD-Text track title, NULL or "" when none */
} ui_status_t;

/*
 * Draw the whole screen. Clears first, so the caller never has to erase, and
 * the framebuffer's dirty tracking means an unchanged screen still costs no
 * I2C. `st` may be NULL, which renders the no-drive screen.
 */
void ui_render(ssd1306_fb_t *fb, const ui_status_t *st);

/* The word ui_render() puts in the state field, exposed so the console can
 * print the same vocabulary the panel shows. Never NULL. */
const char *ui_phase_word(ui_phase_t phase);

#endif
