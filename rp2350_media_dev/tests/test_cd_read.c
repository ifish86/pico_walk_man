#include "cd_msf.h"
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

static void test_failure_action(void) {
    const uint32_t cap = CD_READ_MAX_CONSECUTIVE_BAD;

    /* Retries come first and are per sector: the run length is irrelevant
     * until the sector itself has been given up on. */
    for (uint32_t a = 0; a < CD_READ_MAX_RETRIES; a++) {
        CHECK_EQ(cd_read_failure_action(a, 0, cap), CD_READ_RETRY);
        CHECK_EQ(cd_read_failure_action(a, cap, cap), CD_READ_RETRY);
        CHECK_EQ(cd_read_failure_action(a, 1000000, cap), CD_READ_RETRY);
    }

    /* Once the attempts are spent, a short run substitutes and carries on --
     * which is the scratch case, and the only behaviour section 6 asks for. */
    CHECK_EQ(cd_read_failure_action(CD_READ_MAX_RETRIES, 0, cap), CD_READ_SUBSTITUTE);
    CHECK_EQ(cd_read_failure_action(CD_READ_MAX_RETRIES, cap - 1, cap), CD_READ_SUBSTITUTE);

    /* And a long one gives up -- the missing-disc case. The boundary is
     * exact: `cap` sectors may be substituted, the next failure stops. */
    CHECK_EQ(cd_read_failure_action(CD_READ_MAX_RETRIES, cap, cap), CD_READ_GIVE_UP);
    CHECK_EQ(cd_read_failure_action(CD_READ_MAX_RETRIES, cap + 1, cap), CD_READ_GIVE_UP);
    CHECK_EQ(cd_read_failure_action(99, 1000000, cap), CD_READ_GIVE_UP);

    /* Count the substitutions a full sweep allows, which is the number that
     * turns into seconds of silence on the bench. */
    uint32_t substitutes = 0;
    for (uint32_t run = 0;; run++) {
        cd_read_action_t a = cd_read_failure_action(CD_READ_MAX_RETRIES, run, cap);
        if (a == CD_READ_GIVE_UP) {
            break;
        }
        CHECK_EQ(a, CD_READ_SUBSTITUTE);
        substitutes++;
    }
    CHECK_EQ(substitutes, cap);
    CHECK_EQ(cap, 75u);
    CHECK_EQ(cap / CD_SECTORS_PER_SECOND, 1u); /* one second of silence */

    /* 0 means no limit: the escape hatch for a disc worth salvaging however
     * much of it is unreadable. */
    CHECK_EQ(cd_read_failure_action(CD_READ_MAX_RETRIES, 0, 0), CD_READ_SUBSTITUTE);
    CHECK_EQ(cd_read_failure_action(CD_READ_MAX_RETRIES, 1000000, 0), CD_READ_SUBSTITUTE);

    /* A cap of 1 tolerates exactly one lost sector. */
    CHECK_EQ(cd_read_failure_action(CD_READ_MAX_RETRIES, 0, 1), CD_READ_SUBSTITUTE);
    CHECK_EQ(cd_read_failure_action(CD_READ_MAX_RETRIES, 1, 1), CD_READ_GIVE_UP);

    /* Never RETRY forever and never two answers for one input: sweep the
     * whole interesting space and check the action is monotonic in the run
     * length, since a policy that oscillated would be unpredictable on a
     * disc that is marginal rather than broken. */
    for (uint32_t m = 0; m <= 8; m++) {
        bool given_up = false;
        for (uint32_t run = 0; run <= 20; run++) {
            cd_read_action_t a = cd_read_failure_action(CD_READ_MAX_RETRIES, run, m);
            if (a == CD_READ_GIVE_UP) {
                given_up = true;
            } else {
                CHECK(!given_up); /* never goes back to substituting */
                CHECK_EQ(a, CD_READ_SUBSTITUTE);
            }
        }
        /* Every finite cap is eventually reached; 0 never gives up. */
        CHECK_EQ(given_up, m > 0);
    }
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

/*
 * The M6 rule: a chunk the planner allows is not necessarily one worth
 * issuing. Nothing here is hypothetical -- the "steady state" case below is
 * what M5 actually did, 19,422 times in four minutes.
 */
static void test_chunk_worth_issuing(void) {
    const uint32_t pref = CD_READ_DEFAULT_SECTORS_PER_CMD; /* 16 */
    const uint32_t lots = 100000;

    /* Nothing to issue. Usable as the caller's only gate. */
    CHECK(!cd_read_chunk_worth_issuing(0, pref, lots));
    CHECK(!cd_read_chunk_worth_issuing(0, 1, 0));

    /* A whole chunk, or more than one. */
    CHECK(cd_read_chunk_worth_issuing(pref, pref, lots));
    CHECK(cd_read_chunk_worth_issuing(pref + 1, pref, lots));
    CHECK(cd_read_chunk_worth_issuing(CD_READ_MAX_SECTORS_PER_CMD, pref, lots));

    /* A fragment with plenty of track left: wait for room. */
    CHECK(!cd_read_chunk_worth_issuing(1, pref, lots));
    CHECK(!cd_read_chunk_worth_issuing(2, pref, lots));
    CHECK(!cd_read_chunk_worth_issuing(pref - 1, pref, lots));

    /* The same fragment is right when it is all that is left. */
    CHECK(cd_read_chunk_worth_issuing(1, pref, 1));
    CHECK(cd_read_chunk_worth_issuing(pref - 1, pref, pref - 1));
    /* And when it is more than what is left, which cannot happen from the
     * planner but must not say "wait" if it ever did. */
    CHECK(cd_read_chunk_worth_issuing(5, pref, 3));

    /* Isolation drops the preference to 1, so every single sector counts as
     * a whole chunk -- otherwise a bad region could never be read. */
    CHECK(cd_read_chunk_worth_issuing(1, 1, lots));
    CHECK(cd_read_chunk_worth_issuing(1, 1, 1));

    /*
     * The pair that is the whole of M6's first change, composed with the
     * planner exactly as play.c composes them.
     */
    /* Steady state, ring full, consumer freeing one sector at a time: the
     * planner correctly says 1, and the rule correctly says wait. */
    uint32_t n = cd_read_plan_chunk(lots, 1, pref);
    CHECK_EQ(n, 1u);
    CHECK(!cd_read_chunk_worth_issuing(n, pref, lots));

    /* Filling from the low watermark, 1749 slots free: a whole chunk. */
    n = cd_read_plan_chunk(lots, 1749, pref);
    CHECK_EQ(n, pref);
    CHECK(cd_read_chunk_worth_issuing(n, pref, lots));

    /* Last few sectors of a span, ring wide open. */
    n = cd_read_plan_chunk(3, 1749, pref);
    CHECK_EQ(n, 3u);
    CHECK(cd_read_chunk_worth_issuing(n, pref, 3));

    /* Ring completely full: the planner says 0 and the gate agrees. */
    n = cd_read_plan_chunk(lots, 0, pref);
    CHECK_EQ(n, 0u);
    CHECK(!cd_read_chunk_worth_issuing(n, pref, lots));
}

int main(void) {
    test_the_ceiling_is_the_real_one();
    test_plan_takes_the_minimum();
    test_plan_never_exceeds_the_ceiling();
    test_plan_returns_zero_when_blocked();
    test_chunk_worth_issuing();
    test_failure_action();
    test_throughput_arithmetic();
    test_speed_request();
    TEST_REPORT("cd_read");
}
