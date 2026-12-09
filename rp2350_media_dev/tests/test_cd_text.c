/*
 * Host tests for cd_text, built around a fixture that reproduces a real disc.
 *
 * The fixture is the Rammstein "Reise, Reise" pressing whose reply the
 * firmware captured: 418 bytes, 23 packs, twelve title items and twelve
 * performer items plus SIZE_INFO. Its strings are the ones `cd-info` printed
 * for the same disc, read independently through the same drive, so the
 * expectations here are not this decoder's own output written down.
 *
 * The encoder below deliberately computes ID2 the way a pressing plant does
 * -- the track whose item the pack *starts* in -- because that is the whole
 * trap. Attributing a pack's text to its ID2 decodes this disc wrongly, and a
 * fixture that set ID2 per pack-contents would hide the bug it exists to
 * catch.
 */
#include <string.h>

#include "cd_text.h"
#include "test_util.h"

/* --- The disc ----------------------------------------------------------- */

/* Index 0 is the disc-level item, 1..11 the tracks. */
static const char *const TITLES[12] = {
    "Reise, Reise", "Reise, Reise", "Mein Teil", "Dalai Lama", "Keine Lust",
    "Los", "Amerika", "Moskau", "Morgenstern", "Stein um Stein", "Ohne Dich",
    "Amour",
};
static const char *const PERFORMERS[12] = {
    "RAMMSTEIN", "RAMMSTEIN", "RAMMSTEIN", "RAMMSTEIN", "RAMMSTEIN",
    "RAMMSTEIN", "RAMMSTEIN", "RAMMSTEIN", "RAMMSTEIN", "RAMMSTEIN",
    "RAMMSTEIN", "RAMMSTEIN",
};

/* --- A pack encoder ----------------------------------------------------- */

static void put_crc(uint8_t *pack) {
    uint16_t crc = cd_text_crc(pack);
    pack[16] = (uint8_t)(crc >> 8);
    pack[17] = (uint8_t)(crc & 0xffu);
}

/*
 * Emit the NUL-separated stream for one pack type, 12 payload bytes at a
 * time, filling ID2 with the track owning the item each pack begins in and
 * ID4 with that pack's character position inside it.
 */
static size_t encode_stream(uint8_t type, const char *const *items, unsigned n,
                            uint8_t block, uint8_t *out, uint8_t *seq) {
    uint8_t  payload[12];
    unsigned fill = 0;
    uint8_t  start_track = 0;
    uint8_t  start_pos = 0;
    bool     have_start = false;
    size_t   written = 0;

    for (unsigned item = 0; item < n; item++) {
        const char *s = items[item];
        size_t len = strlen(s) + 1u; /* the NUL belongs to the stream */
        for (size_t c = 0; c < len; c++) {
            if (!have_start) {
                start_track = (uint8_t)item;
                start_pos = (uint8_t)(c > 15u ? 15u : c);
                have_start = true;
            }
            payload[fill++] = (uint8_t)s[c]; /* s[strlen] is the NUL */
            if (fill == 12u) {
                uint8_t *p = &out[written];
                memset(p, 0, CD_TEXT_PACK_BYTES);
                p[0] = type;
                p[1] = start_track;
                p[2] = (*seq)++;
                p[3] = (uint8_t)((block << 4) | start_pos);
                memcpy(&p[4], payload, 12u);
                put_crc(p);
                written += CD_TEXT_PACK_BYTES;
                fill = 0;
                have_start = false;
            }
        }
    }
    /* A real stream is zero-padded to a pack boundary. The disc fixture needs
     * no padding, which test_fixture_matches_the_hardware_capture() asserts
     * by byte count; the robustness fixtures below do. */
    if (fill > 0u) {
        while (fill < 12u) {
            payload[fill++] = 0u;
        }
        uint8_t *p = &out[written];
        memset(p, 0, CD_TEXT_PACK_BYTES);
        p[0] = type;
        p[1] = start_track;
        p[2] = (*seq)++;
        p[3] = (uint8_t)((block << 4) | start_pos);
        memcpy(&p[4], payload, 12u);
        put_crc(p);
        written += CD_TEXT_PACK_BYTES;
    }
    return written;
}

static size_t encode_size_info(uint8_t block, uint8_t *out, uint8_t *seq) {
    uint8_t info[36];
    memset(info, 0, sizeof(info));
    info[0] = 0x00;  /* ISO 8859-1 / ASCII */
    info[1] = 1u;    /* first track */
    info[2] = 11u;   /* last track */
    info[4] = 10u;   /* ten 0x80 packs */
    info[5] = 10u;   /* ten 0x81 packs */
    info[19] = 3u;   /* three 0x8f packs */
    info[20] = 22u;  /* last sequence number in block 0 */
    /* Byte 28 + block: the language codes are an array indexed by block, so a
     * disc whose text lives in block 1 declares its language at byte 29. */
    info[28u + block] = 0x09; /* English */

    size_t written = 0;
    for (unsigned i = 0; i < 3u; i++) {
        uint8_t *p = &out[written];
        memset(p, 0, CD_TEXT_PACK_BYTES);
        p[0] = CD_TEXT_PACK_SIZE;
        p[1] = (uint8_t)i;
        p[2] = (*seq)++;
        p[3] = (uint8_t)(block << 4);
        memcpy(&p[4], &info[i * 12u], 12u);
        put_crc(p);
        written += CD_TEXT_PACK_BYTES;
    }
    return written;
}

static size_t build_disc(uint8_t *out, uint8_t block) {
    uint8_t seq = 0;
    size_t n = 0;
    n += encode_stream(CD_TEXT_PACK_TITLE, TITLES, 12u, block, &out[n], &seq);
    n += encode_stream(CD_TEXT_PACK_PERFORMER, PERFORMERS, 12u, block,
                       &out[n], &seq);
    n += encode_size_info(block, &out[n], &seq);
    return n;
}

/* --- Tests -------------------------------------------------------------- */

static void test_fixture_matches_the_hardware_capture(void) {
    static uint8_t packs[4096];
    size_t n = build_disc(packs, 0u);

    /* The firmware reported "418 bytes, 23 packs" for this disc. 23 * 18 is
     * 414, and 414 + the 4-byte header is 418. If the encoder here does not
     * reproduce those numbers it is not reproducing the disc. */
    CHECK_EQ(n, 414u);
    CHECK_EQ(n / CD_TEXT_PACK_BYTES, 23u);
    CHECK_EQ(n + CD_TEXT_HEADER_BYTES, 418u);
}

static void test_the_id2_trap(void) {
    static uint8_t packs[4096];
    (void)build_disc(packs, 0u);

    /*
     * Pack 2 is the one the hardware printed as
     *   80 TITLE trk 1 seq 2 blk 0b |e.Mein Teil.|
     * It carries the last character of track 1's title, a NUL, the whole of
     * track 2's title, and another NUL -- while its ID2 says 1. This asserts
     * the fixture really does encode that, so the decoder test below is
     * testing the trap and not a convenient simplification of it.
     */
    const uint8_t *p = &packs[2u * CD_TEXT_PACK_BYTES];
    CHECK_EQ(p[0], CD_TEXT_PACK_TITLE);
    CHECK_EQ(p[1], 1u);                /* ID2: starts in track 1 */
    CHECK_EQ(p[2], 2u);                /* sequence */
    CHECK_EQ(p[3], 0x0bu);             /* block 0, character position 11 */
    CHECK_EQ(p[4], (uint8_t)'e');
    CHECK_EQ(p[5], 0u);
    CHECK(memcmp(&p[6], "Mein Teil", 9) == 0);
    CHECK_EQ(p[15], 0u);
}

static void test_decodes_the_disc(void) {
    static uint8_t packs[4096];
    size_t n = build_disc(packs, 0u);

    cd_text_t t;
    cd_text_init(&t);
    CHECK(cd_text_parse(&t, packs, n, 0u));

    /* Exactly what cd-info printed for this disc. */
    CHECK_STR_EQ(cd_text_disc_title(&t), "Reise, Reise");
    CHECK_STR_EQ(cd_text_disc_performer(&t), "RAMMSTEIN");
    for (uint8_t tr = 1; tr <= 11u; tr++) {
        CHECK_STR_EQ(cd_text_track_title(&t, tr), TITLES[tr]);
        CHECK_STR_EQ(cd_text_track_performer(&t, tr), "RAMMSTEIN");
    }

    /* Nothing invented beyond the last track. */
    CHECK_STR_EQ(cd_text_track_title(&t, 12u), "");
    CHECK_STR_EQ(cd_text_track_performer(&t, 12u), "");
    CHECK_STR_EQ(cd_text_track_title(&t, 99u), "");

    /* SIZE_INFO, as decoded from the same three packs the hardware showed. */
    CHECK_EQ(t.charset, 0x00u);
    CHECK_EQ(t.first_track, 1u);
    CHECK_EQ(t.last_track, 11u);
    CHECK_EQ(t.language, 0x09u);
    CHECK_STR_EQ(cd_text_charset_str(t.charset), "ISO 8859-1 / ASCII");
    CHECK_STR_EQ(cd_text_language_str(t.language), "English");

    CHECK_EQ(t.packs_seen, 23u);
    CHECK_EQ(t.packs_used, 23u);
    CHECK_EQ(t.bad_crc, 0u);
    CHECK_EQ(t.truncated, 0u);
    CHECK(!t.arena_full);
    CHECK(cd_text_present(&t));

    /* 228 bytes of strings plus a NUL each plus the reserved byte at 0. The
     * two identical titles are stored twice: deduplicating would save 13
     * bytes and cost a comparison per item on a 1.5 kB arena. */
    CHECK_EQ(t.arena_used, 1u + 108u + 12u + 108u + 12u);
}

static void test_crc(void) {
    static uint8_t packs[4096];
    (void)build_disc(packs, 0u);

    for (unsigned i = 0; i < 23u; i++) {
        CHECK(cd_text_pack_crc_ok(&packs[i * CD_TEXT_PACK_BYTES]));
    }

    /* Flip one payload bit: the stored CRC must no longer match. */
    uint8_t spoiled[CD_TEXT_PACK_BYTES];
    memcpy(spoiled, packs, sizeof(spoiled));
    spoiled[7] ^= 0x01u;
    CHECK(!cd_text_pack_crc_ok(spoiled));

    /* A zero CRC is accepted: some pressings never computed one, and
     * rejecting them would throw away good text. */
    memcpy(spoiled, packs, sizeof(spoiled));
    spoiled[16] = 0u;
    spoiled[17] = 0u;
    CHECK(cd_text_pack_crc_ok(spoiled));

    /* The CRC is over the header too, not only the payload. */
    memcpy(spoiled, packs, sizeof(spoiled));
    spoiled[1] ^= 0x01u;
    CHECK(!cd_text_pack_crc_ok(spoiled));
}

static void test_a_bad_pack_is_dropped_and_the_stream_resyncs(void) {
    static uint8_t packs[4096];
    size_t n = build_disc(packs, 0u);

    /* Spoil pack 3, which holds "Dalai Lama" and the "K" of "Keine Lust". */
    packs[3u * CD_TEXT_PACK_BYTES + 5u] ^= 0x40u;

    cd_text_t t;
    cd_text_init(&t);
    CHECK(cd_text_parse(&t, packs, n, 0u));
    CHECK_EQ(t.bad_crc, 1u);
    CHECK_EQ(t.packs_used, 22u);

    /* Everything before the damage survives. */
    CHECK_STR_EQ(cd_text_track_title(&t, 1u), "Reise, Reise");
    CHECK_STR_EQ(cd_text_track_title(&t, 2u), "Mein Teil");

    /* Track 3's title is gone, which is honest -- the bytes are gone. */
    CHECK_STR_EQ(cd_text_track_title(&t, 3u), "");

    /*
     * And the stream picks itself up again: pack 4 begins inside track 4's
     * title, so that one item stays damaged ("eine Lust"), but ID2 puts it on
     * the right track and tracks 5 onward are intact. Without the resync a
     * single bad pack would shift every later title by one track.
     */
    CHECK_STR_EQ(cd_text_track_title(&t, 4u), "eine Lust");
    CHECK_STR_EQ(cd_text_track_title(&t, 5u), "Los");
    CHECK_STR_EQ(cd_text_track_title(&t, 11u), "Amour");
    CHECK_STR_EQ(cd_text_track_performer(&t, 11u), "RAMMSTEIN");
}

static void test_other_blocks_are_ignored(void) {
    static uint8_t packs[4096];
    size_t n = build_disc(packs, 1u); /* the whole disc in block 1 */

    cd_text_t t;
    cd_text_init(&t);
    CHECK(!cd_text_parse(&t, packs, n, 0u));
    CHECK_EQ(t.packs_seen, 23u);
    CHECK_EQ(t.packs_used, 0u);
    CHECK_STR_EQ(cd_text_disc_title(&t), "");
    CHECK(!cd_text_present(&t));

    /* Asking for block 1 finds it. */
    cd_text_init(&t);
    CHECK(cd_text_parse(&t, packs, n, 1u));
    CHECK_STR_EQ(cd_text_disc_title(&t), "Reise, Reise");
    CHECK_EQ(t.language, 0x09u);
}

static void test_payload_bytes_from_the_header(void) {
    uint8_t resp[32];
    memset(resp, 0, sizeof(resp));

    /* This disc: the header said 416, so the payload is 414. */
    resp[0] = 0x01;
    resp[1] = 0xa0; /* 416 */
    CHECK_EQ(cd_text_payload_bytes(resp, 418u), 414u);

    /* A header claiming more than arrived is clamped to the transfer. */
    CHECK_EQ(cd_text_payload_bytes(resp, 40u), 36u);

    /* Not a multiple of 18: floor it rather than walking off the end. */
    CHECK_EQ(cd_text_payload_bytes(resp, 30u), 18u);

    /* No CD-Text: a length of 2 is the two reserved bytes and nothing else. */
    resp[0] = 0x00;
    resp[1] = 0x02;
    CHECK_EQ(cd_text_payload_bytes(resp, 418u), 0u);

    /* Degenerate headers. */
    resp[1] = 0x00;
    CHECK_EQ(cd_text_payload_bytes(resp, 418u), 0u);
    CHECK_EQ(cd_text_payload_bytes(resp, 3u), 0u);
    CHECK_EQ(cd_text_payload_bytes(NULL, 418u), 0u);
}

static void test_robustness(void) {
    cd_text_t t;

    /* No packs at all. */
    cd_text_init(&t);
    CHECK(!cd_text_parse(&t, (const uint8_t *)"", 0u, 0u));
    CHECK(!cd_text_present(&t));
    CHECK_STR_EQ(cd_text_disc_title(&t), "");

    /* NULL arguments must not crash. */
    CHECK(!cd_text_parse(NULL, (const uint8_t *)"", 0u, 0u));
    CHECK(!cd_text_parse(&t, NULL, 18u, 0u));
    CHECK_STR_EQ(cd_text_disc_title(NULL), "");
    CHECK_STR_EQ(cd_text_track_title(NULL, 1u), "");
    CHECK_STR_EQ(cd_text_track_title(&t, 0u), "");
    CHECK(!cd_text_present(NULL));

    /*
     * An item longer than the spec allows is truncated, not overflowed. The
     * stream is one 400-character item, so the decoder must clamp at
     * CD_TEXT_ITEM_MAX and count it.
     */
    static char huge[401];
    memset(huge, 'x', sizeof(huge) - 1u);
    huge[sizeof(huge) - 1u] = '\0';
    static const char *one[2];
    one[0] = huge;
    one[1] = "after";

    static uint8_t packs[4096];
    uint8_t seq = 0;
    size_t n = encode_stream(CD_TEXT_PACK_TITLE, one, 2u, 0u, packs, &seq);
    cd_text_init(&t);
    CHECK(cd_text_parse(&t, packs, n, 0u));
    CHECK_EQ(strlen(cd_text_disc_title(&t)), CD_TEXT_ITEM_MAX - 1u);
    CHECK_EQ(t.truncated, 1u);
    /* The item after the oversized one still lands on the right track. */
    CHECK_STR_EQ(cd_text_track_title(&t, 1u), "after");

    /* A stream that cannot fit the arena fails soft: later items are dropped
     * and the flag says so, rather than scribbling past the end. */
    static const char *many[64];
    static char filler[64][40];
    for (unsigned i = 0; i < 64u; i++) {
        memset(filler[i], 'y', 35u);
        filler[i][35] = '\0';
        many[i] = filler[i];
    }
    seq = 0;
    n = encode_stream(CD_TEXT_PACK_TITLE, many, 64u, 0u, packs, &seq);
    cd_text_init(&t);
    (void)cd_text_parse(&t, packs, n, 0u);
    CHECK(t.arena_full);
    CHECK(t.arena_used <= CD_TEXT_ARENA_BYTES);
}

int main(void) {
    test_fixture_matches_the_hardware_capture();
    test_the_id2_trap();
    test_decodes_the_disc();
    test_crc();
    test_a_bad_pack_is_dropped_and_the_stream_resyncs();
    test_other_blocks_are_ignored();
    test_payload_bytes_from_the_header();
    test_robustness();
    TEST_REPORT("cd_text");
}
