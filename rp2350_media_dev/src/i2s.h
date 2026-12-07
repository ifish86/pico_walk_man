/*
 * I2S output: PIO state machine, SRAM ping-pong, two chained DMA channels.
 *
 * Shape of it (docs/project_proposal.md section 5):
 *
 *   core 1 task  ->  fills whichever half is free
 *   DMA ch A     ->  plays half 0, chains to B
 *   DMA ch B     ->  plays half 1, chains to A
 *   PIO SM       ->  DATA / BCLK / LRCLK
 *
 * A half buffer is exactly one CD sector of audio -- CD_WORDS_PER_SECTOR
 * words, 13.3 ms -- so M5 can fill one with a single cd_ring_pop_i2s() and
 * no repacking.
 *
 * The two DMA channels chain to each other and are never left unarmed, so
 * the PIO TX FIFO cannot run dry. That matters more than it looks: BCLK and
 * LRCLK are side-set, so they only advance while instructions issue, and a
 * stalled `out` freezes both clocks. The PCM5102A has no MCLK and recovers
 * its clock from BCLK with its own PLL, so stopping them drops PLL lock and
 * pops on resync (docs/hardware.md). Repeating 13.3 ms of stale audio is the
 * better failure, and it is counted rather than hidden.
 */
#ifndef I2S_H
#define I2S_H

#include <stdbool.h>
#include <stdint.h>

#include "board_init.h"
#include "cd_audio.h"

/* Integer PIO divider, 2 instructions per BCLK, 64 BCLK per frame. */
#define MEDIA_I2S_CLKDIV               27u
#define MEDIA_I2S_PIO_CYCLES_PER_FRAME 128u

/* Exact frame rate in millihertz: 152400000 * 1000 / (27 * 128). */
#define MEDIA_I2S_FS_MILLIHZ \
    ((uint32_t)((uint64_t)MEDIA_SYS_CLOCK_HZ * 1000u \
                / (MEDIA_I2S_CLKDIV * MEDIA_I2S_PIO_CYCLES_PER_FRAME)))

/* The same rate in whole hertz, rounded. For turning frame counts into
 * seconds and for seeding a tone generator; the millihertz figure is the one
 * to quote, this one is for arithmetic that would overflow otherwise. */
#define MEDIA_I2S_FS_HZ ((MEDIA_I2S_FS_MILLIHZ + 500u) / 1000u)

/* Frames per half buffer: one CD sector. */
#define MEDIA_I2S_HALF_FRAMES CD_FRAMES_PER_SECTOR
#define MEDIA_I2S_HALF_WORDS  CD_WORDS_PER_SECTOR

/*
 * Source callback, called from core 1 with room for MEDIA_I2S_HALF_WORDS
 * words. Return false when there is nothing to play: the driver then writes
 * silence into that half and counts it as a starved fill, rather than
 * leaving the caller to guess what the buffer held.
 */
typedef bool (*media_i2s_fill_fn)(uint32_t *words, void *ctx);

typedef struct {
    uint64_t frames;      /* frames handed to the DMA since start */
    uint32_t starved;     /* halves the source could not fill -> silence */
    uint32_t late;        /* halves the DMA replayed because the fill missed */
    uint32_t fills;       /* halves filled by the source */
} media_i2s_stats_t;

/*
 * Claim the PIO, load the program and arm the DMA. Call once, from core 1,
 * after the system clock is final. Both halves start as silence, so BCLK and
 * LRCLK are running and the DAC PLL is locked before any audio arrives.
 */
void media_i2s_init(media_i2s_fill_fn fill, void *ctx);

/* Replace the source. Takes effect on the next half to come free. */
void media_i2s_set_source(media_i2s_fill_fn fill, void *ctx);

/*
 * Fill any half that has come free. Call from core 1 as often as possible;
 * it returns immediately when there is nothing to do. There is one half
 * buffer of slack, 13.3 ms, between a half coming free and the DMA needing
 * it.
 */
void media_i2s_task(void);

void media_i2s_get_stats(media_i2s_stats_t *out);
void media_i2s_reset_stats(void);

/* Measured frame rate in millihertz over the interval between two calls,
 * computed from frames actually consumed by the DMA. Returns 0 until a
 * second call. The first call starts the interval. */
uint32_t media_i2s_measure_fs_millihz(void);

#endif
