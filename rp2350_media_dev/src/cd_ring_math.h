/*
 * Ring buffer index arithmetic and the read-ahead watermark policy.
 * Pure C -- no SDK dependencies, host-testable.
 *
 * The storage itself lives in PSRAM and is owned by cd_ring.c; this module
 * only does the arithmetic, so the tricky parts can be tested on the host.
 *
 * One slot is always left empty so that "full" and "empty" are distinguishable
 * from the two indices alone, with no shared counter. That is what makes the
 * single-producer / single-consumer split safe across the two cores: the
 * producer only ever writes `head`, the consumer only ever writes `tail`.
 */
#ifndef CD_RING_MATH_H
#define CD_RING_MATH_H

#include <stdbool.h>
#include <stdint.h>

/* Ring depth in CD sectors. 3500 * 2352 = 8,232,000 bytes of the 8 MiB PSRAM,
 * which is 3499 usable sectors, or 46.6 s of audio at 75 sectors/s. */
#define CD_RING_SECTORS 3500

/* --- Stateless helpers, for callers holding the indices in volatile storage --- */

/* Index following `i`, wrapping at `capacity`. */
uint32_t cd_ring_next_index(uint32_t capacity, uint32_t i);

/* Slots currently filled, given a consistent snapshot of the two indices. */
uint32_t cd_ring_level_at(uint32_t capacity, uint32_t head, uint32_t tail);

/* Slots a producer may still fill. */
uint32_t cd_ring_free_at(uint32_t capacity, uint32_t head, uint32_t tail);

/* Usable depth: capacity minus the always-empty slot. */
uint32_t cd_ring_usable_of(uint32_t capacity);

/* --- Convenience wrapper for single-threaded use (tests, bookkeeping) --- */

typedef struct {
    uint32_t capacity;
    uint32_t head; /* next slot to write */
    uint32_t tail; /* next slot to read */
} cd_ring_idx_t;

void cd_ring_idx_init(cd_ring_idx_t *r, uint32_t capacity);
uint32_t cd_ring_idx_level(const cd_ring_idx_t *r);
uint32_t cd_ring_idx_free(const cd_ring_idx_t *r);
bool cd_ring_idx_empty(const cd_ring_idx_t *r);
bool cd_ring_idx_full(const cd_ring_idx_t *r);

/* Claim the next write slot. Returns false when full. */
bool cd_ring_idx_push(cd_ring_idx_t *r, uint32_t *slot_out);

/* Claim the next read slot. Returns false when empty. */
bool cd_ring_idx_pop(cd_ring_idx_t *r, uint32_t *slot_out);

/* --- Read-ahead watermark policy --- */

typedef enum {
    CD_READ_IDLE = 0,   /* buffer is full enough; let the drive rest */
    CD_READ_FILLING = 1 /* pull sectors as fast as the drive manages */
} cd_read_state_t;

/*
 * Hysteresis between the two watermarks: start filling once the level drops
 * below low_pct of usable depth, stop once it reaches high_pct. Expressed in
 * percent so the policy is independent of the ring size.
 *
 * Defaults come from docs/project_proposal.md section 5.
 */
#define CD_RING_LOW_WATERMARK_PCT  50
#define CD_RING_HIGH_WATERMARK_PCT 95

cd_read_state_t cd_ring_policy_next(cd_read_state_t current,
                                    uint32_t level, uint32_t usable,
                                    uint8_t low_pct, uint8_t high_pct);

#endif
