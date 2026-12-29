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

/*
 * What the clocking mode implies. Derived here rather than declared in the
 * board header, because three independent flags would have eight states of
 * which two are legal, and the illegal ones fail silently.
 */
#if PICO_MEDIA_I2S_MODE == MEDIA_I2S_SLAVE
#  define MEDIA_I2S_CLOCKS_ARE_OUTPUTS 0
#else
#  define MEDIA_I2S_CLOCKS_ARE_OUTPUTS 1
#endif

#if defined(PICO_MEDIA_I2S_MCLK_PIN)
#  define MEDIA_I2S_HAS_MCLK 1
#else
#  define MEDIA_I2S_HAS_MCLK 0
#endif

/* Integer PIO divider, 2 instructions per BCLK, 64 BCLK per frame. */
#define MEDIA_I2S_CLKDIV               27u
#define MEDIA_I2S_PIO_CYCLES_PER_FRAME 128u

/*
 * The frame rate in millihertz.
 *
 * In master mode this is a derivation: whatever clk_sys and the divider
 * produce is what the DAC gets, exactly. In slave mode it is a DECLARATION
 * about someone else's crystal, and clk_sys has nothing to do with it.
 *
 * Getting this wrong is quiet and expensive: every elapsed and remaining
 * time on the panel, and the seconds-from-frames arithmetic behind them,
 * reads through this constant.
 */
#if MEDIA_I2S_CLOCKS_ARE_OUTPUTS
/* 152400000 * 1000 / (27 * 128) in mode 0; exactly 44100000 in mode 1. */
#define MEDIA_I2S_FS_MILLIHZ \
    ((uint32_t)((uint64_t)MEDIA_SYS_CLOCK_HZ * 1000u \
                / (MEDIA_I2S_CLKDIV * MEDIA_I2S_PIO_CYCLES_PER_FRAME)))
#else
/* The codec divides its own master clock down; we only receive the result. */
#define MEDIA_I2S_FS_MILLIHZ \
    ((uint32_t)((uint64_t)PICO_MEDIA_I2S_EXT_MCLK_HZ * 1000u \
                / PICO_MEDIA_I2S_EXT_MCLK_RATIO))
#endif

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

/*
 * Checks that used to be prose.
 *
 * Master mode side-sets BCLK and LRCLK from one contiguous 2-bit base, and
 * media_i2s_program_init() calls pio_sm_set_consecutive_pindirs(..., data_pin,
 * 3, true). Move the three pins apart and that compiles clean, then outputs
 * garbage. Slave mode has no such rule: `wait n gpio N` takes an absolute pin
 * number, so the inputs can go anywhere.
 */
#if MEDIA_I2S_CLOCKS_ARE_OUTPUTS
_Static_assert(PICO_MEDIA_I2S_BCLK_PIN == PICO_MEDIA_I2S_DATA_PIN + 1,
               "master mode: BCLK must be DATA + 1 (one contiguous side-set "
               "base, and one pindirs call covering all three)");
_Static_assert(PICO_MEDIA_I2S_LRCLK_PIN == PICO_MEDIA_I2S_BCLK_PIN + 1,
               "master mode: LRCLK must be BCLK + 1");
#endif

_Static_assert(MEDIA_I2S_FS_MILLIHZ > 44000000u && MEDIA_I2S_FS_MILLIHZ < 44200000u,
               "frame rate is not within 0.25% of 44.1 kHz -- check the clock "
               "tree for this mode before trusting any elapsed time");

#if PICO_MEDIA_I2S_MODE == MEDIA_I2S_MASTER_EXTERNAL
#  if XOSC_HZ != 22579200
#    error "MASTER_EXTERNAL needs XOSC_HZ=22579200 for the PLL settings in board_init.h. Set XOSC_HZ (in Hz), not XOSC_KHZ."
#  endif
#endif

#if PICO_MEDIA_I2S_MODE == MEDIA_I2S_SLAVE
#  error "MEDIA_I2S_SLAVE is declared but not implemented: i2s.pio still side-sets BCLK/LRCLK, and the codec needs a driver (see README, Retargeting to a HiFiBerry Digi+ Pro). Remove this #error once the slave program and the DIT bring-up exist."
#endif

/* Measured frame rate in millihertz over the interval between two calls,
 * computed from frames actually consumed by the DMA. Returns 0 until a
 * second call. The first call starts the interval. */
uint32_t media_i2s_measure_fs_millihz(void);

#endif
