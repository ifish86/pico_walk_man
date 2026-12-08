#include "cd_player.h"

/*
 * A track is playable when it exists, carries audio, sits at a non-negative
 * LBA, and has a known length. The length check matters: the final track of a
 * TOC parsed without a lead-out descriptor has length 0, because there was no
 * following address to subtract from. Treating that as playable would give a
 * zero-length span, which looks like a track that ends the instant it starts.
 *
 * The negative-LBA check is for lead-in descriptors, which cd_toc_t carries
 * as signed addresses.
 */
static const cd_track_t *playable(const cd_toc_t *toc, uint8_t number) {
    /* cd_toc_find_track() dereferences its argument, and every caller here
     * may be holding a NULL TOC: that is the state before a disc has been
     * read, which is most of the time. */
    if (toc == NULL) {
        return NULL;
    }
    const cd_track_t *tr = cd_toc_find_track(toc, number);
    if (tr == NULL || !tr->is_audio || tr->start_lba < 0 || tr->length_sectors == 0) {
        return NULL;
    }
    return tr;
}

uint8_t cd_player_first_audio(const cd_toc_t *toc) {
    if (toc == NULL) {
        return CD_PLAYER_NO_TRACK;
    }
    for (int t = 1; t <= CD_MAX_TRACKS; t++) {
        if (playable(toc, (uint8_t)t) != NULL) {
            return (uint8_t)t;
        }
    }
    return CD_PLAYER_NO_TRACK;
}

uint8_t cd_player_last_audio(const cd_toc_t *toc) {
    if (toc == NULL) {
        return CD_PLAYER_NO_TRACK;
    }
    for (int t = CD_MAX_TRACKS; t >= 1; t--) {
        if (playable(toc, (uint8_t)t) != NULL) {
            return (uint8_t)t;
        }
    }
    return CD_PLAYER_NO_TRACK;
}

uint8_t cd_player_audio_count(const cd_toc_t *toc) {
    uint8_t n = 0;
    for (int t = 1; t <= CD_MAX_TRACKS; t++) {
        if (playable(toc, (uint8_t)t) != NULL) {
            n++;
        }
    }
    return n;
}

uint8_t cd_player_next_audio(const cd_toc_t *toc, uint8_t from) {
    if (toc == NULL) {
        return CD_PLAYER_NO_TRACK;
    }
    /* `from` is widened before the increment: from == 255 would otherwise
     * wrap to 0 and restart the search at the beginning of the disc. */
    for (int t = (int)from + 1; t <= CD_MAX_TRACKS; t++) {
        if (playable(toc, (uint8_t)t) != NULL) {
            return (uint8_t)t;
        }
    }
    return CD_PLAYER_NO_TRACK;
}

uint8_t cd_player_prev_audio(const cd_toc_t *toc, uint8_t from) {
    if (toc == NULL || from == 0) {
        return CD_PLAYER_NO_TRACK;
    }
    for (int t = (int)from - 1; t >= 1; t--) {
        if (playable(toc, (uint8_t)t) != NULL) {
            return (uint8_t)t;
        }
    }
    return CD_PLAYER_NO_TRACK;
}

uint8_t cd_player_prev_target(const cd_toc_t *toc, uint8_t track, uint32_t offset_sectors) {
    if (playable(toc, track) == NULL) {
        return CD_PLAYER_NO_TRACK;
    }
    if (offset_sectors > CD_PLAYER_RESTART_SECTORS) {
        return track; /* well into the track: go back to its start */
    }
    uint8_t prev = cd_player_prev_audio(toc, track);
    /* On the first audio track there is nowhere further back, so restart it
     * rather than doing nothing. */
    return (prev != CD_PLAYER_NO_TRACK) ? prev : track;
}

bool cd_player_span(const cd_toc_t *toc, uint8_t track,
                    uint32_t *start_lba_out, uint32_t *end_lba_out) {
    const cd_track_t *tr = playable(toc, track);
    if (tr == NULL) {
        return false;
    }

    uint32_t start = (uint32_t)tr->start_lba;
    uint32_t end = start + tr->length_sectors;

    /*
     * Extend through every following track that is playable audio and starts
     * exactly where the previous one ended. The contiguity test is what makes
     * this safe: it is how a data track, a missing track number, or a TOC
     * whose addresses do not add up ends the span instead of being played.
     */
    for (int t = (int)track + 1; t <= CD_MAX_TRACKS; t++) {
        const cd_track_t *nxt = playable(toc, (uint8_t)t);
        if (nxt == NULL || (uint32_t)nxt->start_lba != end) {
            break;
        }
        end += nxt->length_sectors;
    }

    if (start_lba_out != NULL) {
        *start_lba_out = start;
    }
    if (end_lba_out != NULL) {
        *end_lba_out = end;
    }
    return true;
}

uint8_t cd_player_track_at(const cd_toc_t *toc, uint32_t lba) {
    if (toc == NULL) {
        return CD_PLAYER_NO_TRACK;
    }
    for (int t = 1; t <= CD_MAX_TRACKS; t++) {
        const cd_track_t *tr = playable(toc, (uint8_t)t);
        if (tr == NULL) {
            continue;
        }
        uint32_t start = (uint32_t)tr->start_lba;
        if (lba >= start && lba < start + tr->length_sectors) {
            return (uint8_t)t;
        }
    }
    return CD_PLAYER_NO_TRACK;
}

uint32_t cd_player_track_length(const cd_toc_t *toc, uint8_t track) {
    if (toc == NULL) {
        return 0;
    }
    const cd_track_t *tr = cd_toc_find_track(toc, track);
    return (tr != NULL) ? tr->length_sectors : 0;
}

uint32_t cd_player_track_offset(const cd_toc_t *toc, uint8_t track, uint32_t lba) {
    if (toc == NULL) {
        return 0;
    }
    const cd_track_t *tr = cd_toc_find_track(toc, track);
    if (tr == NULL || tr->start_lba < 0) {
        return 0;
    }
    uint32_t start = (uint32_t)tr->start_lba;
    if (lba <= start) {
        return 0;
    }
    uint32_t off = lba - start;
    /* Clamp, so a position that has run past the track -- which happens for
     * one buffer's worth at a boundary, and whenever a stale snapshot is
     * printed -- cannot report a time longer than the track. */
    if (off > tr->length_sectors) {
        off = tr->length_sectors;
    }
    return off;
}
