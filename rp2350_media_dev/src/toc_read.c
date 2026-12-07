/*
 * M2 -- disc detection and table of contents.
 *
 * Acceptance (docs/project_proposal.md section 8): inserting an audio CD
 * prints the track count and each track's start LBA and length in mm:ss;
 * removing and reinserting the disc is detected.
 *
 * ---------------------------------------------------------------------------
 * Why this does not wait for tuh_mount_cb() or tuh_msc_mounted()
 * ---------------------------------------------------------------------------
 *
 * Section 6 anticipated that TinyUSB's MSC mount sequence "may need to
 * tolerate" an audio CD or an empty drive. It is worse than that. With no
 * disc loaded, msc_host.c never finishes enumerating at all:
 *
 *   config_test_unit_ready_complete()  -- TUR failed, so ->
 *     tuh_msc_request_sense(..., config_request_sense_complete)
 *   config_request_sense_complete()    -- sense read OK, so ->
 *     tuh_msc_test_unit_ready(..., config_test_unit_ready_complete)
 *
 * which is an unbounded ping-pong. TinyUSB's own comment admits it:
 * "During enumeration, some device fails Test Unit Ready and require a few
 * retries with Request Sense to start working !! TODO limit number of
 * retries". The retries are what lets a slow drive spin up, but with no
 * medium TUR never starts passing, so the loop never ends,
 * usbh_driver_set_config_complete() is never reached, and therefore
 * *neither* tuh_msc_mount_cb() nor tuh_mount_cb() ever fires.
 *
 * So any design that starts work from an attach or mount callback prints
 * nothing whatsoever when the drive is plugged in empty -- which is exactly
 * the "removing and reinserting" half of the acceptance criteria, and exactly
 * the "empty drive without a hang" requirement of M8.
 *
 * Instead the poll timer below discovers the drive by *trying* it:
 * tuh_msc_scsi_command() needs only p_msc->configured, which msc_host.c sets
 * when it opens the endpoints, well before the INQUIRY/TUR chain. So the
 * drive is commandable long before it is "mounted". Probing addresses
 * 1..CFG_TUH_DEVICE_MAX and keeping whichever one accepts a command is
 * order-independent and works empty or loaded.
 *
 * The one interaction to be aware of: while TinyUSB's retry loop is running,
 * it and this code are contending for the same bulk endpoint. That is safe
 * but not free -- usbh_edpt_claim() is atomic, so the loser simply gets
 * `false` back from tuh_msc_scsi_command() and retries on the next tick,
 * with no chance of two commands sharing msc_host.c's single CBW buffer. If
 * we win a claim, TinyUSB's next TU_ASSERT fails and its chain stops, which
 * breaks the infinite loop rather than causing a problem.
 *
 * Console is UART0 via the debug probe (the native USB port is the host
 * port).
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/sync.h"

#include "tusb.h"

#include "board_init.h"
#include "cd_cdb.h"
#include "cd_msf.h"
#include "cd_sense.h"
#include "cd_toc.h"

/* How often to ask the drive how it is doing. 500 ms is responsive enough to
 * feel immediate when a disc is inserted, and slow enough that contending
 * with TinyUSB's own retry loop costs nothing. */
#define POLL_INTERVAL_MS 500

/* A drive that has just been handed a disc answers "becoming ready" for a few
 * seconds. Log the wait, but only once, so the console does not fill up. */
#define SPINUP_LOG_INTERVAL_MS 2000

/* --- One SCSI command in flight at a time ------------------------------- */

typedef enum {
    OP_NONE = 0,
    OP_TUR,         /* TEST UNIT READY: is a disc loaded and ready? */
    OP_SENSE,       /* REQUEST SENSE: why did the last command fail? */
    OP_TOC_HEADER,  /* READ TOC, 4 bytes, to learn the real length */
    OP_TOC_FULL     /* READ TOC, the declared length */
} scsi_op_t;

static const char *op_name(scsi_op_t op) {
    switch (op) {
        case OP_NONE:       return "none";
        case OP_TUR:        return "TEST UNIT READY";
        case OP_SENSE:      return "REQUEST SENSE";
        case OP_TOC_HEADER: return "READ TOC (header)";
        case OP_TOC_FULL:   return "READ TOC";
        default:            return "?";
    }
}

/* --- Event queue: pushed by TinyUSB callbacks, drained by the main loop ---
 *
 * Same discipline as M1: a callback may run reentrantly (nested inside a
 * blocking call that pumps the stack), so callbacks only enqueue and every
 * decision and every printf happens in the main loop. */

typedef enum {
    EV_ATTACH,
    EV_DETACH,
    EV_SCSI_DONE
} ev_type_t;

typedef struct {
    ev_type_t type;
    uint8_t   daddr;
    uint8_t   op;      /* scsi_op_t, for EV_SCSI_DONE */
    uint8_t   status;  /* CSW status, for EV_SCSI_DONE */
    uint32_t  residue; /* CSW data residue, for EV_SCSI_DONE */
} m2_event_t;

#define EV_Q_LEN 16
static m2_event_t      ev_q[EV_Q_LEN];
static volatile uint8_t ev_head;
static volatile uint8_t ev_tail;

static void ev_push_scsi(uint8_t daddr, scsi_op_t op, uint8_t status, uint32_t residue) {
    uint8_t next = (uint8_t)((ev_head + 1u) % EV_Q_LEN);
    if (next == ev_tail) {
        return; /* full: drop rather than block inside a callback */
    }
    ev_q[ev_head].type = EV_SCSI_DONE;
    ev_q[ev_head].daddr = daddr;
    ev_q[ev_head].op = (uint8_t)op;
    ev_q[ev_head].status = status;
    ev_q[ev_head].residue = residue;
    __dmb();
    ev_head = next;
}

static void ev_push(ev_type_t type, uint8_t daddr) {
    uint8_t next = (uint8_t)((ev_head + 1u) % EV_Q_LEN);
    if (next == ev_tail) {
        return;
    }
    ev_q[ev_head].type = type;
    ev_q[ev_head].daddr = daddr;
    ev_q[ev_head].op = OP_NONE;
    ev_q[ev_head].status = 0;
    ev_q[ev_head].residue = 0;
    __dmb();
    ev_head = next;
}

static bool ev_pop(m2_event_t *out) {
    if (ev_tail == ev_head) {
        return false;
    }
    *out = ev_q[ev_tail];
    __dmb();
    ev_tail = (uint8_t)((ev_tail + 1u) % EV_Q_LEN);
    return true;
}

/* --- State owned by the main loop --------------------------------------- */

static uint8_t   drive_daddr;        /* 0 = no drive found yet */
static scsi_op_t in_flight = OP_NONE;
static uint32_t  in_flight_since_ms;
static uint32_t  next_poll_ms;

/* What we currently believe about the disc. Starts UNKNOWN so that the first
 * answer, whatever it is, counts as a transition and gets logged. */
static cd_media_status_t disc_state = CD_MEDIA_OTHER_ERROR;
static bool              disc_state_valid;
static uint32_t          last_spinup_log_ms;

/* The last sense triple reported, so a steady condition is announced once
 * rather than twice a second. A drive sitting with its tray open answers
 * 02/3a/02 to every single poll; printing that every time buries anything
 * else and would flood the console during M3 streaming. Keyed on the raw
 * triple, not the classification, so a genuinely new code is still shown
 * even when it classifies the same way (02/3a/01 "tray closed, no medium"
 * vs 02/3a/00 "medium not present" both mean no disc, but the distinction
 * is worth seeing). */
static uint8_t last_sense[3];
static bool    last_sense_valid;

static bool     toc_valid;
static cd_toc_t toc;

/* READ TOC response buffer. CD_TOC_MAX_BYTES covers a 99-track disc plus the
 * lead-out descriptor and the 4-byte header. */
static uint8_t  toc_buf[CD_TOC_MAX_BYTES];
static uint16_t toc_want_bytes;

/* REQUEST SENSE response. Fixed format: byte 2 low nibble is the sense key,
 * byte 12 the ASC, byte 13 the ASCQ. Read as raw bytes rather than through
 * scsi_sense_fixed_resp_t so there is no dependence on bitfield layout. */
#define SENSE_BUF_BYTES 18
static uint8_t sense_buf[SENSE_BUF_BYTES];

/* A command never legitimately takes this long. If one does, the drive or the
 * stack has wedged; give up on it and let the poll timer start over rather
 * than sitting with in_flight set for ever. */
#define SCSI_TIMEOUT_MS 5000

/* --- Issuing commands --------------------------------------------------- */

static bool scsi_complete_cb(uint8_t daddr, tuh_msc_complete_data_t const *cb_data);

/* Build a CBW around a CDB and hand it to TinyUSB. `data` may be NULL for a
 * command with no data phase. */
static bool scsi_issue(uint8_t daddr, scsi_op_t op, const uint8_t *cdb, size_t cdb_len,
                       void *data, uint32_t data_bytes) {
    msc_cbw_t cbw;
    memset(&cbw, 0, sizeof(cbw));
    cbw.signature   = MSC_CBW_SIGNATURE;
    cbw.tag         = 0x4d324f50; /* "M2OP" -- echoed back in the CSW */
    cbw.lun         = 0;
    cbw.total_bytes = data_bytes;
    cbw.dir         = TUSB_DIR_IN_MASK; /* every command here reads */
    cbw.cmd_len     = (uint8_t)cdb_len;
    memcpy(cbw.command, cdb, cdb_len);

    if (!tuh_msc_scsi_command(daddr, &cbw, data, scsi_complete_cb, (uintptr_t)op)) {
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

static bool issue_sense(uint8_t daddr) {
    uint8_t cdb[16];
    size_t len = cd_cdb_request_sense(cdb, SENSE_BUF_BYTES);
    memset(sense_buf, 0, sizeof(sense_buf));
    return scsi_issue(daddr, OP_SENSE, cdb, len, sense_buf, SENSE_BUF_BYTES);
}

/* READ TOC is a two-step read. The 4-byte header carries the length of the
 * whole response, so ask for the header first rather than guessing a size:
 * requesting more than the drive wants to send makes some drives stall the
 * data phase instead of short-transferring it. */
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

/* --- Reporting ---------------------------------------------------------- */

static void print_toc(const cd_toc_t *t) {
    char len_str[8];
    char total_str[8];

    printf("\n--- disc: %u track%s ---\n", t->count, t->count == 1 ? "" : "s");

    for (uint8_t i = 0; i < t->count; i++) {
        const cd_track_t *tr = &t->tracks[i];
        cd_format_mmss(tr->length_sectors, len_str, sizeof(len_str));
        printf("  track %2u  %-5s  start LBA %7lu  length %7lu sectors  %s\n",
               tr->number,
               tr->is_audio ? "audio" : "data",
               (unsigned long)tr->start_lba,
               (unsigned long)tr->length_sectors,
               len_str);
    }

    if (t->has_leadout) {
        cd_format_mmss(t->leadout_lba, total_str, sizeof(total_str));
        printf("  lead-out  start LBA %7lu  (disc runs %s)\n",
               (unsigned long)t->leadout_lba, total_str);
    }

    cd_format_mmss(cd_toc_audio_sectors(t), total_str, sizeof(total_str));
    printf("  %u audio track%s, %s of audio\n",
           cd_toc_audio_count(t),
           cd_toc_audio_count(t) == 1 ? "" : "s",
           total_str);

    if (cd_toc_audio_count(t) != t->count) {
        printf("  (mixed-mode disc: data tracks will be skipped)\n");
    }
    printf("\n");
}

/* Record a change in what we believe about the disc, and say so once. */
static void set_disc_state(cd_media_status_t next) {
    if (disc_state_valid && next == disc_state) {
        return;
    }

    bool was_ready = disc_state_valid && disc_state == CD_MEDIA_READY;

    disc_state = next;
    disc_state_valid = true;

    if (next == CD_MEDIA_READY) {
        printf("disc: present and ready\n");
    } else {
        if (was_ready) {
            /* This is the removal half of the acceptance criteria. */
            printf("disc: removed (%s)\n", cd_media_status_str(next));
        } else {
            printf("disc: %s\n", cd_media_status_str(next));
        }
    }

    if (cd_media_invalidates_toc(next) && toc_valid) {
        toc_valid = false;
        printf("disc: cached TOC discarded\n");
    }
}

/* --- Event handling ----------------------------------------------------- */

static void handle_tur_done(uint8_t daddr, uint8_t status) {
    if (status == MSC_CSW_STATUS_PASSED) {
        set_disc_state(CD_MEDIA_READY);
        if (!toc_valid) {
            if (!issue_toc_header(daddr)) {
                printf("disc: could not queue READ TOC; will retry\n");
            }
        }
        return;
    }

    /* CHECK CONDITION, or a phase error. Either way the drive has something to
     * say; ask it. */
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

    bool sense_is_new = !last_sense_valid ||
                        last_sense[0] != key ||
                        last_sense[1] != asc ||
                        last_sense[2] != ascq;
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
    if (media == CD_MEDIA_CHANGED) {
        if (!issue_tur(daddr)) {
            printf("disc: could not re-queue TEST UNIT READY; will retry\n");
        }
    }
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

    cd_toc_err_t err = cd_toc_parse(toc_buf, got, &toc);
    if (err != CD_TOC_OK) {
        printf("disc: TOC parse failed: %s (%lu bytes)\n",
               cd_toc_err_str(err), (unsigned long)got);
        return;
    }

    toc_valid = true;
    print_toc(&toc);
}

static void handle_event(const m2_event_t *ev) {
    switch (ev->type) {
        case EV_ATTACH:
            printf("usb: device attached at address %u\n", ev->daddr);
            break;

        case EV_DETACH:
            printf("usb: device detached at address %u\n", ev->daddr);
            if (ev->daddr == drive_daddr) {
                drive_daddr = 0;
                in_flight = OP_NONE;
                toc_valid = false;
                disc_state_valid = false;
                last_sense_valid = false;
                printf("usb: drive gone; waiting for another\n");
            }
            break;

        case EV_SCSI_DONE: {
            scsi_op_t op = (scsi_op_t)ev->op;
            in_flight = OP_NONE;
            switch (op) {
                case OP_TUR:        handle_tur_done(ev->daddr, ev->status); break;
                case OP_SENSE:      handle_sense_done(ev->daddr, ev->status); break;
                case OP_TOC_HEADER: handle_toc_header_done(ev->daddr, ev->status, ev->residue); break;
                case OP_TOC_FULL:   handle_toc_full_done(ev->status, ev->residue); break;
                default: break;
            }
            break;
        }
    }
}

/* --- Polling ------------------------------------------------------------ */

/* Find a drive by trying to talk to one. See the file header for why this is
 * not driven by tuh_mount_cb(). */
static void poll_tick(void) {
    uint32_t now = to_ms_since_boot(get_absolute_time());

    if (in_flight != OP_NONE) {
        if ((uint32_t)(now - in_flight_since_ms) >= SCSI_TIMEOUT_MS) {
            printf("disc: %s timed out after %u ms; abandoning it\n",
                   op_name(in_flight), (unsigned)SCSI_TIMEOUT_MS);
            in_flight = OP_NONE;
        }
        return;
    }

    if ((int32_t)(now - next_poll_ms) < 0) {
        return;
    }
    next_poll_ms = now + POLL_INTERVAL_MS;

    if (drive_daddr != 0) {
        /* issue_tur failing here is normal: TinyUSB may hold the endpoint.
         * Say nothing and try again on the next tick. */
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

/* --- TinyUSB callbacks: enqueue only ------------------------------------ */

void tuh_mount_cb(uint8_t daddr)   { ev_push(EV_ATTACH, daddr); }
void tuh_umount_cb(uint8_t daddr)  { ev_push(EV_DETACH, daddr); }

static bool scsi_complete_cb(uint8_t daddr, tuh_msc_complete_data_t const *cb_data) {
    scsi_op_t op = (scsi_op_t)(uintptr_t)cb_data->user_arg;
    ev_push_scsi(daddr, op, cb_data->csw->status, cb_data->csw->data_residue);
    return true;
}

/* --- main --------------------------------------------------------------- */

int main(void) {
    /* Clock and PSRAM first: set_sys_clock_pll() reconfigures clk_peri, so
     * stdio has to be brought up after it or the UART divisor is wrong. */
    bool psram_ok = media_init_clock_and_psram();

    stdio_init_all();
    sleep_ms(100);

    printf("\n\n=== M2: disc and TOC ===\n");
    printf("sys clock : %lu kHz\n", (unsigned long)(clock_get_hz(clk_sys) / 1000u));
    printf("PSRAM     : %s\n", psram_ok ? "initialised" : "NOT AVAILABLE");

    /* Route the shared USB D+/D- to the USB-A socket before starting the
     * host stack, so the first bus reset goes to the right connector. */
    gpio_init(PICO_USB_MUX);
    gpio_set_dir(PICO_USB_MUX, GPIO_OUT);
    gpio_put(PICO_USB_MUX, PICO_USB_MUX_HOST_LEVEL);
    printf("usb mux   : GPIO%u -> %d (host / USB-A)\n",
           (unsigned)PICO_USB_MUX, PICO_USB_MUX_HOST_LEVEL);

    tuh_init(0);
    printf("usb host  : started, polling every %u ms\n\n", (unsigned)POLL_INTERVAL_MS);
    printf("Insert an audio CD. Then eject it and reinsert it.\n");

    for (;;) {
        tuh_task();

        m2_event_t ev;
        while (ev_pop(&ev)) {
            handle_event(&ev);
        }

        poll_tick();
    }
}
