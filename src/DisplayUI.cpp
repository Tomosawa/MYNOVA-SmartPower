#include "DisplayUI.h"

#include <Arduino.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <cstdio>
#include "PinConfig.h"

namespace mynova {

// Minimal compiling stub — Stage 2 worker (oled-ui) replaces this file with the
// full animated OLED UI, 4-state power FSM, night mode, pixel orbiting & menus.
struct DisplayUI::Impl {
    U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2{U8G2_R0, U8X8_PIN_NONE, PIN_OLED_SCL, PIN_OLED_SDA};
    DisplayConfig cfg;
    DisplayStatus status;
    uint32_t lastDrawMs = 0;
    bool initialized = false;
};

DisplayUI::DisplayUI() : _impl(new Impl()) {}

DisplayUI::~DisplayUI() {
    delete _impl;
    _impl = nullptr;
}

bool DisplayUI::begin(const DisplayConfig& cfg) {
    _impl->cfg = cfg;
    _impl->status.brightness = cfg.brightness;
    _impl->status.state = DisplayState::ACTIVE;
    _impl->status.screenOn = true;

    Wire.begin(PIN_OLED_SDA, PIN_OLED_SCL, OLED_I2C_FREQ_HZ);
    _impl->u8g2.setBusClock(OLED_I2C_FREQ_HZ);
    _impl->u8g2.begin();
    _impl->u8g2.setPowerSave(0);
    setBrightness(cfg.brightness);
    _impl->initialized = true;

    _impl->u8g2.clearBuffer();
    _impl->u8g2.setFont(u8g2_font_6x12_tr);
    _impl->u8g2.drawStr(4, 24, "MYNOVA SmartPower");
    _impl->u8g2.drawStr(4, 42, "v" MYNOVA_FW_VERSION " booting...");
    _impl->u8g2.sendBuffer();
    return true;
}

void DisplayUI::applyConfig(const DisplayConfig& cfg) {
    _impl->cfg = cfg;
    setBrightness(cfg.brightness);
}

void DisplayUI::setBrightness(uint8_t pct) {
    if (pct > 100) pct = 100;
    _impl->status.brightness = pct;
    if (_impl->initialized) {
        const uint8_t contrast = static_cast<uint8_t>((static_cast<uint16_t>(pct) * 255u) / 100u);
        _impl->u8g2.setContrast(contrast);
    }
}

void DisplayUI::setScreenOn(bool on) {
    _impl->status.screenOn = on;
    _impl->status.state = on ? DisplayState::ACTIVE : DisplayState::SLEEP;
    if (_impl->initialized) {
        _impl->u8g2.setPowerSave(on ? 0 : 1);
    }
}

void DisplayUI::wake() {
    if (!_impl->status.screenOn || _impl->status.state != DisplayState::ACTIVE) {
        setScreenOn(true);
        setBrightness(_impl->cfg.brightness);
    }
}

void DisplayUI::toggleSleep() {
    setScreenOn(!_impl->status.screenOn);
}

void DisplayUI::handleButton(const ButtonEvent& ev,
                             const PsuTelemetry& telem,
                             const WifiStatus& wifi,
                             const MqttStatus& mqtt) {
    if (!_impl->status.screenOn || _impl->status.state != DisplayState::ACTIVE) {
        wake();
        return;
    }
    if (ev.id == ButtonId::RIGHT && ev.action == ButtonAction::DOUBLE_CLICK) {
        toggleSleep();
    } else if (ev.id == ButtonId::LEFT && ev.action == ButtonAction::LONG_PRESS) {
        if (onPowerRequest) onPowerRequest(!telem.powerOn);
    }
}

void DisplayUI::notifyPowerChange(bool powerOn) {
    wake();
}

void DisplayUI::notifyAlert(const char* title, const char* detail) {
    wake();
    Serial.printf("[DisplayUI] Alert: %s — %s\n", title ? title : "", detail ? detail : "");
}

void DisplayUI::showToast(const char* msg, uint16_t durationMs) {
    wake();
    Serial.printf("[DisplayUI] Toast: %s\n", msg ? msg : "");
}

void DisplayUI::update(const PsuTelemetry& telem,
                       const WifiStatus& wifi,
                       const MqttStatus& mqtt,
                       uint32_t countdownSec,
                       bool timeSynced) {
    if (!_impl->initialized || !_impl->status.screenOn) return;
    const uint32_t nowMs = millis();
    if (nowMs - _impl->lastDrawMs < 1000UL) return;
    _impl->lastDrawMs = nowMs;

    char line1[32];
    char line2[32];
    char line3[32];
    std::snprintf(line1, sizeof(line1), "PSU: %s", telem.online ? (telem.powerOn ? "ON" : "STANDBY") : "OFFLINE");
    std::snprintf(line2, sizeof(line2), "OUT: %.2fV %.1fW", telem.vout, telem.wout);
    std::snprintf(line3, sizeof(line3), "T:%.0fC FAN:%.0f", telem.temp[0], telem.fanRpm);

    _impl->u8g2.clearBuffer();
    _impl->u8g2.setFont(u8g2_font_6x12_tr);
    _impl->u8g2.drawStr(2, 16, line1);
    _impl->u8g2.drawStr(2, 36, line2);
    _impl->u8g2.drawStr(2, 56, line3);
    _impl->u8g2.sendBuffer();
}

DisplayStatus DisplayUI::getStatus() const {
    return _impl->status;
}

}  // namespace mynova
