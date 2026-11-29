#pragma once

#include <cstdint>

namespace mynova {

// Verified hardware pin mapping from MYNOVA_POWER/IOPIn.h and PCB schematic
// (ESP32-S3-WROOM-1-N8 / N16, 0 MB PSRAM).
// Note: Legacy PIN_AC_OK (GPIO10) and PIN_KILL (GPIO45) are unwired on the PCB
// schematic and are intentionally omitted here.

// Tactile push buttons (active-LOW with internal INPUT_PULLUP)
constexpr uint8_t PIN_BTN_L      = 4;   // Left / SET
constexpr uint8_t PIN_BTN_R      = 5;   // Right / >

// PSU main 12V rail switching via pre-biased NPN transistors Q1/Q2 (DTC143ZCA)
constexpr uint8_t PIN_SW_PSON    = 6;   // -> Q1 -> PS_ON_L  (HIGH = PSU ON)
constexpr uint8_t PIN_SW_PSKILL  = 7;   // -> Q2 -> PS_KILL_L (HIGH = enable)

// 0.96" 128x64 monochrome SSD1306 OLED on hardware I2C0 (Wire)
constexpr uint8_t PIN_OLED_SCL   = 2;
constexpr uint8_t PIN_OLED_SDA   = 3;
constexpr uint32_t OLED_I2C_FREQ_HZ = 400000;

// Dell PSU PMBus/SMBus on hardware I2C1 (Wire1)
constexpr uint8_t PIN_PMBUS_SDA  = 47;
constexpr uint8_t PIN_PMBUS_SCL  = 48;
constexpr uint8_t PMBUS_ADDR     = 0x58;
constexpr uint32_t PMBUS_I2C_FREQ_HZ = 100000;

}  // namespace mynova
