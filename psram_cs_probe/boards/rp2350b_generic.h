/*
 * Minimal generic RP2350B (80-pin QFN, 48 GPIO) board header.
 *
 * Used instead of pico2.h so that GPIO 47 -- which only exists on the B
 * variant, and is the most common PSRAM chip select -- is included in the
 * probe. Deliberately declares NO PICO_DEFAULT_* pin assignments, so the
 * probe is free to wiggle GPIO 0, 8, 19 and 47 without the SDK considering
 * any of them reserved for a UART/I2C/SPI/LED default.
 */

// -----------------------------------------------------
// NOTE: THIS HEADER IS ALSO INCLUDED BY ASSEMBLER SO
//       SHOULD ONLY CONSIST OF PREPROCESSOR DIRECTIVES
// -----------------------------------------------------

#ifndef _BOARDS_RP2350B_GENERIC_H
#define _BOARDS_RP2350B_GENERIC_H

pico_board_cmake_set(PICO_PLATFORM, rp2350)

// For board detection
#define RP2350B_GENERIC

// --- RP2350 VARIANT ---
#define PICO_RP2350A 0

// --- FLASH ---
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

#endif
