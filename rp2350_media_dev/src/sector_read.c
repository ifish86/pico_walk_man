/*
 * M3 -- sector reading.
 *
 * Acceptance (docs/project_proposal.md section 8): reads a full track into
 * the ring with READ CD; the console reports MB/s, retries, and errors; a
 * host-side tool can compare a dump with a known rip.
 *
 * The console is the third part of that, and tools/cdcmp.py is the host side:
 * `dump <lba> <count>` emits plain hex, which cdcmp.py compares against a
 * reference rip, searching for the drive's read offset rather than demanding
 * an exact alignment (no two drives agree on where sector 0 begins).
 *
 * Two read modes, because they measure different things:
 *   read <track>  streams the whole track through the ring, draining as fast
 *                 as sectors arrive. The ring never backs up, so this
 *                 measures what the drive and the USB stack can actually
 *                 sustain -- the MB/s figure M3 asks for.
 *   fill <track>  reads into the ring and never drains, so it stops when the
 *                 ring is full. This is "a full track into the ring" in the
 *                 literal sense, and it exercises the drop counter and the
 *                 real 3499-sector capacity.
 *
 * The stand-in consumer drains through cd_ring_pop_i2s(), the real consumer
 * path, so the whole producer -> PSRAM -> consumer chain is exercised even
 * though there is no I2S yet (that is M4). It runs on core 0 here; core 1
 * takes it over in M5.
 *
 * Console is UART0 via the debug probe (the native USB port is the host port).
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"

#include "tusb.h"

#if MEDIA_TINYUSB_EPX_BULK
/* Bulk runs on the shared EPX hardware, so only one transfer can be in
 * flight on it at a time. See external/tinyusb_epx/README.md. */
#include "tinyusb_epx.h"
#endif

#include "board_init.h"
#include "cd_audio.h"
#include "cd_cdb.h"
#include "cd_c2.h"
#include "cd_crc32.h"
#include "cd_msf.h"
#include "cd_read.h"
#include "cd_ring.h"
#include "cd_toc.h"
#include "disc.h"

/* How many sectors a `dump` may request. Each sector is 2352 bytes, which is
 * 4704 characters of hex, so 8 sectors is already ~37 kB of console output --
 * about three seconds at 115200. Enough for cdcmp.py to find a read offset. */
#define DUMP_MAX_SECTORS 16
#define DUMP_DEFAULT_SECTORS 4

/* Progress line cadence during a long read. */
#define PROGRESS_INTERVAL_MS 2000

/* --- Reader state --- */

typedef enum { MODE_STREAM, MODE_FILL } read_mode_t;

static bool        reading;
static read_mode_t read_mode;
static uint8_t     read_track;
static uint32_t    lba_next;
static uint32_t    lba_end;
static uint32_t    chunk_pref = CD_READ_DEFAULT_SECTORS_PER_CMD;

/* Single-sector isolation after a chunk failure, so one bad sector costs one
 * sector of silence rather than a whole chunk. */
static uint32_t isolate_until_lba;
static uint32_t sector_attempts;

/* In-flight request, remembered so the completion knows what it asked for. */
static uint32_t in_flight_sectors;

/* Statistics for the report M3 requires. */
static uint32_t stat_start_ms;
static uint32_t stat_elapsed_ms;
static uint64_t stat_bytes;
static uint32_t stat_sectors_ok;
static uint32_t stat_sectors_bad;
static uint32_t stat_retries;
static uint32_t stat_short_xfers;
static uint32_t stat_cmds;
static uint32_t stat_crc;
#if MEDIA_TINYUSB_EPX_BULK
/* Snapshot of the driver's cumulative conflict count when this read began,
 * so the report can separate conflicts caused by reading from ones that
 * happened earlier, during enumeration and spin-up. */
static uint32_t stat_epx_conflicts_at_start;
#endif
static uint32_t next_progress_ms;

/* Staging buffer for one READ CD command. Sized to the hard ceiling so the
 * chunk preference can be raised at runtime without reallocating. */
static uint8_t stage[CD_READ_MAX_SECTORS_PER_CMD * CD_SECTOR_BYTES];

/* The stand-in consumer's scratch. The real I2S buffer in M4 lives in SRAM
 * for the same reason: cd_ring_pop_i2s() writes I2S words, and the I2S DMA
 * will only read from SRAM. */
static uint32_t drain_scratch[CD_WORDS_PER_SECTOR];

/* A silent sector, substituted for one that will not read. */
static const uint8_t silence[CD_SECTOR_BYTES] = {0};

/* Buffer for `dump`, separate from the read path so a dump can be taken
 * without disturbing a measurement. */
/* Sized for the C2 stride, so `dump` can ask for error pointers too. */
static uint8_t dump_buf[DUMP_MAX_SECTORS * CD_READ_SECTOR_STRIDE_C2];

/*
 * C2 on the dump path exists to settle one question the MMC document does not
 * state outright: the order of the fields within a returned sector.
 *
 * Everything assumes 2352 bytes of audio followed by 294 bytes of C2. If that
 * is backwards, the audio is sliced 294 bytes out of phase and the checksum
 * will not come close. Since the C2 bytes are stripped before the CRC, a dump
 * of the same range must produce an IDENTICAL crc32 with C2 on and off -- and
 * that equality is the test. It also keeps tools/cdcmp.py working unchanged.
 */
static bool dump_c2 = false;
static uint32_t dump_stride = CD_SECTOR_BYTES;
static uint32_t dump_sectors;
static uint32_t dump_lba;

/* --- Helpers --- */

static void print_rate(const char *label, uint64_t bytes, uint32_t ms) {
    uint32_t kbps = cd_read_kbps(bytes, ms);
    uint32_t centi = cd_read_mbps_centi(bytes, ms);
    /* 1x CD-DA is 176.4 kB/s; express the result as a CD speed multiple too,
     * in tenths, since that is the number the drive was asked for. */
    uint32_t x10 = (ms == 0) ? 0 : (uint32_t)((bytes * 10u) / ((uint64_t)ms * 176u));

    printf("  %-12s %lu kB/s  (%lu.%02lu MB/s, %lu.%lux)\n",
           label,
           (unsigned long)kbps,
           (unsigned long)(centi / 100u), (unsigned long)(centi % 100u),
           (unsigned long)(x10 / 10u), (unsigned long)(x10 % 10u));
}

static void report_read(void) {
    cd_ring_stats_t rs;
    cd_ring_get_stats(&rs);

    printf("\n--- read report: track %u ---\n", read_track);
    printf("  sectors ok   %lu\n", (unsigned long)stat_sectors_ok);
    printf("  sectors bad  %lu  (silence substituted)\n", (unsigned long)stat_sectors_bad);
    printf("  retries      %lu\n", (unsigned long)stat_retries);
    printf("  short xfers  %lu\n", (unsigned long)stat_short_xfers);
    printf("  commands     %lu  (%lu sectors/cmd requested)\n",
           (unsigned long)stat_cmds, (unsigned long)chunk_pref);
    printf("  bytes        %lu\n", (unsigned long)stat_bytes);
    printf("  elapsed      %lu ms\n", (unsigned long)stat_elapsed_ms);
    print_rate("throughput", stat_bytes, stat_elapsed_ms);
    printf("  CRC32        %08lx   (raw sector bytes, zlib variant)\n",
           (unsigned long)stat_crc);
    printf("  ring         pushed %lu popped %lu drops %lu underruns %lu\n",
           (unsigned long)rs.pushed, (unsigned long)rs.popped,
           (unsigned long)rs.drops, (unsigned long)rs.underruns);
    printf("  ring level   %lu / %lu sectors\n",
           (unsigned long)cd_ring_level(), (unsigned long)cd_ring_usable());
#if MEDIA_TINYUSB_EPX_BULK
    /* Should always be zero. Anything else means a control transfer and a
     * bulk transfer wanted the shared EPX hardware at the same moment and
     * one of them was refused, which would show up as a failed command. */
    printf("  epx          conflicts %lu this read, %lu since boot; stale avail %lu\n",
           (unsigned long)(hcd_rp2040_epx_conflicts - stat_epx_conflicts_at_start),
           (unsigned long)hcd_rp2040_epx_conflicts,
           (unsigned long)hcd_rp2040_epx_stale_avail);
    if (hcd_rp2040_epx_conflicts > 0) {
        printf("               first conflict: ep %02x held it, ep %02x refused\n",
               hcd_rp2040_epx_conflict_holder, hcd_rp2040_epx_conflict_wanted);
    }
#endif

    if (stat_sectors_bad == 0 && stat_retries == 0 && stat_short_xfers == 0) {
        printf("  clean read, no retries and no errors\n");
    }
    printf("\n");
}

/* Drain the ring through the real consumer path. Returns sectors drained.
 *
 * Asks cd_ring_level() first rather than popping until it fails. A failed pop
 * counts an underrun, and read_task() runs this hundreds of thousands of
 * times a second, so the speculative pop logged ~7 million underruns across a
 * 20 s read -- which made the one counter that will matter in M4 and M6
 * useless. An underrun should mean the consumer starved, not that the main
 * loop asked when the ring happened to be empty. */
static uint32_t drain_ring(uint32_t max_sectors) {
    uint32_t avail = cd_ring_level();
    if (avail > max_sectors) {
        avail = max_sectors;
    }
    for (uint32_t i = 0; i < avail; i++) {
        if (!cd_ring_pop_i2s(drain_scratch)) {
            return i; /* producer is the only writer, so this should not happen */
        }
    }
    return avail;
}

static void stop_read(const char *why) {
    if (!reading) {
        return;
    }
    stat_elapsed_ms = to_ms_since_boot(get_absolute_time()) - stat_start_ms;
    reading = false;
    disc_set_polling(true);
    if (why) {
        printf("read: stopped (%s)\n", why);
    }
    report_read();
}

/* --- The read loop --- */

static void chunk_done(bool ok, uint8_t csw_status, uint32_t residue, void *ctx);

static void submit_next_chunk(void) {
    uint32_t remaining = lba_end - lba_next;
    uint32_t ring_free = cd_ring_free();
    uint32_t pref = chunk_pref;

    /* While isolating a bad region, read one sector at a time. */
    if (lba_next < isolate_until_lba) {
        pref = 1;
    }

    uint32_t n = cd_read_plan_chunk(remaining, ring_free, pref);
    if (n == 0) {
        return; /* ring full, or nothing left: the caller decides what next */
    }

    uint8_t cdb[16];
    size_t cdb_len = cd_cdb_read_cd(cdb, lba_next, n, false);

    if (!disc_submit(cdb, cdb_len, stage, n * CD_SECTOR_BYTES, chunk_done, NULL)) {
        return; /* slot busy or endpoint contention: retry next loop */
    }
    in_flight_sectors = n;
    stat_cmds++;
}

/* Accept `n` whole sectors from the staging buffer: checksum them, push them
 * into the ring, and advance. */
static void accept_sectors(uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *sec = stage + (size_t)i * CD_SECTOR_BYTES;
        stat_crc = cd_crc32_update(stat_crc, sec, CD_SECTOR_BYTES);
        if (!cd_ring_push(sec)) {
            /* Ring full. In MODE_FILL that is the finish line; in MODE_STREAM
             * it means the drain could not keep up, which is a real finding
             * and is counted by cd_ring as a drop. */
            if (read_mode == MODE_FILL) {
                lba_next += i;
                stat_sectors_ok += i;
                stat_bytes += (uint64_t)i * CD_SECTOR_BYTES;
                stop_read("ring full");
                return;
            }
        }
    }
    lba_next += n;
    stat_sectors_ok += n;
    stat_bytes += (uint64_t)n * CD_SECTOR_BYTES;
}

static void chunk_done(bool ok, uint8_t csw_status, uint32_t residue, void *ctx) {
    (void)ctx;

    if (!reading) {
        return; /* aborted while in flight */
    }

    uint32_t asked_bytes = in_flight_sectors * CD_SECTOR_BYTES;

    if (ok && residue == 0) {
        accept_sectors(in_flight_sectors);
        sector_attempts = 0;
        if (lba_next >= isolate_until_lba) {
            isolate_until_lba = 0;
        }
        return;
    }

    /* A short transfer with a good status: keep the whole sectors that did
     * arrive and resume from there rather than discarding the lot. */
    if (ok && residue < asked_bytes) {
        uint32_t got_bytes = asked_bytes - residue;
        uint32_t whole = got_bytes / CD_SECTOR_BYTES;
        stat_short_xfers++;
        printf("read: short transfer at LBA %lu (%lu of %lu bytes, %lu whole sectors)\n",
               (unsigned long)lba_next, (unsigned long)got_bytes,
               (unsigned long)asked_bytes, (unsigned long)whole);
        if (whole > 0) {
            accept_sectors(whole);
        }
        /* Isolate across the rest of this chunk. */
        isolate_until_lba = lba_next + (in_flight_sectors - whole);
        sector_attempts = 0;
        return;
    }

    /* Hard failure. If this was a multi-sector chunk, drop to single sectors
     * so one bad sector does not cost the whole chunk. */
    if (in_flight_sectors > 1) {
        printf("read: chunk of %lu at LBA %lu failed (CSW %u); isolating\n",
               (unsigned long)in_flight_sectors, (unsigned long)lba_next, csw_status);
        isolate_until_lba = lba_next + in_flight_sectors;
        sector_attempts = 0;
        stat_retries++;
        return;
    }

    sector_attempts++;
    stat_retries++;

    if (sector_attempts < CD_READ_MAX_RETRIES) {
        return; /* submit_next_chunk will try the same LBA again */
    }

    /* Out of retries: substitute silence and move on, logging the LBA as
     * section 6 requires. */
    printf("read: LBA %lu unreadable after %u attempts; substituting silence\n",
           (unsigned long)lba_next, (unsigned)CD_READ_MAX_RETRIES);
    stat_crc = cd_crc32_update(stat_crc, silence, CD_SECTOR_BYTES);
    (void)cd_ring_push(silence);
    lba_next++;
    stat_sectors_bad++;
    stat_bytes += CD_SECTOR_BYTES;
    sector_attempts = 0;
}

static void read_task(void) {
    if (!reading) {
        return;
    }

    /* Drain first, so the ring has room before the next chunk is planned. */
    if (read_mode == MODE_STREAM) {
        (void)drain_ring(64);
    }

    if (lba_next >= lba_end) {
        stat_elapsed_ms = to_ms_since_boot(get_absolute_time()) - stat_start_ms;
        reading = false;
        disc_set_polling(true);
        printf("read: track %u complete\n", read_track);
        report_read();
        return;
    }

    if (!disc_present()) {
        stop_read("drive gone");
        return;
    }

    if (!disc_busy()) {
        submit_next_chunk();
    }

    uint32_t now = to_ms_since_boot(get_absolute_time());
    if ((int32_t)(now - next_progress_ms) >= 0) {
        next_progress_ms = now + PROGRESS_INTERVAL_MS;
        uint32_t done = stat_sectors_ok + stat_sectors_bad;
        uint32_t elapsed = now - stat_start_ms;
        printf("read: %lu/%lu sectors, %lu kB/s, ring %lu\n",
               (unsigned long)done,
               (unsigned long)(done + (lba_end - lba_next)),
               (unsigned long)cd_read_kbps(stat_bytes, elapsed),
               (unsigned long)cd_ring_level());
    }
}

/* --- Commands --- */

/*
 * Start a read. `limit` caps it at that many sectors from the track's start;
 * 0 reads the whole track.
 *
 * The limit exists so a read is repeatable. Comparing the CRC32 of one run
 * against another only means something if both covered exactly the same
 * sectors, and stopping a read by hand never lands on the same sector twice.
 */
static bool start_read(uint8_t track_no, read_mode_t mode, uint32_t limit) {
    const cd_toc_t *t = disc_toc();
    if (!t) {
        printf("read: no TOC yet. Insert a disc and wait for it to be read.\n");
        return false;
    }

    const cd_track_t *tr = cd_toc_find_track(t, track_no);
    if (!tr) {
        printf("read: no track %u on this disc (tracks %u..%u)\n",
               track_no, t->first_track, t->last_track);
        return false;
    }
    if (!tr->is_audio) {
        printf("read: track %u is a data track; skipping it (section 6)\n", track_no);
        return false;
    }
    if (tr->length_sectors == 0) {
        printf("read: track %u has zero length\n", track_no);
        return false;
    }

    cd_ring_reset();

    reading = true;
    read_mode = mode;
    read_track = track_no;
    lba_next = tr->start_lba;
    lba_end = tr->start_lba + tr->length_sectors;
    if (limit > 0 && limit < tr->length_sectors) {
        lba_end = tr->start_lba + limit;
    }
    isolate_until_lba = 0;
    sector_attempts = 0;
    in_flight_sectors = 0;

    stat_bytes = 0;
    stat_sectors_ok = 0;
    stat_sectors_bad = 0;
    stat_retries = 0;
    stat_short_xfers = 0;
    stat_cmds = 0;
    stat_crc = 0;
#if MEDIA_TINYUSB_EPX_BULK
    stat_epx_conflicts_at_start = hcd_rp2040_epx_conflicts;
#endif
    stat_start_ms = to_ms_since_boot(get_absolute_time());
    next_progress_ms = stat_start_ms + PROGRESS_INTERVAL_MS;

    /* Take the command slot: the background TUR poll would otherwise compete
     * with every chunk and halve the throughput we are trying to measure. */
    disc_set_polling(false);

    uint32_t want = lba_end - lba_next;
    char len_str[8];
    cd_format_mmss(want, len_str, sizeof(len_str));
    printf("read: track %u, LBA %lu..%lu (%lu sectors, %s)%s, %s mode, %lu sectors/cmd\n",
           track_no, (unsigned long)lba_next, (unsigned long)(lba_end - 1),
           (unsigned long)want, len_str,
           want < tr->length_sectors ? " [limited]" : "",
           mode == MODE_FILL ? "fill" : "stream", (unsigned long)chunk_pref);
    return true;
}

static void speed_done(bool ok, uint8_t csw_status, uint32_t residue, void *ctx) {
    (void)residue;
    uintptr_t mult = (uintptr_t)ctx;
    if (ok) {
        printf("speed: drive accepted %lux (%lu kB/s)\n",
               (unsigned long)mult, (unsigned long)cd_read_speed_kbps((uint32_t)mult));
    } else {
        /* Section 6: "fall back gracefully if unsupported". A drive that does
         * not implement SET CD SPEED answers ILLEGAL REQUEST; reads still
         * work, just at whatever speed the drive picks. */
        printf("speed: drive rejected SET CD SPEED (CSW %u); continuing at its own speed\n",
               csw_status);
    }
}

static void cmd_speed(uint32_t mult) {
    uint8_t cdb[16];
    uint32_t kbps = cd_read_speed_kbps(mult);
    size_t len = cd_cdb_set_cd_speed(cdb, (uint16_t)kbps, CD_SPEED_FASTEST);

    if (!disc_submit(cdb, len, NULL, 0, speed_done, (void *)(uintptr_t)mult)) {
        printf("speed: drive busy; try again\n");
    }
}

static void dump_done(bool ok, uint8_t csw_status, uint32_t residue, void *ctx) {
    (void)ctx;
    disc_set_polling(true);

    if (!ok) {
        printf("dump: READ CD failed (CSW %u)\n", csw_status);
        return;
    }

    uint32_t asked = dump_sectors * dump_stride;
    uint32_t got = (residue <= asked) ? (asked - residue) : 0u;
    uint32_t whole = got / dump_stride;

    if (dump_stride != (uint32_t)CD_SECTOR_BYTES) {
        /* Report the pointers, then compact the audio down so everything
         * below -- the CRC, the hex, cdcmp.py -- sees exactly what a non-C2
         * dump produces. The copy runs forward and 2352 < 2646, so each
         * destination is below its source and the regions cannot clobber. */
        cd_c2_stats_t st;
        cd_c2_stats_reset(&st, true);
        for (uint32_t i = 0; i < whole; i++) {
            (void)cd_c2_stats_add(&st, dump_buf + (size_t)i * dump_stride +
                                           CD_SECTOR_BYTES,
                                  dump_lba + i);
        }
        printf("dump: C2 %lu/%lu sectors flagged, %llu bytes",
               (unsigned long)st.sectors_flagged,
               (unsigned long)st.sectors_seen,
               (unsigned long long)st.bytes_flagged);
        if (st.worst_run != 0u) {
            printf(", worst run %lu at LBA %lu",
                   (unsigned long)st.worst_run, (unsigned long)st.worst_lba);
        }
        printf("\n");

        for (uint32_t i = 1; i < whole; i++) {
            memmove(dump_buf + (size_t)i * CD_SECTOR_BYTES,
                    dump_buf + (size_t)i * dump_stride, CD_SECTOR_BYTES);
        }
        got = whole * (uint32_t)CD_SECTOR_BYTES;
    }

    uint32_t crc = cd_crc32_update(0, dump_buf, got);

    /* Framing that tools/cdcmp.py parses. Hex rather than base64 so a dump
     * can also be read by eye when something is wrong. */
    /* `c2=` is unconditional, and in the framing rather than a line of its
     * own, so that it travels with any captured dump. Without it a matching
     * crc32 is ambiguous: identical checksums mean the C2 bytes were stripped
     * correctly, OR that C2 was never requested and the same read happened
     * twice. That ambiguity already wasted one hardware run. cdcmp.py's
     * regex is unanchored, so the extra field does not disturb it. */
    printf("DUMP-BEGIN lba=%lu sectors=%lu bytes=%lu crc32=%08lx c2=%s\n",
           (unsigned long)dump_lba, (unsigned long)(got / CD_SECTOR_BYTES),
           (unsigned long)got, (unsigned long)crc,
           (dump_stride != (uint32_t)CD_SECTOR_BYTES) ? "yes" : "no");

    for (uint32_t off = 0; off < got; off += 32) {
        uint32_t n = (got - off < 32) ? (got - off) : 32;
        printf("%08lx ", (unsigned long)off);
        for (uint32_t i = 0; i < n; i++) {
            printf("%02x", dump_buf[off + i]);
        }
        printf("\n");
    }

    printf("DUMP-END crc32=%08lx c2=%s\n", (unsigned long)crc,
           (dump_stride != (uint32_t)CD_SECTOR_BYTES) ? "yes" : "no");
}

static void cmd_dump(uint32_t lba, uint32_t sectors) {
    if (reading) {
        printf("dump: a read is in progress; `stop` first\n");
        return;
    }
    if (sectors == 0 || sectors > DUMP_MAX_SECTORS) {
        printf("dump: sectors must be 1..%u\n", (unsigned)DUMP_MAX_SECTORS);
        return;
    }

    const bool want_c2 = dump_c2 && disc_c2_supported();
    dump_stride = want_c2 ? CD_READ_SECTOR_STRIDE_C2 : (uint32_t)CD_SECTOR_BYTES;

    uint8_t cdb[16];
    size_t len = cd_cdb_read_cd(cdb, lba, sectors, want_c2);

    dump_lba = lba;
    dump_sectors = sectors;
    memset(dump_buf, 0, sectors * dump_stride);

    disc_set_polling(false);
    if (!disc_submit(cdb, len, dump_buf, sectors * dump_stride, dump_done, NULL)) {
        disc_set_polling(true);
        printf("dump: drive busy; try again\n");
        return;
    }
}

static void cmd_stats(void) {
    cd_ring_stats_t rs;
    cd_ring_get_stats(&rs);
    printf("ring: level %lu / %lu  (%lu.%lu%% full)  pushed %lu popped %lu drops %lu underruns %lu\n",
           (unsigned long)cd_ring_level(), (unsigned long)cd_ring_usable(),
           (unsigned long)(cd_ring_fill_permille() / 10u),
           (unsigned long)(cd_ring_fill_permille() % 10u),
           (unsigned long)rs.pushed, (unsigned long)rs.popped,
           (unsigned long)rs.drops, (unsigned long)rs.underruns);
    printf("disc: %s, TOC %s, chunk %lu sectors/cmd (max %u)\n",
           cd_media_status_str(disc_media_status()),
           disc_has_toc() ? "cached" : "none",
           (unsigned long)chunk_pref, (unsigned)CD_READ_MAX_SECTORS_PER_CMD);
}

static void cmd_help(void) {
    printf(
        "\ncommands:\n"
        "  help              this list\n"
        "  toc               reprint the cached TOC\n"
        "  speed <mult>      SET CD SPEED, e.g. `speed 2` for 2x\n"
        "  chunk <n>         sectors per READ CD, 1..%u\n"
        "  read <track> [n]  stream a track through the ring, draining; n caps it\n"
        "  fill <track>      read into the ring without draining, until full\n"
        "  dump <lba> [n]    hex-dump n sectors for tools/cdcmp.py (default %u)\n"
        "  c2 [on|off]       ask for C2 error pointers on dump\n"
        "  stats             ring and disc state\n"
        "  stop              abort a read in progress\n\n",
        (unsigned)CD_READ_MAX_SECTORS_PER_CMD, (unsigned)DUMP_DEFAULT_SECTORS);
}

/* --- Console --- */

#define LINE_MAX 64
static char   line[LINE_MAX];
static size_t line_len;

/* Parse one unsigned decimal argument; returns false when absent. */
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

static bool word_is(const char **p, const char *word) {
    const char *s = *p;
    /* Skip leading whitespace, as next_u32() does. Without this a second
     * keyword on a line never matches: after "c2" the cursor sits on the
     * space before "on", so `c2 on` silently reads as a bare `c2`. play.c
     * hit the same bug when `cdtext raw` was added and fixed it there; this
     * copy was left behind because nothing here took a keyword argument. */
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
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == '\0') {
        return;
    }

    uint32_t a = 0, b = 0;

    if (word_is(&p, "help") || word_is(&p, "?")) {
        cmd_help();
    } else if (word_is(&p, "toc")) {
        const cd_toc_t *t = disc_toc();
        if (!t) {
            printf("toc: none cached yet\n");
        } else {
            printf("toc: %u tracks, lead-out LBA %lu\n",
                   t->count, (unsigned long)t->leadout_lba);
            for (uint8_t i = 0; i < t->count; i++) {
                char s[8];
                cd_format_mmss(t->tracks[i].length_sectors, s, sizeof(s));
                printf("  track %2u  %-5s  LBA %7lu  %s\n",
                       t->tracks[i].number, t->tracks[i].is_audio ? "audio" : "data",
                       (unsigned long)t->tracks[i].start_lba, s);
            }
        }
    } else if (word_is(&p, "speed")) {
        if (next_u32(&p, &a) && a > 0 && a <= 48) {
            cmd_speed(a);
        } else {
            printf("usage: speed <mult>\n");
        }
    } else if (word_is(&p, "chunk")) {
        if (next_u32(&p, &a) && a >= 1 && a <= CD_READ_MAX_SECTORS_PER_CMD) {
            chunk_pref = a;
            printf("chunk: %lu sectors per READ CD (%lu bytes)\n",
                   (unsigned long)a, (unsigned long)(a * CD_SECTOR_BYTES));
        } else {
            printf("usage: chunk <1..%u>\n", (unsigned)CD_READ_MAX_SECTORS_PER_CMD);
        }
    } else if (word_is(&p, "read")) {
        if (next_u32(&p, &a)) {
            if (!next_u32(&p, &b)) {
                b = 0; /* whole track */
            }
            (void)start_read((uint8_t)a, MODE_STREAM, b);
        } else {
            printf("usage: read <track> [sectors]\n");
        }
    } else if (word_is(&p, "fill")) {
        if (next_u32(&p, &a)) {
            (void)start_read((uint8_t)a, MODE_FILL, 0);
        } else {
            printf("usage: fill <track>\n");
        }
    } else if (word_is(&p, "c2")) {
        if (word_is(&p, "on")) {
            dump_c2 = true;
            printf("c2: dump will ask for error pointers%s\n",
                   disc_c2_supported() ? ""
                                       : " (but this drive does not report C2)");
        } else if (word_is(&p, "off")) {
            dump_c2 = false;
            printf("c2: dump will not ask for error pointers\n");
        } else {
            printf("c2: drive %s C2; dump asks for it: %s\n",
                   disc_c2_probed()
                       ? (disc_c2_supported() ? "reports" : "does NOT report")
                       : "not asked yet,",
                   dump_c2 ? "yes" : "no");
        }
    } else if (word_is(&p, "dump")) {
        if (next_u32(&p, &a)) {
            if (!next_u32(&p, &b)) {
                b = DUMP_DEFAULT_SECTORS;
            }
            cmd_dump(a, b);
        } else {
            printf("usage: dump <lba> [sectors]\n");
        }
    } else if (word_is(&p, "stats")) {
        cmd_stats();
    } else if (word_is(&p, "stop")) {
        if (reading) {
            stop_read("user");
        } else {
            printf("stop: nothing running\n");
        }
    } else {
        printf("unknown command. `help` for the list.\n");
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
    /* Say something before touching the PLL or the PSRAM, so a hang in
     * either cannot be silent. If this line appears and the next does not,
     * the fault is in the clock or PSRAM setup; if neither appears, the
     * firmware is not running or the console is not connected (check that
     * both SW5 switches are set to UART). */
    media_stdio_early();
    printf("\n\n=== M3: sector reading ===\n");
    printf("boot      : alive at %lu kHz; configuring clock and PSRAM...\n",
           (unsigned long)(clock_get_hz(clk_sys) / 1000u));

    bool psram_ok = media_init_clock_and_psram();

    /* clk_peri moved with the system clock, so the UART divisor is stale. */
    media_stdio_resync();

    printf("sys clock : %lu kHz\n", (unsigned long)(clock_get_hz(clk_sys) / 1000u));
    printf("PSRAM     : %s\n", psram_ok ? "initialised" : "NOT AVAILABLE");

    if (!psram_ok) {
        printf("PSRAM is required for the ring buffer. Halting.\n");
        for (;;) {
            tight_loop_contents();
        }
    }

    cd_ring_reset();
    printf("ring      : %lu sectors usable (%lu kB)\n",
           (unsigned long)cd_ring_usable(),
           (unsigned long)((uint64_t)cd_ring_usable() * CD_SECTOR_BYTES / 1024u));
    printf("max chunk : %u sectors (%u bytes) -- msc_host.c truncates above 65535\n",
           (unsigned)CD_READ_MAX_SECTORS_PER_CMD,
           (unsigned)(CD_READ_MAX_SECTORS_PER_CMD * CD_SECTOR_BYTES));

    disc_init();
    printf("usb host  : started\n");
    cmd_help();
    printf("Insert an audio CD, wait for the TOC, then try `read 1`.\n> ");

    for (;;) {
        disc_task();
        read_task();
        console_task();
    }
}
