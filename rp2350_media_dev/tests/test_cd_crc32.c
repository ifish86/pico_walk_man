#include <string.h>

#include "cd_crc32.h"
#include "test_util.h"

static uint32_t crc_str(const char *s) {
    return cd_crc32_update(0, (const uint8_t *)s, strlen(s));
}

static void test_known_vectors(void) {
    /* The standard zlib/PNG CRC-32 vectors. If these pass, Python's
     * zlib.crc32() over the same bytes gives the same answer, which is the
     * whole point of choosing this variant. */
    CHECK_EQ(crc_str(""), 0x00000000u);
    CHECK_EQ(crc_str("a"), 0xe8b7be43u);
    CHECK_EQ(crc_str("abc"), 0x352441c2u);
    CHECK_EQ(crc_str("message digest"), 0x20159d7fu);
    CHECK_EQ(crc_str("123456789"), 0xcbf43926u);
    CHECK_EQ(crc_str("abcdefghijklmnopqrstuvwxyz"), 0x4c2750bdu);
    CHECK_EQ(crc_str("The quick brown fox jumps over the lazy dog"), 0x414fa339u);
}

static void test_incremental_matches_whole(void) {
    /* Accumulating across chunks must equal one pass. The firmware feeds one
     * READ CD chunk at a time, so this is the property it depends on. */
    uint8_t buf[997];
    for (size_t i = 0; i < sizeof(buf); i++) {
        buf[i] = (uint8_t)(i * 31u + 7u);
    }

    uint32_t whole = cd_crc32_update(0, buf, sizeof(buf));

    for (size_t split = 0; split <= sizeof(buf); split += 7) {
        uint32_t crc = cd_crc32_update(0, buf, split);
        crc = cd_crc32_update(crc, buf + split, sizeof(buf) - split);
        CHECK_EQ(crc, whole);
    }

    /* Many small chunks, as the real sector loop does. */
    uint32_t crc = 0;
    for (size_t i = 0; i < sizeof(buf); i++) {
        crc = cd_crc32_update(crc, buf + i, 1);
    }
    CHECK_EQ(crc, whole);
}

static void test_empty_update_is_identity(void) {
    /* A zero-length chunk must not disturb the accumulator: the read loop can
     * legitimately plan a chunk of 0 sectors when the ring is full. */
    uint32_t crc = crc_str("abc");
    CHECK_EQ(cd_crc32_update(crc, (const uint8_t *)"", 0), crc);
    CHECK_EQ(cd_crc32_update(crc, NULL, 0), crc);
}

static void test_sensitive_to_everything(void) {
    uint8_t a[2352];
    uint8_t b[2352];
    memset(a, 0, sizeof(a));
    memset(b, 0, sizeof(b));

    uint32_t base = cd_crc32_update(0, a, sizeof(a));

    /* A single flipped bit anywhere in a sector must change the result. This
     * is what makes the whole-track CRC a meaningful comparison against a
     * rip rather than a weak sanity check. */
    for (size_t byte = 0; byte < sizeof(b); byte += 97) {
        for (int bit = 0; bit < 8; bit++) {
            b[byte] = (uint8_t)(1u << bit);
            CHECK(cd_crc32_update(0, b, sizeof(b)) != base);
            b[byte] = 0;
        }
    }

    /* Order matters: swapping two bytes changes the CRC. */
    uint8_t c[4] = {1, 2, 3, 4};
    uint8_t d[4] = {1, 3, 2, 4};
    CHECK(cd_crc32_update(0, c, 4) != cd_crc32_update(0, d, 4));

    /* Length matters: trailing zeros are not invisible. */
    uint8_t z[8] = {0};
    CHECK(cd_crc32_update(0, z, 4) != cd_crc32_update(0, z, 8));
}

int main(void) {
    test_known_vectors();
    test_incremental_matches_whole();
    test_empty_update_is_identity();
    test_sensitive_to_everything();
    TEST_REPORT("cd_crc32");
}
