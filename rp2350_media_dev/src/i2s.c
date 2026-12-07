#include "i2s.h"

#include <string.h>

#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/sync.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

#include "i2s.pio.h"

/* The PIO program side-sets BCLK and LRCLK from one contiguous 2-bit base
 * and sets all three pin directions in a single call, so the three pins must
 * be consecutive in this order. Both facts are recorded in
 * boards/rp2350_media_dev.h; these keep them true. */
_Static_assert(PICO_MEDIA_I2S_BCLK_PIN == PICO_MEDIA_I2S_DATA_PIN + 1,
               "BCLK must be DATA+1");
_Static_assert(PICO_MEDIA_I2S_LRCLK_PIN == PICO_MEDIA_I2S_BCLK_PIN + 1,
               "LRCLK must be BCLK+1 for the 2-bit side-set base");

/* 44,097.222 Hz. If a clock change ever moves this out of range the DAC is
 * still in spec but the pitch error stops being inaudible, so fail the
 * build rather than ship it quietly. */
_Static_assert(MEDIA_I2S_FS_MILLIHZ > 44000000u && MEDIA_I2S_FS_MILLIHZ < 44200000u,
               "I2S frame rate is not within 0.25% of 44.1 kHz");

/* Half buffers live in SRAM: the I2S DMA must never read PSRAM, which shares
 * the QMI with flash (project_proposal.md section 5). */
static uint32_t half_buf[2][MEDIA_I2S_HALF_WORDS];

enum half_state {
    HALF_PLAYING = 0, /* the DMA is reading it now */
    HALF_FREE,        /* played out, waiting for the source */
    HALF_READY        /* filled, waiting for the DMA */
};

static volatile uint8_t half_state[2];

static PIO  i2s_pio;
static uint i2s_sm;
static uint i2s_offset;
static int  dma_ch[2] = { -1, -1 };

static media_i2s_fill_fn source_fill;
static void             *source_ctx;

static volatile uint64_t stat_frames;
static volatile uint32_t stat_starved;
static volatile uint32_t stat_late;
static volatile uint32_t stat_fills;

static uint64_t fs_last_frames;
static uint32_t fs_last_us;
static bool     fs_have_mark;

/*
 * Runs on core 1, out of RAM: this is the audio path's only interrupt and it
 * must not wait on flash through the QMI while the USB side is reading PSRAM.
 */
static void __not_in_flash_func(i2s_dma_irq)(void) {
    uint32_t ints = dma_hw->ints1;

    for (uint h = 0; h < 2u; h++) {
        uint32_t bit = 1u << (uint)dma_ch[h];
        if (!(ints & bit)) {
            continue;
        }
        dma_hw->ints1 = bit;

        /* This channel has finished and has already chained to the other,
         * so the other half is playing as of now. If the source had not
         * filled it, the DMA is re-reading whatever it held: 13.3 ms of
         * stale audio. Count it; there is nothing to be done after the
         * fact, and stopping the clocks to avoid it would be worse. */
        uint other = h ^ 1u;
        if (half_state[other] != HALF_READY) {
            stat_late++;
        }
        half_state[other] = HALF_PLAYING;

        /* Rewind this channel for its next turn. A chained channel resumes
         * from wherever its address counter stopped, so without this it
         * would walk off the end of the buffer. */
        dma_channel_set_read_addr((uint)dma_ch[h], half_buf[h], false);
        dma_channel_set_trans_count((uint)dma_ch[h], MEDIA_I2S_HALF_WORDS, false);

        stat_frames += MEDIA_I2S_HALF_FRAMES;
        half_state[h] = HALF_FREE;
    }
}

void media_i2s_init(media_i2s_fill_fn fill, void *ctx) {
    source_fill = fill;
    source_ctx = ctx;

    /* Silence in both halves before anything starts, so the DAC sees clocks
     * and a locked PLL before it sees audio. */
    cd_audio_silence_i2s(half_buf[0], MEDIA_I2S_HALF_WORDS);
    cd_audio_silence_i2s(half_buf[1], MEDIA_I2S_HALF_WORDS);
    half_state[0] = HALF_PLAYING;
    half_state[1] = HALF_READY;

    stat_frames = 0;
    stat_starved = 0;
    stat_late = 0;
    stat_fills = 0;
    fs_have_mark = false;

    bool got = pio_claim_free_sm_and_add_program(&media_i2s_program,
                                                 &i2s_pio, &i2s_sm, &i2s_offset);
    hard_assert(got);

    media_i2s_program_init(i2s_pio, i2s_sm, i2s_offset,
                           PICO_MEDIA_I2S_DATA_PIN, PICO_MEDIA_I2S_BCLK_PIN,
                           MEDIA_I2S_CLKDIV);

    dma_ch[0] = dma_claim_unused_channel(true);
    dma_ch[1] = dma_claim_unused_channel(true);

    for (uint h = 0; h < 2u; h++) {
        dma_channel_config c = dma_channel_get_default_config((uint)dma_ch[h]);
        channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
        channel_config_set_read_increment(&c, true);
        channel_config_set_write_increment(&c, false);
        channel_config_set_dreq(&c, pio_get_dreq(i2s_pio, i2s_sm, true));
        /* Each half hands straight over to the other, so the FIFO is fed
         * without waiting for the interrupt to be serviced. */
        channel_config_set_chain_to(&c, (uint)dma_ch[h ^ 1u]);

        dma_channel_configure((uint)dma_ch[h], &c,
                              &i2s_pio->txf[i2s_sm],
                              half_buf[h],
                              MEDIA_I2S_HALF_WORDS,
                              false);
        dma_channel_set_irq1_enabled((uint)dma_ch[h], true);
    }

    /* DMA_IRQ_1 so core 0 keeps IRQ 0 free for the USB side. irq_set_enabled
     * acts on the calling core, which is why init must run on core 1. */
    irq_set_exclusive_handler(DMA_IRQ_1, i2s_dma_irq);
    irq_set_enabled(DMA_IRQ_1, true);

    /* Prime the FIFO before the state machine runs, so the first `out` never
     * stalls and the clocks start clean. */
    dma_channel_start((uint)dma_ch[0]);
    pio_sm_set_enabled(i2s_pio, i2s_sm, true);
}

void media_i2s_set_source(media_i2s_fill_fn fill, void *ctx) {
    source_ctx = ctx;
    __dmb();
    source_fill = fill;
}

void __not_in_flash_func(media_i2s_task)(void) {
    for (uint h = 0; h < 2u; h++) {
        if (half_state[h] != HALF_FREE) {
            continue;
        }

        media_i2s_fill_fn fill = source_fill;
        bool filled = false;
        if (fill != NULL) {
            filled = fill(half_buf[h], source_ctx);
        }
        if (!filled) {
            cd_audio_silence_i2s(half_buf[h], MEDIA_I2S_HALF_WORDS);
            stat_starved++;
        } else {
            stat_fills++;
        }

        /* The buffer writes must be visible before the IRQ can see READY. */
        __dmb();
        half_state[h] = HALF_READY;
    }
}

void media_i2s_get_stats(media_i2s_stats_t *out) {
    /* Each field is read as a snapshot; frames is 64-bit so take it twice
     * and retry if the low half rolled under us. */
    uint64_t f1, f2;
    do {
        f1 = stat_frames;
        out->starved = stat_starved;
        out->late = stat_late;
        out->fills = stat_fills;
        f2 = stat_frames;
    } while (f1 != f2);
    out->frames = f2;
}

void media_i2s_reset_stats(void) {
    stat_starved = 0;
    stat_late = 0;
    stat_fills = 0;
    fs_have_mark = false;
}

uint32_t media_i2s_measure_fs_millihz(void) {
    uint64_t frames = stat_frames;
    uint32_t now_us = time_us_32();

    if (!fs_have_mark) {
        fs_last_frames = frames;
        fs_last_us = now_us;
        fs_have_mark = true;
        return 0u;
    }

    uint32_t elapsed_us = now_us - fs_last_us;
    uint64_t delta = frames - fs_last_frames;
    fs_last_frames = frames;
    fs_last_us = now_us;

    if (elapsed_us == 0u) {
        return 0u;
    }
    /* frames per second, in millihertz: delta * 1e6 / us * 1000. */
    return (uint32_t)((delta * 1000000000ull) / (uint64_t)elapsed_us);
}
