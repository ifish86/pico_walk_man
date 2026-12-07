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
 * at all and tell us nothing about why. Walking the descriptors ourselves
 * answers the question whether or not the class driver likes the device.
 *
 * Console is UART0 via the debug probe; there is no USB serial because the
 * native USB port is the host port.
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"

#include "tusb.h"

#include "board_init.h"

#define LANGUAGE_ID 0x0409 /* en-US */

/* How long to wait after enumeration before concluding that TinyUSB's MSC
 * mount sequence is not going to finish. Its INQUIRY / TEST UNIT READY /
 * READ CAPACITY chain legitimately fails with no disc or an audio CD. */
#define MSC_MOUNT_GRACE_MS 5000

static uint8_t  pending_daddr;      /* enumerated, MSC not mounted yet; 0 = none */
static uint32_t pending_since_ms;
static bool     pending_reported;
static uint8_t  msc_daddr;          /* 0 = nothing mounted */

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
        case TUSB_XFER_CONTROL:   return "control";
        case TUSB_XFER_ISOCHRONOUS: return "iso";
        case TUSB_XFER_BULK:      return "bulk";
        case TUSB_XFER_INTERRUPT: return "interrupt";
        default:                  return "?";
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

/* Walk the configuration descriptor and report every interface, flagging
 * whether TinyUSB's MSC driver will take it. */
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

    printf("  configuration   : %u interface(s), %u mA max\n",
           cfg->bNumInterfaces, cfg->bMaxPower * 2u);

    bool any_bot_scsi = false;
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
            printf("  itf %u alt %u    : class 0x%02x subclass 0x%02x protocol 0x%02x,"
                   " %u endpoint(s)\n",
                   itf->bInterfaceNumber, itf->bAlternateSetting,
                   itf->bInterfaceClass, itf->bInterfaceSubClass,
                   itf->bInterfaceProtocol, itf->bNumEndpoints);
            if (itf->bInterfaceClass == TUSB_CLASS_MSC) {
                any_mass_storage = true;
                printf("                    mass storage: %s, %s\n",
                       msc_subclass_name(itf->bInterfaceSubClass),
                       msc_protocol_name(itf->bInterfaceProtocol));
                if (itf->bInterfaceSubClass == 0x06 && itf->bInterfaceProtocol == 0x50) {
                    any_bot_scsi = true;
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

    printf("\n");
    if (any_bot_scsi) {
        printf("  => TinyUSB's MSC host driver will accept this device.\n");
    } else if (any_mass_storage) {
        printf("  => TinyUSB's MSC host driver will REJECT this device.\n");
        printf("     msch_open() requires subclass 0x06 (SCSI transparent) AND\n");
        printf("     protocol 0x50 (Bulk-Only Transport). This drive reports\n");
        printf("     something else, so tuh_msc_mount_cb() will never fire.\n");
        printf("     Patch or wrap msch_open(); see proposal section 6.\n");
    } else {
        printf("  => no mass storage interface here. Is this the right device?\n");
    }
}

void tuh_mount_cb(uint8_t daddr) {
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

    pending_daddr = daddr;
    pending_since_ms = to_ms_since_boot(get_absolute_time());
    pending_reported = false;
}

void tuh_umount_cb(uint8_t daddr) {
    printf("\n-- device %u removed -----------------------------------------\n", daddr);
    if (pending_daddr == daddr) {
        pending_daddr = 0;
    }
    if (msc_daddr == daddr) {
        msc_daddr = 0;
    }
}

static bool inquiry_complete_cb(uint8_t daddr, tuh_msc_complete_data_t const *cb_data) {
    const scsi_inquiry_resp_t *resp = (const scsi_inquiry_resp_t *)cb_data->scsi_data;

    if (cb_data->csw->status != MSC_CSW_STATUS_PASSED) {
        printf("  INQUIRY failed (CSW status %u)\n", cb_data->csw->status);
        return false;
    }

    char field[20];
    scsi_field_to_ascii(resp->vendor_id, sizeof(resp->vendor_id), field, sizeof(field));
    printf("  INQUIRY vendor  : %s\n", field);
    scsi_field_to_ascii(resp->product_id, sizeof(resp->product_id), field, sizeof(field));
    printf("  INQUIRY product : %s\n", field);
    scsi_field_to_ascii(resp->product_rev, sizeof(resp->product_rev), field, sizeof(field));
    printf("  INQUIRY revision: %s\n", field);
    printf("  peripheral type : 0x%02x (%s)\n",
           resp->peripheral_device_type,
           peripheral_type_name(resp->peripheral_device_type));
    printf("  removable       : %s\n", resp->is_removable ? "yes" : "no");
    printf("\n  M1 COMPLETE for device %u -- record the VID/PID in"
           " docs/progress.md\n", daddr);
    return true;
}

void tuh_msc_mount_cb(uint8_t daddr) {
    printf("\n-- MSC mounted (device %u) -----------------------------------\n", daddr);
    msc_daddr = daddr;
    pending_daddr = 0;

    uint8_t maxlun = tuh_msc_get_maxlun(daddr);
    printf("  max LUN         : %u\n", maxlun);
    uint32_t blocks = tuh_msc_get_block_count(daddr, 0);
    uint32_t bsize = tuh_msc_get_block_size(daddr, 0);
    printf("  READ CAPACITY   : %lu blocks of %lu bytes\n",
           (unsigned long)blocks, (unsigned long)bsize);
    if (blocks == 0) {
        printf("                    (zero blocks is normal with no disc, or with\n"
               "                     an audio CD that has no data track)\n");
    }

    static CFG_TUH_MEM_ALIGN scsi_inquiry_resp_t inquiry;
    if (!tuh_msc_inquiry(daddr, 0, &inquiry, inquiry_complete_cb, 0)) {
        printf("  (could not queue INQUIRY)\n");
    }
}

void tuh_msc_umount_cb(uint8_t daddr) {
    printf("\n-- MSC unmounted (device %u) ---------------------------------\n", daddr);
    if (msc_daddr == daddr) {
        msc_daddr = 0;
    }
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
    printf("VBUS           : always on, behind a Schottky (~4.6 V), no current\n");
    printf("                 limit. A bus-powered drive may brown out on\n");
    printf("                 spin-up; try a powered hub before suspecting\n");
    printf("                 firmware (proposal section 9).\n");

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
