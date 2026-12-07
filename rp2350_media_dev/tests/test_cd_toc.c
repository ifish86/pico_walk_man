#include <string.h>

#include "cd_msf.h"
#include "cd_toc.h"
#include "test_util.h"

/* Build a READ TOC format 0 response in LBA form, the way a drive would. */
typedef struct {
    uint8_t number;  /* CD_LEADOUT_TRACK for the lead-out */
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

/* A plausible five-track audio CD. The lead-out is 215435, which is what the
 * test drive's READ CAPACITY reported, so the arithmetic is checked against a
 * real figure rather than an invented one. */
static const desc_t audio_disc[] = {
    {1, 0x00, 0},
    {2, 0x00, 18000},
    {3, 0x00, 42000},
    {4, 0x00, 91000},
    {5, 0x00, 150000},
    {CD_LEADOUT_TRACK, 0x00, 215435},
};

static void test_audio_disc(void) {
    uint8_t buf[CD_TOC_MAX_BYTES];
    size_t len = build_toc(buf, 1, 5, audio_disc, 6);

    cd_toc_t toc;
    CHECK_EQ(cd_toc_parse(buf, len, &toc), CD_TOC_OK);
    CHECK_EQ(toc.first_track, 1);
    CHECK_EQ(toc.last_track, 5);
    CHECK_EQ(toc.count, 5);
    CHECK(toc.has_leadout);
    CHECK_EQ(toc.leadout_lba, 215435);

    CHECK_EQ(toc.tracks[0].start_lba, 0);
    CHECK_EQ(toc.tracks[0].length_sectors, 18000);
    CHECK_EQ(toc.tracks[1].length_sectors, 42000 - 18000);
    CHECK_EQ(toc.tracks[2].length_sectors, 91000 - 42000);
    CHECK_EQ(toc.tracks[3].length_sectors, 150000 - 91000);
    /* The final track's length comes from the lead-out. */
    CHECK_EQ(toc.tracks[4].length_sectors, 215435 - 150000);

    /* ADR is the high nibble, control the low one: a parser that mixed them
     * up would read control 1 and call every track data. */
    CHECK_EQ(toc.tracks[0].adr, 1);
    CHECK_EQ(toc.tracks[0].control, 0);

    for (uint8_t i = 0; i < toc.count; i++) {
        CHECK(toc.tracks[i].is_audio);
    }
    CHECK_EQ(cd_toc_audio_count(&toc), 5);
    CHECK_EQ(cd_toc_audio_sectors(&toc), 215435);

    /* The whole disc should come to the lead-out, 47:52 at 75 sectors/s. */
    char mmss[8];
    cd_format_mmss(cd_toc_audio_sectors(&toc), mmss, sizeof(mmss));
    CHECK_STR_EQ(mmss, "47:52");
}

static void test_data_track_detection(void) {
    /* Mixed mode: track 1 is data, tracks 2 and 3 audio. */
    const desc_t mixed[] = {
        {1, CD_CONTROL_DATA_TRACK, 0},
        {2, 0x00, 50000},
        {3, 0x00, 100000},
        {CD_LEADOUT_TRACK, CD_CONTROL_DATA_TRACK, 150000},
    };
    uint8_t buf[CD_TOC_MAX_BYTES];
    size_t len = build_toc(buf, 1, 3, mixed, 4);

    cd_toc_t toc;
    CHECK_EQ(cd_toc_parse(buf, len, &toc), CD_TOC_OK);
    CHECK_EQ(toc.count, 3);
    CHECK(!toc.tracks[0].is_audio);
    CHECK(toc.tracks[1].is_audio);
    CHECK(toc.tracks[2].is_audio);
    CHECK_EQ(cd_toc_audio_count(&toc), 2);
    /* The data track must not be counted in the audio total. */
    CHECK_EQ(cd_toc_audio_sectors(&toc), (100000 - 50000) + (150000 - 100000));

    /* Only bit 2 decides. The other control bits must not change the verdict. */
    CHECK(cd_control_is_audio(0x00));
    CHECK(cd_control_is_audio(CD_CONTROL_PRE_EMPHASIS));
    CHECK(cd_control_is_audio(CD_CONTROL_COPY_OK));
    CHECK(cd_control_is_audio(CD_CONTROL_FOUR_CHAN));
    CHECK(cd_control_is_audio(0x0b)); /* everything but bit 2 */
    CHECK(!cd_control_is_audio(CD_CONTROL_DATA_TRACK));
    CHECK(!cd_control_is_audio(0x0f));
}

static void test_single_track(void) {
    const desc_t one[] = {
        {1, 0x00, 0},
        {CD_LEADOUT_TRACK, 0x00, 1000},
    };
    uint8_t buf[CD_TOC_MAX_BYTES];
    size_t len = build_toc(buf, 1, 1, one, 2);

    cd_toc_t toc;
    CHECK_EQ(cd_toc_parse(buf, len, &toc), CD_TOC_OK);
    CHECK_EQ(toc.count, 1);
    CHECK_EQ(toc.tracks[0].length_sectors, 1000);
}

static void test_missing_leadout(void) {
    /* Without a lead-out the last track's length is unknowable, so it must
     * stay zero rather than being guessed. */
    const desc_t no_leadout[] = {
        {1, 0x00, 0},
        {2, 0x00, 5000},
    };
    uint8_t buf[CD_TOC_MAX_BYTES];
    size_t len = build_toc(buf, 1, 2, no_leadout, 2);

    cd_toc_t toc;
    CHECK_EQ(cd_toc_parse(buf, len, &toc), CD_TOC_OK);
    CHECK_EQ(toc.count, 2);
    CHECK(!toc.has_leadout);
    CHECK_EQ(toc.tracks[0].length_sectors, 5000);
    CHECK_EQ(toc.tracks[1].length_sectors, 0);
}

static void test_truncated_response(void) {
    uint8_t buf[CD_TOC_MAX_BYTES];
    size_t len = build_toc(buf, 1, 5, audio_disc, 6);

    /* The drive promised six descriptors but we only read three. Parsing must
     * use what is actually present, not what the header claims. */
    cd_toc_t toc;
    size_t short_len = CD_TOC_HEADER_BYTES + CD_TOC_DESCRIPTOR_BYTES * 3;
    CHECK(short_len < len);
    CHECK_EQ(cd_toc_parse(buf, short_len, &toc), CD_TOC_OK);
    CHECK_EQ(toc.count, 3);
    CHECK(!toc.has_leadout);
    /* Lengths still derive for the tracks we do have. */
    CHECK_EQ(toc.tracks[0].length_sectors, 18000);
    CHECK_EQ(toc.tracks[1].length_sectors, 24000);
    CHECK_EQ(toc.tracks[2].length_sectors, 0); /* no successor, no lead-out */

    /* A trailing partial descriptor must be ignored, not half-parsed. */
    CHECK_EQ(cd_toc_parse(buf, short_len + 3, &toc), CD_TOC_OK);
    CHECK_EQ(toc.count, 3);
}

static void test_errors(void) {
    uint8_t buf[CD_TOC_MAX_BYTES];
    cd_toc_t toc;

    memset(buf, 0, sizeof(buf));
    CHECK_EQ(cd_toc_parse(buf, 0, &toc), CD_TOC_ERR_TOO_SHORT);
    CHECK_EQ(cd_toc_parse(buf, 3, &toc), CD_TOC_ERR_TOO_SHORT);

    /* A data length field smaller than the header it sits in. */
    buf[0] = 0x00; buf[1] = 0x00; buf[2] = 1; buf[3] = 1;
    CHECK_EQ(cd_toc_parse(buf, 4, &toc), CD_TOC_ERR_BAD_LENGTH);

    /* Track 0 does not exist. */
    size_t len = build_toc(buf, 0, 5, audio_disc, 6);
    CHECK_EQ(cd_toc_parse(buf, len, &toc), CD_TOC_ERR_BAD_TRACKS);

    /* Out of range. */
    len = build_toc(buf, 1, 200, audio_disc, 6);
    CHECK_EQ(cd_toc_parse(buf, len, &toc), CD_TOC_ERR_BAD_TRACKS);

    /* Header is sane but there are no descriptors: a blank or unreadable disc. */
    len = build_toc(buf, 1, 1, audio_disc, 0);
    CHECK_EQ(cd_toc_parse(buf, len, &toc), CD_TOC_ERR_NO_TRACKS);

    /* A lead-out on its own is not a track list. */
    const desc_t only_leadout[] = {{CD_LEADOUT_TRACK, 0x00, 1000}};
    len = build_toc(buf, 1, 1, only_leadout, 1);
    CHECK_EQ(cd_toc_parse(buf, len, &toc), CD_TOC_ERR_NO_TRACKS);

    /* Every failure must leave a well-defined empty TOC, not stale data. */
    CHECK_EQ(toc.count, 0);
    CHECK(!toc.has_leadout);

    CHECK(cd_toc_err_str(CD_TOC_OK) != NULL);
    CHECK(cd_toc_err_str(CD_TOC_ERR_BAD_TRACKS) != NULL);
}

static void test_find_track(void) {
    uint8_t buf[CD_TOC_MAX_BYTES];
    size_t len = build_toc(buf, 1, 5, audio_disc, 6);
    cd_toc_t toc;
    CHECK_EQ(cd_toc_parse(buf, len, &toc), CD_TOC_OK);

    const cd_track_t *t = cd_toc_find_track(&toc, 3);
    CHECK(t != NULL);
    if (t) {
        CHECK_EQ(t->number, 3);
        CHECK_EQ(t->start_lba, 42000);
    }
    CHECK(cd_toc_find_track(&toc, 0) == NULL);
    CHECK(cd_toc_find_track(&toc, 6) == NULL);
    CHECK(cd_toc_find_track(&toc, CD_LEADOUT_TRACK) == NULL);
}

static void test_full_99_track_disc(void) {
    /* The maximum a disc can hold, to prove the bound is right and nothing
     * walks off the end of tracks[]. */
    desc_t many[CD_MAX_TRACKS + 1];
    for (int i = 0; i < CD_MAX_TRACKS; i++) {
        many[i].number = (uint8_t)(i + 1);
        many[i].control = 0x00;
        many[i].lba = i * 2000;
    }
    many[CD_MAX_TRACKS].number = CD_LEADOUT_TRACK;
    many[CD_MAX_TRACKS].control = 0x00;
    many[CD_MAX_TRACKS].lba = CD_MAX_TRACKS * 2000;

    uint8_t buf[CD_TOC_MAX_BYTES];
    size_t len = build_toc(buf, 1, CD_MAX_TRACKS, many, CD_MAX_TRACKS + 1);
    CHECK_EQ(len, CD_TOC_MAX_BYTES);

    cd_toc_t toc;
    CHECK_EQ(cd_toc_parse(buf, len, &toc), CD_TOC_OK);
    CHECK_EQ(toc.count, CD_MAX_TRACKS);
    CHECK_EQ(toc.tracks[CD_MAX_TRACKS - 1].length_sectors, 2000);
    CHECK_EQ(cd_toc_audio_sectors(&toc), (uint32_t)CD_MAX_TRACKS * 2000);
}

int main(void) {
    test_audio_disc();
    test_data_track_detection();
    test_single_track();
    test_missing_leadout();
    test_truncated_response();
    test_errors();
    test_find_track();
    test_full_99_track_disc();
    TEST_REPORT("cd_toc");
}
