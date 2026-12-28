#include "cd_cdb.h"

#include <string.h>

uint16_t cd_get_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

uint32_t cd_get_be24(const uint8_t *p) {
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

uint32_t cd_get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xff);
}

static void put_be24(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 16) & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)(v & 0xff);
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xff);
    p[1] = (uint8_t)((v >> 16) & 0xff);
    p[2] = (uint8_t)((v >> 8) & 0xff);
    p[3] = (uint8_t)(v & 0xff);
}

size_t cd_cdb_read_toc(uint8_t *cdb, uint8_t format, uint8_t start_track,
                       uint16_t alloc_len, bool msf) {
    memset(cdb, 0, 10);
    cdb[0] = CD_CMD_READ_TOC;
    cdb[1] = msf ? 0x02u : 0x00u;    /* bit 1 selects MSF addressing */
    cdb[2] = (uint8_t)(format & 0x0fu);
    cdb[6] = start_track;
    put_be16(&cdb[7], alloc_len);
    return 10;
}

size_t cd_cdb_read_cd(uint8_t *cdb, uint32_t lba, uint32_t sector_count,
                      bool want_c2) {
    memset(cdb, 0, 12);
    cdb[0] = CD_CMD_READ_CD;
    cdb[1] = 0x04;                   /* expected sector type = CD-DA (001b << 2) */
    put_be32(&cdb[2], lba);
    put_be24(&cdb[6], sector_count);
    /* Byte 9, per MMC Table 34: bit 7 SYNC, bits 6-5 Header Codes, bit 4 User
     * Data, bit 3 EDC & ECC, bits 2-1 Error field, bit 0 reserved. */
    cdb[9] = 0x10;                   /* user data: 2352 bytes per sector */
    if (want_c2) {
        cdb[9] |= 0x02;              /* Error field 01b: + 294 bytes of C2 */
    }
    cdb[10] = 0x00;                  /* no subchannel */
    return 12;
}

size_t cd_cdb_mode_sense10(uint8_t *cdb, uint8_t page, uint16_t alloc_len) {
    memset(cdb, 0, 10);
    cdb[0] = CD_CMD_MODE_SENSE_10;
    /* PC (byte 2 bits 7-6) left at 00b: current values. */
    cdb[2] = (uint8_t)(page & 0x3Fu);
    cdb[7] = (uint8_t)(alloc_len >> 8);
    cdb[8] = (uint8_t)(alloc_len & 0xFFu);
    return 10;
}

size_t cd_cdb_set_cd_speed(uint8_t *cdb, uint16_t read_kbps, uint16_t write_kbps) {
    memset(cdb, 0, 12);
    cdb[0] = CD_CMD_SET_CD_SPEED;
    put_be16(&cdb[2], read_kbps);
    put_be16(&cdb[4], write_kbps);
    return 12;
}

size_t cd_cdb_test_unit_ready(uint8_t *cdb) {
    memset(cdb, 0, 6);
    cdb[0] = CD_CMD_TEST_UNIT_READY;
    return 6;
}

size_t cd_cdb_request_sense(uint8_t *cdb, uint8_t alloc_len) {
    memset(cdb, 0, 6);
    cdb[0] = CD_CMD_REQUEST_SENSE;
    cdb[4] = alloc_len;
    return 6;
}

size_t cd_cdb_start_stop_unit(uint8_t *cdb, bool start, bool load_eject, bool immed) {
    memset(cdb, 0, 6);
    cdb[0] = CD_CMD_START_STOP_UNIT;
    cdb[1] = immed ? 0x01u : 0x00u;
    cdb[4] = (uint8_t)((load_eject ? 0x02u : 0x00u) | (start ? 0x01u : 0x00u));
    return 6;
}
