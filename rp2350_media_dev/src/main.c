/*
 * M0 bring-up: PSRAM fill / verify / throughput test on RP2350_Media_Dev.
 *
 * Acceptance (docs/project_proposal.md section 8): blink and PSRAM test pass
 * on hardware. Console is UART0 via the debug probe -- there is no USB serial
 * because the native USB port is reserved for host mode.
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/psram.h"
#include "hardware/sync.h"
#include "hardware/xip_cache.h"

#include "cd_audio.h"
#include "cd_msf.h"
#include "cd_ring.h"

/* 152.4 MHz: VCO 1524 MHz (12 MHz x 127), post dividers 5 and 2.
 * Chosen so that an integer PIO divider of 27, at 2 cycles per BCLK, gives
 * BCLK 2.8222 MHz and fs 44,097.2 Hz (-63 ppm of 44.1 kHz). An integer
 * divider keeps BCLK free of fractional-divider jitter, which matters because
 * the PCM5102A recovers its clocks from BCLK with no MCLK (its SCK pin is
 * tied to GND, selecting the internal PLL).
 * See docs/project_proposal.md section 7. */
#define SYS_CLOCK_VCO_HZ   (1524 * MHZ)
#define SYS_CLOCK_POSTDIV1 5
#define SYS_CLOCK_POSTDIV2 2

/* Position-dependent so that an over-reported PSRAM size, which would alias
 * high addresses onto low ones, fails verification instead of passing. */
static inline uint32_t pattern_for(uint32_t word_index) {
    return (word_index * 2654435761u) ^ 0xa5a5a5a5u;
}

static bool psram_retune_for_current_clock(void) {
    /* Both calls must happen with interrupts off and before core 1 is
     * launched: psram_reinitialize() goes through flash_start_xip(), so no
     * flash or PSRAM access may be in flight. */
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

static void report_environment(void) {
    printf("\n");
    printf("=============================================================\n");
    printf(" RP2350_Media_Dev -- M0 bring-up\n");
    printf("=============================================================\n");
    printf("board          : %s\n", PICO_BOARD);
    printf("sys clock      : %u kHz (target %u kHz)\n",
           (unsigned)(clock_get_hz(clk_sys) / 1000u),
           (unsigned)(SYS_CLOCK_VCO_HZ / (SYS_CLOCK_POSTDIV1 * SYS_CLOCK_POSTDIV2) / 1000u));
    printf("flash          : %u KiB (assumed)\n", (unsigned)(PICO_FLASH_SIZE_BYTES / 1024u));
    printf("PSRAM CS pin   : GPIO%d\n", PICO_PSRAM_CS_PIN);
    printf("PSRAM          : %s", psram_is_available() ? "available" : "NOT AVAILABLE");
    if (psram_is_available()) {
        printf(", %u KiB, runtime CS GPIO%u\n",
               (unsigned)(psram_get_size() / 1024u), flash_devinfo_get_cs_gpio(1));
    } else {
        printf("\n");
    }

    char mmss[8];
    cd_format_mmss(CD_RING_SECTORS, mmss, sizeof(mmss));
    printf("ring           : %u sectors, %u KiB, %s of audio\n",
           (unsigned)CD_RING_SECTORS,
           (unsigned)((size_t)CD_RING_SECTORS * CD_SECTOR_BYTES / 1024u), mmss);
    printf("I2S pins       : DATA GPIO%d, BCLK GPIO%d, LRCLK GPIO%d\n",
           PICO_MEDIA_I2S_DATA_PIN, PICO_MEDIA_I2S_BCLK_PIN, PICO_MEDIA_I2S_LRCLK_PIN);
    printf("USB mux pin    : GPIO%d (untouched at M0; M1 drives it high for host)\n",
           PICO_USB_MUX);
}

/* Write a position-dependent pattern over the whole ring store, then read it
 * back with the cache emptied in between so the reads really come from PSRAM.
 * Returns the number of mismatching words. */
static uint32_t psram_pattern_test(void) {
    size_t bytes = 0;
    uint8_t *base = cd_ring_storage(&bytes);
    uint32_t *words = (uint32_t *)base;
    size_t n = bytes / sizeof(uint32_t);

    printf("\n-- PSRAM pattern test ----------------------------------------\n");
    printf("region         : %p .. %p (%u KiB, %u words)\n",
           (void *)base, (void *)(base + bytes - 1),
           (unsigned)(bytes / 1024u), (unsigned)n);

    if (!psram_check_address(base + bytes - 1)) {
        printf("FAIL: the ring does not fit in the PSRAM the SDK detected.\n");
        return 1;
    }

    uint64_t t0 = time_us_64();
    for (size_t i = 0; i < n; i++) {
        words[i] = pattern_for((uint32_t)i);
    }
    xip_cache_clean_all(); /* push the write-back cache out to the chip */
    uint64_t t1 = time_us_64();

    /* Clean first, then invalidate: invalidating alone would discard dirty
     * lines. After this the reads below must fetch from PSRAM. */
    xip_cache_invalidate_all();

    uint64_t t2 = time_us_64();
    uint32_t bad = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t want = pattern_for((uint32_t)i);
        uint32_t got = words[i];
        if (got != want) {
            if (bad < 8) {
                printf("  mismatch at +0x%08x: wrote 0x%08x, read 0x%08x\n",
                       (unsigned)(i * sizeof(uint32_t)), (unsigned)want,
                       (unsigned)got);
            }
            bad++;
        }
    }
    uint64_t t3 = time_us_64();

    /* kB/s with no floating point: bytes/1024 * 1e6 / us. */
    unsigned wr_kbs = (unsigned)(((uint64_t)bytes * 1000000u) / 1024u / (t1 - t0));
    unsigned rd_kbs = (unsigned)(((uint64_t)bytes * 1000000u) / 1024u / (t3 - t2));
    printf("write+flush    : %u ms, %u kB/s\n", (unsigned)((t1 - t0) / 1000u), wr_kbs);
    printf("read+verify    : %u ms, %u kB/s\n", (unsigned)((t3 - t2) / 1000u), rd_kbs);
    printf("%s\n", bad == 0 ? "PASS: every word read back correctly."
                            : "FAIL: see mismatches above.");
    return bad;
}

/* Push synthetic sectors through the ring and check the I2S words that come
 * back out, so the PSRAM path and the 64 fs word layout are both exercised. */
static uint32_t cd_ring_smoke_test(void) {
    printf("\n-- cd_ring smoke test ----------------------------------------\n");
    cd_ring_reset();

    static uint8_t sector[CD_SECTOR_BYTES];
    static uint32_t i2s[CD_WORDS_PER_SECTOR];
    uint32_t bad = 0;
    const uint32_t rounds = 8;

    for (uint32_t r = 0; r < rounds; r++) {
        /* Frame i of round r: left = r*1000+i, right = ~left. */
        for (uint32_t i = 0; i < CD_FRAMES_PER_SECTOR; i++) {
            uint16_t l = (uint16_t)(r * 1000u + i);
            uint16_t rr = (uint16_t)~l;
            sector[i * 4 + 0] = (uint8_t)(l & 0xff);
            sector[i * 4 + 1] = (uint8_t)(l >> 8);
            sector[i * 4 + 2] = (uint8_t)(rr & 0xff);
            sector[i * 4 + 3] = (uint8_t)(rr >> 8);
        }
        if (!cd_ring_push(sector)) {
            printf("  FAIL: push refused at round %u\n", (unsigned)r);
            bad++;
        }
    }

    if (cd_ring_level() != rounds) {
        printf("  FAIL: level is %u, expected %u\n",
               (unsigned)cd_ring_level(), (unsigned)rounds);
        bad++;
    }

    for (uint32_t r = 0; r < rounds; r++) {
        if (!cd_ring_pop_i2s(i2s)) {
            printf("  FAIL: pop refused at round %u\n", (unsigned)r);
            bad++;
            continue;
        }
        for (uint32_t i = 0; i < CD_FRAMES_PER_SECTOR; i++) {
            uint32_t want_l = (uint32_t)(uint16_t)(r * 1000u + i) << 16;
            uint32_t want_r = (uint32_t)(uint16_t)~(uint16_t)(r * 1000u + i) << 16;
            if (i2s[i * 2] != want_l || i2s[i * 2 + 1] != want_r) {
                if (bad < 8) {
                    printf("  FAIL: round %u frame %u: got 0x%08x/0x%08x,"
                           " want 0x%08x/0x%08x\n",
                           (unsigned)r, (unsigned)i,
                           (unsigned)i2s[i * 2], (unsigned)i2s[i * 2 + 1],
                           (unsigned)want_l, (unsigned)want_r);
                }
                bad++;
                break;
            }
        }
    }

    if (cd_ring_pop_i2s(i2s)) {
        printf("  FAIL: pop succeeded on an empty ring\n");
        bad++;
    }

    cd_ring_stats_t st;
    cd_ring_get_stats(&st);
    printf("stats          : pushed %lu, popped %lu, drops %lu, underruns %lu\n",
           (unsigned long)st.pushed, (unsigned long)st.popped,
           (unsigned long)st.drops, (unsigned long)st.underruns);
    /* The one refused pop above is the expected underrun. */
    printf("%s\n", bad == 0 ? "PASS: sectors survive the round trip through PSRAM."
                            : "FAIL: see above.");
    cd_ring_reset();
    return bad;
}

int main(void) {
    /* Clock first, then retune PSRAM for it, then open the console: the UART
     * divisors are derived from clk_peri, so stdio must come after the change. */
    set_sys_clock_pll(SYS_CLOCK_VCO_HZ, SYS_CLOCK_POSTDIV1, SYS_CLOCK_POSTDIV2);
    bool psram_retuned = psram_retune_for_current_clock();

    stdio_init_all();
    sleep_ms(200); /* let the probe's UART settle before the banner */

    report_environment();
    printf("PSRAM retune   : %s\n", psram_retuned ? "ok" : "FAILED");

    uint32_t failures = 0;
    if (!psram_is_available() || !psram_retuned) {
        printf("\nSkipping PSRAM tests: PSRAM is not usable.\n");
        failures++;
    } else {
        failures += psram_pattern_test();
        failures += cd_ring_smoke_test();
    }

    printf("\n-- M0 result -------------------------------------------------\n");
    printf("%s\n", failures == 0 ? "M0 PASS" : "M0 FAIL");
    printf("=============================================================\n");

#ifdef PICO_DEFAULT_LED_PIN
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
#else
    printf("note: no PICO_DEFAULT_LED_PIN in the board header, so the blink\n"
           "      half of M0 is the heartbeat line below. Add the core\n"
           "      module's LED pin to boards/rp2350_media_dev.h to enable it.\n");
#endif

    /* Heartbeat: proves the firmware is alive and the clock is stable. */
    uint32_t beat = 0;
    for (;;) {
#ifdef PICO_DEFAULT_LED_PIN
        gpio_put(PICO_DEFAULT_LED_PIN, beat & 1u);
#endif
        if ((beat % 10u) == 0u) {
            printf("alive %u: sys %u kHz, ring %u/%u sectors\n",
                   (unsigned)beat, (unsigned)(clock_get_hz(clk_sys) / 1000u),
                   (unsigned)cd_ring_level(), (unsigned)cd_ring_usable());
        }
        beat++;
        sleep_ms(500);
    }
}
