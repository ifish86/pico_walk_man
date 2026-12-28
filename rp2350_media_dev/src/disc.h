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
#include "cd_text.h"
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

/*
 * The address of a USB device that enumerated but is not answering SCSI, or 0.
 *
 * disc_present() is the useful question nearly everywhere, but it conflates
 * two states that fail differently: nothing plugged in, and something plugged
 * in that TinyUSB's MSC driver never claimed (wrong subclass or protocol, or
 * a mount chain that is still running). Only a message to a human needs to
 * tell them apart.
 */
uint8_t           disc_attached_daddr(void);
uint8_t           disc_daddr(void);            /* 0 when no drive */
bool              disc_ready(void);            /* disc loaded and spun up */
cd_media_status_t disc_media_status(void);
bool              disc_has_toc(void);
const cd_toc_t   *disc_toc(void);              /* NULL unless disc_has_toc() */

/*
 * Does this drive report C2 error pointers? Read once per drive from Mode
 * Page 2Ah byte 5 bit 4, and false until an answer has actually arrived.
 *
 * Checking this is not optional before believing any C2 data: MMC specifies
 * that a drive without C2 support returns a zero-filled block, which reads
 * exactly like a perfect sector. See cd_c2.h.
 */
bool              disc_c2_supported(void);
bool              disc_c2_probed(void);        /* false until page 2Ah answered */
void              disc_c2_retry(void);         /* ask again, e.g. after a drive swap */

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

/*
 * The disc's CD-Text, or NULL when the disc has none, the drive will not
 * report it, or no disc is loaded. Read once per disc straight after the TOC,
 * and discarded with it.
 */
const cd_text_t *disc_text(void);

/* The raw packs behind disc_text(), for the console's `cdtext raw`. NULL when
 * there are none; `bytes` is always a multiple of CD_TEXT_PACK_BYTES. */
const uint8_t *disc_text_packs(size_t *bytes);

/* Force the cached TOC to be re-read on the next poll. */
void disc_invalidate_toc(void);

/*
 * Ask for the USB host stack to be torn down and restarted, which is the only
 * way this firmware can clear a wedged host controller from its own code.
 *
 * Why it is needed: EPX is one register set shared by control and every bulk
 * endpoint, and a transfer abandoned on it (a drive that stops answering
 * mid-read, which is what an eject during a read burst produces) leaves
 * `epx_owner->active` set forever. Only a completion clears that -- impossible
 * for a transfer nobody will finish -- or hcd_device_close(), which runs on a
 * physical detach. hcd_edpt_abort_xfer() is a `// TODO not implemented yet`
 * stub in the port, upstream and in our copy.
 *
 * tuh_deinit() then tuh_init() is a software replug, in a precise sense:
 * tuh_deinit() calls process_removing_device(), which fires the
 * tuh_umount_cb() this file already handles, and hcd_init() sets
 * `epx_owner = &epx`. It was chosen over implementing the abort because it
 * needs no change to the vendored HCD -- external/tinyusb_epx/README.md: work
 * around when you can, vendor when you cannot. The abort's only advantage is
 * keeping a span alive through a transient stall with the disc still present,
 * which has never once been observed; every wedge so far was caused by the
 * disc leaving, which ends the span anyway.
 *
 * Deferred rather than immediate, because tuh_deinit() destroys the queue and
 * mutex tuh_task() stands on, and the request usually arrives from inside a
 * completion callback. disc_task() performs it before calling tuh_task().
 *
 * `why` is logged. A second request before the first is served is ignored.
 */
void disc_request_restart(const char *why);

/* Host-stack restarts since boot. Expected to be 0: a non-zero count means
 * the controller wedged and was recovered. */
uint32_t disc_restarts(void);

#endif
