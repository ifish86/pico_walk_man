#include "cd_audio.h"

void cd_audio_sector_to_i2s(const uint8_t *sector, uint32_t *out) {
    /* Byte-wise reads: the source is little-endian by CD definition rather
     * than by host convention, and may be unaligned. */
    for (size_t i = 0; i < CD_FRAMES_PER_SECTOR; i++) {
        const uint8_t *p = sector + i * 4u;
        uint32_t l = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
        uint32_t r = (uint32_t)p[2] | ((uint32_t)p[3] << 8);
        out[i * 2u]      = l << 16;
        out[i * 2u + 1u] = r << 16;
    }
}

void cd_audio_silence_i2s(uint32_t *out, size_t words) {
    for (size_t i = 0; i < words; i++) {
        out[i] = 0;
    }
}
