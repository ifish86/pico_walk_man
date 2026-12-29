/*
 * M5 -- playback.
 *
 * Acceptance (docs/project_proposal.md section 8): a disc plays from the ring
 * buffer through I2S with no audible glitches, and play, pause, stop, next and
 * previous work from the UART console.
 *
 * ---------------------------------------------------------------------------
 * The shape of it
 * ---------------------------------------------------------------------------
 *
 * This is the first milestone where both halves run at once, so the core split
 * from section 5 finally matters:
 *
 *   core 0   USB host, SCSI commands, ring producer, console
 *   core 1   I2S consumer: media_i2s_task() -> ring_fill() -> cd_ring_pop_i2s()
 *
 * Everything new is in the seam between them. The ring is single-producer,
 * single-consumer and lock-free (cd_ring.c), so steady-state playback needs no
 * synchronisation at all -- core 0 only writes `head`, core 1 only writes
 * `tail`. The two places that are not steady state are the ones to read
 * carefully:
 *
 *  - cd_ring_reset() writes both indices, so it is only safe when the consumer
 *    is not in a pop. audio_quiet() below is that handshake.
 *  - starting playback with an empty ring would starve instantly, so a span
 *    pre-rolls PREROLL_SECTORS before the consumer is allowed to pop.
 *
 * Playback is a *span*, not a track: audio tracks are contiguous on the disc,
 * so playing from track 3 is one unbroken read to the end of the audio. Track
 * boundaries exist only in the TOC, which is why the transitions are gapless
 * without any boundary handling -- there is nothing to do, so nothing can
 * glitch. cd_player.c owns that arithmetic and is host-tested.
 *
 * Position comes from the *consumer*, not the producer: the producer runs up
 * to 46 seconds ahead, so its cursor is not what you are hearing.
 * cd_ring_pop_i2s() counts sectors, every span starts with a ring reset, so
 * the sector now playing is span_start + popped.
 *
 * ---------------------------------------------------------------------------
 * What this milestone deliberately does not do
 * ---------------------------------------------------------------------------
 *
 * The drive is read whenever the ring has room, which fills the buffer and
 * then naturally idles, but there is no watermark hysteresis and no explicit
 * spin-down -- that is M6, along with keeping the buffer across a track skip.
 * `next` and `prev` here restart the span, discarding what was buffered, so a
 * skip costs a re-seek and a fresh pre-roll.
 *
 * Console is UART0 via the debug probe (the native USB port is the host port).
 */

#include <stdio.h>
#include <string.h>

#include "pico/multicore.h"
#include "hardware/gpio.h"
#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/sync.h"

#include "tusb.h"

#if MEDIA_TINYUSB_EPX_BULK
#include "tinyusb_epx.h"
#endif

#include "board_init.h"
#include "cd_audio.h"
#include "cd_c2.h"
#include "i2c_bus.h"
#include "cd_cdb.h"
#include "cd_msf.h"
#include "cd_player.h"
#include "cd_text.h"
#include "cd_read.h"
#include "cd_ring.h"
#include "cd_toc.h"
#include "disc.h"
#include "msc_atapi.h"
#include "i2s.h"
#include "buttons.h"
#include "cd_seek.h"
#include "panel.h"
#include "sh1122.h"
#include "ssd1306.h"
#include "ui.h"

/*
 * Audio buffered before the consumer is allowed to start. Two seconds, which
 * at the 850 kB/s this drive manages takes about 0.4 s to accumulate, so the
 * cost is not the pre-roll itself -- it is the seek and the spin-up that
 * precede it.
 */
#define PREROLL_SECTORS (2 * CD_SECTORS_PER_SECOND)

/* How long audio_quiet() waits for core 1 to confirm it has stopped popping.
 * A half buffer is 13.3 ms, so core 1 answers within that unless it is wedged;
 * 200 ms is a generous bound that still fails rather than hanging. */
#define QUIET_TIMEOUT_MS 200

/* Cadence of the `mon` status line. */
#define MONITOR_INTERVAL_MS 2000

/* --- Shared with core 1 ------------------------------------------------- */

typedef enum { AUDIO_SILENT = 0, AUDIO_PLAY = 1 } audio_mode_t;

/* Written by core 0, read by core 1. */
static volatile audio_mode_t audio_mode = AUDIO_SILENT;

/* Written by core 1, read by core 0: "I have run a fill and did not pop." */
static volatile bool audio_quiet_ack;

/*
 * The consumer. Called from core 1 with room for one sector of I2S words.
 *
 * In AUDIO_SILENT it writes explicit silence and returns true rather than
 * returning false, so the driver's `starved` counter keeps its narrow meaning:
 * the source had audio to play and could not produce it. A pause must not
 * look like an underrun in the acceptance figures.
 */
static bool __not_in_flash_func(ring_fill)(uint32_t *words, void *ctx) {
    (void)ctx;

    if (audio_mode != AUDIO_PLAY) {
        cd_audio_silence_i2s(words, MEDIA_I2S_HALF_WORDS);
        /* Publish the silence before the acknowledgement, so core 0 cannot
         * see the ack while this core is still inside the fill. */
        __dmb();
        audio_quiet_ack = true;
        return true;
    }

    return cd_ring_pop_i2s(words);
}

static void core1_audio(void) {
    /* Both halves start as silence, so BCLK and LRCLK are running and the
     * PCM5102A's PLL is locked before any audio arrives. */
    media_i2s_init(ring_fill, NULL);
    for (;;) {
        media_i2s_task();
    }
}

/* --- Transport state (core 0) ------------------------------------------- */

typedef enum {
    ST_STOPPED = 0,
    ST_PREROLL,  /* span chosen, buffering, consumer still silent */
    ST_PLAYING,
    ST_PAUSED
} state_t;

static state_t  state;
static uint8_t  span_track;  /* track the span was started from */

/*
 * The TOC the span was resolved from, and whether it is current.
 *
 * disc_toc() goes NULL the instant the tray opens, and the player then keeps
 * playing for as long as the buffer lasts -- which is the entire point of the
 * buffer. But everything shown about *position* (which track, how far into it,
 * how long it is) is TOC arithmetic, so reading it from disc.c blanks the
 * readout at exactly the moment the anti-skip buffer is doing its job: the
 * first eject-while-playing test printed `track 0 00:00/00:00` over 37 s of
 * music that was playing perfectly.
 *
 * So the span keeps its own copy, taken when the span is resolved and dropped
 * when it ends. ~1.6 kB, and it cannot go stale within a span: the sectors in
 * the ring came from this disc, so this is the TOC that describes them.
 *
 * Transport commands still use disc_toc(), because starting or skipping needs
 * a disc that is actually in the drive.
 */
static cd_toc_t span_toc;
static bool     span_toc_valid;
static uint32_t span_start;  /* first LBA of the span */
static uint32_t span_end;    /* one past the last LBA of the span */
static uint32_t lba_next;    /* producer cursor */
static bool     producer_done;

/* Single-sector isolation after a chunk failure, so one bad sector costs one
 * sector of silence rather than a whole chunk. Same policy as M3. */
static uint32_t isolate_until_lba;
static uint32_t sector_attempts;

/*
 * Sectors substituted in an unbroken run, and the run length to tolerate.
 *
 * M8 found that the per-sector policy above cannot tell a scratch from a
 * missing disc: both fail every read, and "substitute silence and move on"
 * would carry a disc that is not there all the way to the lead-out. The
 * discriminator is the run length, and `cd_read_failure_action()` applies it.
 */
static uint32_t consecutive_bad;
static uint32_t bad_max = CD_READ_MAX_CONSECUTIVE_BAD;

/*
 * Why the producer stopped early, or NULL if it reached the end of the span.
 *
 * Giving up does not stop playback: up to 44 s of audio is already in PSRAM
 * and is perfectly good, so the producer stops and the consumer plays it out,
 * ending through the normal end-of-span path. Discarding a buffer that is
 * already paid for would be a worse failure than the one being reported.
 */
static const char *give_up_reason;

/*
 * Submit failures, which are a different animal from read failures.
 *
 * `disc_submit()` refusing is normally transient -- the slot is busy, or the
 * shared EPX register set is in use -- and the right response is to try again
 * next loop. But the loop runs tens of thousands of times a second, so a
 * count-based bound here is meaningless: ordinary contention would exhaust it
 * in microseconds and substitute silence for sectors that read perfectly.
 *
 * M8's wedge made that concrete. A timed-out transfer cannot be cancelled on
 * this port, EPX stays occupied, and every submit is refused -- 2,066,606 of
 * them in 45 seconds. So the bound is TIME: if nothing has been accepted for
 * SUBMIT_STALL_MS while the policy wants to be reading, the stack is wedged
 * rather than busy, and spinning will not fix it.
 */
static bool     submit_failing;
static uint32_t submit_fail_since_ms;
static uint32_t stat_submit_fails;
#define SUBMIT_STALL_MS 2000

static uint32_t in_flight_sectors;
static uint32_t chunk_pref = CD_READ_DEFAULT_SECTORS_PER_CMD;

/*
 * C2 error pointers. `c2_want` is the setting; whether C2 is actually asked
 * for is `c2_active()`, which also requires the drive to have said it can.
 *
 * On by default, because the cost is 12.5% more bytes over USB at a 17% duty
 * cycle and the benefit is knowing whether the audio is real. The sampling is
 * free of the audio path either way: the C2 block is read, counted, and
 * dropped. Nothing but the counters depends on it yet -- using it to trigger
 * a re-read is the obvious next step, and deliberately not in this change.
 */
static bool c2_want = true;
static cd_c2_stats_t c2_stats;

/* The stride the in-flight command was issued with. Latched per command, not
 * read live, so that toggling the setting or replugging the drive mid-command
 * cannot make the completion mis-slice the buffer it is handed. */
static uint32_t in_flight_stride = CD_SECTOR_BYTES;

static bool c2_active(void) { return c2_want && disc_c2_supported(); }

/*
 * Span generation, bumped every time the span changes.
 *
 * `next`, `prev` and `play <n>` can all be typed while a READ CD is in flight.
 * disc.c delivers that completion from disc_task() afterwards, by which point
 * the ring has been reset and lba_next points into the new span -- so without
 * this, chunk_done() would push 16 sectors of the *previous* track into the
 * new ring and play them first. The completion carries the generation it was
 * submitted under and is discarded if it no longer matches.
 */
static uint32_t span_gen;
static uint32_t in_flight_gen;

/* Counters for the acceptance report. */
static uint32_t stat_cmds;
static uint32_t stat_sectors_bad;
static uint32_t stat_retries;
static uint32_t stat_short_xfers;
static uint32_t stat_bad_run_max; /* worst run of substituted sectors */
static uint32_t stat_start_ms;
/* media_i2s_reset_stats() leaves the frame counter running, because
 * media_i2s_measure_fs_millihz() needs it monotonic. So the span's own frame
 * count is a delta against this. */
static uint64_t stat_frames_at_start;

static bool     monitor = true;
static uint32_t next_monitor_ms;

/* --- M6: read-ahead policy --------------------------------------------- */

/*
 * Whether the drive should be reading right now. The policy itself is
 * `cd_ring_policy_next()`, which M5 did not consult -- that is the whole of
 * M6's first criterion. The watermarks are settable from the console so the
 * tradeoff between drive idle time and anti-skip headroom can be measured
 * rather than assumed.
 */
static cd_read_state_t fill_state = CD_READ_IDLE;
static uint8_t water_low_pct  = CD_RING_LOW_WATERMARK_PCT;
static uint8_t water_high_pct = CD_RING_HIGH_WATERMARK_PCT;

/*
 * A deliberate read stall, for the anti-skip test. Section 8's M6 criterion
 * is "a short drive stall does not cause an underrun", and with 46 s of
 * buffer that ought to be trivially true -- but "ought to be" is not a
 * measurement, and the alternative is shaking the drive and hoping.
 */
static uint32_t stall_until_ms;
static uint32_t stall_ms_requested;
static bool     stall_active;

/* Duty cycle: how much of the span the drive actually spent reading. */
static uint32_t stat_fill_ms;   /* completed FILLING episodes */
static uint32_t stat_bursts;    /* how many episodes there were */
static uint32_t fill_since_ms;  /* start of the current episode */

/* One READ CD command's worth of sectors, sized to the hard ceiling so
 * chunk_pref can be raised at runtime. */
static uint8_t stage[CD_READ_MAX_SECTORS_PER_CMD * CD_SECTOR_BYTES];

/* Asking for C2 does not need a bigger staging buffer, which is a genuine
 * coincidence worth stating: 24 * 2646 and 27 * 2352 are both 63504 bytes,
 * because 2646/2352 is 9/8 and 24*9 == 27*8. Only the sector count changes. */
_Static_assert(CD_READ_MAX_SECTORS_PER_CMD_C2 * CD_READ_SECTOR_STRIDE_C2 <=
                   sizeof(stage),
               "the staging buffer cannot hold a full C2 chunk");

/* Substituted for a sector that will not read (section 6). */
static const uint8_t silence[CD_SECTOR_BYTES] = {0};

/* --- Console line editing ----------------------------------------------- */

/*
 * The partial input line lives up here, above everything that prints, because
 * the status line and the transport messages are emitted from tasks while the
 * user may be halfway through typing a command. In M5 and M6 that produced
 * output like "pplaying:" and "auseplaying:" -- the echo of "pause"
 * interleaved with a status line, which is ugly and, worse, makes a log hard
 * to read back.
 *
 * So anything printed asynchronously goes through ASYNC_PRINTF, which erases
 * the prompt and whatever has been typed, prints, then puts them back.
 */
static char line[64];
static size_t line_len;

static void console_hide(void) {
    /* "> " plus the typed characters, overwritten with spaces. A terminal
     * that does not honour \r is no worse off than it is today. */
    putchar('\r');
    for (size_t i = 0; i < line_len + 2; i++) {
        putchar(' ');
    }
    putchar('\r');
}

static void console_show(void) {
    printf("> ");
    for (size_t i = 0; i < line_len; i++) {
        putchar(line[i]);
    }
}

#define ASYNC_PRINTF(...)      \
    do {                       \
        console_hide();        \
        printf(__VA_ARGS__);   \
        console_show();        \
    } while (0)

/* --- Helpers ------------------------------------------------------------ */

static const char *state_str(void) {
    switch (state) {
        case ST_STOPPED: return "stopped";
        case ST_PREROLL: return "buffering";
        case ST_PLAYING: return "playing";
        case ST_PAUSED:  return "paused";
    }
    return "?";
}

/* Sectors the consumer has played since the span began. Every span starts
 * with a ring reset, so the ring's own counter is the span position. */
/* The TOC to do position arithmetic against: the span's copy while a span is
 * running, the drive's otherwise (which is what the stopped display wants). */
static const cd_toc_t *pos_toc(void) {
    return span_toc_valid ? &span_toc : disc_toc();
}

static uint32_t played_sectors(void) {
    cd_ring_stats_t s;
    cd_ring_get_stats(&s);
    uint32_t played = (uint32_t)s.popped;
    uint32_t span = span_end - span_start;
    return (played > span) ? span : played;
}

/*
 * The sector now leaving the ring -- what you are actually hearing.
 *
 * Clamped to the last sector of the span rather than one past it: span_end is
 * the lead-out or a data track, so it belongs to no audio track, and the final
 * status line of a span would otherwise report track 0.
 */
static uint32_t playing_lba(void) {
    if (span_end <= span_start) {
        return span_start; /* nothing is playing */
    }
    uint32_t lba = span_start + played_sectors();
    return (lba >= span_end) ? span_end - 1u : lba;
}

/*
 * Stop core 1 popping the ring, and wait until it confirms it has.
 *
 * Required before cd_ring_reset(), which writes both indices and so cannot
 * race a pop. Returns false if core 1 did not answer, which means something
 * is badly wrong on that core; the caller reports it rather than resetting the
 * ring underneath a running consumer.
 */
static bool audio_quiet(void) {
    audio_quiet_ack = false;
    __dmb();
    audio_mode = AUDIO_SILENT;
    __dmb();

    uint32_t deadline = to_ms_since_boot(get_absolute_time()) + QUIET_TIMEOUT_MS;
    while (!audio_quiet_ack) {
        if ((int32_t)(to_ms_since_boot(get_absolute_time()) - deadline) >= 0) {
            return false;
        }
        tight_loop_contents();
    }
    __dmb();
    return true;
}

static const char *drive_str(void) {
    if (stall_active) {
        return "STALL";
    }
    if (fill_state != CD_READ_FILLING) {
        return "idle";
    }
    /* M8: the status line used to read `drive read` for 45 s while every
     * submit was being refused and nothing could possibly be read.
     * fill_state is what the policy wants; this is what is happening. */
    return submit_failing ? "BLOCKED" : "read";
}

/* Single place the fill state changes, so the duty-cycle accounting cannot
 * drift away from the state it is measuring. */
static void set_fill_state(cd_read_state_t next, uint32_t now) {
    if (next == fill_state) {
        return;
    }
    if (next == CD_READ_FILLING) {
        fill_since_ms = now;
        stat_bursts++;
    } else {
        stat_fill_ms += now - fill_since_ms;
        /* Not trying to read any more, so the stall window closes: the next
         * burst starts its own. */
        submit_failing = false;
    }
    fill_state = next;
}

/* Includes the episode in progress, so the figure is right mid-span. */
static uint32_t fill_ms_total(uint32_t now) {
    return stat_fill_ms +
           ((fill_state == CD_READ_FILLING) ? (now - fill_since_ms) : 0u);
}

/*
 * Stop reading, but let the consumer finish what is already buffered.
 *
 * The ring may hold 44 s of audio that read perfectly; the disc being gone or
 * the stack being wedged says nothing about those sectors. Setting
 * producer_done is exactly the state the end of a span already uses, so
 * playback drains and stops through one path, with `why` naming the cause.
 */
static void producer_give_up(const char *why, uint32_t now) {
    if (producer_done) {
        return;
    }
    producer_done = true;
    give_up_reason = why;
    set_fill_state(CD_READ_IDLE, now);
    uint32_t level = cd_ring_level();
    if (level == 0) {
        /* Nothing to play out: say so rather than announcing a play-out of
         * zero sectors lasting zero seconds. */
        ASYNC_PRINTF("play: %s; nothing buffered to play out\n", why);
    } else {
        ASYNC_PRINTF("play: %s; playing out the %lu sectors already buffered"
                     " (%lu s)\n",
                     why, (unsigned long)level,
                     (unsigned long)(level / CD_SECTORS_PER_SECOND));
    }
}


/* True while a deliberate stall is in force; clears itself when it expires. */
static bool stalling(uint32_t now) {
    if (!stall_active) {
        return false;
    }
    if ((int32_t)(now - stall_until_ms) >= 0) {
        stall_active = false;
        ASYNC_PRINTF("stall: %lu ms over, reads resume with ring at %lu%% (%lu sectors)\n",
               (unsigned long)stall_ms_requested,
               (unsigned long)(cd_ring_fill_permille() / 10u),
               (unsigned long)cd_ring_level());
        return false;
    }
    return true;
}

/* --- The producer ------------------------------------------------------- */

static void chunk_done(bool ok, uint8_t csw_status, uint32_t residue, void *ctx);

static void submit_next_chunk(uint32_t now) {
    uint32_t remaining = span_end - lba_next;
    uint32_t pref = (lba_next < isolate_until_lba) ? 1u : chunk_pref;

    /* With C2 the stride is 2646, so fewer sectors fit under the same
     * 65535-byte transfer ceiling: 24 rather than 27. Clamping here rather
     * than when `chunk` is typed keeps one rule in one place, and means
     * toggling C2 cannot leave a stale over-size preference behind. */
    const uint32_t stride = c2_active() ? CD_READ_SECTOR_STRIDE_C2
                                        : (uint32_t)CD_SECTOR_BYTES;
    const uint32_t ceiling = c2_active() ? CD_READ_MAX_SECTORS_PER_CMD_C2
                                         : CD_READ_MAX_SECTORS_PER_CMD;
    if (pref > ceiling) {
        pref = ceiling;
    }

    uint32_t n = cd_read_plan_chunk(remaining, cd_ring_free(), pref);
    if (n == 0) {
        return; /* ring full, or nothing left: not an error */
    }

    /* Do not issue a fragment of a command; see cd_read.h for why, and for
     * what M5 measured when this was missing. The watermark hysteresis makes
     * it rare on its own, since filling now starts at 50% with 1749 free
     * slots, but the rule is the reason the chunk size means anything. */
    if (!cd_read_chunk_worth_issuing(n, pref, remaining)) {
        return; /* wait for room for a whole chunk */
    }

    uint8_t cdb[16];
    size_t cdb_len = cd_cdb_read_cd(cdb, lba_next, n, c2_active());

    if (!disc_submit(cdb, cdb_len, stage, n * stride, chunk_done, NULL)) {
        /* Normally transient -- slot busy, or EPX in use -- so retry next
         * loop. The time bound in play_task() is what catches the case where
         * it is not transient at all. */
        if (!submit_failing) {
            submit_failing = true;
            submit_fail_since_ms = now;
        }
        stat_submit_fails++;
        return;
    }
    submit_failing = false;
    in_flight_sectors = n;
    in_flight_stride = stride;
    in_flight_gen = span_gen;
    stat_cmds++;
}

/*
 * Push `n` sectors from the staging buffer into the ring.
 *
 * A refused push means the ring filled while this chunk was in flight. Unlike
 * M3's fill mode that is not the finish line here: the consumer is draining,
 * so room appears shortly. The sectors are dropped and re-read, which costs a
 * re-read but never plays them out of order -- so the producer cursor only
 * advances over sectors that were actually accepted.
 */
static uint32_t accept_sectors(uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *sector = stage + (size_t)i * in_flight_stride;
        if (!cd_ring_push(sector)) {
            lba_next += i;
            return i;
        }
        /* The C2 block sits immediately after this sector's 2352 audio bytes.
         * It is folded into the counters and dropped: the ring holds audio
         * only, so nothing downstream has to know C2 was ever asked for. */
        if (in_flight_stride != (uint32_t)CD_SECTOR_BYTES) {
            /* A C2 stride means the drive reported support, which the probe
             * may only have confirmed after this span started -- it runs
             * before the first TUR, so in practice long before any disc is
             * playable, but the flag has to agree with the data regardless. */
            c2_stats.supported = true;
            const cd_c2_verdict_t v = cd_c2_stats_add(
                &c2_stats, sector + CD_SECTOR_BYTES, lba_next + i);
            if (v == CD_C2_SEVERE) {
                /* Rare by construction, and the one case worth a line: a
                 * sector the drive could not fully recover has gone into the
                 * buffer and will be played as-is. */
                ASYNC_PRINTF("play: C2 flagged %u bytes at LBA %lu (run %u)\n",
                             cd_c2_count(sector + CD_SECTOR_BYTES),
                             (unsigned long)(lba_next + i),
                             cd_c2_worst_run(sector + CD_SECTOR_BYTES));
            }
        }
    }
    lba_next += n;
    return n;
}

static void chunk_done(bool ok, uint8_t csw_status, uint32_t residue, void *ctx) {
    (void)ctx;

    if (state == ST_STOPPED || producer_done) {
        return; /* aborted while in flight */
    }
    if (in_flight_gen != span_gen) {
        return; /* the span changed under this command; its data is stale */
    }

    uint32_t asked_bytes = in_flight_sectors * in_flight_stride;

    if (ok && residue == 0) {
        (void)accept_sectors(in_flight_sectors);
        sector_attempts = 0;
        consecutive_bad = 0; /* the run is broken: this is a good sector */
        if (lba_next >= isolate_until_lba) {
            isolate_until_lba = 0;
        }
        return;
    }

    /* Short transfer, good status: keep the whole sectors that arrived. */
    if (ok && residue < asked_bytes) {
        uint32_t whole = (asked_bytes - residue) / in_flight_stride;
        stat_short_xfers++;
        printf("play: short transfer at LBA %lu (%lu of %lu sectors)\n",
               (unsigned long)lba_next, (unsigned long)whole,
               (unsigned long)in_flight_sectors);
        uint32_t took = (whole > 0) ? accept_sectors(whole) : 0;
        isolate_until_lba = lba_next + (in_flight_sectors - took);
        sector_attempts = 0;
        if (took > 0) {
            consecutive_bad = 0; /* some of it read: not an unbroken run */
        }
        return;
    }

    /* Hard failure on a multi-sector chunk: drop to single sectors so one bad
     * sector does not cost the whole chunk. */
    if (in_flight_sectors > 1) {
        printf("play: chunk of %lu at LBA %lu failed (CSW %u); isolating\n",
               (unsigned long)in_flight_sectors, (unsigned long)lba_next, csw_status);
        isolate_until_lba = lba_next + in_flight_sectors;
        sector_attempts = 0;
        stat_retries++;
        return;
    }

    sector_attempts++;
    stat_retries++;

    switch (cd_read_failure_action(sector_attempts, consecutive_bad, bad_max)) {
        case CD_READ_RETRY:
            return; /* the next submit retries the same LBA */

        case CD_READ_GIVE_UP:
            /* `consecutive_bad` sectors lost without a single good one. That
             * is not a disc being read, so stop reading it -- and keep
             * whatever is still buffered. */
            producer_give_up("disc unreadable",
                             to_ms_since_boot(get_absolute_time()));
            ASYNC_PRINTF("play: %lu sectors lost in a row from LBA %lu;"
                         " `badmax` raises the limit\n",
                         (unsigned long)consecutive_bad,
                         (unsigned long)(lba_next - consecutive_bad));
            return;

        case CD_READ_SUBSTITUTE:
            break;
    }

    ASYNC_PRINTF("play: LBA %lu unreadable after %u attempts;"
                 " silence substituted\n",
                 (unsigned long)lba_next, (unsigned)CD_READ_MAX_RETRIES);
    if (cd_ring_push(silence)) {
        lba_next++;
        stat_sectors_bad++;
        sector_attempts = 0;
        consecutive_bad++;
        if (consecutive_bad > stat_bad_run_max) {
            stat_bad_run_max = consecutive_bad;
        }
    }
    /* If even the silence did not fit, the ring is full: try again shortly,
     * with sector_attempts left at its limit so this branch repeats. */
}

/* --- Transport ---------------------------------------------------------- */

static void report_playback(const char *why) {
    cd_ring_stats_t r;
    cd_ring_get_stats(&r);
    media_i2s_stats_t a;
    media_i2s_get_stats(&a);

    uint32_t ms = to_ms_since_boot(get_absolute_time()) - stat_start_ms;
    char pos[16];
    cd_format_mmss((uint32_t)r.popped, pos, sizeof(pos));

    printf("\n--- playback report (%s) ---\n", why);
    printf("  played        %s of audio (%llu sectors)\n", pos,
           (unsigned long long)r.popped);
    printf("  elapsed       %lu.%03lu s\n",
           (unsigned long)(ms / 1000u), (unsigned long)(ms % 1000u));
    printf("  ring          pushed %llu, drops %llu, underruns %llu\n",
           (unsigned long long)r.pushed, (unsigned long long)r.drops,
           (unsigned long long)r.underruns);
    uint64_t frames = (a.frames > stat_frames_at_start)
                          ? a.frames - stat_frames_at_start : 0;
    printf("  i2s           %llu frames out (%llu.%03llu s), starved %lu, late %lu\n",
           (unsigned long long)frames,
           (unsigned long long)(frames / MEDIA_I2S_FS_HZ),
           (unsigned long long)((frames % MEDIA_I2S_FS_HZ) * 1000u / MEDIA_I2S_FS_HZ),
           (unsigned long)a.starved, (unsigned long)a.late);
    /* Sectors per command, to one decimal. The M5 baseline was 1.20 against
     * a configured 16; it is the headline number for M6. */
    uint32_t per_cmd_tenths =
        (stat_cmds > 0) ? (uint32_t)((r.pushed * 10u) / stat_cmds) : 0u;
    printf("  drive         %lu commands for %llu sectors (%lu.%lu per command)\n",
           (unsigned long)stat_cmds, (unsigned long long)r.pushed,
           (unsigned long)(per_cmd_tenths / 10u),
           (unsigned long)(per_cmd_tenths % 10u));
    printf("                %lu retries, %lu short, %lu silenced"
           " (worst run %lu), %lu submits refused\n",
           (unsigned long)stat_retries, (unsigned long)stat_short_xfers,
           (unsigned long)stat_sectors_bad, (unsigned long)stat_bad_run_max,
           (unsigned long)stat_submit_fails);

    uint32_t filling = fill_ms_total(to_ms_since_boot(get_absolute_time()));
    uint32_t duty = (ms > 0) ? (filling * 100u) / ms : 0u;
    printf("  duty cycle    reading %lu.%lu s of %lu.%lu s (%lu%%) in %lu bursts\n",
           (unsigned long)(filling / 1000u), (unsigned long)((filling % 1000u) / 100u),
           (unsigned long)(ms / 1000u), (unsigned long)((ms % 1000u) / 100u),
           (unsigned long)duty, (unsigned long)stat_bursts);
    printf("  watermarks    fill below %u%%, stop at %u%% of %lu sectors"
           " (%lu..%lu)\n",
           (unsigned)water_low_pct, (unsigned)water_high_pct,
           (unsigned long)cd_ring_usable(),
           (unsigned long)((uint64_t)cd_ring_usable() * water_low_pct / 100u),
           (unsigned long)((uint64_t)cd_ring_usable() * water_high_pct / 100u));
    if (disc_restarts() > 0) {
        printf("  usb           %lu host stack restart(s) to clear a wedge\n",
               (unsigned long)disc_restarts());
    }
    if (msc_atapi_adapted() > 0) {
        printf("  usb           claimed as ATAPI: subclass 0x%02x presented as 0x06\n",
               (unsigned)msc_atapi_subclass());
    }
#if MEDIA_TINYUSB_EPX_BULK
    printf("  epx           %lu conflicts, %lu stale avail\n",
           (unsigned long)hcd_rp2040_epx_conflicts,
           (unsigned long)hcd_rp2040_epx_stale_avail);
    if (hcd_rp2040_epx_conflicts > 0) {
        /* The endpoint pair is the whole diagnosis and the counter alone is
         * not: M8 spent a while working out that ep 0x81 was holding EPX
         * while 0x02 wanted it, which this line would have said outright. */
        printf("                first conflict: held by ep %02x, wanted by"
               " ep %02x\n",
               hcd_rp2040_epx_conflict_holder, hcd_rp2040_epx_conflict_wanted);
    }
#endif
    if (r.underruns == 0 && a.starved == 0 && a.late == 0) {
        printf("  no underruns.\n");
    } else {
        printf("  UNDERRUNS: %llu ring, %lu starved, %lu late.\n",
               (unsigned long long)r.underruns, (unsigned long)a.starved,
               (unsigned long)a.late);
    }
    printf("\n");
}

static void transport_stop(const char *why) {
    if (state == ST_STOPPED) {
        return;
    }
    bool quiet = audio_quiet();
    state = ST_STOPPED;
    producer_done = true;
    disc_set_polling(true);

    /*
     * Report before resetting. cd_ring_reset() zeroes the very counters the
     * report is made of, so reporting after it printed "played 00:00 of audio
     * (0 sectors), pushed 0" beside an I2S frame count of four and a half
     * minutes -- the one part of the report that does not come from the ring,
     * and so the only reason it was obvious.
     */
    if (why) {
        printf("play: stopped (%s)\n", why);
        report_playback(why);
    }

    if (!quiet) {
        printf("play: WARNING core 1 did not go quiet; ring left alone\n");
    } else {
        cd_ring_reset();
    }
    stall_active = false;
    span_gen++;
    span_track = CD_PLAYER_NO_TRACK;
    span_toc_valid = false;
    span_start = span_end = lba_next = 0;
}

/* Begin a span at `track`. Discards whatever was buffered. */
/*
 * Start a span. `start_override`, when non-NULL, replaces the track's own
 * start LBA -- which is how seek commits: the position readout is
 * span_start + ring.popped, so moving span_start moves the player. The span
 * END is left alone, because a seek changes where playback resumes and not
 * how much of the disc is left.
 *
 * A pointer rather than a sentinel value, because 0 is a perfectly good LBA
 * on track 1 and "no override" has to be distinguishable from "the very
 * beginning".
 */
static void transport_resume(void);

static bool transport_play_from(uint8_t track, const uint32_t *start_override) {
    if (!disc_has_toc()) {
        printf("play: no TOC yet (is a disc loaded?)\n");
        return false;
    }
    const cd_toc_t *toc = disc_toc();

    uint32_t start = 0, end = 0;
    if (!cd_player_span(toc, track, &start, &end)) {
        printf("play: track %u is not playable audio\n", track);
        return false;
    }
    if (start_override != NULL) {
        if (*start_override < start || *start_override >= end) {
            printf("play: LBA %lu is outside track %u's span\n",
                   (unsigned long)*start_override, track);
            return false;
        }
        start = *start_override;
    }

    /* Silence the consumer before touching the ring indices. */
    if (!audio_quiet()) {
        printf("play: core 1 is not responding; not starting\n");
        return false;
    }
    cd_ring_reset();

    span_gen++;
    span_track = track;
    span_toc = *toc;
    span_toc_valid = true;
    span_start = start;
    span_end = end;
    lba_next = start;
    producer_done = false;
    isolate_until_lba = 0;
    sector_attempts = 0;
    consecutive_bad = 0;
    give_up_reason = NULL;
    submit_failing = false;
    in_flight_sectors = 0;
    stat_cmds = stat_sectors_bad = stat_retries = stat_short_xfers = 0;
    stat_submit_fails = stat_bad_run_max = 0;
    cd_c2_stats_reset(&c2_stats, disc_c2_supported());
    /* IDLE, not FILLING: the first policy call then counts the opening burst
     * like any other, instead of the span starting mid-episode with no
     * start time recorded. */
    fill_state = CD_READ_IDLE;
    stat_fill_ms = 0;
    stat_bursts = 0;
    stall_active = false;
    stat_start_ms = to_ms_since_boot(get_absolute_time());
    next_monitor_ms = stat_start_ms;
    media_i2s_stats_t a0;
    media_i2s_get_stats(&a0);
    stat_frames_at_start = a0.frames;
    media_i2s_reset_stats();

    disc_set_polling(false);
    state = ST_PREROLL;

    char len[16];
    cd_format_mmss(end - start, len, sizeof(len));
    printf("play: track %u, LBA %lu..%lu (%s of audio to the end of the span)\n",
           track, (unsigned long)start, (unsigned long)end, len);
    return true;
}

static bool transport_play(uint8_t track) {
    return transport_play_from(track, NULL);
}

/*
 * What bare `play` and the play button both mean. Factored out so the panel
 * and the console cannot drift: resume if paused, otherwise start at the
 * first audio track.
 */
static void transport_play_or_resume(void) {
    if (state == ST_PAUSED) {
        transport_resume();
        return;
    }
    if (state == ST_PLAYING || state == ST_PREROLL) {
        printf("play: already playing\n");
        return;
    }
    if (!disc_has_toc()) {
        printf("play: no TOC yet (is a disc loaded?)\n");
        return;
    }
    const uint8_t first = cd_player_first_audio(disc_toc());
    if (first == CD_PLAYER_NO_TRACK) {
        printf("play: no audio tracks on this disc\n");
        return;
    }
    (void)transport_play(first);
}

static void transport_pause(void) {
    if (state != ST_PLAYING && state != ST_PREROLL) {
        printf("play: not playing\n");
        return;
    }
    audio_mode = AUDIO_SILENT;
    __dmb();
    state = ST_PAUSED;
    /* The producer keeps filling: pausing is free buffer. */
    const cd_toc_t *toc = pos_toc();
    uint32_t lba = playing_lba();
    char pos[16];
    cd_format_mmss(cd_player_track_offset(toc, cd_player_track_at(toc, lba), lba),
                   pos, sizeof(pos));
    printf("play: paused at %s (clocks still running)\n", pos);
}

static void transport_resume(void) {
    if (state != ST_PAUSED) {
        printf("play: not paused\n");
        return;
    }
    /* Back to pre-roll rather than straight to playing: if the pause was long
     * and the span had not finished buffering, this re-checks it. */
    state = (cd_ring_level() >= PREROLL_SECTORS || producer_done)
                ? ST_PLAYING : ST_PREROLL;
    if (state == ST_PLAYING) {
        audio_mode = AUDIO_PLAY;
        __dmb();
    }
    printf("play: resumed\n");
}

static void transport_skip(bool forward) {
    if (!disc_has_toc()) {
        printf("play: no TOC yet\n");
        return;
    }
    const cd_toc_t *toc = disc_toc();

    /* Stopped, there is no position to skip from: `next` starts the disc and
     * `prev` has nowhere to go. Without this, playing_lba() would return 0,
     * which is a valid LBA on track 1, and `next` would start at track 2. */
    if (state == ST_STOPPED) {
        uint8_t first = cd_player_first_audio(toc);
        if (!forward) {
            printf("play: stopped; nothing to go back from\n");
        } else if (first == CD_PLAYER_NO_TRACK) {
            printf("play: no audio tracks on this disc\n");
        } else {
            (void)transport_play(first);
        }
        return;
    }

    uint8_t here = cd_player_track_at(toc, playing_lba());
    if (here == CD_PLAYER_NO_TRACK) {
        here = span_track;
    }

    uint8_t target;
    if (forward) {
        target = cd_player_next_audio(toc, here);
        if (target == CD_PLAYER_NO_TRACK) {
            transport_stop("end of disc");
            return;
        }
    } else {
        uint32_t off = cd_player_track_offset(toc, here, playing_lba());
        target = cd_player_prev_target(toc, here, off);
        if (target == CD_PLAYER_NO_TRACK) {
            printf("play: nowhere to go back to\n");
            return;
        }
    }
    (void)transport_play(target);
}

/* --- Transport buttons (core 0) ----------------------------------------- */

/*
 * Seven buttons on GPIO25..31. Debouncing and the seek rate ramp are pure and
 * tested in buttons.c and cd_seek.c; what lives here is the GPIO half and the
 * dispatch.
 *
 * ---------------------------------------------------------------------------
 * How seek works, and why it is not what a CD player does
 * ---------------------------------------------------------------------------
 *
 * A conventional transport scans audibly, because its read rate IS its
 * playback rate. Here, committing a new position means resetting the ring and
 * pre-rolling it again -- about two seconds of drive work. Doing that per
 * step would make the button useless.
 *
 * So holding seek moves a cursor with the audio silent and the display
 * following it, and the span is rebuilt exactly once, on release. One ring
 * reset for the whole gesture.
 *
 * Releasing always plays, even if the player was paused when the gesture
 * started: letting go of a seek button is an unambiguous "go from here", and
 * having it sometimes land in pause would be worse than the small
 * inconsistency with the `pause` command.
 */

/* One register read samples all seven at the same instant, which matters for
 * simultaneous presses; it only works while they fit in the low 32 GPIOs. */
#if (PICO_MEDIA_BTN_BASE_PIN + BTN_COUNT) > 32
#error "button pins must lie within GPIO0..31 for the single-read sample"
#endif
#define BTN_MASK ((uint8_t)((1u << BTN_COUNT) - 1u))

static btn_state_t btn_state;
static bool scrubbing;
static cd_seek_t scrub;
static uint32_t scrub_last_ms;
static uint32_t scrub_low, scrub_high;
static uint64_t stat_button_presses;

static void controls_init(void) {
    for (unsigned i = 0; i < (unsigned)BTN_COUNT; i++) {
        const unsigned pin = (unsigned)PICO_MEDIA_BTN_BASE_PIN + i;
        gpio_init(pin);
        gpio_set_dir(pin, GPIO_IN);
#if PICO_MEDIA_BTN_ACTIVE_LOW
        gpio_pull_up(pin);
#else
        gpio_pull_down(pin);
#endif
    }
    btn_init(&btn_state);
}

/* Raw levels as a btn_id_t-ordered mask where 1 means PRESSED. Inverting here
 * is what keeps buttons.c from needing to know how the switches are wired. */
static uint8_t controls_raw(void) {
    const uint32_t all = gpio_get_all();
    uint8_t m = (uint8_t)((all >> PICO_MEDIA_BTN_BASE_PIN) & BTN_MASK);
#if PICO_MEDIA_BTN_ACTIVE_LOW
    m = (uint8_t)(~m & BTN_MASK);
#endif
    return m;
}

/* Where the UI should say we are: the scrub cursor while seeking, the real
 * playback position otherwise. */
static uint32_t display_lba(void) {
    return scrubbing ? scrub.lba : playing_lba();
}

static void scrub_begin(uint32_t now) {
    const cd_toc_t *toc = pos_toc();
    uint32_t lo = 0, hi = 0;
    const uint8_t first = cd_player_first_audio(toc);
    if (first == CD_PLAYER_NO_TRACK || !cd_player_span(toc, first, &lo, &hi)) {
        return;
    }
    /* The whole audio area, not the current track: holding seek past the end
     * of a track should run into the next one. */
    scrub_low = lo;
    scrub_high = (hi > lo) ? hi - 1u : lo;

    /* Silence without the console chatter transport_pause() would produce on
     * every gesture. The producer keeps filling, as when paused. */
    if (state == ST_PLAYING || state == ST_PREROLL) {
        audio_mode = AUDIO_SILENT;
        __dmb();
        state = ST_PAUSED;
    }
    cd_seek_begin(&scrub, playing_lba());
    scrub_last_ms = now;
    scrubbing = true;
}

static void scrub_commit(void) {
    if (!scrubbing) {
        return;
    }
    scrubbing = false;
    const cd_toc_t *toc = pos_toc();
    uint8_t track = cd_player_track_at(toc, scrub.lba);
    if (track == CD_PLAYER_NO_TRACK) {
        track = span_track;
    }
    char pos[16];
    cd_format_mmss(cd_player_track_offset(toc, track, scrub.lba), pos,
                   sizeof(pos));
    printf("seek: track %u at %s\n", track, pos);
    (void)transport_play_from(track, &scrub.lba);
}

static void controls_task(uint32_t now) {
    btn_events_t ev;
    btn_poll(&btn_state, controls_raw(), now, &ev);
    for (unsigned i = 0; i < (unsigned)BTN_COUNT; i++) {
        if (ev.pressed & (uint8_t)(1u << i)) {
            stat_button_presses++;
        }
    }

    const uint8_t seek_bits = BTN_BIT(BTN_SEEK_FWD) | BTN_BIT(BTN_SEEK_REV);

    /* A transport button cancels a gesture in progress rather than letting the
     * release commit a position the user has just overridden. */
    if (scrubbing && (ev.pressed & (uint8_t)~seek_bits) != 0u) {
        scrubbing = false;
    }

    if (ev.pressed & seek_bits) {
        if (state != ST_STOPPED && disc_has_toc() && !scrubbing) {
            scrub_begin(now);
        }
    }

    if (scrubbing) {
        const bool fwd = (ev.held & BTN_BIT(BTN_SEEK_FWD)) != 0u;
        const bool rev = (ev.held & BTN_BIT(BTN_SEEK_REV)) != 0u;
        if (fwd != rev) { /* both down: hold position rather than pick one */
            const btn_id_t id = fwd ? BTN_SEEK_FWD : BTN_SEEK_REV;
            const uint32_t rate = cd_seek_rate(btn_held_ms(&btn_state, id, now));
            (void)cd_seek_step(&scrub, fwd, rate,
                               (uint32_t)(now - scrub_last_ms), scrub_low,
                               scrub_high);
        }
        scrub_last_ms = now;
        /* Commit when the LAST seek button comes up, so rolling one onto the
         * other does not end the gesture mid-way. */
        if ((ev.released & seek_bits) != 0u && (ev.held & seek_bits) == 0u) {
            scrub_commit();
        }
    }

    if (ev.pressed & BTN_BIT(BTN_PLAY)) {
        transport_play_or_resume();
    }
    if (ev.pressed & BTN_BIT(BTN_STOP)) {
        if (state == ST_STOPPED) {
            printf("play: already stopped\n");
        } else {
            transport_stop("stop button");
        }
    }
    if (ev.pressed & BTN_BIT(BTN_PAUSE)) {
        /* The button toggles where the command does not: a physical pause key
         * that refuses to un-pause would be a fault, but `pause` on the
         * console saying "not playing" is useful feedback. */
        if (state == ST_PAUSED) {
            transport_resume();
        } else {
            transport_pause();
        }
    }
    if (ev.pressed & BTN_BIT(BTN_PREV)) {
        transport_skip(false);
    }
    if (ev.pressed & BTN_BIT(BTN_NEXT)) {
        transport_skip(true);
    }
}

/* --- The playback loop -------------------------------------------------- */

/* --- Display (core 0) --------------------------------------------------- */

/*
 * The panel is redrawn at UI_INTERVAL_MS, but pages are pushed one per main
 * loop iteration from main(), not from here. The split matters: rendering is
 * a few thousand clipped pixel writes into SRAM and costs microseconds, while
 * each page is 2.9 ms of blocking I2C on the core that also services TinyUSB.
 * Throttling the cheap half and spreading the expensive half over loop
 * iterations keeps the worst-case stall at one page even when the whole
 * screen changes.
 *
 * Rendering happens whether or not a panel answered the probe, so the
 * `screen` command can show the layout over UART with nothing plugged into
 * J9 -- which is how the layout gets checked on hardware before the display
 * is wired up.
 */
#define UI_INTERVAL_MS 200

static ssd1306_fb_t oled;
static uint32_t next_ui_ms;

/*
 * The product display. Rendered on its own, faster cadence: the spin icon
 * steps once per render, and at the 200 ms the diagnostic panel uses a
 * three-spoke disc takes 2.4 s to come round, which reads as stuttering
 * rather than turning. 100 ms also keeps the big elapsed-time digits from
 * visibly lagging the audio.
 */
#define PANEL_INTERVAL_MS 100

static sh1122_fb_t screen;
static uint32_t next_panel_ms;
static uint8_t spin_phase;

static ui_phase_t ui_phase(void) {
    switch (state) {
        case ST_PREROLL: return UI_BUFFERING;
        case ST_PLAYING: return UI_PLAYING;
        case ST_PAUSED:  return UI_PAUSED;
        case ST_STOPPED: break;
    }
    /* Stopped: what the drive and the disc are doing is the interesting
     * thing, and it is the state the display spends most of its life in. */
    if (!disc_present()) {
        return UI_NO_DRIVE;
    }
    if (!disc_ready()) {
        return UI_NO_DISC;
    }
    if (!disc_has_toc()) {
        return UI_READING;
    }
    if (cd_player_first_audio(disc_toc()) == CD_PLAYER_NO_TRACK) {
        return UI_NO_AUDIO;
    }
    return UI_STOPPED;
}

static void ui_build(ui_status_t *st) {
    const cd_toc_t *toc = pos_toc();
    *st = (ui_status_t){0};
    st->phase = ui_phase();
    st->track_count = cd_player_audio_count(toc);

    if (state != ST_STOPPED) {
        uint32_t lba = playing_lba();
        st->track = cd_player_track_at(toc, lba);
        st->elapsed_sectors = cd_player_track_offset(toc, st->track, lba);
        st->length_sectors = cd_player_track_length(toc, st->track);
        /* NULL when the disc has no CD-Text, which ui_render() treats as "no
         * title" and falls back to the phase word. */
        const cd_text_t *txt = disc_text();
        if (txt != NULL) {
            st->title = cd_text_track_title(txt, st->track);
        }
    } else {
        /* Nothing playing: name the track `play` would start from, and leave
         * the length at 0 so the second line falls back to "OF <count>". */
        st->track = cd_player_first_audio(toc);
    }

    st->ring_permille = (uint16_t)cd_ring_fill_permille();
    cd_ring_stats_t r;
    cd_ring_get_stats(&r);
    st->underruns = r.underruns;
    st->drive = (state == ST_STOPPED) ? NULL : drive_str();
}

static void ui_task(uint32_t now) {
    if ((int32_t)(now - next_ui_ms) < 0) {
        return;
    }
    next_ui_ms = now + UI_INTERVAL_MS;
    ui_status_t st;
    ui_build(&st);
    ui_render(&oled, &st);
}

/*
 * What the disc icon shows. Deliberately not derived from the transport
 * phase: `disc_busy()` is true only while a READ CD is actually outstanding,
 * which during playback is the 17% of the time the drive is refilling the
 * ring. So the icon turns while the drive works and sits still in the gaps --
 * which is what was asked for, and happens to be an honest picture of how
 * little of the time this architecture needs the drive at all.
 */
static panel_disc_t panel_disc_state(void) {
    if (!disc_present()) {
        return PANEL_DISC_ABSENT;
    }
    const cd_media_status_t m = disc_media_status();
    if (m == CD_MEDIA_ABSENT || m == CD_MEDIA_TRAY_OPEN) {
        return PANEL_DISC_ABSENT;
    }
    if (!disc_ready()) {
        return PANEL_DISC_SPINNING; /* spinning up, or reading the TOC */
    }
    return disc_busy() ? PANEL_DISC_SPINNING : PANEL_DISC_STILL;
}

static void panel_build(panel_status_t *st) {
    const cd_toc_t *toc = pos_toc();
    *st = (panel_status_t){0};
    st->phase = ui_phase();
    st->disc = panel_disc_state();
    st->lid_open = disc_present() && disc_media_status() == CD_MEDIA_TRAY_OPEN;
    st->spin_phase = spin_phase;
    st->track_count = cd_player_audio_count(toc);

    if (state != ST_STOPPED) {
        const uint32_t lba = display_lba();
        st->track = cd_player_track_at(toc, lba);
        st->elapsed_sectors = cd_player_track_offset(toc, st->track, lba);
        st->length_sectors = cd_player_track_length(toc, st->track);
        const cd_text_t *txt = disc_text();
        if (txt != NULL) {
            st->title = cd_text_track_title(txt, st->track);
        }
    } else {
        st->track = cd_player_first_audio(toc);
    }

    st->ring_permille = (uint16_t)cd_ring_fill_permille();

    /*
     * Only claim a verified read when one actually happened: C2 supported by
     * the drive, enabled here, and at least one sector examined. Anything
     * less and the panel stays silent rather than showing a reassuring tick
     * it has not earned -- see cd_c2.h for why the data cannot be trusted to
     * answer this on its own.
     */
    st->c2_checked = c2_active() && c2_stats.supported &&
                     c2_stats.sectors_seen > 0u;
    st->c2_bad_frames = (c2_stats.frames_flagged > 0xFFFFFFFFu)
                            ? 0xFFFFFFFFu
                            : (uint32_t)c2_stats.frames_flagged;
}

static void panel_task(uint32_t now) {
    if ((int32_t)(now - next_panel_ms) < 0) {
        return;
    }
    next_panel_ms = now + PANEL_INTERVAL_MS;
    panel_status_t st;
    panel_build(&st);
    /* Advance only while the disc is turning, so a still icon is genuinely
     * still rather than frozen at whatever angle the last read left it. */
    if (st.disc == PANEL_DISC_SPINNING) {
        spin_phase = (uint8_t)((spin_phase + 1u) % PANEL_SPIN_STEPS);
    }
    panel_render(&screen, &st);
}

static void play_task(void) {
    if (state == ST_STOPPED) {
        return;
    }

    uint32_t now = to_ms_since_boot(get_absolute_time());

    /*
     * The drive going away stops the producer. It does not stop playback.
     *
     * This used to be transport_stop("drive gone"), which threw the ring away
     * the instant the device went. That was always wrong -- the sectors in the
     * ring are in RAM and have nothing further to do with the drive -- but the
     * restart made it actively self-defeating: the submit watchdog promises
     * "playing out the 2328 sectors already buffered (31 s)", then asks for
     * the host stack to be restarted, and the restart's own
     * process_removing_device() arrives here as a detach and discards the
     * 31 seconds the message just promised. 2326 good sectors were dropped
     * unplayed.
     *
     * Treating it as a give-up means every way of losing the disc or the
     * drive -- tray open, bulk endpoint wedged, cable pulled, stack restarted
     * -- now does the same thing: the producer stops, the consumer finishes
     * what is already buffered, and the span ends through the one path with
     * the cause named. It also means the self-inflicted detach needs no
     * special case, which is better than teaching this code to recognise it.
     *
     * Note this changes behaviour for a *physical* unplug too, which M8's
     * test 3 recorded as an immediate stop. Up to 44 s of music now plays on
     * after the cable is pulled. That is the anti-skip buffer doing exactly
     * what it exists for, and discarding audio already paid for would be the
     * stranger choice.
     */
    if (!disc_present()) {
        producer_give_up("drive gone", now);
    }

    /* Checked unconditionally, so a stall still expires once the span has
     * been read out and the producer has stopped asking. */
    bool is_stalled = stalling(now);

    /* Producer: read in bursts, governed by the watermarks, until the span is
     * read out. A stall is accounted for exactly like an idle drive, because
     * that is what it simulates: one that is not delivering. */
    if (!producer_done) {
        if (lba_next >= span_end) {
            producer_done = true;
            set_fill_state(CD_READ_IDLE, now);
        } else {
            cd_read_state_t want =
                cd_ring_policy_next(fill_state, cd_ring_level(), cd_ring_usable(),
                                    water_low_pct, water_high_pct);
            if (is_stalled) {
                want = CD_READ_IDLE;
            }
            set_fill_state(want, now);

            if (fill_state == CD_READ_FILLING && !disc_busy()) {
                submit_next_chunk(now);
            }
        }
    }

    /*
     * M6 leaves the bus silent four fifths of the time, and a TUR in those
     * gaps is the only way an ejected disc gets noticed during playback --
     * polling was switched off wholesale by transport_play() before M8, which
     * is why nothing detected the eject in the first test. Reading still owns
     * the bus during a burst.
     */
    /*
     * Only on a change. disc_set_polling(true) resets the poll deadline to
     * now so that resuming polls promptly, which means calling it every
     * iteration -- tens of thousands of times a second -- would reset the
     * deadline faster than POLL_INTERVAL_MS could ever elapse, and TURs would
     * go out back to back for the whole idle gap. That would fill the silence
     * M6 exists to create and make its duty-cycle figure a lie.
     *
     * disc_polling() is the source of truth rather than a shadow copy here,
     * so transport_play() and transport_stop() setting it cannot desynchronise
     * this.
     */
    bool want_poll = (fill_state != CD_READ_FILLING);
    if (want_poll != disc_polling()) {
        disc_set_polling(want_poll);
    }

    /* Specifically absent or open, not merely "not ready": BECOMING_READY is
     * normal for seconds after a spin-up and CHANGED resolves itself, and
     * giving up on either would be wrong. */
    cd_media_status_t media = disc_media_status();
    if (media == CD_MEDIA_ABSENT || media == CD_MEDIA_TRAY_OPEN) {
        producer_give_up("disc removed", now);
    }

    /* The stack has refused every command for SUBMIT_STALL_MS while the
     * policy wanted to read. That is not contention, and retrying has
     * already been tried tens of thousands of times. */
    if (fill_state == CD_READ_FILLING && submit_failing &&
        (uint32_t)(now - submit_fail_since_ms) >= SUBMIT_STALL_MS) {
#if MEDIA_TINYUSB_EPX_BULK
        ASYNC_PRINTF("play: no command accepted for %u ms after %lu refusals;"
                     " epx held by ep %02x, wanted by ep %02x\n",
                     (unsigned)SUBMIT_STALL_MS,
                     (unsigned long)stat_submit_fails,
                     hcd_rp2040_epx_conflict_holder,
                     hcd_rp2040_epx_conflict_wanted);
#else
        ASYNC_PRINTF("play: no command accepted for %u ms after %lu refusals\n",
                     (unsigned)SUBMIT_STALL_MS,
                     (unsigned long)stat_submit_fails);
#endif
        producer_give_up("usb stack not accepting commands", now);

        /*
         * And ask for the host stack to be restarted, because giving up only
         * ends the span -- it does nothing about the controller. Without this
         * the wedge outlived the span: three later `play` commands each
         * refused in 2 s, and only a physical replug cleared it.
         *
         * Requested here rather than from disc.c's own 5 s timeout, because a
         * timeout alone is not evidence of a wedge; a slow command can time
         * out with the controller perfectly healthy. "Nothing accepted for
         * 2 s while the policy wants to read" is the evidence, and this is
         * the only place that knows it.
         */
        disc_request_restart("bulk endpoint wedged");
    }

    /*
     * Pre-roll: let the consumer start once there is a cushion, or at once if
     * the whole span is already buffered (a very short span).
     *
     * The level > 0 guard is what stops a span that produced nothing at all
     * from starting. `producer_done` with an empty ring is not a short span,
     * it is a span that never got a single sector -- a `play` issued while
     * the USB stack is wedged, say. Without the guard, pre-roll declared
     * "buffered 0 sectors, starting", enabled the output, and the end-of-span
     * test silenced it again one iteration later; core 1 could get a pop into
     * that window and the report would blame the span for an underrun it
     * could not possibly have avoided. Two of three attempts did.
     */
    if (state == ST_PREROLL && cd_ring_level() > 0 &&
        (cd_ring_level() >= PREROLL_SECTORS || producer_done)) {
        state = ST_PLAYING;
        audio_mode = AUDIO_PLAY;
        __dmb();
        ASYNC_PRINTF("play: buffered %lu sectors, starting\n",
               (unsigned long)cd_ring_level());
    }

    /*
     * End of the span: nothing more is coming and the ring is empty.
     *
     * This used to also require played_sectors() to have reached the span
     * length, which was redundant -- producer_done plus an empty ring already
     * means everything that will ever be pushed has been popped -- and became
     * wrong once the producer could give up early. After a give-up the cursor
     * never reaches span_end, so that test would never pass and playback
     * would underrun forever instead of ending.
     *
     * ST_PREROLL counts as well as ST_PLAYING, because a span that produced
     * nothing now stays in pre-roll (see the guard above) and would otherwise
     * sit there buffering an empty ring that nothing is going to fill.
     */
    if (producer_done && cd_ring_level() == 0 &&
        (state == ST_PLAYING || state == ST_PREROLL)) {
        audio_mode = AUDIO_SILENT;
        __dmb();
        const char *why = give_up_reason ? give_up_reason : "end of audio";
        if (!give_up_reason) {
            ASYNC_PRINTF("play: end of audio\n");
        } else if (state == ST_PLAYING) {
            ASYNC_PRINTF("play: buffer played out\n");
        }
        /* Nothing printed from pre-roll: producer_give_up() has already said
         * there was nothing to play out, and transport_stop() names the
         * reason. A third line would be two too many. */
        transport_stop(why);
        return;
    }

    if (!monitor || state == ST_PAUSED) {
        return;
    }
    if ((int32_t)(now - next_monitor_ms) < 0) {
        return;
    }
    next_monitor_ms = now + MONITOR_INTERVAL_MS;

    const cd_toc_t *toc = pos_toc();
    uint32_t lba = playing_lba();
    uint8_t tr = cd_player_track_at(toc, lba);
    char pos[16], len[16];
    cd_format_mmss(cd_player_track_offset(toc, tr, lba), pos, sizeof(pos));
    cd_format_mmss(cd_player_track_length(toc, tr), len, sizeof(len));

    cd_ring_stats_t r;
    cd_ring_get_stats(&r);
    media_i2s_stats_t a;
    media_i2s_get_stats(&a);
    ASYNC_PRINTF("%s: track %u %s/%s  ring %lu%%  drive %s  underruns %llu/%lu/%lu\n",
           state_str(), tr, pos, len,
           (unsigned long)(cd_ring_fill_permille() / 10u), drive_str(),
           (unsigned long long)r.underruns,
           (unsigned long)a.starved, (unsigned long)a.late);
}

/* --- Console ------------------------------------------------------------ */

static void cmd_toc(void) {
    if (!disc_has_toc()) {
        printf("no TOC yet\n");
        return;
    }
    const cd_toc_t *toc = disc_toc();
    printf("--- disc: %u tracks ---\n", toc->count);
    for (uint8_t i = 0; i < toc->count; i++) {
        const cd_track_t *tr = &toc->tracks[i];
        char len[16];
        cd_format_mmss(tr->length_sectors, len, sizeof(len));
        printf("  track %2u  %s  start LBA %7ld  %s\n", tr->number,
               tr->is_audio ? "audio" : "data ", (long)tr->start_lba, len);
    }
    uint8_t first = cd_player_first_audio(toc);
    uint32_t s = 0, e = 0;
    if (first != CD_PLAYER_NO_TRACK && cd_player_span(toc, first, &s, &e)) {
        char len[16];
        cd_format_mmss(e - s, len, sizeof(len));
        printf("  playable span from track %u: LBA %lu..%lu (%s)\n", first,
               (unsigned long)s, (unsigned long)e, len);
    }
}

static void cmd_status(void) {
    printf("state       %s\n", state_str());
    if (state != ST_STOPPED) {
        const cd_toc_t *toc = pos_toc();
        uint32_t lba = playing_lba();
        uint8_t tr = cd_player_track_at(toc, lba);
        char pos[16], len[16], spn[16];
        cd_format_mmss(cd_player_track_offset(toc, tr, lba), pos, sizeof(pos));
        cd_format_mmss(cd_player_track_length(toc, tr), len, sizeof(len));
        cd_format_mmss(span_end - span_start, spn, sizeof(spn));
        printf("track       %u, %s of %s\n", tr, pos, len);
        printf("span        track %u, LBA %lu..%lu (%s)\n", span_track,
               (unsigned long)span_start, (unsigned long)span_end, spn);
        printf("playing LBA %lu, producer at %lu (%lu ahead)\n",
               (unsigned long)lba, (unsigned long)lba_next,
               (unsigned long)(lba_next > lba ? lba_next - lba : 0));
    }
    printf("ring        %lu/%lu sectors (%lu%%, %lu.%lu s of audio)\n",
           (unsigned long)cd_ring_level(), (unsigned long)cd_ring_usable(),
           (unsigned long)(cd_ring_fill_permille() / 10u),
           (unsigned long)(cd_ring_level() / CD_SECTORS_PER_SECOND),
           (unsigned long)((cd_ring_level() % CD_SECTORS_PER_SECOND) * 10u
                           / CD_SECTORS_PER_SECOND));
    printf("drive       %s, %s\n",
           disc_present() ? "present" : "absent",
           disc_ready() ? "ready" : "not ready");
    printf("chunk       %lu sectors per command\n", (unsigned long)chunk_pref);
    if (!disc_c2_probed()) {
        printf("c2          %s, drive not asked yet\n",
               c2_want ? "wanted" : "off");
    } else if (!disc_c2_supported()) {
        /* Said plainly, because the alternative is a clean-looking zero. */
        printf("c2          unavailable: this drive does not report C2\n");
    } else if (!c2_want) {
        printf("c2          off (drive supports it)\n");
    } else if (c2_stats.sectors_seen == 0u) {
        printf("c2          on, no sectors read yet\n");
    } else {
        printf("c2          %lu/%lu sectors flagged, %lu severe,"
               " %llu bytes\n",
               (unsigned long)c2_stats.sectors_flagged,
               (unsigned long)c2_stats.sectors_seen,
               (unsigned long)c2_stats.sectors_severe,
               (unsigned long long)c2_stats.bytes_flagged);
        if (c2_stats.worst_run != 0u) {
            printf("c2 worst    %lu consecutive bytes at LBA %lu\n",
                   (unsigned long)c2_stats.worst_run,
                   (unsigned long)c2_stats.worst_lba);
        }
    }
    printf("drive state %s (watermarks %u%%/%u%%, %lu..%lu sectors)\n",
           drive_str(), (unsigned)water_low_pct, (unsigned)water_high_pct,
           (unsigned long)((uint64_t)cd_ring_usable() * water_low_pct / 100u),
           (unsigned long)((uint64_t)cd_ring_usable() * water_high_pct / 100u));
}

/*
 * The framebuffer as ASCII over UART. The only way to check the layout when
 * the panel is not in front of you -- or not fitted at all, since ui_task()
 * renders regardless of whether a panel answered.
 *
 * 32 rows of 128 characters is 4.2 kB, which at 115200 baud blocks core 0 for
 * about 370 ms. That is deliberate and safe rather than overlooked: the ring
 * holds at least 23 s of audio at the low watermark, so 370 ms of not reading
 * the drive costs 28 sectors of headroom out of 1749.
 */
/*
 * CD-Text printing. The reading is disc.c's job -- it owns the lead-in and
 * reads CD-Text once per disc straight after the TOC -- so this is only a
 * view of what is already decoded.
 */
static const char *cdtext_pack_name(uint8_t id1) {
    switch (id1) {
        case 0x80: return "TITLE";
        case 0x81: return "PERFORMER";
        case 0x82: return "SONGWRITER";
        case 0x83: return "COMPOSER";
        case 0x84: return "ARRANGER";
        case 0x85: return "MESSAGE";
        case 0x86: return "DISC ID";
        case 0x87: return "GENRE";
        case 0x88: return "TOC";
        case 0x89: return "TOC2";
        case 0x8d: return "CLOSED";
        case 0x8e: return "UPC/ISRC";
        case 0x8f: return "SIZE";
        default:   return "?";
    }
}

static void cdtext_print_packs(void) {
    size_t bytes = 0;
    const uint8_t *packs = disc_text_packs(&bytes);
    if (packs == NULL) {
        return;
    }
    size_t count = bytes / CD_TEXT_PACK_BYTES;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *q = &packs[i * CD_TEXT_PACK_BYTES];
        char text[13];
        for (unsigned c = 0; c < 12u; c++) {
            uint8_t ch = q[4u + c];
            /* A pack's 12 bytes are not a string: they can hold the tail of
             * one, a NUL separator and the head of the next. Show the shape
             * rather than pretending otherwise. */
            text[c] = (ch == 0u) ? '.' : ((ch >= 0x20u && ch < 0x7fu)
                                              ? (char)ch : '?');
        }
        text[12] = '\0';
        printf("  %3lu  %02x %-10s trk %2u seq %3u blk %02x %s |%s|\n",
               (unsigned long)i, q[0], cdtext_pack_name(q[0]), q[1], q[2],
               q[3], cd_text_pack_crc_ok(q) ? "ok " : "CRC", text);
    }
}

static void cmd_cdtext(bool raw) {
    const cd_text_t *t = disc_text();
    if (t == NULL) {
        printf("cdtext: none for this disc%s\n",
               disc_has_toc() ? "" : " (no TOC yet)");
        return;
    }

    if (raw) {
        cdtext_print_packs();
    }

    printf("\n--- CD-Text (%s, %s) ---\n",
           cd_text_language_str(t->language),
           cd_text_charset_str(t->charset));
    printf("  disc      %s\n", cd_text_disc_title(t));
    const char *dp = cd_text_disc_performer(t);
    if (dp[0] != '\0') {
        printf("            %s\n", dp);
    }

    const cd_toc_t *toc = disc_toc();
    uint8_t last = toc ? toc->last_track : t->last_track;
    for (uint8_t tr = 1; tr <= last && tr < CD_TEXT_MAX_TRACKS; tr++) {
        const char *ti = cd_text_track_title(t, tr);
        const char *pe = cd_text_track_performer(t, tr);
        if (ti[0] == '\0' && pe[0] == '\0') {
            continue;
        }
        printf("  track %2u  %s%s%s\n", tr, ti,
               (pe[0] != '\0') ? " -- " : "", pe);
    }

    if (t->bad_crc > 0u || t->truncated > 0u || t->arena_full) {
        /* Worth saying out loud: a dropped pack corrupts the stream around
         * it, so this is "the text may be wrong", not "slightly short". */
        printf("  warning   %u bad CRC, %u truncated%s\n", t->bad_crc,
               t->truncated, t->arena_full ? ", arena full" : "");
    }
    printf("\n");
}

/*
 * Tray control: START STOP UNIT with LoEj set.
 *
 * IMMED is set, so the drive answers as soon as it has accepted the command
 * rather than when the tray has finished moving. That is not impatience. A
 * tray takes a second or three, and a command still outstanding at the 5 s
 * timeout is now treated as evidence of a wedged endpoint -- it sets
 * disc.c's wedge_suspect, and a refused submit after that restarts the whole
 * host stack. Waiting for a slow tray would make an ordinary eject look
 * exactly like the failure that recovery exists for.
 *
 * Nothing is lost by not waiting: the result arrives through the machinery
 * that already exists. The TEST UNIT READY poll reports `tray open` on the
 * way out and `medium changed` on the way back, the TOC is discarded and
 * re-read either side, and CD-Text follows the TOC. The console shows all of
 * it without this command knowing anything about trays.
 */
static void startstop_done(bool ok, uint8_t csw, uint32_t residue, void *ctx) {
    (void)residue;
    const char *what = (const char *)ctx;
    if (!ok) {
        ASYNC_PRINTF("%s: the drive refused it (CSW %u)\n", what, csw);
        return;
    }
    ASYNC_PRINTF("%s: accepted; watch for the tray\n", what);
}

static void cmd_tray(bool load) {
    const char *what = load ? "close" : "eject";

    if (!disc_present()) {
        /*
         * Distinguish the two ways this fails. "No drive" was technically
         * true for a device that had enumerated but was never claimed as
         * mass storage, and sent a person looking at the wrong thing: the
         * attach line had printed, so of course there was a drive.
         */
        uint8_t daddr = disc_attached_daddr();
        if (daddr != 0) {
            printf("%s: device at address %u has not answered as mass storage\n"
                   "       yet. Give it a second and retry; if it never does,\n"
                   "       flash usb_enum.uf2 to see what it reports.\n",
                   what, daddr);
        } else {
            printf("%s: no drive\n", what);
        }
        return;
    }

    /*
     * Typing `eject` is an explicit "I am done with this disc", so stop
     * first and discard the buffer. Letting the normal path handle it would
     * open the tray and then keep playing for another forty seconds from
     * RAM, which is the right answer for the tray *button* and a strange one
     * for a command the person just typed.
     */
    if (!load && state != ST_STOPPED) {
        transport_stop(what);
    }

    if (disc_busy()) {
        printf("%s: the drive is busy, try again\n", what);
        return;
    }

    uint8_t cdb[16];
    size_t n = cd_cdb_start_stop_unit(cdb, load /* start */, true /* LoEj */,
                                      true /* immediate */);
    if (!disc_submit(cdb, n, NULL, 0, startstop_done, (void *)what)) {
        printf("%s: could not issue the command\n", what);
        return;
    }
    printf("%s: asking the drive...\n", what);
}

/*
 * Wiring check. The raw mask is what the pins actually read after inversion,
 * so with nothing pressed it should be 0x00 -- anything else means a pin is
 * stuck, miswired, or the active level is set the wrong way round in
 * boards/rp2350_media_dev.h.
 */
static void cmd_buttons(void) {
    const uint8_t raw = controls_raw();
    printf("buttons: GPIO%u..%u, active %s, raw 0x%02x, debounced 0x%02x\n",
           (unsigned)PICO_MEDIA_BTN_BASE_PIN,
           (unsigned)PICO_MEDIA_BTN_BASE_PIN + (unsigned)BTN_COUNT - 1u,
           PICO_MEDIA_BTN_ACTIVE_LOW ? "low" : "high", raw, btn_state.stable);
    for (unsigned i = 0; i < (unsigned)BTN_COUNT; i++) {
        printf("  GPIO%-2u %-9s %s\n", (unsigned)PICO_MEDIA_BTN_BASE_PIN + i,
               btn_name((btn_id_t)i),
               (raw & (1u << i)) ? "PRESSED" : "-");
    }
    printf("  %llu presses since boot\n",
           (unsigned long long)stat_button_presses);
    if (scrubbing) {
        printf("  seeking: LBA %lu in [%lu..%lu]\n", (unsigned long)scrub.lba,
               (unsigned long)scrub_low, (unsigned long)scrub_high);
    }
}

static void cmd_panel(void) {
    char row[SH1122_WIDTH + 1];
    panel_status_t st;
    panel_build(&st);
    panel_render(&screen, &st);
    printf("panel: %s, disc %s, lid %s, dirty bands 0x%02x\n",
           ui_phase_word(st.phase),
           st.disc == PANEL_DISC_ABSENT    ? "absent"
           : st.disc == PANEL_DISC_SPINNING ? "spinning"
                                            : "still",
           st.lid_open ? "OPEN" : "shut",
           sh1122_fb_dirty_mask(&screen));
    for (int y = 0; y < SH1122_HEIGHT; y++) {
        sh1122_fb_row_str(&screen, y, row, sizeof(row));
        printf("|%s|\n", row);
    }
    printf("sh1122: SPI%d at %lu Hz, %s\n", PICO_MEDIA_OLED_SPI,
           (unsigned long)sh1122_clock_hz(),
           sh1122_present() ? "initialised" : "not initialised");
    printf("        4-wire SPI is write-only, so this says nothing about a\n"
           "        panel being connected. The dump above is the truth.\n");
}

static void cmd_screen(void) {
    char row[SSD1306_WIDTH + 1];
    ui_status_t st;
    ui_build(&st);
    ui_render(&oled, &st);

    printf("\n%ux%u, phase %s, dirty pages %02x\n", SSD1306_WIDTH, SSD1306_HEIGHT,
           ui_phase_word(st.phase), ssd1306_fb_dirty_mask(&oled));
    for (int y = 0; y < SSD1306_HEIGHT; y++) {
        ssd1306_fb_row_str(&oled, y, row, sizeof(row));
        printf("|%s|\n", row);
    }
    if (ssd1306_present()) {
        printf("oled: 0x%02x, %lu I2C errors\n", ssd1306_address(),
               (unsigned long)ssd1306_errors());
    } else {
        printf("oled: not present%s\n",
               ssd1306_errors() ? " (gave up after I2C errors)" : "");
    }
    printf("\n");
}

static void cmd_help(void) {
    printf(
        "\ncommands:\n"
        "  help              this list\n"
        "  toc               list the tracks\n"
        "  play [track]      play from a track (default: first audio, or resume)\n"
        "  pause             silence the output, keep the buffer and the clocks\n"
        "  stop              stop and empty the buffer\n"
        "  next              skip to the next audio track\n"
        "  prev              back a track, or restart this one if >%us in\n"
        "  status            state, position, buffer fill\n"
        "  stats             the full playback report\n"
        "  chunk <n>         sectors per READ CD command (1..%u)\n"
        "  water <lo> <hi>   read-ahead watermarks, %% of the ring (now %u/%u)\n"
        "  badmax <n>        consecutive unreadable sectors tolerated"
        " (now %u, 0 = no limit)\n"
        "  stall <seconds>   stop reading, to prove the buffer carries playback\n"
        "  mon               toggle the periodic status line\n"
        "  screen            print what the OLED is showing, as text\n"
        "  panel             print what the 256x64 display is showing\n"
        "  buttons           show the transport buttons and their wiring\n"
        "  cdtext [raw]      show CD-Text; `raw` also lists the packs\n"
        "  eject             stop, and open the tray\n"
        "  c2 [on|off|retry] C2 error pointers: what the drive reports\n"
        "  i2c [scan|recover] the I2C bus: state, who answers, unwedge it\n"
        "  close             close the tray\n\n",
        (unsigned)CD_PLAYER_RESTART_SECONDS,
        (unsigned)CD_READ_MAX_SECTORS_PER_CMD,
        (unsigned)CD_RING_LOW_WATERMARK_PCT,
        (unsigned)CD_RING_HIGH_WATERMARK_PCT,
        (unsigned)bad_max);
}

/*
 * `c2` -- what the drive said, what the setting is, and what has been seen.
 *
 * Worth its own command rather than just a line in `stats` because the
 * capability is the thing that makes the numbers mean anything, and a reader
 * who does not know that will otherwise read a zero as good news.
 */
/*
 * Read accuracy, in units that mean something.
 *
 * Flagged bytes are not a useful headline -- four of them might be one ruined
 * sample or four separate ones -- so the figure given is stereo frames, which
 * is exactly one 16-bit sample per channel and converts straight to time.
 * Sectors are quoted as seconds of audio for the same reason.
 *
 * The denominator is spelled out rather than reduced to a percentage: at
 * these rates a percentage is all nines and tells nobody anything, whereas
 * "3 samples in 9,261,000" is a fact a person can weigh.
 */
static void cmd_c2_accuracy(void) {
    const uint64_t frames = (uint64_t)c2_stats.sectors_seen *
                            (uint64_t)CD_FRAMES_PER_SECTOR;
    if (frames == 0u) {
        return;
    }
    const uint32_t secs = c2_stats.sectors_seen / CD_SECTORS_PER_SECOND;

    printf("c2: %lu sectors checked = %lu:%02lu of audio, %llu samples\n",
           (unsigned long)c2_stats.sectors_seen,
           (unsigned long)(secs / 60u), (unsigned long)(secs % 60u),
           (unsigned long long)frames);

    if (c2_stats.frames_flagged == 0u) {
        printf("c2: 0 samples concealed -- nothing the drive read was\n"
               "c2: unrecoverable, so the audio is as the disc records it\n");
        return;
    }

    /* Duration of affected audio. Tenths of a millisecond, because a handful
     * of samples is well under a millisecond and rounding it to 0 ms would
     * read as "nothing happened". */
    const uint64_t tenths_ms =
        (c2_stats.frames_flagged * 10000u) /
        ((uint64_t)CD_FRAMES_PER_SECTOR * CD_SECTORS_PER_SECOND);
    const uint64_t ppm = (c2_stats.frames_flagged * 1000000u) / frames;

    printf("c2: %llu samples concealed = %llu.%llu ms of audio, %llu ppm\n",
           (unsigned long long)c2_stats.frames_flagged,
           (unsigned long long)(tenths_ms / 10u),
           (unsigned long long)(tenths_ms % 10u),
           (unsigned long long)ppm);
}

static void cmd_c2(void) {
    if (!disc_present()) {
        printf("c2: no drive\n");
        return;
    }
    if (!disc_c2_probed()) {
        printf("c2: the drive has not answered MODE SENSE page 2Ah yet\n");
        return;
    }

    printf("c2: drive %s C2 error pointers\n",
           disc_c2_supported() ? "reports" : "does NOT report");
    printf("c2: setting is %s\n", c2_want ? "on" : "off");
    printf("c2: %s\n", c2_active() ? "active -- 2646 bytes per sector"
                                    : "not active -- 2352 bytes per sector");

    if (!disc_c2_supported()) {
        /* Spelled out because it is the whole trap: MMC has the drive return
         * a zero-filled block, so a player that skipped this check would show
         * a flawless error rate on a drive that measures nothing at all. */
        printf("c2: this drive would return 294 zero bytes per sector, which\n"
               "c2: is identical to a perfect read -- so no C2 figure from it\n"
               "c2: could be believed, and none is reported.\n");
        return;
    }

    if (c2_stats.sectors_seen == 0u) {
        printf("c2: no sectors examined yet\n");
        return;
    }

    cmd_c2_accuracy();
    printf("c2: %lu sectors examined, %lu flagged (%lu severe)\n",
           (unsigned long)c2_stats.sectors_seen,
           (unsigned long)c2_stats.sectors_flagged,
           (unsigned long)c2_stats.sectors_severe);
    printf("c2: %llu bytes flagged in total\n",
           (unsigned long long)c2_stats.bytes_flagged);
    if (c2_stats.worst_run != 0u) {
        printf("c2: worst run %lu consecutive bytes at LBA %lu\n",
               (unsigned long)c2_stats.worst_run,
               (unsigned long)c2_stats.worst_lba);
    }
    if (c2_stats.sectors_flagged == 0u) {
        printf("c2: the drive corrected everything it read\n");
    }
}

static void skip_spaces(const char **p) {
    while (**p == ' ' || **p == '\t') {
        (*p)++;
    }
}

static bool next_u32(const char **p, uint32_t *out) {
    skip_spaces(p);
    if (**p < '0' || **p > '9') {
        return false;
    }
    uint32_t v = 0;
    while (**p >= '0' && **p <= '9') {
        v = v * 10u + (uint32_t)(**p - '0');
        (*p)++;
    }
    *out = v;
    return true;
}

/* --- the I2C bus ---------------------------------------------------- */

static void cmd_i2c_scan(void) {
    uint8_t found[16];
    const unsigned n = i2c_bus_scan(found, (unsigned)(sizeof(found)));
    if (n == 0) {
        printf("i2c: nothing answered between 0x%02x and 0x%02x\n",
               I2C_BUS_SCAN_FIRST, I2C_BUS_SCAN_LAST);
        printf("i2c: with no module fitted there are no pull-ups either, so"
               " this is also what a disconnected bus looks like\n");
        return;
    }
    printf("i2c: %u device%s answered:", n, n == 1 ? "" : "s");
    for (unsigned i = 0; i < n && i < sizeof(found); i++) {
        printf(" 0x%02x", found[i]);
    }
    if (n > sizeof(found)) {
        printf(" ... (%u more not listed)", (unsigned)(n - sizeof(found)));
    }
    printf("\n");
}

static void cmd_i2c(void) {
    printf("i2c: bus %d, SDA GPIO%d, SCL GPIO%d, %lu kHz, %s\n",
           PICO_DEFAULT_I2C, PICO_DEFAULT_I2C_SDA_PIN,
           PICO_DEFAULT_I2C_SCL_PIN,
           (unsigned long)(I2C_BUS_BAUD_HZ / 1000u),
           i2c_bus_ready() ? "up" : "NOT INITIALISED");
    printf("i2c: %lu transfers, %lu errors\n",
           (unsigned long)i2c_bus_transfers(), (unsigned long)i2c_bus_errors());
    if (ssd1306_present()) {
        printf("i2c: oled ready at 0x%02x, %lu errors\n",
               ssd1306_address(), (unsigned long)ssd1306_errors());
    } else {
        printf("i2c: oled absent (probed mask 0x%x)\n", ssd1306_probed());
    }
}

static bool word_is(const char **p, const char *word) {
    const char *s = *p;
    /* Skip leading whitespace, as next_u32() does. Without this a second
     * keyword on a line never matches: after "cdtext" the cursor sits on the
     * space before "raw". The same bug was in i2s_test.c; no command took a
     * keyword argument until now, so nothing had tripped over it. */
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

static void run_line(void) {
    const char *p = line;
    skip_spaces(&p);

    if (*p == '\0') {
        return;
    } else if (word_is(&p, "help") || word_is(&p, "?")) {
        cmd_help();
    } else if (word_is(&p, "toc")) {
        cmd_toc();
    } else if (word_is(&p, "play")) {
        uint32_t t = 0;
        if (next_u32(&p, &t)) {
            if (t == 0 || t > CD_MAX_TRACKS) {
                printf("usage: play [1..%u]\n", CD_MAX_TRACKS);
            } else {
                (void)transport_play((uint8_t)t);
            }
        } else {
            transport_play_or_resume();
        }
    } else if (word_is(&p, "pause")) {
        transport_pause();
    } else if (word_is(&p, "stop")) {
        if (state == ST_STOPPED) {
            printf("play: already stopped\n");
        } else {
            transport_stop("stop command");
        }
    } else if (word_is(&p, "next")) {
        transport_skip(true);
    } else if (word_is(&p, "prev")) {
        transport_skip(false);
    } else if (word_is(&p, "status")) {
        cmd_status();
    } else if (word_is(&p, "stats")) {
        report_playback("on request");
    } else if (word_is(&p, "chunk")) {
        uint32_t n = 0;
        if (next_u32(&p, &n) && n >= 1 && n <= CD_READ_MAX_SECTORS_PER_CMD) {
            chunk_pref = n;
            printf("chunk: %lu sectors per command\n", (unsigned long)n);
        } else {
            printf("usage: chunk <1..%u>\n", CD_READ_MAX_SECTORS_PER_CMD);
        }
    } else if (word_is(&p, "badmax")) {
        uint32_t n = 0;
        if (!next_u32(&p, &n)) {
            printf("usage: badmax <sectors>   (0 = no limit, default %u)\n",
                   (unsigned)CD_READ_MAX_CONSECUTIVE_BAD);
        } else {
            bad_max = n;
            if (n == 0) {
                printf("badmax: no limit; silence is substituted for as long"
                       " as reads keep failing\n");
            } else {
                printf("badmax: give up after %lu consecutive unreadable"
                       " sectors (%lu.%lu s of silence)\n",
                       (unsigned long)n,
                       (unsigned long)(n / CD_SECTORS_PER_SECOND),
                       (unsigned long)((n * 10u / CD_SECTORS_PER_SECOND) % 10u));
            }
        }
    } else if (word_is(&p, "stall")) {
        uint32_t secs = 0;
        if (!next_u32(&p, &secs) || secs == 0 || secs > 120) {
            printf("usage: stall <1..120>  (seconds to stop reading)\n");
        } else if (state != ST_PLAYING) {
            printf("stall: only meaningful while playing\n");
        } else {
            stall_ms_requested = secs * 1000u;
            stall_until_ms = to_ms_since_boot(get_absolute_time()) + stall_ms_requested;
            stall_active = true;
            printf("stall: no reads for %lu s; ring is %lu%% (%lu sectors, %lu s of"
                   " audio)\n",
                   (unsigned long)secs,
                   (unsigned long)(cd_ring_fill_permille() / 10u),
                   (unsigned long)cd_ring_level(),
                   (unsigned long)(cd_ring_level() / CD_SECTORS_PER_SECOND));
        }
    } else if (word_is(&p, "water")) {
        uint32_t lo = 0, hi = 0;
        if (!next_u32(&p, &lo) || !next_u32(&p, &hi)) {
            printf("usage: water <low%%> <high%%>\n");
        } else if (lo >= hi || hi > 100) {
            /* low < high is what makes it hysteresis rather than a single
             * threshold the level would chatter across. */
            printf("water: need low < high <= 100\n");
        } else {
            water_low_pct = (uint8_t)lo;
            water_high_pct = (uint8_t)hi;
            printf("water: fill below %lu%%, stop at %lu%% (%lu..%lu sectors)\n",
                   (unsigned long)lo, (unsigned long)hi,
                   (unsigned long)((uint64_t)cd_ring_usable() * lo / 100u),
                   (unsigned long)((uint64_t)cd_ring_usable() * hi / 100u));
        }
    } else if (word_is(&p, "screen")) {
        cmd_screen();
    } else if (word_is(&p, "panel")) {
        cmd_panel();
    } else if (word_is(&p, "buttons")) {
        cmd_buttons();
    } else if (word_is(&p, "c2")) {
        if (word_is(&p, "on")) {
            c2_want = true;
            printf("c2: on%s\n", disc_c2_supported()
                                      ? ""
                                      : " (but this drive does not report C2)");
        } else if (word_is(&p, "off")) {
            c2_want = false;
            printf("c2: off\n");
        } else if (word_is(&p, "retry")) {
            disc_c2_retry();
            printf("c2: will ask the drive again\n");
        } else {
            cmd_c2();
        }
    } else if (word_is(&p, "i2c")) {
        if (word_is(&p, "scan")) {
            cmd_i2c_scan();
        } else if (word_is(&p, "recover")) {
            /* Nine clocks and a STOP, for a device holding SDA low. Says
             * what it found rather than claiming success. */
            printf("i2c: bus %s after clocking it free\n",
                   i2c_bus_recover() ? "released" : "STILL HELD LOW");
        } else {
            cmd_i2c();
        }
    } else if (word_is(&p, "cdtext")) {
        cmd_cdtext(word_is(&p, "raw"));
    } else if (word_is(&p, "eject")) {
        cmd_tray(false);
    } else if (word_is(&p, "close")) {
        cmd_tray(true);
    } else if (word_is(&p, "mon")) {
        monitor = !monitor;
        printf("mon: %s\n", monitor ? "on" : "off");
    } else {
        printf("unknown command. `help` for the list.\n");
    }
}

static void console_task(void) {
    int c = getchar_timeout_us(0);
    while (c != PICO_ERROR_TIMEOUT) {
        if (c == '\r' || c == '\n') {
            printf("\n");
            line[line_len] = '\0';
            /* Cleared BEFORE run_line(), so that an ASYNC_PRINTF reached
             * from a command does not redraw a line the user has already
             * submitted. run_line() reads `line`, which stays terminated. */
            line_len = 0;
            run_line();
            console_show();
        } else if (c == 8 || c == 127) {
            if (line_len > 0) {
                line_len--;
                printf("\b \b");
            }
        } else if (c >= ' ' && c < 127 && line_len < sizeof(line) - 1) {
            line[line_len++] = (char)c;
            putchar(c);
        }
        c = getchar_timeout_us(0);
    }
}

/* --- main --------------------------------------------------------------- */

int main(void) {
    media_stdio_early();
    printf("\n\n=== playback with display (M7) ===\n");
    printf("boot      : alive at %lu kHz; configuring clock and PSRAM...\n",
           (unsigned long)(clock_get_hz(clk_sys) / 1000u));

    bool psram_ok = media_init_clock_and_psram();
    media_stdio_resync();

    printf("sys clock : %lu kHz\n", (unsigned long)(clock_get_hz(clk_sys) / 1000u));
    printf("PSRAM     : %s\n", psram_ok ? "initialised" : "FAILED");
    printf("i2s rate  : %lu.%03lu Hz, DATA GPIO%d BCLK GPIO%d LRCLK GPIO%d\n",
           (unsigned long)(MEDIA_I2S_FS_MILLIHZ / 1000u),
           (unsigned long)(MEDIA_I2S_FS_MILLIHZ % 1000u),
           PICO_MEDIA_I2S_DATA_PIN, PICO_MEDIA_I2S_BCLK_PIN,
           PICO_MEDIA_I2S_LRCLK_PIN);
    printf("ring      : %lu sectors usable (%lu s of audio)\n",
           (unsigned long)cd_ring_usable(),
           (unsigned long)(cd_ring_usable() / CD_SECTORS_PER_SECOND));
    printf("watermarks: fill below %u%%, stop at %u%%\n",
           (unsigned)CD_RING_LOW_WATERMARK_PCT,
           (unsigned)CD_RING_HIGH_WATERMARK_PCT);
    printf("preroll   : %u sectors (%u s)\n",
           (unsigned)PREROLL_SECTORS, (unsigned)(PREROLL_SECTORS / CD_SECTORS_PER_SECOND));

    cd_ring_reset();

    /* Core 1 owns the I2S driver, so it must claim the PIO and the DMA IRQ
     * itself. Launch it before the USB stack so the DAC's PLL is locked on
     * silence well before the first sector arrives. */
    multicore_launch_core1(core1_audio);
    sleep_ms(50);
    printf("audio     : core 1 running, output silent\n");

    /* After the clock change: the I2C divisor is derived from clk_peri, so
     * bringing the panel up any earlier would leave it at the wrong baud. */
    bool oled_ok = ssd1306_init();
    if (oled_ok) {
        printf("oled      : SSD1306 128x32 at 0x%02x on I2C%d"
               " (SDA GPIO%d, SCL GPIO%d)\n",
               ssd1306_address(), PICO_DEFAULT_I2C,
               PICO_DEFAULT_I2C_SDA_PIN, PICO_DEFAULT_I2C_SCL_PIN);
        if (ssd1306_probed() == 3u) {
            /* docs/project_proposal.md open item 1: J9 and the M1 OLED
             * footprint share I2C1. Two answers means both are fitted. */
            printf("oled      : NOTE 0x3c and 0x3d both answered -- two"
                   " displays on I2C1\n");
        }
        ssd1306_fb_all_dirty(&oled);
    } else {
        printf("oled      : none found at 0x%02x or 0x%02x on I2C%d;"
               " running without a display\n",
               SSD1306_ADDR_PRIMARY, SSD1306_ADDR_SECONDARY, PICO_DEFAULT_I2C);
        printf("oled      : `screen` still prints the layout over UART\n");
    }

    sh1122_init();
    sh1122_fb_all_dirty(&screen);
    printf("panel     : SH1122 256x64 on SPI%d at %lu Hz"
           " (SCK GPIO%d, MOSI GPIO%d, CS GPIO%d, DC GPIO%d, RES GPIO%d)\n",
           PICO_MEDIA_OLED_SPI, (unsigned long)sh1122_clock_hz(),
           PICO_MEDIA_OLED_SCK_PIN, PICO_MEDIA_OLED_MOSI_PIN,
           PICO_MEDIA_OLED_CS_PIN, PICO_MEDIA_OLED_DC_PIN,
           PICO_MEDIA_OLED_RESET_PIN);
    printf("panel     : write-only bus, so this is not a probe;"
           " `panel` dumps the screen over UART\n");

    controls_init();
    printf("buttons   : 7 on GPIO%u..%u, active %s, %u ms debounce"
           " (play, seek-, seek+, stop, pause, prev, next)\n",
           (unsigned)PICO_MEDIA_BTN_BASE_PIN,
           (unsigned)PICO_MEDIA_BTN_BASE_PIN + (unsigned)BTN_COUNT - 1u,
           PICO_MEDIA_BTN_ACTIVE_LOW ? "low" : "high",
           (unsigned)BTN_DEBOUNCE_MS);
    if (controls_raw() != 0u) {
        printf("buttons   : NOTE 0x%02x reads as pressed with nothing touched"
               " -- check the wiring, or PICO_MEDIA_BTN_ACTIVE_LOW\n",
               controls_raw());
    }

    disc_init();
    printf("usb       : host started; waiting for a drive\n");
    printf("\nIf the DAC is silent, check its SCK pin is tied to GND"
           " (docs/hardware.md).\n");
    cmd_help();
    printf("> ");

    for (;;) {
        disc_task();
        play_task();
        /* Rendering is throttled inside ui_task(); the page push is not, so
         * a whole-screen change drains over the next four iterations rather
         * than blocking for 11.5 ms in one. */
        const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
        /* Every iteration, not throttled: the debouncer wants to see contact
         * bounce, and the seek ramp wants every millisecond of holding. Both
         * are a handful of integer operations on a GPIO read. */
        controls_task(now_ms);
        ui_task(now_ms);
        panel_task(now_ms);
        ssd1306_task(&oled);
        /* One band, about 2 ms, for the same reason the page push above is
         * one page: a whole-screen change drains over the next eight
         * iterations instead of blocking for 16.4 ms in one. */
        sh1122_task(&screen);
        console_task();
    }
}
