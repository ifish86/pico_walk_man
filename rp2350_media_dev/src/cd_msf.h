/*
 * CD timecode arithmetic. Pure C -- no SDK dependencies, host-testable.
 */
#ifndef CD_MSF_H
#define CD_MSF_H

#include <stddef.h>
#include <stdint.h>

/* CD-DA runs at exactly 75 sectors per second. */
#define CD_SECTORS_PER_SECOND 75

/* MSF timecodes count from the start of the lead-in, so MSF 00:02:00 is LBA 0.
 * READ TOC in MSF form returns timecodes that need this offset removed. */
#define CD_MSF_LBA_OFFSET 150

typedef struct {
    uint8_t m;
    uint8_t s;
    uint8_t f; /* frames, 0..74 */
} cd_msf_t;

/* Convert an MSF timecode to an LBA. Lead-in timecodes give a negative result. */
int32_t cd_msf_to_lba(cd_msf_t msf);

/* Convert an LBA to an MSF timecode. LBAs below -CD_MSF_LBA_OFFSET clamp to 00:00:00. */
cd_msf_t cd_lba_to_msf(int32_t lba);

/* Duration of a sector count, in whole milliseconds (truncated). */
uint32_t cd_sectors_to_ms(uint32_t sectors);

/* Sector count for a duration in milliseconds (truncated). */
uint32_t cd_ms_to_sectors(uint32_t ms);

/* Format a sector count as "mm:ss", truncating toward zero. Minutes are not
 * clamped to two digits: a 100+ minute span widens the field rather than wrap.
 * Writes at most n bytes including the terminator. */
void cd_format_mmss(uint32_t sectors, char *out, size_t n);

#endif
