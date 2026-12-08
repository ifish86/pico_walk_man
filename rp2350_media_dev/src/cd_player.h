/*
 * Transport logic: track navigation, play spans, and position reporting.
 * Pure C -- no SDK dependencies, host-testable.
 *
 * The firmware side (play.c) owns the drive, the ring and the I2S driver.
 * Everything here is a question that can be answered from the TOC and a
 * sector position alone, which is where the off-by-ones live:
 *
 *  - which track does `next` go to, when the disc has data tracks in it
 *  - how far does playback run before it must stop
 *  - which track is the sector now leaving the ring part of
 *
 * ---------------------------------------------------------------------------
 * Play spans, and why playback is not "one track at a time"
 * ---------------------------------------------------------------------------
 *
 * Audio tracks on a CD are contiguous: track n+1 starts at exactly the sector
 * after track n ends. So playing tracks 3, 4 and 5 is one unbroken read from
 * track 3's first sector to track 5's last, and the track boundaries exist
 * only in the TOC. Reading it as one span is what makes the transitions
 * gapless -- there is nothing to do at a boundary, so nothing can glitch.
 *
 * A span therefore ends only where the audio does: at the lead-out, or at a
 * data track. Stopping at a data track is not cosmetic. A data track read as
 * CD-DA is full-scale noise, and CD-Extra discs -- audio tracks followed by a
 * data track -- are common enough that playing one into headphones is a
 * realistic accident rather than a hypothetical one.
 */
#ifndef CD_PLAYER_H
#define CD_PLAYER_H

#include <stdbool.h>
#include <stdint.h>

#include "cd_msf.h"
#include "cd_toc.h"

/* Returned by the navigation calls when no such track exists. Track numbers
 * are 1..99, so 0 is free to mean "none". */
#define CD_PLAYER_NO_TRACK 0

/*
 * How far into a track `previous` still restarts it rather than stepping
 * back. The convention every CD player uses, and the reason is the same here
 * as it was there: one press to get back to the start of what is playing,
 * two to reach the track before it.
 */
#define CD_PLAYER_RESTART_SECONDS 3
#define CD_PLAYER_RESTART_SECTORS (CD_PLAYER_RESTART_SECONDS * CD_SECTORS_PER_SECOND)

/* --- Navigation. All return CD_PLAYER_NO_TRACK when there is no answer. --- */

uint8_t cd_player_first_audio(const cd_toc_t *toc);
uint8_t cd_player_last_audio(const cd_toc_t *toc);

/* How many playable audio tracks the disc has. Not the same as the last audio
 * track's number: a CD-Extra disc ends in a data track, and a disc can in
 * principle have a data track between two audio ones, so "11" and "track 11"
 * are different questions. The display shows this as the "of N" figure. */
uint8_t cd_player_audio_count(const cd_toc_t *toc);

/* The next/previous audio track by number, skipping data tracks. */
uint8_t cd_player_next_audio(const cd_toc_t *toc, uint8_t from);
uint8_t cd_player_prev_audio(const cd_toc_t *toc, uint8_t from);

/*
 * Where `previous` should go from `offset_sectors` into `track`: the same
 * track when more than CD_PLAYER_RESTART_SECTORS in, otherwise the audio
 * track before it. Falls back to restarting `track` when it is the first
 * audio track on the disc, so the control always does something.
 */
uint8_t cd_player_prev_target(const cd_toc_t *toc, uint8_t track, uint32_t offset_sectors);

/* --- Play spans --- */

/*
 * The run of sectors playback should cover when starting at `track`: from its
 * first sector through the last sector of the last contiguous audio track
 * after it.
 *
 * Returns false when `track` is not a playable audio track, or when its
 * length is unknown -- which happens for the final track of a TOC that
 * carried no lead-out descriptor, and would otherwise look like a zero-length
 * span.
 */
bool cd_player_span(const cd_toc_t *toc, uint8_t track,
                    uint32_t *start_lba_out, uint32_t *end_lba_out);

/* --- Position --- */

/*
 * Which audio track `lba` belongs to, or CD_PLAYER_NO_TRACK when it falls in
 * a data track, a gap, or outside the disc.
 */
uint8_t cd_player_track_at(const cd_toc_t *toc, uint32_t lba);

/*
 * Sectors from the start of `track` to `lba`. Zero when `lba` is before the
 * track or the track does not exist, and clamped to the track length when it
 * is past the end, so a stale position cannot print a time longer than the
 * track.
 */
uint32_t cd_player_track_offset(const cd_toc_t *toc, uint8_t track, uint32_t lba);

/* Length of `track` in sectors, 0 when it does not exist. */
uint32_t cd_player_track_length(const cd_toc_t *toc, uint8_t track);

#endif
