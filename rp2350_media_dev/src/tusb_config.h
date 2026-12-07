/*
 * TinyUSB configuration: USB HOST with the Mass Storage class driver.
 *
 * The RP2350's native USB controller is the only root hub port, and the
 * FSUSB42 mux must already be switched to the USB-A socket (GPIO39 high)
 * before tuh_init(). See docs/project_proposal.md section 6.
 *
 * CFG_TUSB_MCU and CFG_TUSB_OS arrive as compile definitions from the SDK's
 * tinyusb family CMake (OPT_MCU_RP2040 / OPT_OS_PICO), so they are only
 * defaulted here, never overridden.
 */
#ifndef _TUSB_CONFIG_H
#define _TUSB_CONFIG_H

#ifndef CFG_TUSB_MCU
#error CFG_TUSB_MCU must be defined -- link tinyusb_host so the SDK sets it
#endif

#ifndef CFG_TUSB_OS
#define CFG_TUSB_OS OPT_OS_PICO
#endif

#ifndef CFG_TUSB_DEBUG
#define CFG_TUSB_DEBUG 0
#endif

/* Buffers the controller touches. No cache maintenance needed on RP2350 for
 * SRAM, but keep the alignment the stack expects. */
#ifndef CFG_TUH_MEM_SECTION
#define CFG_TUH_MEM_SECTION
#endif
#ifndef CFG_TUH_MEM_ALIGN
#define CFG_TUH_MEM_ALIGN __attribute__((aligned(4)))
#endif

#define CFG_TUH_ENABLED   1
#define CFG_TUH_MAX_SPEED OPT_MODE_FULL_SPEED /* RP2350 native USB is FS only */

/* Hub support is on because section 9 expects a powered hub to be the
 * workaround if the unlimited USB-A VBUS rail browns out on drive spin-up. */
#define CFG_TUH_HUB        1
#define CFG_TUH_DEVICE_MAX (3 * CFG_TUH_HUB + 1)

#define CFG_TUH_ENUMERATION_BUFSIZE 256
#define CFG_TUH_ENDPOINT_MAX        8
#define CFG_TUH_API_EDPT_XFER       1

#define CFG_TUH_MSC    1
#define CFG_TUH_CDC    0
#define CFG_TUH_HID    0
#define CFG_TUH_MIDI   0
#define CFG_TUH_VENDOR 0

#endif
