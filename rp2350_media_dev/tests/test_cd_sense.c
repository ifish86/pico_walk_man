#include "cd_sense.h"
#include "test_util.h"

static void test_ready(void) {
    CHECK_EQ(cd_sense_classify(0x00, 0x00, 0x00), CD_MEDIA_READY);
    CHECK_EQ(cd_sense_classify(0x01, 0x00, 0x00), CD_MEDIA_READY);
    CHECK(!cd_media_invalidates_toc(CD_MEDIA_READY));
    CHECK(!cd_media_is_transient(CD_MEDIA_READY));
}

static void test_no_medium(void) {
    /* NOT READY / medium not present: the common "no disc" answer. */
    CHECK_EQ(cd_sense_classify(0x02, 0x3a, 0x00), CD_MEDIA_ABSENT);
    CHECK_EQ(cd_sense_classify(0x02, 0x3a, 0x01), CD_MEDIA_ABSENT);
    /* ASCQ 0x02 means the tray is open, which is worth telling apart. */
    CHECK_EQ(cd_sense_classify(0x02, 0x3a, 0x02), CD_MEDIA_TRAY_OPEN);

    /* Absent is not transient: retrying will not help until a disc appears. */
    CHECK(!cd_media_is_transient(CD_MEDIA_ABSENT));
    CHECK(cd_media_invalidates_toc(CD_MEDIA_ABSENT));
}

static void test_becoming_ready(void) {
    /* Spin-up in progress: retry shortly. This is the state the drive sits in
     * for several seconds after a disc is inserted. */
    CHECK_EQ(cd_sense_classify(0x02, 0x04, 0x01), CD_MEDIA_BECOMING_READY);
    CHECK(cd_media_is_transient(CD_MEDIA_BECOMING_READY));

    /* Needs an explicit START STOP UNIT. */
    CHECK_EQ(cd_sense_classify(0x02, 0x04, 0x02), CD_MEDIA_NEEDS_START);
    CHECK(cd_media_is_transient(CD_MEDIA_NEEDS_START));

    /* Unknown ASCQ under ASC 0x04 still means "on its way". */
    CHECK_EQ(cd_sense_classify(0x02, 0x04, 0x00), CD_MEDIA_BECOMING_READY);
    CHECK_EQ(cd_sense_classify(0x02, 0x04, 0x07), CD_MEDIA_BECOMING_READY);
}

static void test_medium_changed(void) {
    /* The not-ready-to-ready transition: a disc was just loaded. */
    CHECK_EQ(cd_sense_classify(0x06, 0x28, 0x00), CD_MEDIA_CHANGED);
    /* Power-on or bus reset. */
    CHECK_EQ(cd_sense_classify(0x06, 0x29, 0x00), CD_MEDIA_CHANGED);
    CHECK_EQ(cd_sense_classify(0x06, 0x29, 0x02), CD_MEDIA_CHANGED);
    /* UNIT ATTENTION with medium-not-present still means no disc. */
    CHECK_EQ(cd_sense_classify(0x06, 0x3a, 0x00), CD_MEDIA_ABSENT);

    CHECK(cd_media_is_transient(CD_MEDIA_CHANGED));
    CHECK(cd_media_invalidates_toc(CD_MEDIA_CHANGED));
}

static void test_read_errors(void) {
    /* Unrecovered read error: section 6 says retry a few times, then fill the
     * sector with silence and move on. */
    CHECK_EQ(cd_sense_classify(0x03, 0x11, 0x00), CD_MEDIA_UNRECOVERABLE_READ);
    CHECK_EQ(cd_sense_classify(0x03, 0x11, 0x05), CD_MEDIA_UNRECOVERABLE_READ);
    /* Seek and track-following failures amount to the same thing. */
    CHECK_EQ(cd_sense_classify(0x03, 0x02, 0x00), CD_MEDIA_UNRECOVERABLE_READ);
    CHECK_EQ(cd_sense_classify(0x03, 0x03, 0x00), CD_MEDIA_UNRECOVERABLE_READ);
    /* Not transient: retrying the same sector forever is not the answer. */
    CHECK(!cd_media_is_transient(CD_MEDIA_UNRECOVERABLE_READ));
}

static void test_illegal_and_other(void) {
    /* The drive rejected the command, not the medium. This is what a drive
     * that does not implement SET CD SPEED or READ CD will answer. */
    CHECK_EQ(cd_sense_classify(0x05, 0x20, 0x00), CD_MEDIA_ILLEGAL_REQUEST);
    CHECK_EQ(cd_sense_classify(0x05, 0x24, 0x00), CD_MEDIA_ILLEGAL_REQUEST);

    CHECK_EQ(cd_sense_classify(0x04, 0x00, 0x00), CD_MEDIA_OTHER_ERROR);
    CHECK_EQ(cd_sense_classify(0x02, 0x99, 0x00), CD_MEDIA_OTHER_ERROR);
    CHECK_EQ(cd_sense_classify(0x03, 0x99, 0x00), CD_MEDIA_OTHER_ERROR);
}

static void test_sense_key_masking(void) {
    /* The sense key is the low nibble; callers may pass the whole byte with
     * the filemark/EOM/ILI bits set above it. */
    CHECK_EQ(cd_sense_classify(0xf2, 0x3a, 0x00), CD_MEDIA_ABSENT);
    CHECK_EQ(cd_sense_classify(0x92, 0x04, 0x01), CD_MEDIA_BECOMING_READY);
    CHECK(cd_sense_key_str(0xf2) == cd_sense_key_str(0x02));
}

static void test_strings_exist(void) {
    for (int s = CD_MEDIA_READY; s <= CD_MEDIA_OTHER_ERROR; s++) {
        CHECK(cd_media_status_str((cd_media_status_t)s) != NULL);
    }
    for (int k = 0; k < 16; k++) {
        CHECK(cd_sense_key_str((uint8_t)k) != NULL);
    }
}

int main(void) {
    test_ready();
    test_no_medium();
    test_becoming_ready();
    test_medium_changed();
    test_read_errors();
    test_illegal_and_other();
    test_sense_key_masking();
    test_strings_exist();
    TEST_REPORT("cd_sense");
}
