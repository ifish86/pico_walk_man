/*
 * Reporting hooks for the ATAPI subclass adapter. See src/msc_atapi.c for
 * what it does and why it is not a vendored copy of msc_host.c.
 */
#ifndef MSC_ATAPI_H
#define MSC_ATAPI_H

#include <stdint.h>

/* How many interfaces were claimed only because their subclass was patched.
 * 0 means every drive seen this session declared SCSI transparent. */
unsigned msc_atapi_adapted(void);

/* The subclass the most recently adapted interface actually declared
 * (0x02 SFF-8020i/MMC or 0x05 SFF-8070i), or 0 if none has been. */
uint8_t msc_atapi_subclass(void);

#endif
