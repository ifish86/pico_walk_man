/*
 * SCSI / MMC command descriptor block builders. Pure C -- no SDK
 * dependencies, host-testable.
 *
 * TinyUSB's SCSI enum stops at the block-device commands; the MMC commands an
 * optical drive needs (READ TOC, READ CD, SET CD SPEED) are defined here.
 * Every builder writes into a caller-supplied buffer of at least
 * CD_CDB_MAX_LEN bytes and returns the CDB length to put in cbw.cmd_len.
 */
#ifndef CD_CDB_H
#define CD_CDB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CD_CDB_MAX_LEN 12

/* Opcodes. The first two are plain SCSI; the rest are MMC. */
#define CD_CMD_TEST_UNIT_READY   0x00
#define CD_CMD_REQUEST_SENSE     0x03
#define CD_CMD_START_STOP_UNIT   0x1B
#define CD_CMD_READ_TOC          0x43
#define CD_CMD_SET_CD_SPEED      0xBB
#define CD_CMD_READ_CD           0xBE
#define CD_CMD_MODE_SENSE_10     0x5A

/* READ TOC formats (CDB byte 2, bits 3:0). */
#define CD_TOC_FORMAT_TOC          0
#define CD_TOC_FORMAT_SESSION_INFO 1
#define CD_TOC_FORMAT_FULL_TOC     2
#define CD_TOC_FORMAT_CD_TEXT      5

/* 1x CD-DA is 75 sectors/s of 2352 bytes = 176.4 kB/s. SET CD SPEED takes
 * kB/s, so a speed multiple is that times 176. */
#define CD_SPEED_KBPS_1X 176
#define CD_SPEED_KBPS(mult) ((uint16_t)((mult) * CD_SPEED_KBPS_1X))
#define CD_SPEED_FASTEST 0xFFFF

/*
 * READ TOC/PMA/ATIP (0x43), 10-byte CDB.
 *
 * `msf` false gives LBA addressing, which is what the player wants: track
 * start addresses come back as 32-bit big-endian LBAs. `msf` true returns
 * MSF timecodes instead, which need CD_MSF_LBA_OFFSET removed.
 *
 * `start_track` is the first track to report; 0 means "from the beginning".
 */
size_t cd_cdb_read_toc(uint8_t *cdb, uint8_t format, uint8_t start_track,
                       uint16_t alloc_len, bool msf);

/*
 * READ CD (0xBE), 12-byte CDB: CD-DA sectors, user data, no subchannel.
 *
 * Expected sector type is set to CD-DA, which makes the drive refuse data
 * sectors rather than silently returning something of a different size.
 * `sector_count` is a 24-bit field.
 *
 * With `want_c2` false each sector is exactly CD_SECTOR_BYTES (2352). With it
 * true the drive appends the 294-byte C2 error block, making the stride
 * CD_READ_SECTOR_STRIDE_C2 (2646) -- see cd_read.h, because that changes how
 * many sectors fit in one transfer.
 *
 * MMC (X3T10/1048D) Table 34 puts the Error field in byte 9 bits 2-1, and
 * Table 36 gives 01b as "C2 error block data ... 2352 bits or 294 bytes".
 * 10b would add a Block Error Byte and a pad byte on top; it is not used
 * here, because that byte is only the logical OR of the 294 and we would
 * rather walk them ourselves than carry two sources of the same truth.
 */
size_t cd_cdb_read_cd(uint8_t *cdb, uint32_t lba, uint32_t sector_count,
                      bool want_c2);

/*
 * MODE SENSE (10) (0x5Ah) for one page, 10-byte CDB. Used for page 2Ah, the
 * CD/DVD Capabilities and Mechanical Status page, whose byte 5 bit 4 is the
 * only trustworthy answer to "does this drive do C2 at all".
 */
#define CD_MODE_PAGE_CD_CAPABILITIES 0x2A
size_t cd_cdb_mode_sense10(uint8_t *cdb, uint8_t page, uint16_t alloc_len);

/*
 * SET CD SPEED (0xBB), 12-byte CDB. Speeds are in kB/s; CD_SPEED_FASTEST
 * asks for the drive's maximum. Drives may ignore this entirely, so treat
 * a failure as advisory.
 */
size_t cd_cdb_set_cd_speed(uint8_t *cdb, uint16_t read_kbps, uint16_t write_kbps);

/* TEST UNIT READY (0x00), 6-byte CDB. No data phase. */
size_t cd_cdb_test_unit_ready(uint8_t *cdb);

/* REQUEST SENSE (0x03), 6-byte CDB. 18 bytes gives the fixed-format response. */
size_t cd_cdb_request_sense(uint8_t *cdb, uint8_t alloc_len);

/*
 * START STOP UNIT (0x1B), 6-byte CDB.
 *   start=true, load_eject=false : spin up
 *   start=false, load_eject=false: spin down (the section 5 idle policy)
 *   start=false, load_eject=true : eject
 *   start=true,  load_eject=true : load (close the tray)
 * `immed` returns as soon as the command is accepted rather than waiting.
 */
size_t cd_cdb_start_stop_unit(uint8_t *cdb, bool start, bool load_eject, bool immed);

/* Big-endian field helpers, shared with the TOC parser. */
uint16_t cd_get_be16(const uint8_t *p);
uint32_t cd_get_be24(const uint8_t *p);
uint32_t cd_get_be32(const uint8_t *p);

#endif
