#include <string.h>

#include "cd_msf.h"
#include "test_util.h"

static void test_msf_to_lba(void) {
    /* MSF counts from the lead-in, so 00:02:00 is LBA 0. */
    cd_msf_t zero = {0, 2, 0};
    CHECK_EQ(cd_msf_to_lba(zero), 0);

    cd_msf_t one_frame = {0, 2, 1};
    CHECK_EQ(cd_msf_to_lba(one_frame), 1);

    cd_msf_t one_sec = {0, 3, 0};
    CHECK_EQ(cd_msf_to_lba(one_sec), 75);

    /* Lead-in timecodes are negative LBAs. */
    cd_msf_t leadin = {0, 0, 0};
    CHECK_EQ(cd_msf_to_lba(leadin), -CD_MSF_LBA_OFFSET);

    /* A typical lead-out near the 74-minute mark. */
    cd_msf_t leadout = {74, 2, 0};
    CHECK_EQ(cd_msf_to_lba(leadout), 74 * 60 * 75);
}

static void test_lba_to_msf(void) {
    cd_msf_t m = cd_lba_to_msf(0);
    CHECK_EQ(m.m, 0);
    CHECK_EQ(m.s, 2);
    CHECK_EQ(m.f, 0);

    m = cd_lba_to_msf(-CD_MSF_LBA_OFFSET);
    CHECK_EQ(m.m, 0);
    CHECK_EQ(m.s, 0);
    CHECK_EQ(m.f, 0);

    /* Below the lead-in there is nothing sensible to report; clamp. */
    m = cd_lba_to_msf(-500);
    CHECK_EQ(m.m, 0);
    CHECK_EQ(m.s, 0);
    CHECK_EQ(m.f, 0);

    m = cd_lba_to_msf(75);
    CHECK_EQ(m.m, 0);
    CHECK_EQ(m.s, 3);
    CHECK_EQ(m.f, 0);

    m = cd_lba_to_msf(74 * 60 * 75);
    CHECK_EQ(m.m, 74);
    CHECK_EQ(m.s, 2);
    CHECK_EQ(m.f, 0);
}

static void test_round_trip(void) {
    /* Every LBA from the lead-in to past a full disc must survive both ways. */
    for (int32_t lba = -CD_MSF_LBA_OFFSET; lba < 360000; lba += 7) {
        cd_msf_t m = cd_lba_to_msf(lba);
        CHECK_EQ(cd_msf_to_lba(m), lba);
        CHECK(m.f < CD_SECTORS_PER_SECOND);
        CHECK(m.s < 60);
    }
}

static void test_durations(void) {
    CHECK_EQ(cd_sectors_to_ms(0), 0);
    CHECK_EQ(cd_sectors_to_ms(CD_SECTORS_PER_SECOND), 1000);
    CHECK_EQ(cd_sectors_to_ms(3), 40);
    CHECK_EQ(cd_ms_to_sectors(1000), CD_SECTORS_PER_SECOND);
    CHECK_EQ(cd_ms_to_sectors(40), 3);

    /* A full disc must not overflow the 32-bit intermediate. */
    CHECK_EQ(cd_sectors_to_ms(333000), 4440000);
}

static void test_format(void) {
    char buf[8];

    cd_format_mmss(0, buf, sizeof(buf));
    CHECK_STR_EQ(buf, "00:00");

    cd_format_mmss(CD_SECTORS_PER_SECOND * 65, buf, sizeof(buf));
    CHECK_STR_EQ(buf, "01:05");

    /* The ring depth: 3500 / 75 = 46.67 s, truncated. */
    cd_format_mmss(3500, buf, sizeof(buf));
    CHECK_STR_EQ(buf, "00:46");

    cd_format_mmss(74 * 60 * CD_SECTORS_PER_SECOND, buf, sizeof(buf));
    CHECK_STR_EQ(buf, "74:00");

    /* A zero-length buffer must not be written to. */
    char guard = 'x';
    cd_format_mmss(100, &guard, 0);
    CHECK_EQ(guard, 'x');
}

int main(void) {
    test_msf_to_lba();
    test_lba_to_msf();
    test_round_trip();
    test_durations();
    test_format();
    TEST_REPORT("cd_msf");
}
