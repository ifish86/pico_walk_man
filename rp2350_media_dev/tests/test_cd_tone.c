/* Host tests for cd_tone: the M4 test-tone generator. */
#include <stdbool.h>
#include <math.h>
#include <string.h>

#include "cd_audio.h"
#include "cd_tone.h"
#include "test_util.h"

#define FS 44097u

/* Not C11; see cd_tone.c. */
#define TWO_PI 6.283185307179586476925286766559

/* --- the table ----------------------------------------------------------- */

static void test_table(void) {
    cd_tone_table_init();

    /* Every entry within one LSB of a correctly rounded sine. */
    int worst = 0;
    for (uint32_t i = 0; i < CD_TONE_TABLE_LEN; i++) {
        double want = sin(TWO_PI * (double)i / (double)CD_TONE_TABLE_LEN)
                      * (double)CD_TONE_AMP_FULL;
        int got = cd_tone_table_entry(i);
        int err = got - (int)lround(want);
        if (err < 0) {
            err = -err;
        }
        if (err > worst) {
            worst = err;
        }
    }
    CHECK(worst <= 1);

    /* Landmarks. */
    CHECK_EQ(cd_tone_table_entry(0), 0);
    CHECK_EQ(cd_tone_table_entry(CD_TONE_TABLE_LEN / 2u), 0);
    CHECK_EQ(cd_tone_table_entry(CD_TONE_TABLE_LEN / 4u), CD_TONE_AMP_FULL);
    CHECK_EQ(cd_tone_table_entry(3u * CD_TONE_TABLE_LEN / 4u), -CD_TONE_AMP_FULL);

    /* Odd symmetry, and index wrapping. */
    for (uint32_t i = 1; i < CD_TONE_TABLE_LEN / 2u; i += 37u) {
        CHECK_EQ(cd_tone_table_entry(i), -cd_tone_table_entry(i + CD_TONE_TABLE_LEN / 2u));
    }
    CHECK_EQ(cd_tone_table_entry(CD_TONE_TABLE_LEN + 5u), cd_tone_table_entry(5u));

    /* Idempotent: a second init must not change anything. */
    int before = cd_tone_table_entry(123u);
    cd_tone_table_init();
    CHECK_EQ(cd_tone_table_entry(123u), before);
}

/* --- phase increment ----------------------------------------------------- */

static void test_phase_inc(void) {
    /* A full turn is 2^32, so inc = freq / fs of that. */
    CHECK_EQ(cd_tone_phase_inc(FS, 0u), 0u);
    CHECK_EQ(cd_tone_phase_inc(FS, 1000u), (uint32_t)((1000ull << 32) / FS));

    /* fs/2 is exactly a quarter turn per frame... no: half a turn. */
    CHECK_EQ(cd_tone_phase_inc(44100u, 22050u), 0x80000000u);
    CHECK_EQ(cd_tone_phase_inc(44100u, 11025u), 0x40000000u);

    /* Degenerate inputs must not wrap or divide by zero. */
    CHECK_EQ(cd_tone_phase_inc(0u, 1000u), 0u);
    CHECK_EQ(cd_tone_phase_inc(44100u, 44100u), 0xffffffffu);
    CHECK_EQ(cd_tone_phase_inc(44100u, 100000u), 0xffffffffu);

    /* Monotonic in frequency. */
    uint32_t prev = 0;
    for (uint32_t f = 100u; f < 20000u; f += 311u) {
        uint32_t inc = cd_tone_phase_inc(FS, f);
        CHECK(inc > prev);
        prev = inc;
    }
}

/* --- waveform accuracy --------------------------------------------------- */

static void test_waveform(void) {
    cd_tone_t t;
    cd_tone_init(&t, FS, 1000u, CD_TONE_AMP_FULL);

    /* A tone always starts at zero, so switching it on is not a step. */
    CHECK_EQ(t.phase, 0u);

    /* Compare 20000 samples against sin(), tracking the worst error. The
     * generator uses a 2048-entry table with linear interpolation, so the
     * error should stay a handful of LSBs out of 32767 -- about -80 dB,
     * well under the 16-bit noise floor. */
    double inc_turns = (double)cd_tone_phase_inc(FS, 1000u) / 4294967296.0;
    int worst = 0;
    double sumsq_err = 0.0, sumsq_sig = 0.0;
    for (uint32_t n = 0; n < 20000u; n++) {
        double want = sin(TWO_PI * inc_turns * (double)n) * (double)CD_TONE_AMP_FULL;
        int got = cd_tone_next(&t);
        double err = (double)got - want;
        sumsq_err += err * err;
        sumsq_sig += want * want;
        int e = (int)lround(err);
        if (e < 0) {
            e = -e;
        }
        if (e > worst) {
            worst = e;
        }
    }
    CHECK(worst <= 8);

    /* Error power at least 70 dB below the signal. */
    double snr_db = 10.0 * log10(sumsq_sig / sumsq_err);
    CHECK(snr_db > 70.0);
    printf("  (sine: worst error %d LSB of %d, SNR %.1f dB)\n",
           worst, CD_TONE_AMP_FULL, snr_db);
}

static void test_no_dc(void) {
    /* 1000 Hz at 44100 is exactly 10 cycles per 441 frames, so a whole
     * number of periods must sum to ~0. Any DC offset here would be a
     * rounding bias, which is audible as a thump when a tone starts. */
    cd_tone_t t;
    cd_tone_init(&t, 44100u, 1000u, CD_TONE_AMP_FULL);
    long long sum = 0;
    for (uint32_t n = 0; n < 441u * 20u; n++) {
        sum += cd_tone_next(&t);
    }
    CHECK(sum > -200 && sum < 200);
    printf("  (DC over 200 cycles at full scale: %lld of %d peak)\n",
           sum, CD_TONE_AMP_FULL);
}

static void test_amplitude(void) {
    cd_tone_t t;

    /* Silent. */
    cd_tone_init(&t, FS, 1000u, 0);
    for (uint32_t n = 0; n < 500u; n++) {
        CHECK_EQ(cd_tone_next(&t), 0);
    }

    /* Full scale reaches close to full scale and never exceeds it. */
    cd_tone_init(&t, FS, 1000u, CD_TONE_AMP_FULL);
    int peak = 0, trough = 0;
    for (uint32_t n = 0; n < 4410u; n++) {
        int s = cd_tone_next(&t);
        if (s > peak) {
            peak = s;
        }
        if (s < trough) {
            trough = s;
        }
    }
    CHECK(peak > CD_TONE_AMP_FULL - 40);
    CHECK(peak <= CD_TONE_AMP_FULL);
    CHECK(trough < -(CD_TONE_AMP_FULL - 40));
    CHECK(trough >= -CD_TONE_AMP_FULL);

    /* Half scale is half as loud, within rounding. */
    cd_tone_init(&t, FS, 1000u, CD_TONE_AMP_FULL / 2);
    peak = 0;
    for (uint32_t n = 0; n < 4410u; n++) {
        int s = cd_tone_next(&t);
        if (s > peak) {
            peak = s;
        }
    }
    CHECK(peak > CD_TONE_AMP_FULL / 2 - 40 && peak <= CD_TONE_AMP_FULL / 2 + 1);

    /* Out-of-range amplitudes are clamped, not wrapped. */
    cd_tone_init(&t, FS, 1000u, -5);
    CHECK_EQ(t.amp, 0);
    cd_tone_init(&t, FS, 1000u, CD_TONE_AMP_FULL * 4);
    CHECK_EQ(t.amp, CD_TONE_AMP_FULL);
}

static void test_retune_keeps_phase(void) {
    cd_tone_t t;
    cd_tone_init(&t, FS, 1000u, CD_TONE_AMP_FULL);
    for (uint32_t n = 0; n < 100u; n++) {
        (void)cd_tone_next(&t);
    }
    uint32_t phase = t.phase;
    int16_t last = cd_tone_next(&t);

    cd_tone_set_freq(&t, FS, 2000u);
    CHECK_EQ(t.phase, phase + cd_tone_phase_inc(FS, 1000u));
    CHECK_EQ(t.inc, cd_tone_phase_inc(FS, 2000u));

    /* The next sample must be near the last one, not a jump: retuning
     * changes the rate, never the position. */
    int16_t next = cd_tone_next(&t);
    int step = next - last;
    if (step < 0) {
        step = -step;
    }
    CHECK(step < 2000);
}

/* --- I2S word layout ----------------------------------------------------- */

static void test_fill_i2s(void) {
    cd_tone_t t;
    cd_tone_init(&t, FS, 1000u, CD_TONE_AMP_FULL);

    static uint32_t words[CD_WORDS_PER_SECTOR];
    memset(words, 0xaa, sizeof(words));
    cd_tone_fill_i2s(&t, words, CD_FRAMES_PER_SECTOR);

    /* Same sample both channels, in the top 16 bits, zeros below -- the
     * layout cd_audio.h defines and the PIO program shifts out. */
    cd_tone_t ref;
    cd_tone_init(&ref, FS, 1000u, CD_TONE_AMP_FULL);
    for (uint32_t i = 0; i < CD_FRAMES_PER_SECTOR; i++) {
        uint32_t want = (uint32_t)(uint16_t)cd_tone_next(&ref) << 16;
        CHECK_EQ(words[i * 2u], want);
        CHECK_EQ(words[i * 2u + 1u], want);
        CHECK_EQ(words[i * 2u] & 0xffffu, 0u);
    }

    /* Filling continues the phase rather than restarting it. */
    uint32_t phase_after = t.phase;
    CHECK_EQ(phase_after, cd_tone_phase_inc(FS, 1000u) * CD_FRAMES_PER_SECTOR);

    /* A zero-length fill touches nothing. */
    uint32_t guard = words[0];
    cd_tone_fill_i2s(&t, words, 0u);
    CHECK_EQ(words[0], guard);
    CHECK_EQ(t.phase, phase_after);
}

static void test_fill_i2s_channels(void) {
    /* One channel at a time, which is the only fill that can detect a swap. */
    static const unsigned masks[] = { CD_TONE_CH_LEFT, CD_TONE_CH_RIGHT,
                                      CD_TONE_CH_BOTH, 0u };
    for (unsigned m = 0; m < 4u; m++) {
        unsigned mask = masks[m];
        cd_tone_t t, ref;
        cd_tone_init(&t, FS, 1000u, CD_TONE_AMP_FULL);
        cd_tone_init(&ref, FS, 1000u, CD_TONE_AMP_FULL);

        static uint32_t words[CD_WORDS_PER_SECTOR];
        memset(words, 0xaa, sizeof(words));
        cd_tone_fill_i2s_ch(&t, words, CD_FRAMES_PER_SECTOR, mask);

        bool saw_left = false, saw_right = false;
        for (uint32_t i = 0; i < CD_FRAMES_PER_SECTOR; i++) {
            uint32_t want = (uint32_t)(uint16_t)cd_tone_next(&ref) << 16;
            CHECK_EQ(words[i * 2u],      (mask & CD_TONE_CH_LEFT)  ? want : 0u);
            CHECK_EQ(words[i * 2u + 1u], (mask & CD_TONE_CH_RIGHT) ? want : 0u);
            if (words[i * 2u] != 0u)      { saw_left = true; }
            if (words[i * 2u + 1u] != 0u) { saw_right = true; }
        }

        /* A selected channel must actually carry signal, or the test above
         * would pass just as well on a filler that wrote silence everywhere. */
        CHECK_EQ(saw_left,  (mask & CD_TONE_CH_LEFT)  != 0u);
        CHECK_EQ(saw_right, (mask & CD_TONE_CH_RIGHT) != 0u);

        /* The phase advances once per frame whatever the mask: muting a
         * channel must not detune the one that is left. */
        CHECK_EQ(t.phase, cd_tone_phase_inc(FS, 1000u) * CD_FRAMES_PER_SECTOR);
    }
}

static void test_negative_samples_are_not_sign_extended(void) {
    /* The cast through uint16_t matters: a negative sample must land in the
     * top 16 bits with zeros below, not sign-extend into them. */
    cd_tone_t t;
    cd_tone_init(&t, 44100u, 11025u, CD_TONE_AMP_FULL);
    static uint32_t words[8];
    cd_tone_fill_i2s(&t, words, 4u);
    for (uint32_t i = 0; i < 8u; i++) {
        CHECK_EQ(words[i] & 0xffffu, 0u);
    }
    /* 11025 Hz at 44100 is a quarter turn per frame: 0, +peak, 0, -peak. */
    CHECK_EQ((int16_t)(words[0] >> 16), 0);
    CHECK_EQ((int16_t)(words[2] >> 16), CD_TONE_AMP_FULL);
    CHECK_EQ((int16_t)(words[6] >> 16), -CD_TONE_AMP_FULL);
}

int main(void) {
    test_table();
    test_phase_inc();
    test_waveform();
    test_no_dc();
    test_amplitude();
    test_retune_keeps_phase();
    test_fill_i2s();
    test_fill_i2s_channels();
    test_negative_samples_are_not_sign_extended();
    TEST_REPORT("cd_tone");
}
