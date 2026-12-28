#include <string.h>

#include "cd_cdb.h"
#include "test_util.h"

static void test_be_helpers(void) {
    const uint8_t p[4] = {0x12, 0x34, 0x56, 0x78};
    CHECK_EQ(cd_get_be16(p), 0x1234u);
    CHECK_EQ(cd_get_be24(p), 0x123456u);
    CHECK_EQ(cd_get_be32(p), 0x12345678u);

    /* Top bit set must not sign-extend into the 32-bit result. */
    const uint8_t q[4] = {0xff, 0xff, 0xff, 0xff};
    CHECK_EQ(cd_get_be32(q), 0xffffffffu);
}

static void test_read_toc(void) {
    uint8_t cdb[CD_CDB_MAX_LEN];

    /* LBA form, format 0, from the first track, 804-byte allocation. */
    CHECK_EQ(cd_cdb_read_toc(cdb, CD_TOC_FORMAT_TOC, 0, 804, false), 10);
    CHECK_EQ(cdb[0], 0x43);
    CHECK_EQ(cdb[1], 0x00); /* MSF bit clear = LBA addressing */
    CHECK_EQ(cdb[2], 0x00); /* format 0 */
    CHECK_EQ(cdb[3], 0x00);
    CHECK_EQ(cdb[4], 0x00);
    CHECK_EQ(cdb[5], 0x00);
    CHECK_EQ(cdb[6], 0x00); /* start track */
    CHECK_EQ(cdb[7], 0x03); /* 804 = 0x0324, big-endian */
    CHECK_EQ(cdb[8], 0x24);
    CHECK_EQ(cdb[9], 0x00);

    /* MSF form sets bit 1 only. */
    CHECK_EQ(cd_cdb_read_toc(cdb, CD_TOC_FORMAT_TOC, 1, 12, true), 10);
    CHECK_EQ(cdb[1], 0x02);
    CHECK_EQ(cdb[6], 0x01);
    CHECK_EQ(cdb[7], 0x00);
    CHECK_EQ(cdb[8], 0x0c);

    /* The format field is 4 bits wide and must not bleed into bits 7:4. */
    cd_cdb_read_toc(cdb, CD_TOC_FORMAT_CD_TEXT, 0, 4, false);
    CHECK_EQ(cdb[2], 0x05);
    cd_cdb_read_toc(cdb, 0xff, 0, 4, false);
    CHECK_EQ(cdb[2], 0x0f);
}

static void test_read_cd(void) {
    uint8_t cdb[CD_CDB_MAX_LEN];

    CHECK_EQ(cd_cdb_read_cd(cdb, 0x00112233u, 27, false), 12);
    CHECK_EQ(cdb[0], 0xbe);
    CHECK_EQ(cdb[1], 0x04); /* expected sector type = CD-DA */
    CHECK_EQ(cdb[2], 0x00); /* LBA, big-endian */
    CHECK_EQ(cdb[3], 0x11);
    CHECK_EQ(cdb[4], 0x22);
    CHECK_EQ(cdb[5], 0x33);
    CHECK_EQ(cdb[6], 0x00); /* sector count, 24-bit big-endian */
    CHECK_EQ(cdb[7], 0x00);
    CHECK_EQ(cdb[8], 27);
    CHECK_EQ(cdb[9], 0x10); /* user data only -> 2352 bytes per sector */
    CHECK_EQ(cdb[10], 0x00); /* no subchannel */
    CHECK_EQ(cdb[11], 0x00);

    /* A 24-bit count must fill all three bytes. */
    cd_cdb_read_cd(cdb, 0, 0x00abcdefu, false);
    CHECK_EQ(cdb[6], 0xab);
    CHECK_EQ(cdb[7], 0xcd);
    CHECK_EQ(cdb[8], 0xef);

    /* The highest LBA a 32-bit field can carry. */
    cd_cdb_read_cd(cdb, 0xffffffffu, 1, false);
    CHECK_EQ(cdb[2], 0xff);
    CHECK_EQ(cdb[5], 0xff);
}

static void test_set_cd_speed(void) {
    uint8_t cdb[CD_CDB_MAX_LEN];

    /* 4x is what section 6 asks for: 4 * 176 kB/s = 704. */
    CHECK_EQ(cd_cdb_set_cd_speed(cdb, CD_SPEED_KBPS(4), CD_SPEED_FASTEST), 12);
    CHECK_EQ(cdb[0], 0xbb);
    CHECK_EQ(cdb[1], 0x00);
    CHECK_EQ(cd_get_be16(&cdb[2]), 704u);
    CHECK_EQ(cd_get_be16(&cdb[4]), 0xffffu);

    /* 2x, the speed the M0 bandwidth note recommends targeting. */
    cd_cdb_set_cd_speed(cdb, CD_SPEED_KBPS(2), CD_SPEED_FASTEST);
    CHECK_EQ(cd_get_be16(&cdb[2]), 352u);
}

static void test_simple_commands(void) {
    uint8_t cdb[CD_CDB_MAX_LEN];

    CHECK_EQ(cd_cdb_test_unit_ready(cdb), 6);
    CHECK_EQ(cdb[0], 0x00);
    for (int i = 1; i < 6; i++) {
        CHECK_EQ(cdb[i], 0x00);
    }

    CHECK_EQ(cd_cdb_request_sense(cdb, 18), 6);
    CHECK_EQ(cdb[0], 0x03);
    CHECK_EQ(cdb[4], 18);

    /* Spin up. */
    CHECK_EQ(cd_cdb_start_stop_unit(cdb, true, false, false), 6);
    CHECK_EQ(cdb[0], 0x1b);
    CHECK_EQ(cdb[1], 0x00);
    CHECK_EQ(cdb[4], 0x01);

    /* Spin down, which is the section 5 idle policy. */
    cd_cdb_start_stop_unit(cdb, false, false, true);
    CHECK_EQ(cdb[1], 0x01); /* immediate */
    CHECK_EQ(cdb[4], 0x00);

    /* Eject. */
    cd_cdb_start_stop_unit(cdb, false, true, false);
    CHECK_EQ(cdb[4], 0x02);

    /* Load: close the tray. The same bit pair as eject with START set, which
     * is why the two are one builder and not two. */
    cd_cdb_start_stop_unit(cdb, true, true, true);
    CHECK_EQ(cdb[0], 0x1b);
    CHECK_EQ(cdb[1], 0x01);
    CHECK_EQ(cdb[4], 0x03);

    /* The four combinations are distinct, and nothing else in byte 4 is
     * set: a stray power-condition nibble would be a different command. */
    uint8_t seen[4];
    for (unsigned i = 0; i < 4u; i++) {
        cd_cdb_start_stop_unit(cdb, (i & 1u) != 0u, (i & 2u) != 0u, false);
        CHECK_EQ(cdb[4] & 0xfcu, 0x00u);
        seen[i] = cdb[4];
    }
    for (unsigned i = 0; i < 4u; i++) {
        for (unsigned j = i + 1u; j < 4u; j++) {
            CHECK(seen[i] != seen[j]);
        }
    }
}

/* A builder must not leave stale bytes from a previous, longer command. */
static void test_no_stale_bytes(void) {
    uint8_t cdb[CD_CDB_MAX_LEN];
    memset(cdb, 0xa5, sizeof(cdb));
    cd_cdb_read_toc(cdb, CD_TOC_FORMAT_TOC, 0, 4, false);
    for (int i = 0; i < 10; i++) {
        CHECK(cdb[i] != 0xa5 || i == 0);
    }
    CHECK_EQ(cdb[3], 0x00);
    CHECK_EQ(cdb[5], 0x00);

    memset(cdb, 0xa5, sizeof(cdb));
    cd_cdb_test_unit_ready(cdb);
    CHECK_EQ(cdb[5], 0x00);
}

int main(void) {
    test_be_helpers();
    test_read_toc();
    test_read_cd();
    test_set_cd_speed();
    test_simple_commands();
    test_no_stale_bytes();
    TEST_REPORT("cd_cdb");
}
