#include "cd_tone.h"

#include <math.h>

#include "cd_audio.h"

/* M_PI is a POSIX extension, not C11, and the firmware builds with -std=c11.
 * Spelling it out keeps the pure modules free of feature-test macros. */
#define CD_TONE_TWO_PI 6.283185307179586476925286766559

static int16_t sine_table[CD_TONE_TABLE_LEN];
static int table_ready;

void cd_tone_table_init(void) {
    if (table_ready) {
        return;
    }
    for (uint32_t i = 0; i < CD_TONE_TABLE_LEN; i++) {
        double theta = CD_TONE_TWO_PI * (double)i / (double)CD_TONE_TABLE_LEN;
        /* Round rather than truncate: truncation biases every entry toward
         * zero and shows up as second-harmonic distortion. */
        double v = sin(theta) * (double)CD_TONE_AMP_FULL;
        sine_table[i] = (int16_t)(v >= 0.0 ? v + 0.5 : v - 0.5);
    }
    table_ready = 1;
}

int16_t cd_tone_table_entry(uint32_t index) {
    return sine_table[index & (CD_TONE_TABLE_LEN - 1u)];
}

uint32_t cd_tone_phase_inc(uint32_t fs_hz, uint32_t freq_hz) {
    if (fs_hz == 0u) {
        return 0u;
    }
    /* inc = freq / fs of a full turn, in Q0.32. Done in 64 bits so neither
     * the shift nor the division loses anything. */
    uint64_t inc = ((uint64_t)freq_hz << 32) / (uint64_t)fs_hz;
    if (inc > 0xffffffffu) {
        inc = 0xffffffffu; /* at or above fs: meaningless, but do not wrap */
    }
    return (uint32_t)inc;
}

void cd_tone_init(cd_tone_t *t, uint32_t fs_hz, uint32_t freq_hz, int32_t amp) {
    if (amp < 0) {
        amp = 0;
    }
    if (amp > CD_TONE_AMP_FULL) {
        amp = CD_TONE_AMP_FULL;
    }
    t->phase = 0u;
    t->inc = cd_tone_phase_inc(fs_hz, freq_hz);
    t->amp = amp;
}

void cd_tone_set_freq(cd_tone_t *t, uint32_t fs_hz, uint32_t freq_hz) {
    t->inc = cd_tone_phase_inc(fs_hz, freq_hz);
}

int16_t cd_tone_next(cd_tone_t *t) {
    uint32_t phase = t->phase;
    t->phase = phase + t->inc;

    uint32_t idx  = phase >> (32u - CD_TONE_TABLE_BITS);
    /* The 16 bits below the table index are the interpolation weight. */
    uint32_t frac = (phase >> (16u - CD_TONE_TABLE_BITS)) & 0xffffu;

    int32_t a = sine_table[idx];
    int32_t b = sine_table[(idx + 1u) & (CD_TONE_TABLE_LEN - 1u)];

    /* Widest intermediate here is (b - a) * frac. The table step never
     * exceeds ceil(2*pi/2048 * 32767) = 101, so this stays far inside
     * int32_t.
     *
     * The + 32768 rounds to nearest. Without it the shift alone floors, and
     * a floor is not symmetric about zero: every interpolated sample would
     * be biased downward by up to half an LSB, which over a cycle is a DC
     * offset rather than noise. A DC offset on a tone is a thump when it
     * starts and a wasted bit of headroom while it plays.
     * test_no_dc() in tests/test_cd_tone.c is what caught this. */
    int32_t v = a + (((b - a) * (int32_t)frac + 32768) >> 16);

    /* v and amp are both at most 32767, so the product fits int32_t. */
    return (int16_t)((v * t->amp) / CD_TONE_AMP_FULL);
}

void cd_tone_fill_i2s_ch(cd_tone_t *t, uint32_t *out, size_t frames,
                         unsigned mask) {
    for (size_t i = 0; i < frames; i++) {
        /* Advance the phase once per frame whatever the mask, so a muted
         * channel does not detune the other one. */
        uint32_t s = (uint32_t)(uint16_t)cd_tone_next(t) << 16;
        out[i * CD_WORDS_PER_FRAME]      = (mask & CD_TONE_CH_LEFT) ? s : 0u;
        out[i * CD_WORDS_PER_FRAME + 1u] = (mask & CD_TONE_CH_RIGHT) ? s : 0u;
    }
}

void cd_tone_fill_i2s(cd_tone_t *t, uint32_t *out, size_t frames) {
    cd_tone_fill_i2s_ch(t, out, frames, CD_TONE_CH_BOTH);
}
