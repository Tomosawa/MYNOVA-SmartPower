#include "rescue_oled.h"
#include "rescue_config.h"

#include <string.h>
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "rescue_oled";

#define OLED_WIDTH  128
#define OLED_PAGES  8
#define OLED_FB_LEN (OLED_WIDTH * OLED_PAGES)

typedef enum {
    OLED_PWR_AWAKE = 0,
    OLED_PWR_DIM   = 1,
    OLED_PWR_SLEEP = 2
} oled_pwr_state_t;

/* Compact 5x7 ASCII bitmap font (0x20..0x7E, 95 glyphs x 5 bytes = 475 bytes).
 * Each byte is a vertical column, bit 0 = top pixel, bit 6 = bottom pixel. */
static const uint8_t FONT5X7[95][5] = {
    {0x00, 0x00, 0x00, 0x00, 0x00}, /* ' ' */
    {0x00, 0x00, 0x5F, 0x00, 0x00}, /* '!' */
    {0x00, 0x07, 0x00, 0x07, 0x00}, /* '"' */
    {0x14, 0x7F, 0x14, 0x7F, 0x14}, /* '#' */
    {0x24, 0x2A, 0x7F, 0x2A, 0x12}, /* '$' */
    {0x23, 0x13, 0x08, 0x64, 0x62}, /* '%' */
    {0x36, 0x49, 0x55, 0x22, 0x50}, /* '&' */
    {0x00, 0x05, 0x03, 0x00, 0x00}, /* ''' */
    {0x00, 0x1C, 0x22, 0x41, 0x00}, /* '(' */
    {0x00, 0x41, 0x22, 0x1C, 0x00}, /* ')' */
    {0x14, 0x08, 0x3E, 0x08, 0x14}, /* '*' */
    {0x08, 0x08, 0x3E, 0x08, 0x08}, /* '+' */
    {0x00, 0x50, 0x30, 0x00, 0x00}, /* ',' */
    {0x08, 0x08, 0x08, 0x08, 0x08}, /* '-' */
    {0x00, 0x60, 0x60, 0x00, 0x00}, /* '.' */
    {0x20, 0x10, 0x08, 0x04, 0x02}, /* '/' */
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, /* '0' */
    {0x00, 0x42, 0x7F, 0x40, 0x00}, /* '1' */
    {0x42, 0x61, 0x51, 0x49, 0x46}, /* '2' */
    {0x21, 0x41, 0x45, 0x4B, 0x31}, /* '3' */
    {0x18, 0x14, 0x12, 0x7F, 0x10}, /* '4' */
    {0x27, 0x45, 0x45, 0x45, 0x39}, /* '5' */
    {0x3C, 0x4A, 0x49, 0x49, 0x30}, /* '6' */
    {0x01, 0x71, 0x09, 0x05, 0x03}, /* '7' */
    {0x36, 0x49, 0x49, 0x49, 0x36}, /* '8' */
    {0x06, 0x49, 0x49, 0x29, 0x1E}, /* '9' */
    {0x00, 0x36, 0x36, 0x00, 0x00}, /* ':' */
    {0x00, 0x56, 0x36, 0x00, 0x00}, /* ';' */
    {0x08, 0x14, 0x22, 0x41, 0x00}, /* '<' */
    {0x14, 0x14, 0x14, 0x14, 0x14}, /* '=' */
    {0x00, 0x41, 0x22, 0x14, 0x08}, /* '>' */
    {0x02, 0x01, 0x51, 0x09, 0x06}, /* '?' */
    {0x32, 0x49, 0x79, 0x41, 0x3E}, /* '@' */
    {0x7E, 0x11, 0x11, 0x11, 0x7E}, /* 'A' */
    {0x7F, 0x49, 0x49, 0x49, 0x36}, /* 'B' */
    {0x3E, 0x41, 0x41, 0x41, 0x22}, /* 'C' */
    {0x7F, 0x41, 0x41, 0x22, 0x1C}, /* 'D' */
    {0x7F, 0x49, 0x49, 0x49, 0x41}, /* 'E' */
    {0x7F, 0x09, 0x09, 0x09, 0x01}, /* 'F' */
    {0x3E, 0x41, 0x49, 0x49, 0x7A}, /* 'G' */
    {0x7F, 0x08, 0x08, 0x08, 0x7F}, /* 'H' */
    {0x00, 0x41, 0x7F, 0x41, 0x00}, /* 'I' */
    {0x20, 0x40, 0x41, 0x3F, 0x01}, /* 'J' */
    {0x7F, 0x08, 0x14, 0x22, 0x41}, /* 'K' */
    {0x7F, 0x40, 0x40, 0x40, 0x40}, /* 'L' */
    {0x7F, 0x02, 0x0C, 0x02, 0x7F}, /* 'M' */
    {0x7F, 0x04, 0x08, 0x10, 0x7F}, /* 'N' */
    {0x3E, 0x41, 0x41, 0x41, 0x3E}, /* 'O' */
    {0x7F, 0x09, 0x09, 0x09, 0x06}, /* 'P' */
    {0x3E, 0x41, 0x51, 0x21, 0x5E}, /* 'Q' */
    {0x7F, 0x09, 0x19, 0x29, 0x46}, /* 'R' */
    {0x46, 0x49, 0x49, 0x49, 0x31}, /* 'S' */
    {0x01, 0x01, 0x7F, 0x01, 0x01}, /* 'T' */
    {0x3F, 0x40, 0x40, 0x40, 0x3F}, /* 'U' */
    {0x1F, 0x20, 0x40, 0x20, 0x1F}, /* 'V' */
    {0x3F, 0x40, 0x38, 0x40, 0x3F}, /* 'W' */
    {0x63, 0x14, 0x08, 0x14, 0x63}, /* 'X' */
    {0x07, 0x08, 0x70, 0x08, 0x07}, /* 'Y' */
    {0x61, 0x51, 0x49, 0x45, 0x43}, /* 'Z' */
    {0x00, 0x7F, 0x41, 0x41, 0x00}, /* '[' */
    {0x02, 0x04, 0x08, 0x10, 0x20}, /* '\' */
    {0x00, 0x41, 0x41, 0x7F, 0x00}, /* ']' */
    {0x04, 0x02, 0x01, 0x02, 0x04}, /* '^' */
    {0x40, 0x40, 0x40, 0x40, 0x40}, /* '_' */
    {0x00, 0x01, 0x02, 0x04, 0x00}, /* '`' */
    {0x20, 0x54, 0x54, 0x54, 0x78}, /* 'a' */
    {0x7F, 0x48, 0x44, 0x44, 0x38}, /* 'b' */
    {0x38, 0x44, 0x44, 0x44, 0x20}, /* 'c' */
    {0x38, 0x44, 0x44, 0x48, 0x7F}, /* 'd' */
    {0x38, 0x54, 0x54, 0x54, 0x18}, /* 'e' */
    {0x08, 0x7E, 0x09, 0x01, 0x02}, /* 'f' */
    {0x0C, 0x52, 0x52, 0x52, 0x3E}, /* 'g' */
    {0x7F, 0x08, 0x04, 0x04, 0x78}, /* 'h' */
    {0x00, 0x44, 0x7D, 0x40, 0x00}, /* 'i' */
    {0x20, 0x40, 0x44, 0x3D, 0x00}, /* 'j' */
    {0x7F, 0x10, 0x28, 0x44, 0x00}, /* 'k' */
    {0x00, 0x41, 0x7F, 0x40, 0x00}, /* 'l' */
    {0x7C, 0x04, 0x18, 0x04, 0x78}, /* 'm' */
    {0x7C, 0x08, 0x04, 0x04, 0x78}, /* 'n' */
    {0x38, 0x44, 0x44, 0x44, 0x38}, /* 'o' */
    {0x7C, 0x14, 0x14, 0x14, 0x08}, /* 'p' */
    {0x08, 0x14, 0x14, 0x18, 0x7C}, /* 'q' */
    {0x7C, 0x08, 0x04, 0x04, 0x08}, /* 'r' */
    {0x48, 0x54, 0x54, 0x54, 0x20}, /* 's' */
    {0x04, 0x3F, 0x44, 0x40, 0x20}, /* 't' */
    {0x3C, 0x40, 0x40, 0x20, 0x7C}, /* 'u' */
    {0x1C, 0x20, 0x40, 0x20, 0x1C}, /* 'v' */
    {0x3C, 0x40, 0x30, 0x40, 0x3C}, /* 'w' */
    {0x44, 0x28, 0x10, 0x28, 0x44}, /* 'x' */
    {0x0C, 0x50, 0x50, 0x50, 0x3C}, /* 'y' */
    {0x44, 0x64, 0x54, 0x4C, 0x44}, /* 'z' */
    {0x00, 0x08, 0x36, 0x41, 0x00}, /* '{' */
    {0x00, 0x00, 0x7F, 0x00, 0x00}, /* '|' */
    {0x00, 0x41, 0x36, 0x08, 0x00}, /* '}' */
    {0x08, 0x04, 0x08, 0x10, 0x08}, /* '~' */
};

static SemaphoreHandle_t        s_mtx = NULL;
static i2c_master_bus_handle_t  s_bus = NULL;
static i2c_master_dev_handle_t  s_dev = NULL;
static bool                     s_present = false;
static oled_pwr_state_t         s_pwr = OLED_PWR_AWAKE;
static int64_t                  s_last_activity_us = 0;

static uint8_t s_fb[OLED_FB_LEN];
static char    s_status[24] = "STARTING...";
static char    s_footer[24] = "Hold > 3s: Boot App";
static int     s_progress_pct = -1;

static esp_err_t oled_send_cmds(const uint8_t *cmds, size_t len)
{
    if (!s_present || !s_dev || len == 0 || len > 31) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[32];
    buf[0] = 0x00; /* Co=0, D/C#=0 (command stream) */
    memcpy(&buf[1], cmds, len);
    return i2c_master_transmit(s_dev, buf, len + 1, 50);
}

static void oled_flush_locked(void)
{
    if (!s_present || !s_dev || s_pwr == OLED_PWR_SLEEP) {
        return;
    }
    static const uint8_t set_window[] = {
        0x21, 0x00, 0x7F, /* Column 0..127 */
        0x22, 0x00, 0x07  /* Page 0..7 */
    };
    if (oled_send_cmds(set_window, sizeof(set_window)) != ESP_OK) {
        return;
    }

    uint8_t page_buf[1 + OLED_WIDTH];
    page_buf[0] = 0x40; /* Co=0, D/C#=1 (GDDRAM data) */
    for (int page = 0; page < OLED_PAGES; ++page) {
        memcpy(&page_buf[1], &s_fb[page * OLED_WIDTH], OLED_WIDTH);
        if (i2c_master_transmit(s_dev, page_buf, sizeof(page_buf), 50) != ESP_OK) {
            return;
        }
    }
}

static void fb_draw_text(int page, int x, const char *text, bool invert)
{
    if (page < 0 || page >= OLED_PAGES || !text) {
        return;
    }
    uint8_t *row = &s_fb[page * OLED_WIDTH];
    if (invert) {
        memset(row, 0xFF, OLED_WIDTH);
    }
    int col = x;
    for (size_t i = 0; text[i] != '\0' && col + 5 <= OLED_WIDTH; ++i) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 0x20 || ch > 0x7E) {
            ch = '?';
        }
        const uint8_t *glyph = FONT5X7[ch - 0x20];
        for (int g = 0; g < 5; ++g) {
            row[col + g] = invert ? (uint8_t)(~glyph[g]) : glyph[g];
        }
        if (col + 5 < OLED_WIDTH) {
            row[col + 5] = invert ? 0xFF : 0x00;
        }
        col += 6;
    }
}

static void fb_draw_progress(int page, int pct)
{
    if (page < 0 || page >= OLED_PAGES) {
        return;
    }
    if (pct < 0) {
        return;
    }
    if (pct > 100) {
        pct = 100;
    }
    uint8_t *row = &s_fb[page * OLED_WIDTH];
    const int x0 = 2;
    const int x1 = 125;
    const int inner_w = (x1 - x0) - 2;
    const int fill_w = (inner_w * pct) / 100;
    for (int x = x0; x <= x1; ++x) {
        if (x == x0 || x == x1) {
            row[x] = 0x7E; /* Vertical frame borders (rows 1..6) */
        } else {
            uint8_t px = 0x42; /* Top (bit 1) + bottom (bit 6) frame */
            if ((x - x0 - 1) < fill_w) {
                px |= 0x3C; /* Solid inner bar (bits 2..5) */
            }
            row[x] = px;
        }
    }
}

static void oled_render_locked(void)
{
    memset(s_fb, 0x00, sizeof(s_fb));

    /* Line 1 (Page 0): inverted title banner */
    fb_draw_text(0, 7, "== MYNOVA RESCUE ==", true);
    /* Line 2..4 (Pages 1..3): SoftAP credentials & IP */
    fb_draw_text(1, 1, "AP: " RESCUE_AP_SSID, false);
    fb_draw_text(2, 1, "PW: " RESCUE_AP_PASS, false);
    fb_draw_text(3, 1, "IP: " RESCUE_AP_IP_STR, false);
    /* Divider / Safety notice (Page 4) */
    fb_draw_text(4, 1, "PSU 12V: LOCKED OFF", false);
    /* Line 5 (Page 5): live status */
    fb_draw_text(5, 1, s_status, false);
    /* Page 6: optional OTA progress bar */
    if (s_progress_pct >= 0) {
        fb_draw_progress(6, s_progress_pct);
    }
    /* Line 6 (Page 7): physical button hint / countdown */
    fb_draw_text(7, 1, s_footer, false);

    oled_flush_locked();
}

static void oled_wake_locked(void)
{
    s_last_activity_us = esp_timer_get_time();
    if (!s_present) {
        return;
    }
    if (s_pwr == OLED_PWR_SLEEP) {
        static const uint8_t wake_cmds[] = {0x81, 0xCF, 0xAF};
        oled_send_cmds(wake_cmds, sizeof(wake_cmds));
        s_pwr = OLED_PWR_AWAKE;
        oled_flush_locked();
    } else if (s_pwr == OLED_PWR_DIM) {
        static const uint8_t bright_cmds[] = {0x81, 0xCF};
        oled_send_cmds(bright_cmds, sizeof(bright_cmds));
        s_pwr = OLED_PWR_AWAKE;
    }
}

void rescue_oled_init(void)
{
    s_mtx = xSemaphoreCreateMutex();
    s_last_activity_us = esp_timer_get_time();

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = RESCUE_PIN_OLED_SDA,
        .scl_io_num = RESCUE_PIN_OLED_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags = {
            .enable_internal_pullup = 1,
            .allow_pd = 0,
        },
    };
    if (i2c_new_master_bus(&bus_cfg, &s_bus) != ESP_OK) {
        ESP_LOGW(TAG, "I2C0 bus init failed; continuing headless");
        return;
    }

    uint32_t clk_hz = RESCUE_OLED_I2C_HZ_FAST;
    if (i2c_master_probe(s_bus, RESCUE_OLED_I2C_ADDR, 50) != ESP_OK) {
        clk_hz = RESCUE_OLED_I2C_HZ_SLOW;
        if (i2c_master_probe(s_bus, RESCUE_OLED_I2C_ADDR, 100) != ESP_OK) {
            ESP_LOGW(TAG, "SSD1306 not detected at 0x%02X; continuing headless", RESCUE_OLED_I2C_ADDR);
            return;
        }
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = RESCUE_OLED_I2C_ADDR,
        .scl_speed_hz = clk_hz,
        .scl_wait_us = 0,
        .flags = {
            .disable_ack_check = 0,
        },
    };
    if (i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to attach SSD1306 I2C device");
        return;
    }

    s_present = true;

    /* Standard SSD1306 128x64 init matching U8G2_R0 orientation */
    static const uint8_t init_cmds[] = {
        0xAE,       /* Display OFF */
        0xD5, 0x80, /* Clock divide ratio */
        0xA8, 0x3F, /* Multiplex ratio = 64 */
        0xD3, 0x00, /* Display offset = 0 */
        0x40,       /* Start line = 0 */
        0x8D, 0x14, /* Charge pump ON */
        0x20, 0x00, /* Horizontal addressing mode */
        0xA1,       /* Segment remap */
        0xC8,       /* COM scan direction remapped */
        0xDA, 0x12, /* COM pins hardware config (128x64) */
        0x81, 0xCF, /* Contrast */
        0xD9, 0xF1, /* Pre-charge period */
        0xDB, 0x40, /* VCOMH deselect level */
        0xA4,       /* Display follows RAM */
        0xA6,       /* Normal display (not inverted) */
        0x2E,       /* Deactivate scroll */
    };
    if (oled_send_cmds(init_cmds, sizeof(init_cmds)) != ESP_OK) {
        ESP_LOGW(TAG, "SSD1306 init commands failed");
        s_present = false;
        return;
    }

    s_pwr = OLED_PWR_AWAKE;
    oled_render_locked();

    static const uint8_t disp_on[] = {0xAF};
    oled_send_cmds(disp_on, sizeof(disp_on));
    ESP_LOGI(TAG, "SSD1306 128x64 ready on I2C0 (SDA=%d SCL=%d %lu Hz)",
             RESCUE_PIN_OLED_SDA, RESCUE_PIN_OLED_SCL, (unsigned long)clk_hz);
}

void rescue_oled_set_status(const char *status_line, int progress_pct)
{
    if (!s_mtx || !status_line) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    strncpy(s_status, status_line, sizeof(s_status) - 1);
    s_status[sizeof(s_status) - 1] = '\0';
    s_progress_pct = progress_pct;
    oled_wake_locked();
    oled_render_locked();
    xSemaphoreGive(s_mtx);
}

void rescue_oled_set_footer(const char *footer_line)
{
    if (!s_mtx || !footer_line) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (strcmp(s_footer, footer_line) != 0) {
        strncpy(s_footer, footer_line, sizeof(s_footer) - 1);
        s_footer[sizeof(s_footer) - 1] = '\0';
        oled_wake_locked();
        oled_render_locked();
    }
    xSemaphoreGive(s_mtx);
}

void rescue_oled_wake(void)
{
    if (!s_mtx) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    oled_wake_locked();
    xSemaphoreGive(s_mtx);
}

void rescue_oled_tick(void)
{
    if (!s_mtx || !s_present) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const int64_t idle_ms = (esp_timer_get_time() - s_last_activity_us) / 1000LL;
    if (idle_ms >= (int64_t)RESCUE_OLED_SLEEP_MS && s_pwr != OLED_PWR_SLEEP) {
        static const uint8_t sleep_cmd[] = {0xAE};
        oled_send_cmds(sleep_cmd, sizeof(sleep_cmd));
        s_pwr = OLED_PWR_SLEEP;
    } else if (idle_ms >= (int64_t)RESCUE_OLED_DIM_MS && s_pwr == OLED_PWR_AWAKE) {
        static const uint8_t dim_cmd[] = {0x81, 0x05};
        oled_send_cmds(dim_cmd, sizeof(dim_cmd));
        s_pwr = OLED_PWR_DIM;
    }
    xSemaphoreGive(s_mtx);
}
