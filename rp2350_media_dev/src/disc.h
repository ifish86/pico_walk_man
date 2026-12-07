/*
 * disc -- the drive-facing layer: SCSI command slot, disc state machine, and
 * TOC cache. Extracted from M2's toc_read.c so M3 and later milestones build
 * on verified code rather than a copy of it.
 *
 * Why this does not use tuh_mount_cb() or tuh_msc_mounted() is documented at
 * length in disc.c. The short version, confirmed on hardware in M2: with this
 * drive neither callback ever fires, and tuh_msc_mounted() is permanently
 * false, because our polling wins bulk-endpoint claims and aborts TinyUSB's
 * own enumeration chain. The drive works fine; its "mounted" state is simply
 * a lie we must not consult.
 *
 * Single command in flight at a time, because msc_host.c has one CBW buffer
 * per device. Completions are delivered from disc_task() in the main loop,
 * never from the USB callback, so callers never run reentrantly.
 */
#ifndef DISC_H
#define DISC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cd_sense.h"
#include "cd_toc.h"

/* Called from disc_task() when an application command finishes.
 * `ok` is true only when the CSW reported PASSED. */
typedef void (*disc_done_fn)(bool ok, uint8_t csw_status, uint32_t residue, void *ctx);

/* Bring up the USB mux and the host stack. Call once, before disc_task(). */
void disc_init(void);

/* Pump USB, deliver completions, and run the disc poll. Call every loop. */
void disc_task(void);

/* --- What we know about the disc --- */

bool              disc_present(void);          /* a drive is answering commands */
uint8_t           disc_daddr(void);            /* 0 when no drive */
bool              disc_ready(void);            /* disc loaded and spun up */
cd_media_status_t disc_media_status(void);
bool              disc_has_toc(void);
const cd_toc_t   *disc_toc(void);              /* NULL unless disc_has_toc() */

/* --- The command slot --- */

/* True when a command is outstanding, ours or the poller's. */
bool disc_busy(void);

/*
 * Submit a data-in SCSI command. Returns false when the slot is taken, no
 * drive is present, or TinyUSB refuses the transfer -- all of which are
 * normal and mean "try again shortly", not "error".
 *
 * `data` must stay valid until the callback runs, and `bytes` must not exceed
 * CD_READ_MAX_XFER_BYTES: msc_host.c truncates the length to uint16_t without
 * checking (see cd_read.h). This function rejects an oversized request rather
 * than letting it corrupt the endpoint.
 */
bool disc_submit(const uint8_t *cdb, size_t cdb_len, void *data, uint32_t bytes,
                 disc_done_fn done, void *ctx);

/*
 * Stop the background TEST UNIT READY poll, so a caller can have the command
 * slot to itself. The disc state machine goes quiet until polling resumes;
 * the caller is then responsible for noticing media problems through its own
 * command failures. Nested calls are not supported -- this is a plain flag.
 */
void disc_set_polling(bool enabled);
bool disc_polling(void);

/* Force the cached TOC to be re-read on the next poll. */
void disc_invalidate_toc(void);

#endif
