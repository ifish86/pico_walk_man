/*
 * READ CD chunk planning and retry policy. Pure C -- no SDK dependencies,
 * host-testable.
 *
 * ---------------------------------------------------------------------------
 * The 27-sector ceiling, and why it is a hard limit rather than a preference
 * ---------------------------------------------------------------------------
 *
 * msc_host.c stages the data phase like this:
 *
 *   TU_ASSERT(usbh_edpt_xfer(dev_addr, ep_data, p_msc->buffer,
 *                            (uint16_t) cbw->total_bytes));
 *
 * msc_cbw_t::total_bytes is a uint32_t and that cast is unchecked. The RP2040
 * HCD underneath is uint16_t throughout as well (hw_endpoint_xfer_start takes
 * uint16_t total_len; remaining_len and xferred_len are both uint16_t).
 *
 * So a request for more than 65535 bytes does not fail -- it silently
 * truncates. Asking for 28 sectors (65856 bytes) transfers 65856 - 65536 =
 * 320 bytes: the drive sends the full amount because its CBW said so, the
 * host accepts a fraction, and the bulk endpoint is left desynchronised with
 * no error reported anywhere. That failure mode is silent, data-corrupting,
 * and miserable to diagnose from the symptom.
 *
 * 27 * 2352 = 63504 <= 65535. 28 * 2352 = 65856 > 65535. Hence the ceiling,
 * and hence the _Static_assert below, so a future edit to the default cannot
 * reintroduce the problem quietly.
 */
#ifndef CD_READ_H
#define CD_READ_H

#include <stdbool.h>
#include <stdint.h>

#include "cd_audio.h" /* CD_SECTOR_BYTES */

/* The largest single bulk transfer the stack can describe without truncating.
 * Not a tuning parameter: see the header comment. */
#define CD_READ_MAX_XFER_BYTES 65535u

/* 27 sectors. */
#define CD_READ_MAX_SECTORS_PER_CMD (CD_READ_MAX_XFER_BYTES / CD_SECTOR_BYTES)

/* Default request size. Well under the ceiling, and large enough that the
 * CBW/CSW overhead per command is a rounding error against 16 * 2352 bytes
 * of payload. Settable from the M3 console so the tradeoff can be measured
 * rather than assumed. */
#define CD_READ_DEFAULT_SECTORS_PER_CMD 16

_Static_assert(CD_READ_MAX_SECTORS_PER_CMD * CD_SECTOR_BYTES <= CD_READ_MAX_XFER_BYTES,
               "READ CD chunk would truncate in msc_host.c's uint16_t cast");
_Static_assert((CD_READ_MAX_SECTORS_PER_CMD + 1) * CD_SECTOR_BYTES > CD_READ_MAX_XFER_BYTES,
               "CD_READ_MAX_SECTORS_PER_CMD is not the true maximum");
_Static_assert(CD_READ_DEFAULT_SECTORS_PER_CMD <= CD_READ_MAX_SECTORS_PER_CMD,
               "default READ CD chunk exceeds the transfer ceiling");

/*
 * With C2 error pointers requested the drive appends 294 bytes per sector, so
 * the stride is 2646 and fewer sectors fit under the same 65535-byte ceiling.
 *
 * 24 * 2646 = 63504, and 25 * 2646 = 66150 > 65535. Pleasingly, 63504 is
 * exactly what 27 * 2352 came to as well -- 2646/2352 is 9/8, and 27*8 and
 * 24*9 are both 216 -- so the largest useful transfer is the same size either
 * way and only the sector count changes.
 */
#define CD_C2_BLOCK_BYTES 294u
#define CD_READ_SECTOR_STRIDE_C2 (CD_SECTOR_BYTES + CD_C2_BLOCK_BYTES)
#define CD_READ_MAX_SECTORS_PER_CMD_C2 \
    (CD_READ_MAX_XFER_BYTES / CD_READ_SECTOR_STRIDE_C2)

_Static_assert(CD_READ_MAX_SECTORS_PER_CMD_C2 * CD_READ_SECTOR_STRIDE_C2 <=
                   CD_READ_MAX_XFER_BYTES,
               "C2 READ CD chunk would truncate in msc_host.c's uint16_t cast");
_Static_assert((CD_READ_MAX_SECTORS_PER_CMD_C2 + 1) * CD_READ_SECTOR_STRIDE_C2 >
                   CD_READ_MAX_XFER_BYTES,
               "CD_READ_MAX_SECTORS_PER_CMD_C2 is not the true maximum");
_Static_assert(CD_READ_MAX_SECTORS_PER_CMD_C2 == 24,
               "the C2 ceiling moved; check the buffer sizing that assumed 24");

/* Attempts at a sector before giving up and substituting silence
 * (docs/project_proposal.md section 6: "retry a few times, then fill the
 * sector with silence and move on. Log the LBA."). */
#define CD_READ_MAX_RETRIES 3

/*
 * Consecutive sectors that may be substituted before the whole span is
 * abandoned. 75 sectors is exactly one second of audio.
 *
 * This number exists because the per-sector policy above cannot tell the two
 * failure modes apart. "Retry three times, substitute silence, move on" is
 * the right answer for a scratch, and it is also what a *missing disc*
 * produces -- every sector fails, forever, and the player would substitute
 * silence to the lead-out. Forty minutes of it. The two look identical one
 * sector at a time; what separates them is the rate.
 *
 * So the discriminator is how many sectors have been lost in a row. One here
 * and there is damage worth playing through. Seventy-five without a single
 * good one is not a disc you are reading.
 *
 * The right value is genuinely unknown until a damaged disc says how long a
 * real defect runs, which is why it is settable from the console (`badmax`)
 * rather than asserted here. 0 means never give up.
 */
#define CD_READ_MAX_CONSECUTIVE_BAD 75

/*
 * How many sectors to ask for next.
 *
 * The answer is the smallest of: what is left of the track, what the ring can
 * accept right now, the caller's preferred chunk, and the hard ceiling above.
 * Returns 0 when nothing can be read yet, which the caller treats as "wait",
 * not as an error.
 */
uint32_t cd_read_plan_chunk(uint32_t remaining, uint32_t ring_free, uint32_t max_chunk);

/*
 * Whether a planned chunk of `n` sectors is worth issuing now.
 *
 * `cd_read_plan_chunk()` answers "how many may I read", which is bounded by
 * the free space in the ring. During steady-state playback that free space is
 * one or two sectors -- the consumer frees one every 13.3 ms -- so the honest
 * answer is 1, and a caller that issues it reads the disc one sector at a
 * time in lockstep with playback. M5 measured 19,422 commands for 23,299
 * sectors that way, 1.20 per command against a configured 16.
 *
 * So the planner's answer needs a second question: is this a whole chunk, or
 * all that is left? A fragment is only right when the span is ending, or when
 * the caller has deliberately dropped `max_chunk` to 1 to isolate a bad
 * sector. Anything else should wait for room.
 *
 * Returns false for n == 0, so a caller can use this as its only gate.
 */
bool cd_read_chunk_worth_issuing(uint32_t n, uint32_t max_chunk, uint32_t remaining);

/*
 * What to do about a sector that would not read.
 *
 * `sector_attempts` counts attempts at the current sector including the one
 * that just failed; `consecutive_bad` counts sectors already substituted in
 * an unbroken run, and must be reset by the caller on any successful read.
 * `max_consecutive_bad` is the run length to tolerate, 0 for no limit.
 *
 * Pure arithmetic, so the policy can be swept exhaustively on the host rather
 * than discovered on a scratched disc.
 */
typedef enum {
    CD_READ_RETRY = 0,  /* try the same LBA again */
    CD_READ_SUBSTITUTE, /* this sector is lost: push silence and move on */
    CD_READ_GIVE_UP,    /* too many lost in a row: stop reading this span */
} cd_read_action_t;

cd_read_action_t cd_read_failure_action(uint32_t sector_attempts,
                                       uint32_t consecutive_bad,
                                       uint32_t max_consecutive_bad);

/* Throughput in kB/s (1000 bytes) from a byte count and an elapsed time in
 * milliseconds, computed in integers so no float formatting is needed in
 * firmware. Returns 0 when ms is 0. */
uint32_t cd_read_kbps(uint64_t bytes, uint32_t ms);

/* Same, in hundredths of a MB/s, so the console can print "1.23 MB/s" from
 * integers alone. */
uint32_t cd_read_mbps_centi(uint64_t bytes, uint32_t ms);

/* Speed in kB/s that SET CD SPEED should request for a given CD multiplier. */
uint32_t cd_read_speed_kbps(uint32_t multiplier);

#endif
