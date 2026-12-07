/*
 * Diagnostics exported by the patched RP2350 host controller driver.
 *
 * The driver itself is external/tinyusb_epx/hcd_rp2040_epx.c, a vendored copy
 * of TinyUSB's hcd_rp2040.c with bulk endpoints moved onto the EPX hardware.
 * See external/tinyusb_epx/README.md for why, and for what is patched.
 */
#ifndef TINYUSB_EPX_H
#define TINYUSB_EPX_H

#include <stdint.h>

/*
 * Transfers hcd_edpt_xfer() refused because the shared EPX hardware was
 * still running a transfer for a different endpoint.
 *
 * EPX now carries control and every bulk endpoint, so only one transfer can
 * be in flight on it at a time. Nothing in this project should produce a
 * conflict -- usbh runs one control transfer at a time, and disc.c runs one
 * SCSI command at a time -- so a nonzero value means that assumption broke
 * and a transfer was dropped. Worth printing in any throughput report.
 */
extern uint32_t hcd_rp2040_epx_conflicts;

/*
 * Leftover "buffer available" bits cleared before starting a transfer on EPX.
 *
 * A double-buffered IN transfer that ends on a short packet in buffer 0
 * leaves buffer 1 marked available; the driver clears it rather than take
 * TinyUSB's "was already available" panic. Expect zero on a clean read. A
 * nonzero value means a drive returned less than it was asked for, which
 * should also show up as a short transfer in the read report.
 */
extern uint32_t hcd_rp2040_epx_stale_avail;

/*
 * The two endpoint addresses involved in the first conflict, or 0 and 0 if
 * there has not been one. Which pair collided is the whole diagnosis: a
 * control address (0x00 or 0x80) against a bulk one means the USB stack and
 * the application both wanted the bus, while bulk IN against bulk OUT means
 * two SCSI commands overlapped.
 */
extern uint8_t hcd_rp2040_epx_conflict_holder;
extern uint8_t hcd_rp2040_epx_conflict_wanted;

#endif
