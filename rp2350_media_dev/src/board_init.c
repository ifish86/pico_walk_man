#include "board_init.h"

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/psram.h"
#include "hardware/structs/powman.h"
#include "hardware/sync.h"
#include "hardware/uart.h"
#include <stdio.h>

/* True once media_stdio_early() has taken UART0 out of reset. */
static bool console_up;

bool media_init_clock_and_psram(void) {
    /* If a console is already up, let it finish sending before clk_peri moves
     * under it, or the last line out is garbled at the new divisor.
     *
     * Gated on console_up rather than attempted unconditionally: the targets
     * that do not call media_stdio_early() reach here with UART0 still held
     * in reset, and touching a peripheral in reset hangs the bus. Reading
     * UARTFR to see whether it is busy would itself be the fault. */
    if (console_up) {
        uart_tx_wait_blocking(uart_default);
    }

    set_sys_clock_pll(MEDIA_SYS_CLOCK_VCO_HZ,
                      MEDIA_SYS_CLOCK_POSTDIV1,
                      MEDIA_SYS_CLOCK_POSTDIV2);

    /* Both calls need interrupts off: psram_reinitialize() goes through
     * flash_start_xip(). psram_configure_params() must come after the clock
     * change because it reads clock_get_hz(clk_sys) to pick the divisor. */
    uint32_t ints = save_and_disable_interrupts();
    int rc = psram_configure_params(PICO_DEFAULT_PSRAM_MAX_FREQ,
                                    PICO_DEFAULT_PSRAM_MAX_SELECT,
                                    PICO_DEFAULT_PSRAM_MIN_DESELECT);
    if (rc == PICO_OK) {
        rc = psram_reinitialize();
    }
    restore_interrupts(ints);

    return rc == PICO_OK;
}

void media_stdio_early(void) {
    stdio_init_all();
    console_up = true;
    /* The debug probe's USB-serial bridge needs a moment after the UART comes
     * up, or the first line is lost -- which would defeat the purpose. */
    sleep_ms(100);

    /* Printed here rather than in each firmware's banner so every target
     * reports it without having to remember to. It is the first line out,
     * before the banner, because it describes how we got here. */
    uint32_t raw = 0;
    const char *cause = media_reset_cause(&raw);
    printf("\nreset     : %s  (CHIP_RESET %08lx)\n",
           cause, (unsigned long)raw);
}

void media_stdio_resync(void) {
    if (!console_up) {
        return; /* nothing to resync; the caller will bring stdio up itself */
    }
    /* Recomputes the divisor from the current clk_peri. Cheaper and less
     * disruptive than re-running stdio_init_all(), which would also try to
     * register the driver a second time. */
    uart_set_baudrate(uart_default, PICO_DEFAULT_UART_BAUD_RATE);
    sleep_ms(20);
}

const char *media_reset_cause(uint32_t *raw) {
    uint32_t r = powman_hw->chip_reset;
    if (raw != NULL) {
        *raw = r;
    }

    /*
     * Ordered by how much they matter, not by bit position: the two that
     * indicate a hardware problem are reported even if a benign flag is also
     * set, because these bits are read-only status and more than one can be
     * standing from different past resets.
     */
    if (r & POWMAN_CHIP_RESET_HAD_BOR_BITS) {
        return "BROWN-OUT (supply sagged below the threshold)";
    }
    if (r & POWMAN_CHIP_RESET_HAD_GLITCH_DETECT_BITS) {
        return "SUPPLY GLITCH (glitch detector fired)";
    }
    if (r & (POWMAN_CHIP_RESET_HAD_WATCHDOG_RESET_PSM_BITS |
             POWMAN_CHIP_RESET_HAD_WATCHDOG_RESET_SWCORE_BITS |
             POWMAN_CHIP_RESET_HAD_WATCHDOG_RESET_POWMAN_BITS |
             POWMAN_CHIP_RESET_HAD_WATCHDOG_RESET_POWMAN_ASYNC_BITS)) {
        return "watchdog timeout";
    }
    if (r & POWMAN_CHIP_RESET_HAD_RUN_LOW_BITS) {
        return "RUN pin pulled low (reset button)";
    }
    if (r & (POWMAN_CHIP_RESET_HAD_DP_RESET_REQ_BITS |
             POWMAN_CHIP_RESET_HAD_HZD_SYS_RESET_REQ_BITS |
             POWMAN_CHIP_RESET_HAD_RESCUE_BITS)) {
        return "debugger";
    }
    if (r & POWMAN_CHIP_RESET_HAD_SWCORE_PD_BITS) {
        return "switched-core powerdown";
    }
    if (r & POWMAN_CHIP_RESET_HAD_POR_BITS) {
        return "power-on";
    }
    return "unknown";
}
