#include <string.h>

#include "cd_msf.h"
#include "cd_player.h"
#include "cd_toc.h"
#include "test_util.h"

/* Build a READ TOC format 0 response in LBA form, the way a drive would.
 * Same helper as test_cd_toc.c: going through the real parser rather than
 * filling in a cd_toc_t by hand means these tests exercise the lengths
 * cd_toc.c derives, which is where a span's end actually comes from. */
typedef struct {
    uint8_t number; /* CD_LEADOUT_TRACK for the lead-out */
    uint8_t control;
    int32_t lba;
} desc_t;

static size_t build_toc(uint8_t *buf, uint8_t first, uint8_t last,
                        const desc_t *descs, size_t n) {
    size_t total = CD_TOC_HEADER_BYTES + CD_TOC_DESCRIPTOR_BYTES * n;
    uint16_t data_len = (uint16_t)(total - 2u);
    buf[0] = (uint8_t)(data_len >> 8);
    buf[1] = (uint8_t)(data_len & 0xff);
    buf[2] = first;
    buf[3] = last;
    for (size_t i = 0; i < n; i++) {
        uint8_t *d = &buf[CD_TOC_HEADER_BYTES + CD_TOC_DESCRIPTOR_BYTES * i];
        uint32_t lba = (uint32_t)descs[i].lba;
        d[0] = 0;
        d[1] = (uint8_t)((0x1u << 4) | (descs[i].control & 0x0fu)); /* ADR=1 */
        d[2] = descs[i].number;
        d[3] = 0;
        d[4] = (uint8_t)(lba >> 24);
        d[5] = (uint8_t)(lba >> 16);
        d[6] = (uint8_t)(lba >> 8);
        d[7] = (uint8_t)(lba);
    }
    return total;
}

static void parse(const desc_t *descs, size_t n, uint8_t first, uint8_t last,
                  cd_toc_t *out) {
    uint8_t buf[CD_TOC_MAX_BYTES];
    size_t len = build_toc(buf, first, last, descs, n);
    CHECK_EQ(cd_toc_parse(buf, len, out), CD_TOC_OK);
}

/*
 * The actual test disc, as M2 read it off the drive and M3 verified
 * byte-for-byte (docs/progress.md). Using the real addresses rather than
 * round invented ones means the span and offset arithmetic is checked against
 * a TOC that is known to close exactly on its lead-out.
 */
static const desc_t real_disc[] = {
    {1, 0x00, 0},       {2, 0x00, 18837},   {3, 0x00, 39267},
    {4, 0x00, 64654},   {5, 0x00, 81374},   {6, 0x00, 101258},
    {7, 0x00, 118265},  {8, 0x00, 137488},  {9, 0x00, 155479},
    {10, 0x00, 173201}, {11, 0x00, 193618}, {CD_LEADOUT_TRACK, 0x00, 215435},
};
#define REAL_LEADOUT 215435u

static void test_real_disc_navigation(void) {
    cd_toc_t toc;
    parse(real_disc, 12, 1, 11, &toc);

    CHECK_EQ(cd_player_first_audio(&toc), 1);
    CHECK_EQ(cd_player_last_audio(&toc), 11);

    /* The whole chain, forwards and backwards. */
    for (uint8_t t = 1; t <= 10; t++) {
        CHECK_EQ(cd_player_next_audio(&toc, t), t + 1);
    }
    CHECK_EQ(cd_player_next_audio(&toc, 11), CD_PLAYER_NO_TRACK);
    for (uint8_t t = 2; t <= 11; t++) {
        CHECK_EQ(cd_player_prev_audio(&toc, t), t - 1);
    }
    CHECK_EQ(cd_player_prev_audio(&toc, 1), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_prev_audio(&toc, 0), CD_PLAYER_NO_TRACK);

    /* next from 0 is the first track, which is how `play` with no argument
     * starts the disc. 255 must not wrap round to it. */
    CHECK_EQ(cd_player_next_audio(&toc, 0), 1);
    CHECK_EQ(cd_player_next_audio(&toc, 255), CD_PLAYER_NO_TRACK);
}

static void test_real_disc_spans(void) {
    cd_toc_t toc;
    parse(real_disc, 12, 1, 11, &toc);

    /* Every track on an all-audio disc plays to the lead-out: the tracks are
     * contiguous, so there is nothing to stop the span early. */
    for (uint8_t t = 1; t <= 11; t++) {
        uint32_t start = 0, end = 0;
        CHECK(cd_player_span(&toc, t, &start, &end));
        CHECK_EQ(start, (uint32_t)real_disc[t - 1].lba);
        CHECK_EQ(end, REAL_LEADOUT);
    }

    /* Track 0 and track 12 do not exist. */
    CHECK(!cd_player_span(&toc, 0, NULL, NULL));
    CHECK(!cd_player_span(&toc, 12, NULL, NULL));

    /* The out parameters are optional. */
    uint32_t only_end = 0;
    CHECK(cd_player_span(&toc, 11, NULL, &only_end));
    CHECK_EQ(only_end, REAL_LEADOUT);
}

/*
 * Every sector on the disc maps to the right track, and its offset is
 * consistent with the track start. This is the check that would catch an
 * off-by-one at a boundary, which is the bug this module exists to prevent --
 * and there are eleven boundaries to get wrong.
 */
static void test_real_disc_every_sector(void) {
    cd_toc_t toc;
    parse(real_disc, 12, 1, 11, &toc);

    uint8_t expect = 1;
    uint32_t mismatches = 0;
    uint32_t offset_errors = 0;

    for (uint32_t lba = 0; lba < REAL_LEADOUT; lba++) {
        /* Advance the expected track as each boundary is crossed. */
        while (expect < 11 && lba >= (uint32_t)real_disc[expect].lba) {
            expect++;
        }
        if (cd_player_track_at(&toc, lba) != expect) {
            mismatches++;
        }
        uint32_t want_off = lba - (uint32_t)real_disc[expect - 1].lba;
        if (cd_player_track_offset(&toc, expect, lba) != want_off) {
            offset_errors++;
        }
    }
    CHECK_EQ(mismatches, 0);
    CHECK_EQ(offset_errors, 0);

    /* The lead-out itself is not on any track, nor is anything past it. */
    CHECK_EQ(cd_player_track_at(&toc, REAL_LEADOUT), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_track_at(&toc, REAL_LEADOUT + 1), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_track_at(&toc, 0xffffffffu), CD_PLAYER_NO_TRACK);

    /* Boundaries, stated explicitly as well as swept, because an exhaustive
     * loop that is itself wrong fails quietly. */
    CHECK_EQ(cd_player_track_at(&toc, 18836), 1);
    CHECK_EQ(cd_player_track_at(&toc, 18837), 2);
    CHECK_EQ(cd_player_track_at(&toc, 193617), 10);
    CHECK_EQ(cd_player_track_at(&toc, 193618), 11);
    CHECK_EQ(cd_player_track_at(&toc, REAL_LEADOUT - 1), 11);
}

static void test_offset_edges(void) {
    cd_toc_t toc;
    parse(real_disc, 12, 1, 11, &toc);

    /* Before the track: zero, not a huge unsigned wrap. */
    CHECK_EQ(cd_player_track_offset(&toc, 5, 0), 0);
    CHECK_EQ(cd_player_track_offset(&toc, 5, 81373), 0);
    CHECK_EQ(cd_player_track_offset(&toc, 5, 81374), 0);
    CHECK_EQ(cd_player_track_offset(&toc, 5, 81375), 1);

    /* Past the end: clamped to the length, so the console cannot print a
     * time longer than the track it claims to be playing. */
    uint32_t len5 = cd_player_track_length(&toc, 5);
    CHECK_EQ(len5, 19884);
    CHECK_EQ(cd_player_track_offset(&toc, 5, 81374 + len5), len5);
    CHECK_EQ(cd_player_track_offset(&toc, 5, 81374 + len5 + 5000), len5);
    CHECK_EQ(cd_player_track_offset(&toc, 5, 0xffffffffu), len5);

    /* A track that does not exist has no length and no offset. */
    CHECK_EQ(cd_player_track_length(&toc, 12), 0);
    CHECK_EQ(cd_player_track_offset(&toc, 12, 100000), 0);

    /* The lengths close exactly on the lead-out -- the same invariant M2
     * checked on hardware, restated here so a change to cd_toc.c that broke
     * it would fail a host test rather than a listening test. */
    uint32_t total = 0;
    for (uint8_t t = 1; t <= 11; t++) {
        total += cd_player_track_length(&toc, t);
    }
    CHECK_EQ(total, REAL_LEADOUT);
}

/* --- CD-Extra: audio tracks then a data track. Very common. --- */
static const desc_t cd_extra[] = {
    {1, 0x00, 0},
    {2, 0x00, 20000},
    {3, 0x00, 45000},
    {4, 0x04, 70000}, /* data */
    {CD_LEADOUT_TRACK, 0x04, 120000},
};

static void test_cd_extra(void) {
    cd_toc_t toc;
    parse(cd_extra, 5, 1, 4, &toc);

    CHECK_EQ(cd_player_first_audio(&toc), 1);
    CHECK_EQ(cd_player_last_audio(&toc), 3);
    /* Three audio tracks, and the last one is numbered 3: on this disc the
     * count and the last number agree. test_audio_count() covers the discs
     * where they do not. */
    CHECK_EQ(cd_player_audio_count(&toc), 3);
    CHECK_EQ(cd_player_next_audio(&toc, 3), CD_PLAYER_NO_TRACK);

    /* The span must stop at the data track, not run into it. Playing a data
     * track as CD-DA is full-scale noise. */
    uint32_t start = 0, end = 0;
    CHECK(cd_player_span(&toc, 1, &start, &end));
    CHECK_EQ(start, 0);
    CHECK_EQ(end, 70000);
    CHECK(cd_player_span(&toc, 3, &start, &end));
    CHECK_EQ(start, 45000);
    CHECK_EQ(end, 70000);

    /* The data track is not playable at all. */
    CHECK(!cd_player_span(&toc, 4, NULL, NULL));
    CHECK_EQ(cd_player_track_at(&toc, 70000), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_track_at(&toc, 69999), 3);
}

/* --- Mixed mode: a data track first, audio after it. --- */
static const desc_t data_first[] = {
    {1, 0x04, 0}, /* data */
    {2, 0x00, 30000},
    {3, 0x00, 55000},
    {CD_LEADOUT_TRACK, 0x00, 90000},
};

static void test_data_first(void) {
    cd_toc_t toc;
    parse(data_first, 4, 1, 3, &toc);

    CHECK_EQ(cd_player_first_audio(&toc), 2);
    CHECK_EQ(cd_player_last_audio(&toc), 3);
    CHECK_EQ(cd_player_prev_audio(&toc, 2), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_next_audio(&toc, 1), 2);

    uint32_t start = 0, end = 0;
    CHECK(cd_player_span(&toc, 2, &start, &end));
    CHECK_EQ(start, 30000);
    CHECK_EQ(end, 90000);
    CHECK(!cd_player_span(&toc, 1, NULL, NULL));
}

/* --- A data track in the middle: the span must break on both sides. --- */
static const desc_t data_middle[] = {
    {1, 0x00, 0},
    {2, 0x04, 20000}, /* data */
    {3, 0x00, 50000},
    {4, 0x00, 70000},
    {CD_LEADOUT_TRACK, 0x00, 100000},
};

static void test_data_middle(void) {
    cd_toc_t toc;
    parse(data_middle, 5, 1, 4, &toc);

    uint32_t start = 0, end = 0;
    CHECK(cd_player_span(&toc, 1, &start, &end));
    CHECK_EQ(start, 0);
    CHECK_EQ(end, 20000); /* stops before the data track */

    CHECK(cd_player_span(&toc, 3, &start, &end));
    CHECK_EQ(start, 50000);
    CHECK_EQ(end, 100000); /* 3 and 4 are contiguous, so both play */

    /* `next` steps over the data track rather than stopping at it. */
    CHECK_EQ(cd_player_next_audio(&toc, 1), 3);
    CHECK_EQ(cd_player_prev_audio(&toc, 3), 1);
}

/*
 * A TOC with no lead-out descriptor: cd_toc.c cannot derive the last track's
 * length, so it is 0. That must not look like a track that ends instantly.
 */
static const desc_t no_leadout[] = {
    {1, 0x00, 0},
    {2, 0x00, 20000},
    {3, 0x00, 50000},
};

static void test_no_leadout(void) {
    cd_toc_t toc;
    parse(no_leadout, 3, 1, 3, &toc);
    CHECK(!toc.has_leadout);
    CHECK_EQ(cd_player_track_length(&toc, 3), 0);

    /* Track 3 is unplayable, so it is neither the last audio track nor a
     * destination for `next`, and asking for its span fails rather than
     * returning an empty one. */
    CHECK_EQ(cd_player_last_audio(&toc), 2);
    CHECK_EQ(cd_player_next_audio(&toc, 2), CD_PLAYER_NO_TRACK);
    CHECK(!cd_player_span(&toc, 3, NULL, NULL));

    /* And the span for track 1 stops at the end of track 2, because the
     * contiguity walk will not step onto an unplayable track. */
    uint32_t start = 0, end = 0;
    CHECK(cd_player_span(&toc, 1, &start, &end));
    CHECK_EQ(start, 0);
    CHECK_EQ(end, 50000);

    CHECK_EQ(cd_player_track_at(&toc, 50000), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_track_at(&toc, 49999), 2);
}

/* --- A single-track disc, the smallest playable case. --- */
static void test_single_track(void) {
    static const desc_t one[] = {
        {1, 0x00, 0},
        {CD_LEADOUT_TRACK, 0x00, 1000},
    };
    cd_toc_t toc;
    parse(one, 2, 1, 1, &toc);

    CHECK_EQ(cd_player_first_audio(&toc), 1);
    CHECK_EQ(cd_player_last_audio(&toc), 1);
    CHECK_EQ(cd_player_next_audio(&toc, 1), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_prev_audio(&toc, 1), CD_PLAYER_NO_TRACK);

    uint32_t start = 0, end = 0;
    CHECK(cd_player_span(&toc, 1, &start, &end));
    CHECK_EQ(start, 0);
    CHECK_EQ(end, 1000);
}

/* --- A disc with no audio at all: every answer is "none", not a crash. --- */
static void test_data_only(void) {
    static const desc_t data_only[] = {
        {1, 0x04, 0},
        {CD_LEADOUT_TRACK, 0x04, 100000},
    };
    cd_toc_t toc;
    parse(data_only, 2, 1, 1, &toc);

    CHECK_EQ(cd_player_first_audio(&toc), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_last_audio(&toc), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_next_audio(&toc, 0), CD_PLAYER_NO_TRACK);
    CHECK(!cd_player_span(&toc, 1, NULL, NULL));
    CHECK_EQ(cd_player_track_at(&toc, 0), CD_PLAYER_NO_TRACK);
}

static void test_prev_target(void) {
    cd_toc_t toc;
    parse(real_disc, 12, 1, 11, &toc);

    /* At or near the start of a track, `previous` goes back a track. */
    CHECK_EQ(cd_player_prev_target(&toc, 5, 0), 4);
    CHECK_EQ(cd_player_prev_target(&toc, 5, 1), 4);
    CHECK_EQ(cd_player_prev_target(&toc, 5, CD_PLAYER_RESTART_SECTORS), 4);

    /* Past the restart threshold it restarts the current track instead. */
    CHECK_EQ(cd_player_prev_target(&toc, 5, CD_PLAYER_RESTART_SECTORS + 1), 5);
    CHECK_EQ(cd_player_prev_target(&toc, 5, 10000), 5);

    /* The threshold is three seconds of audio. */
    CHECK_EQ(CD_PLAYER_RESTART_SECTORS, 3 * CD_SECTORS_PER_SECOND);
    CHECK_EQ(cd_sectors_to_ms(CD_PLAYER_RESTART_SECTORS), 3000);

    /* On the first audio track there is nowhere further back, so the control
     * restarts the track rather than doing nothing. */
    CHECK_EQ(cd_player_prev_target(&toc, 1, 0), 1);
    CHECK_EQ(cd_player_prev_target(&toc, 1, 100000), 1);

    /* An unplayable track has no answer. */
    CHECK_EQ(cd_player_prev_target(&toc, 0, 0), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_prev_target(&toc, 12, 0), CD_PLAYER_NO_TRACK);

    /* Across a data track, `previous` skips it in both roles. */
    cd_toc_t mid;
    parse(data_middle, 5, 1, 4, &mid);
    CHECK_EQ(cd_player_prev_target(&mid, 3, 0), 1);
    CHECK_EQ(cd_player_prev_target(&mid, 3, 10000), 3);
}

/* A NULL TOC is what every one of these is called with before a disc is
 * read, so none of them may dereference it. */
static void test_null_toc(void) {
    CHECK_EQ(cd_player_first_audio(NULL), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_last_audio(NULL), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_next_audio(NULL, 1), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_prev_audio(NULL, 5), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_prev_target(NULL, 5, 0), CD_PLAYER_NO_TRACK);
    CHECK(!cd_player_span(NULL, 1, NULL, NULL));
    CHECK_EQ(cd_player_track_at(NULL, 0), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_track_length(NULL, 1), 0);
    CHECK_EQ(cd_player_track_offset(NULL, 1, 0), 0);
}

/* An empty TOC -- what a failed parse leaves behind -- must behave like a
 * disc with no tracks rather than like uninitialised memory. */
static void test_empty_toc(void) {
    cd_toc_t toc;
    memset(&toc, 0, sizeof(toc));
    CHECK_EQ(cd_player_first_audio(&toc), CD_PLAYER_NO_TRACK);
    CHECK_EQ(cd_player_last_audio(&toc), CD_PLAYER_NO_TRACK);
    CHECK(!cd_player_span(&toc, 1, NULL, NULL));
    CHECK_EQ(cd_player_track_at(&toc, 0), CD_PLAYER_NO_TRACK);
}

/* The count of audio tracks is not the last audio track's number. A display
 * that shows "TRACK 3 OF 2" is reporting one of these as the other. */
static void test_audio_count(void) {
    cd_toc_t toc;

    CHECK_EQ(cd_player_audio_count(NULL), 0);

    parse(real_disc, 12, 1, 11, &toc);
    CHECK_EQ(cd_player_audio_count(&toc), 11);
    CHECK_EQ(cd_player_last_audio(&toc), 11);

    /* A data track first: two audio tracks, but the last is numbered 3. */
    parse(data_first, 4, 1, 3, &toc);
    CHECK_EQ(cd_player_audio_count(&toc), 2);
    CHECK_EQ(cd_player_last_audio(&toc), 3);

    /* A data track in the middle: three audio tracks numbered 1, 2 and 4. */
    parse(data_middle, 5, 1, 4, &toc);
    CHECK_EQ(cd_player_audio_count(&toc), 3);
    CHECK_EQ(cd_player_last_audio(&toc), 4);

    /* A data-only disc has none, so the display shows NO AUDIO rather than
     * "TRACK 0 OF 0" over an empty transport. */
    static const desc_t only_data[] = {
        {1, 0x04, 0},
        {CD_LEADOUT_TRACK, 0x04, 50000},
    };
    parse(only_data, 2, 1, 1, &toc);
    CHECK_EQ(cd_player_audio_count(&toc), 0);
    CHECK_EQ(cd_player_first_audio(&toc), CD_PLAYER_NO_TRACK);
}

int main(void) {
    test_real_disc_navigation();
    test_real_disc_spans();
    test_real_disc_every_sector();
    test_offset_edges();
    test_cd_extra();
    test_audio_count();
    test_data_first();
    test_data_middle();
    test_no_leadout();
    test_single_track();
    test_data_only();
    test_prev_target();
    test_null_toc();
    test_empty_toc();
    TEST_REPORT("cd_player");
}
