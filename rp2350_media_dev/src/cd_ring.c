#include "cd_ring.h"

#include <string.h>

#include "pico/platform/sections.h"
#include "hardware/sync.h"

/* The sector store itself: uninitialised, so it is not copied from flash at
 * boot. The PSRAM linker region comes from PICO_PSRAM_SIZE_BYTES in the board
 * header, so overflowing 8 MiB is a link error rather than a runtime fault. */
static uint8_t __uninitialized_psram("cd_ring") ring_store[CD_RING_SECTORS][CD_SECTOR_BYTES];

/* Indices live in SRAM, not PSRAM: they are touched on every sector and by
 * both cores. The producer writes only `head`, the consumer only `tail`. */
static volatile uint32_t ring_head;
static volatile uint32_t ring_tail;

/* Each counter is written by exactly one core, like the index beside it. */
static volatile uint64_t stat_pushed;
static volatile uint64_t stat_drops;
static volatile uint64_t stat_popped;
static volatile uint64_t stat_underruns;

void cd_ring_reset(void) {
    ring_head = 0;
    ring_tail = 0;
    stat_pushed = 0;
    stat_drops = 0;
    stat_popped = 0;
    stat_underruns = 0;
    __dmb();
}

bool cd_ring_push(const uint8_t *sector) {
    uint32_t head = ring_head;
    uint32_t next = cd_ring_next_index(CD_RING_SECTORS, head);
    if (next == ring_tail) {
        stat_drops++;
        return false;
    }

    memcpy(ring_store[head], sector, CD_SECTOR_BYTES);

    /* Publish the data before the index that makes it visible. */
    __dmb();
    ring_head = next;
    stat_pushed++;
    return true;
}

bool __not_in_flash_func(cd_ring_pop_i2s)(uint32_t *out) {
    uint32_t tail = ring_tail;
    if (tail == ring_head) {
        stat_underruns++;
        return false;
    }

    /* Observe the index before reading the data it covers. */
    __dmb();
    cd_audio_sector_to_i2s(ring_store[tail], out);

    __dmb();
    ring_tail = cd_ring_next_index(CD_RING_SECTORS, tail);
    stat_popped++;
    return true;
}

uint32_t cd_ring_level(void) {
    /* Read tail first: if the producer advances head in between, the result is
     * an understatement of a buffer that is growing, never an overstatement. */
    uint32_t tail = ring_tail;
    __dmb();
    uint32_t head = ring_head;
    return cd_ring_level_at(CD_RING_SECTORS, head, tail);
}

uint32_t cd_ring_free(void) {
    return cd_ring_usable() - cd_ring_level();
}

uint32_t cd_ring_usable(void) {
    return cd_ring_usable_of(CD_RING_SECTORS);
}

uint32_t cd_ring_fill_permille(void) {
    uint32_t usable = cd_ring_usable();
    if (usable == 0) {
        return 0;
    }
    return (uint32_t)(((uint64_t)cd_ring_level() * 1000u) / usable);
}

cd_read_state_t cd_ring_policy(cd_read_state_t current) {
    return cd_ring_policy_next(current, cd_ring_level(), cd_ring_usable(),
                               CD_RING_LOW_WATERMARK_PCT,
                               CD_RING_HIGH_WATERMARK_PCT);
}

void cd_ring_get_stats(cd_ring_stats_t *out) {
    out->pushed = stat_pushed;
    out->popped = stat_popped;
    out->drops = stat_drops;
    out->underruns = stat_underruns;
}

uint8_t *cd_ring_storage(size_t *bytes_out) {
    if (bytes_out) {
        *bytes_out = sizeof(ring_store);
    }
    return &ring_store[0][0];
}
