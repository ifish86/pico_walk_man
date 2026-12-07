#include "cd_ring_math.h"

uint32_t cd_ring_next_index(uint32_t capacity, uint32_t i) {
    i++;
    return (i >= capacity) ? 0u : i;
}

uint32_t cd_ring_level_at(uint32_t capacity, uint32_t head, uint32_t tail) {
    if (head >= tail) {
        return head - tail;
    }
    return capacity - tail + head;
}

uint32_t cd_ring_free_at(uint32_t capacity, uint32_t head, uint32_t tail) {
    return cd_ring_usable_of(capacity) - cd_ring_level_at(capacity, head, tail);
}

uint32_t cd_ring_usable_of(uint32_t capacity) {
    return (capacity == 0u) ? 0u : capacity - 1u;
}

void cd_ring_idx_init(cd_ring_idx_t *r, uint32_t capacity) {
    r->capacity = capacity;
    r->head = 0;
    r->tail = 0;
}

uint32_t cd_ring_idx_level(const cd_ring_idx_t *r) {
    return cd_ring_level_at(r->capacity, r->head, r->tail);
}

uint32_t cd_ring_idx_free(const cd_ring_idx_t *r) {
    return cd_ring_free_at(r->capacity, r->head, r->tail);
}

bool cd_ring_idx_empty(const cd_ring_idx_t *r) {
    return r->head == r->tail;
}

bool cd_ring_idx_full(const cd_ring_idx_t *r) {
    return cd_ring_next_index(r->capacity, r->head) == r->tail;
}

bool cd_ring_idx_push(cd_ring_idx_t *r, uint32_t *slot_out) {
    if (cd_ring_idx_full(r)) {
        return false;
    }
    *slot_out = r->head;
    r->head = cd_ring_next_index(r->capacity, r->head);
    return true;
}

bool cd_ring_idx_pop(cd_ring_idx_t *r, uint32_t *slot_out) {
    if (cd_ring_idx_empty(r)) {
        return false;
    }
    *slot_out = r->tail;
    r->tail = cd_ring_next_index(r->capacity, r->tail);
    return true;
}

cd_read_state_t cd_ring_policy_next(cd_read_state_t current,
                                    uint32_t level, uint32_t usable,
                                    uint8_t low_pct, uint8_t high_pct) {
    /* Compare in sector units rather than percent, so small rings do not
     * round a watermark away. 64-bit intermediate: usable * 100 would
     * overflow 32 bits only for absurd ring sizes, but this costs nothing. */
    uint64_t low = ((uint64_t)usable * low_pct) / 100u;
    uint64_t high = ((uint64_t)usable * high_pct) / 100u;

    if (current == CD_READ_FILLING) {
        return (level >= high) ? CD_READ_IDLE : CD_READ_FILLING;
    }
    return (level < low) ? CD_READ_FILLING : CD_READ_IDLE;
}
