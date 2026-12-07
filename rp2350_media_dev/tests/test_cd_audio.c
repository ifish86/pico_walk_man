#include <string.h>

#include "cd_audio.h"
#include "test_util.h"

static void test_geometry(void) {
    CHECK_EQ(CD_SECTOR_BYTES, 2352);
    CHECK_EQ(CD_FRAMES_PER_SECTOR, 588);
    CHECK_EQ(CD_FRAMES_PER_SECTOR * 4, CD_SECTOR_BYTES);
    CHECK_EQ(CD_WORDS_PER_SECTOR, 1176);
}

static void test_word_layout(void) {
    uint8_t sector[CD_SECTOR_BYTES];
    uint32_t out[CD_WORDS_PER_SECTOR];
    memset(sector, 0, sizeof(sector));

    /* Frame 0: left 0x1234, right 0x5678, little-endian, left first. */
    sector[0] = 0x34; sector[1] = 0x12;
    sector[2] = 0x78; sector[3] = 0x56;
    /* Frame 1: full-scale negative left, full-scale positive right. */
    sector[4] = 0x00; sector[5] = 0x80;
    sector[6] = 0xff; sector[7] = 0x7f;

    cd_audio_sector_to_i2s(sector, out);

    /* Sample in the top 16 bits, zeros below: shifted out MSB-first that is
     * 16 data bits then 16 zero bits, which is the 64 fs slot layout. */
    CHECK_EQ(out[0], 0x12340000u);
    CHECK_EQ(out[1], 0x56780000u);
    CHECK_EQ(out[2], 0x80000000u);
    CHECK_EQ(out[3], 0x7fff0000u);

    /* Everything else was zero bytes, so it must be silence. */
    for (size_t i = 4; i < CD_WORDS_PER_SECTOR; i++) {
        CHECK_EQ(out[i], 0u);
    }
}

static void test_channel_order_across_sector(void) {
    uint8_t sector[CD_SECTOR_BYTES];
    uint32_t out[CD_WORDS_PER_SECTOR];

    /* left = i, right = ~i, so a swapped or shifted channel is obvious. */
    for (unsigned i = 0; i < CD_FRAMES_PER_SECTOR; i++) {
        uint16_t l = (uint16_t)i;
        uint16_t r = (uint16_t)~l;
        sector[i * 4 + 0] = (uint8_t)(l & 0xff);
        sector[i * 4 + 1] = (uint8_t)(l >> 8);
        sector[i * 4 + 2] = (uint8_t)(r & 0xff);
        sector[i * 4 + 3] = (uint8_t)(r >> 8);
    }

    cd_audio_sector_to_i2s(sector, out);

    for (unsigned i = 0; i < CD_FRAMES_PER_SECTOR; i++) {
        CHECK_EQ(out[i * 2], (uint32_t)(uint16_t)i << 16);
        CHECK_EQ(out[i * 2 + 1], (uint32_t)(uint16_t)~(uint16_t)i << 16);
        /* The low half is always padding. */
        CHECK_EQ(out[i * 2] & 0xffffu, 0u);
        CHECK_EQ(out[i * 2 + 1] & 0xffffu, 0u);
    }
}

static void test_silence(void) {
    uint32_t out[16];
    for (size_t i = 0; i < 16; i++) {
        out[i] = 0xdeadbeefu;
    }
    cd_audio_silence_i2s(out, 16);
    for (size_t i = 0; i < 16; i++) {
        CHECK_EQ(out[i], 0u);
    }
}

int main(void) {
    test_geometry();
    test_word_layout();
    test_channel_order_across_sector();
    test_silence();
    TEST_REPORT("cd_audio");
}
