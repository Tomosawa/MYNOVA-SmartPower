#pragma once

#include <Arduino.h>
#include <functional>
#include "AppTypes.h"

namespace mynova {

// v2.1 WiFi scan entry (includes BSSID & channel for Mesh roaming / BSSID lock)
struct ScannedAp {
    char    ssid[33]  = "";
    char    bssid[18] = "";
    int32_t rssi      = 0;
    uint8_t channel   = 0;
    bool    enc       = false;
};

// Network & Time Manager contract (implemented in src/NetManager.cpp by net-ha-web).
// Owns weak-WiFi-hardened STA/AP lifecycle (WIFI_PS_NONE, TX power, static IP,
// event-driven exponential backoff reconnect, Mesh RSSI roaming, BSSID lock,
// AP auto-off, mDNS, SoftAP captive portal DNSServer) and non-blocking ESP-IDF esp_sntp.
class NetManager {
public:
    NetManager();
    ~NetManager();

    // Initialize WiFi subsystem, apply STA/AP/TX power/mDNS/SNTP config.
    bool begin(const WifiConfig& wifiCfg, const NtpConfig& ntpCfg);

    // Reconfigure WiFi or NTP at runtime without blocking.
    void applyWifiConfig(const WifiConfig& wifiCfg);
    void applyNtpConfig(const NtpConfig& ntpCfg);

    // Non-blocking periodic service (DNS captive portal, reconnect backoff, Mesh roam, AP auto-off).
    void loop();

    // Pause/resume Mesh WiFi roaming while Web OTA is active.
    void setOtaActive(bool active);

    // Force-enable SoftAP recovery hotspot (e.g., dual-button 5s hold).
    void startApRecovery();

    // Enable or disable SoftAP manually.
    void setApEnabled(bool enabled);

    // Thread-safe snapshot of current WiFi status (includes bssid & channel in v2.1).
    WifiStatus getStatus() const;

    // True once SNTP has synced a valid epoch timestamp (> 2023-01-01).
    bool isTimeSynced() const;

    // Lock-free configured UTC offset in minutes (e.g. 480 for UTC+8).
    int16_t getTzOffsetMin() const;

    // Trigger a non-blocking SNTP time sync (safe on weak WiFi, never blocks loop()).
    void triggerTimeSync();

    // Format current local time as "YYYY-MM-DD HH:MM:SS" if synced, else "".
    void getFormattedTime(char* buf, size_t len) const;

    // Scan nearby WiFi networks and return JSON array string:
    // [{"ssid":"...","bssid":"AA:BB:CC:DD:EE:FF","rssi":-65,"enc":true,"ch":6}, ...]
    // Must always call WiFi.scanDelete() to avoid SRAM leaks.
    String scanNetworksJson();

    // State transition callbacks wired by main.cpp.
    std::function<void(bool staConnected)> onStaStateChange;
    std::function<void(bool timeSynced)>   onTimeSynced;
    std::function<void(const char* oldBssid,
                       const char* newBssid,
                       int8_t oldRssi,
                       int8_t newRssi)>    onMeshRoam;

private:
    struct Impl;
    Impl* _impl = nullptr;
};

}  // namespace mynova
