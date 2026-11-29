#include "ConfigStore.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace mynova {

namespace {

constexpr const char* NVS_NAMESPACE        = "mynova_v2";
constexpr uint16_t    CONFIG_SCHEMA_VER    = 1;
constexpr uint32_t    ENERGY_BLOB_MAGIC    = 0x4D594E45u;  // "MYNE"
constexpr uint16_t    ENERGY_BLOB_VER      = 1;
constexpr double      ENERGY_SAVE_DELTA    = 0.01;         // kWh
constexpr uint32_t    ENERGY_SAVE_INT_MS   = 10UL * 60UL * 1000UL;  // 10 min
constexpr size_t      MAX_PERSISTED_PERIOD = 16;
constexpr size_t      MAX_PERSISTED_COND   = 16;

struct EnergyBlob {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    double   kwhIn;
    double   kwhOut;
};

struct LockGuard {
    SemaphoreHandle_t m;
    explicit LockGuard(SemaphoreHandle_t mtx) : m(mtx) {
        if (m) xSemaphoreTakeRecursive(m, portMAX_DELAY);
    }
    ~LockGuard() {
        if (m) xSemaphoreGiveRecursive(m);
    }
};

void sanitizeConfig(AppConfig& c) {
    if (c.display.brightness > 100) c.display.brightness = 100;
    if (!std::isfinite(c.display.loadDeltaW) || c.display.loadDeltaW < 1.0f) {
        c.display.loadDeltaW = 15.0f;
    }
    if (c.display.loadDeltaW > 2000.0f) c.display.loadDeltaW = 2000.0f;
    if (c.display.nightStartHour > 23) c.display.nightStartHour = 23;
    if (c.display.nightEndHour > 23) c.display.nightEndHour = 7;

    if (c.wifi.txPowerDbm < 8) c.wifi.txPowerDbm = 8;
    if (c.wifi.txPowerDbm > 20) c.wifi.txPowerDbm = 20;
    if (c.wifi.apSsid[0] == '\0') copyStr(c.wifi.apSsid, sizeof(c.wifi.apSsid), "MYNOVA");
    if (c.wifi.hostname[0] == '\0') copyStr(c.wifi.hostname, sizeof(c.wifi.hostname), "mynova");

    if (c.ntp.server[0] == '\0') copyStr(c.ntp.server, sizeof(c.ntp.server), "pool.ntp.org");
    if (c.ntp.tzOffsetMin < -720 || c.ntp.tzOffsetMin > 840) c.ntp.tzOffsetMin = 480;

    if (c.mqtt.port == 0) c.mqtt.port = 1883;
    if (c.mqtt.topicPrefix[0] == '\0') copyStr(c.mqtt.topicPrefix, sizeof(c.mqtt.topicPrefix), "mynova");
    if (c.mqtt.haDiscoveryPrefix[0] == '\0') {
        copyStr(c.mqtt.haDiscoveryPrefix, sizeof(c.mqtt.haDiscoveryPrefix), "homeassistant");
    }
    if (c.mqtt.publishIntervalSec < 1) c.mqtt.publishIntervalSec = 1;
    if (c.mqtt.publishIntervalSec > 300) c.mqtt.publishIntervalSec = 300;

    if (c.auth.user[0] == '\0') copyStr(c.auth.user, sizeof(c.auth.user), "admin");

    if (c.fanTargetPct > 100) c.fanTargetPct = 100;
}

}  // namespace

ConfigStore::ConfigStore() {
    _mutex = xSemaphoreCreateRecursiveMutex();
    _cfg = defaultConfig();
    _persistedCfg = _cfg;
}

ConfigStore::~ConfigStore() {
    if (_mutex) {
        vSemaphoreDelete(_mutex);
        _mutex = nullptr;
    }
}

AppConfig ConfigStore::defaultConfig() {
    AppConfig c;
    c.display.brightness     = 65;
    c.display.dimSec         = 30;
    c.display.offOnSec       = 180;
    c.display.offStbSec      = 20;
    c.display.screensaver    = true;
    c.display.wakeOnLoad     = true;
    c.display.loadDeltaW     = 15.0f;
    c.display.nightMode      = false;
    c.display.nightStartHour = 23;
    c.display.nightEndHour   = 7;

    c.wifi.staEnabled   = false;
    copyStr(c.wifi.staSsid, sizeof(c.wifi.staSsid), "");
    copyStr(c.wifi.staPass, sizeof(c.wifi.staPass), "");
    c.wifi.useStaticIp  = false;
    copyStr(c.wifi.staticIp, sizeof(c.wifi.staticIp), "");
    copyStr(c.wifi.gateway, sizeof(c.wifi.gateway), "");
    copyStr(c.wifi.subnet, sizeof(c.wifi.subnet), "");
    copyStr(c.wifi.dns, sizeof(c.wifi.dns), "");
    c.wifi.txPowerDbm   = 19;
    c.wifi.apEnabled    = true;
    copyStr(c.wifi.apSsid, sizeof(c.wifi.apSsid), "MYNOVA");
    copyStr(c.wifi.apPass, sizeof(c.wifi.apPass), "MyNova123");
    c.wifi.apAutoOffSec = 300;
    copyStr(c.wifi.hostname, sizeof(c.wifi.hostname), "mynova");

    c.ntp.enabled     = true;
    copyStr(c.ntp.server, sizeof(c.ntp.server), "pool.ntp.org");
    c.ntp.tzOffsetMin = 480;

    c.mqtt.enabled            = false;
    copyStr(c.mqtt.host, sizeof(c.mqtt.host), "");
    c.mqtt.port               = 1883;
    copyStr(c.mqtt.user, sizeof(c.mqtt.user), "");
    copyStr(c.mqtt.pass, sizeof(c.mqtt.pass), "");
    copyStr(c.mqtt.topicPrefix, sizeof(c.mqtt.topicPrefix), "mynova");
    c.mqtt.haDiscovery        = true;
    copyStr(c.mqtt.haDiscoveryPrefix, sizeof(c.mqtt.haDiscoveryPrefix), "homeassistant");
    c.mqtt.publishIntervalSec = 5;

    c.auth.enabled = false;
    copyStr(c.auth.user, sizeof(c.auth.user), "admin");
    copyStr(c.auth.pass, sizeof(c.auth.pass), "mynova");

    c.acAutoOn     = false;
    c.fanTargetPct = 0;
    return c;
}

bool ConfigStore::begin() {
    LockGuard lock(_mutex);
    _cfg = defaultConfig();
    bool ok = loadFromNvsLocked();
    _initialized = true;
    return ok;
}

bool ConfigStore::loadFromNvsLocked() {
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, true)) {
        // First boot before namespace exists: keep defaults and initialize cleanly on first write.
        _persistedCfg = _cfg;
        return true;
    }

    // Always attempt to load persisted energy counters even if cfg_ver has not yet
    // been written (e.g., fresh or factory-reset board where saveEnergy() ran first).
    EnergyBlob blob{};
    if (prefs.getBytesLength("energy_v2") == sizeof(EnergyBlob)) {
        if (prefs.getBytes("energy_v2", &blob, sizeof(blob)) == sizeof(blob) &&
            blob.magic == ENERGY_BLOB_MAGIC && blob.version == ENERGY_BLOB_VER &&
            std::isfinite(blob.kwhIn) && std::isfinite(blob.kwhOut) &&
            blob.kwhIn >= 0.0 && blob.kwhOut >= 0.0) {
            _energy.kwhIn = blob.kwhIn;
            _energy.kwhOut = blob.kwhOut;
            _persistedEnergy = _energy;
        }
    }

    const uint16_t ver = prefs.getUShort("cfg_ver", 0);
    if (ver != CONFIG_SCHEMA_VER) {
        prefs.end();
        _persistedCfg = _cfg;
        return true;
    }

    auto readStr = [&prefs](const char* key, char* dst, size_t dstSize, const char* defVal) {
        String s = prefs.getString(key, defVal);
        copyStr(dst, dstSize, s.c_str());
    };

    // Display
    _cfg.display.brightness     = prefs.getUChar("d_bri", _cfg.display.brightness);
    _cfg.display.dimSec         = prefs.getUShort("d_dim_s", _cfg.display.dimSec);
    _cfg.display.offOnSec       = prefs.getUShort("d_off_on", _cfg.display.offOnSec);
    _cfg.display.offStbSec      = prefs.getUShort("d_off_stb", _cfg.display.offStbSec);
    _cfg.display.screensaver    = prefs.getBool("d_ss", _cfg.display.screensaver);
    _cfg.display.wakeOnLoad     = prefs.getBool("d_w_load", _cfg.display.wakeOnLoad);
    _cfg.display.loadDeltaW     = prefs.getFloat("d_ld_w", _cfg.display.loadDeltaW);
    _cfg.display.nightMode      = prefs.getBool("d_ngt", _cfg.display.nightMode);
    _cfg.display.nightStartHour = prefs.getUChar("d_ngt_s", _cfg.display.nightStartHour);
    _cfg.display.nightEndHour   = prefs.getUChar("d_ngt_e", _cfg.display.nightEndHour);

    // WiFi
    _cfg.wifi.staEnabled   = prefs.getBool("w_sta_en", _cfg.wifi.staEnabled);
    readStr("w_sta_ss", _cfg.wifi.staSsid, sizeof(_cfg.wifi.staSsid), _cfg.wifi.staSsid);
    readStr("w_sta_pw", _cfg.wifi.staPass, sizeof(_cfg.wifi.staPass), _cfg.wifi.staPass);
    _cfg.wifi.useStaticIp  = prefs.getBool("w_st_en", _cfg.wifi.useStaticIp);
    readStr("w_ip", _cfg.wifi.staticIp, sizeof(_cfg.wifi.staticIp), _cfg.wifi.staticIp);
    readStr("w_gw", _cfg.wifi.gateway, sizeof(_cfg.wifi.gateway), _cfg.wifi.gateway);
    readStr("w_sn", _cfg.wifi.subnet, sizeof(_cfg.wifi.subnet), _cfg.wifi.subnet);
    readStr("w_dns", _cfg.wifi.dns, sizeof(_cfg.wifi.dns), _cfg.wifi.dns);
    _cfg.wifi.txPowerDbm   = prefs.getChar("w_txp", _cfg.wifi.txPowerDbm);
    _cfg.wifi.apEnabled    = prefs.getBool("w_ap_en", _cfg.wifi.apEnabled);
    readStr("w_ap_ss", _cfg.wifi.apSsid, sizeof(_cfg.wifi.apSsid), _cfg.wifi.apSsid);
    readStr("w_ap_pw", _cfg.wifi.apPass, sizeof(_cfg.wifi.apPass), _cfg.wifi.apPass);
    _cfg.wifi.apAutoOffSec = prefs.getUShort("w_ap_off", _cfg.wifi.apAutoOffSec);
    readStr("w_host", _cfg.wifi.hostname, sizeof(_cfg.wifi.hostname), _cfg.wifi.hostname);

    // NTP
    _cfg.ntp.enabled     = prefs.getBool("n_en", _cfg.ntp.enabled);
    readStr("n_srv", _cfg.ntp.server, sizeof(_cfg.ntp.server), _cfg.ntp.server);
    _cfg.ntp.tzOffsetMin = prefs.getShort("n_tz", _cfg.ntp.tzOffsetMin);

    // MQTT
    _cfg.mqtt.enabled            = prefs.getBool("m_en", _cfg.mqtt.enabled);
    readStr("m_host", _cfg.mqtt.host, sizeof(_cfg.mqtt.host), _cfg.mqtt.host);
    _cfg.mqtt.port               = prefs.getUShort("m_port", _cfg.mqtt.port);
    readStr("m_user", _cfg.mqtt.user, sizeof(_cfg.mqtt.user), _cfg.mqtt.user);
    readStr("m_pass", _cfg.mqtt.pass, sizeof(_cfg.mqtt.pass), _cfg.mqtt.pass);
    readStr("m_pfx", _cfg.mqtt.topicPrefix, sizeof(_cfg.mqtt.topicPrefix), _cfg.mqtt.topicPrefix);
    _cfg.mqtt.haDiscovery        = prefs.getBool("m_ha", _cfg.mqtt.haDiscovery);
    readStr("m_hapfx", _cfg.mqtt.haDiscoveryPrefix, sizeof(_cfg.mqtt.haDiscoveryPrefix), _cfg.mqtt.haDiscoveryPrefix);
    _cfg.mqtt.publishIntervalSec = prefs.getUShort("m_int", _cfg.mqtt.publishIntervalSec);

    // Auth
    _cfg.auth.enabled = prefs.getBool("a_en", _cfg.auth.enabled);
    readStr("a_user", _cfg.auth.user, sizeof(_cfg.auth.user), _cfg.auth.user);
    readStr("a_pass", _cfg.auth.pass, sizeof(_cfg.auth.pass), _cfg.auth.pass);

    // Power
    _cfg.acAutoOn     = prefs.getBool("p_acon", _cfg.acAutoOn);
    _cfg.fanTargetPct = prefs.getUChar("p_fan", _cfg.fanTargetPct);

    prefs.end();

    sanitizeConfig(_cfg);
    _persistedCfg = _cfg;
    return true;
}

AppConfig ConfigStore::getConfig() const {
    LockGuard lock(_mutex);
    return _cfg;
}

ConfigStore::PmbusRuntimeConfig ConfigStore::getPmbusRuntimeConfig() const {
    LockGuard lock(_mutex);
    PmbusRuntimeConfig rc;
    rc.wakeOnLoad   = _cfg.display.wakeOnLoad;
    rc.loadDeltaW   = _cfg.display.loadDeltaW;
    rc.fanTargetPct = _cfg.fanTargetPct;
    return rc;
}

bool ConfigStore::saveConfig(const AppConfig& newCfg) {
    LockGuard lock(_mutex);
    return saveConfigLocked(newCfg);
}

bool ConfigStore::updateConfig(const std::function<void(AppConfig&)>& mutator, AppConfig* outCfg) {
    LockGuard lock(_mutex);
    AppConfig next = _cfg;
    if (mutator) {
        mutator(next);
    }
    const bool ok = saveConfigLocked(next);
    if (outCfg) {
        *outCfg = _cfg;
    }
    return ok;
}

bool ConfigStore::saveConfigLocked(const AppConfig& newCfg) {
    AppConfig clean = newCfg;
    sanitizeConfig(clean);

    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }

    const bool firstWrite = (prefs.getUShort("cfg_ver", 0) != CONFIG_SCHEMA_VER);

    size_t writes = 0;
    bool allOk = true;

    auto wBool = [&](const char* k, bool cur, bool prev) {
        if (!allOk) return;
        if (firstWrite || cur != prev) {
            if (prefs.putBool(k, cur) != 1) {
                allOk = false;
            } else {
                ++writes;
            }
        }
    };
    auto wU8 = [&](const char* k, uint8_t cur, uint8_t prev) {
        if (!allOk) return;
        if (firstWrite || cur != prev) {
            if (prefs.putUChar(k, cur) != 1) {
                allOk = false;
            } else {
                ++writes;
            }
        }
    };
    auto wI8 = [&](const char* k, int8_t cur, int8_t prev) {
        if (!allOk) return;
        if (firstWrite || cur != prev) {
            if (prefs.putChar(k, cur) != 1) {
                allOk = false;
            } else {
                ++writes;
            }
        }
    };
    auto wU16 = [&](const char* k, uint16_t cur, uint16_t prev) {
        if (!allOk) return;
        if (firstWrite || cur != prev) {
            if (prefs.putUShort(k, cur) != sizeof(uint16_t)) {
                allOk = false;
            } else {
                ++writes;
            }
        }
    };
    auto wI16 = [&](const char* k, int16_t cur, int16_t prev) {
        if (!allOk) return;
        if (firstWrite || cur != prev) {
            if (prefs.putShort(k, cur) != sizeof(int16_t)) {
                allOk = false;
            } else {
                ++writes;
            }
        }
    };
    auto wF32 = [&](const char* k, float cur, float prev) {
        if (!allOk) return;
        if (firstWrite || cur != prev) {
            if (prefs.putFloat(k, cur) != sizeof(float)) {
                allOk = false;
            } else {
                ++writes;
            }
        }
    };
    auto wStr = [&](const char* k, const char* cur, const char* prev) {
        if (!allOk) return;
        if (firstWrite || std::strcmp(cur, prev) != 0) {
            const size_t expectedLen = std::strlen(cur);
            if (expectedLen == 0) {
                // Preferences::putString returns strlen(val)==0 even on success for empty strings.
                prefs.putString(k, "");
                if (!prefs.isKey(k) || prefs.getString(k, "_").length() != 0) {
                    allOk = false;
                } else {
                    ++writes;
                }
            } else {
                if (prefs.putString(k, cur) != expectedLen) {
                    allOk = false;
                } else {
                    ++writes;
                }
            }
        }
    };

    const AppConfig& p = _persistedCfg;

    // Display
    wU8("d_bri", clean.display.brightness, p.display.brightness);
    wU16("d_dim_s", clean.display.dimSec, p.display.dimSec);
    wU16("d_off_on", clean.display.offOnSec, p.display.offOnSec);
    wU16("d_off_stb", clean.display.offStbSec, p.display.offStbSec);
    wBool("d_ss", clean.display.screensaver, p.display.screensaver);
    wBool("d_w_load", clean.display.wakeOnLoad, p.display.wakeOnLoad);
    wF32("d_ld_w", clean.display.loadDeltaW, p.display.loadDeltaW);
    wBool("d_ngt", clean.display.nightMode, p.display.nightMode);
    wU8("d_ngt_s", clean.display.nightStartHour, p.display.nightStartHour);
    wU8("d_ngt_e", clean.display.nightEndHour, p.display.nightEndHour);

    // WiFi
    wBool("w_sta_en", clean.wifi.staEnabled, p.wifi.staEnabled);
    wStr("w_sta_ss", clean.wifi.staSsid, p.wifi.staSsid);
    wStr("w_sta_pw", clean.wifi.staPass, p.wifi.staPass);
    wBool("w_st_en", clean.wifi.useStaticIp, p.wifi.useStaticIp);
    wStr("w_ip", clean.wifi.staticIp, p.wifi.staticIp);
    wStr("w_gw", clean.wifi.gateway, p.wifi.gateway);
    wStr("w_sn", clean.wifi.subnet, p.wifi.subnet);
    wStr("w_dns", clean.wifi.dns, p.wifi.dns);
    wI8("w_txp", clean.wifi.txPowerDbm, p.wifi.txPowerDbm);
    wBool("w_ap_en", clean.wifi.apEnabled, p.wifi.apEnabled);
    wStr("w_ap_ss", clean.wifi.apSsid, p.wifi.apSsid);
    wStr("w_ap_pw", clean.wifi.apPass, p.wifi.apPass);
    wU16("w_ap_off", clean.wifi.apAutoOffSec, p.wifi.apAutoOffSec);
    wStr("w_host", clean.wifi.hostname, p.wifi.hostname);

    // NTP
    wBool("n_en", clean.ntp.enabled, p.ntp.enabled);
    wStr("n_srv", clean.ntp.server, p.ntp.server);
    wI16("n_tz", clean.ntp.tzOffsetMin, p.ntp.tzOffsetMin);

    // MQTT
    wBool("m_en", clean.mqtt.enabled, p.mqtt.enabled);
    wStr("m_host", clean.mqtt.host, p.mqtt.host);
    wU16("m_port", clean.mqtt.port, p.mqtt.port);
    wStr("m_user", clean.mqtt.user, p.mqtt.user);
    wStr("m_pass", clean.mqtt.pass, p.mqtt.pass);
    wStr("m_pfx", clean.mqtt.topicPrefix, p.mqtt.topicPrefix);
    wBool("m_ha", clean.mqtt.haDiscovery, p.mqtt.haDiscovery);
    wStr("m_hapfx", clean.mqtt.haDiscoveryPrefix, p.mqtt.haDiscoveryPrefix);
    wU16("m_int", clean.mqtt.publishIntervalSec, p.mqtt.publishIntervalSec);

    // Auth
    wBool("a_en", clean.auth.enabled, p.auth.enabled);
    wStr("a_user", clean.auth.user, p.auth.user);
    wStr("a_pass", clean.auth.pass, p.auth.pass);

    // Power
    wBool("p_acon", clean.acAutoOn, p.acAutoOn);
    wU8("p_fan", clean.fanTargetPct, p.fanTargetPct);

    // Write schema version LAST so a power loss mid-first-write never commits partial NVS state.
    if (allOk && firstWrite) {
        if (prefs.putUShort("cfg_ver", CONFIG_SCHEMA_VER) != sizeof(uint16_t)) {
            allOk = false;
        } else {
            ++writes;
        }
    }

    prefs.end();

    if (!allOk) {
        Serial.println("[ConfigStore] NVS write failed; keeping previous persisted state");
        return false;
    }

    _cfg = clean;
    _persistedCfg = clean;

    if (writes > 0) {
        Serial.printf("[ConfigStore] Saved %u changed NVS key(s)\n", static_cast<unsigned>(writes));
    }
    return true;
}

bool ConfigStore::loadTasks(std::vector<PeriodTask>& periodOut,
                            std::vector<CondTask>& condOut) const {
    LockGuard lock(_mutex);
    periodOut.clear();
    condOut.clear();

    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, true)) {
        return true;
    }

    String raw = prefs.getString("tasks_v2", "");
    prefs.end();

    if (raw.isEmpty()) {
        return true;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, raw);
    if (err || doc["v"].as<int>() != 1) {
        Serial.printf("[ConfigStore] Invalid tasks_v2 blob: %s\n", err.c_str());
        return false;
    }

    JsonArray pArr = doc["p"].as<JsonArray>();
    for (JsonObject obj : pArr) {
        if (periodOut.size() >= MAX_PERSISTED_PERIOD) break;
        PeriodTask t;
        t.id          = obj["id"] | 0u;
        t.type        = static_cast<TimeTaskType>(obj["t"] | 0);
        t.startHour   = obj["sh"] | 0;
        t.startMinute = obj["sm"] | 0;
        t.endHour     = obj["eh"] | 0;
        t.endMinute   = obj["em"] | 0;
        t.repeatType  = static_cast<RepeatType>(obj["r"] | 1);
        t.weekDays    = obj["w"] | WDAY_ALL;
        t.enabled     = obj["e"] | true;
        t.started     = false;
        if (t.startHour < 24 && t.startMinute < 60 && t.endHour < 24 && t.endMinute < 60) {
            if (t.repeatType == RepeatType::WEEKLY && (t.weekDays & 0x7F) == 0) {
                t.enabled = false;  // Guard against invalid empty weekday mask
            }
            periodOut.push_back(t);
        }
    }

    JsonArray cArr = doc["c"].as<JsonArray>();
    for (JsonObject obj : cArr) {
        if (condOut.size() >= MAX_PERSISTED_COND) break;
        CondTask t;
        t.id            = obj["id"] | 0u;
        t.source        = static_cast<CondSource>(obj["s"] | 1);
        t.metric        = static_cast<CondMetric>(obj["m"] | 1);
        t.compare       = static_cast<CompareOp>(obj["op"] | 1);
        t.threshold     = obj["v"] | 10.0f;
        t.durationMin   = obj["d"] | 5;
        t.enabled       = obj["e"] | true;
        t.activeSinceMs = 0;
        if (std::isfinite(t.threshold) && t.durationMin > 0) {
            condOut.push_back(t);
        }
    }

    return true;
}

bool ConfigStore::saveTasks(const std::vector<PeriodTask>& periodTasks,
                            const std::vector<CondTask>& condTasks) {
    LockGuard lock(_mutex);

    JsonDocument doc;
    doc["v"] = 1;

    JsonArray pArr = doc["p"].to<JsonArray>();
    for (const auto& t : periodTasks) {
        JsonObject obj = pArr.add<JsonObject>();
        obj["id"] = t.id;
        obj["t"]  = static_cast<uint8_t>(t.type);
        obj["sh"] = t.startHour;
        obj["sm"] = t.startMinute;
        obj["eh"] = t.endHour;
        obj["em"] = t.endMinute;
        obj["r"]  = static_cast<uint8_t>(t.repeatType);
        obj["w"]  = t.weekDays;
        obj["e"]  = t.enabled;
    }

    JsonArray cArr = doc["c"].to<JsonArray>();
    for (const auto& t : condTasks) {
        JsonObject obj = cArr.add<JsonObject>();
        obj["id"] = t.id;
        obj["s"]  = static_cast<uint8_t>(t.source);
        obj["m"]  = static_cast<uint8_t>(t.metric);
        obj["op"] = static_cast<uint8_t>(t.compare);
        obj["v"]  = t.threshold;
        obj["d"]  = t.durationMin;
        obj["e"]  = t.enabled;
    }

    String serialized;
    serializeJson(doc, serialized);

    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }
    String existing = prefs.getString("tasks_v2", "");
    bool ok = true;
    if (existing != serialized) {
        const size_t written = prefs.putString("tasks_v2", serialized);
        if (written != serialized.length()) {
            Serial.printf("[ConfigStore] Failed to persist tasks_v2 (%u/%u bytes)\n",
                          static_cast<unsigned>(written),
                          static_cast<unsigned>(serialized.length()));
            ok = false;
        }
    }
    prefs.end();
    return ok;
}

EnergyStats ConfigStore::getEnergy() const {
    LockGuard lock(_mutex);
    return _energy;
}

bool ConfigStore::saveEnergy(double kwhIn, double kwhOut, bool force) {
    LockGuard lock(_mutex);
    if (!std::isfinite(kwhIn) || kwhIn < 0.0) kwhIn = 0.0;
    if (!std::isfinite(kwhOut) || kwhOut < 0.0) kwhOut = 0.0;

    _energy.kwhIn = kwhIn;
    _energy.kwhOut = kwhOut;

    const uint32_t nowMs = millis();
    const double deltaIn = std::fabs(_energy.kwhIn - _persistedEnergy.kwhIn);
    const double deltaOut = std::fabs(_energy.kwhOut - _persistedEnergy.kwhOut);
    const bool deltaReady = (deltaIn >= ENERGY_SAVE_DELTA) || (deltaOut >= ENERGY_SAVE_DELTA);
    const bool timeReady = (nowMs - _lastEnergySaveMs) >= ENERGY_SAVE_INT_MS;

    if (!force && !(deltaReady && timeReady)) {
        return true;
    }
    if (force && _energy.kwhIn == _persistedEnergy.kwhIn && _energy.kwhOut == _persistedEnergy.kwhOut) {
        return true;
    }

    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }

    EnergyBlob blob{};
    blob.magic = ENERGY_BLOB_MAGIC;
    blob.version = ENERGY_BLOB_VER;
    blob.reserved = 0;
    blob.kwhIn = _energy.kwhIn;
    blob.kwhOut = _energy.kwhOut;

    const size_t written = prefs.putBytes("energy_v2", &blob, sizeof(blob));
    prefs.end();

    if (written == sizeof(blob)) {
        _persistedEnergy = _energy;
        _lastEnergySaveMs = nowMs;
        return true;
    }
    return false;
}

bool ConfigStore::factoryReset() {
    LockGuard lock(_mutex);
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }
    const bool ok = prefs.clear();
    prefs.end();

    _cfg = defaultConfig();
    _persistedCfg = _cfg;
    _energy = EnergyStats{};
    _persistedEnergy = EnergyStats{};
    _lastEnergySaveMs = millis();
    return ok;
}

}  // namespace mynova
