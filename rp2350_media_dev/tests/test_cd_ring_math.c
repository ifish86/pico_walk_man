#include "cd_ring_math.h"
#include "test_util.h"

static void test_indices(void) {
    CHECK_EQ(cd_ring_next_index(4, 0), 1);
    CHECK_EQ(cd_ring_next_index(4, 3), 0);
    CHECK_EQ(cd_ring_usable_of(4), 3);
    CHECK_EQ(cd_ring_usable_of(1), 0);
    CHECK_EQ(cd_ring_usable_of(0), 0);

    /* head == tail is empty; the slot before tail is the one left unused. */
    CHECK_EQ(cd_ring_level_at(4, 0, 0), 0);
    CHECK_EQ(cd_ring_level_at(4, 3, 0), 3);
    CHECK_EQ(cd_ring_level_at(4, 0, 1), 3); /* wrapped */
    CHECK_EQ(cd_ring_level_at(4, 1, 3), 2); /* wrapped */
    CHECK_EQ(cd_ring_free_at(4, 0, 0), 3);
    CHECK_EQ(cd_ring_free_at(4, 3, 0), 0);
}

static void test_fill_and_drain(void) {
    cd_ring_idx_t r;
    uint32_t slot;

    cd_ring_idx_init(&r, 4);
    CHECK(cd_ring_idx_empty(&r));
    CHECK(!cd_ring_idx_full(&r));
    CHECK_EQ(cd_ring_idx_level(&r), 0);
    CHECK_EQ(cd_ring_idx_free(&r), 3);
    CHECK(!cd_ring_idx_pop(&r, &slot));

    /* Fill the usable depth, one slot short of capacity. */
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(cd_ring_idx_push(&r, &slot));
        CHECK_EQ(slot, i);
    }
    CHECK(cd_ring_idx_full(&r));
    CHECK(!cd_ring_idx_push(&r, &slot));
    CHECK_EQ(cd_ring_idx_level(&r), 3);
    CHECK_EQ(cd_ring_idx_free(&r), 0);

    for (uint32_t i = 0; i < 3; i++) {
        CHECK(cd_ring_idx_pop(&r, &slot));
        CHECK_EQ(slot, i);
    }
    CHECK(cd_ring_idx_empty(&r));
    CHECK(!cd_ring_idx_pop(&r, &slot));
}

static void test_wraps_repeatedly(void) {
    /* Many laps around a small ring: catches an off-by-one in the wrap that a
     * single pass would miss. */
    cd_ring_idx_t r;
    cd_ring_idx_init(&r, 5);
    uint32_t expect = 0;
    for (uint32_t n = 0; n < 500; n++) {
        uint32_t pushed, popped;
        CHECK(cd_ring_idx_push(&r, &pushed));
        CHECK_EQ(pushed, expect);
        CHECK_EQ(cd_ring_idx_level(&r), 1);
        CHECK(cd_ring_idx_pop(&r, &popped));
        CHECK_EQ(popped, expect);
        CHECK(cd_ring_idx_empty(&r));
        expect = cd_ring_next_index(5, expect);
    }
}

static void test_partial_wrap_level(void) {
    cd_ring_idx_t r;
    uint32_t slot;
    cd_ring_idx_init(&r, 5);

    for (uint32_t i = 0; i < 4; i++) {
        CHECK(cd_ring_idx_push(&r, &slot));
    }
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(cd_ring_idx_pop(&r, &slot));
    }
    /* head 4, tail 3: one sector in flight, and the next push wraps to 0. */
    CHECK_EQ(cd_ring_idx_level(&r), 1);
    CHECK(cd_ring_idx_push(&r, &slot));
    CHECK_EQ(slot, 4);
    CHECK(cd_ring_idx_push(&r, &slot));
    CHECK_EQ(slot, 0);
    /* head 1, tail 3: 3 of the 4 usable slots held, so there is still room
     * for exactly one more before the always-empty slot is reached. */
    CHECK_EQ(cd_ring_idx_level(&r), 3);
    CHECK_EQ(cd_ring_idx_free(&r), 1);
    CHECK(!cd_ring_idx_full(&r));
    CHECK(cd_ring_idx_push(&r, &slot));
    CHECK_EQ(slot, 1);
    CHECK_EQ(cd_ring_idx_level(&r), 4);
    CHECK_EQ(cd_ring_idx_free(&r), 0);
    CHECK(cd_ring_idx_full(&r));
    CHECK(!cd_ring_idx_push(&r, &slot));
}

static void test_watermark_hysteresis(void) {
    const uint32_t usable = cd_ring_usable_of(CD_RING_SECTORS); /* 3499 */
    const uint8_t lo = CD_RING_LOW_WATERMARK_PCT;               /* 50 */
    const uint8_t hi = CD_RING_HIGH_WATERMARK_PCT;              /* 95 */
    CHECK_EQ(usable, 3499);

    const uint32_t low = (usable * lo) / 100;  /* 1749 */
    const uint32_t high = (usable * hi) / 100; /* 3324 */
    CHECK_EQ(low, 1749);
    CHECK_EQ(high, 3324);

    /* Idle stays idle until the level falls strictly below the low mark. */
    CHECK_EQ(cd_ring_policy_next(CD_READ_IDLE, usable, usable, lo, hi), CD_READ_IDLE);
    CHECK_EQ(cd_ring_policy_next(CD_READ_IDLE, low, usable, lo, hi), CD_READ_IDLE);
    CHECK_EQ(cd_ring_policy_next(CD_READ_IDLE, low - 1, usable, lo, hi), CD_READ_FILLING);
    CHECK_EQ(cd_ring_policy_next(CD_READ_IDLE, 0, usable, lo, hi), CD_READ_FILLING);

    /* Filling keeps going until the level reaches the high mark: the point of
     * the hysteresis is that it does not stop at the low mark on the way up. */
    CHECK_EQ(cd_ring_policy_next(CD_READ_FILLING, 0, usable, lo, hi), CD_READ_FILLING);
    CHECK_EQ(cd_ring_policy_next(CD_READ_FILLING, low, usable, lo, hi), CD_READ_FILLING);
    CHECK_EQ(cd_ring_policy_next(CD_READ_FILLING, high - 1, usable, lo, hi), CD_READ_FILLING);
    CHECK_EQ(cd_ring_policy_next(CD_READ_FILLING, high, usable, lo, hi), CD_READ_IDLE);
    CHECK_EQ(cd_ring_policy_next(CD_READ_FILLING, usable, usable, lo, hi), CD_READ_IDLE);

    /* A tiny ring must not round a watermark into nonsense. */
    CHECK_EQ(cd_ring_policy_next(CD_READ_IDLE, 0, 1, lo, hi), CD_READ_IDLE);
    CHECK_EQ(cd_ring_policy_next(CD_READ_FILLING, 1, 1, lo, hi), CD_READ_IDLE);
    CHECK_EQ(cd_ring_policy_next(CD_READ_IDLE, 0, 0, lo, hi), CD_READ_IDLE);
}

int main(void) {
    test_indices();
    test_fill_and_drain();
    test_wraps_repeatedly();
    test_partial_wrap_level();
    test_watermark_hysteresis();
    TEST_REPORT("cd_ring_math");
}
