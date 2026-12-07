/*
 * READ TOC (format 0) response parsing. Pure C -- no SDK dependencies,
 * host-testable.
 */
#ifndef CD_TOC_H
#define CD_TOC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A disc can hold 99 tracks; the lead-out is reported as track 0xAA. */
#define CD_MAX_TRACKS      99
#define CD_LEADOUT_TRACK   0xAA

/* Format 0 response: a 4-byte header then 8 bytes per track descriptor. */
#define CD_TOC_HEADER_BYTES     4
#define CD_TOC_DESCRIPTOR_BYTES 8

/* Enough for the header plus all 99 tracks plus the lead-out. */
#define CD_TOC_MAX_BYTES (CD_TOC_HEADER_BYTES + \
                          CD_TOC_DESCRIPTOR_BYTES * (CD_MAX_TRACKS + 1))

/*
 * The 4-bit control field from the Q sub-channel.
 *
 * bit 3  four-channel audio (rather than two)
 * bit 2  DATA track -- clear means audio. This is the bit that matters.
 * bit 1  digital copy permitted
 * bit 0  pre-emphasis (audio) / incremental recording (data)
 */
#define CD_CONTROL_DATA_TRACK  0x04
#define CD_CONTROL_FOUR_CHAN   0x08
#define CD_CONTROL_COPY_OK     0x02
#define CD_CONTROL_PRE_EMPHASIS 0x01

static inline bool cd_control_is_audio(uint8_t control) {
    return (control & CD_CONTROL_DATA_TRACK) == 0;
}

typedef struct {
    uint8_t  number;         /* 1..99 */
    uint8_t  adr;            /* address field, high nibble of byte 1 */
    uint8_t  control;        /* control field, low nibble of byte 1 */
    int32_t  start_lba;      /* signed: lead-in addresses are negative */
    uint32_t length_sectors; /* derived from the next descriptor */
    bool     is_audio;
} cd_track_t;

typedef struct {
    uint8_t    first_track;
    uint8_t    last_track;
    uint8_t    count;        /* descriptors parsed, excluding the lead-out */
    int32_t    leadout_lba;
    bool       has_leadout;
    cd_track_t tracks[CD_MAX_TRACKS];
} cd_toc_t;

typedef enum {
    CD_TOC_OK = 0,
    CD_TOC_ERR_TOO_SHORT = -1,   /* fewer bytes than the header needs */
    CD_TOC_ERR_BAD_LENGTH = -2,  /* the TOC data length field disagrees with len */
    CD_TOC_ERR_BAD_TRACKS = -3,  /* first/last track numbers are nonsense */
    CD_TOC_ERR_NO_TRACKS = -4    /* parsed successfully but found no tracks */
} cd_toc_err_t;

/*
 * Parse a READ TOC format 0 response in LBA form (CDB MSF bit clear).
 *
 * Track lengths are derived by subtracting each start address from the next
 * one, with the lead-out supplying the length of the final track -- which is
 * why a TOC without a lead-out leaves the last track's length at zero.
 *
 * Returns CD_TOC_OK, or a negative cd_toc_err_t. `out` is always zeroed
 * first, so a failed parse leaves a well-defined empty TOC.
 */
cd_toc_err_t cd_toc_parse(const uint8_t *buf, size_t len, cd_toc_t *out);

/* Total sectors across audio tracks only. */
uint32_t cd_toc_audio_sectors(const cd_toc_t *toc);

/* How many tracks are audio. */
uint8_t cd_toc_audio_count(const cd_toc_t *toc);

/* Find a track by its number, or NULL. */
const cd_track_t *cd_toc_find_track(const cd_toc_t *toc, uint8_t number);

/* Human-readable reason for a parse failure. */
const char *cd_toc_err_str(cd_toc_err_t err);

#endif
