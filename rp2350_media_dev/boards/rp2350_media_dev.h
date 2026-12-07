/*
 * Board header for RP2350_Media_Dev.
 *
 * All board pin assignments live here; see docs/project_proposal.md section 3.
 * Never add magic pin numbers to source files.
 *
 * NOTE: GPIO47 is the PSRAM chip select (QMI CS1n, verified on hardware with
 * a Read ID probe: AP Memory APS6404, MFID 0x0d, KGD 0x5d, 8 MiB).
 * Never configure it for anything else, and never use J4 pin 26.
 */

// -----------------------------------------------------
// NOTE: THIS HEADER IS ALSO INCLUDED BY ASSEMBLER SO
//       SHOULD ONLY CONSIST OF PREPROCESSOR DIRECTIVES
// -----------------------------------------------------

#ifndef _BOARDS_RP2350_MEDIA_DEV_H
#define _BOARDS_RP2350_MEDIA_DEV_H

pico_board_cmake_set(PICO_PLATFORM, rp2350)

// For board detection
#define RP2350_MEDIA_DEV

// --- RP2350 VARIANT: B, 80-pin QFN, 48 GPIO ---
#define PICO_RP2350A 0

// --- CONSOLE UART ---
// UART0 to the debug probe; both SW5 switches must be set to UART.
// With native USB in host mode there is no USB serial, so this is the only log sink.
#ifndef PICO_DEFAULT_UART
#define PICO_DEFAULT_UART 0
#endif
#ifndef PICO_DEFAULT_UART_TX_PIN
#define PICO_DEFAULT_UART_TX_PIN 0
#endif
#ifndef PICO_DEFAULT_UART_RX_PIN
#define PICO_DEFAULT_UART_RX_PIN 1
#endif

// --- I2C: display on J9 (and the M1 OLED footprint, same bus) ---
// Pullups come from the display module.
#ifndef PICO_DEFAULT_I2C
#define PICO_DEFAULT_I2C 1
#endif
#ifndef PICO_DEFAULT_I2C_SDA_PIN
#define PICO_DEFAULT_I2C_SDA_PIN 2
#endif
#ifndef PICO_DEFAULT_I2C_SCL_PIN
#define PICO_DEFAULT_I2C_SCL_PIN 3
#endif

// --- I2S to the PCM5102A DAC module, 3-wire (no MCLK) ---
// LRCLK must stay BCLK + 1: the PIO program side-sets both from a
// 2-bit contiguous side-set base at BCLK.
//
// Only these three signals are driven. The module's fourth digital pin, SCK,
// is its system clock (MCLK) INPUT and is tied to GND on the board so the
// PCM5102A runs from its internal PLL off BCK -- it is deliberately not a
// GPIO here. The module is hardware-strapped, so there is no I2C setup.
// See docs/hardware.md.
#ifndef PICO_MEDIA_I2S_DATA_PIN
#define PICO_MEDIA_I2S_DATA_PIN 9
#endif
#ifndef PICO_MEDIA_I2S_BCLK_PIN
#define PICO_MEDIA_I2S_BCLK_PIN 10
#endif
#ifndef PICO_MEDIA_I2S_LRCLK_PIN
#define PICO_MEDIA_I2S_LRCLK_PIN 11
#endif

// --- USB port mux (FSUSB42) ---
// Low = USB-C device port J1, high = USB-A host port J2.
// 5k1 pulldown, so the power-on default is the USB-C device port.
// Must be driven high before tuh_init().
#ifndef PICO_USB_MUX
#define PICO_USB_MUX 39
#endif
#ifndef PICO_USB_MUX_HOST_LEVEL
#define PICO_USB_MUX_HOST_LEVEL 1
#endif

// --- PSRAM: AP Memory APS6404, QMI CS1 ---
// PICO_PSRAM_SIZE_BYTES must also reach CMake: the PSRAM linker region
// (pico_psram_region.ld, ORIGIN 0x11000000) is generated from the CMake
// variable, which is what makes __uninitialized_psram usable.
#ifndef PICO_PSRAM_CS_PIN
#define PICO_PSRAM_CS_PIN 47
#endif
pico_board_cmake_set_default(PICO_PSRAM_SIZE_BYTES, (8 * 1024 * 1024))
#ifndef PICO_PSRAM_SIZE_BYTES
#define PICO_PSRAM_SIZE_BYTES (8 * 1024 * 1024)
#endif

// --- FLASH: assume 4 MB ---
#define PICO_BOOT_STAGE2_CHOOSE_W25Q080 1

#ifndef PICO_FLASH_SPI_CLKDIV
#define PICO_FLASH_SPI_CLKDIV 2
#endif

pico_board_cmake_set_default(PICO_FLASH_SIZE_BYTES, (4 * 1024 * 1024))
#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES (4 * 1024 * 1024)
#endif

pico_board_cmake_set_default(PICO_RP2350_A2_SUPPORTED, 1)
#ifndef PICO_RP2350_A2_SUPPORTED
#define PICO_RP2350_A2_SUPPORTED 1
#endif

// NOTE: no PICO_DEFAULT_LED_PIN. The core module's LED pin is not recorded in
// docs/hardware.md; define it here once known and main.c will blink it.

#endif
