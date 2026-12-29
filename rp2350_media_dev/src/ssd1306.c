#include "ssd1306.h"

#include <stdio.h>

#include "pico/stdlib.h"

#include "i2c_bus.h"
#include "i2c_dev.h"

/* After this many consecutive failures the panel is considered gone. Small,
 * because the point is to stop wasting time in the loop that feeds the DAC,
 * and a panel that is really there does not fail transfers.
 *
 * The bus, the timeout and the baud now live in i2c_bus.h, and the policy --
 * including the way back from "gone", which this file never had -- in
 * i2c_dev.h. What is left here is the SSD1306 itself. */
#define MAX_CONSECUTIVE_ERRORS 8

/* How often to look for a panel that is not answering. Slower than the
 * default: a display appearing mid-playback is a Dupont lead being pushed
 * back on, not something to poll hard for. */
#define PROBE_INTERVAL_MS 2000u

static uint8_t addr;
static unsigned probed_mask;

static i2c_dev_t      dev;
static i2c_dev_desc_t desc;

static uint32_t now_ms(void) { return to_ms_since_boot(get_absolute_time()); }

/*
 * Panel configuration. Every value is from the SSD1306 datasheet; two of them
 * are specific to a 128x32 panel and are the usual reason a 0.91" module
 * shows a doubled, interlaced-looking image:
 *
 *   0xA8 0x1F  multiplex ratio = 32 rows   (0x3F would be 64)
 *   0xDA 0x02  COM pin configuration       (0x12 would be 64-row alternative)
 *
 * Getting either wrong produces a picture, which is what makes it a trap: it
 * looks like a layout bug rather than a configuration one.
 */
#define SSD1306_MUX_RATIO_32 0x1F
#define SSD1306_COM_PINS_32 0x02

static const uint8_t init_cmds[] = {
    0xAE,                       /* display off while we configure */
    0xD5, 0x80,                 /* clock divide 1, oscillator freq 8 */
    0xA8, SSD1306_MUX_RATIO_32, /* 32 rows */
    0xD3, 0x00,                 /* no display offset */
    0x40,                       /* start line 0 */
    0x8D, 0x14,                 /* charge pump on (module has no external Vcc) */
    0x20, 0x00,                 /* horizontal addressing: matches ssd1306_fb.h */
    0xA1,                       /* segment remap: column 127 -> SEG0 */
    0xC8,                       /* COM scan direction remapped */
    0xDA, SSD1306_COM_PINS_32,  /* COM pins: sequential */
    0x81, 0x8F,                 /* contrast */
    0xD9, 0xF1,                 /* pre-charge */
    0xDB, 0x40,                 /* VCOMH deselect */
    0xA4,                       /* resume display from RAM */
    0xA6,                       /* normal, not inverted */
    0x2E,                       /* scrolling off */
    /* Deliberately NOT 0xAF: the panel's RAM contents at power-up are
     * undefined, so turning the display on here would show a frame of noise
     * before the first page is written. ssd1306_init() blanks the RAM and
     * then turns it on. */
};

#define SSD1306_CMD_DISPLAY_ON 0xAF

/* --- transfers ---------------------------------------------------------- */

/* Every I2C call in this file goes through here, so there is one place that
 * applies the timeout and one place that decides the panel has gone. */
static bool xfer(const uint8_t *buf, size_t n) {
    if (addr == 0) {
        return false;
    }
    const bool ok = i2c_bus_write(addr, buf, n);
    /* Report even during configure(), when the device is not READY yet: the
     * counters are the same ones the console prints, and a configuration that
     * failed on its third command is worth seeing. */
    if (i2c_dev_report(&dev, ok, now_ms()) == I2C_DEV_EV_LOST) {
        printf("oled: %u consecutive I2C failures at 0x%02x, giving up"
               " (playback is unaffected)\n",
               (unsigned)MAX_CONSECUTIVE_ERRORS, addr);
    }
    return ok;
}

/* Control byte 0x00: Co=0, D/C=0, so every byte after it is a command. */
static bool send_cmds(const uint8_t *cmds, size_t n) {
    uint8_t buf[40];
    if (n + 1 > sizeof(buf)) {
        return false;
    }
    buf[0] = 0x00;
    for (size_t i = 0; i < n; i++) {
        buf[i + 1] = cmds[i];
    }
    return xfer(buf, n + 1);
}

/* --- init --------------------------------------------------------------- */

/* Zero the panel's whole RAM. With horizontal addressing and the page range
 * set to 0..3, data bytes auto-advance across every page, so four 128-byte
 * writes cover all 512 bytes. */
static bool clear_panel(void) {
    const uint8_t window[] = {
        0x21, 0, SSD1306_WIDTH - 1,
        0x22, 0, SSD1306_PAGES - 1,
    };
    if (!send_cmds(window, sizeof(window))) {
        return false;
    }
    uint8_t buf[1 + SSD1306_WIDTH] = {0};
    buf[0] = 0x40;
    for (unsigned p = 0; p < SSD1306_PAGES; p++) {
        if (!xfer(buf, sizeof(buf))) {
            return false;
        }
    }
    return true;
}


static bool probe(uint8_t a) {
    /* 0xE3 is a read of the display's status byte; any single byte would do,
     * since all we want is the address ACK. A NAK or a timeout both mean
     * "nothing there", which is why every bus call here has a timeout. */
    uint8_t nop = 0xE3;
    return i2c_bus_write(a, &nop, 1);
}

/*
 * The policy's probe: try both strappings and latch whichever answers.
 *
 * Doing the address search here rather than once in ssd1306_init() is what
 * makes reattachment work -- a panel plugged back in on the other address is
 * still found, and the console's "which addresses answered" report stays
 * truthful rather than frozen at boot.
 */
static bool dev_probe(void *ctx) {
    (void)ctx;
    probed_mask = 0;
    if (probe(SSD1306_ADDR_PRIMARY)) {
        probed_mask |= 1u;
    }
    if (probe(SSD1306_ADDR_SECONDARY)) {
        probed_mask |= 2u;
    }
    if (probed_mask == 0) {
        addr = 0;
        return false;
    }
    /* Prefer 0x3C, the default strapping. */
    addr = (probed_mask & 1u) ? SSD1306_ADDR_PRIMARY : SSD1306_ADDR_SECONDARY;
    desc.addr = addr;
    return true;
}

/* The policy's configure: the whole register set, a blanked RAM, then on. */
static bool dev_configure(void *ctx) {
    (void)ctx;
    uint8_t on = SSD1306_CMD_DISPLAY_ON;
    return send_cmds(init_cmds, sizeof(init_cmds)) && clear_panel() &&
           send_cmds(&on, 1);
}

bool ssd1306_init(void) {
    addr = 0;
    probed_mask = 0;

    i2c_bus_init();

    desc.name = "oled";
    desc.addr = 0; /* latched by dev_probe once an address answers */
    desc.probe = dev_probe;
    desc.configure = dev_configure;
    /* No verify: the SSD1306 has nothing worth reading back, so the strongest
     * honest check is that the address still acknowledges. i2c_dev_verifiable()
     * reports that distinction rather than implying the stronger one. */
    desc.verify = NULL;
    desc.probe_interval_ms = PROBE_INTERVAL_MS;
    desc.verify_interval_ms = PROBE_INTERVAL_MS;
    desc.max_consecutive_errors = MAX_CONSECUTIVE_ERRORS;
    desc.max_configure_attempts = 2;
    desc.required = false; /* the display is optional, and that is a feature */
    if (!i2c_dev_init(&dev, &desc)) {
        return false;
    }

    /* One immediate attempt, so the boot banner can report what was found. */
    (void)i2c_dev_task(&dev, now_ms());
    return i2c_dev_ready(&dev);
}

uint8_t ssd1306_address(void) { return i2c_dev_ready(&dev) ? addr : 0; }
unsigned ssd1306_probed(void) { return probed_mask; }
uint32_t ssd1306_errors(void) { return dev.errors; }
bool ssd1306_present(void) { return i2c_dev_ready(&dev); }

/* --- output ------------------------------------------------------------- */

static bool send_page(ssd1306_fb_t *fb, unsigned page) {
    const uint8_t window[] = {
        0x21, 0, SSD1306_WIDTH - 1, /* column address range */
        0x22, (uint8_t)page, (uint8_t)page, /* page address range */
    };
    if (!send_cmds(window, sizeof(window))) {
        return false;
    }
    uint8_t buf[1 + SSD1306_WIDTH];
    buf[0] = 0x40; /* Co=0, D/C=1: the rest is display RAM */
    for (unsigned i = 0; i < SSD1306_WIDTH; i++) {
        buf[1 + i] = fb->data[page * SSD1306_WIDTH + i];
    }
    if (!xfer(buf, sizeof(buf))) {
        return false;
    }
    /* Only now does the shadow match the panel. Doing this on a failed
     * transfer would mark the page clean while the panel still showed the old
     * contents, and the difference would never be noticed again. */
    ssd1306_fb_page_clean(fb, page);
    return true;
}

bool ssd1306_task(ssd1306_fb_t *fb) {
    /* Interval-gated, so this is nearly free on the hot path. It is also the
     * only thing that gets a panel back after it was given up on -- which the
     * previous one-way `present` flag could not do at all. */
    if (i2c_dev_task(&dev, now_ms()) == I2C_DEV_EV_FOUND) {
        printf("oled: back at 0x%02x\n", addr);
        ssd1306_fb_all_dirty(fb);
    }
    if (!i2c_dev_ready(&dev)) {
        return false;
    }
    int page = ssd1306_fb_next_dirty(fb);
    if (page < 0) {
        return false;
    }
    return send_page(fb, (unsigned)page);
}

void ssd1306_flush(ssd1306_fb_t *fb) {
    /* Bounded by the page count rather than by "until clean", so a panel that
     * is failing its transfers cannot spin here. */
    for (unsigned i = 0; i < SSD1306_PAGES; i++) {
        if (!ssd1306_task(fb)) {
            return;
        }
    }
}
