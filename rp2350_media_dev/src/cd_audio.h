/*
 * CD-DA sector to I2S word conversion. Pure C -- no SDK dependencies,
 * host-testable.
 */
#ifndef CD_AUDIO_H
#define CD_AUDIO_H

#include <stddef.h>
#include <stdint.h>

/* A raw CD-DA sector is 2352 bytes: 588 stereo frames of two 16-bit signed
 * little-endian samples, left channel first. */
#define CD_SECTOR_BYTES      2352
#define CD_FRAMES_PER_SECTOR 588

/* Two I2S words per frame -- one per channel. See cd_audio_sector_to_i2s. */
#define CD_WORDS_PER_FRAME  2
#define CD_WORDS_PER_SECTOR (CD_FRAMES_PER_SECTOR * CD_WORDS_PER_FRAME)

/*
 * Convert one raw CD-DA sector into I2S words for the PIO program.
 *
 * Output format: one 32-bit word per channel, sample in the top 16 bits and
 * zeros below, left channel first. Shifted out MSB-first that gives exactly
 * the 64 fs layout the PCM5102A expects -- 16 data bits followed by 16 zero
 * bits in each 32-bit slot -- so the PIO program is a plain 32-bit `out` per
 * channel with no zero-padding loop. The DAC ignores the padding bits.
 *
 * (The alternative, one packed (L << 16) | R word per frame, can only fill a
 * 32 fs frame, so the PIO program would have to generate the padding itself.
 * See docs/project_proposal.md section 7.)
 *
 * `out` must have room for CD_WORDS_PER_SECTOR words and should be in SRAM:
 * the I2S DMA reads only from SRAM.
 */
void cd_audio_sector_to_i2s(const uint8_t *sector, uint32_t *out);

/* Fill `words` I2S words with digital silence. */
void cd_audio_silence_i2s(uint32_t *out, size_t words);

#endif
