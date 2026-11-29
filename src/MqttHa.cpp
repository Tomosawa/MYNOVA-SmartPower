#include "MqttHa.h"

#include <Arduino.h>

namespace mynova {

// Minimal compiling stub — Stage 2 worker (net-ha-web) replaces this file with
// ESP-IDF native esp_mqtt_client (mqtt_client.h) + Home Assistant MQTT Discovery.
struct MqttHa::Impl {
    MqttConfig cfg;
    MqttStatus status;
    char       deviceId[32] = "";
};

MqttHa::MqttHa() : _impl(new Impl()) {}

MqttHa::~MqttHa() {
    delete _impl;
    _impl = nullptr;
}

bool MqttHa::begin(const MqttConfig& cfg, const char* deviceId) {
    _impl->cfg = cfg;
    _impl->status.enabled = cfg.enabled;
    _impl->status.connected = false;
    copyStr(_impl->deviceId, sizeof(_impl->deviceId), deviceId ? deviceId : "mynova");
    Serial.printf("[MqttHa] Stub initialized (enabled=%d, id=%s)\n",
                  cfg.enabled ? 1 : 0, _impl->deviceId);
    return true;
}

void MqttHa::applyConfig(const MqttConfig& cfg) {
    _impl->cfg = cfg;
    _impl->status.enabled = cfg.enabled;
    if (!cfg.enabled) {
        _impl->status.connected = false;
    }
}

void MqttHa::onNetworkStateChange(bool staConnected) {
    if (!staConnected) {
        _impl->status.connected = false;
    }
}

void MqttHa::loop(const PsuTelemetry& telem,
                  const DisplayStatus& disp,
                  const WifiStatus& wifi,
                  uint32_t countdownSec) {}

void MqttHa::publishImmediate(const PsuTelemetry& telem,
                              const DisplayStatus& disp,
                              const WifiStatus& wifi,
                              uint32_t countdownSec) {}

MqttStatus MqttHa::getStatus() const {
    return _impl->status;
}

}  // namespace mynova
