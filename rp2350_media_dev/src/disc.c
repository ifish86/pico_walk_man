/*
 * disc -- see disc.h. The SCSI runner and disc state machine, verified on
 * hardware as part of M2.
 *
 * ---------------------------------------------------------------------------
 * Why nothing here waits for tuh_mount_cb() or trusts tuh_msc_mounted()
 * ---------------------------------------------------------------------------
 *
 * With no disc loaded, msc_host.c never finishes enumerating:
 *
 *   config_test_unit_ready_complete()  -- TUR failed, so ->
 *     tuh_msc_request_sense(..., config_request_sense_complete)
 *   config_request_sense_complete()    -- sense read OK, so ->
 *     tuh_msc_test_unit_ready(..., config_test_unit_ready_complete)
 *
 * an unbounded ping-pong. TinyUSB's own comment concedes it: "During
 * enumeration, some device fails Test Unit Ready and require a few retries
 * with Request Sense to start working !! TODO limit number of retries". With
 * no medium TUR never starts passing and REQUEST SENSE always succeeds, so
 * neither TU_ASSERT trips, usbh_driver_set_config_complete() is never
 * reached, and neither tuh_msc_mount_cb() nor tuh_mount_cb() ever fires.
 *
 * So the drive is discovered by *trying* it: tuh_msc_scsi_command() needs
 * only p_msc->configured, which msc_host.c sets when it opens the endpoints,
 * well before the INQUIRY/TUR chain. The drive is commandable long before it
 * is "mounted".
 *
 * M2 confirmed on hardware that this is not a corner case: on a run that read
 * a TOC perfectly, tuh_mount_cb() never fired at all. Our poll won the
 * endpoint claims, TinyUSB's chain hit a failed TU_ASSERT and stopped, and
 * tuh_msc_mounted() stayed false for the whole session. Contention is safe --
 * usbh_edpt_claim() is atomic, so the loser just gets `false` back and two
 * commands can never share msc_host.c's single CBW buffer.
 *
 * ---------------------------------------------------------------------------
 * Unplug, however, IS reported, and this file relies on it
 * ---------------------------------------------------------------------------
 *
 * An earlier version of this comment claimed that because the mount chain
 * never completes, tuh_umount_cb() cannot fire either. That is wrong, and the
 * mistake is worth recording so nobody builds a workaround for it.
 *
 * usbh.c's process_removing_device() invokes tuh_umount_cb() for every device
 * whose `connected` flag is set:
 *
 *   if (dev->rhport == rhport && dev->connected && ...) {
 *     if (tuh_umount_cb) tuh_umount_cb(daddr);
 *
 * and `connected` is set in enum_request_set_addr():
 *
 *   new_dev->connected = 1;        // usbh.c, at SET ADDRESS
 *
 * SET ADDRESS is the first step of enumeration. It happens long before
 * tuh_configuration_set(), and therefore long before msc_host.c's INQUIRY/TUR
 * chain exists to get stuck in. Mount completion is simply not part of the
 * condition.
 *
 * So tuh_umount_cb() below is load-bearing: it is what clears drive_daddr,
 * and it fires for an empty drive exactly as it does for a loaded one. What
 * the stuck mount chain costs is tuh_msc_mount_cb(), tuh_mount_cb() and
 * tuh_msc_ready() -- none of which this file uses. See docs/progress.md.
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/gpio.h"
#include "hardware/sync.h"

#include "tusb.h"

#include "cd_c2.h"
#include "cd_cdb.h"
#include "cd_msf.h"
#include "cd_read.h"
#include "disc.h"

#define POLL_INTERVAL_MS       500
#define SPINUP_LOG_INTERVAL_MS 2000
#define SCSI_TIMEOUT_MS        5000

typedef enum {
    OP_NONE = 0,
    OP_TUR,
    OP_SENSE,
    OP_TOC_HEADER,
    OP_TOC_FULL,
    OP_CDTEXT_HEADER,
    OP_CDTEXT_FULL,
    OP_CAPS_HEADER,
    OP_CAPS_FULL,
    OP_APP /* submitted by a caller through disc_submit() */
} scsi_op_t;

static const char *op_name(scsi_op_t op) {
    switch (op) {
        case OP_NONE:       return "none";
        case OP_TUR:        return "TEST UNIT READY";
        case OP_SENSE:      return "REQUEST SENSE";
        case OP_TOC_HEADER: return "READ TOC (header)";
        case OP_TOC_FULL:   return "READ TOC";
        case OP_CDTEXT_HEADER: return "READ TOC (CD-Text header)";
        case OP_CDTEXT_FULL:   return "READ TOC (CD-Text)";
        case OP_CAPS_HEADER: return "MODE SENSE (capabilities header)";
        case OP_CAPS_FULL:   return "MODE SENSE (capabilities)";
        case OP_APP:        return "application command";
        default:            return "?";
    }
}

/* --- Event queue: pushed by TinyUSB callbacks, drained by disc_task() ---
 *
 * A callback can run reentrantly, nested inside a stack-pumping call, so
 * callbacks only enqueue; every decision and every printf happens in the
 * main loop. */

typedef enum { EV_ATTACH, EV_DETACH, EV_SCSI_DONE } ev_type_t;

typedef struct {
    ev_type_t type;
    uint8_t   daddr;
    uint8_t   op;
    uint8_t   status;
    uint32_t  residue;
} disc_event_t;

#define EV_Q_LEN 16
static disc_event_t     ev_q[EV_Q_LEN];
static volatile uint8_t ev_head;
static volatile uint8_t ev_tail;

static void ev_push_full(ev_type_t type, uint8_t daddr, scsi_op_t op,
                         uint8_t status, uint32_t residue) {
    uint8_t next = (uint8_t)((ev_head + 1u) % EV_Q_LEN);
    if (next == ev_tail) {
        return; /* full: drop rather than block inside a callback */
    }
    ev_q[ev_head].type = type;
    ev_q[ev_head].daddr = daddr;
    ev_q[ev_head].op = (uint8_t)op;
    ev_q[ev_head].status = status;
    ev_q[ev_head].residue = residue;
    __dmb();
    ev_head = next;
}

static bool ev_pop(disc_event_t *out) {
    if (ev_tail == ev_head) {
        return false;
    }
    *out = ev_q[ev_tail];
    __dmb();
    ev_tail = (uint8_t)((ev_tail + 1u) % EV_Q_LEN);
    return true;
}

/* --- State, owned by the main loop --- */

static uint8_t   drive_daddr;
static uint8_t   attached_daddr; /* enumerated, not necessarily mass storage */
static scsi_op_t in_flight = OP_NONE;
static uint32_t  in_flight_since_ms;
static uint32_t  next_poll_ms;
static bool      polling_enabled = true;

static disc_done_fn app_done;
static void        *app_ctx;

static cd_media_status_t disc_state = CD_MEDIA_OTHER_ERROR;
static bool              disc_state_valid;
static uint32_t          last_spinup_log_ms;

/* The last sense triple reported, so a steady condition is announced once
 * rather than twice a second. Keyed on the raw triple, not the
 * classification, so a genuinely new code still shows even when it
 * classifies the same way. */
static uint8_t last_sense[3];
static bool    last_sense_valid;

static bool     toc_valid;

/*
 * The drive's C2 capability, from Mode Page 2Ah byte 5 bit 4.
 *
 * This is read once per drive, not once per disc, because it is a property of
 * the drive. It has to be read at all because MMC says a drive without C2
 * support returns a zero-filled C2 block -- indistinguishable from a flawless
 * sector -- so the data can never answer the question itself. See cd_c2.h.
 *
 * `caps_probed` stays false until an answer actually arrives, and
 * `c2_supported` stays false unless the bit was definitely set, so every
 * failure path lands on "no C2".
 */
static bool     caps_probed;
static bool     c2_supported;
/*
 * Page 2Ah is read in two steps for the same reason READ TOC is: asking for
 * more than the drive wants to send makes some drives stall the data phase
 * instead of short-transferring, and this drive is one of them. Asking for a
 * flat 192 bytes timed out every time, which then tripped the wedge detector
 * and restarted the host stack in a loop.
 *
 * MODE SENSE (10) has the same shape as READ TOC: bytes 0-1 are the Mode Data
 * Length, counting the bytes after them. So read the 8-byte header, then ask
 * for exactly what the drive says it has.
 */
#define CAPS_HEADER_BYTES 8u
#define CAPS_READ_BYTES 192u
static uint8_t  caps_buf[CAPS_READ_BYTES];
static uint16_t caps_want_bytes;

/*
 * The probe must be unable to loop, whatever the drive does.
 *
 * `caps_probed` is latched by the completion handler -- but a timeout never
 * reaches a completion handler, so counting only there left a drive that
 * never answers retrying forever, and each retry restarted the host stack.
 * The attempt counter is incremented when the command is *issued*, which is
 * the only place that sees every outcome including silence.
 */
#define CAPS_MAX_ATTEMPTS 2u
static uint8_t  caps_attempts;

/*
 * ...and a second bound that nothing resets.
 *
 * The per-drive counter alone is not enough, because a timeout restarts the
 * host stack, a restart detaches the drive, and the detach path clears the
 * per-drive state -- so the counter it was relying on resets on exactly the
 * cycle it was meant to stop. That is the loop seen on hardware: probe,
 * time out, restart, re-enumerate, re-read the TOC, probe again, forever.
 *
 * This one survives re-enumeration and only a power cycle or `c2 retry`
 * clears it, so a drive swap still gets a fresh look while a drive that
 * cannot answer can never cost more than a handful of attempts.
 */
#define CAPS_MAX_ATTEMPTS_TOTAL 4u
static uint8_t  caps_attempts_total;
static cd_toc_t toc_cache;

static uint8_t  toc_buf[CD_TOC_MAX_BYTES];
static uint16_t toc_want_bytes;

#define SENSE_BUF_BYTES 18
static uint8_t sense_buf[SENSE_BUF_BYTES];

/* --- Issuing --- */

static bool scsi_complete_cb(uint8_t daddr, tuh_msc_complete_data_t const *cb_data);

/*
 * Set when a command was abandoned on a timeout, cleared when any command
 * completes.
 *
 * It means "EPX may still be holding a transfer nobody will finish". That is
 * not a guess: hcd_edpt_abort_xfer() is a stub, so abandoning a command
 * cancels our bookkeeping and nothing else, and the transfer stays active on
 * the shared register set. But a timeout alone must not trigger recovery,
 * because the data can still arrive at 5.1 s and complete normally -- which
 * is why this is only a suspicion, confirmed by the next submit being
 * refused. Abandoned a command, and then the stack would not take another:
 * together those are conclusive, and either alone is not.
 *
 * This lives here rather than in play.c because every command goes through
 * this file. play.c's watchdog decides whether to give up on a *span*, which
 * is a different question and only arises during playback; `cdtext` wedged
 * the controller from the console with nothing watching at all.
 */
static bool wedge_suspect;

static bool scsi_issue(uint8_t daddr, scsi_op_t op, const uint8_t *cdb, size_t cdb_len,
                       void *data, uint32_t data_bytes) {
    msc_cbw_t cbw;

    /* msc_host.c casts total_bytes to uint16_t unchecked, so an oversized
     * request would silently transfer (bytes & 0xffff) and desynchronise the
     * endpoint. Refuse instead. See cd_read.h. */
    if (data_bytes > CD_READ_MAX_XFER_BYTES) {
        return false;
    }

    memset(&cbw, 0, sizeof(cbw));
    cbw.signature   = MSC_CBW_SIGNATURE;
    cbw.tag         = 0x44495343; /* "DISC" -- echoed back in the CSW */
    cbw.lun         = 0;
    cbw.total_bytes = data_bytes;
    cbw.dir         = TUSB_DIR_IN_MASK;
    cbw.cmd_len     = (uint8_t)cdb_len;
    memcpy(cbw.command, cdb, cdb_len);

    if (!tuh_msc_scsi_command(daddr, &cbw, data, scsi_complete_cb, (uintptr_t)op)) {
        if (wedge_suspect) {
            disc_request_restart("a command was abandoned and the stack"
                                 " refused the next one");
        }
        return false;
    }
    in_flight = op;
    in_flight_since_ms = to_ms_since_boot(get_absolute_time());
    return true;
}

static bool issue_tur(uint8_t daddr) {
    uint8_t cdb[16];
    size_t len = cd_cdb_test_unit_ready(cdb);
    return scsi_issue(daddr, OP_TUR, cdb, len, NULL, 0);
}

static bool issue_caps(uint8_t daddr, scsi_op_t op, uint16_t want) {
    uint8_t cdb[16];
    size_t len = cd_cdb_mode_sense10(cdb, CD_MODE_PAGE_CD_CAPABILITIES, want);
    memset(caps_buf, 0, sizeof(caps_buf));
    if (!scsi_issue(daddr, op, cdb, len, caps_buf, want)) {
        return false;
    }
    if (op == OP_CAPS_HEADER) {
        caps_attempts++;
        caps_attempts_total++;
    }
    return true;
}

static bool issue_sense(uint8_t daddr) {
    uint8_t cdb[16];
    size_t len = cd_cdb_request_sense(cdb, SENSE_BUF_BYTES);
    memset(sense_buf, 0, sizeof(sense_buf));
    return scsi_issue(daddr, OP_SENSE, cdb, len, sense_buf, SENSE_BUF_BYTES);
}

/* READ TOC is a two-step read: the 4-byte header carries the length of the
 * whole response, so ask for the header first rather than guessing a size.
 * Requesting more than the drive wants to send makes some drives stall the
 * data phase instead of short-transferring it. */
/*
 * CD-Text, read once per disc straight after the TOC.
 *
 * 4 kB of raw packs is far more than any disc seen in practice needs -- the
 * worked example was 418 bytes -- and comfortably more than cd_text_t's arena
 * can store anyway, so the limit that bites first is the arena, which reports
 * when it fills.
 */
#define CDTEXT_READ_BYTES 4096u
static uint8_t   cdtext_buf[CDTEXT_READ_BYTES];
static uint16_t  cdtext_want_bytes;
static cd_text_t text_cache;
static bool      text_valid;

/*
 * Set when a drive refuses format 5, and cleared only when a drive attaches.
 *
 * Without it, a drive that answers format 5 by stalling the data phase would
 * cost a 5-second timeout and a host-stack restart on every single disc
 * insert -- turning an optional nicety into a permanent tax. One refusal per
 * drive is enough to learn from.
 */
static bool text_unsupported;

static bool issue_cdtext(uint8_t daddr, scsi_op_t op, uint16_t want) {
    uint8_t cdb[16];
    size_t len = cd_cdb_read_toc(cdb, CD_TOC_FORMAT_CD_TEXT, 0, want, false);
    memset(cdtext_buf, 0, want);
    cdtext_want_bytes = want;
    return scsi_issue(daddr, op, cdb, len, cdtext_buf, want);
}

static bool issue_toc_header(uint8_t daddr) {
    uint8_t cdb[16];
    size_t len = cd_cdb_read_toc(cdb, CD_TOC_FORMAT_TOC, 0,
                                 CD_TOC_HEADER_BYTES, false /* LBA form */);
    memset(toc_buf, 0, sizeof(toc_buf));
    return scsi_issue(daddr, OP_TOC_HEADER, cdb, len, toc_buf, CD_TOC_HEADER_BYTES);
}

static bool issue_toc_full(uint8_t daddr, uint16_t want) {
    uint8_t cdb[16];
    size_t len = cd_cdb_read_toc(cdb, CD_TOC_FORMAT_TOC, 0, want, false);
    memset(toc_buf, 0, sizeof(toc_buf));
    toc_want_bytes = want;
    return scsi_issue(daddr, OP_TOC_FULL, cdb, len, toc_buf, want);
}

/* --- Reporting --- */

static void print_toc(const cd_toc_t *t) {
    char len_str[8];
    char total_str[8];

    printf("\n--- disc: %u track%s ---\n", t->count, t->count == 1 ? "" : "s");

    for (uint8_t i = 0; i < t->count; i++) {
        const cd_track_t *tr = &t->tracks[i];
        cd_format_mmss(tr->length_sectors, len_str, sizeof(len_str));
        printf("  track %2u  %-5s  start LBA %7lu  length %7lu sectors  %s\n",
               tr->number, tr->is_audio ? "audio" : "data",
               (unsigned long)tr->start_lba, (unsigned long)tr->length_sectors, len_str);
    }

    if (t->has_leadout) {
        cd_format_mmss(t->leadout_lba, total_str, sizeof(total_str));
        printf("  lead-out  start LBA %7lu  (disc runs %s)\n",
               (unsigned long)t->leadout_lba, total_str);
    }

    cd_format_mmss(cd_toc_audio_sectors(t), total_str, sizeof(total_str));
    printf("  %u audio track%s, %s of audio\n",
           cd_toc_audio_count(t), cd_toc_audio_count(t) == 1 ? "" : "s", total_str);

    if (cd_toc_audio_count(t) != t->count) {
        printf("  (mixed-mode disc: data tracks will be skipped)\n");
    }
    printf("\n");
}

static void set_disc_state(cd_media_status_t next) {
    if (disc_state_valid && next == disc_state) {
        return;
    }

    bool was_ready = disc_state_valid && disc_state == CD_MEDIA_READY;

    disc_state = next;
    disc_state_valid = true;

    if (next == CD_MEDIA_READY) {
        printf("disc: present and ready\n");
    } else if (was_ready) {
        printf("disc: removed (%s)\n", cd_media_status_str(next));
    } else {
        printf("disc: %s\n", cd_media_status_str(next));
    }

    if (cd_media_invalidates_toc(next) && toc_valid) {
        toc_valid = false;
        text_valid = false;
        printf("disc: cached TOC discarded\n");
    }
}

/* --- Completion handling --- */

static void handle_tur_done(uint8_t daddr, uint8_t status) {
    if (status == MSC_CSW_STATUS_PASSED) {
        set_disc_state(CD_MEDIA_READY);
        if (!toc_valid && !issue_toc_header(daddr)) {
            printf("disc: could not queue READ TOC; will retry\n");
        }
        return;
    }
    if (!issue_sense(daddr)) {
        printf("disc: could not queue REQUEST SENSE; will retry\n");
    }
}

static void handle_sense_done(uint8_t daddr, uint8_t status) {
    if (status != MSC_CSW_STATUS_PASSED) {
        printf("disc: REQUEST SENSE itself failed (CSW %u)\n", status);
        return;
    }

    uint8_t key  = (uint8_t)(sense_buf[2] & 0x0fu);
    uint8_t asc  = sense_buf[12];
    uint8_t ascq = sense_buf[13];

    cd_media_status_t media = cd_sense_classify(key, asc, ascq);

    bool sense_is_new = !last_sense_valid || last_sense[0] != key ||
                        last_sense[1] != asc || last_sense[2] != ascq;
    last_sense[0] = key;
    last_sense[1] = asc;
    last_sense[2] = ascq;
    last_sense_valid = true;

    /* Spin-up is normal and noisy; rate-limit it rather than treating each
     * "becoming ready" as a state change worth a line. */
    if (media == CD_MEDIA_BECOMING_READY) {
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if (!disc_state_valid || disc_state != CD_MEDIA_BECOMING_READY ||
            (uint32_t)(now - last_spinup_log_ms) >= SPINUP_LOG_INTERVAL_MS) {
            printf("disc: spinning up...\n");
            last_spinup_log_ms = now;
        }
        if (!disc_state_valid || disc_state != CD_MEDIA_BECOMING_READY) {
            disc_state = CD_MEDIA_BECOMING_READY;
            disc_state_valid = true;
            if (toc_valid) {
                toc_valid = false;
                printf("disc: cached TOC discarded\n");
            }
        }
        return;
    }

    if (sense_is_new) {
        printf("disc: sense %02x/%02x/%02x  %s -> %s\n",
               key, asc, ascq, cd_sense_key_str(key), cd_media_status_str(media));
    }

    set_disc_state(media);

    /* A medium-changed unit attention is the drive clearing its "something
     * happened" flag. The disc may well be ready right now, so do not wait a
     * whole poll interval to find out. */
    if (media == CD_MEDIA_CHANGED && !issue_tur(daddr)) {
        printf("disc: could not re-queue TEST UNIT READY; will retry\n");
    }
}

/*
 * Page 2Ah came back, or did not. Either way the question is settled for this
 * drive: a drive that refuses MODE SENSE is not going to produce trustworthy
 * C2 either, and retrying forever would just keep stealing the command slot.
 */
static void handle_caps_header_done(uint8_t daddr, uint8_t status,
                                   uint32_t residue) {
    if (status != MSC_CSW_STATUS_PASSED || residue > CAPS_HEADER_BYTES - 2u) {
        caps_probed = true;
        c2_supported = false;
        printf("disc: MODE SENSE page 2Ah header failed (CSW %u);"
               " assuming no C2\n", status);
        return;
    }

    /* Bytes 0-1 count the bytes that follow them, so the whole response is
     * that plus the two bytes of the field itself. */
    uint32_t total = (uint32_t)cd_get_be16(caps_buf) + 2u;
    if (total > CAPS_READ_BYTES) {
        total = CAPS_READ_BYTES;
    }
    if (total < CAPS_HEADER_BYTES) {
        caps_probed = true;
        c2_supported = false;
        printf("disc: page 2Ah claims %lu bytes; assuming no C2\n",
               (unsigned long)total);
        return;
    }

    caps_want_bytes = (uint16_t)total;
    if (!issue_caps(daddr, OP_CAPS_FULL, caps_want_bytes)) {
        /* Contention, not an error: the poller tries the header again. */
        return;
    }
}

static void handle_caps_done(uint8_t status, uint32_t residue) {
    caps_probed = true;
    c2_supported = false;

    if (status != MSC_CSW_STATUS_PASSED) {
        printf("disc: MODE SENSE page 2Ah failed (CSW %u); assuming no C2\n",
               status);
        return;
    }

    const uint32_t got =
        (residue <= caps_want_bytes) ? (caps_want_bytes - residue) : 0u;

    bool sup = false;
    if (!cd_c2_from_mode_page(caps_buf, got, &sup)) {
        /* Print what arrived rather than only that it was rejected: the
         * header and the first page descriptor are all it takes to tell a
         * drive that answered oddly from one that answered with nothing. */
        printf("disc: page 2Ah unreadable (%lu bytes); assuming no C2\n",
               (unsigned long)got);
        printf("disc: raw:");
        for (uint32_t i = 0; i < got && i < 16u; i++) {
            printf(" %02x", caps_buf[i]);
        }
        printf("\n");
        return;
    }
    c2_supported = sup;
    printf("disc: C2 error pointers %s\n",
           sup ? "supported" : "NOT supported by this drive");
}

static void handle_toc_header_done(uint8_t daddr, uint8_t status, uint32_t residue) {
    if (status != MSC_CSW_STATUS_PASSED) {
        printf("disc: READ TOC header failed (CSW %u); will retry\n", status);
        return;
    }
    if (residue > CD_TOC_HEADER_BYTES - 2u) {
        printf("disc: READ TOC header short (residue %lu); will retry\n",
               (unsigned long)residue);
        return;
    }

    /* The length field counts the bytes that follow it, so the whole response
     * is that plus the two bytes of the field itself. */
    uint32_t total = (uint32_t)cd_get_be16(toc_buf) + 2u;

    if (total < CD_TOC_HEADER_BYTES + CD_TOC_DESCRIPTOR_BYTES) {
        printf("disc: READ TOC declares only %lu bytes, too short for a track\n",
               (unsigned long)total);
        return;
    }
    if (total > CD_TOC_MAX_BYTES) {
        printf("disc: READ TOC declares %lu bytes, clamping to %u\n",
               (unsigned long)total, (unsigned)CD_TOC_MAX_BYTES);
        total = CD_TOC_MAX_BYTES;
    }

    if (!issue_toc_full(daddr, (uint16_t)total)) {
        printf("disc: could not queue full READ TOC; will retry\n");
    }
}

static void handle_toc_full_done(uint8_t status, uint32_t residue) {
    if (status != MSC_CSW_STATUS_PASSED) {
        printf("disc: READ TOC failed (CSW %u); will retry\n", status);
        return;
    }

    uint32_t got = (residue <= toc_want_bytes) ? (toc_want_bytes - residue) : 0u;

    cd_toc_err_t err = cd_toc_parse(toc_buf, got, &toc_cache);
    if (err != CD_TOC_OK) {
        printf("disc: TOC parse failed: %s (%lu bytes)\n",
               cd_toc_err_str(err), (unsigned long)got);
        return;
    }

    toc_valid = true;
    print_toc(&toc_cache);

    /* CD-Text lives in the lead-in and is disc metadata like the TOC, so it
     * is read here rather than waiting for someone to ask. Same two-step
     * read: the header carries the length. */
    if (!text_unsupported &&
        !issue_cdtext(drive_daddr, OP_CDTEXT_HEADER, CD_TOC_HEADER_BYTES)) {
        /* Not worth a retry: the next disc will come back through here. */
        printf("disc: could not queue the CD-Text read\n");
    }
}

static void handle_cdtext_header_done(uint8_t daddr, uint8_t status,
                                      uint32_t residue) {
    if (status != MSC_CSW_STATUS_PASSED) {
        printf("disc: no CD-Text (the drive refused format 5); not asking"
               " again for this drive\n");
        text_unsupported = true;
        return;
    }
    if (residue > CD_TOC_HEADER_BYTES - 2u) {
        printf("disc: CD-Text header short; skipping\n");
        return;
    }

    uint32_t total = (uint32_t)cd_get_be16(cdtext_buf) + 2u;
    if (total <= CD_TOC_HEADER_BYTES) {
        printf("disc: no CD-Text on this disc\n");
        return;
    }
    if (total > CDTEXT_READ_BYTES) {
        printf("disc: CD-Text is %lu bytes, reading the first %u\n",
               (unsigned long)total, (unsigned)CDTEXT_READ_BYTES);
        total = CDTEXT_READ_BYTES;
    }
    if (!issue_cdtext(daddr, OP_CDTEXT_FULL, (uint16_t)total)) {
        printf("disc: could not queue the CD-Text read\n");
    }
}

static void handle_cdtext_full_done(uint8_t status, uint32_t residue) {
    if (status != MSC_CSW_STATUS_PASSED) {
        printf("disc: CD-Text read failed (CSW %u); skipping\n", status);
        return;
    }
    uint32_t got = (residue <= cdtext_want_bytes)
                       ? (cdtext_want_bytes - residue) : 0u;

    size_t payload = cd_text_payload_bytes(cdtext_buf, got);
    cd_text_init(&text_cache);
    if (payload == 0u ||
        !cd_text_parse(&text_cache, &cdtext_buf[CD_TOC_HEADER_BYTES], payload,
                       0 /* block 0: the first language */)) {
        printf("disc: CD-Text present but nothing decoded\n");
        return;
    }

    text_valid = true;
    const char *who = cd_text_disc_performer(&text_cache);
    printf("disc: CD-Text \"%s\"%s%s (%s)\n",
           cd_text_disc_title(&text_cache),
           (who[0] != '\0') ? " by " : "", who,
           cd_text_language_str(text_cache.language));
    if (text_cache.bad_crc > 0u || text_cache.arena_full) {
        printf("disc: CD-Text warning: %u bad CRC%s\n", text_cache.bad_crc,
               text_cache.arena_full ? ", arena full" : "");
    }
}

static void handle_event(const disc_event_t *ev) {
    switch (ev->type) {
        case EV_ATTACH:
            printf("usb: device attached at address %u\n", ev->daddr);
            attached_daddr = ev->daddr;
            break;

        case EV_DETACH:
            printf("usb: device detached at address %u\n", ev->daddr);
            if (ev->daddr == attached_daddr) {
                attached_daddr = 0;
            }
            if (ev->daddr == drive_daddr) {
                drive_daddr = 0;
                in_flight = OP_NONE;
                toc_valid = false;
                caps_probed = false;
                caps_attempts = 0;
                c2_supported = false;
                text_valid = false;
                text_unsupported = false;
                disc_state_valid = false;
                last_sense_valid = false;
                printf("usb: drive gone; waiting for another\n");
            }
            break;

        case EV_SCSI_DONE: {
            scsi_op_t op = (scsi_op_t)ev->op;
            in_flight = OP_NONE;
            /* Something completed, so the endpoint is working. Includes a
             * late arrival after a timeout, which is the case the suspicion
             * exists to avoid acting on. */
            wedge_suspect = false;

            if (op == OP_APP) {
                /* Clear the slot before calling out, so the callback may
                 * submit the next command straight away. */
                disc_done_fn fn = app_done;
                void *ctx = app_ctx;
                app_done = NULL;
                app_ctx = NULL;
                if (fn) {
                    fn(ev->status == MSC_CSW_STATUS_PASSED, ev->status, ev->residue, ctx);
                }
                break;
            }

            switch (op) {
                case OP_TUR:        handle_tur_done(ev->daddr, ev->status); break;
                case OP_SENSE:      handle_sense_done(ev->daddr, ev->status); break;
                case OP_TOC_HEADER: handle_toc_header_done(ev->daddr, ev->status, ev->residue); break;
                case OP_TOC_FULL:   handle_toc_full_done(ev->status, ev->residue); break;
                case OP_CDTEXT_HEADER: handle_cdtext_header_done(ev->daddr, ev->status, ev->residue); break;
                case OP_CDTEXT_FULL:   handle_cdtext_full_done(ev->status, ev->residue); break;
                case OP_CAPS_HEADER: handle_caps_header_done(ev->daddr, ev->status, ev->residue); break;
                case OP_CAPS_FULL:   handle_caps_done(ev->status, ev->residue); break;
                default: break;
            }
            break;
        }
    }
}

/* --- Polling --- */

static void poll_tick(void) {
    uint32_t now = to_ms_since_boot(get_absolute_time());

    if (in_flight != OP_NONE) {
        if ((uint32_t)(now - in_flight_since_ms) >= SCSI_TIMEOUT_MS) {
            printf("disc: %s timed out after %u ms; abandoning it\n",
                   op_name(in_flight), (unsigned)SCSI_TIMEOUT_MS);
            wedge_suspect = true;
            if (in_flight == OP_APP) {
                disc_done_fn fn = app_done;
                void *ctx = app_ctx;
                app_done = NULL;
                app_ctx = NULL;
                in_flight = OP_NONE;
                if (fn) {
                    fn(false, 0xff, 0, ctx);
                }
            } else {
                in_flight = OP_NONE;
            }
        }
        return;
    }

    if (!polling_enabled) {
        return;
    }
    if ((int32_t)(now - next_poll_ms) < 0) {
        return;
    }
    next_poll_ms = now + POLL_INTERVAL_MS;

    if (drive_daddr != 0) {
        /*
         * Ask once what the drive can do. Only when the drive is READY: the
         * first attempt went out during spin-up and timed out, which is a
         * poor way to learn that a busy drive has better things to do.
         *
         * Bounded by attempt count, not just by the latched answer, because
         * a timeout never reaches handle_caps_done() and an unbounded retry
         * restarts the host stack every time it fires.
         */
        if (!caps_probed && disc_state_valid && disc_state == CD_MEDIA_READY) {
            if (caps_attempts >= CAPS_MAX_ATTEMPTS ||
                caps_attempts_total >= CAPS_MAX_ATTEMPTS_TOTAL) {
                caps_probed = true;
                c2_supported = false;
                printf("disc: page 2Ah did not answer in %u attempts;"
                       " assuming no C2\n", (unsigned)caps_attempts_total);
            } else if (issue_caps(drive_daddr, OP_CAPS_HEADER,
                                  CAPS_HEADER_BYTES)) {
                return;
            }
        }
        /* A failure here is endpoint contention, not an error: say nothing
         * and try again on the next tick. */
        (void)issue_tur(drive_daddr);
        return;
    }

    for (uint8_t daddr = 1; daddr <= CFG_TUH_DEVICE_MAX; daddr++) {
        if (issue_tur(daddr)) {
            drive_daddr = daddr;
            printf("usb: drive responding at address %u\n", daddr);
            return;
        }
    }
}

/* --- TinyUSB callbacks: enqueue only --- */

void tuh_mount_cb(uint8_t daddr)  { ev_push_full(EV_ATTACH, daddr, OP_NONE, 0, 0); }
void tuh_umount_cb(uint8_t daddr) { ev_push_full(EV_DETACH, daddr, OP_NONE, 0, 0); }

static bool scsi_complete_cb(uint8_t daddr, tuh_msc_complete_data_t const *cb_data) {
    scsi_op_t op = (scsi_op_t)(uintptr_t)cb_data->user_arg;
    ev_push_full(EV_SCSI_DONE, daddr, op, cb_data->csw->status, cb_data->csw->data_residue);
    return true;
}

/* --- Recovering a wedged host controller --- */

static bool        restart_pending;
static const char *restart_why;
static uint32_t    restart_count;

void disc_request_restart(const char *why) {
    if (restart_pending) {
        return; /* already asked; the first reason is the useful one */
    }
    restart_pending = true;
    restart_why = why;
}

uint32_t disc_restarts(void) { return restart_count; }

uint8_t disc_attached_daddr(void) {
    return (drive_daddr != 0) ? 0 : attached_daddr;
}

static void do_restart(void) {
    restart_pending = false;
    restart_count++;
    wedge_suspect = false;
    printf("usb: restarting the host stack (%s)\n",
           restart_why ? restart_why : "requested");
    restart_why = NULL;

    /* Drops every device, which fires tuh_umount_cb() -> EV_DETACH, so the
     * state machine below tears down exactly as it does for a real unplug.
     * hcd_init() inside tuh_init() hands EPX back to control. */
    tuh_deinit(0);
    if (!tuh_init(0)) {
        printf("usb: FATAL tuh_init() failed after a restart\n");
        return;
    }
    printf("usb: host restarted; waiting for the drive to re-enumerate\n");
}

/* --- Public API --- */

void disc_init(void) {
    /* Route the shared USB D+/D- to the USB-A socket before starting the host
     * stack, so the first bus reset goes to the right connector. */
    gpio_init(PICO_USB_MUX);
    gpio_set_dir(PICO_USB_MUX, GPIO_OUT);
    gpio_put(PICO_USB_MUX, PICO_USB_MUX_HOST_LEVEL);
    printf("usb mux   : GPIO%u -> %d (host / USB-A)\n",
           (unsigned)PICO_USB_MUX, PICO_USB_MUX_HOST_LEVEL);

    tuh_init(0);
}

void disc_task(void) {
    /* Before tuh_task(), never from inside it: tuh_deinit() deletes the queue
     * and mutex that tuh_task() is standing on. */
    if (restart_pending) {
        do_restart();
    }

    tuh_task();

    disc_event_t ev;
    while (ev_pop(&ev)) {
        handle_event(&ev);
    }

    poll_tick();
}

bool disc_present(void) { return drive_daddr != 0; }
uint8_t disc_daddr(void) { return drive_daddr; }
void disc_c2_retry(void) {
    caps_probed = false;
    c2_supported = false;
    caps_attempts = 0;
    caps_attempts_total = 0;
}

bool disc_c2_supported(void) { return caps_probed && c2_supported; }
bool disc_c2_probed(void) { return caps_probed; }

bool disc_ready(void) { return disc_state_valid && disc_state == CD_MEDIA_READY; }
cd_media_status_t disc_media_status(void) {
    return disc_state_valid ? disc_state : CD_MEDIA_OTHER_ERROR;
}
bool disc_has_toc(void) { return toc_valid; }
const cd_toc_t *disc_toc(void) { return toc_valid ? &toc_cache : NULL; }
bool disc_busy(void) { return in_flight != OP_NONE; }
bool disc_polling(void) { return polling_enabled; }
void disc_invalidate_toc(void) { toc_valid = false; text_valid = false; }

const cd_text_t *disc_text(void) { return text_valid ? &text_cache : NULL; }
const uint8_t *disc_text_packs(size_t *bytes) {
    size_t payload = text_valid
                         ? cd_text_payload_bytes(cdtext_buf, cdtext_want_bytes)
                         : 0u;
    if (bytes != NULL) { *bytes = payload; }
    return (payload > 0u) ? &cdtext_buf[CD_TOC_HEADER_BYTES] : NULL;
}

void disc_set_polling(bool enabled) {
    polling_enabled = enabled;
    if (enabled) {
        /* Poll promptly on resume rather than waiting out a stale deadline. */
        next_poll_ms = to_ms_since_boot(get_absolute_time());
    }
}

bool disc_submit(const uint8_t *cdb, size_t cdb_len, void *data, uint32_t bytes,
                 disc_done_fn done, void *ctx) {
    if (drive_daddr == 0 || in_flight != OP_NONE) {
        return false;
    }
    app_done = done;
    app_ctx = ctx;
    if (!scsi_issue(drive_daddr, OP_APP, cdb, cdb_len, data, bytes)) {
        app_done = NULL;
        app_ctx = NULL;
        return false;
    }
    return true;
}
