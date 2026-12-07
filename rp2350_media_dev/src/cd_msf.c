#include "cd_msf.h"

#include <stdio.h>

int32_t cd_msf_to_lba(cd_msf_t msf) {
    int32_t frames = ((int32_t)msf.m * 60 + (int32_t)msf.s) * CD_SECTORS_PER_SECOND
                     + (int32_t)msf.f;
    return frames - CD_MSF_LBA_OFFSET;
}

cd_msf_t cd_lba_to_msf(int32_t lba) {
    int32_t total = lba + CD_MSF_LBA_OFFSET;
    if (total < 0) {
        total = 0;
    }
    cd_msf_t msf;
    msf.m = (uint8_t)(total / (60 * CD_SECTORS_PER_SECOND));
    msf.s = (uint8_t)((total / CD_SECTORS_PER_SECOND) % 60);
    msf.f = (uint8_t)(total % CD_SECTORS_PER_SECOND);
    return msf;
}

uint32_t cd_sectors_to_ms(uint32_t sectors) {
    /* 1 sector = 1/75 s = 40/3 ms. Scale before dividing to avoid losing
     * precision, and keep it inside 32 bits: a full 74-minute disc is about
     * 333,000 sectors, so sectors * 40 stays well under 2^32. */
    return (sectors * 40u) / 3u;
}

uint32_t cd_ms_to_sectors(uint32_t ms) {
    return (ms * 3u) / 40u;
}

void cd_format_mmss(uint32_t sectors, char *out, size_t n) {
    if (n == 0) {
        return;
    }
    uint32_t total_s = sectors / CD_SECTORS_PER_SECOND;
    snprintf(out, n, "%02u:%02u",
             (unsigned)(total_s / 60), (unsigned)(total_s % 60));
}
