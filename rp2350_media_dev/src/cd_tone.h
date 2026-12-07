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
 * Fill `frames` stereo frames in the I2S word layout cd_audio.h describes:
 * two 32-bit words per frame, sample in the top 16 bits, left first. The
 * same sample goes to both channels, so a scope or a meter sees identical
 * left and right -- which also makes a swapped or dead channel obvious.
 *
 * `out` needs room for frames * CD_WORDS_PER_FRAME words.
 */
void cd_tone_fill_i2s(cd_tone_t *t, uint32_t *out, size_t frames);

#endif
