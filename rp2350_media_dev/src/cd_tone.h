/*
 * Test tone generator. Pure C -- no SDK dependencies, host-testable.
 *
 * M4 needs a 1 kHz sine to prove the I2S path is clean, and "clean" is
 * judged by ear, so the generator must not contribute artefacts of its own.
 * A phase accumulator with a linearly interpolated table does that: the
 * phase is exact to 1 part in 2^32 regardless of how the frequency divides
 * into the sample rate, and interpolating a 2048-entry table keeps harmonic
 * distortion near -90 dB, well under the 16-bit noise floor.
 *
 * The alternative -- a table holding a whole number of periods -- is exact
 * but only for frequencies where fs/gcd(fs, f) is a sane table size, which
 * 1 kHz happens to satisfy (441 samples, 10 periods) and most frequencies
 * do not. Not worth two code paths.
 */
#ifndef CD_TONE_H
#define CD_TONE_H

#include <stddef.h>
#include <stdint.h>

#define CD_TONE_TABLE_BITS 11u
#define CD_TONE_TABLE_LEN  (1u << CD_TONE_TABLE_BITS) /* 2048 */

/* Full scale for the amplitude argument below. */
#define CD_TONE_AMP_FULL 32767

/*
 * Build the shared sine table. Must be called once before any cd_tone_init.
 *
 * This is the only place in the audio path that touches floating point or
 * math.h, and it runs once at startup, never in the hot path.
 */
void cd_tone_table_init(void);

/* One entry of the table, for tests. Index is taken modulo the length. */
int16_t cd_tone_table_entry(uint32_t index);

typedef struct {
    uint32_t phase; /* Q0.32 turns: the whole 32-bit range is one cycle */
    uint32_t inc;   /* phase added per frame */
    int32_t  amp;   /* 0..CD_TONE_AMP_FULL */
} cd_tone_t;

/* Set up a tone. `amp` is clamped to 0..CD_TONE_AMP_FULL; phase starts at 0,
 * so the first sample is always 0 and a tone never starts with a step. */
void cd_tone_init(cd_tone_t *t, uint32_t fs_hz, uint32_t freq_hz, int32_t amp);

/* Retune without touching the phase, so changing frequency mid-tone does
 * not produce a discontinuity. */
void cd_tone_set_freq(cd_tone_t *t, uint32_t fs_hz, uint32_t freq_hz);

/* The phase increment a frequency needs, exposed for tests. */
uint32_t cd_tone_phase_inc(uint32_t fs_hz, uint32_t freq_hz);

/* Next sample, advancing the phase by one frame. */
int16_t cd_tone_next(cd_tone_t *t);

/*
 * Which channels get the tone. The others get digital silence.
 *
 * This exists because a tone in both channels cannot detect a channel swap:
 * the two words are bit-identical, so left and right are indistinguishable by
 * ear, on a scope and in a capture. M4's `run 600` could not have caught a
 * swap, and did not. Driving one channel at a time is the only thing that
 * proves the whole path -- PIO word order, LRCLK phase, the DAC's one-bit
 * delay and the wiring -- lands word 0 in the left ear.
 */
#define CD_TONE_CH_LEFT  0x1u
#define CD_TONE_CH_RIGHT 0x2u
#define CD_TONE_CH_BOTH  (CD_TONE_CH_LEFT | CD_TONE_CH_RIGHT)

/*
 * Fill `frames` stereo frames in the I2S word layout cd_audio.h describes:
 * two 32-bit words per frame, sample in the top 16 bits, left first. Channels
 * not named in `mask` are filled with digital silence.
 *
 * The phase advances once per frame whatever the mask, so muting a channel
 * does not change the frequency of the one that is left.
 *
 * `out` needs room for frames * CD_WORDS_PER_FRAME words.
 */
void cd_tone_fill_i2s_ch(cd_tone_t *t, uint32_t *out, size_t frames,
                         unsigned mask);

/* Both channels: the same sample in each, which makes a dead channel obvious
 * but a swapped one invisible. Use cd_tone_fill_i2s_ch() to test ordering. */
void cd_tone_fill_i2s(cd_tone_t *t, uint32_t *out, size_t frames);

#endif
