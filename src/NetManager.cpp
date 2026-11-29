#include "NetManager.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <algorithm>
#include <atomic>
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

bool parseIpStrict(const char* str, IPAddress& out) {
    if (!str || str[0] == '\0') return false;
    return out.fromString(str);
}

void formatIpv4(uint32_t addr, char* out, size_t outSize) {
    const IPAddress ip(addr);
    std::snprintf(out, outSize, "%u.%u.%u.%u",
                  static_cast<unsigned>(ip[0]),
                  static_cast<unsigned>(ip[1]),
                  static_cast<unsigned>(ip[2]),
                  static_cast<unsigned>(ip[3]));
}

}  // namespace

struct NetManager::Impl {
    mutable SemaphoreHandle_t mutex = nullptr;

    WifiConfig wifiCfg;
    NtpConfig  ntpCfg;
    WifiStatus status;

    DNSServer       dnsServer;
    wifi_event_id_t eventId = 0;

    std::atomic<bool>    started{false};
    std::atomic<bool>    timeSynced{false};
    std::atomic<int16_t> tzOffsetMin{480};

    // loopTask-owned subsystem state (accessed only on loopTask; no mutex held during I/O)
    bool     dnsRunning         = false;
    bool     mdnsRunning        = false;
    bool     sntpStarted        = false;
    bool     timeSyncNotified   = false;

    // STA reconnect & backoff state (guarded by mutex)
    bool     staWanted          = false;
    bool     reconnectScheduled = false;
    uint32_t backoffMs          = BACKOFF_INITIAL_MS;
    uint32_t nextReconnectMs    = 0;
    uint32_t staWaitStartMs     = 0;
    uint32_t staConnectedAtMs   = 0;

    // AP fallback & recovery state (guarded by mutex)
    bool     apRecoveryForced   = false;
    bool     apFallbackActive   = false;
    bool     apManualOverride   = false;
    bool     apManualDesired    = false;

    // Deferred actions from WiFi event callback / async_tcp (guarded by mutex, executed on loopTask)
    bool     staEventPending    = false;
    bool     staEventConnected  = false;
    bool     mdnsNeedsStart     = false;
    bool     mdnsNeedsStop      = false;
    bool     sntpNeedsRestart   = false;
    bool     sntpManualTrigger  = false;

    // Periodic timers (guarded by mutex where shared with event handler)
    uint32_t lastRssiMs         = 0;
    uint32_t lastTimeCheckMs    = 0;

    // Persistent SNTP server string (lwIP retains pointer; only modified on loopTask)
    char     sntpServer[64]     = "pool.ntp.org";

    // Async WiFi scan state (guarded by mutex; radio APIs executed ONLY on loopTask outside mutex)
    bool     scanRequested      = false;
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

    // Must be called WITHOUT holding mutex
    static void applyRadioTuning(int8_t txPowerDbm) {
        WiFi.setSleep(false);
        esp_wifi_set_ps(WIFI_PS_NONE);
        WiFi.setTxPower(mapTxPower(txPowerDbm));
    }

    // Must be called on loopTask WITHOUT holding mutex
    void stopDns() {
        if (dnsRunning) {
            dnsServer.stop();
            dnsRunning = false;
        }
    }

    // Must be called on loopTask WITHOUT holding mutex
    void startDns(const IPAddress& apIp) {
        if (!dnsRunning) {
            dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
            if (dnsServer.start(DNS_PORT, "*", apIp)) {
                dnsRunning = true;
            }
        }
    }

    // Must be called on loopTask WITHOUT holding mutex
    void startAp() {
        bool   wantSta      = false;
        bool   staConn      = false;
        int8_t txPowerDbm   = 19;
        char   apSsid[33]   = "MYNOVA";
        char   apPass[65]   = "";
        {
            LockGuard lock(mutex);
            wantSta    = staWanted;
            staConn    = status.staConnected;
            txPowerDbm = wifiCfg.txPowerDbm;
            copyStr(apSsid, sizeof(apSsid), (wifiCfg.apSsid[0] != '\0') ? wifiCfg.apSsid : "MYNOVA");
            copyStr(apPass, sizeof(apPass), wifiCfg.apPass);
        }

        const wifi_mode_t targetMode = wantSta ? WIFI_AP_STA : WIFI_AP;
        if (WiFi.getMode() != targetMode) {
            WiFi.mode(targetMode);
        }

        const IPAddress apIp(10, 0, 10, 1);
        const IPAddress apGw(10, 0, 10, 1);
        const IPAddress apSub(255, 255, 255, 0);
        WiFi.softAPConfig(apIp, apGw, apSub);

        // Match STA operating channel when STA is connected to prevent single-radio channel conflicts.
        int ch = 1;
        if (staConn) {
            const int staCh = WiFi.channel();
            if (staCh >= 1 && staCh <= 13) {
                ch = staCh;
            }
        }

        const char* pass = (std::strlen(apPass) >= 8) ? apPass : nullptr;
        const bool ok = WiFi.softAP(apSsid, pass, ch, 0, 4);

        applyRadioTuning(txPowerDbm);

        if (ok) {
            const IPAddress actualIp = WiFi.softAPIP();
            char ipBuf[16];
            std::snprintf(ipBuf, sizeof(ipBuf), "%u.%u.%u.%u",
                          static_cast<unsigned>(actualIp[0]),
                          static_cast<unsigned>(actualIp[1]),
                          static_cast<unsigned>(actualIp[2]),
                          static_cast<unsigned>(actualIp[3]));
            startDns(actualIp);

            {
                LockGuard lock(mutex);
                status.apActive = true;
                copyStr(status.apIp, sizeof(status.apIp), ipBuf);
                copyStr(status.apSsid, sizeof(status.apSsid), apSsid);
            }
            Serial.printf("[NetManager] SoftAP started: SSID=%s IP=%s ch=%d\n", apSsid, ipBuf, ch);
        } else {
            Serial.println("[NetManager] SoftAP start failed");
        }
    }

    // Must be called on loopTask WITHOUT holding mutex
    void stopAp() {
        stopDns();

        bool   wantSta    = false;
        bool   apActive   = false;
        int8_t txPowerDbm = 19;
        {
            LockGuard lock(mutex);
            wantSta    = staWanted;
            apActive   = status.apActive;
            txPowerDbm = wifiCfg.txPowerDbm;
        }

        if (apActive || (WiFi.getMode() & WIFI_AP)) {
            WiFi.softAPdisconnect(true);
        }

        {
            LockGuard lock(mutex);
            status.apActive    = false;
            status.apSsid[0]   = '\0';
            apFallbackActive   = false;
            apRecoveryForced   = false;
        }

        if (wantSta) {
            if (WiFi.getMode() != WIFI_STA) {
                WiFi.mode(WIFI_STA);
            }
            applyRadioTuning(txPowerDbm);
            Serial.println("[NetManager] SoftAP stopped -> pure WIFI_STA");
        }
    }

    // Must be called on loopTask WITHOUT holding mutex
    void startSta() {
        WifiConfig cfg;
        {
            LockGuard lock(mutex);
            if (!staWanted) return;
            cfg                = wifiCfg;
            backoffMs          = BACKOFF_INITIAL_MS;
            reconnectScheduled = false;
            staWaitStartMs     = millis();
        }

        const char* host = (cfg.hostname[0] != '\0') ? cfg.hostname : "mynova";
        WiFi.setHostname(host);

        if (cfg.useStaticIp) {
            IPAddress ip, gw, sn, dns;
            if (parseIpStrict(cfg.staticIp, ip) &&
                parseIpStrict(cfg.gateway, gw) &&
                parseIpStrict(cfg.subnet, sn)) {
                if (!parseIpStrict(cfg.dns, dns)) {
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

        WiFi.begin(cfg.staSsid, cfg.staPass);
        applyRadioTuning(cfg.txPowerDbm);
        Serial.printf("[NetManager] Connecting STA to SSID=%s (TX=%d dBm)\n",
                      cfg.staSsid, static_cast<int>(cfg.txPowerDbm));
    }

    // Must be called on loopTask WITHOUT holding mutex
    void configureSntp(bool forceEnable = false) {
        NtpConfig cfg;
        {
            LockGuard lock(mutex);
            cfg = ntpCfg;
        }

        // Update atomic offset only; never call setenv("TZ")/tzset() at runtime (thread-unsafe with localtime_r).
        tzOffsetMin.store(cfg.tzOffsetMin, std::memory_order_relaxed);

        if (esp_sntp_enabled()) {
            esp_sntp_stop();
        }
        sntpStarted = false;

        if (!cfg.enabled && !forceEnable) {
            return;
        }

        copyStr(sntpServer, sizeof(sntpServer),
                (cfg.server[0] != '\0') ? cfg.server : "pool.ntp.org");

        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, sntpServer);
        esp_sntp_setservername(1, "time.cloudflare.com");
        esp_sntp_init();
        sntpStarted = true;
        Serial.printf("[NetManager] SNTP started: server=%s tzOffsetMin=%d\n",
                      sntpServer, static_cast<int>(cfg.tzOffsetMin));
    }

    // Must be called on loopTask WITHOUT holding mutex
    void harvestScanResults(int16_t count) {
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

        bool   restoreAp  = false;
        int8_t txPowerDbm = 19;
        {
            LockGuard lock(mutex);
            if (scanForcedStaMode) {
                scanForcedStaMode = false;
                if (!staWanted && status.apActive) {
                    restoreAp  = true;
                    txPowerDbm = wifiCfg.txPowerDbm;
                }
            }
        }
        if (restoreAp) {
            WiFi.mode(WIFI_AP);
            applyRadioTuning(txPowerDbm);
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

        String jsonOut;
        serializeJson(doc, jsonOut);

        {
            LockGuard lock(mutex);
            scanInProgress     = false;
            cachedScanJson     = std::move(jsonOut);
            cachedScanMs       = millis();
            cachedScanConsumed = false;
        }
    }

    // Runs on Arduino Core 3.x network_event task: MUST ONLY touch RAM under mutex (never call blocking WiFi APIs)
    void handleWifiEvent(arduino_event_id_t event, arduino_event_info_t info) {
        switch (event) {
            case ARDUINO_EVENT_WIFI_STA_GOT_IP: {
                char ipBuf[16];
                formatIpv4(info.got_ip.ip_info.ip.addr, ipBuf, sizeof(ipBuf));
                {
                    LockGuard lock(mutex);
                    const bool wasConnected = status.staConnected;
                    status.staConnected = true;
                    copyStr(status.ip, sizeof(status.ip), ipBuf);
                    copyStr(status.ssid, sizeof(status.ssid), wifiCfg.staSsid);

                    backoffMs          = BACKOFF_INITIAL_MS;
                    reconnectScheduled = false;
                    staConnectedAtMs   = millis();
                    lastRssiMs         = 0;  // Prompt loop() to refresh RSSI immediately
                    mdnsNeedsStart     = true;
                    mdnsNeedsStop      = false;
                    sntpNeedsRestart   = true;

                    if (!wasConnected) {
                        staEventPending   = true;
                        staEventConnected = true;
                    }
                }
                Serial.printf("[NetManager] STA connected: IP=%s\n", ipBuf);
                break;
            }

            case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
                bool     willRetry = false;
                uint32_t retryInMs = 0;
                {
                    LockGuard lock(mutex);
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
                        willRetry          = true;
                        retryInMs          = backoffMs;
                        reconnectScheduled = true;
                        nextReconnectMs    = millis() + backoffMs;
                        backoffMs          = std::min(backoffMs * 2UL, BACKOFF_MAX_MS);
                    }
                }
                if (willRetry) {
                    Serial.printf("[NetManager] STA disconnected (reason=%u), retry in %lu ms\n",
                                  static_cast<unsigned>(info.wifi_sta_disconnected.reason),
                                  static_cast<unsigned long>(retryInMs));
                }
                break;
            }

            case ARDUINO_EVENT_WIFI_AP_START: {
                LockGuard lock(mutex);
                status.apActive = true;
                if (status.apSsid[0] == '\0') {
                    copyStr(status.apSsid, sizeof(status.apSsid),
                            (wifiCfg.apSsid[0] != '\0') ? wifiCfg.apSsid : "MYNOVA");
                }
                break;
            }

            case ARDUINO_EVENT_WIFI_AP_STOP: {
                LockGuard lock(mutex);
                status.apActive  = false;
                status.apSsid[0] = '\0';
                break;
            }

            default:
                break;
        }
    }

    // Must be called on loopTask WITHOUT holding mutex
    void reconfigureNetwork() {
        bool wantSta    = false;
        bool wantAp     = false;
        bool cancelScan = false;
        {
            LockGuard lock(mutex);
            staWanted         = wifiCfg.staEnabled && (wifiCfg.staSsid[0] != '\0');
            status.staEnabled = staWanted;
            copyStr(status.ssid, sizeof(status.ssid), wifiCfg.staSsid);

            if (scanInProgress) {
                cancelScan        = true;
                scanInProgress    = false;
                scanForcedStaMode = false;
            }
            scanRequested = false;

            wantSta = staWanted;
            if (!staWanted) {
                wantAp = true;
            } else if (apRecoveryForced) {
                wantAp = true;
            } else if (apManualOverride) {
                wantAp = apManualDesired;
            } else if (wifiCfg.apEnabled) {
                wantAp = true;
            }
        }

        if (cancelScan) {
            WiFi.scanDelete();
        }

        // Apply radio mode cleanly (prefer pure WIFI_STA when AP is not needed)
        if (wantSta && wantAp) {
            WiFi.mode(WIFI_AP_STA);
            startAp();
            startSta();
        } else if (wantSta && !wantAp) {
            stopAp();
            WiFi.mode(WIFI_STA);
            startSta();
        } else {
            // Pure AP mode (STA disabled or SSID empty)
            WiFi.disconnect(false, false);
            {
                LockGuard lock(mutex);
                const bool wasConnected = status.staConnected;
                status.staConnected = false;
                copyStr(status.ip, sizeof(status.ip), "0.0.0.0");
                status.rssi        = 0;
                reconnectScheduled = false;
                if (wasConnected) {
                    mdnsNeedsStop     = true;
                    staEventPending   = true;
                    staEventConnected = false;
                }
            }
            WiFi.mode(WIFI_AP);
            startAp();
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
        _impl->stopDns();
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
    {
        LockGuard lock(_impl->mutex);
        _impl->wifiCfg = wifiCfg;
        _impl->ntpCfg  = ntpCfg;
    }
    _impl->tzOffsetMin.store(ntpCfg.tzOffsetMin, std::memory_order_relaxed);

    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);

    if (_impl->eventId == 0) {
        _impl->eventId = WiFi.onEvent([this](arduino_event_id_t event, arduino_event_info_t info) {
            if (_impl) {
                _impl->handleWifiEvent(event, info);
            }
        });
    }

    // Initialize radio to read MAC address cleanly (outside mutex)
    WiFi.mode(WIFI_STA);
    Impl::applyRadioTuning(wifiCfg.txPowerDbm);
    String mac = WiFi.macAddress();
    {
        LockGuard lock(_impl->mutex);
        copyStr(_impl->status.mac, sizeof(_impl->status.mac), mac.c_str());
    }

    _impl->configureSntp();
    _impl->reconfigureNetwork();
    _impl->started.store(true, std::memory_order_release);

    const WifiStatus st = getStatus();
    Serial.printf("[NetManager] Ready (MAC=%s, STA=%d, AP=%d)\n",
                  st.mac, st.staEnabled ? 1 : 0, st.apActive ? 1 : 0);
    return true;
}

void NetManager::applyWifiConfig(const WifiConfig& wifiCfg) {
    WifiConfig prev;
    bool staWantedNow = false;
    bool staConnNow   = false;
    bool apActiveNow  = false;
    {
        LockGuard lock(_impl->mutex);
        // Return early when WiFi config is unchanged so unrelated config saves
        // (Display/NTP/MQTT/Auth) never clear rescue/manual AP flags.
        if (wifiCfg == _impl->wifiCfg) {
            return;
        }

        prev                    = _impl->wifiCfg;
        _impl->wifiCfg          = wifiCfg;
        _impl->apRecoveryForced = false;
        _impl->apManualOverride = false;
        _impl->apFallbackActive = false;
        staWantedNow            = _impl->staWanted;
        staConnNow              = _impl->status.staConnected;
        apActiveNow             = _impl->status.apActive;
    }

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
        _impl->reconfigureNetwork();
    } else {
        Impl::applyRadioTuning(wifiCfg.txPowerDbm);
        if (apChanged) {
            if (wifiCfg.apEnabled || !staWantedNow) {
                _impl->startAp();
            } else {
                _impl->stopAp();
            }
        }
        // Reset auto-off countdown if user changed apAutoOffSec while connected
        if (staConnNow && apActiveNow) {
            LockGuard lock(_impl->mutex);
            _impl->staConnectedAtMs = millis();
        }
    }
}

void NetManager::applyNtpConfig(const NtpConfig& ntpCfg) {
    {
        LockGuard lock(_impl->mutex);
        if (ntpCfg == _impl->ntpCfg) return;
        _impl->ntpCfg = ntpCfg;
    }
    _impl->configureSntp();
}

void NetManager::startApRecovery() {
    {
        LockGuard lock(_impl->mutex);
        _impl->apRecoveryForced = true;
        _impl->apManualOverride = false;
    }
    _impl->startAp();
    Serial.println("[NetManager] AP rescue mode activated");
}

void NetManager::setApEnabled(bool enabled) {
    bool wantSta = false;
    {
        LockGuard lock(_impl->mutex);
        _impl->apManualOverride = true;
        _impl->apManualDesired  = enabled;
        if (enabled) {
            _impl->apRecoveryForced = false;
        }
        wantSta = _impl->staWanted;
    }
    if (enabled) {
        _impl->startAp();
    } else {
        // Never disable AP if STA isn't configured (would make device unreachable)
        if (!wantSta) {
            Serial.println("[NetManager] Keeping AP active (no STA SSID configured)");
            return;
        }
        _impl->stopAp();
    }
}

void NetManager::setOtaActive(bool active) {
    (void)active;  // Stage 2 (v21-net-web-ha) implements Mesh roaming pause during OTA
}

void NetManager::loop() {
    if (!_impl->started.load(std::memory_order_acquire)) return;

    const uint32_t nowMs = millis();

    // 1. Service captive portal DNS outside mutex
    if (_impl->dnsRunning) {
        _impl->dnsServer.processNextRequest();
    }

    // 2. Snapshot deferred flags & timers under a brief mutex lock
    bool     doStartScan        = false;
    bool     doPollScan         = false;
    uint32_t scanStartedMs      = 0;
    bool     doMdnsStop         = false;
    bool     doMdnsStart        = false;
    char     mdnsHost[33]       = "mynova";
    bool     doSntpRestart      = false;
    bool     sntpManual         = false;
    bool     ntpEnabled         = false;
    bool     doReconnect        = false;
    char     reconnSsid[33]     = "";
    char     reconnPass[65]     = "";
    int8_t   txPowerDbm         = 19;
    bool     doFallbackAp       = false;
    bool     doAutoOffAp        = false;
    bool     doRssiRefresh      = false;
    bool     doTimeCheck        = false;
    bool     fireStaCb          = false;
    bool     staCbVal           = false;
    bool     fireTimeCb         = false;

    {
        LockGuard lock(_impl->mutex);

        txPowerDbm = _impl->wifiCfg.txPowerDbm;

        if (_impl->scanRequested && !_impl->scanInProgress) {
            _impl->scanRequested = false;
            doStartScan          = true;
        } else if (_impl->scanInProgress) {
            doPollScan    = true;
            scanStartedMs = _impl->scanStartedMs;
        }

        if (_impl->mdnsNeedsStop) {
            _impl->mdnsNeedsStop = false;
            doMdnsStop           = true;
        }
        if (_impl->mdnsNeedsStart) {
            _impl->mdnsNeedsStart = false;
            doMdnsStart           = true;
            copyStr(mdnsHost, sizeof(mdnsHost),
                    (_impl->wifiCfg.hostname[0] != '\0') ? _impl->wifiCfg.hostname : "mynova");
        }
        if (_impl->sntpNeedsRestart) {
            _impl->sntpNeedsRestart  = false;
            doSntpRestart            = true;
            sntpManual               = _impl->sntpManualTrigger;
            _impl->sntpManualTrigger = false;
            ntpEnabled               = _impl->ntpCfg.enabled;
        }

        // Deterministic exponential-backoff STA reconnect (don't disturb an active scan)
        if (_impl->staWanted && !_impl->status.staConnected &&
            _impl->reconnectScheduled && !_impl->scanInProgress && !doStartScan) {
            if (static_cast<int32_t>(nowMs - _impl->nextReconnectMs) >= 0) {
                _impl->reconnectScheduled = false;
                doReconnect               = true;
                copyStr(reconnSsid, sizeof(reconnSsid), _impl->wifiCfg.staSsid);
                copyStr(reconnPass, sizeof(reconnPass), _impl->wifiCfg.staPass);
            }
        }

        // Boot/disconnect AP fallback: if STA fails for >30s and AP is off, start rescue AP
        if (_impl->staWanted && !_impl->status.staConnected &&
            !_impl->status.apActive && !_impl->apManualOverride) {
            if ((nowMs - _impl->staWaitStartMs) >= BOOT_AP_FALLBACK_MS) {
                _impl->apFallbackActive = true;
                doFallbackAp            = true;
            }
        }

        // Auto-disable AP after STA connects -> pure WIFI_STA (stops radio time-slicing!)
        if (_impl->staWanted && _impl->status.staConnected &&
            _impl->status.apActive && !_impl->apRecoveryForced && !_impl->apManualOverride) {
            uint32_t offDelayMs = 0;
            if (_impl->wifiCfg.apAutoOffSec > 0) {
                offDelayMs = static_cast<uint32_t>(_impl->wifiCfg.apAutoOffSec) * 1000UL;
            } else if (_impl->apFallbackActive && !_impl->wifiCfg.apEnabled) {
                offDelayMs = FALLBACK_AP_OFF_MS;
            }
            if (offDelayMs > 0 && (nowMs - _impl->staConnectedAtMs) >= offDelayMs) {
                doAutoOffAp = true;
            }
        }

        // Periodic RSSI refresh
        if (_impl->status.staConnected &&
            (_impl->lastRssiMs == 0 || (nowMs - _impl->lastRssiMs) >= RSSI_REFRESH_MS)) {
            _impl->lastRssiMs = nowMs ? nowMs : 1UL;
            doRssiRefresh     = true;
        }

        // Non-blocking SNTP sync check (>= 2024-01-01)
        if (_impl->lastTimeCheckMs == 0 || (nowMs - _impl->lastTimeCheckMs) >= TIME_CHECK_MS) {
            _impl->lastTimeCheckMs = nowMs ? nowMs : 1UL;
            doTimeCheck            = true;
        }

        // Capture deferred STA state change callback
        if (_impl->staEventPending) {
            _impl->staEventPending = false;
            fireStaCb              = true;
            staCbVal               = _impl->staEventConnected;
        }
    }

    // 3. Execute deferred WiFi scan start/poll OUTSIDE mutex (never blocks network_event task)
    if (doStartScan) {
        bool forcedSta = false;
        if (WiFi.getMode() == WIFI_AP) {
            WiFi.mode(WIFI_AP_STA);
            Impl::applyRadioTuning(txPowerDbm);
            forcedSta = true;
        }
        const int16_t res = WiFi.scanNetworks(true, false);
        if (res == WIFI_SCAN_RUNNING) {
            LockGuard lock(_impl->mutex);
            _impl->scanInProgress    = true;
            _impl->scanForcedStaMode = forcedSta;
            _impl->scanStartedMs     = nowMs;
        } else if (res >= 0) {
            {
                LockGuard lock(_impl->mutex);
                _impl->scanForcedStaMode = forcedSta;
            }
            _impl->harvestScanResults(res);
        } else {
            WiFi.scanDelete();
            bool restoreAp = false;
            {
                LockGuard lock(_impl->mutex);
                _impl->scanInProgress    = false;
                _impl->scanForcedStaMode = false;
                if (forcedSta && !_impl->staWanted && _impl->status.apActive) {
                    restoreAp = true;
                }
                if (_impl->cachedScanJson.isEmpty()) {
                    _impl->cachedScanJson = "{\"scanning\":false,\"networks\":[]}";
                }
                _impl->cachedScanMs       = nowMs;
                _impl->cachedScanConsumed = false;
            }
            if (restoreAp) {
                WiFi.mode(WIFI_AP);
                Impl::applyRadioTuning(txPowerDbm);
            }
        }
    } else if (doPollScan) {
        const int16_t n = WiFi.scanComplete();
        if (n >= 0) {
            _impl->harvestScanResults(n);
        } else if (n == WIFI_SCAN_FAILED || (nowMs - scanStartedMs) >= SCAN_TIMEOUT_MS) {
            WiFi.scanDelete();
            bool restoreAp = false;
            {
                LockGuard lock(_impl->mutex);
                _impl->scanInProgress = false;
                if (_impl->scanForcedStaMode) {
                    _impl->scanForcedStaMode = false;
                    if (!_impl->staWanted && _impl->status.apActive) {
                        restoreAp = true;
                    }
                }
                if (_impl->cachedScanJson.isEmpty()) {
                    _impl->cachedScanJson = "{\"scanning\":false,\"networks\":[]}";
                }
                _impl->cachedScanMs       = nowMs;
                _impl->cachedScanConsumed = false;
            }
            if (restoreAp) {
                WiFi.mode(WIFI_AP);
                Impl::applyRadioTuning(txPowerDbm);
            }
        }
    }

    // 4. Deferred mDNS & SNTP actions OUTSIDE mutex
    if (doMdnsStop && _impl->mdnsRunning) {
        MDNS.end();
        _impl->mdnsRunning = false;
    }
    if (doMdnsStart) {
        if (_impl->mdnsRunning) {
            MDNS.end();
            _impl->mdnsRunning = false;
        }
        if (MDNS.begin(mdnsHost)) {
            MDNS.setInstanceName("MYNOVA SmartPower");
            MDNS.addService("http", "tcp", 80);
            _impl->mdnsRunning = true;
            Serial.printf("[NetManager] mDNS started: http://%s.local\n", mdnsHost);
        }
    }
    if (doSntpRestart && (ntpEnabled || sntpManual)) {
        if (!esp_sntp_enabled()) {
            _impl->configureSntp(sntpManual);
        } else {
            esp_sntp_restart();
        }
    }

    // 5. STA reconnect OUTSIDE mutex
    if (doReconnect) {
        Impl::applyRadioTuning(txPowerDbm);
        WiFi.begin(reconnSsid, reconnPass);
    }

    // 6. Fallback SoftAP & Auto-off AP OUTSIDE mutex
    if (doFallbackAp) {
        _impl->startAp();
        Serial.println("[NetManager] STA offline >30s -> fallback SoftAP started");
    }
    if (doAutoOffAp) {
        _impl->stopAp();
    }

    // 7. RSSI refresh OUTSIDE mutex, commit under lock
    if (doRssiRefresh) {
        const int8_t rssi = static_cast<int8_t>(WiFi.RSSI());
        LockGuard lock(_impl->mutex);
        if (_impl->status.staConnected) {
            _impl->status.rssi = rssi;
        }
    }

    // 8. SNTP sync check
    if (doTimeCheck) {
        time_t nowSec = 0;
        time(&nowSec);
        if (nowSec >= VALID_EPOCH_2024) {
            _impl->timeSynced.store(true, std::memory_order_release);
            if (!_impl->timeSyncNotified) {
                _impl->timeSyncNotified = true;
                fireTimeCb              = true;
            }
        }
    }

    // 9. Invoke user callbacks OUTSIDE mutex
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
    return _impl->timeSynced.load(std::memory_order_acquire);
}

int16_t NetManager::getTzOffsetMin() const {
    return _impl->tzOffsetMin.load(std::memory_order_relaxed);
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
    if (!getLocalTm(nowSec, getTzOffsetMin(), &tmBuf)) {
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
    // Runs on async_tcp: NEVER call WiFi.mode()/WiFi.scanNetworks() here.
    // Defer radio scan execution to loopTask via scanRequested flag.
    LockGuard lock(_impl->mutex);
    const uint32_t nowMs = millis();

    if (_impl->scanInProgress || _impl->scanRequested) {
        return "{\"scanning\":true,\"networks\":[]}";
    }

    // If loop() harvested a fresh scan result not yet returned to caller, return it now
    if (!_impl->cachedScanConsumed && !_impl->cachedScanJson.isEmpty() &&
        (nowMs - _impl->cachedScanMs) < SCAN_CACHE_FRESH_MS) {
        _impl->cachedScanConsumed = true;
        return _impl->cachedScanJson;
    }

    // Queue a fresh non-blocking async scan on loopTask
    _impl->scanRequested = true;
    return "{\"scanning\":true,\"networks\":[]}";
}

}  // namespace mynova
