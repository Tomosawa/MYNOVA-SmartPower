#include "NetManager.h"

#include <WiFi.h>
#include <ctime>

namespace mynova {

// Minimal compiling stub — Stage 2 worker (net-ha-web) replaces this file with
// full weak-WiFi-hardened STA/AP lifecycle, mDNS, captive portal DNS, and esp_sntp.
struct NetManager::Impl {
    WifiConfig wifiCfg;
    NtpConfig  ntpCfg;
    WifiStatus status;
    bool       timeSynced = false;
};

NetManager::NetManager() : _impl(new Impl()) {}

NetManager::~NetManager() {
    delete _impl;
    _impl = nullptr;
}

bool NetManager::begin(const WifiConfig& wifiCfg, const NtpConfig& ntpCfg) {
    _impl->wifiCfg = wifiCfg;
    _impl->ntpCfg  = ntpCfg;
    _impl->status.staEnabled = wifiCfg.staEnabled;
    copyStr(_impl->status.ssid, sizeof(_impl->status.ssid), wifiCfg.staSsid);

    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    String mac = WiFi.macAddress();
    copyStr(_impl->status.mac, sizeof(_impl->status.mac), mac.c_str());

    Serial.printf("[NetManager] Stub initialized (MAC=%s)\n", _impl->status.mac);
    return true;
}

void NetManager::applyWifiConfig(const WifiConfig& wifiCfg) {
    _impl->wifiCfg = wifiCfg;
    _impl->status.staEnabled = wifiCfg.staEnabled;
    copyStr(_impl->status.ssid, sizeof(_impl->status.ssid), wifiCfg.staSsid);
}

void NetManager::applyNtpConfig(const NtpConfig& ntpCfg) {
    _impl->ntpCfg = ntpCfg;
}

void NetManager::loop() {
    time_t now = 0;
    time(&now);
    _impl->timeSynced = (now > 1672531200);  // > 2023-01-01
}

void NetManager::startApRecovery() {
    _impl->status.apActive = true;
    Serial.println("[NetManager] AP recovery requested (stub)");
}

void NetManager::setApEnabled(bool enabled) {
    _impl->status.apActive = enabled;
}

WifiStatus NetManager::getStatus() const {
    return _impl->status;
}

bool NetManager::isTimeSynced() const {
    return _impl->timeSynced;
}

String NetManager::scanNetworksJson() {
    return "[]";
}

}  // namespace mynova
