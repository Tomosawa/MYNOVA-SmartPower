#include "ConfigStore.h"
#include "LogBuffer.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <esp_mac.h>

namespace mynova {

namespace {

constexpr const char* NVS_NAMESPACE         = "mynova_v2";
constexpr uint16_t    CONFIG_SCHEMA_VER     = 2;  // Keep v2 for full OTA rollback compatibility with v2.1/v2.2.0
constexpr uint16_t    MAX_COMPAT_SCHEMA_VER = 3;  // Also accept transitional cfg_ver=3 cleanly and normalize to 2
constexpr uint32_t    ENERGY_BLOB_MAGIC    = 0x4D594E45u;  // "MYNE"
constexpr uint16_t    ENERGY_BLOB_VER      = 1;
constexpr uint32_t    EXT_CFG_BLOB_MAGIC   = 0x4D594558u;  // "MYEX"
constexpr uint16_t    EXT_CFG_BLOB_VER     = 1;
constexpr uint32_t    LAST_EVT_BLOB_MAGIC  = 0x4D594556u;  // "MYEV"
constexpr uint16_t    LAST_EVT_BLOB_VER    = 1;
constexpr uint32_t    LATCH_BLOB_MAGIC     = 0x4D594C54u;  // "MYLT"
constexpr uint16_t    LATCH_BLOB_VER       = 1;
constexpr uint32_t    TASKS_BLOB_MAGIC     = 0x4D59544Bu;  // "MYTK"
constexpr uint16_t    TASKS_BLOB_VER       = 1;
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

// Compact, explicitly-laid-out binary blob for all v2.1 extended configuration fields.
// Packs Mesh WiFi, SafetyConfig, ArmCutoffConfig, FanControlConfig, and electricityPrice
// into a single NVS key ("v21_ext_cfg") to stay well within the 20 KB NVS partition.
struct ExtConfigBlobV21 {
    uint32_t magic;
    uint16_t version;
    uint16_t blobSize;

    // Mesh WiFi
    uint8_t  roamEnabled;
    int8_t   roamThresholdDbm;
    uint8_t  roamHysteresisDb;
    uint8_t  bssidLock;
    uint16_t roamCooldownSec;
    uint16_t meshReserved;
    char     lockedBssid[18];
    uint8_t  meshPad[2];

    // SafetyConfig
    uint8_t  safetyEnabled;
    uint8_t  fanStallCutoff;
    uint8_t  blankingSec;
    uint8_t  latchEnabled;
    float    ocpA;
    float    oppW;
    float    otpC;
    float    uvpVinV;

    // ArmCutoffConfig
    uint8_t  armEnabled;
    uint8_t  armPad;
    uint16_t armHoldMin;
    float    armW;
    float    cutoffW;

    // FanControlConfig
    uint8_t  fanMode;
    uint8_t  fanManualPct;
    uint8_t  fanKeepAliveSec;
    uint8_t  fanCurveT[3];
    uint8_t  fanCurveP[3];
    uint8_t  fanPad;
    uint16_t ratedPowerOverrideW;

    // Electricity Price
    float    electricityPrice;
};

struct LastEventBlob {
    uint32_t      magic;
    uint16_t      version;
    uint16_t      blobSize;
    EventLogEntry entry;
};

struct SafetyLatchBlob {
    uint32_t magic;
    uint16_t version;
    uint16_t blobSize;
    uint8_t  latched;
    uint8_t  reserved[3];
    char     reason[48];
};

struct TasksBlobHeader {
    uint32_t magic;
    uint16_t version;
    uint8_t  periodCount;
    uint8_t  condCount;
};

struct PackedPeriodTask {
    uint32_t id;
    uint8_t  type;
    uint8_t  startHour;
    uint8_t  startMinute;
    uint8_t  endHour;
    uint8_t  endMinute;
    uint8_t  repeatType;
    uint8_t  weekDays;
    uint8_t  flags;  // bit 0 = enabled, bit 1 = started (ONCE PERIOD)
};

struct PackedCondTask {
    uint32_t id;
    float    threshold;
    uint16_t durationMin;
    uint8_t  source;
    uint8_t  metric;
    uint8_t  compare;
    uint8_t  enabled;
    uint8_t  reserved[2];
};

static_assert(sizeof(TasksBlobHeader) == 8, "Unexpected TasksBlobHeader size");
static_assert(sizeof(PackedPeriodTask) == 12, "Unexpected PackedPeriodTask size");
static_assert(sizeof(PackedCondTask) == 16, "Unexpected PackedCondTask size");

constexpr size_t MAX_TASKS_BLOB_BYTES =
    sizeof(TasksBlobHeader) +
    MAX_PERSISTED_PERIOD * sizeof(PackedPeriodTask) +
    MAX_PERSISTED_COND * sizeof(PackedCondTask);

struct LockGuard {
    SemaphoreHandle_t m;
    explicit LockGuard(SemaphoreHandle_t mtx) : m(mtx) {
        if (m) xSemaphoreTakeRecursive(m, portMAX_DELAY);
    }
    ~LockGuard() {
        if (m) xSemaphoreGiveRecursive(m);
    }
};

bool normalizeMacStr(char* macBuf, size_t bufSize) {
    if (!macBuf || bufSize < 18) return false;
    if (macBuf[0] == '\0') return false;

    if (std::strlen(macBuf) != 17) {
        macBuf[0] = '\0';
        return false;
    }
    char out[18] = {0};
    for (size_t i = 0; i < 17; ++i) {
        const char ch = macBuf[i];
        if ((i % 3) == 2) {
            if (ch != ':' && ch != '-') {
                macBuf[0] = '\0';
                return false;
            }
            out[i] = ':';
        } else {
            if (!std::isxdigit(static_cast<unsigned char>(ch))) {
                macBuf[0] = '\0';
                return false;
            }
            out[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        }
    }
    out[17] = '\0';
    std::memcpy(macBuf, out, 18);
    return true;
}

void sanitizeConfig(AppConfig& c) {
    // Display
    if (c.display.brightness > 100) c.display.brightness = 100;
    if (!std::isfinite(c.display.loadDeltaW) || c.display.loadDeltaW < 1.0f) {
        c.display.loadDeltaW = 15.0f;
    }
    if (c.display.loadDeltaW > 2000.0f) c.display.loadDeltaW = 2000.0f;
    if (c.display.nightStartHour > 23) c.display.nightStartHour = 23;
    if (c.display.nightEndHour > 23) c.display.nightEndHour = 7;
    if (static_cast<uint8_t>(c.display.lang) > static_cast<uint8_t>(DisplayLang::EN)) {
        c.display.lang = DisplayLang::ZH;
    }

    // WiFi + Mesh
    if (c.wifi.txPowerDbm < 8) c.wifi.txPowerDbm = 8;
    if (c.wifi.txPowerDbm > 20) c.wifi.txPowerDbm = 20;
    if (c.wifi.apSsid[0] == '\0') {
        ConfigStore::defaultApSsid(c.wifi.apSsid, sizeof(c.wifi.apSsid));
    }
    ConfigStore::sanitizeHostname(c.wifi.hostname, sizeof(c.wifi.hostname));
    if (c.wifi.roamThresholdDbm < -90) c.wifi.roamThresholdDbm = -90;
    if (c.wifi.roamThresholdDbm > -50) c.wifi.roamThresholdDbm = -50;
    if (c.wifi.roamHysteresisDb < 3) c.wifi.roamHysteresisDb = 3;
    if (c.wifi.roamHysteresisDb > 25) c.wifi.roamHysteresisDb = 25;
    if (c.wifi.roamCooldownSec < 30) c.wifi.roamCooldownSec = 30;
    if (c.wifi.roamCooldownSec > 3600) c.wifi.roamCooldownSec = 3600;
    if (!normalizeMacStr(c.wifi.lockedBssid, sizeof(c.wifi.lockedBssid))) {
        c.wifi.bssidLock = false;
    }

    // NTP
    if (c.ntp.server[0] == '\0') copyStr(c.ntp.server, sizeof(c.ntp.server), "pool.ntp.org");
    if (c.ntp.tzOffsetMin < -720 || c.ntp.tzOffsetMin > 840) c.ntp.tzOffsetMin = 480;

    // MQTT
    if (c.mqtt.port == 0) c.mqtt.port = 1883;
    if (c.mqtt.topicPrefix[0] == '\0') copyStr(c.mqtt.topicPrefix, sizeof(c.mqtt.topicPrefix), "mynova");
    if (c.mqtt.haDiscoveryPrefix[0] == '\0') {
        copyStr(c.mqtt.haDiscoveryPrefix, sizeof(c.mqtt.haDiscoveryPrefix), "homeassistant");
    }
    if (c.mqtt.publishIntervalSec < 1) c.mqtt.publishIntervalSec = 1;
    if (c.mqtt.publishIntervalSec > 300) c.mqtt.publishIntervalSec = 300;

    // Auth
    if (c.auth.user[0] == '\0') copyStr(c.auth.user, sizeof(c.auth.user), "admin");

    // Safety
    if (!std::isfinite(c.safety.ocpA) || c.safety.ocpA <= 0.0f) {
        c.safety.ocpA = 0.0f;
    } else {
        c.safety.ocpA = std::min(200.0f, std::max(1.0f, c.safety.ocpA));
    }
    if (!std::isfinite(c.safety.oppW) || c.safety.oppW <= 0.0f) {
        c.safety.oppW = 0.0f;
    } else {
        c.safety.oppW = std::min(3000.0f, std::max(10.0f, c.safety.oppW));
    }
    if (!std::isfinite(c.safety.otpC) || c.safety.otpC <= 0.0f) {
        c.safety.otpC = 0.0f;
    } else {
        c.safety.otpC = std::min(110.0f, std::max(40.0f, c.safety.otpC));
    }
    if (!std::isfinite(c.safety.uvpVinV) || c.safety.uvpVinV <= 0.0f) {
        c.safety.uvpVinV = 0.0f;
    } else {
        c.safety.uvpVinV = std::min(220.0f, std::max(80.0f, c.safety.uvpVinV));
    }
    if (c.safety.blankingSec < 1) c.safety.blankingSec = 1;
    if (c.safety.blankingSec > 15) c.safety.blankingSec = 15;

    // Arm-then-Cutoff
    if (!std::isfinite(c.armCutoff.armW)) c.armCutoff.armW = 40.0f;
    c.armCutoff.armW = std::min(2000.0f, std::max(5.0f, c.armCutoff.armW));
    if (!std::isfinite(c.armCutoff.cutoffW)) c.armCutoff.cutoffW = 15.0f;
    c.armCutoff.cutoffW = std::min(1000.0f, std::max(1.0f, c.armCutoff.cutoffW));
    if (c.armCutoff.cutoffW >= c.armCutoff.armW) {
        c.armCutoff.cutoffW = std::max(1.0f, c.armCutoff.armW - 1.0f);
    }
    if (c.armCutoff.holdMin < 1) c.armCutoff.holdMin = 1;
    if (c.armCutoff.holdMin > 1440) c.armCutoff.holdMin = 1440;

    // Fan Control & Rated Power Override
    if (static_cast<uint8_t>(c.fan.mode) > static_cast<uint8_t>(FanMode::CURVE)) {
        c.fan.mode = FanMode::AUTO;
    }
    if (c.fan.manualPct > 100) c.fan.manualPct = 100;
    if (c.fanTargetPct > 100) c.fanTargetPct = 100;
    if (c.fan.keepAliveSec != 0) {
        if (c.fan.keepAliveSec < 2) c.fan.keepAliveSec = 2;
        if (c.fan.keepAliveSec > 30) c.fan.keepAliveSec = 30;
    }
    // Enforce curveT ascending within [20..95]
    if (c.fan.curveT[0] < 20) c.fan.curveT[0] = 20;
    if (c.fan.curveT[0] > 93) c.fan.curveT[0] = 93;
    if (c.fan.curveT[1] <= c.fan.curveT[0]) c.fan.curveT[1] = static_cast<uint8_t>(c.fan.curveT[0] + 1);
    if (c.fan.curveT[1] > 94) c.fan.curveT[1] = 94;
    if (c.fan.curveT[2] <= c.fan.curveT[1]) c.fan.curveT[2] = static_cast<uint8_t>(c.fan.curveT[1] + 1);
    if (c.fan.curveT[2] > 95) c.fan.curveT[2] = 95;
    for (int i = 0; i < 3; ++i) {
        if (c.fan.curveP[i] > 100) c.fan.curveP[i] = 100;
    }
    if (c.fan.ratedPowerOverrideW != 0) {
        if (c.fan.ratedPowerOverrideW < 100) c.fan.ratedPowerOverrideW = 100;
        if (c.fan.ratedPowerOverrideW > 5000) c.fan.ratedPowerOverrideW = 5000;
    }

    // Electricity Price
    if (!std::isfinite(c.electricityPrice) || c.electricityPrice < 0.0f) {
        c.electricityPrice = 0.60f;
    }
    if (c.electricityPrice > 100.0f) c.electricityPrice = 100.0f;
}

void packExtBlob(const AppConfig& c, ExtConfigBlobV21& b) {
    std::memset(&b, 0, sizeof(b));
    b.magic               = EXT_CFG_BLOB_MAGIC;
    b.version             = EXT_CFG_BLOB_VER;
    b.blobSize            = static_cast<uint16_t>(sizeof(ExtConfigBlobV21));

    b.roamEnabled         = c.wifi.roamEnabled ? 1 : 0;
    b.roamThresholdDbm    = c.wifi.roamThresholdDbm;
    b.roamHysteresisDb    = c.wifi.roamHysteresisDb;
    b.bssidLock           = c.wifi.bssidLock ? 1 : 0;
    b.roamCooldownSec     = c.wifi.roamCooldownSec;
    copyStr(b.lockedBssid, sizeof(b.lockedBssid), c.wifi.lockedBssid);

    b.safetyEnabled       = c.safety.enabled ? 1 : 0;
    b.fanStallCutoff      = c.safety.fanStallCutoff ? 1 : 0;
    b.blankingSec         = c.safety.blankingSec;
    b.latchEnabled        = c.safety.latchEnabled ? 1 : 0;
    b.ocpA                = c.safety.ocpA;
    b.oppW                = c.safety.oppW;
    b.otpC                = c.safety.otpC;
    b.uvpVinV             = c.safety.uvpVinV;

    b.armEnabled          = c.armCutoff.enabled ? 1 : 0;
    b.armHoldMin          = c.armCutoff.holdMin;
    b.armW                = c.armCutoff.armW;
    b.cutoffW             = c.armCutoff.cutoffW;

    b.fanMode             = static_cast<uint8_t>(c.fan.mode);
    b.fanManualPct        = c.fan.manualPct;
    b.fanKeepAliveSec     = c.fan.keepAliveSec;
    for (int i = 0; i < 3; ++i) {
        b.fanCurveT[i] = c.fan.curveT[i];
        b.fanCurveP[i] = c.fan.curveP[i];
    }
    b.ratedPowerOverrideW = c.fan.ratedPowerOverrideW;

    b.electricityPrice    = c.electricityPrice;
}

void unpackExtBlob(const ExtConfigBlobV21& b, AppConfig& c) {
    c.wifi.roamEnabled      = (b.roamEnabled != 0);
    c.wifi.roamThresholdDbm = b.roamThresholdDbm;
    c.wifi.roamHysteresisDb = b.roamHysteresisDb;
    c.wifi.bssidLock        = (b.bssidLock != 0);
    c.wifi.roamCooldownSec  = b.roamCooldownSec;
    copyStr(c.wifi.lockedBssid, sizeof(c.wifi.lockedBssid), b.lockedBssid);

    c.safety.enabled        = (b.safetyEnabled != 0);
    c.safety.fanStallCutoff = (b.fanStallCutoff != 0);
    c.safety.blankingSec    = b.blankingSec;
    c.safety.latchEnabled   = (b.latchEnabled != 0);
    c.safety.ocpA           = b.ocpA;
    c.safety.oppW           = b.oppW;
    c.safety.otpC           = b.otpC;
    c.safety.uvpVinV        = b.uvpVinV;

    c.armCutoff.enabled     = (b.armEnabled != 0);
    c.armCutoff.holdMin     = b.armHoldMin;
    c.armCutoff.armW        = b.armW;
    c.armCutoff.cutoffW     = b.cutoffW;

    c.fan.mode              = static_cast<FanMode>(b.fanMode);
    c.fan.manualPct         = b.fanManualPct;
    c.fan.keepAliveSec      = b.fanKeepAliveSec;
    for (int i = 0; i < 3; ++i) {
        c.fan.curveT[i] = b.fanCurveT[i];
        c.fan.curveP[i] = b.fanCurveP[i];
    }
    c.fan.ratedPowerOverrideW = b.ratedPowerOverrideW;
    c.fanTargetPct            = c.fan.manualPct;

    c.electricityPrice      = b.electricityPrice;
}

bool extConfigChanged(const AppConfig& a, const AppConfig& b) {
    return a.wifi.roamEnabled != b.wifi.roamEnabled ||
           a.wifi.roamThresholdDbm != b.wifi.roamThresholdDbm ||
           a.wifi.roamHysteresisDb != b.wifi.roamHysteresisDb ||
           a.wifi.roamCooldownSec != b.wifi.roamCooldownSec ||
           a.wifi.bssidLock != b.wifi.bssidLock ||
           std::strcmp(a.wifi.lockedBssid, b.wifi.lockedBssid) != 0 ||
           a.safety != b.safety ||
           a.armCutoff != b.armCutoff ||
           a.fan != b.fan ||
           a.electricityPrice != b.electricityPrice;
}

}  // namespace

ConfigStore::ConfigStore() {
    _mutex = xSemaphoreCreateRecursiveMutex();
    // Leave _cfg at plain POD defaults until begin() so eFuse MAC reads occur after startup.
    _persistedCfg = _cfg;
}

ConfigStore::~ConfigStore() {
    if (_mutex) {
        vSemaphoreDelete(_mutex);
        _mutex = nullptr;
    }
}

namespace {

bool readCachedFactoryMac(uint8_t out[6]) {
    static portMUX_TYPE s_macMux = portMUX_INITIALIZER_UNLOCKED;
    static bool         s_valid  = false;
    static uint8_t      s_mac[6] = {0};

    portENTER_CRITICAL(&s_macMux);
    if (s_valid) {
        std::memcpy(out, s_mac, 6);
        portEXIT_CRITICAL(&s_macMux);
        return true;
    }
    portEXIT_CRITICAL(&s_macMux);

    uint8_t tmp[6] = {0};
    if (esp_read_mac(tmp, ESP_MAC_WIFI_STA) != ESP_OK ||
        (tmp[0] | tmp[1] | tmp[2] | tmp[3] | tmp[4] | tmp[5]) == 0) {
        return false;
    }

    portENTER_CRITICAL(&s_macMux);
    std::memcpy(s_mac, tmp, 6);
    s_valid = true;
    portEXIT_CRITICAL(&s_macMux);
    std::memcpy(out, tmp, 6);
    return true;
}

}  // namespace

void ConfigStore::getHardwareMac(char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    uint8_t mac[6] = {0};
    if (!readCachedFactoryMac(mac)) {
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

void ConfigStore::getShortSn(char* out, size_t outSize, bool uppercase) {
    if (!out || outSize == 0) return;
    uint8_t mac[6] = {0};
    if (!readCachedFactoryMac(mac)) {
        copyStr(out, outSize, uppercase ? "S3" : "s3");
        return;
    }
    std::snprintf(out, outSize, uppercase ? "%02X%02X%02X" : "%02x%02x%02x",
                  static_cast<unsigned>(mac[3]),
                  static_cast<unsigned>(mac[4]),
                  static_cast<unsigned>(mac[5]));
}

void ConfigStore::defaultHostname(char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    char sn[12] = "";
    getShortSn(sn, sizeof(sn), false);
    std::snprintf(out, outSize, "mynova-%s", sn);
}

void ConfigStore::defaultApSsid(char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    char sn[12] = "";
    getShortSn(sn, sizeof(sn), true);
    std::snprintf(out, outSize, "MYNOVA-%s", sn);
}

void ConfigStore::sanitizeHostname(char* buf, size_t bufSize) {
    if (!buf || bufSize == 0) return;
    // Cap to 31 chars to match Arduino Core 3.x NetworkManager::default_hostname[32]
    char tmp[32] = "";
    const size_t maxOut = std::min<size_t>(bufSize - 1, sizeof(tmp) - 1);
    size_t j = 0;
    for (size_t i = 0; buf[i] != '\0' && j < maxOut; ++i) {
        const unsigned char uc = static_cast<unsigned char>(buf[i]);
        char ch = static_cast<char>(std::tolower(uc));
        if (ch == '_') ch = '-';
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-') {
            if (ch == '-' && (j == 0 || tmp[j - 1] == '-')) continue;
            tmp[j++] = ch;
        }
    }
    while (j > 0 && tmp[j - 1] == '-') {
        --j;
    }
    tmp[j] = '\0';
    if (j == 0) {
        defaultHostname(buf, bufSize);
    } else {
        copyStr(buf, bufSize, tmp);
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
    c.display.lang           = DisplayLang::ZH;

    c.wifi.staEnabled       = false;
    copyStr(c.wifi.staSsid, sizeof(c.wifi.staSsid), "");
    copyStr(c.wifi.staPass, sizeof(c.wifi.staPass), "");
    c.wifi.useStaticIp      = false;
    copyStr(c.wifi.staticIp, sizeof(c.wifi.staticIp), "");
    copyStr(c.wifi.gateway, sizeof(c.wifi.gateway), "");
    copyStr(c.wifi.subnet, sizeof(c.wifi.subnet), "");
    copyStr(c.wifi.dns, sizeof(c.wifi.dns), "");
    c.wifi.txPowerDbm       = 19;
    c.wifi.apEnabled        = true;
    defaultApSsid(c.wifi.apSsid, sizeof(c.wifi.apSsid));
    copyStr(c.wifi.apPass, sizeof(c.wifi.apPass), "MyNova123");
    c.wifi.apAutoOffSec     = 300;
    defaultHostname(c.wifi.hostname, sizeof(c.wifi.hostname));
    c.wifi.roamEnabled      = true;
    c.wifi.roamThresholdDbm = -75;
    c.wifi.roamHysteresisDb = 8;
    c.wifi.roamCooldownSec  = 180;
    c.wifi.bssidLock        = false;
    copyStr(c.wifi.lockedBssid, sizeof(c.wifi.lockedBssid), "");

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

    c.safety.enabled        = true;
    c.safety.ocpA           = 0.0f;
    c.safety.oppW           = 0.0f;
    c.safety.otpC           = 75.0f;
    c.safety.uvpVinV        = 0.0f;
    c.safety.fanStallCutoff = true;
    c.safety.blankingSec    = 4;
    c.safety.latchEnabled   = true;

    c.armCutoff.enabled = false;
    c.armCutoff.armW    = 40.0f;
    c.armCutoff.cutoffW = 15.0f;
    c.armCutoff.holdMin = 5;

    c.fan.mode                = FanMode::AUTO;
    c.fan.manualPct           = 0;
    c.fan.keepAliveSec        = 4;
    c.fan.curveT[0]           = 35;
    c.fan.curveT[1]           = 50;
    c.fan.curveT[2]           = 65;
    c.fan.curveP[0]           = 30;
    c.fan.curveP[1]           = 60;
    c.fan.curveP[2]           = 90;
    c.fan.ratedPowerOverrideW = 0;

    c.electricityPrice = 0.60f;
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
    if (ver == 0 || ver > MAX_COMPAT_SCHEMA_VER) {
        prefs.end();
        _persistedCfg = _cfg;
        return true;
    }

    const bool idMigrated = prefs.getBool("id_mig", false);

    auto readStr = [&prefs](const char* key, char* dst, size_t dstSize, const char* defVal) {
        String s = prefs.getString(key, defVal);
        copyStr(dst, dstSize, s.c_str());
    };

    // Display (v1 & v2)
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
    _cfg.display.lang           = static_cast<DisplayLang>(prefs.getUChar("d_lang", static_cast<uint8_t>(_cfg.display.lang)));

    // WiFi (v1 & v2)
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

    // NTP (v1 & v2)
    _cfg.ntp.enabled     = prefs.getBool("n_en", _cfg.ntp.enabled);
    readStr("n_srv", _cfg.ntp.server, sizeof(_cfg.ntp.server), _cfg.ntp.server);
    _cfg.ntp.tzOffsetMin = prefs.getShort("n_tz", _cfg.ntp.tzOffsetMin);

    // MQTT (v1 & v2)
    _cfg.mqtt.enabled            = prefs.getBool("m_en", _cfg.mqtt.enabled);
    readStr("m_host", _cfg.mqtt.host, sizeof(_cfg.mqtt.host), _cfg.mqtt.host);
    _cfg.mqtt.port               = prefs.getUShort("m_port", _cfg.mqtt.port);
    readStr("m_user", _cfg.mqtt.user, sizeof(_cfg.mqtt.user), _cfg.mqtt.user);
    readStr("m_pass", _cfg.mqtt.pass, sizeof(_cfg.mqtt.pass), _cfg.mqtt.pass);
    readStr("m_pfx", _cfg.mqtt.topicPrefix, sizeof(_cfg.mqtt.topicPrefix), _cfg.mqtt.topicPrefix);
    _cfg.mqtt.haDiscovery        = prefs.getBool("m_ha", _cfg.mqtt.haDiscovery);
    readStr("m_hapfx", _cfg.mqtt.haDiscoveryPrefix, sizeof(_cfg.mqtt.haDiscoveryPrefix), _cfg.mqtt.haDiscoveryPrefix);
    _cfg.mqtt.publishIntervalSec = prefs.getUShort("m_int", _cfg.mqtt.publishIntervalSec);

    // Auth (v1 & v2)
    _cfg.auth.enabled = prefs.getBool("a_en", _cfg.auth.enabled);
    readStr("a_user", _cfg.auth.user, sizeof(_cfg.auth.user), _cfg.auth.user);
    readStr("a_pass", _cfg.auth.pass, sizeof(_cfg.auth.pass), _cfg.auth.pass);

    // Power (v1 & v2)
    _cfg.acAutoOn     = prefs.getBool("p_acon", _cfg.acAutoOn);
    _cfg.fanTargetPct = prefs.getUChar("p_fan", _cfg.fanTargetPct);

    // Graceful v1 -> v2 migration: sync legacy fanTargetPct into v2.1 FanControlConfig
    _cfg.fan.manualPct = _cfg.fanTargetPct;
    _cfg.fan.mode      = (_cfg.fanTargetPct > 0) ? FanMode::MANUAL : FanMode::AUTO;

    // v2.1 extended configuration blob (Mesh, Safety, ArmCutoff, FanControl, ElectricityPrice)
    if (ver >= 2 && prefs.getBytesLength("v21_ext_cfg") == sizeof(ExtConfigBlobV21)) {
        ExtConfigBlobV21 ext{};
        if (prefs.getBytes("v21_ext_cfg", &ext, sizeof(ext)) == sizeof(ext) &&
            ext.magic == EXT_CFG_BLOB_MAGIC &&
            ext.version == EXT_CFG_BLOB_VER &&
            ext.blobSize == sizeof(ExtConfigBlobV21)) {
            unpackExtBlob(ext, _cfg);
        }
    } else if (ver == 1) {
        Console.println("[ConfigStore] Migrating NVS schema v1 -> v2 (preserving existing keys + v2.1 defaults)");
    }

    prefs.end();

    // One-time rollback-safe identity migration: upgrade legacy generic defaults ("mynova" / "MYNOVA")
    // to per-chip "mynova-<sn>" / "MYNOVA-<SN>" while preserving any user-customized names.
    // Tracked via independent "id_mig" key so cfg_ver stays at 2 (backward-compatible with v2.2.0 rollback).
    bool migratedIdentity = false;
    if (!idMigrated) {
        if (std::strcmp(_cfg.wifi.hostname, "mynova") == 0) {
            defaultHostname(_cfg.wifi.hostname, sizeof(_cfg.wifi.hostname));
            migratedIdentity = true;
        }
        if (std::strcmp(_cfg.wifi.apSsid, "MYNOVA") == 0) {
            defaultApSsid(_cfg.wifi.apSsid, sizeof(_cfg.wifi.apSsid));
            migratedIdentity = true;
        }
    }

    sanitizeConfig(_cfg);

    if (ver != CONFIG_SCHEMA_VER || !idMigrated) {
        Preferences rwPrefs;
        if (rwPrefs.begin(NVS_NAMESPACE, false)) {
            bool ok = true;
            if (migratedIdentity) {
                if (rwPrefs.putString("w_host", _cfg.wifi.hostname) != std::strlen(_cfg.wifi.hostname)) ok = false;
                if (rwPrefs.putString("w_ap_ss", _cfg.wifi.apSsid) != std::strlen(_cfg.wifi.apSsid)) ok = false;
            }
            if (ver == 1) {
                ExtConfigBlobV21 ext{};
                packExtBlob(_cfg, ext);
                if (rwPrefs.putBytes("v21_ext_cfg", &ext, sizeof(ext)) != sizeof(ext)) ok = false;
            }
            if (ok && ver != CONFIG_SCHEMA_VER) {
                if (rwPrefs.putUShort("cfg_ver", CONFIG_SCHEMA_VER) != sizeof(uint16_t)) ok = false;
            }
            if (ok && !idMigrated) {
                if (rwPrefs.putBool("id_mig", true) != 1) ok = false;
            }
            if (ok) {
                Console.printf("[ConfigStore] NVS migration complete (ver=%u->%u, host=%s, ap=%s)\n",
                              static_cast<unsigned>(ver),
                              static_cast<unsigned>(CONFIG_SCHEMA_VER),
                              _cfg.wifi.hostname,
                              _cfg.wifi.apSsid);
            } else {
                Console.println("[ConfigStore] Warning: NVS migration write incomplete; will retry next boot");
            }
            rwPrefs.end();
        } else {
            Console.println("[ConfigStore] Warning: failed to open NVS rw for migration");
        }
    }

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
    rc.fan          = _cfg.fan;
    rc.safety       = _cfg.safety;
    rc.armCutoff    = _cfg.armCutoff;
    return rc;
}

float ConfigStore::getElectricityPrice() const {
    LockGuard lock(_mutex);
    return _cfg.electricityPrice;
}

bool ConfigStore::saveConfig(const AppConfig& newCfg) {
    LockGuard lock(_mutex);
    AppConfig clean = newCfg;
    return saveConfigLocked(clean);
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

bool ConfigStore::saveConfigLocked(AppConfig& clean) {
    const AppConfig& p = _persistedCfg;

    // Keep legacy fanTargetPct and v2.1 fan.manualPct / fan.mode consistent
    if (clean.fan.manualPct != p.fan.manualPct) {
        clean.fanTargetPct = clean.fan.manualPct;
    } else if (clean.fanTargetPct != p.fanTargetPct) {
        clean.fan.manualPct = clean.fanTargetPct;
        if (clean.fan.mode != FanMode::CURVE) {
            clean.fan.mode = (clean.fanTargetPct > 0) ? FanMode::MANUAL : FanMode::AUTO;
        }
    }

    sanitizeConfig(clean);

    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }

    const uint16_t storedVer       = prefs.getUShort("cfg_ver", 0);
    const bool     firstWrite      = (storedVer == 0 || storedVer > MAX_COMPAT_SCHEMA_VER);
    const bool     migratingV1     = (storedVer == 1);
    const bool     updateSchemaVer = (storedVer > 0 && storedVer != CONFIG_SCHEMA_VER);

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
    wU8("d_lang", static_cast<uint8_t>(clean.display.lang), static_cast<uint8_t>(p.display.lang));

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

    // v2.1 extended configuration blob (single compact NVS entry)
    if (allOk && (firstWrite || migratingV1 || extConfigChanged(clean, p))) {
        ExtConfigBlobV21 ext{};
        packExtBlob(clean, ext);
        if (prefs.putBytes("v21_ext_cfg", &ext, sizeof(ext)) != sizeof(ext)) {
            allOk = false;
        } else {
            ++writes;
        }
    }

    // Mark per-chip identity migration complete on first write so fresh devices keep user choices.
    if (allOk && firstWrite) {
        if (prefs.putBool("id_mig", true) != 1) {
            allOk = false;
        } else {
            ++writes;
        }
    }

    // Write schema version LAST so a power loss mid-write never commits partial NVS state.
    if (allOk && (firstWrite || updateSchemaVer)) {
        if (prefs.putUShort("cfg_ver", CONFIG_SCHEMA_VER) != sizeof(uint16_t)) {
            allOk = false;
        } else {
            ++writes;
        }
    }

    prefs.end();

    if (!allOk) {
        Console.println("[ConfigStore] NVS write failed; keeping previous persisted state");
        return false;
    }

    _cfg = clean;
    _persistedCfg = clean;

    if (writes > 0) {
        Console.printf("[ConfigStore] Saved %u changed NVS key(s)\n", static_cast<unsigned>(writes));
    }
    return true;
}

bool ConfigStore::writeTasksBlobLocked(const std::vector<PeriodTask>& periodTasks,
                                       const std::vector<CondTask>& condTasks) const {
    const uint8_t pCount = static_cast<uint8_t>(std::min(periodTasks.size(), MAX_PERSISTED_PERIOD));
    const uint8_t cCount = static_cast<uint8_t>(std::min(condTasks.size(), MAX_PERSISTED_COND));

    uint8_t buf[MAX_TASKS_BLOB_BYTES];
    size_t  offset = 0;

    TasksBlobHeader hdr{};
    hdr.magic       = TASKS_BLOB_MAGIC;
    hdr.version     = TASKS_BLOB_VER;
    hdr.periodCount = pCount;
    hdr.condCount   = cCount;
    std::memcpy(buf + offset, &hdr, sizeof(hdr));
    offset += sizeof(hdr);

    for (uint8_t i = 0; i < pCount; ++i) {
        const PeriodTask& t = periodTasks[i];
        PackedPeriodTask p{};
        p.id          = t.id;
        p.type        = static_cast<uint8_t>(t.type);
        p.startHour   = t.startHour;
        p.startMinute = t.startMinute;
        p.endHour     = t.endHour;
        p.endMinute   = t.endMinute;
        p.repeatType  = static_cast<uint8_t>(t.repeatType);
        p.weekDays    = static_cast<uint8_t>(t.weekDays & 0x7Fu);
        const bool persistStarted =
            t.started && t.enabled &&
            t.type == TimeTaskType::PERIOD &&
            t.repeatType == RepeatType::ONCE;
        p.flags = static_cast<uint8_t>((t.enabled ? 0x01u : 0x00u) |
                                       (persistStarted ? 0x02u : 0x00u));
        std::memcpy(buf + offset, &p, sizeof(p));
        offset += sizeof(p);
    }

    for (uint8_t i = 0; i < cCount; ++i) {
        const CondTask& t = condTasks[i];
        PackedCondTask c{};
        c.id          = t.id;
        c.threshold   = t.threshold;
        c.durationMin = t.durationMin;
        c.source      = static_cast<uint8_t>(t.source);
        c.metric      = static_cast<uint8_t>(t.metric);
        c.compare     = static_cast<uint8_t>(t.compare);
        c.enabled     = t.enabled ? 1u : 0u;
        std::memcpy(buf + offset, &c, sizeof(c));
        offset += sizeof(c);
    }

    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }

    bool needWrite = true;
    const size_t existingLen = prefs.getBytesLength("tasks_bin_v2");
    if (existingLen == offset) {
        uint8_t existing[MAX_TASKS_BLOB_BYTES];
        if (prefs.getBytes("tasks_bin_v2", existing, offset) == offset &&
            std::memcmp(existing, buf, offset) == 0) {
            needWrite = false;
        }
    }

    bool ok = true;
    if (needWrite) {
        const size_t written = prefs.putBytes("tasks_bin_v2", buf, offset);
        if (written != offset) {
            Console.printf("[ConfigStore] Failed to persist tasks_bin_v2 (%u/%u bytes)\n",
                          static_cast<unsigned>(written),
                          static_cast<unsigned>(offset));
            ok = false;
        }
    }

    // Reclaim legacy single-page JSON key once binary blob is safely committed
    if (ok && prefs.isKey("tasks_v2")) {
        prefs.remove("tasks_v2");
    }

    prefs.end();
    return ok;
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

    // 1. Prefer compact binary blob ("tasks_bin_v2") — supports NVS v2 multi-page chunking
    const size_t binLen = prefs.getBytesLength("tasks_bin_v2");
    if (binLen >= sizeof(TasksBlobHeader) && binLen <= MAX_TASKS_BLOB_BYTES) {
        uint8_t buf[MAX_TASKS_BLOB_BYTES];
        const size_t got = prefs.getBytes("tasks_bin_v2", buf, binLen);
        prefs.end();

        if (got == binLen) {
            TasksBlobHeader hdr{};
            std::memcpy(&hdr, buf, sizeof(hdr));
            const size_t expectedLen =
                sizeof(TasksBlobHeader) +
                static_cast<size_t>(hdr.periodCount) * sizeof(PackedPeriodTask) +
                static_cast<size_t>(hdr.condCount) * sizeof(PackedCondTask);

            if (hdr.magic == TASKS_BLOB_MAGIC &&
                hdr.version == TASKS_BLOB_VER &&
                hdr.periodCount <= MAX_PERSISTED_PERIOD &&
                hdr.condCount <= MAX_PERSISTED_COND &&
                binLen == expectedLen) {
                size_t offset = sizeof(TasksBlobHeader);
                for (uint8_t i = 0; i < hdr.periodCount; ++i) {
                    PackedPeriodTask p{};
                    std::memcpy(&p, buf + offset, sizeof(p));
                    offset += sizeof(p);

                    if (p.type > static_cast<uint8_t>(TimeTaskType::TIMER_OFF) ||
                        p.repeatType > static_cast<uint8_t>(RepeatType::WEEKLY) ||
                        p.startHour >= 24 || p.startMinute >= 60 ||
                        p.endHour >= 24 || p.endMinute >= 60) {
                        continue;
                    }
                    PeriodTask t;
                    t.id          = p.id;
                    t.type        = static_cast<TimeTaskType>(p.type);
                    t.startHour   = p.startHour;
                    t.startMinute = p.startMinute;
                    t.endHour     = p.endHour;
                    t.endMinute   = p.endMinute;
                    t.repeatType  = static_cast<RepeatType>(p.repeatType);
                    t.weekDays    = static_cast<uint8_t>(p.weekDays & 0x7Fu);
                    t.enabled     = (p.flags & 0x01u) != 0;
                    if (t.repeatType == RepeatType::WEEKLY && (t.weekDays & 0x7Fu) == 0) {
                        t.enabled = false;
                    }
                    if (t.type == TimeTaskType::PERIOD &&
                        t.startHour == t.endHour && t.startMinute == t.endMinute) {
                        t.enabled = false;
                    }
                    t.started = ((p.flags & 0x02u) != 0) &&
                                t.enabled &&
                                t.type == TimeTaskType::PERIOD &&
                                t.repeatType == RepeatType::ONCE;
                    periodOut.push_back(t);
                }

                for (uint8_t i = 0; i < hdr.condCount; ++i) {
                    PackedCondTask c{};
                    std::memcpy(&c, buf + offset, sizeof(c));
                    offset += sizeof(c);

                    if (c.source > static_cast<uint8_t>(CondSource::SRC_OUTPUT) ||
                        c.metric > static_cast<uint8_t>(CondMetric::POWER) ||
                        c.compare > static_cast<uint8_t>(CompareOp::LESS_THAN) ||
                        !std::isfinite(c.threshold) || c.durationMin == 0) {
                        continue;
                    }
                    CondTask t;
                    t.id            = c.id;
                    t.source        = static_cast<CondSource>(c.source);
                    t.metric        = static_cast<CondMetric>(c.metric);
                    t.compare       = static_cast<CompareOp>(c.compare);
                    t.threshold     = c.threshold;
                    t.durationMin   = c.durationMin;
                    t.enabled       = (c.enabled != 0);
                    t.activeSinceMs = 0;
                    condOut.push_back(t);
                }
                return true;
            }
        }
        Console.println("[ConfigStore] Invalid tasks_bin_v2 blob; checking legacy JSON fallback");
        if (!prefs.begin(NVS_NAMESPACE, true)) {
            return false;
        }
    }

    // 2. Backwards-compatible fallback read of legacy JSON "tasks_v2"
    String raw = prefs.getString("tasks_v2", "");
    prefs.end();

    if (raw.isEmpty()) {
        return true;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, raw);
    if (err || doc["v"].as<int>() != 1) {
        Console.printf("[ConfigStore] Invalid legacy tasks_v2 JSON: %s\n", err.c_str());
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
        t.weekDays    = static_cast<uint8_t>((obj["w"] | WDAY_ALL) & 0x7Fu);
        t.enabled     = obj["e"] | true;
        t.started     = false;
        if (t.startHour < 24 && t.startMinute < 60 && t.endHour < 24 && t.endMinute < 60) {
            if (t.repeatType == RepeatType::WEEKLY && (t.weekDays & 0x7Fu) == 0) {
                t.enabled = false;
            }
            if (t.type == TimeTaskType::PERIOD &&
                t.startHour == t.endHour && t.startMinute == t.endMinute) {
                t.enabled = false;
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

    // Migrate legacy JSON tasks_v2 -> compact binary tasks_bin_v2 and reclaim JSON key
    if (writeTasksBlobLocked(periodOut, condOut)) {
        Console.println("[ConfigStore] Migrated legacy tasks_v2 JSON -> compact binary tasks_bin_v2");
    }

    return true;
}

bool ConfigStore::saveTasks(const std::vector<PeriodTask>& periodTasks,
                            const std::vector<CondTask>& condTasks) {
    LockGuard lock(_mutex);
    return writeTasksBlobLocked(periodTasks, condTasks);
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

bool ConfigStore::saveLastEvent(const EventLogEntry& entry) {
    LockGuard lock(_mutex);
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }

    LastEventBlob blob{};
    std::memset(&blob, 0, sizeof(blob));
    blob.magic    = LAST_EVT_BLOB_MAGIC;
    blob.version  = LAST_EVT_BLOB_VER;
    blob.blobSize = static_cast<uint16_t>(sizeof(LastEventBlob));
    blob.entry    = entry;
    // Ensure NUL-termination
    blob.entry.source[sizeof(blob.entry.source) - 1] = '\0';
    blob.entry.detail[sizeof(blob.entry.detail) - 1] = '\0';

    const size_t written = prefs.putBytes("last_evt_v2", &blob, sizeof(blob));
    prefs.end();
    return (written == sizeof(blob));
}

bool ConfigStore::loadLastEvent(EventLogEntry& out) const {
    LockGuard lock(_mutex);
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, true)) {
        return false;
    }
    if (prefs.getBytesLength("last_evt_v2") != sizeof(LastEventBlob)) {
        prefs.end();
        return false;
    }
    LastEventBlob blob{};
    const size_t got = prefs.getBytes("last_evt_v2", &blob, sizeof(blob));
    prefs.end();

    if (got != sizeof(blob) ||
        blob.magic != LAST_EVT_BLOB_MAGIC ||
        blob.version != LAST_EVT_BLOB_VER ||
        blob.blobSize != sizeof(LastEventBlob)) {
        return false;
    }

    blob.entry.source[sizeof(blob.entry.source) - 1] = '\0';
    blob.entry.detail[sizeof(blob.entry.detail) - 1] = '\0';
    out = blob.entry;
    return true;
}

bool ConfigStore::clearLastEvent() {
    LockGuard lock(_mutex);
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }
    if (prefs.isKey("last_evt_v2")) {
        prefs.remove("last_evt_v2");
    }
    prefs.end();
    return true;
}

bool ConfigStore::saveSafetyLatch(bool latched, const char* reason) {
    LockGuard lock(_mutex);
    if (!latched) {
        return clearSafetyLatch();
    }

    SafetyLatchBlob blob{};
    std::memset(&blob, 0, sizeof(blob));
    blob.magic    = LATCH_BLOB_MAGIC;
    blob.version  = LATCH_BLOB_VER;
    blob.blobSize = static_cast<uint16_t>(sizeof(SafetyLatchBlob));
    blob.latched  = 1u;
    copyStr(blob.reason, sizeof(blob.reason),
            (reason && reason[0] != '\0') ? reason : "Safety Tripped");

    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }

    // Avoid redundant NVS wear if identical latch record is already stored
    if (prefs.getBytesLength("latch_v2") == sizeof(SafetyLatchBlob)) {
        SafetyLatchBlob existing{};
        if (prefs.getBytes("latch_v2", &existing, sizeof(existing)) == sizeof(existing) &&
            std::memcmp(&existing, &blob, sizeof(blob)) == 0) {
            prefs.end();
            return true;
        }
    }

    const size_t written = prefs.putBytes("latch_v2", &blob, sizeof(blob));
    prefs.end();
    return (written == sizeof(blob));
}

bool ConfigStore::loadSafetyLatch(bool& latchedOut, char* reasonOut, size_t reasonSize) const {
    LockGuard lock(_mutex);
    latchedOut = false;
    if (reasonOut && reasonSize > 0) {
        reasonOut[0] = '\0';
    }

    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, true)) {
        return false;
    }
    if (prefs.getBytesLength("latch_v2") != sizeof(SafetyLatchBlob)) {
        prefs.end();
        return false;
    }

    SafetyLatchBlob blob{};
    const size_t got = prefs.getBytes("latch_v2", &blob, sizeof(blob));
    prefs.end();

    if (got != sizeof(blob) ||
        blob.magic != LATCH_BLOB_MAGIC ||
        blob.version != LATCH_BLOB_VER ||
        blob.blobSize != sizeof(SafetyLatchBlob)) {
        return false;
    }

    blob.reason[sizeof(blob.reason) - 1] = '\0';
    latchedOut = (blob.latched != 0);
    if (latchedOut && reasonOut && reasonSize > 0) {
        copyStr(reasonOut, reasonSize, blob.reason);
    }
    return true;
}

bool ConfigStore::clearSafetyLatch() {
    LockGuard lock(_mutex);
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }
    if (prefs.isKey("latch_v2")) {
        prefs.remove("latch_v2");
    }
    prefs.end();
    return true;
}

bool ConfigStore::factoryReset() {
    LockGuard lock(_mutex);
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }
    const bool ok = prefs.clear();
    prefs.end();

    // Also clear legacy v1 "MYNOVA" NVS namespace if present to reclaim NVS pages
    Preferences legacyCheck;
    if (legacyCheck.begin("MYNOVA", true)) {
        legacyCheck.end();
        Preferences legacyPrefs;
        if (legacyPrefs.begin("MYNOVA", false)) {
            legacyPrefs.clear();
            legacyPrefs.end();
        }
    }

    _cfg = defaultConfig();
    _persistedCfg = _cfg;
    _energy = EnergyStats{};
    _persistedEnergy = EnergyStats{};
    _lastEnergySaveMs = millis();
    return ok;
}

}  // namespace mynova
