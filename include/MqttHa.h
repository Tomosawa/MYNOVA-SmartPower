#pragma once

#include <cstdint>
#include <functional>
#include "AppTypes.h"

namespace mynova {

// Home Assistant MQTT Integration contract (implemented in src/MqttHa.cpp by net-ha-web).
// Uses ESP-IDF native esp_mqtt_client (mqtt_client.h) for weak-WiFi reliability:
// LWT availability, QoS 1 commands, retained state, HA MQTT Auto-Discovery, and
// homeassistant/status birth message re-publishing.
class MqttHa {
public:
    MqttHa();
    ~MqttHa();

    // Initialize MQTT subsystem with config, unique device identifier (e.g. mynova_983158),
    // and human-readable device name for HA discovery (defaults to hostname e.g. mynova-983158).
    bool begin(const MqttConfig& cfg, const char* deviceId, const char* deviceName = nullptr);

    // Update HA discovery device name (e.g. when hostname changes) and re-publish discovery if connected.
    void setDeviceName(const char* deviceName);

    // Apply updated MQTT configuration (reconnects/stops client cleanly).
    void applyConfig(const MqttConfig& cfg);

    // Sync runtime non-MQTT settings (AC Auto-On, screen auto-off timeout, Arm-Cutoff enabled)
    // into state payloads without restarting the MQTT client.
    void syncRuntimeConfig(bool acAutoOn, uint16_t offOnSec, bool armCutoffEnabled = false);

    // Notify MQTT client when WiFi STA connects or disconnects.
    void onNetworkStateChange(bool staConnected);

    // Periodic loop: publishes compact JSON state on configured interval & handles
    // HA discovery publication after broker connect.
    void loop(const PsuTelemetry& telem,
              const DisplayStatus& disp,
              const WifiStatus& wifi,
              uint32_t countdownSec,
              ArmState armState = ArmState::OFF,
              uint32_t armCutoffRemainSec = 0);

    // Force immediate state publish (e.g. on power toggle, button press, or safety trip).
    void publishImmediate(const PsuTelemetry& telem,
                          const DisplayStatus& disp,
                          const WifiStatus& wifi,
                          uint32_t countdownSec,
                          ArmState armState = ArmState::OFF,
                          uint32_t armCutoffRemainSec = 0);

    // Thread-safe status snapshot.
    MqttStatus getStatus() const;

    // Command callbacks wired by main.cpp (executed via app event queue).
    std::function<void(bool powerOn)>                    onPowerCmd;
    std::function<void(bool acAutoOn)>                   onAcAutoOnCmd;
    std::function<void(bool on, uint8_t brightnessPct)>  onDisplayCmd;
    std::function<void(uint16_t timeoutSec)>             onScreenOffTimeoutCmd;
    std::function<void(uint32_t seconds)>                onCountdownCmd;
    std::function<void(uint8_t fanPct)>                  onFanCmd;
    std::function<void()>                                onFaultClearCmd;
    std::function<void()>                                onWakeDisplayCmd;
    std::function<void()>                                onRebootCmd;
    // v2.1 command callbacks
    std::function<void()>                                onSafetyUnlatchCmd;
    std::function<void(bool enabled)>                    onArmCutoffCmd;

private:
    struct Impl;
    Impl* _impl = nullptr;
};

}  // namespace mynova
