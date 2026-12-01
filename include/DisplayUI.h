#pragma once

#include <cstdint>
#include <functional>
#include "AppTypes.h"

namespace mynova {

// Display UI module contract (implemented in src/DisplayUI.cpp by oled-ui).
// Owns SSD1306 128x64 monochrome OLED on Wire (GPIO3 SDA, GPIO2 SCL @ 400kHz).
// Implements 4-state display power FSM (ACTIVE -> DIM -> SCREENSAVER -> SLEEP),
// night mode, 1-pixel anti-burn-in orbiting, eased page transitions, and 2-button menu.
class DisplayUI {
public:
    DisplayUI();
    ~DisplayUI();

    // Initialize I2C0 (Wire) and SSD1306 OLED with initial DisplayConfig and optional boot hostname.
    bool begin(const DisplayConfig& cfg, const char* bootHostname = nullptr);

    // Apply updated display configuration (brightness, timeouts, screensaver, night mode).
    void applyConfig(const DisplayConfig& cfg);

    // Sync AC Auto Power-On, WiFi STA, Fan target %, timezone offset, safety latch & arm state.
    void setAcAutoOn(bool enabled);
    void setStaEnabled(bool enabled);
    void setFanTargetPct(uint8_t pct);
    void setTzOffsetMin(int16_t tzOffsetMin);
    void setSafetyLatched(bool latched, const char* reason);
    void setArmState(ArmState state, uint32_t remainSec = 0);

    // Direct display controls (from Web UI, HA/MQTT, or button menu).
    void setBrightness(uint8_t pct);  // 0..100
    void setScreenOn(bool on);        // true = wake to ACTIVE, false = force SLEEP
    void wake();                      // Reset inactivity timer & exit DIM/SCREENSAVER/SLEEP
    void toggleSleep();               // Toggle between ACTIVE and SLEEP

    // Input & system notifications.
    void handleButton(const ButtonEvent& ev,
                      const PsuTelemetry& telem,
                      const WifiStatus& wifi,
                      const MqttStatus& mqtt);
    void notifyPowerChange(bool powerOn);
    void notifyAlert(const char* title, const char* detail);
    void notifyAlertLang(const char* zhTitle, const char* enTitle, const char* detail);
    void showToast(const char* msg, uint16_t durationMs = 2000);
    void showToastLang(const char* zhMsg,
                       const char* enMsg,
                       uint16_t durationMs = 2000,
                       bool flushImmediate = false);

    // Main loop tick (~60 Hz during animation, dirty/1-2 Hz idle, 0 Hz I2C in SLEEP).
    // PsuTelemetry carries v2.1 ratedPowerW, sessionWh, peakW, safetyLatched, safetyTripReason.
    void update(const PsuTelemetry& telem,
                const WifiStatus& wifi,
                const MqttStatus& mqtt,
                uint32_t countdownSec,
                bool timeSynced,
                ArmState armState = ArmState::OFF,
                uint32_t armCutoffRemainSec = 0);

    // Thread-safe snapshot of display state (for telemetry JSON & MQTT).
    DisplayStatus getStatus() const;

    // Action callbacks wired by main.cpp to keep hardware/config access centralized.
    std::function<void(bool powerOn)>     onPowerRequest;
    std::function<void(uint8_t pct)>      onFanCommit;
    std::function<void(uint8_t pct)>      onBrightnessCommit;
    std::function<void(uint16_t sec)>     onAutoOffCommit;
    std::function<void(bool acAutoOn)>    onAcAutoOnCommit;
    std::function<void(bool staEnabled)>  onStaToggleRequest;
    std::function<void(bool apEnabled)>   onApToggleRequest;
    std::function<void(DisplayLang lang)> onLanguageCommit;
    std::function<void()>                 onFaultClearRequest;
    std::function<void()>                 onSafetyUnlatchRequest;
    std::function<void()>                 onRebootRequest;
    std::function<void()>                 onRescueBootRequest;

private:
    struct Impl;
    Impl* _impl = nullptr;
};

}  // namespace mynova
