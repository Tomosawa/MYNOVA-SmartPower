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

    // Initialize MQTT subsystem with config and unique device identifier (e.g. MAC hex).
    bool begin(const MqttConfig& cfg, const char* deviceId);

    // Apply updated MQTT configuration (reconnects/stops client cleanly).
    void applyConfig(const MqttConfig& cfg);

    // Sync runtime non-MQTT settings (AC Auto-On & screen auto-off timeout) into
    // state payloads without restarting the MQTT client.
    void syncRuntimeConfig(bool acAutoOn, uint16_t offOnSec);

    // Notify MQTT client when WiFi STA connects or disconnects.
    void onNetworkStateChange(bool staConnected);

    // Periodic loop: publishes compact JSON state on configured interval & handles
    // HA discovery publication after broker connect.
    void loop(const PsuTelemetry& telem,
              const DisplayStatus& disp,
              const WifiStatus& wifi,
              uint32_t countdownSec);

    // Force immediate state publish (e.g. on power toggle, button press, or fault).
    void publishImmediate(const PsuTelemetry& telem,
                          const DisplayStatus& disp,
                          const WifiStatus& wifi,
                          uint32_t countdownSec);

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

private:
    struct Impl;
    Impl* _impl = nullptr;
};

}  // namespace mynova
