#pragma once

#include <stdbool.h>
#include <stdint.h>

/**
 * Initialize raw I2C0 SSD1306 128x64 OLED display (GPIO3 SDA, GPIO2 SCL, 0x3C).
 * Gracefully degrades to no-op if display is absent on the bus.
 */
void rescue_oled_init(void);

/**
 * Update status text on Line 5 (e.g. "READY", "FLASH: 42%", "VERIFY SHA256")
 * and optional progress bar (0..100, or -1 to hide). Wakes OLED automatically.
 */
void rescue_oled_set_status(const char *status_line, int progress_pct);

/**
 * Update footer text on Line 6 (default "Hold > 3s: Boot App"). Wakes OLED.
 */
void rescue_oled_set_footer(const char *footer_line);

/**
 * Wake OLED from dim/sleep and reset idle inactivity timer.
 */
void rescue_oled_wake(void);

/**
 * Periodic burn-in protection tick (dim after 60s, sleep 0xAE after 5 min).
 */
void rescue_oled_tick(void);
