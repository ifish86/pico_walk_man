/*
 * cd_ring -- the PSRAM read-ahead buffer between the USB side and the audio
 * side. Single producer (core 0, USB), single consumer (core 1, audio).
 *
 * Storage is 3500 raw CD sectors in PSRAM, about 7.85 MiB, which is 46.6 s of
 * audio at 75 sectors/s. That is the anti-skip budget: the drive fills in
 * bursts and idles while the buffer drains.
 *
 * Rules (docs/project_proposal.md section 5):
 *  - Only the CPUs touch this buffer, through the cached alias at 0x11000000.
 *    No DMA. The XIP cache is shared by both cores, so a dirty line written by
 *    core 0 is visible to core 1 and coherency needs nothing but a barrier.
 *  - The I2S DMA reads only from the SRAM buffer that cd_ring_pop_i2s() fills.
 */
#ifndef CD_RING_H
#define CD_RING_H

#include <stdbool.h>
#include <stdint.h>

#include "cd_audio.h"
#include "cd_ring_math.h"

/* Reset to empty. Only safe when neither the producer nor the consumer is
 * running -- call it before launching core 1, or after stopping it. */
void cd_ring_reset(void);

/* Producer side (core 0). Copies CD_SECTOR_BYTES from `sector` into the ring.
 * Returns false and counts a drop when the ring is full. */
bool cd_ring_push(const uint8_t *sector);

/* Consumer side (core 1). Converts the oldest sector into CD_WORDS_PER_SECTOR
 * I2S words in `out`, which must be in SRAM. Returns false and counts an
 * underrun when the ring is empty; `out` is left untouched, so the caller
 * decides whether to emit silence. */
bool cd_ring_pop_i2s(uint32_t *out);

/* Observers. Safe to call from either core: each reads a snapshot, so the
 * answer may be stale by the time it is used, never torn. */
uint32_t cd_ring_level(void);
uint32_t cd_ring_free(void);
uint32_t cd_ring_usable(void);
uint32_t cd_ring_fill_permille(void);

/* Watermark policy over the current level. */
cd_read_state_t cd_ring_policy(cd_read_state_t current);

/* Counters, for the console and for the M4/M6 acceptance criteria. */
typedef struct {
    uint64_t pushed;    /* sectors accepted */
    uint64_t popped;    /* sectors played */
    uint64_t drops;     /* pushes refused, ring full */
    uint64_t underruns; /* pops refused, ring empty */
} cd_ring_stats_t;

void cd_ring_get_stats(cd_ring_stats_t *out);

/* Base of the ring storage, for the M0 PSRAM test only. */
uint8_t *cd_ring_storage(size_t *bytes_out);

#endif
