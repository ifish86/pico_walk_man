#include "cd_read.h"
#include "test_util.h"

static void test_the_ceiling_is_the_real_one(void) {
    /* The value that the uint16_t truncation in msc_host.c forces. If this
     * ever reads 28, the data phase silently loses 65536 bytes. */
    CHECK_EQ(CD_READ_MAX_SECTORS_PER_CMD, 27u);
    CHECK(CD_READ_MAX_SECTORS_PER_CMD * CD_SECTOR_BYTES <= 65535u);
    CHECK((CD_READ_MAX_SECTORS_PER_CMD + 1) * CD_SECTOR_BYTES > 65535u);

    /* 27 * 2352 = 63504, with 2031 bytes of headroom. */
    CHECK_EQ(CD_READ_MAX_SECTORS_PER_CMD * CD_SECTOR_BYTES, 63504u);
}

static void test_plan_takes_the_minimum(void) {
    /* Plenty of everything: the preferred chunk wins. */
    CHECK_EQ(cd_read_plan_chunk(1000, 1000, 16), 16u);

    /* Track nearly done. */
    CHECK_EQ(cd_read_plan_chunk(5, 1000, 16), 5u);

    /* Ring nearly full. */
    CHECK_EQ(cd_read_plan_chunk(1000, 3, 16), 3u);

    /* Both tight: the smaller one wins. */
    CHECK_EQ(cd_read_plan_chunk(7, 3, 16), 3u);
    CHECK_EQ(cd_read_plan_chunk(3, 7, 16), 3u);
}

static void test_plan_never_exceeds_the_ceiling(void) {
    /* This is the important one: no caller, however it is configured, can
     * talk the planner into a truncating transfer. */
    CHECK_EQ(cd_read_plan_chunk(100000, 100000, 1000), CD_READ_MAX_SECTORS_PER_CMD);
    CHECK_EQ(cd_read_plan_chunk(100000, 100000, 28), CD_READ_MAX_SECTORS_PER_CMD);
    CHECK_EQ(cd_read_plan_chunk(100000, 100000, 0xffffffffu), CD_READ_MAX_SECTORS_PER_CMD);

    /* max_chunk 0 means "no preference", not "read nothing". */
    CHECK_EQ(cd_read_plan_chunk(100000, 100000, 0), CD_READ_MAX_SECTORS_PER_CMD);
    CHECK_EQ(cd_read_plan_chunk(5, 100000, 0), 5u);

    /* Sweep every plausible preference and assert the invariant holds. */
    for (uint32_t pref = 0; pref <= 200; pref++) {
        uint32_t n = cd_read_plan_chunk(100000, 100000, pref);
        CHECK(n <= CD_READ_MAX_SECTORS_PER_CMD);
        CHECK(n * CD_SECTOR_BYTES <= 65535u);
    }
}

static void test_plan_returns_zero_when_blocked(void) {
    /* Ring full: wait, do not error. */
    CHECK_EQ(cd_read_plan_chunk(1000, 0, 16), 0u);
    /* Track finished. */
    CHECK_EQ(cd_read_plan_chunk(0, 1000, 16), 0u);
    CHECK_EQ(cd_read_plan_chunk(0, 0, 16), 0u);
}

static void test_throughput_arithmetic(void) {
    /* bytes/ms is kB/s exactly, with kB = 1000 bytes. */
    CHECK_EQ(cd_read_kbps(1000, 1), 1000u);
    CHECK_EQ(cd_read_kbps(176400, 1000), 176u);   /* 1x CD-DA */
    CHECK_EQ(cd_read_kbps(352800, 1000), 352u);   /* 2x, the M3 target */

    /* A full track at 2x: 18837 sectors is 44.3 MB in about 125 s. */
    CHECK_EQ(cd_read_kbps(18837ull * 2352, 125000), 354u);

    CHECK_EQ(cd_read_mbps_centi(1000000, 1000), 100u); /* 1.00 MB/s */
    CHECK_EQ(cd_read_mbps_centi(352800, 1000), 35u);   /* 0.35 MB/s */
    CHECK_EQ(cd_read_mbps_centi(1500000, 1000), 150u); /* 1.50 MB/s */

    /* Divide-by-zero guard: a measurement can legitimately span 0 ms. */
    CHECK_EQ(cd_read_kbps(12345, 0), 0u);
    CHECK_EQ(cd_read_mbps_centi(12345, 0), 0u);

    /* No overflow on a whole disc: 215435 sectors is 506 MB, and the
     * intermediate bytes*100 must not wrap a 64-bit accumulator. */
    uint64_t disc_bytes = 215435ull * 2352;
    CHECK(disc_bytes > 500000000ull);
    CHECK_EQ(cd_read_mbps_centi(disc_bytes, 1000000), 50u); /* 0.50 MB/s */
}

static void test_speed_request(void) {
    CHECK_EQ(cd_read_speed_kbps(1), 176u);
    CHECK_EQ(cd_read_speed_kbps(2), 352u);  /* the M3 target */
    CHECK_EQ(cd_read_speed_kbps(4), 704u);
}

int main(void) {
    test_the_ceiling_is_the_real_one();
    test_plan_takes_the_minimum();
    test_plan_never_exceeds_the_ceiling();
    test_plan_returns_zero_when_blocked();
    test_throughput_arithmetic();
    test_speed_request();
    TEST_REPORT("cd_read");
}
