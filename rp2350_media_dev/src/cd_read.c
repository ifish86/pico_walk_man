#include "cd_read.h"

uint32_t cd_read_plan_chunk(uint32_t remaining, uint32_t ring_free, uint32_t max_chunk) {
    uint32_t n = remaining;

    if (ring_free < n) {
        n = ring_free;
    }
    if (max_chunk != 0 && max_chunk < n) {
        n = max_chunk;
    }
    if (n > CD_READ_MAX_SECTORS_PER_CMD) {
        n = CD_READ_MAX_SECTORS_PER_CMD;
    }
    return n;
}

cd_read_action_t cd_read_failure_action(uint32_t sector_attempts,
                                       uint32_t consecutive_bad,
                                       uint32_t max_consecutive_bad) {
    if (sector_attempts < CD_READ_MAX_RETRIES) {
        return CD_READ_RETRY;
    }
    /* This sector is lost whatever happens next. The only question left is
     * whether the span is still worth reading, and the answer is in the run
     * length rather than in this sector. */
    if (max_consecutive_bad > 0 && consecutive_bad >= max_consecutive_bad) {
        return CD_READ_GIVE_UP;
    }
    return CD_READ_SUBSTITUTE;
}

uint32_t cd_read_kbps(uint64_t bytes, uint32_t ms) {
    if (ms == 0) {
        return 0;
    }
    /* bytes/ms is already kB/s when kB is 1000 bytes: bytes per millisecond
     * times 1000 ms/s divided by 1000 bytes/kB cancels exactly. */
    return (uint32_t)(bytes / ms);
}

uint32_t cd_read_mbps_centi(uint64_t bytes, uint32_t ms) {
    if (ms == 0) {
        return 0;
    }
    /* bytes/ms = kB/s; * 100 / 1000 gives hundredths of MB/s. Multiply before
     * dividing so the hundredths digit survives. */
    return (uint32_t)((bytes * 100u) / ((uint64_t)ms * 1000u));
}

uint32_t cd_read_speed_kbps(uint32_t multiplier) {
    /* 1x CD-DA is 176.4 kB/s; SET CD SPEED's field is in kB/s. 176 is the
     * conventional integer value drives expect. */
    return multiplier * 176u;
}

bool cd_read_chunk_worth_issuing(uint32_t n, uint32_t max_chunk, uint32_t remaining) {
    if (n == 0) {
        return false;
    }
    /* A whole chunk, by the caller's own definition of whole. */
    if (n >= max_chunk) {
        return true;
    }
    /* Or everything that is left, in which case there will never be more. */
    return n >= remaining;
}
