#include "board_init.h"

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/psram.h"
#include "hardware/sync.h"

bool media_init_clock_and_psram(void) {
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
