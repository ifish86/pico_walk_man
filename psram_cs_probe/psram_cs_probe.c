/*
 * psram_cs_probe -- work out which GPIO is wired to the PSRAM chip select
 *                   (QMI XIP_CS1n) on an RP2350, and how big the PSRAM is.
 *
 * On RP2350 only a handful of GPIOs can be muxed to XIP_CS1n (pad function 9):
 *
 *     RP2350A (60-pin QFN, 30 GPIOs) : GPIO 0, 8, 19
 *     RP2350B (80-pin QFN, 48 GPIOs) : GPIO 0, 8, 19, 47
 *
 * The program drives each of those in turn as CS1n, issues the PSRAM
 * "Read ID" command (0x9F) on the QSPI bus, and prints the raw response.
 * An APS6404 / ISSI-style PSRAM answers with KGD = 0x5D, and the following
 * EID byte encodes the density.
 *
 * Output goes to USB CDC only: GPIO 0 is the default UART0 TX on most boards,
 * so probing it would corrupt a UART console.
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/flash.h"
#include "hardware/gpio.h"
#include "hardware/psram.h"
#include "hardware/sync.h"
#include "hardware/xip_cache.h"

#if LIB_PICO_STDIO_USB
#include "pico/stdio_usb.h"
#endif

#define PSRAM_READ_ID_CMD 0x9F
#define PSRAM_NOOP_CMD    0xFF

/* PSRAM lives in the second QMI window, immediately above the 16 MiB
 * reserved for chip select 0 (flash). */
#define PSRAM_XIP_BASE          (XIP_BASE + flash_devinfo_size_to_bytes(FLASH_DEVINFO_SIZE_MAX))
#define PSRAM_XIP_NOCACHE_BASE  (XIP_NOCACHE_NOALLOC_BASE + flash_devinfo_size_to_bytes(FLASH_DEVINFO_SIZE_MAX))

#if PICO_RP2350A
static const uint8_t cs_candidates[] = {0, 8, 19};
#define VARIANT_NAME "RP2350A (30 GPIOs)"
#else
static const uint8_t cs_candidates[] = {0, 8, 19, 47};
#define VARIANT_NAME "RP2350B (48 GPIOs)"
#endif

#define NUM_CANDIDATES count_of(cs_candidates)

typedef struct {
    uint8_t gpio;
    uint8_t id[8];   /* raw Read ID response: [0..3] command+address phase,
                      * [4] manufacturer ID, [5] KGD, [6..7] EID */
    size_t  size;    /* decoded size in bytes, 0 if no PSRAM answered */
} probe_result_t;

/*
 * Drive each candidate GPIO as XIP_CS1n in turn and capture the Read ID reply.
 *
 * All candidates are parked at GPIO_FUNC_NULL first. That matters: if the real
 * CS pin stays muxed to CS1n while a different pin is under test, the PSRAM
 * still sees the transaction and every pin looks like a hit.
 *
 * flash_do_cmd_cs() runs from SRAM and saves/restores the QMI state itself, so
 * it is safe to call with XIP live -- but interrupt handlers in flash are not,
 * hence the save_and_disable_interrupts(). Single core only; if the other core
 * is running from flash or PSRAM, use flash_safe_execute() instead.
 */
static void scan_cs_pins(probe_result_t *results) {
    gpio_function_t saved_func[NUM_CANDIDATES];
    uint saved_cs_gpio = flash_devinfo_get_cs_gpio(1);
    flash_devinfo_size_t saved_cs_size = flash_devinfo_get_cs_size(1);

    for (size_t i = 0; i < NUM_CANDIDATES; i++) {
        saved_func[i] = gpio_get_function(cs_candidates[i]);
        gpio_set_function(cs_candidates[i], GPIO_FUNC_NULL);
    }

    for (size_t i = 0; i < NUM_CANDIDATES; i++) {
        uint8_t gpio = cs_candidates[i];
        memset(&results[i], 0, sizeof(results[i]));
        results[i].gpio = gpio;

        flash_devinfo_set_cs_gpio(1, gpio);
        /* Any non-zero size makes the bootrom issue its XIP-exit sequence on CS1. */
        flash_devinfo_set_cs_size(1, FLASH_DEVINFO_SIZE_8K);
        gpio_set_function(gpio, GPIO_FUNC_XIP_CS1);

        /* Must be on the stack, not a flash .rodata const: flash_do_cmd_cs()
         * reads this buffer while XIP is turned off. */
        uint8_t tx[8] = {
            PSRAM_READ_ID_CMD, PSRAM_NOOP_CMD, PSRAM_NOOP_CMD, PSRAM_NOOP_CMD,
            PSRAM_NOOP_CMD,    PSRAM_NOOP_CMD, PSRAM_NOOP_CMD, PSRAM_NOOP_CMD
        };
        uint8_t rx[8] = {0};

        uint32_t ints = save_and_disable_interrupts();
        flash_do_cmd_cs(tx, rx, sizeof(tx), 1);
        restore_interrupts(ints);

        gpio_set_function(gpio, GPIO_FUNC_NULL);

        memcpy(results[i].id, rx, sizeof(rx));
        results[i].size = psram_eid_to_size(rx[5], rx[6]);
    }

    /* Put everything back the way the runtime left it. */
    for (size_t i = 0; i < NUM_CANDIDATES; i++) {
        gpio_set_function(cs_candidates[i], saved_func[i]);
    }
    flash_devinfo_set_cs_gpio(1, saved_cs_gpio);
    flash_devinfo_set_cs_size(1, saved_cs_size);
}

/*
 * Write a unique marker every 64 KiB and read it back through the uncached
 * alias. Catches dead memory, and also catches a wrong size guess: if the
 * detected size is larger than the chip, the high markers alias onto the low
 * ones and the comparison fails.
 */
static bool psram_marker_test(size_t size) {
    volatile uint32_t *wr = (volatile uint32_t *)PSRAM_XIP_BASE;
    volatile uint32_t *rd = (volatile uint32_t *)PSRAM_XIP_NOCACHE_BASE;
    const size_t stride = (64 * 1024) / sizeof(uint32_t);
    const size_t words = size / sizeof(uint32_t);
    bool ok = true;
    int reported = 0;

    for (size_t i = 0; i < words; i += stride) {
        wr[i] = 0xA5000000u ^ (uint32_t)i;
    }
    xip_cache_clean_all();   /* push the write-back cache out to the chip */

    for (size_t i = 0; i < words; i += stride) {
        uint32_t want = 0xA5000000u ^ (uint32_t)i;
        uint32_t got = rd[i];
        if (got != want) {
            ok = false;
            if (reported++ < 4) {
                printf("    mismatch at +0x%08x: wrote 0x%08x, read 0x%08x\n",
                       (unsigned)(i * sizeof(uint32_t)), want, got);
            }
        }
    }
    return ok;
}

static void print_report(const probe_result_t *results) {
    printf("\n");
    printf("=============================================================\n");
    printf(" RP2350 PSRAM chip-select probe\n");
    printf("=============================================================\n");
    printf("Board            : %s\n", PICO_BOARD);
    printf("Chip variant     : %s\n", VARIANT_NAME);
    printf("sys clock        : %.1f MHz\n", clock_get_hz(clk_sys) / 1e6);
#ifdef PICO_PSRAM_CS_PIN
    printf("PICO_PSRAM_CS_PIN: %d (from board header / CMake)\n", PICO_PSRAM_CS_PIN);
#else
    printf("PICO_PSRAM_CS_PIN: not defined\n");
#endif
    printf("Auto-detect      : PICO_AUTO_DETECT_PSRAM=%d\n", PICO_AUTO_DETECT_PSRAM);

    printf("\n-- What the SDK runtime init found at boot --------------------\n");
    if (psram_is_available()) {
        size_t sz = psram_get_size();
        printf("psram_is_available : yes\n");
        printf("CS GPIO            : %u\n", flash_devinfo_get_cs_gpio(1));
        printf("size               : %u bytes (%u MiB)\n",
               (unsigned)sz, (unsigned)(sz / (1024 * 1024)));
        printf("mapped at          : 0x%08x .. 0x%08x\n",
               (unsigned)PSRAM_XIP_BASE, (unsigned)(PSRAM_XIP_BASE + sz - 1));
    } else {
        printf("psram_is_available : no (runtime init did not bring PSRAM up)\n");
    }

    printf("\n-- Read ID (0x9F) on every XIP_CS1n-capable GPIO -------------\n");
    printf("GPIO   MFID  KGD   EID         verdict\n");
    const probe_result_t *hit = NULL;
    int hits = 0;
    for (size_t i = 0; i < NUM_CANDIDATES; i++) {
        const probe_result_t *r = &results[i];
        printf(" %-5u  0x%02x  0x%02x  0x%02x 0x%02x   ",
               r->gpio, r->id[4], r->id[5], r->id[6], r->id[7]);
        if (r->size) {
            printf("PSRAM found, %u MiB  <<<<\n", (unsigned)(r->size / (1024 * 1024)));
            hit = r;
            hits++;
        } else if (r->id[5] == 0xff || r->id[5] == 0x00) {
            printf("no response\n");
        } else {
            printf("something answered, but KGD != 0x%02x\n", PICO_DEFAULT_PSRAM_ID);
        }
    }

    printf("\n-- Conclusion ------------------------------------------------\n");
    if (hits == 1) {
        printf("PSRAM chip select is GPIO %u, %u MiB.\n",
               hit->gpio, (unsigned)(hit->size / (1024 * 1024)));
        printf("\nPut this in your board header (or add as CMake defines):\n");
        printf("    #define PICO_PSRAM_CS_PIN %u\n", hit->gpio);
        printf("    #define PICO_PSRAM_SIZE_BYTES (%u * 1024 * 1024)\n",
               (unsigned)(hit->size / (1024 * 1024)));
    } else if (hits > 1) {
        printf("%d pins answered. Unexpected -- is something else on the QSPI\n", hits);
        printf("bus answering, or are two of these pins shorted together?\n");
    } else {
        printf("No PSRAM answered on any XIP_CS1n-capable GPIO.\n");
        printf("Things to check:\n");
        printf("  * is PSRAM actually fitted on this board?\n");
        printf("  * is this an RP2350A build on RP2350B hardware? GPIO 47 is\n");
        printf("    only probed when PICO_RP2350A is 0 -- rebuild with an\n");
        printf("    RP2350B board header. (This build: %s)\n", VARIANT_NAME);
        printf("  * a non-APS6404 chip may use a different KGD than 0x%02x;\n",
               PICO_DEFAULT_PSRAM_ID);
        printf("    the raw bytes above show whether anything replied at all.\n");
    }

    if (psram_is_available()) {
        size_t sz = psram_get_size();
        printf("\n-- Memory test (marker every 64 KiB over %u MiB) --------------\n",
               (unsigned)(sz / (1024 * 1024)));
        bool ok = psram_marker_test(sz);
        printf("%s\n", ok ? "PASS: PSRAM reads back correctly at the detected size."
                          : "FAIL: see mismatches above (bad timing, or size too large).");
    }
    printf("=============================================================\n");
}

int main(void) {
    stdio_init_all();

#if LIB_PICO_STDIO_USB
    /* Wait up to 3 s for a host to open the CDC port. */
    for (int i = 0; i < 300 && !stdio_usb_connected(); i++) {
        sleep_ms(10);
    }
    sleep_ms(100);
#endif

    probe_result_t results[NUM_CANDIDATES];
    scan_cs_pins(results);

    for (;;) {
        print_report(results);
        sleep_ms(5000);
    }
}
