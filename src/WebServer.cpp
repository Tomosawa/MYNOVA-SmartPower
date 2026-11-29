#include "WebServer.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include "ConfigStore.h"
#include "DisplayUI.h"
#include "MqttHa.h"
#include "NetManager.h"
#include "PmbusDriver.h"
#include "Scheduler.h"

#if __has_include("WebAssets.h")
#include "WebAssets.h"
#define MYNOVA_HAS_WEB_ASSETS 1
#else
#define MYNOVA_HAS_WEB_ASSETS 0
static const char    WEB_INDEX_ETAG[]      = "\"stub\"";
static const size_t  WEB_INDEX_HTML_GZ_LEN = 0;
static const uint8_t WEB_INDEX_HTML_GZ[]   = {0};
#endif

namespace mynova {

// Minimal compiling stub — Stage 2 worker (net-ha-web) replaces this file with
// full v2 REST API, SSE /api/events, Basic Auth, chunked body reassembly, and Web OTA.
struct WebServer::Impl {
    AsyncWebServer   server{80};
    AsyncEventSource events{"/api/events"};
    WebServerDeps    deps;
    AuthConfig       auth;
    bool             started = false;
};

WebServer::WebServer() : _impl(new Impl()) {}

WebServer::~WebServer() {
    delete _impl;
    _impl = nullptr;
}

bool WebServer::begin(const WebServerDeps& deps) {
    _impl->deps = deps;
    if (deps.configStore) {
        _impl->auth = deps.configStore->getConfig().auth;
    }

    _impl->server.addHandler(&_impl->events);

    _impl->server.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
#if MYNOVA_HAS_WEB_ASSETS
        if (req->hasHeader("If-None-Match") &&
            req->header("If-None-Match") == WEB_INDEX_ETAG) {
            req->send(304);
            return;
        }
        auto* resp = req->beginResponse(200, "text/html; charset=utf-8",
                                        WEB_INDEX_HTML_GZ, WEB_INDEX_HTML_GZ_LEN);
        resp->addHeader("Content-Encoding", "gzip");
        resp->addHeader("ETag", WEB_INDEX_ETAG);
        resp->addHeader("Cache-Control", "public, max-age=31536000, immutable");
        req->send(resp);
#else
        (void)WEB_INDEX_ETAG;
        (void)WEB_INDEX_HTML_GZ_LEN;
        (void)WEB_INDEX_HTML_GZ;
        req->send(200, "text/plain", "MYNOVA SmartPower v" MYNOVA_FW_VERSION " (Web UI stub)");
#endif
    });

    _impl->server.on("/api/telemetry", HTTP_GET, [this](AsyncWebServerRequest* req) {
        JsonDocument doc;
        if (_impl->deps.pmbus) {
            PsuTelemetry t = _impl->deps.pmbus->getTelemetry();
            doc["online"]  = t.online;
            doc["powerOn"] = t.powerOn;
            doc["vout"]    = t.vout;
            doc["wout"]    = t.wout;
        }
        String out;
        serializeJson(doc, out);
        req->send(200, "application/json", out);
    });

    _impl->server.begin();
    _impl->started = true;
    Serial.println("[WebServer] Stub started on port 80");
    return true;
}

void WebServer::applyAuthConfig(const AuthConfig& auth) {
    _impl->auth = auth;
}

void WebServer::broadcastTelemetry(const PsuTelemetry& telem,
                                   const DisplayStatus& disp,
                                   const WifiStatus& wifi,
                                   const MqttStatus& mqtt,
                                   uint32_t countdownSec) {
    if (!_impl->started || _impl->events.count() == 0) return;
    JsonDocument doc;
    doc["online"]       = telem.online;
    doc["powerOn"]      = telem.powerOn;
    doc["vout"]         = telem.vout;
    doc["wout"]         = telem.wout;
    doc["countdownSec"] = countdownSec;
    String payload;
    serializeJson(doc, payload);
    _impl->events.send(payload.c_str(), "telemetry", millis());
}

void WebServer::loop() {}

size_t WebServer::getSseClientCount() const {
    return _impl->started ? _impl->events.count() : 0;
}

}  // namespace mynova
