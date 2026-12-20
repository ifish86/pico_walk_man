/*
 * M1 -- USB host enumeration probe.
 *
 * Acceptance (docs/project_proposal.md section 8): with the mux on USB-A, a
 * connected drive prints VID/PID, class/subclass/protocol, and INQUIRY
 * vendor/product on the console.
 *
 * The interface table is parsed from the configuration descriptor directly
 * rather than being taken from TinyUSB's MSC driver, deliberately. Section 6
 * flags that some optical drives report interface subclass 0x02 (SFF-8020i /
 * MMC) instead of 0x06 (SCSI transparent), and TinyUSB's msch_open() accepts
 * only 0x06 + protocol 0x50. A drive that trips that check never reaches
 * tuh_msc_mount_cb(), so a probe built on the MSC driver would print nothing
 * at all and tell us nothing about why.
 *
 * IMPORTANT -- two separate ordering hazards, with two separate fixes:
 *
 * 1. tuh_msc_mount_cb() ALWAYS fires before tuh_mount_cb(). This is
 *    TinyUSB's construction, not a race. msc_host.c calls tuh_msc_mount_cb()
 *    at the end of its READ CAPACITY handler and only then calls
 *    usbh_driver_set_config_complete(); usbh.c invokes tuh_mount_cb() just
 *    once, after *all* interfaces are configured (usbh.c: "all interface are
 *    configured" -> tuh_mount_cb). So any state machine that assumes attach
 *    precedes class mount is wrong. Here the MSC report is deferred until the
 *    device report has been printed, and the mount-timeout timer is armed
 *    from tuh_msc_mounted() rather than from event order.
 *
 * 2. tuh_descriptor_get_*_sync() pumps the USB stack while it waits, so a
 *    callback that becomes ready during the wait runs *reentrantly*, nested
 *    inside the callback already executing. That is what used to drop the
 *    INQUIRY lines into the middle of the device report, between
 *    "manufacturer" and "product".
 *
 * The event queue fixes (2): callbacks do nothing but push an event, and all
 * printing and every blocking descriptor fetch happens in the main loop,
 * which drains one event to completion before starting the next. Reentrant
 * callbacks can still fire during a drain, but all they can do is enqueue.
 * It cannot fix (1), because there the event order is simply the truth.
 *
 * Console is UART0 via the debug probe; there is no USB serial because the
 * native USB port is the host port.
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/sync.h"

#include "tusb.h"

#include "board_init.h"
#include "cd_msf.h"

#define LANGUAGE_ID 0x0409 /* en-US */

/* How long to wait after enumeration before concluding that TinyUSB's MSC
 * mount sequence is not going to finish. Its INQUIRY / TEST UNIT READY /
 * READ CAPACITY chain legitimately fails with no disc or an audio CD. */
#define MSC_MOUNT_GRACE_MS 5000

/* --- Event queue: pushed by TinyUSB callbacks, drained by the main loop --- */

typedef enum {
    EV_ATTACH,
    EV_DETACH,
    EV_MSC_MOUNT,
    EV_MSC_UMOUNT,
    EV_INQUIRY_OK,
    EV_INQUIRY_FAIL
} ev_type_t;

typedef struct {
    ev_type_t type;
    uint8_t   daddr;
    uint8_t   detail; /* CSW status for EV_INQUIRY_FAIL */
} probe_event_t;

#define EV_Q_LEN 16
static probe_event_t   ev_q[EV_Q_LEN];
static volatile uint8_t ev_head;
static volatile uint8_t ev_tail;

/* Pushed from callbacks, which may be nested inside a drain. Single producer,
 * single consumer, both on core 0; the barrier is about that nesting, not SMP. */
static void ev_push(ev_type_t type, uint8_t daddr, uint8_t detail) {
    uint8_t next = (uint8_t)((ev_head + 1u) % EV_Q_LEN);
    if (next == ev_tail) {
        return; /* full: drop rather than block inside a callback */
    }
    ev_q[ev_head].type = type;
    ev_q[ev_head].daddr = daddr;
    ev_q[ev_head].detail = detail;
    __dmb();
    ev_head = next;
}

static bool ev_pop(probe_event_t *out) {
    if (ev_tail == ev_head) {
        return false;
    }
    *out = ev_q[ev_tail];
    __dmb();
    ev_tail = (uint8_t)((ev_tail + 1u) % EV_Q_LEN);
    return true;
}

/* --- Probe state, owned by the main loop --- */

static uint8_t  pending_daddr;    /* enumerated, MSC not mounted yet; 0 = none */
static uint32_t pending_since_ms;
static bool     pending_reported;
static uint8_t  msc_daddr;        /* 0 = nothing mounted */

/* Addresses run 1..CFG_TUH_DEVICE_MAX. Because tuh_msc_mount_cb() precedes
 * tuh_mount_cb(), the MSC report usually has to wait for the device report
 * that logically comes first. */
#define MAX_DADDR (CFG_TUH_DEVICE_MAX + 1)
static bool dev_reported[MAX_DADDR];
static bool msc_report_waiting[MAX_DADDR];

static bool daddr_valid(uint8_t daddr) {
    return daddr > 0 && daddr < MAX_DADDR;
}

/* The INQUIRY response is filled by the USB controller, so it must outlive
 * the call and be aligned. One drive at a time is all this probe expects. */
static CFG_TUH_MEM_ALIGN scsi_inquiry_resp_t inquiry_resp;

/* --- Formatting helpers --- */

/* A string descriptor is bLength, bDescriptorType, then UTF-16LE characters.
 * Drives use plain ASCII in practice, so take the low byte of each unit and
 * show anything else as '?'. */
static void string_desc_to_ascii(const uint16_t *desc, char *out, size_t out_len) {
    size_t chars = 0;
    uint8_t blen = (uint8_t)(desc[0] & 0xff);
    if (blen >= 2) {
        chars = (size_t)(blen - 2) / 2;
    }
    size_t n = 0;
    for (size_t i = 0; i < chars && n + 1 < out_len; i++) {
        uint16_t c = desc[1 + i];
        out[n++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
    }
    out[n] = '\0';
}

/* SCSI INQUIRY strings are space-padded, not NUL-terminated. */
static void scsi_field_to_ascii(const uint8_t *field, size_t len,
                                char *out, size_t out_len) {
    size_t n = 0;
    for (size_t i = 0; i < len && n + 1 < out_len; i++) {
        out[n++] = (field[i] >= 0x20 && field[i] < 0x7f) ? (char)field[i] : '?';
    }
    while (n > 0 && out[n - 1] == ' ') {
        n--;
    }
    out[n] = '\0';
}

static const char *speed_name(tusb_speed_t s) {
    switch (s) {
        case TUSB_SPEED_LOW:  return "low (1.5 Mbit/s)";
        case TUSB_SPEED_FULL: return "full (12 Mbit/s)";
        case TUSB_SPEED_HIGH: return "high (480 Mbit/s)";
        default:              return "unknown";
    }
}

static const char *msc_subclass_name(uint8_t sub) {
    switch (sub) {
        case 0x01: return "RBC";
        case 0x02: return "SFF-8020i / MMC (ATAPI, typical for CD/DVD)";
        case 0x03: return "QIC-157 (tape)";
        case 0x04: return "UFI (floppy)";
        case 0x05: return "SFF-8070i";
        case 0x06: return "SCSI transparent";
        default:   return "unknown";
    }
}

static const char *msc_protocol_name(uint8_t proto) {
    switch (proto) {
        case 0x00: return "CBI with interrupt";
        case 0x01: return "CBI without interrupt";
        case 0x50: return "Bulk-Only Transport";
        default:   return "unknown";
    }
}

static const char *xfer_name(uint8_t xfer) {
    switch (xfer) {
        case TUSB_XFER_CONTROL:     return "control";
        case TUSB_XFER_ISOCHRONOUS: return "iso";
        case TUSB_XFER_BULK:        return "bulk";
        case TUSB_XFER_INTERRUPT:   return "interrupt";
        default:                    return "?";
    }
}

static const char *peripheral_type_name(uint8_t t) {
    switch (t) {
        case 0x00: return "direct access block device";
        case 0x05: return "CD/DVD";
        case 0x07: return "optical memory";
        default:   return "other";
    }
}

static bool inquiry_complete_cb(uint8_t daddr, tuh_msc_complete_data_t const *cb_data);

/* --- Reporting, all called from the main loop only --- */

static void report_interfaces(uint8_t daddr) {
    static uint8_t cfg_buf[CFG_TUH_ENUMERATION_BUFSIZE];

    uint8_t rc = tuh_descriptor_get_configuration_sync(daddr, 0, cfg_buf, sizeof(cfg_buf));
    if (rc != XFER_RESULT_SUCCESS) {
        printf("  (failed to read the configuration descriptor: %u)\n", rc);
        return;
    }

    const tusb_desc_configuration_t *cfg = (const tusb_desc_configuration_t *)cfg_buf;
    uint16_t total = tu_le16toh(cfg->wTotalLength);
    if (total > sizeof(cfg_buf)) {
        printf("  (configuration descriptor is %u bytes, buffer is %u -- truncated)\n",
               total, (unsigned)sizeof(cfg_buf));
        total = sizeof(cfg_buf);
    }

    /* bMaxPower is in 2 mA units in a uint8_t, so 510 mA is the most a USB 2.0
     * device can state -- a drive needing an amp physically cannot declare it.
     * Treat the number as advisory at best: our test drive declares 2 mA and
     * measures over 1 A at spin-up. See docs/hardware.md. */
    printf("  configuration   : %u interface(s), %s\n",
           cfg->bNumInterfaces,
           (cfg->bmAttributes & 0x40u) ? "self-powered" : "bus-powered");
    printf("  declared power  : %u mA (bMaxPower=%u, 2 mA units; 510 mA is the\n"
           "                    USB 2.0 maximum, so this field cannot describe\n"
           "                    a drive that needs an amp -- do not trust it)\n",
           cfg->bMaxPower * 2u, cfg->bMaxPower);

    bool any_bot_scsi = false;
    bool any_bot_atapi = false;   /* subclass 0x02 or 0x05, adapted by msc_atapi.c */
    bool any_mass_storage = false;

    const uint8_t *p = cfg_buf + cfg->bLength;
    const uint8_t *end = cfg_buf + total;
    while (p + 2 <= end) {
        uint8_t len = p[0];
        uint8_t type = p[1];
        if (len < 2) {
            printf("  (malformed descriptor: zero length -- stopping)\n");
            break;
        }
        if (type == TUSB_DESC_INTERFACE && p + sizeof(tusb_desc_interface_t) <= end) {
            const tusb_desc_interface_t *itf = (const tusb_desc_interface_t *)p;
            printf("  itf %u alt %u     : class 0x%02x subclass 0x%02x protocol 0x%02x,"
                   " %u endpoint(s)\n",
                   itf->bInterfaceNumber, itf->bAlternateSetting,
                   itf->bInterfaceClass, itf->bInterfaceSubClass,
                   itf->bInterfaceProtocol, itf->bNumEndpoints);
            if (itf->bInterfaceClass == TUSB_CLASS_MSC) {
                any_mass_storage = true;
                printf("                    mass storage: %s, %s\n",
                       msc_subclass_name(itf->bInterfaceSubClass),
                       msc_protocol_name(itf->bInterfaceProtocol));
                if (itf->bInterfaceProtocol == 0x50) {
                    if (itf->bInterfaceSubClass == 0x06) {
                        any_bot_scsi = true;
                    } else if (itf->bInterfaceSubClass == 0x02 ||
                               itf->bInterfaceSubClass == 0x05) {
                        any_bot_atapi = true;
                    }
                }
            }
        } else if (type == TUSB_DESC_ENDPOINT && p + sizeof(tusb_desc_endpoint_t) <= end) {
            const tusb_desc_endpoint_t *ep = (const tusb_desc_endpoint_t *)p;
            printf("                    ep 0x%02x %s %s, %u bytes\n",
                   ep->bEndpointAddress,
                   xfer_name(ep->bmAttributes.xfer),
                   (ep->bEndpointAddress & 0x80u) ? "in" : "out",
                   tu_le16toh(ep->wMaxPacketSize));
        }
        p += len;
    }

    if (any_bot_scsi) {
        printf("  => TinyUSB's MSC host driver will accept this device.\n");
    } else if (any_bot_atapi) {
        printf("  => Accepted, but only because src/msc_atapi.c is in the build.\n");
        printf("     Stock msch_open() requires subclass 0x06 (SCSI transparent);\n");
        printf("     this drive declares ATAPI, which is the same MMC command set\n");
        printf("     over the same transport. The adapter hands msch_open() a copy\n");
        printf("     of the descriptor reading 0x06. See that file's header.\n");
    } else if (any_mass_storage) {
        printf("  => TinyUSB's MSC host driver will REJECT this device.\n");
        printf("     msch_open() accepts subclass 0x06 (SCSI transparent), and with\n");
        printf("     src/msc_atapi.c also 0x02 and 0x05, all on protocol 0x50\n");
        printf("     (Bulk-Only Transport). This drive reports neither, so\n");
        printf("     tuh_msc_mount_cb() will never fire. Extend msc_atapi.c only\n");
        printf("     if the command set is really MMC; see proposal section 6.\n");
    } else {
        printf("  => no mass storage interface here. Is this the right device?\n");
    }
}

static void report_device(uint8_t daddr) {
    printf("\n-- device %u attached ----------------------------------------\n", daddr);
    printf("  speed           : %s\n", speed_name(tuh_speed_get(daddr)));

    static CFG_TUH_MEM_ALIGN tusb_desc_device_t dev;
    uint8_t rc = tuh_descriptor_get_device_sync(daddr, &dev, sizeof(dev));
    if (rc != XFER_RESULT_SUCCESS) {
        printf("  (failed to read the device descriptor: %u)\n", rc);
        return;
    }

    printf("  VID:PID         : 0x%04x:0x%04x\n", dev.idVendor, dev.idProduct);
    printf("  bcdUSB          : %04x\n", dev.bcdUSB);
    printf("  bcdDevice       : %04x\n", dev.bcdDevice);
    if (dev.bDeviceClass == 0) {
        printf("  device class    : 0x00 (declared per interface)\n");
    } else {
        printf("  device class    : 0x%02x subclass 0x%02x protocol 0x%02x\n",
               dev.bDeviceClass, dev.bDeviceSubClass, dev.bDeviceProtocol);
    }

    /* Two-byte aligned: these come back as UTF-16 string descriptors. */
    static CFG_TUH_MEM_ALIGN uint16_t str_buf[64];
    char text[96];

    if (tuh_descriptor_get_manufacturer_string_sync(daddr, LANGUAGE_ID, str_buf,
                                                    sizeof(str_buf)) == XFER_RESULT_SUCCESS) {
        string_desc_to_ascii(str_buf, text, sizeof(text));
        printf("  manufacturer    : %s\n", text);
    }
    if (tuh_descriptor_get_product_string_sync(daddr, LANGUAGE_ID, str_buf,
                                               sizeof(str_buf)) == XFER_RESULT_SUCCESS) {
        string_desc_to_ascii(str_buf, text, sizeof(text));
        printf("  product         : %s\n", text);
    }
    if (tuh_descriptor_get_serial_string_sync(daddr, LANGUAGE_ID, str_buf,
                                              sizeof(str_buf)) == XFER_RESULT_SUCCESS) {
        string_desc_to_ascii(str_buf, text, sizeof(text));
        printf("  serial          : %s\n", text);
    }

    report_interfaces(daddr);
}

static void report_msc_mount(uint8_t daddr) {
    printf("\n-- MSC mounted (device %u) -----------------------------------\n", daddr);

    /* TinyUSB stores a LUN *count* here: msch_open() sets
     * max_lun = GET_MAX_LUN response + 1, and 1 on STALL. */
    uint8_t luns = tuh_msc_get_maxlun(daddr);
    printf("  LUN count       : %u\n", luns);

    for (uint8_t lun = 0; lun < luns; lun++) {
        uint32_t blocks = tuh_msc_get_block_count(daddr, lun);
        uint32_t bsize = tuh_msc_get_block_size(daddr, lun);
        printf("  LUN %u capacity  : %lu blocks of %lu bytes",
               lun, (unsigned long)blocks, (unsigned long)bsize);
        if (blocks && bsize) {
            printf(" (%lu MiB)",
                   (unsigned long)(((uint64_t)blocks * bsize) / (1024u * 1024u)));
        }
        printf("\n");

        if (blocks == 0) {
            printf("                    zero blocks: normal with no disc, or with an\n"
                   "                    audio CD that has no data track\n");
        } else {
            /* On a CD one logical block is one sector, so the block count
             * doubles as a running time. An album-length figure here is a
             * strong hint that READ TOC at M2 will find audio tracks. */
            char mmss[8];
            cd_format_mmss(blocks, mmss, sizeof(mmss));
            printf("                    %s of running time if this is a CD\n", mmss);
        }
        if (lun > 0) {
            printf("                    (TinyUSB only probes LUN 0 -- 'TODO multiple\n"
                   "                     LUN support' in msc_host.c -- so a non-zero\n"
                   "                     LUN reads as empty here even if it is not)\n");
        }
    }

    if (!tuh_msc_inquiry(daddr, 0, &inquiry_resp, inquiry_complete_cb, 0)) {
        printf("  (could not queue INQUIRY)\n");
    }
}

static void report_inquiry(uint8_t daddr) {
    char field[20];
    scsi_field_to_ascii(inquiry_resp.vendor_id, sizeof(inquiry_resp.vendor_id),
                        field, sizeof(field));
    printf("  INQUIRY vendor  : %s\n", field);
    scsi_field_to_ascii(inquiry_resp.product_id, sizeof(inquiry_resp.product_id),
                        field, sizeof(field));
    printf("  INQUIRY product : %s\n", field);
    scsi_field_to_ascii(inquiry_resp.product_rev, sizeof(inquiry_resp.product_rev),
                        field, sizeof(field));
    printf("  INQUIRY revision: %s\n", field);
    printf("  peripheral type : 0x%02x (%s)\n",
           inquiry_resp.peripheral_device_type,
           peripheral_type_name(inquiry_resp.peripheral_device_type));
    printf("  removable       : %s\n", inquiry_resp.is_removable ? "yes" : "no");
    printf("\n  M1 COMPLETE for device %u -- record the VID/PID and these\n"
           "  INQUIRY strings in docs/progress.md\n", daddr);
}

/* --- TinyUSB callbacks: enqueue only, never print, never block --- */

void tuh_mount_cb(uint8_t daddr) {
    ev_push(EV_ATTACH, daddr, 0);
}

void tuh_umount_cb(uint8_t daddr) {
    ev_push(EV_DETACH, daddr, 0);
}

void tuh_msc_mount_cb(uint8_t daddr) {
    ev_push(EV_MSC_MOUNT, daddr, 0);
}

void tuh_msc_umount_cb(uint8_t daddr) {
    ev_push(EV_MSC_UMOUNT, daddr, 0);
}

/* Completion callback for our INQUIRY. Must be passed explicitly: TinyUSB has
 * no global fallback hook -- msc_host.c guards the call with
 * `if (p_msc->complete_cb)`, so a NULL callback reports nothing at all.
 * Enqueue-only, because this can fire from inside a _sync call just like the
 * mount callbacks. */
static bool inquiry_complete_cb(uint8_t daddr, tuh_msc_complete_data_t const *cb_data) {
    if (cb_data->csw->status == MSC_CSW_STATUS_PASSED) {
        ev_push(EV_INQUIRY_OK, daddr, 0);
    } else {
        ev_push(EV_INQUIRY_FAIL, daddr, cb_data->csw->status);
    }
    return true;
}

int main(void) {
    bool psram_ok = media_init_clock_and_psram();

    stdio_init_all();
    sleep_ms(200);

    printf("\n");
    printf("=============================================================\n");
    printf(" RP2350_Media_Dev -- M1 USB host enumeration\n");
    printf("=============================================================\n");
    printf("board          : %s\n", PICO_BOARD);
    printf("sys clock      : %u kHz\n", (unsigned)(clock_get_hz(clk_sys) / 1000u));
    printf("PSRAM          : %s\n", psram_ok ? "retuned ok" : "RETUNE FAILED");
    printf("TinyUSB        : %u.%u.%u, host mode, full speed\n",
           TUSB_VERSION_MAJOR, TUSB_VERSION_MINOR, TUSB_VERSION_REVISION);

    /* The FSUSB42 must be switched to the USB-A socket before the stack
     * starts, or enumeration runs against the USB-C device port. The 5k1
     * pulldown means the power-on default is USB-C. */
    gpio_init(PICO_USB_MUX);
    gpio_set_dir(PICO_USB_MUX, GPIO_OUT);
    gpio_put(PICO_USB_MUX, PICO_USB_MUX_HOST_LEVEL);
    sleep_ms(10); /* let the mux settle before the stack drives the bus */
    printf("USB mux        : GPIO%d driven %s = USB-A host port (J2)\n",
           PICO_USB_MUX, PICO_USB_MUX_HOST_LEVEL ? "high" : "low");

    if (!tuh_init(0)) {
        printf("\nFATAL: tuh_init() failed.\n");
        for (;;) {
            tight_loop_contents();
        }
    }
    printf("\nUSB host started. Plug a drive into the USB-A socket.\n");

    uint32_t last_beat = 0;
    for (;;) {
        tuh_task();

        /* All printing happens here, one event at a time, so nested callbacks
         * fired from inside a blocking descriptor fetch cannot interleave. */
        probe_event_t ev;
        while (ev_pop(&ev)) {
            switch (ev.type) {
                case EV_ATTACH:
                    report_device(ev.daddr);
                    if (daddr_valid(ev.daddr)) {
                        dev_reported[ev.daddr] = true;
                        /* The class mount fired first, as it always does, so
                         * print its report now that the device report is out. */
                        if (msc_report_waiting[ev.daddr]) {
                            msc_report_waiting[ev.daddr] = false;
                            report_msc_mount(ev.daddr);
                        }
                    }
                    /* Ask the driver rather than inferring from event order:
                     * tuh_msc_mount_cb() has already run by this point if it
                     * is going to run at all. */
                    if (!tuh_msc_mounted(ev.daddr)) {
                        pending_daddr = ev.daddr;
                        pending_since_ms = to_ms_since_boot(get_absolute_time());
                        pending_reported = false;
                    }
                    break;

                case EV_DETACH:
                    printf("\n-- device %u removed ------------------------------------\n",
                           ev.daddr);
                    if (pending_daddr == ev.daddr) {
                        pending_daddr = 0;
                    }
                    if (msc_daddr == ev.daddr) {
                        msc_daddr = 0;
                    }
                    if (daddr_valid(ev.daddr)) {
                        dev_reported[ev.daddr] = false;
                        msc_report_waiting[ev.daddr] = false;
                    }
                    break;

                case EV_MSC_MOUNT:
                    msc_daddr = ev.daddr;
                    if (pending_daddr == ev.daddr) {
                        pending_daddr = 0; /* mounted, so the timer is moot */
                    }
                    /* Normal path: this arrives before EV_ATTACH, so hold the
                     * report back so the transcript reads in logical order.
                     * A later media change would land here already reported. */
                    if (daddr_valid(ev.daddr) && !dev_reported[ev.daddr]) {
                        msc_report_waiting[ev.daddr] = true;
                    } else {
                        report_msc_mount(ev.daddr);
                    }
                    break;

                case EV_MSC_UMOUNT:
                    printf("\n-- MSC unmounted (device %u) ----------------------------\n",
                           ev.daddr);
                    if (msc_daddr == ev.daddr) {
                        msc_daddr = 0;
                    }
                    break;

                case EV_INQUIRY_OK:
                    report_inquiry(ev.daddr);
                    break;

                case EV_INQUIRY_FAIL:
                    printf("  INQUIRY failed (CSW status %u)\n", ev.detail);
                    break;
            }
        }

        uint32_t now = to_ms_since_boot(get_absolute_time());

        /* Enumerated but the MSC driver never claimed it: say why, once. */
        if (pending_daddr != 0 && !pending_reported &&
            (now - pending_since_ms) > MSC_MOUNT_GRACE_MS) {
            pending_reported = true;
            printf("\n-- device %u: MSC did not mount within %u s --------------\n",
                   pending_daddr, MSC_MOUNT_GRACE_MS / 1000u);
            printf("  TinyUSB's mount sequence runs INQUIRY, TEST UNIT READY and\n");
            printf("  READ CAPACITY. With no disc, or an audio CD with no data\n");
            printf("  track, READ CAPACITY legitimately fails and the mount never\n");
            printf("  completes -- so this is not necessarily a fault.\n");
            printf("  The interface table above is what M1 needs. If the table\n");
            printf("  says the driver will REJECT the device, that is the cause\n");
            printf("  and it needs the msch_open() patch from section 6.\n");
            printf("  Sector reading at M3 uses tuh_msc_scsi_command() directly,\n");
            printf("  which does not depend on this mount succeeding.\n");
        }

        if (now - last_beat >= 5000) {
            last_beat = now;
            printf("alive: %s\n",
                   msc_daddr ? "MSC mounted"
                             : (pending_daddr ? "device enumerated, MSC not mounted"
                                              : "no device"));
        }
    }
}
