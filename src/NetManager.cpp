#include "NetManager.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <esp_sntp.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <vector>

namespace mynova {

namespace {

constexpr uint32_t BACKOFF_INITIAL_MS     = 2000UL;
constexpr uint32_t BACKOFF_MAX_MS         = 30000UL;
constexpr uint32_t BOOT_AP_FALLBACK_MS    = 30000UL;
constexpr uint32_t FALLBACK_AP_OFF_MS     = 30000UL;
constexpr uint32_t RSSI_REFRESH_MS        = 2000UL;
constexpr uint32_t TIME_CHECK_MS          = 1000UL;
constexpr uint32_t SCAN_CACHE_FRESH_MS    = 12000UL;
constexpr uint32_t SCAN_TIMEOUT_MS        = 15000UL;
constexpr time_t   VALID_EPOCH_2024       = 1704067200;  // 2024-01-01 00:00:00 UTC
constexpr uint16_t DNS_PORT               = 53;
constexpr size_t   MAX_SCAN_RESULTS       = 24;

struct LockGuard {
    SemaphoreHandle_t m;
    explicit LockGuard(SemaphoreHandle_t mtx) : m(mtx) {
        if (m) xSemaphoreTakeRecursive(m, portMAX_DELAY);
    }
    ~LockGuard() {
        if (m) xSemaphoreGiveRecursive(m);
    }
};

wifi_power_t mapTxPower(int8_t dbm) {
    if (dbm >= 19) return WIFI_POWER_19_5dBm;
    if (dbm == 18) return WIFI_POWER_18_5dBm;
    if (dbm == 17) return WIFI_POWER_17dBm;
    if (dbm >= 15) return WIFI_POWER_15dBm;
    if (dbm >= 13) return WIFI_POWER_13dBm;
    if (dbm >= 11) return WIFI_POWER_11dBm;
    return WIFI_POWER_8_5dBm;
}

void buildPosixTz(int16_t tzOffsetMin, char* out, size_t outSize) {
    // POSIX TZ sign is inverted relative to UTC offset: UTC+8 (+480m) -> "UTC-8:00"
    const int posixMin = -static_cast<int>(tzOffsetMin);
    const char sign = (posixMin >= 0) ? '+' : '-';
    const int absMin = std::abs(posixMin);
    std::snprintf(out, outSize, "UTC%c%d:%02d", sign, absMin / 60, absMin % 60);
}

bool parseIpStrict(const char* str, IPAddress& out) {
    if (!str || str[0] == '\0') return false;
    return out.fromString(str);
}

}  // namespace

struct NetManager::Impl {
    mutable SemaphoreHandle_t mutex = nullptr;

    WifiConfig wifiCfg;
    NtpConfig  ntpCfg;
    WifiStatus status;

    DNSServer       dnsServer;
    wifi_event_id_t eventId = 0;

    bool     started            = false;
    bool     dnsRunning         = false;
    bool     mdnsRunning        = false;
    bool     sntpStarted        = false;
    bool     timeSynced         = false;
    bool     timeSyncNotified   = false;

    // STA reconnect & backoff state
    bool     staWanted          = false;
    bool     reconnectScheduled = false;
    uint32_t backoffMs          = BACKOFF_INITIAL_MS;
    uint32_t nextReconnectMs    = 0;
    uint32_t staWaitStartMs     = 0;
    uint32_t staConnectedAtMs   = 0;

    // AP fallback & recovery state
    bool     apRecoveryForced   = false;
    bool     apFallbackActive   = false;
    bool     apManualOverride   = false;
    bool     apManualDesired    = false;

    // Deferred actions from WiFi event callback (processed in loop() on main task)
    bool     staEventPending    = false;
    bool     staEventConnected  = false;
    bool     mdnsNeedsStart     = false;
    bool     mdnsNeedsStop      = false;
    bool     sntpNeedsRestart   = false;
    bool     sntpManualTrigger  = false;

    // Periodic timers
    uint32_t lastRssiMs         = 0;
    uint32_t lastTimeCheckMs    = 0;

    // Persistent SNTP server string (lwIP retains pointer)
    char     sntpServer[64]     = "pool.ntp.org";

    // Async WiFi scan state
    bool     scanInProgress     = false;
    bool     scanForcedStaMode  = false;
    uint32_t scanStartedMs      = 0;
    String   cachedScanJson;
    uint32_t cachedScanMs       = 0;
    bool     cachedScanConsumed = true;

    Impl() {
        mutex = xSemaphoreCreateRecursiveMutex();
    }

    ~Impl() {
        if (mutex) {
            vSemaphoreDelete(mutex);
            mutex = nullptr;
        }
    }

    void applyRadioTuningLocked() {
        WiFi.setSleep(false);
        esp_wifi_set_ps(WIFI_PS_NONE);
        WiFi.setTxPower(mapTxPower(wifiCfg.txPowerDbm));
    }

    void stopDnsLocked() {
        if (dnsRunning) {
            dnsServer.stop();
            dnsRunning = false;
        }
    }

    void startDnsLocked() {
        if (!dnsRunning) {
            dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
            if (dnsServer.start(DNS_PORT, "*", WiFi.softAPIP())) {
                dnsRunning = true;
            }
        }
    }

    void startApLocked() {
        const wifi_mode_t targetMode = staWanted ? WIFI_AP_STA : WIFI_AP;
        if (WiFi.getMode() != targetMode) {
            WiFi.mode(targetMode);
        }

        const IPAddress apIp(10, 0, 10, 1);
        const IPAddress apGw(10, 0, 10, 1);
        const IPAddress apSub(255, 255, 255, 0);
        WiFi.softAPConfig(apIp, apGw, apSub);

        const char* ssid = (wifiCfg.apSsid[0] != '\0') ? wifiCfg.apSsid : "MYNOVA";
        const char* pass = (std::strlen(wifiCfg.apPass) >= 8) ? wifiCfg.apPass : nullptr;
        const bool ok = WiFi.softAP(ssid, pass, 1, 0, 4);

        applyRadioTuningLocked();

        if (ok) {
            status.apActive = true;
            String ipStr = WiFi.softAPIP().toString();
            copyStr(status.apIp, sizeof(status.apIp), ipStr.c_str());
            startDnsLocked();
            Serial.printf("[NetManager] SoftAP started: SSID=%s IP=%s\n", ssid, status.apIp);
        } else {
            Serial.println("[NetManager] SoftAP start failed");
        }
    }

    void stopApLocked() {
        stopDnsLocked();
        if (status.apActive || (WiFi.getMode() & WIFI_AP)) {
            WiFi.softAPdisconnect(true);
            status.apActive = false;
        }
        apFallbackActive = false;
        apRecoveryForced = false;
        if (staWanted) {
            if (WiFi.getMode() != WIFI_STA) {
                WiFi.mode(WIFI_STA);
            }
            applyRadioTuningLocked();
            Serial.println("[NetManager] SoftAP stopped -> pure WIFI_STA");
        }
    }

    void startStaLocked() {
        if (!staWanted) return;

        const char* host = (wifiCfg.hostname[0] != '\0') ? wifiCfg.hostname : "mynova";
        WiFi.setHostname(host);

        if (wifiCfg.useStaticIp) {
            IPAddress ip, gw, sn, dns;
            if (parseIpStrict(wifiCfg.staticIp, ip) &&
                parseIpStrict(wifiCfg.gateway, gw) &&
                parseIpStrict(wifiCfg.subnet, sn)) {
                if (!parseIpStrict(wifiCfg.dns, dns)) {
                    dns = gw;
                }
                WiFi.config(ip, gw, sn, dns);
            } else {
                Serial.println("[NetManager] Invalid static IP config, falling back to DHCP");
                WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
            }
        } else {
            WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
        }

        backoffMs          = BACKOFF_INITIAL_MS;
        reconnectScheduled = false;
        staWaitStartMs     = millis();

        WiFi.begin(wifiCfg.staSsid, wifiCfg.staPass);
        applyRadioTuningLocked();
        Serial.printf("[NetManager] Connecting STA to SSID=%s (TX=%d dBm)\n",
                      wifiCfg.staSsid, static_cast<int>(wifiCfg.txPowerDbm));
    }

    void configureSntpLocked(bool forceEnable = false) {
        char tzBuf[24];
        buildPosixTz(ntpCfg.tzOffsetMin, tzBuf, sizeof(tzBuf));
        setenv("TZ", tzBuf, 1);
        tzset();

        if (esp_sntp_enabled()) {
            esp_sntp_stop();
        }
        sntpStarted = false;

        if (!ntpCfg.enabled && !forceEnable) {
            return;
        }

        copyStr(sntpServer, sizeof(sntpServer),
                (ntpCfg.server[0] != '\0') ? ntpCfg.server : "pool.ntp.org");

        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, sntpServer);
        esp_sntp_setservername(1, "time.cloudflare.com");
        esp_sntp_init();
        sntpStarted = true;
        Serial.printf("[NetManager] SNTP started: server=%s TZ=%s\n", sntpServer, tzBuf);
    }

    void harvestScanResultsLocked(int16_t count) {
        struct ScannedNet {
            String  ssid;
            int32_t rssi;
            bool    enc;
            int32_t ch;
        };

        std::vector<ScannedNet> nets;
        if (count > 0) {
            nets.reserve(static_cast<size_t>(count));
            for (int16_t i = 0; i < count; ++i) {
                String ssid = WiFi.SSID(i);
                const int32_t rssi = WiFi.RSSI(i);
                const bool enc = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
                const int32_t ch = WiFi.channel(i);

                if (ssid.isEmpty()) continue;

                // Deduplicate SSID keeping strongest signal
                bool found = false;
                for (auto& existing : nets) {
                    if (existing.ssid == ssid) {
                        if (rssi > existing.rssi) {
                            existing.rssi = rssi;
                            existing.enc  = enc;
                            existing.ch   = ch;
                        }
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    nets.push_back({std::move(ssid), rssi, enc, ch});
                }
            }
        }

        // Always delete scan results from WiFi driver RAM
        WiFi.scanDelete();
        scanInProgress = false;

        if (scanForcedStaMode) {
            scanForcedStaMode = false;
            if (!staWanted && status.apActive) {
                WiFi.mode(WIFI_AP);
                applyRadioTuningLocked();
            }
        }

        std::sort(nets.begin(), nets.end(), [](const ScannedNet& a, const ScannedNet& b) {
            return a.rssi > b.rssi;
        });
        if (nets.size() > MAX_SCAN_RESULTS) {
            nets.resize(MAX_SCAN_RESULTS);
        }

        JsonDocument doc;
        doc["scanning"] = false;
        JsonArray arr = doc["networks"].to<JsonArray>();
        for (const auto& n : nets) {
            JsonObject o = arr.add<JsonObject>();
            o["ssid"] = n.ssid;
            o["rssi"] = n.rssi;
            o["enc"]  = n.enc;
            o["ch"]   = n.ch;
        }

        cachedScanJson = "";
        serializeJson(doc, cachedScanJson);
        cachedScanMs       = millis();
        cachedScanConsumed = false;
    }

    void handleWifiEvent(arduino_event_id_t event, arduino_event_info_t info) {
        LockGuard lock(mutex);
        switch (event) {
            case ARDUINO_EVENT_WIFI_STA_GOT_IP: {
                const bool wasConnected = status.staConnected;
                status.staConnected = true;
                String ipStr = WiFi.localIP().toString();
                copyStr(status.ip, sizeof(status.ip), ipStr.c_str());
                status.rssi = static_cast<int8_t>(WiFi.RSSI());
                copyStr(status.ssid, sizeof(status.ssid), wifiCfg.staSsid);

                backoffMs          = BACKOFF_INITIAL_MS;
                reconnectScheduled = false;
                staConnectedAtMs   = millis();
                mdnsNeedsStart     = true;
                mdnsNeedsStop      = false;
                sntpNeedsRestart   = true;

                if (!wasConnected) {
                    staEventPending   = true;
                    staEventConnected = true;
                }
                Serial.printf("[NetManager] STA connected: IP=%s RSSI=%d dBm\n",
                              status.ip, static_cast<int>(status.rssi));
                break;
            }

            case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
                const bool wasConnected = status.staConnected;
                status.staConnected = false;
                copyStr(status.ip, sizeof(status.ip), "0.0.0.0");
                status.rssi = 0;

                if (wasConnected) {
                    mdnsNeedsStop     = true;
                    mdnsNeedsStart    = false;
                    staEventPending   = true;
                    staEventConnected = false;
                    staWaitStartMs    = millis();
                }

                if (staWanted) {
                    reconnectScheduled = true;
                    nextReconnectMs    = millis() + backoffMs;
                    Serial.printf("[NetManager] STA disconnected (reason=%u), retry in %lu ms\n",
                                  static_cast<unsigned>(info.wifi_sta_disconnected.reason),
                                  static_cast<unsigned long>(backoffMs));
                    backoffMs = std::min(backoffMs * 2UL, BACKOFF_MAX_MS);
                }
                break;
            }

            case ARDUINO_EVENT_WIFI_AP_START: {
                status.apActive = true;
                String ipStr = WiFi.softAPIP().toString();
                copyStr(status.apIp, sizeof(status.apIp), ipStr.c_str());
                break;
            }

            case ARDUINO_EVENT_WIFI_AP_STOP: {
                status.apActive = false;
                break;
            }

            default:
                break;
        }
    }

    void reconfigureNetworkLocked() {
        staWanted = wifiCfg.staEnabled && (wifiCfg.staSsid[0] != '\0');
        status.staEnabled = staWanted;
        copyStr(status.ssid, sizeof(status.ssid), wifiCfg.staSsid);

        // Cancel any pending scan cleanly
        if (scanInProgress) {
            WiFi.scanDelete();
            scanInProgress    = false;
            scanForcedStaMode = false;
        }

        // Determine if AP should be active right now
        bool wantAp = false;
        if (!staWanted) {
            wantAp = true;
        } else if (apRecoveryForced) {
            wantAp = true;
        } else if (apManualOverride) {
            wantAp = apManualDesired;
        } else if (wifiCfg.apEnabled) {
            wantAp = true;
        }

        // Apply radio mode cleanly (prefer pure WIFI_STA when AP is not needed)
        if (staWanted && wantAp) {
            WiFi.mode(WIFI_AP_STA);
            startApLocked();
            startStaLocked();
        } else if (staWanted && !wantAp) {
            stopApLocked();
            WiFi.mode(WIFI_STA);
            startStaLocked();
        } else {
            // Pure AP mode (STA disabled or SSID empty)
            const bool wasConnected = status.staConnected;
            WiFi.disconnect(false, false);
            status.staConnected = false;
            copyStr(status.ip, sizeof(status.ip), "0.0.0.0");
            status.rssi = 0;
            reconnectScheduled = false;
            if (wasConnected) {
                mdnsNeedsStop     = true;
                staEventPending   = true;
                staEventConnected = false;
            }
            WiFi.mode(WIFI_AP);
            startApLocked();
        }
    }
};

NetManager::NetManager() : _impl(new Impl()) {}

NetManager::~NetManager() {
    if (_impl) {
        if (_impl->eventId != 0) {
            WiFi.removeEvent(_impl->eventId);
            _impl->eventId = 0;
        }
        _impl->stopDnsLocked();
        if (_impl->mdnsRunning) {
            MDNS.end();
            _impl->mdnsRunning = false;
        }
        if (esp_sntp_enabled()) {
            esp_sntp_stop();
        }
        if (_impl->scanInProgress) {
            WiFi.scanDelete();
        }
        delete _impl;
        _impl = nullptr;
    }
}

bool NetManager::begin(const WifiConfig& wifiCfg, const NtpConfig& ntpCfg) {
    LockGuard lock(_impl->mutex);
    _impl->wifiCfg = wifiCfg;
    _impl->ntpCfg  = ntpCfg;

    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);

    if (_impl->eventId == 0) {
        _impl->eventId = WiFi.onEvent([this](arduino_event_id_t event, arduino_event_info_t info) {
            if (_impl) {
                _impl->handleWifiEvent(event, info);
            }
        });
    }

    // Initialize radio to read MAC address cleanly
    WiFi.mode(WIFI_STA);
    _impl->applyRadioTuningLocked();
    String mac = WiFi.macAddress();
    copyStr(_impl->status.mac, sizeof(_impl->status.mac), mac.c_str());

    _impl->configureSntpLocked();
    _impl->reconfigureNetworkLocked();
    _impl->started = true;

    Serial.printf("[NetManager] Ready (MAC=%s, STA=%d, AP=%d)\n",
                  _impl->status.mac,
                  _impl->staWanted ? 1 : 0,
                  _impl->status.apActive ? 1 : 0);
    return true;
}

void NetManager::applyWifiConfig(const WifiConfig& wifiCfg) {
    LockGuard lock(_impl->mutex);
    if (wifiCfg == _impl->wifiCfg && !_impl->apRecoveryForced && !_impl->apManualOverride) {
        return;
    }

    const WifiConfig prev = _impl->wifiCfg;
    _impl->wifiCfg = wifiCfg;
    _impl->apRecoveryForced = false;
    _impl->apManualOverride = false;
    _impl->apFallbackActive = false;

    const bool staCredsChanged =
        prev.staEnabled != wifiCfg.staEnabled ||
        std::strcmp(prev.staSsid, wifiCfg.staSsid) != 0 ||
        std::strcmp(prev.staPass, wifiCfg.staPass) != 0 ||
        prev.useStaticIp != wifiCfg.useStaticIp ||
        std::strcmp(prev.staticIp, wifiCfg.staticIp) != 0 ||
        std::strcmp(prev.gateway, wifiCfg.gateway) != 0 ||
        std::strcmp(prev.subnet, wifiCfg.subnet) != 0 ||
        std::strcmp(prev.dns, wifiCfg.dns) != 0 ||
        std::strcmp(prev.hostname, wifiCfg.hostname) != 0;

    const bool apChanged =
        prev.apEnabled != wifiCfg.apEnabled ||
        std::strcmp(prev.apSsid, wifiCfg.apSsid) != 0 ||
        std::strcmp(prev.apPass, wifiCfg.apPass) != 0;

    if (staCredsChanged) {
        _impl->reconfigureNetworkLocked();
    } else {
        _impl->applyRadioTuningLocked();
        if (apChanged) {
            if (wifiCfg.apEnabled || !_impl->staWanted) {
                _impl->startApLocked();
            } else {
                _impl->stopApLocked();
            }
        }
        // Reset auto-off countdown if user changed apAutoOffSec while connected
        if (_impl->status.staConnected && _impl->status.apActive) {
            _impl->staConnectedAtMs = millis();
        }
    }
}

void NetManager::applyNtpConfig(const NtpConfig& ntpCfg) {
    LockGuard lock(_impl->mutex);
    if (ntpCfg == _impl->ntpCfg) return;
    _impl->ntpCfg = ntpCfg;
    _impl->configureSntpLocked();
}

void NetManager::startApRecovery() {
    LockGuard lock(_impl->mutex);
    _impl->apRecoveryForced = true;
    _impl->apManualOverride = false;
    _impl->startApLocked();
    Serial.println("[NetManager] AP rescue mode activated");
}

void NetManager::setApEnabled(bool enabled) {
    LockGuard lock(_impl->mutex);
    _impl->apManualOverride = true;
    _impl->apManualDesired  = enabled;
    if (enabled) {
        _impl->apRecoveryForced = false;
        _impl->startApLocked();
    } else {
        // Never disable AP if STA isn't configured (would make device unreachable)
        if (!_impl->staWanted) {
            Serial.println("[NetManager] Keeping AP active (no STA SSID configured)");
            return;
        }
        _impl->stopApLocked();
    }
}

void NetManager::loop() {
    if (!_impl->started) return;

    const uint32_t nowMs = millis();
    bool fireStaCb     = false;
    bool staCbVal      = false;
    bool fireTimeCb    = false;

    {
        LockGuard lock(_impl->mutex);

        // 1. Service captive portal DNS (no-op on AsyncUDP DNSServer, kept for compatibility)
        if (_impl->dnsRunning) {
            _impl->dnsServer.processNextRequest();
        }

        // 2. Harvest async WiFi scan results promptly so driver RAM never leaks
        if (_impl->scanInProgress) {
            const int16_t n = WiFi.scanComplete();
            if (n >= 0) {
                _impl->harvestScanResultsLocked(n);
            } else if (n == WIFI_SCAN_FAILED || (nowMs - _impl->scanStartedMs) >= SCAN_TIMEOUT_MS) {
                WiFi.scanDelete();
                _impl->scanInProgress = false;
                if (_impl->scanForcedStaMode) {
                    _impl->scanForcedStaMode = false;
                    if (!_impl->staWanted && _impl->status.apActive) {
                        WiFi.mode(WIFI_AP);
                        _impl->applyRadioTuningLocked();
                    }
                }
            }
        }

        // 3. Deferred mDNS & SNTP actions from WiFi events
        if (_impl->mdnsNeedsStop) {
            _impl->mdnsNeedsStop = false;
            if (_impl->mdnsRunning) {
                MDNS.end();
                _impl->mdnsRunning = false;
            }
        }
        if (_impl->mdnsNeedsStart) {
            _impl->mdnsNeedsStart = false;
            if (_impl->mdnsRunning) {
                MDNS.end();
                _impl->mdnsRunning = false;
            }
            const char* host = (_impl->wifiCfg.hostname[0] != '\0') ? _impl->wifiCfg.hostname : "mynova";
            if (MDNS.begin(host)) {
                MDNS.setInstanceName("MYNOVA SmartPower");
                MDNS.addService("http", "tcp", 80);
                _impl->mdnsRunning = true;
                Serial.printf("[NetManager] mDNS started: http://%s.local\n", host);
            }
        }
        if (_impl->sntpNeedsRestart) {
            _impl->sntpNeedsRestart = false;
            const bool manual = _impl->sntpManualTrigger;
            _impl->sntpManualTrigger = false;
            if (_impl->ntpCfg.enabled || manual) {
                if (!esp_sntp_enabled()) {
                    _impl->configureSntpLocked(manual);
                } else {
                    esp_sntp_restart();
                }
            }
        }

        // 4. Deterministic exponential-backoff STA reconnect (don't disturb an active scan)
        if (_impl->staWanted && !_impl->status.staConnected &&
            _impl->reconnectScheduled && !_impl->scanInProgress) {
            if (static_cast<int32_t>(nowMs - _impl->nextReconnectMs) >= 0) {
                _impl->reconnectScheduled = false;
                _impl->applyRadioTuningLocked();
                WiFi.begin(_impl->wifiCfg.staSsid, _impl->wifiCfg.staPass);
            }
        }

        // 5. Boot/disconnect AP fallback: if STA fails for >30s and AP is off, start rescue AP
        if (_impl->staWanted && !_impl->status.staConnected &&
            !_impl->status.apActive && !_impl->apManualOverride) {
            if ((nowMs - _impl->staWaitStartMs) >= BOOT_AP_FALLBACK_MS) {
                _impl->apFallbackActive = true;
                _impl->startApLocked();
                Serial.println("[NetManager] STA offline >30s -> fallback SoftAP started");
            }
        }

        // 6. Auto-disable AP after STA connects -> pure WIFI_STA (stops radio time-slicing!)
        if (_impl->staWanted && _impl->status.staConnected &&
            _impl->status.apActive && !_impl->apRecoveryForced && !_impl->apManualOverride) {
            uint32_t offDelayMs = 0;
            if (_impl->wifiCfg.apAutoOffSec > 0) {
                offDelayMs = static_cast<uint32_t>(_impl->wifiCfg.apAutoOffSec) * 1000UL;
            } else if (_impl->apFallbackActive && !_impl->wifiCfg.apEnabled) {
                offDelayMs = FALLBACK_AP_OFF_MS;
            }
            if (offDelayMs > 0 && (nowMs - _impl->staConnectedAtMs) >= offDelayMs) {
                _impl->stopApLocked();
            }
        }

        // 7. Periodic RSSI refresh
        if (_impl->status.staConnected && (nowMs - _impl->lastRssiMs) >= RSSI_REFRESH_MS) {
            _impl->lastRssiMs = nowMs;
            _impl->status.rssi = static_cast<int8_t>(WiFi.RSSI());
        }

        // 8. Non-blocking SNTP sync check (>= 2024-01-01)
        if ((nowMs - _impl->lastTimeCheckMs) >= TIME_CHECK_MS) {
            _impl->lastTimeCheckMs = nowMs;
            time_t nowSec = 0;
            time(&nowSec);
            if (nowSec >= VALID_EPOCH_2024) {
                _impl->timeSynced = true;
                if (!_impl->timeSyncNotified) {
                    _impl->timeSyncNotified = true;
                    fireTimeCb = true;
                }
            }
        }

        // 9. Capture deferred STA state change callback
        if (_impl->staEventPending) {
            _impl->staEventPending = false;
            fireStaCb = true;
            staCbVal  = _impl->staEventConnected;
        }
    }

    // Invoke user callbacks outside mutex
    if (fireStaCb && onStaStateChange) {
        onStaStateChange(staCbVal);
    }
    if (fireTimeCb && onTimeSynced) {
        onTimeSynced(true);
    }
}

WifiStatus NetManager::getStatus() const {
    LockGuard lock(_impl->mutex);
    return _impl->status;
}

bool NetManager::isTimeSynced() const {
    LockGuard lock(_impl->mutex);
    return _impl->timeSynced;
}

void NetManager::triggerTimeSync() {
    LockGuard lock(_impl->mutex);
    _impl->sntpNeedsRestart  = true;
    _impl->sntpManualTrigger = true;
    _impl->lastTimeCheckMs   = 0;
}

void NetManager::getFormattedTime(char* buf, size_t len) const {
    if (!buf || len == 0) return;
    buf[0] = '\0';
    if (!isTimeSynced()) {
        return;
    }
    time_t nowSec = 0;
    time(&nowSec);
    if (nowSec < VALID_EPOCH_2024) {
        return;
    }
    struct tm tmBuf {};
    if (!localtime_r(&nowSec, &tmBuf)) {
        return;
    }
    std::snprintf(buf, len, "%04d-%02d-%02d %02d:%02d:%02d",
                  tmBuf.tm_year + 1900,
                  tmBuf.tm_mon + 1,
                  tmBuf.tm_mday,
                  tmBuf.tm_hour,
                  tmBuf.tm_min,
                  tmBuf.tm_sec);
}

String NetManager::scanNetworksJson() {
    LockGuard lock(_impl->mutex);
    const uint32_t nowMs = millis();

    // Check if an in-progress async scan has finished
    if (_impl->scanInProgress) {
        const int16_t n = WiFi.scanComplete();
        if (n >= 0) {
            _impl->harvestScanResultsLocked(n);
            _impl->cachedScanConsumed = true;
            return _impl->cachedScanJson;
        }
        if (n == WIFI_SCAN_RUNNING) {
            return "{\"scanning\":true,\"networks\":[]}";
        }
        // Scan failed
        WiFi.scanDelete();
        _impl->scanInProgress = false;
    }

    // If loop() harvested a fresh scan result not yet returned to caller, return it now
    if (!_impl->cachedScanConsumed && !_impl->cachedScanJson.isEmpty() &&
        (nowMs - _impl->cachedScanMs) < SCAN_CACHE_FRESH_MS) {
        _impl->cachedScanConsumed = true;
        return _impl->cachedScanJson;
    }

    // Start a fresh non-blocking async scan
    if (WiFi.getMode() == WIFI_AP) {
        WiFi.mode(WIFI_AP_STA);
        _impl->applyRadioTuningLocked();
        _impl->scanForcedStaMode = true;
    }

    const int16_t res = WiFi.scanNetworks(true, false);
    if (res == WIFI_SCAN_RUNNING) {
        _impl->scanInProgress = true;
        _impl->scanStartedMs  = nowMs;
        return "{\"scanning\":true,\"networks\":[]}";
    }
    if (res >= 0) {
        _impl->harvestScanResultsLocked(res);
        _impl->cachedScanConsumed = true;
        return _impl->cachedScanJson;
    }

    // Fallback: return last cached results if available, otherwise empty list
    if (!_impl->cachedScanJson.isEmpty()) {
        return _impl->cachedScanJson;
    }
    return "{\"scanning\":false,\"networks\":[]}";
}

}  // namespace mynova
