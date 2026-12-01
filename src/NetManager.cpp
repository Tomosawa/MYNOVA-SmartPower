#include "NetManager.h"
#include "LogBuffer.h"
#include "ConfigStore.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <algorithm>
#include <atomic>
#include <cctype>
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
constexpr uint32_t ROAM_LOW_RSSI_HOLD_MS  = 30000UL;
constexpr uint32_t ROAM_HANDOFF_GRACE_MS  = 6000UL;
constexpr int32_t  ROAM_MIN_CAND_RSSI     = -88;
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
    if (dbm >= 20) return WIFI_POWER_20dBm;
    if (dbm == 19) return WIFI_POWER_19_5dBm;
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

bool isNonZeroMac(const uint8_t* mac) {
    if (!mac) return false;
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0;
}

void formatMacBytes(const uint8_t* mac, char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    if (!isNonZeroMac(mac)) {
        out[0] = '\0';
        return;
    }
    std::snprintf(out, outSize, "%02X:%02X:%02X:%02X:%02X:%02X",
                  static_cast<unsigned>(mac[0]),
                  static_cast<unsigned>(mac[1]),
                  static_cast<unsigned>(mac[2]),
                  static_cast<unsigned>(mac[3]),
                  static_cast<unsigned>(mac[4]),
                  static_cast<unsigned>(mac[5]));
}

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool parseMacBytes(const char* str, uint8_t out[6]) {
    if (!str || !out || std::strlen(str) != 17) return false;
    uint8_t tmp[6] = {0};
    for (int i = 0; i < 6; ++i) {
        const int hi = hexNibble(str[i * 3]);
        const int lo = hexNibble(str[i * 3 + 1]);
        if (hi < 0 || lo < 0) return false;
        if (i < 5) {
            const char sep = str[i * 3 + 2];
            if (sep != ':' && sep != '-') return false;
        }
        tmp[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    if (!isNonZeroMac(tmp)) return false;
    std::memcpy(out, tmp, 6);
    return true;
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
    std::atomic<bool>    otaActive{false};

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

    // Async user WiFi scan state (guarded by mutex; radio APIs executed ONLY on loopTask outside mutex)
    bool     scanRequested       = false;
    bool     scanInProgress      = false;
    bool     scanForcedStaMode   = false;
    bool     scanDisconnectedSta = false;
    uint32_t scanStartedMs       = 0;
    String   cachedScanJson;
    uint32_t cachedScanMs       = 0;
    bool     cachedScanConsumed = true;

    // v2.1 Layer 2 Mesh RSSI smart roaming state (guarded by mutex)
    uint8_t  currentBssidBytes[6]  = {0};
    bool     hasCurrentBssid       = false;
    uint32_t lowRssiSinceMs        = 0;
    uint32_t lastRoamAttemptMs     = 0;
    bool     roamScanInProgress    = false;
    uint32_t roamScanStartedMs     = 0;
    char     roamScanSsid[33]      = "";
    char     roamScanOldBssid[18]  = "";
    uint8_t  roamScanOldBytes[6]   = {0};
    bool     roamScanHasOldBssid   = false;
    int8_t   roamScanOldRssi       = 0;
    bool     roamHandoffActive     = false;
    uint32_t roamHandoffUntilMs    = 0;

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
        char   apSsid[33]   = "";
        char   apPass[65]   = "";
        {
            LockGuard lock(mutex);
            wantSta    = staWanted;
            staConn    = status.staConnected;
            txPowerDbm = wifiCfg.txPowerDbm;
            if (wifiCfg.apSsid[0] != '\0') {
                copyStr(apSsid, sizeof(apSsid), wifiCfg.apSsid);
            } else {
                ConfigStore::defaultApSsid(apSsid, sizeof(apSsid));
            }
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
                if (status.staConnected) {
                    // Reset AP auto-off countdown whenever SoftAP is started while STA is connected
                    staConnectedAtMs = millis();
                }
                copyStr(status.apIp, sizeof(status.apIp), ipBuf);
                copyStr(status.apSsid, sizeof(status.apSsid), apSsid);
            }
            Console.printf("[NetManager] SoftAP started: SSID=%s IP=%s ch=%d\n", apSsid, ipBuf, ch);
        } else {
            Console.println("[NetManager] SoftAP start failed");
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
            Console.println("[NetManager] SoftAP stopped -> pure WIFI_STA");
        }
    }

    void scheduleReconnectOnFailure(const char* context) {
        uint32_t retryInMs = 0;
        bool     scheduled = false;
        {
            LockGuard lock(mutex);
            if (staWanted && !status.staConnected && !reconnectScheduled) {
                const uint32_t nowMs = millis();
                roamHandoffActive    = false;
                retryInMs            = backoffMs;
                reconnectScheduled   = true;
                nextReconnectMs      = nowMs + backoffMs;
                backoffMs            = std::min(backoffMs * 2UL, BACKOFF_MAX_MS);
                scheduled            = true;
            }
        }
        if (scheduled) {
            Console.printf("[NetManager] STA connect (%s) failed synchronously, retry in %lu ms\n",
                          context ? context : "sta",
                          static_cast<unsigned long>(retryInMs));
        }
    }

    // Must be called on loopTask WITHOUT holding mutex.
    // Layer 1: Strongest BSSID selection + 802.11k/v (or strict BSSID lock / roam override).
    // Returns false if driver config or esp_wifi_connect() failed synchronously (caller must reschedule backoff).
    static bool connectStaWithPolicy(const WifiConfig& cfg,
                                     const uint8_t* overrideBssid = nullptr,
                                     uint8_t overrideChannel = 0) {
        WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
        WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);

        uint8_t lockedBytes[6] = {0};
        const bool useOverride = (overrideBssid != nullptr) && isNonZeroMac(overrideBssid);
        const bool useLock     = !useOverride && cfg.bssidLock && parseMacBytes(cfg.lockedBssid, lockedBytes);

        if (useOverride) {
            // Mesh roam handoff: configure wifi_config_t directly via esp_wifi_set_config +
            // esp_wifi_connect() instead of calling esp_wifi_disconnect() followed by WiFi.begin()
            // (which triggers STAClass::connect()'s blocking 1s disconnect(true, 1000) double-disconnect).
            wifi_config_t staCfg{};
            if (esp_wifi_get_config(WIFI_IF_STA, &staCfg) != ESP_OK) {
                std::memset(&staCfg, 0, sizeof(staCfg));
                const size_t ssidLen = std::min(std::strlen(cfg.staSsid), sizeof(staCfg.sta.ssid));
                const size_t passLen = std::min(std::strlen(cfg.staPass), sizeof(staCfg.sta.password));
                std::memcpy(staCfg.sta.ssid, cfg.staSsid, ssidLen);
                std::memcpy(staCfg.sta.password, cfg.staPass, passLen);
                staCfg.sta.threshold.rssi  = -127;
                staCfg.sta.pmf_cfg.capable = true;
            }
            staCfg.sta.scan_method       = WIFI_ALL_CHANNEL_SCAN;
            staCfg.sta.sort_method       = WIFI_CONNECT_AP_BY_SIGNAL;
            staCfg.sta.failure_retry_cnt = 3;
            staCfg.sta.bssid_set         = true;
            std::memcpy(staCfg.sta.bssid, overrideBssid, 6);
            staCfg.sta.channel           = overrideChannel;
            staCfg.sta.rm_enabled        = 0;
            staCfg.sta.btm_enabled       = 0;

            esp_wifi_disconnect();
            const esp_err_t cfgErr = esp_wifi_set_config(WIFI_IF_STA, &staCfg);
            if (cfgErr != ESP_OK) {
                Console.printf("[NetManager] Roam esp_wifi_set_config failed (err=%d)\n",
                              static_cast<int>(cfgErr));
                return false;
            }
            applyRadioTuning(cfg.txPowerDbm);
            const esp_err_t connErr = esp_wifi_connect();
            if (connErr != ESP_OK) {
                Console.printf("[NetManager] Roam esp_wifi_connect failed (err=%d)\n",
                              static_cast<int>(connErr));
                return false;
            }
            return true;
        }

        const uint8_t* targetBssid = useLock ? lockedBytes : nullptr;
        const int32_t  targetCh    = 0;

        // Populate Arduino WiFi STA config without starting connect yet.
        // Use WiFi.STA.begin/connect directly so we get an unambiguous bool instead of
        // WiFi.begin() returning stale WL_CONNECT_FAILED from a previous disconnect.
        if (!WiFi.STA.begin() ||
            !WiFi.STA.connect(cfg.staSsid, cfg.staPass, targetCh, targetBssid, false)) {
            Console.println("[NetManager] WiFi.STA.connect config failed");
            return false;
        }

        wifi_config_t staCfg{};
        if (esp_wifi_get_config(WIFI_IF_STA, &staCfg) == ESP_OK) {
            staCfg.sta.scan_method       = WIFI_ALL_CHANNEL_SCAN;
            staCfg.sta.sort_method       = WIFI_CONNECT_AP_BY_SIGNAL;
            staCfg.sta.failure_retry_cnt = 3;
            if (useLock) {
                staCfg.sta.bssid_set   = true;
                std::memcpy(staCfg.sta.bssid, lockedBytes, 6);
                staCfg.sta.channel     = 0;
                // Per ESP-IDF docs, BTM clears a locked BSSID so disable 802.11k/v when locked
                staCfg.sta.rm_enabled  = 0;
                staCfg.sta.btm_enabled = 0;
            } else {
                staCfg.sta.bssid_set   = false;
                std::memset(staCfg.sta.bssid, 0, 6);
                staCfg.sta.channel     = 0;
                staCfg.sta.rm_enabled  = 1;
                staCfg.sta.btm_enabled = 1;
            }
            const esp_err_t cfgErr = esp_wifi_set_config(WIFI_IF_STA, &staCfg);
            if (cfgErr != ESP_OK) {
                Console.printf("[NetManager] esp_wifi_set_config failed (err=%d)\n",
                              static_cast<int>(cfgErr));
                return false;
            }
        }

        applyRadioTuning(cfg.txPowerDbm);
        const esp_err_t connErr = esp_wifi_connect();
        if (connErr != ESP_OK) {
            Console.printf("[NetManager] esp_wifi_connect failed (err=%d)\n",
                          static_cast<int>(connErr));
            return false;
        }
        return true;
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
            roamHandoffActive  = false;
            lowRssiSinceMs     = 0;
            staWaitStartMs     = millis();
        }

        char host[33] = "";
        if (cfg.hostname[0] != '\0') {
            copyStr(host, sizeof(host), cfg.hostname);
        } else {
            ConfigStore::defaultHostname(host, sizeof(host));
        }
        WiFi.setHostname(host);
        WiFi.STA.setHostname(host);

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
                Console.println("[NetManager] Invalid static IP config, falling back to DHCP");
                WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
            }
        } else {
            WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
        }

        if (!connectStaWithPolicy(cfg)) {
            scheduleReconnectOnFailure("startSta");
        }
        Console.printf("[NetManager] Connecting STA to SSID=%s (TX=%d dBm, bssidLock=%d)\n",
                      cfg.staSsid, static_cast<int>(cfg.txPowerDbm), cfg.bssidLock ? 1 : 0);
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
        Console.printf("[NetManager] SNTP started: server=%s tzOffsetMin=%d\n",
                      sntpServer, static_cast<int>(cfg.tzOffsetMin));
    }

    // Must be called on loopTask WITHOUT holding mutex.
    // Layer 3: Per-BSSID Mesh scan results (deduplicate only exact (ssid, bssid) pairs).
    void harvestScanResults(int16_t count) {
        std::vector<ScannedAp> nets;
        if (count > 0) {
            nets.reserve(static_cast<size_t>(count));
            for (int16_t i = 0; i < count; ++i) {
                const String ssid = WiFi.SSID(i);
                if (ssid.isEmpty()) continue;

                const int32_t rssi = WiFi.RSSI(i);
                const bool    enc  = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
                const int32_t ch   = WiFi.channel(i);

                char bssidBuf[18] = "";
                formatMacBytes(WiFi.BSSID(i), bssidBuf, sizeof(bssidBuf));

                // Deduplicate ONLY exact (ssid, bssid) pairs so multiple Mesh nodes stay visible
                bool found = false;
                for (auto& existing : nets) {
                    if (std::strcmp(existing.ssid, ssid.c_str()) == 0 &&
                        std::strcmp(existing.bssid, bssidBuf) == 0) {
                        if (rssi > existing.rssi) {
                            existing.rssi    = rssi;
                            existing.enc     = enc;
                            existing.channel = static_cast<uint8_t>(ch > 0 && ch <= 255 ? ch : 0);
                        }
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    ScannedAp ap{};
                    copyStr(ap.ssid, sizeof(ap.ssid), ssid.c_str());
                    copyStr(ap.bssid, sizeof(ap.bssid), bssidBuf);
                    ap.rssi    = rssi;
                    ap.channel = static_cast<uint8_t>(ch > 0 && ch <= 255 ? ch : 0);
                    ap.enc     = enc;
                    nets.push_back(ap);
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

        std::sort(nets.begin(), nets.end(), [](const ScannedAp& a, const ScannedAp& b) {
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
            o["ssid"]    = n.ssid;
            o["bssid"]   = n.bssid;
            o["rssi"]    = n.rssi;
            o["channel"] = n.channel;
            o["enc"]     = n.enc;
        }

        String jsonOut;
        serializeJson(doc, jsonOut);

        {
            LockGuard lock(mutex);
            const uint32_t nowMs = millis();
            scanInProgress     = false;
            cachedScanJson     = std::move(jsonOut);
            cachedScanMs       = nowMs;
            cachedScanConsumed = false;
            if (scanDisconnectedSta) {
                scanDisconnectedSta = false;
                if (staWanted && !status.staConnected && !reconnectScheduled) {
                    reconnectScheduled = true;
                    nextReconnectMs    = nowMs + BACKOFF_INITIAL_MS;
                }
            }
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
                    roamHandoffActive  = false;
                    lowRssiSinceMs     = 0;
                    staConnectedAtMs   = millis();
                    lastRssiMs         = 0;  // Prompt loop() to refresh RSSI/BSSID/channel immediately
                    mdnsNeedsStart     = true;
                    mdnsNeedsStop      = false;
                    sntpNeedsRestart   = true;

                    if (!wasConnected) {
                        staEventPending   = true;
                        staEventConnected = true;
                    }
                }
                Console.printf("[NetManager] STA connected: IP=%s\n", ipBuf);
                break;
            }

            case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
                bool     willRetry = false;
                uint32_t retryInMs = 0;
                {
                    LockGuard lock(mutex);
                    const uint32_t nowMs    = millis();
                    const bool wasConnected = status.staConnected;
                    status.staConnected     = false;
                    copyStr(status.ip, sizeof(status.ip), "0.0.0.0");
                    status.rssi             = 0;
                    status.bssid[0]         = '\0';
                    status.channel          = 0;
                    hasCurrentBssid         = false;
                    std::memset(currentBssidBytes, 0, sizeof(currentBssidBytes));
                    lowRssiSinceMs          = 0;

                    if (wasConnected) {
                        mdnsNeedsStop     = true;
                        mdnsNeedsStart    = false;
                        staEventPending   = true;
                        staEventConnected = false;
                        staWaitStartMs    = nowMs;
                    }

                    if (staWanted) {
                        willRetry = true;
                        if (roamHandoffActive &&
                            static_cast<int32_t>(nowMs - roamHandoffUntilMs) < 0) {
                            // Give in-flight Mesh roam handoff time to associate + DHCP;
                            // if it fails, regular reconnect fires at roamHandoffUntilMs
                            // and restores bssid_set = false.
                            reconnectScheduled = true;
                            nextReconnectMs    = roamHandoffUntilMs;
                            retryInMs          = roamHandoffUntilMs - nowMs;
                        } else {
                            roamHandoffActive  = false;
                            retryInMs          = backoffMs;
                            reconnectScheduled = true;
                            nextReconnectMs    = nowMs + backoffMs;
                            backoffMs          = std::min(backoffMs * 2UL, BACKOFF_MAX_MS);
                        }
                    }
                }
                if (willRetry) {
                    Console.printf("[NetManager] STA disconnected (reason=%u), retry in %lu ms\n",
                                  static_cast<unsigned>(info.wifi_sta_disconnected.reason),
                                  static_cast<unsigned long>(retryInMs));
                }
                break;
            }

            case ARDUINO_EVENT_WIFI_AP_START: {
                LockGuard lock(mutex);
                status.apActive = true;
                if (status.apSsid[0] == '\0') {
                    if (wifiCfg.apSsid[0] != '\0') {
                        copyStr(status.apSsid, sizeof(status.apSsid), wifiCfg.apSsid);
                    } else {
                        ConfigStore::defaultApSsid(status.apSsid, sizeof(status.apSsid));
                    }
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

            if (scanInProgress || roamScanInProgress) {
                cancelScan          = true;
                scanInProgress      = false;
                roamScanInProgress  = false;
                scanForcedStaMode   = false;
                scanDisconnectedSta = false;
            }
            scanRequested     = false;
            lowRssiSinceMs    = 0;
            roamHandoffActive = false;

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
            esp_wifi_scan_stop();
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
            if (WiFi.getMode() & WIFI_MODE_STA) {
                WiFi.disconnect(false, false);
            }
            {
                LockGuard lock(mutex);
                const bool wasConnected = status.staConnected;
                status.staConnected     = false;
                copyStr(status.ip, sizeof(status.ip), "0.0.0.0");
                status.rssi             = 0;
                status.bssid[0]         = '\0';
                status.channel          = 0;
                hasCurrentBssid         = false;
                std::memset(currentBssidBytes, 0, sizeof(currentBssidBytes));
                reconnectScheduled      = false;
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
        if (_impl->scanInProgress || _impl->roamScanInProgress) {
            esp_wifi_scan_stop();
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

    // Set hostname BEFORE first WiFi.mode() so esp_netif_set_hostname() applies it to DHCP Option 12
    char host[33] = "";
    if (wifiCfg.hostname[0] != '\0') {
        copyStr(host, sizeof(host), wifiCfg.hostname);
    } else {
        ConfigStore::defaultHostname(host, sizeof(host));
    }
    WiFi.setHostname(host);

    // Read factory eFuse STA MAC directly so MAC & HA deviceId are always valid even in pure AP mode
    char hwMac[18] = "";
    ConfigStore::getHardwareMac(hwMac, sizeof(hwMac));
    if (hwMac[0] == '\0') {
        WiFi.mode(WIFI_STA);
        copyStr(hwMac, sizeof(hwMac), WiFi.macAddress().c_str());
    }
    {
        LockGuard lock(_impl->mutex);
        copyStr(_impl->status.mac, sizeof(_impl->status.mac), hwMac);
        copyStr(_impl->status.hostname, sizeof(_impl->status.hostname), host);
    }

    // Initialize WiFi / esp_netif / LwIP tcpip_mbox BEFORE configuring SNTP
    // (esp_sntp_setoperatingmode() calls tcpip_callback(), which asserts if LwIP is not yet up).
    _impl->reconfigureNetwork();
    _impl->configureSntp();
    _impl->started.store(true, std::memory_order_release);

    const WifiStatus st = getStatus();
    Console.printf("[NetManager] Ready (HOST=%s, MAC=%s, STA=%d, AP=%d)\n",
                  st.hostname, st.mac, st.staEnabled ? 1 : 0, st.apActive ? 1 : 0);
    return true;
}

void NetManager::applyWifiConfig(const WifiConfig& wifiCfg) {
    WifiConfig prev;
    bool staWantedNow    = false;
    bool staCredsChanged = false;
    bool apChanged       = false;
    {
        LockGuard lock(_impl->mutex);
        // Return early when WiFi config is unchanged so unrelated config saves
        // (Display/NTP/MQTT/Auth) never clear rescue/manual AP flags.
        if (wifiCfg == _impl->wifiCfg) {
            return;
        }

        prev = _impl->wifiCfg;

        staCredsChanged =
            prev.staEnabled != wifiCfg.staEnabled ||
            std::strcmp(prev.staSsid, wifiCfg.staSsid) != 0 ||
            std::strcmp(prev.staPass, wifiCfg.staPass) != 0 ||
            prev.useStaticIp != wifiCfg.useStaticIp ||
            std::strcmp(prev.staticIp, wifiCfg.staticIp) != 0 ||
            std::strcmp(prev.gateway, wifiCfg.gateway) != 0 ||
            std::strcmp(prev.subnet, wifiCfg.subnet) != 0 ||
            std::strcmp(prev.dns, wifiCfg.dns) != 0 ||
            std::strcmp(prev.hostname, wifiCfg.hostname) != 0 ||
            prev.bssidLock != wifiCfg.bssidLock ||
            std::strcmp(prev.lockedBssid, wifiCfg.lockedBssid) != 0;

        apChanged =
            prev.apEnabled != wifiCfg.apEnabled ||
            std::strcmp(prev.apSsid, wifiCfg.apSsid) != 0 ||
            std::strcmp(prev.apPass, wifiCfg.apPass) != 0;

        _impl->wifiCfg = wifiCfg;
        if (wifiCfg.hostname[0] != '\0') {
            copyStr(_impl->status.hostname, sizeof(_impl->status.hostname), wifiCfg.hostname);
        } else {
            ConfigStore::defaultHostname(_impl->status.hostname, sizeof(_impl->status.hostname));
        }
        if (std::strcmp(prev.hostname, wifiCfg.hostname) != 0 && _impl->status.staConnected) {
            _impl->mdnsNeedsStart = true;
        }
        // Clear rescue/manual AP overrides ONLY when AP or STA credentials actually change,
        // so editing txPowerDbm or Mesh roam thresholds never kills an active rescue AP.
        if (apChanged || staCredsChanged) {
            _impl->apRecoveryForced = false;
            _impl->apManualOverride = false;
            _impl->apFallbackActive = false;
        }
        _impl->lowRssiSinceMs = 0;
        staWantedNow          = _impl->staWanted;
    }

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
        // Reset auto-off countdown using LIVE status.apActive (covers freshly started AP
        // as well as apAutoOffSec edits while connected).
        {
            LockGuard lock(_impl->mutex);
            if (_impl->status.staConnected && _impl->status.apActive) {
                _impl->staConnectedAtMs = millis();
            }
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
    Console.println("[NetManager] AP rescue mode activated");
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
            Console.println("[NetManager] Keeping AP active (no STA SSID configured)");
            return;
        }
        _impl->stopAp();
    }
}

void NetManager::setOtaActive(bool active) {
    _impl->otaActive.store(active, std::memory_order_release);
}

void NetManager::loop() {
    if (!_impl->started.load(std::memory_order_acquire)) return;

    const uint32_t nowMs   = millis();
    const bool     otaBusy = _impl->otaActive.load(std::memory_order_acquire);

    // 1. Service captive portal DNS outside mutex
    if (_impl->dnsRunning) {
        _impl->dnsServer.processNextRequest();
    }

    // 2. Snapshot deferred flags & timers under a brief mutex lock
    bool       doStartScan        = false;
    bool       staWantedForScan   = false;
    bool       staConnForScan     = false;
    bool       doPollScan         = false;
    uint32_t   scanStartedMs      = 0;
    bool       doStartRoamScan    = false;
    bool       doPollRoamScan     = false;
    uint32_t   roamScanStartedMs  = 0;
    char       roamTargetSsid[33] = "";
    char       roamOldBssid[18]   = "";
    uint8_t    roamOldBytes[6]    = {0};
    bool       roamHasOldBssid    = false;
    int8_t     roamOldRssi        = 0;
    bool       doMdnsStop         = false;
    bool       doMdnsStart        = false;
    char       mdnsHost[33]       = "mynova";
    bool       doSntpRestart      = false;
    bool       sntpManual         = false;
    bool       ntpEnabled         = false;
    bool       doReconnect        = false;
    WifiConfig reconnCfg;
    int8_t     txPowerDbm         = 19;
    bool       doFallbackAp       = false;
    bool       doAutoOffAp        = false;
    bool       doRssiRefresh      = false;
    bool       doTimeCheck        = false;
    bool       fireStaCb          = false;
    bool       staCbVal           = false;
    bool       fireTimeCb         = false;

    {
        LockGuard lock(_impl->mutex);

        txPowerDbm = _impl->wifiCfg.txPowerDbm;

        // Coordinate single ESP-IDF scan engine between user scans and Layer 2 roam scans
        if (_impl->scanInProgress) {
            doPollScan    = true;
            scanStartedMs = _impl->scanStartedMs;
        } else if (_impl->roamScanInProgress) {
            doPollRoamScan    = true;
            roamScanStartedMs = _impl->roamScanStartedMs;
            copyStr(roamTargetSsid, sizeof(roamTargetSsid), _impl->roamScanSsid);
            copyStr(roamOldBssid, sizeof(roamOldBssid), _impl->roamScanOldBssid);
            std::memcpy(roamOldBytes, _impl->roamScanOldBytes, sizeof(roamOldBytes));
            roamHasOldBssid = _impl->roamScanHasOldBssid;
            roamOldRssi     = _impl->roamScanOldRssi;
        } else if (_impl->scanRequested) {
            _impl->scanRequested = false;
            doStartScan          = true;
            staWantedForScan     = _impl->staWanted;
            staConnForScan       = _impl->status.staConnected;
        }

        if (_impl->mdnsNeedsStop) {
            _impl->mdnsNeedsStop = false;
            doMdnsStop           = true;
        }
        if (_impl->mdnsNeedsStart) {
            _impl->mdnsNeedsStart = false;
            doMdnsStart           = true;
            if (_impl->wifiCfg.hostname[0] != '\0') {
                copyStr(mdnsHost, sizeof(mdnsHost), _impl->wifiCfg.hostname);
            } else {
                ConfigStore::defaultHostname(mdnsHost, sizeof(mdnsHost));
            }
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
            _impl->reconnectScheduled &&
            !_impl->scanInProgress && !_impl->roamScanInProgress && !doStartScan) {
            if (static_cast<int32_t>(nowMs - _impl->nextReconnectMs) >= 0) {
                _impl->reconnectScheduled = false;
                _impl->roamHandoffActive  = false;
                doReconnect               = true;
                reconnCfg                 = _impl->wifiCfg;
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

        // Periodic RSSI / BSSID / channel refresh
        if (_impl->status.staConnected &&
            (_impl->lastRssiMs == 0 || (nowMs - _impl->lastRssiMs) >= RSSI_REFRESH_MS)) {
            _impl->lastRssiMs = nowMs ? nowMs : 1UL;
            doRssiRefresh     = true;
        }

        // Layer 2: Evaluate sustained low-RSSI Mesh roaming trigger
        if (!_impl->wifiCfg.roamEnabled || _impl->wifiCfg.bssidLock ||
            !_impl->status.staConnected || otaBusy) {
            _impl->lowRssiSinceMs = 0;
        } else if (!_impl->scanInProgress && !_impl->scanRequested &&
                   !_impl->roamScanInProgress && !doStartScan &&
                   _impl->wifiCfg.staSsid[0] != '\0') {
            const int8_t curRssi = _impl->status.rssi;
            if (curRssi != 0 && curRssi < _impl->wifiCfg.roamThresholdDbm) {
                if (_impl->lowRssiSinceMs == 0) {
                    _impl->lowRssiSinceMs = nowMs ? nowMs : 1UL;
                } else if ((nowMs - _impl->lowRssiSinceMs) >= ROAM_LOW_RSSI_HOLD_MS) {
                    const uint32_t cooldownMs =
                        static_cast<uint32_t>(_impl->wifiCfg.roamCooldownSec) * 1000UL;
                    if (_impl->lastRoamAttemptMs == 0 ||
                        (nowMs - _impl->lastRoamAttemptMs) >= cooldownMs) {
                        doStartRoamScan = true;
                        copyStr(roamTargetSsid, sizeof(roamTargetSsid), _impl->wifiCfg.staSsid);
                        copyStr(roamOldBssid, sizeof(roamOldBssid), _impl->status.bssid);
                        std::memcpy(roamOldBytes, _impl->currentBssidBytes, sizeof(roamOldBytes));
                        roamHasOldBssid = _impl->hasCurrentBssid;
                        roamOldRssi     = curRssi;
                    }
                }
            } else if (curRssi != 0 && curRssi >= _impl->wifiCfg.roamThresholdDbm) {
                _impl->lowRssiSinceMs = 0;
            }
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

    // Helper lambda to evaluate completed targeted roam scan results (called OUTSIDE mutex)
    auto finishRoamScan = [&](int16_t count) {
        int32_t bestRssi       = -128;
        uint8_t bestBytes[6]   = {0};
        char    bestBssid[18]  = "";
        uint8_t bestChannel    = 0;
        bool    foundCandidate = false;

        WifiConfig roamCfg;
        int8_t     liveRssi = roamOldRssi;
        bool       stillEligible = false;
        {
            LockGuard lock(_impl->mutex);
            roamCfg = _impl->wifiCfg;
            if (_impl->status.staConnected && _impl->status.rssi != 0) {
                liveRssi = _impl->status.rssi;
            }
            stillEligible = _impl->status.staConnected &&
                            roamCfg.roamEnabled &&
                            !roamCfg.bssidLock &&
                            !_impl->otaActive.load(std::memory_order_acquire) &&
                            std::strcmp(roamCfg.staSsid, roamTargetSsid) == 0;
        }

        if (stillEligible && count > 0) {
            const int32_t minTargetRssi =
                static_cast<int32_t>(liveRssi) + static_cast<int32_t>(roamCfg.roamHysteresisDb);

            for (int16_t i = 0; i < count; ++i) {
                const String ssid = WiFi.SSID(i);
                if (std::strcmp(ssid.c_str(), roamTargetSsid) != 0) continue;

                const uint8_t* b = WiFi.BSSID(i);
                if (!isNonZeroMac(b)) continue;

                if (roamHasOldBssid && std::memcmp(b, roamOldBytes, 6) == 0) {
                    continue;
                }

                const int32_t rssi = WiFi.RSSI(i);
                if (rssi <= ROAM_MIN_CAND_RSSI || rssi < minTargetRssi) {
                    continue;
                }

                if (!foundCandidate || rssi > bestRssi) {
                    foundCandidate = true;
                    bestRssi       = rssi;
                    std::memcpy(bestBytes, b, 6);
                    formatMacBytes(b, bestBssid, sizeof(bestBssid));
                    const int32_t ch = WiFi.channel(i);
                    bestChannel      = static_cast<uint8_t>(ch > 0 && ch <= 14 ? ch : 0);
                }
            }
        }

        // Always free driver scan results to avoid SRAM leaks
        WiFi.scanDelete();

        {
            LockGuard lock(_impl->mutex);
            _impl->roamScanInProgress = false;
            _impl->lowRssiSinceMs     = 0;
            _impl->lastRoamAttemptMs  = nowMs ? nowMs : 1UL;
            if (foundCandidate) {
                _impl->roamHandoffActive  = true;
                _impl->roamHandoffUntilMs = nowMs + ROAM_HANDOFF_GRACE_MS;
                _impl->reconnectScheduled = false;
                _impl->backoffMs          = BACKOFF_INITIAL_MS;
            }
        }

        if (foundCandidate) {
            Console.printf("[NetManager] Mesh roam %s (%d dBm) -> %s (%ld dBm, ch %u)\n",
                          roamOldBssid[0] ? roamOldBssid : "?",
                          static_cast<int>(liveRssi),
                          bestBssid,
                          static_cast<long>(bestRssi),
                          static_cast<unsigned>(bestChannel));
            if (onMeshRoam) {
                onMeshRoam(roamOldBssid, bestBssid, liveRssi, static_cast<int8_t>(bestRssi));
            }
            if (!Impl::connectStaWithPolicy(roamCfg, bestBytes, bestChannel)) {
                _impl->scheduleReconnectOnFailure("roam");
            }
        }
    };

    // 3. Execute deferred user scan or Layer 2 roam scan OUTSIDE mutex (never blocks network_event task)
    if (doStartScan) {
        bool forcedSta       = false;
        bool disconnectedSta = false;
        if (WiFi.getMode() == WIFI_AP) {
            WiFi.mode(WIFI_AP_STA);
            Impl::applyRadioTuning(txPowerDbm);
            forcedSta = true;
        } else if (!staConnForScan) {
            // Stop any mid-connect STA association scan before starting a user scan so
            // ESP-IDF does not reject WiFi.scanNetworks() with ESP_ERR_WIFI_STATE.
            esp_wifi_disconnect();
            disconnectedSta = staWantedForScan;
        }
        const int16_t res = WiFi.scanNetworks(true, false);
        if (res == WIFI_SCAN_RUNNING) {
            LockGuard lock(_impl->mutex);
            _impl->scanInProgress      = true;
            _impl->scanForcedStaMode   = forcedSta;
            _impl->scanDisconnectedSta = disconnectedSta;
            _impl->scanStartedMs       = nowMs;
        } else if (res >= 0) {
            {
                LockGuard lock(_impl->mutex);
                _impl->scanForcedStaMode   = forcedSta;
                _impl->scanDisconnectedSta = disconnectedSta;
            }
            _impl->harvestScanResults(res);
        } else {
            esp_wifi_scan_stop();
            WiFi.scanDelete();
            bool restoreAp = false;
            {
                LockGuard lock(_impl->mutex);
                _impl->scanInProgress      = false;
                _impl->scanForcedStaMode   = false;
                _impl->scanDisconnectedSta = false;
                if (forcedSta && !_impl->staWanted && _impl->status.apActive) {
                    restoreAp = true;
                }
                // Always replace cachedScanJson on failure so stale networks are never served as fresh
                _impl->cachedScanJson     = "{\"scanning\":false,\"error\":\"WiFi scan failed\",\"networks\":[]}";
                _impl->cachedScanMs       = nowMs;
                _impl->cachedScanConsumed = false;
                if (disconnectedSta && _impl->staWanted && !_impl->status.staConnected &&
                    !_impl->reconnectScheduled) {
                    _impl->reconnectScheduled = true;
                    _impl->nextReconnectMs    = nowMs + BACKOFF_INITIAL_MS;
                }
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
            const bool timedOut = (n != WIFI_SCAN_FAILED);
            esp_wifi_scan_stop();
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
                const bool hadDisconnect   = _impl->scanDisconnectedSta;
                _impl->scanDisconnectedSta = false;
                // Always replace cachedScanJson on failure/timeout so stale networks are never served as fresh
                _impl->cachedScanJson     = timedOut
                                                ? "{\"scanning\":false,\"error\":\"WiFi scan timed out\",\"networks\":[]}"
                                                : "{\"scanning\":false,\"error\":\"WiFi scan failed\",\"networks\":[]}";
                _impl->cachedScanMs       = nowMs;
                _impl->cachedScanConsumed = false;
                if (hadDisconnect && _impl->staWanted && !_impl->status.staConnected &&
                    !_impl->reconnectScheduled) {
                    _impl->reconnectScheduled = true;
                    _impl->nextReconnectMs    = nowMs + BACKOFF_INITIAL_MS;
                }
            }
            if (restoreAp) {
                WiFi.mode(WIFI_AP);
                Impl::applyRadioTuning(txPowerDbm);
            }
        }
    } else if (doStartRoamScan) {
        // Targeted single-SSID async active scan (~120ms/ch)
        const int16_t res = WiFi.scanNetworks(true, false, false, 120, 0, roamTargetSsid);
        if (res == WIFI_SCAN_RUNNING) {
            LockGuard lock(_impl->mutex);
            _impl->roamScanInProgress  = true;
            _impl->roamScanStartedMs   = nowMs;
            copyStr(_impl->roamScanSsid, sizeof(_impl->roamScanSsid), roamTargetSsid);
            copyStr(_impl->roamScanOldBssid, sizeof(_impl->roamScanOldBssid), roamOldBssid);
            std::memcpy(_impl->roamScanOldBytes, roamOldBytes, sizeof(_impl->roamScanOldBytes));
            _impl->roamScanHasOldBssid = roamHasOldBssid;
            _impl->roamScanOldRssi     = roamOldRssi;
        } else if (res >= 0) {
            finishRoamScan(res);
        } else {
            esp_wifi_scan_stop();
            WiFi.scanDelete();
            LockGuard lock(_impl->mutex);
            _impl->roamScanInProgress = false;
            _impl->lowRssiSinceMs     = 0;
            _impl->lastRoamAttemptMs  = nowMs ? nowMs : 1UL;
        }
    } else if (doPollRoamScan) {
        const int16_t n = WiFi.scanComplete();
        if (n >= 0) {
            finishRoamScan(n);
        } else if (n == WIFI_SCAN_FAILED || (nowMs - roamScanStartedMs) >= SCAN_TIMEOUT_MS) {
            esp_wifi_scan_stop();
            WiFi.scanDelete();
            LockGuard lock(_impl->mutex);
            _impl->roamScanInProgress = false;
            _impl->lowRssiSinceMs     = 0;
            _impl->lastRoamAttemptMs  = nowMs ? nowMs : 1UL;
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
            MDNS.setInstanceName(mdnsHost);
            MDNS.addService("http", "tcp", 80);
            _impl->mdnsRunning = true;
            Console.printf("[NetManager] mDNS started: http://%s.local\n", mdnsHost);
        }
    }
    if (doSntpRestart && (ntpEnabled || sntpManual)) {
        if (!esp_sntp_enabled()) {
            _impl->configureSntp(sntpManual);
        } else {
            esp_sntp_restart();
        }
    }

    // 5. STA reconnect OUTSIDE mutex (restores bssid_set=false & 802.11k/v unless bssidLock enabled)
    if (doReconnect) {
        if (!Impl::connectStaWithPolicy(reconnCfg, nullptr, 0)) {
            _impl->scheduleReconnectOnFailure("reconnect");
        }
    }

    // 6. Fallback SoftAP & Auto-off AP OUTSIDE mutex
    if (doFallbackAp) {
        _impl->startAp();
        Console.println("[NetManager] STA offline >30s -> fallback SoftAP started");
    }
    if (doAutoOffAp) {
        _impl->stopAp();
    }

    // 7. RSSI / BSSID / channel refresh OUTSIDE mutex, commit under lock
    if (doRssiRefresh) {
        const int8_t  rssi = static_cast<int8_t>(WiFi.RSSI());
        const int32_t ch   = WiFi.channel();
        uint8_t       bBytes[6]   = {0};
        char          bStr[18]    = "";
        bool          hasB        = false;
        if (const uint8_t* b = WiFi.BSSID()) {
            if (isNonZeroMac(b)) {
                std::memcpy(bBytes, b, 6);
                formatMacBytes(b, bStr, sizeof(bStr));
                hasB = true;
            }
        }
        LockGuard lock(_impl->mutex);
        if (_impl->status.staConnected) {
            _impl->status.rssi    = rssi;
            _impl->status.channel = static_cast<uint8_t>(ch > 0 && ch <= 255 ? ch : 0);
            copyStr(_impl->status.bssid, sizeof(_impl->status.bssid), bStr);
            _impl->hasCurrentBssid = hasB;
            if (hasB) {
                std::memcpy(_impl->currentBssidBytes, bBytes, 6);
            } else {
                std::memset(_impl->currentBssidBytes, 0, sizeof(_impl->currentBssidBytes));
            }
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
