/*
 * Make TinyUSB's MSC host driver accept an ATAPI optical drive.
 *
 * TinyUSB's msch_open() opens with
 *
 *     TU_VERIFY(MSC_SUBCLASS_SCSI == desc_itf->bInterfaceSubClass &&
 *               MSC_PROTOCOL_BOT  == desc_itf->bInterfaceProtocol);
 *
 * so it claims an interface only if the drive declares subclass 0x06, the
 * SCSI transparent command set. Plenty of USB optical drives declare 0x02
 * (SFF-8020i / MMC) or 0x05 (SFF-8070i) instead, which is the same MMC
 * command set over the same Bulk-Only Transport -- the declaration differs,
 * not the behaviour. One of the two drives on this desk declares 0x06 and
 * the other 0x02, and only the first worked.
 *
 * Nothing downstream cares. Every CDB this project sends is MMC: READ TOC,
 * READ CD, TEST UNIT READY, REQUEST SENSE, START STOP UNIT. An ATAPI drive
 * answers all of them identically, which is why cd-info and cdparanoia talk
 * to both without noticing a difference.
 *
 * ---------------------------------------------------------------------
 * How this file gets in front of it, and why it is not a vendored copy
 * ---------------------------------------------------------------------
 * external/tinyusb_epx/README.md sets the rule: work around when you can,
 * vendor when you cannot. Vendoring msc_host.c would mean carrying 900
 * lines to change one predicate, re-vendoring it on every SDK bump, and
 * guarding it with another MD5. So:
 *
 *   - CMake compiles the SDK's msc_host.c with -Dmsch_open=msch_open_scsi_only.
 *     msch_open() is referenced exactly once upstream, in usbh.c's class
 *     driver table, and usbh.c is compiled without the define -- so the
 *     table now points here.
 *   - This file defines msch_open(). It hands an unmodified descriptor to
 *     the SDK's implementation for anything that is not an ATAPI BOT
 *     interface, so every other mass storage device behaves exactly as
 *     upstream, and for ATAPI it passes a patched *copy*.
 *
 * The copy matters. The descriptor usbh.c passes points into the live
 * enumeration buffer, which usbh.c then walks itself to find where this
 * interface ends. Editing that byte in place would work and would be a
 * trap: usbh.c would be parsing a descriptor we had rewritten underneath
 * it. Patching a copy leaves the buffer alone.
 *
 * msch_open() reads the interface descriptor, the endpoint descriptors
 * following it, and nothing else -- checked against 0.18.0, and the reason
 * a copy this small is faithful. If a future SDK makes it read further, the
 * build still compiles and the drive stops being claimed, which looks
 * exactly like the bug this fixes. The one-line guard below is what makes
 * that loud instead of silent.
 */

#include <string.h>

#include "tusb.h"
#include "class/msc/msc_host.h"

#include "msc_atapi.h"

/* The SDK's own msch_open(), renamed by the compile definition in CMake. */
bool msch_open_scsi_only(uint8_t rhport, uint8_t daddr,
                         tusb_desc_interface_t const *desc_itf, uint16_t max_len);

/* 9-byte interface descriptor + the endpoint descriptors msch_open() walks.
 * Two bulk endpoints is what BOT requires and all it looks at; the spare
 * room lets an interface that declares more still be copied whole. */
#define ATAPI_DESC_MAX 64u

static unsigned adapted_count;
static uint8_t  adapted_subclass;

unsigned msc_atapi_adapted(void)  { return adapted_count; }
uint8_t  msc_atapi_subclass(void) { return adapted_subclass; }

bool msch_open(uint8_t rhport, uint8_t daddr,
               tusb_desc_interface_t const *desc_itf, uint16_t max_len) {
    const uint8_t sub = desc_itf->bInterfaceSubClass;

    /* Anything that is not an ATAPI optical drive on Bulk-Only Transport
     * goes to the SDK untouched, including a well-behaved 0x06 drive. */
    if (desc_itf->bInterfaceClass != TUSB_CLASS_MSC ||
        desc_itf->bInterfaceProtocol != MSC_PROTOCOL_BOT ||
        (sub != MSC_SUBCLASS_SFF_MMC && sub != MSC_SUBCLASS_SFF)) {
        return msch_open_scsi_only(rhport, daddr, desc_itf, max_len);
    }

    const uint16_t drv_len =
        (uint16_t)(sizeof(tusb_desc_interface_t) +
                   desc_itf->bNumEndpoints * sizeof(tusb_desc_endpoint_t));
    if (drv_len > max_len || drv_len > ATAPI_DESC_MAX) {
        /* Refuse rather than truncate: a short copy would fail inside the
         * SDK's endpoint loop with no clue as to why. */
        TU_LOG1("msc_atapi: interface descriptor too large (%u bytes)\r\n",
                (unsigned)drv_len);
        return false;
    }

    /* Aligned, because the SDK reads it as a struct. */
    TU_ATTR_ALIGNED(4) uint8_t patched[ATAPI_DESC_MAX];
    memcpy(patched, desc_itf, drv_len);
    ((tusb_desc_interface_t *)(void *)patched)->bInterfaceSubClass = MSC_SUBCLASS_SCSI;

    const bool ok = msch_open_scsi_only(rhport, daddr,
                                        (const tusb_desc_interface_t *)(void *)patched,
                                        drv_len);
    if (ok) {
        adapted_count++;
        adapted_subclass = sub;
    } else {
        /* See the header comment: upstream refusing a descriptor we just
         * made acceptable means it is now checking something new. */
        TU_LOG1("msc_atapi: subclass 0x%02x patched to 0x06 and STILL refused;\r\n"
                "           msch_open() has changed. See src/msc_atapi.c.\r\n",
                (unsigned)sub);
    }
    return ok;
}
