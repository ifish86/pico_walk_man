/*
 * M4: I2S output.
 *
 * Acceptance: a 1 kHz sine plays cleanly through the DAC with zero
 * underruns over 10 minutes.
 *
 * Core 0 runs the console. Core 1 owns the audio path: it initialises the
 * PIO and DMA, owns DMA_IRQ_1, and fills half buffers from the tone
 * generator. That is the split M5 needs (project_proposal.md section 5), so
 * M4 builds it rather than taking a shortcut that would be thrown away.
 *
 * What "zero underruns" is actually testing here is the plumbing, not the
 * source: a tone generator never runs out of audio, so `starved` can only
 * be nonzero if `silence` was asked for, and `late` can only be nonzero if
 * core 1 failed to refill a half within 13.3 ms. Both must read 0.
 *
 * Before trusting any of this, check the DAC module's SCK pin is tied to
 * GND. It is the MCLK input, not a serial clock; floating, the module
 * typically outputs nothing or something unstable while looking correctly
 * wired. Some modules ground it with a solder bridge already --
 * docs/hardware.md.
 */
#include <stdio.h>
#include <string.h>

#include "hardware/clocks.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

#include "board_init.h"
#include "cd_audio.h"
#include "cd_ring.h"
#include "cd_tone.h"
#include "i2s.h"

/* The tone generator wants whole hertz; 44097 against the true 44097.222
 * puts the tone 5 ppm out, which is four orders of magnitude below what the
 * -63 ppm sample clock already contributes. */

#define DEFAULT_FREQ_HZ 1000u
#define DEFAULT_AMP_PCT 50u /* -6.0 dBFS */

#define PROGRESS_INTERVAL_MS 30000u

/* --- shared with core 1 ---------------------------------------------------
 * Core 0 writes these, core 1 reads them once per half buffer. Aligned
 * 32-bit stores are single-copy atomic on this core, so no lock is needed
 * and the worst case is that a change lands one half buffer (13.3 ms)
 * later than the console said so. */
static volatile uint32_t req_freq_hz = DEFAULT_FREQ_HZ;
static volatile uint32_t req_amp     = 0;
static volatile bool     req_silence = false;

static cd_tone_t tone;
static uint32_t  applied_freq;
static int32_t   applied_amp;

/*
 * Which channels carry the tone. Written by core 0, read by core 1 in the
 * fill callback; a single word, so no lock is needed and a torn read is not
 * possible. The only cost of core 1 seeing an old value is one 13.3 ms block
 * of the previous channel, which is inaudible against a 3-second listen.
 *
 * `both` is the default because every other test here wants it. Left or right
 * alone is what proves channel ordering, which identical channels cannot:
 * see cd_tone.h.
 */
static volatile unsigned req_chan = CD_TONE_CH_BOTH;

/* --- core 1: the audio path --- */

static bool __not_in_flash_func(tone_fill)(uint32_t *words, void *ctx) {
    (void)ctx;

    uint32_t freq = req_freq_hz;
    if (freq != applied_freq) {
        /* Retune without resetting the phase: a phase jump is a click. */
        cd_tone_set_freq(&tone, MEDIA_I2S_FS_HZ, freq);
        applied_freq = freq;
    }
    int32_t amp = (int32_t)req_amp;
    if (amp != applied_amp) {
        tone.amp = amp;
        applied_amp = amp;
    }

    if (req_silence) {
        /* Deliberate silence, so fill it here and report success. Returning
         * false would have the driver count a starved fill, and that
         * counter has to mean the source failed. */
        cd_audio_silence_i2s(words, MEDIA_I2S_HALF_WORDS);
        return true;
    }

    cd_tone_fill_i2s_ch(&tone, words, MEDIA_I2S_HALF_FRAMES, req_chan);
    return true;
}

static void core1_audio(void) {
    media_i2s_init(tone_fill, NULL);
    for (;;) {
        media_i2s_task();
    }
}

/* --- console ------------------------------------------------------------ */

#define LINE_MAX 64
static char   line[LINE_MAX];
static size_t line_len;

static bool     run_active;
static uint32_t run_deadline_ms;
static uint32_t run_next_progress_ms;
static uint32_t run_start_ms;
static uint32_t run_seconds;

static bool word_is(const char **p, const char *word) {
    const char *s = *p;
    /* Skip leading whitespace, as next_u32() does. Without this a second
     * keyword on a line never matches: after "chan" the cursor sits on the
     * space before "left". */
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    size_t n = strlen(word);
    if (strncmp(s, word, n) != 0) {
        return false;
    }
    if (s[n] != '\0' && s[n] != ' ' && s[n] != '\t') {
        return false;
    }
    *p = s + n;
    return true;
}

static bool next_u32(const char **p, uint32_t *out) {
    const char *s = *p;
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    if (*s < '0' || *s > '9') {
        return false;
    }
    uint32_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        s++;
    }
    *p = s;
    *out = v;
    return true;
}

static uint32_t amp_from_pct(uint32_t pct) {
    if (pct > 100u) {
        pct = 100u;
    }
    return (uint32_t)((CD_TONE_AMP_FULL * pct) / 100u);
}

static void print_help(void) {
    printf(
        "\ncommands:\n"
        "  help              this list\n"
        "  tone <hz>         set the tone frequency (phase is preserved)\n"
        "  amp <percent>     amplitude, 0..100 of full scale (50 = -6 dBFS)\n"
        "  chan <l|r|both>   which channel carries the tone (proves L/R order)\n"
        "  silence           output digital silence, clocks still running\n"
        "  on                resume the tone\n"
        "  fs                measure the frame rate since the last `fs`\n"
        "  stats             frames, starved fills, late fills\n"
        "  run <seconds>     timed test; `run 600` is the M4 criterion\n"
        "  stop              abort a timed test\n"
        "  reset             zero the counters\n\n");
}

static void print_stats(void) {
    media_i2s_stats_t s;
    media_i2s_get_stats(&s);

    uint64_t ms = (s.frames * 1000ull) / MEDIA_I2S_FS_HZ;
    printf("  frames played %llu  (%llu.%03llu s of audio)\n",
           (unsigned long long)s.frames,
           (unsigned long long)(ms / 1000u), (unsigned long long)(ms % 1000u));
    printf("  fills         %lu\n", (unsigned long)s.fills);
    printf("  starved       %lu  (source had nothing; silence substituted)\n",
           (unsigned long)s.starved);
    printf("  late          %lu  (refill missed its 13.3 ms slot)\n",
           (unsigned long)s.late);
    printf("  tone          %lu Hz at %lu/%d full scale%s\n",
           (unsigned long)req_freq_hz, (unsigned long)req_amp,
           CD_TONE_AMP_FULL, req_silence ? "  [silenced]" : "");
}

static void run_report(const char *why) {
    media_i2s_stats_t s;
    media_i2s_get_stats(&s);
    uint32_t elapsed_ms = to_ms_since_boot(get_absolute_time()) - run_start_ms;

    printf("\n--- I2S test report (%s) ---\n", why);
    printf("  elapsed       %lu.%03lu s of a requested %lu s\n",
           (unsigned long)(elapsed_ms / 1000u), (unsigned long)(elapsed_ms % 1000u),
           (unsigned long)run_seconds);
    print_stats();

    if (elapsed_ms > 0u) {
        /* Frames the DMA actually consumed over the wall clock: this is the
         * real frame rate, independent of what the dividers were meant to
         * produce. */
        uint32_t mhz = (uint32_t)((s.frames * 1000000ull) / (uint64_t)elapsed_ms);
        printf("  measured fs   %lu.%03lu Hz  (expected %lu.%03lu)\n",
               (unsigned long)(mhz / 1000u), (unsigned long)(mhz % 1000u),
               (unsigned long)(MEDIA_I2S_FS_MILLIHZ / 1000u),
               (unsigned long)(MEDIA_I2S_FS_MILLIHZ % 1000u));
    }

    if (s.starved == 0u && s.late == 0u) {
        printf("  zero underruns.\n");
    } else {
        printf("  UNDERRUNS: %lu starved, %lu late.\n",
               (unsigned long)s.starved, (unsigned long)s.late);
    }
    printf("\n");
}

static void run_line(void) {
    const char *p = line;
    uint32_t a;

    if (word_is(&p, "help")) {
        print_help();
    } else if (word_is(&p, "tone")) {
        if (next_u32(&p, &a) && a > 0u && a < MEDIA_I2S_FS_HZ / 2u) {
            req_freq_hz = a;
            printf("tone: %lu Hz\n", (unsigned long)a);
        } else {
            printf("usage: tone <1..%lu>\n", (unsigned long)(MEDIA_I2S_FS_HZ / 2u - 1u));
        }
    } else if (word_is(&p, "amp")) {
        if (next_u32(&p, &a) && a <= 100u) {
            req_amp = amp_from_pct(a);
            printf("amp: %lu%% of full scale (%lu)\n",
                   (unsigned long)a, (unsigned long)req_amp);
        } else {
            printf("usage: amp <0..100>\n");
        }
    } else if (word_is(&p, "chan")) {
        if (word_is(&p, "left") || word_is(&p, "l")) {
            req_chan = CD_TONE_CH_LEFT;
            printf("chan: LEFT only -- you should hear this in the left ear\n");
        } else if (word_is(&p, "right") || word_is(&p, "r")) {
            req_chan = CD_TONE_CH_RIGHT;
            printf("chan: RIGHT only -- you should hear this in the right ear\n");
        } else if (word_is(&p, "both") || word_is(&p, "b")) {
            req_chan = CD_TONE_CH_BOTH;
            printf("chan: both\n");
        } else {
            printf("usage: chan <left|right|both>\n");
        }
        req_silence = false;
    } else if (word_is(&p, "silence")) {
        req_silence = true;
        printf("silence: BCLK and LRCLK keep running\n");
    } else if (word_is(&p, "on")) {
        req_silence = false;
        printf("tone: on\n");
    } else if (word_is(&p, "fs")) {
        uint32_t mhz = media_i2s_measure_fs_millihz();
        if (mhz == 0u) {
            printf("fs: interval started; run `fs` again to measure\n");
        } else {
            printf("fs: %lu.%03lu Hz  (expected %lu.%03lu, nominal 44100)\n",
                   (unsigned long)(mhz / 1000u), (unsigned long)(mhz % 1000u),
                   (unsigned long)(MEDIA_I2S_FS_MILLIHZ / 1000u),
                   (unsigned long)(MEDIA_I2S_FS_MILLIHZ % 1000u));
        }
    } else if (word_is(&p, "stats")) {
        printf("\n");
        print_stats();
        printf("\n");
    } else if (word_is(&p, "run")) {
        if (next_u32(&p, &a) && a > 0u) {
            media_i2s_reset_stats();
            run_seconds = a;
            run_start_ms = to_ms_since_boot(get_absolute_time());
            run_deadline_ms = run_start_ms + a * 1000u;
            run_next_progress_ms = run_start_ms + PROGRESS_INTERVAL_MS;
            run_active = true;
            printf("run: %lu s, counters zeroed. Listen now.\n", (unsigned long)a);
        } else {
            printf("usage: run <seconds>\n");
        }
    } else if (word_is(&p, "stop")) {
        if (run_active) {
            run_active = false;
            run_report("stopped");
        } else {
            printf("no test running\n");
        }
    } else if (word_is(&p, "reset")) {
        media_i2s_reset_stats();
        printf("counters zeroed\n");
    } else if (line[0] != '\0') {
        printf("unknown command. `help` for the list.\n");
    }
}

static void run_task(void) {
    if (!run_active) {
        return;
    }
    uint32_t now = to_ms_since_boot(get_absolute_time());

    if ((int32_t)(now - run_next_progress_ms) >= 0) {
        run_next_progress_ms += PROGRESS_INTERVAL_MS;
        media_i2s_stats_t s;
        media_i2s_get_stats(&s);
        printf("run: %lu/%lu s, %llu frames, starved %lu, late %lu\n",
               (unsigned long)((now - run_start_ms) / 1000u),
               (unsigned long)run_seconds,
               (unsigned long long)s.frames,
               (unsigned long)s.starved, (unsigned long)s.late);
    }

    if ((int32_t)(now - run_deadline_ms) >= 0) {
        run_active = false;
        run_report("complete");
    }
}

static void console_task(void) {
    int c = getchar_timeout_us(0);
    while (c != PICO_ERROR_TIMEOUT) {
        if (c == '\r' || c == '\n') {
            if (line_len > 0) {
                line[line_len] = '\0';
                printf("\n");
                run_line();
                line_len = 0;
            }
            printf("> ");
        } else if ((c == 8 || c == 127) && line_len > 0) {
            line_len--;
            printf("\b \b");
        } else if (c >= 32 && c < 127 && line_len < LINE_MAX - 1) {
            line[line_len++] = (char)c;
            putchar(c);
        }
        c = getchar_timeout_us(0);
    }
}

/* --- main --- */

int main(void) {
    media_stdio_early();
    printf("\n\n=== M4: I2S output ===\n");
    printf("boot      : alive at %lu kHz; configuring clock and PSRAM...\n",
           (unsigned long)(clock_get_hz(clk_sys) / 1000u));

    bool psram_ok = media_init_clock_and_psram();
    media_stdio_resync();

    printf("sys clock : %lu kHz\n", (unsigned long)(clock_get_hz(clk_sys) / 1000u));
    printf("PSRAM     : %s\n", psram_ok ? "initialised" : "FAILED");

    printf("i2s pins  : DATA GPIO%d, BCLK GPIO%d, LRCLK GPIO%d\n",
           PICO_MEDIA_I2S_DATA_PIN, PICO_MEDIA_I2S_BCLK_PIN, PICO_MEDIA_I2S_LRCLK_PIN);
    printf("i2s clock : PIO divider %u (integer), %u cycles/frame\n",
           (unsigned)MEDIA_I2S_CLKDIV, (unsigned)MEDIA_I2S_PIO_CYCLES_PER_FRAME);
    printf("i2s rate  : %lu.%03lu Hz (%d ppm of 44100), BCLK %lu Hz, 64 fs\n",
           (unsigned long)(MEDIA_I2S_FS_MILLIHZ / 1000u),
           (unsigned long)(MEDIA_I2S_FS_MILLIHZ % 1000u),
           -63,
           (unsigned long)(MEDIA_SYS_CLOCK_HZ / MEDIA_I2S_CLKDIV / 2u));
    printf("buffers   : 2 x %u frames (%u words, %u bytes), %lu.%02lu ms each\n",
           (unsigned)MEDIA_I2S_HALF_FRAMES, (unsigned)MEDIA_I2S_HALF_WORDS,
           (unsigned)(MEDIA_I2S_HALF_WORDS * 4u),
           /* Hundredths of a millisecond: frames / fs_hz * 1000 ms * 100,
            * and fs is in millihertz, so the numerator is frames * 1e8. */
           (unsigned long)((MEDIA_I2S_HALF_FRAMES * 100000000ull / MEDIA_I2S_FS_MILLIHZ) / 100u),
           (unsigned long)((MEDIA_I2S_HALF_FRAMES * 100000000ull / MEDIA_I2S_FS_MILLIHZ) % 100u));

    /* The table needs sin(); build it on core 0 before core 1 starts, so no
     * floating point ever runs in the audio path. */
    cd_tone_table_init();
    req_amp = amp_from_pct(DEFAULT_AMP_PCT);
    cd_tone_init(&tone, MEDIA_I2S_FS_HZ, DEFAULT_FREQ_HZ, (int32_t)req_amp);
    applied_freq = DEFAULT_FREQ_HZ;
    applied_amp = (int32_t)req_amp;

    cd_ring_reset();

    multicore_launch_core1(core1_audio);
    sleep_ms(50);

    printf("audio     : core 1 running, %lu Hz tone at %u%% full scale\n",
           (unsigned long)DEFAULT_FREQ_HZ, (unsigned)DEFAULT_AMP_PCT);
    printf("\nIf the DAC is silent, check its SCK pin is tied to GND"
           " (docs/hardware.md).\n");
    print_help();
    printf("> ");

    for (;;) {
        console_task();
        run_task();
        tight_loop_contents();
    }
}
