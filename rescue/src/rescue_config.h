#pragma once

#include <stdint.h>

/* Verified hardware pin mapping (matches root include/PinConfig.h & PCB schematic) */
#define RESCUE_PIN_BTN_L          4   /* Front-panel Left / SET button S1 (active-LOW, INPUT_PULLUP) */
#define RESCUE_PIN_BTN_R          5   /* Front-panel Right / > button (active-LOW, INPUT_PULLUP) */
#define RESCUE_PIN_SW_PSON        6   /* Q1 -> PS_ON_L  (HARD-LOCKED LOW = 12V PSU OFF) */
#define RESCUE_PIN_SW_PSKILL      7   /* Q2 -> PS_KILL_L (HARD-LOCKED LOW = 12V PSU OFF) */
#define RESCUE_PIN_OLED_SCL       2   /* I2C0 SCL */
#define RESCUE_PIN_OLED_SDA       3   /* I2C0 SDA */
#define RESCUE_OLED_I2C_ADDR      0x3C
#define RESCUE_OLED_I2C_HZ_FAST   400000U
#define RESCUE_OLED_I2C_HZ_SLOW   100000U

/* SoftAP & Captive Portal configuration */
#define RESCUE_AP_SSID            "MYNOVA-Rescue"
#define RESCUE_AP_PASS            "MyNova123"
#define RESCUE_AP_IP_STR          "192.168.4.1"
#define RESCUE_AP_CHANNEL         6
#define RESCUE_AP_MAX_CONN        4
#define RESCUE_WIFI_TX_POWER_QDBM 80  /* 20.0 dBm in 0.25 dBm units */

/* Timing constants */
#define RESCUE_BTN_BOOT_HOLD_MS   3000U   /* Hold Right > 3s to boot valid app */
#define RESCUE_OLED_DIM_MS        60000U  /* Dim OLED after 60s idle */
#define RESCUE_OLED_SLEEP_MS      300000U /* Turn OLED off after 5 min idle */
#define RESCUE_REBOOT_DELAY_MS    1200U   /* Grace period for HTTP response flush */

/* Weak-WiFi Resumable Chunked OTA parameters */
#define RESCUE_OTA_MIN_SIZE       4096U
#define RESCUE_OTA_MIN_CHUNK      4096U
#define RESCUE_OTA_DEFAULT_CHUNK  16384U
#define RESCUE_OTA_MAX_CHUNK      16384U
#define RESCUE_FLASH_SECTOR_SIZE  4096U
#define RESCUE_OTA_IDLE_TIMEOUT_MS 300000U
