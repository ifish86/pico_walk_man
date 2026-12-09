/*
 * CD-Text decoding. Pure C -- no SDK dependencies, host-testable.
 *
 * ---------------------------------------------------------------------------
 * The format, as confirmed against a real disc
 * ---------------------------------------------------------------------------
 *
 * READ TOC/PMA/ATIP format 5 returns a 4-byte header -- a big-endian length
 * that excludes its own two bytes, then two reserved bytes -- followed by an
 * integral number of 18-byte packs (MMC-3 Annex J):
 *
 *   byte 0   ID1  pack type       (0x80 title, 0x81 performer, 0x8f size ...)
 *   byte 1   ID2  track number    of the item this pack STARTS in; 0 = disc
 *   byte 2   ID3  sequence        0..n across every pack in the block
 *   byte 3   ID4  DBCC | block | character position
 *   byte 4.. 15   twelve bytes of payload
 *   byte 16, 17   CRC-16/CCITT of bytes 0..15, inverted, big-endian
 *
 * The payload is NOT a string. Text items for one pack type form a single
 * NUL-separated stream that runs across pack boundaries in both directions: a
 * pack can hold the tail of one title, a NUL, and the head of the next. The
 * worked example that settled this is a disc whose reply was 418 bytes:
 *
 *   pack 2:  80 TITLE  trk 1  seq 2  blk 0b  |e.Mein Teil.|
 *
 * The leading `e` completes track 1's title, then `Mein Teil` is track 2's --
 * in a pack whose ID2 says 1. A parser that attributed a whole pack's text to
 * its ID2 would mislabel almost everything. ID2 names where the pack starts;
 * every NUL moves to the next track.
 *
 * Character position (ID4 & 0x0f) is the offset within the item the pack
 * starts in, which is how that `e` is marked as offset 11 of a 12-character
 * title. It is redundant for a forward parse and useful for resynchronising,
 * which is why this decoder keeps ID2 as its own resync signal instead.
 *
 * ---------------------------------------------------------------------------
 * SIZE_INFO (0x8f), three packs, 36 bytes
 * ---------------------------------------------------------------------------
 *
 *   byte 0        character code: 0x00 ASCII/ISO 8859-1, 0x01 ISO 8859-1,
 *                 0x80 MS-JIS
 *   byte 1, 2     first and last track
 *   byte 3        copyright
 *   byte 4..19    pack count per type, 0x80 first
 *   byte 20..27   last sequence number per block
 *   byte 28..35   language code per block
 *
 * This layout was verified from the same disc without needing a hex dump: its
 * SIZE packs printed as `.??.??......`, `.......??...`, `....?.......`, which
 * is charcode 0, tracks 1 and 11, copyright 0, ten titles and ten performers,
 * three size packs, last sequence 22, and byte 28 = 0x09 -- EBU for English,
 * matching the "Language 0 'English'" that cd-info reported independently.
 */
#ifndef CD_TEXT_H
#define CD_TEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CD_TEXT_PACK_BYTES   18u
#define CD_TEXT_HEADER_BYTES 4u

/* Pack types this decoder knows by name. */
#define CD_TEXT_PACK_TITLE     0x80u
#define CD_TEXT_PACK_PERFORMER 0x81u
#define CD_TEXT_PACK_SIZE      0x8fu

/* The spec's ceiling: 3640 packs. 3640 * 18 = 65520, which clears the
 * 65535-byte transfer limit by fifteen bytes -- see cd_read.h for why going
 * over that limit is silent rather than an error. */
#define CD_TEXT_MAX_PACKS 3640u

/* Longest single text item kept. The spec allows 160 characters per item. */
#define CD_TEXT_ITEM_MAX 161u

/*
 * Storage for the decoded strings.
 *
 * One arena rather than a fixed array of fixed-length strings: 99 tracks x 2
 * fields x 161 bytes would be 31 kB to hold the 228 bytes this disc actually
 * uses. Items are NUL-terminated inside the arena and referenced by offset,
 * with offset 0 reserved as the empty string, so "absent" needs no separate
 * flag and every accessor can return a usable `const char *`.
 */
#define CD_TEXT_ARENA_BYTES 1536u
#define CD_TEXT_MAX_TRACKS  100u /* index by track number, 1..99 */

typedef struct {
    uint16_t title;     /* offset into `arena`; 0 means absent */
    uint16_t performer;
} cd_text_item_t;

typedef struct {
    char     arena[CD_TEXT_ARENA_BYTES];
    uint16_t arena_used;

    cd_text_item_t disc;
    cd_text_item_t track[CD_TEXT_MAX_TRACKS];

    uint8_t charset;   /* SIZE_INFO byte 0 */
    uint8_t language;  /* SIZE_INFO byte 28, for the block parsed */
    uint8_t first_track;
    uint8_t last_track;

    /* Diagnostics. `bad_crc` and `dropped` are the honest ones: a dropped
     * pack corrupts the stream around it, so a non-zero count means the
     * strings may be wrong, not merely incomplete. */
    uint16_t packs_seen;
    uint16_t packs_used;
    uint16_t bad_crc;
    uint16_t truncated;
    bool     arena_full;
} cd_text_t;

/* CRC-16/CCITT as CD-Text stores it: polynomial 0x1021, zero seed, over the
 * first 16 bytes of the pack, result inverted. Compare against bytes 16..17
 * read big-endian. */
uint16_t cd_text_crc(const uint8_t *pack);

/* True when the pack's stored CRC matches. Some pressings leave the CRC zero
 * rather than computing it, so an all-zero CRC is accepted: rejecting those
 * discs would lose text that is otherwise perfectly good. */
bool cd_text_pack_crc_ok(const uint8_t *pack);

/*
 * Length of the pack area in a format 5 reply, from its 4-byte header.
 *
 * `got` is how many bytes the drive actually returned, which bounds the
 * answer: a header claiming more than arrived cannot be trusted over the
 * transfer. Returns 0 when there is no CD-Text, and always a multiple of 18.
 */
size_t cd_text_payload_bytes(const uint8_t *resp, size_t got);

void cd_text_init(cd_text_t *t);

/*
 * Decode `bytes` of packs (not including the 4-byte header) for one block,
 * which is a language. Block 0 is the first and the only one most discs have.
 *
 * Returns true when at least one text item was recovered.
 */
bool cd_text_parse(cd_text_t *t, const uint8_t *packs, size_t bytes,
                   uint8_t block);

/* Accessors. Never NULL: an absent item reads as "". */
const char *cd_text_disc_title(const cd_text_t *t);
const char *cd_text_disc_performer(const cd_text_t *t);
const char *cd_text_track_title(const cd_text_t *t, uint8_t track);
const char *cd_text_track_performer(const cd_text_t *t, uint8_t track);

/* True when anything at all was decoded. */
bool cd_text_present(const cd_text_t *t);

/* Human-readable character-set and language names, for the console. */
const char *cd_text_charset_str(uint8_t charset);
const char *cd_text_language_str(uint8_t language);

#endif
