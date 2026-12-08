#include "ssd1306.h"

#include <stdio.h>

#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "pico/stdlib.h"

#define I2C_PORT PICO_DEFAULT_I2C_INSTANCE()
#define I2C_BAUD 400000u

/* A page is 128 bytes plus the 0x40 control byte: 129 * 9 bits / 400 kHz =
 * 2.9 ms. Two of these a second is the steady-state cost of the display. */
#define XFER_TIMEOUT_US 5000

/* After this many consecutive failures the panel is considered gone. Small,
 * because the point is to stop wasting time in the loop that feeds the DAC,
 * and a panel that is really there does not fail transfers. */
#define MAX_CONSECUTIVE_ERRORS 8

static uint8_t addr;
static unsigned probed_mask;
static uint32_t errors;
static uint32_t consecutive;
static bool present;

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
    if (!present) {
        return false;
    }
    int r = i2c_write_timeout_us(I2C_PORT, addr, buf, n, false, XFER_TIMEOUT_US);
    if (r == (int)n) {
        consecutive = 0;
        return true;
    }
    errors++;
    if (++consecutive >= MAX_CONSECUTIVE_ERRORS) {
        present = false;
        printf("oled: %lu consecutive I2C failures at 0x%02x, giving up"
               " (playback is unaffected)\n",
               (unsigned long)consecutive, addr);
    }
    return false;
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
     * "nothing there", which is why the timeout variant is used even here. */
    uint8_t nop = 0xE3;
    return i2c_write_timeout_us(I2C_PORT, a, &nop, 1, false, XFER_TIMEOUT_US) == 1;
}

bool ssd1306_init(void) {
    addr = 0;
    probed_mask = 0;
    errors = 0;
    consecutive = 0;
    present = false;

    i2c_init(I2C_PORT, I2C_BAUD);
    gpio_set_function(PICO_DEFAULT_I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(PICO_DEFAULT_I2C_SCL_PIN, GPIO_FUNC_I2C);
    /* The module carries the pull-ups. These are a fallback so that a probe
     * with nothing fitted NAKs cleanly instead of reading a floating bus. */
    gpio_pull_up(PICO_DEFAULT_I2C_SDA_PIN);
    gpio_pull_up(PICO_DEFAULT_I2C_SCL_PIN);

    if (probe(SSD1306_ADDR_PRIMARY)) {
        probed_mask |= 1u;
    }
    if (probe(SSD1306_ADDR_SECONDARY)) {
        probed_mask |= 2u;
    }
    if (probed_mask == 0) {
        return false;
    }

    /* Prefer 0x3C, the default strapping. */
    addr = (probed_mask & 1u) ? SSD1306_ADDR_PRIMARY : SSD1306_ADDR_SECONDARY;
    present = true;

    uint8_t on = SSD1306_CMD_DISPLAY_ON;
    if (!send_cmds(init_cmds, sizeof(init_cmds)) || !clear_panel() ||
        !send_cmds(&on, 1)) {
        /* An address answered but the panel did not take its configuration.
         * Clearing `present` keeps ssd1306_present() consistent with this
         * return value, and stops ssd1306_task() retrying every iteration. */
        present = false;
        return false;
    }
    return true;
}

uint8_t ssd1306_address(void) { return present ? addr : 0; }
unsigned ssd1306_probed(void) { return probed_mask; }
uint32_t ssd1306_errors(void) { return errors; }
bool ssd1306_present(void) { return present; }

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
    if (!present) {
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
