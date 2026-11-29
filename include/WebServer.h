#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include "AppTypes.h"

namespace mynova {

class ConfigStore;
class PmbusDriver;
class Scheduler;
class DisplayUI;
class NetManager;
class MqttHa;
class EventLog;

struct WebServerDeps {
    ConfigStore*  configStore = nullptr;
    PmbusDriver*  pmbus       = nullptr;
    Scheduler*    scheduler   = nullptr;
    DisplayUI*    displayUI   = nullptr;
    NetManager*   netManager  = nullptr;
    MqttHa*       mqttHa      = nullptr;
    EventLog*     eventLog    = nullptr;
    std::function<void(const AppEvent&)> postEvent;
};

// Web Server & SSE contract (implemented in src/WebServer.cpp by net-ha-web).
// Serves single-file gzipped PROGMEM Web UI (WebAssets.h) with ETag + Cache-Control,
// SSE /api/events telemetry stream, hardened chunked-body REST API (including v2.1
// /api/log, /api/safety/unlatch, /api/config/export, /api/config/import), optional
// HTTP Basic Auth, and Web OTA (POST /api/ota via Update.h).
class WebServer {
public:
    WebServer();
    ~WebServer();

    // Start AsyncWebServer on port 80 and register all v2/v2.1 REST + SSE + OTA routes.
    bool begin(const WebServerDeps& deps);

    // Update HTTP Basic Auth settings at runtime.
    void applyAuthConfig(const AuthConfig& auth);

    // Broadcast live telemetry JSON event ("telemetry") over SSE /api/events.
    void broadcastTelemetry(const PsuTelemetry& telem,
                            const DisplayStatus& disp,
                            const WifiStatus& wifi,
                            const MqttStatus& mqtt,
                            uint32_t countdownSec,
                            ArmState armState = ArmState::OFF,
                            uint32_t armCutoffRemainSec = 0);

    // Periodic housekeeping (SSE client cleanup, keepalive).
    void loop();

    // Number of currently connected SSE clients.
    size_t getSseClientCount() const;

private:
    struct Impl;
    Impl* _impl = nullptr;
};

}  // namespace mynova
