#include "WebServer.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <Update.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_rom_crc.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <mbedtls/build_info.h>
#if MBEDTLS_VERSION_MAJOR >= 4
#include <psa/crypto.h>
#else
#include <mbedtls/sha256.h>
#endif
#include <memory>
#include <new>
#include <strings.h>

#include "ConfigStore.h"
#include "DisplayUI.h"
#include "EventLog.h"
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

namespace {

constexpr size_t   MAX_JSON_BODY_BYTES = 12288;
constexpr size_t   MIN_OTA_CHUNK_BYTES = 4096;
constexpr size_t   MAX_OTA_CHUNK_BYTES = 32768;
constexpr size_t   DEFAULT_OTA_CHUNK   = 16384;
constexpr size_t   MIN_OTA_FW_SIZE     = 4096;
constexpr size_t   FLASH_SECTOR_SIZE   = 4096;
constexpr size_t   MAX_SSE_CLIENTS     = 4;
constexpr size_t   MAX_SSE_QUEUE_DEPTH = 4;
constexpr uint32_t OTA_REBOOT_DELAY_MS         = 1000UL;
constexpr uint32_t OTA_SESSION_IDLE_TIMEOUT_MS = 600000UL;  // 10 min idle expiry
constexpr uint32_t OTA_ACTIVE_HIJACK_GUARD_MS  = 30000UL;   // 30s concurrent-begin guard
constexpr uint32_t ACTION_DELAY_MS             = 400UL;
constexpr const char* AUTH_REALM       = "MYNOVA SmartPower";

struct LockGuard {
    SemaphoreHandle_t m;
    explicit LockGuard(SemaphoreHandle_t mtx) : m(mtx) {
        if (m) xSemaphoreTakeRecursive(m, portMAX_DELAY);
    }
    ~LockGuard() {
        if (m) xSemaphoreGiveRecursive(m);
    }
};

struct JsonBodyBuffer {
    uint8_t* data     = nullptr;
    size_t   capacity = 0;
    size_t   length   = 0;
    bool     overflow = false;
    bool     allocErr = false;

    ~JsonBodyBuffer() {
        delete[] data;
        data = nullptr;
    }
};

void cleanupBodyBuffer(AsyncWebServerRequest* req) {
    if (!req || !req->_tempObject) return;
    auto* buf = static_cast<JsonBodyBuffer*>(req->_tempObject);
    req->_tempObject = nullptr;
    delete buf;
}

void accumulateJsonBody(AsyncWebServerRequest* req,
                        uint8_t* data,
                        size_t len,
                        size_t index,
                        size_t total) {
    if (index == 0) {
        cleanupBodyBuffer(req);
        auto* buf = new (std::nothrow) JsonBodyBuffer();
        if (!buf) return;

        if (total > MAX_JSON_BODY_BYTES) {
            buf->overflow = true;
        } else {
            // For Transfer-Encoding: chunked, ESPAsyncWebServer passes total == 0;
            // allocate an initial buffer and dynamically grow up to MAX_JSON_BODY_BYTES.
            const size_t initCap = (total > 0) ? total : std::max<size_t>(len, 256);
            if (initCap > MAX_JSON_BODY_BYTES) {
                buf->overflow = true;
            } else {
                buf->capacity = initCap;
                buf->data = new (std::nothrow) uint8_t[initCap + 1];
                if (!buf->data) {
                    buf->allocErr = true;
                } else {
                    buf->data[0] = '\0';
                }
            }
        }
        req->_tempObject = buf;
        req->onDisconnect([req]() { cleanupBodyBuffer(req); });
    }

    auto* buf = static_cast<JsonBodyBuffer*>(req->_tempObject);
    if (!buf || buf->overflow || buf->allocErr || !buf->data) return;

    if (index > MAX_JSON_BODY_BYTES || len > MAX_JSON_BODY_BYTES - index) {
        buf->overflow = true;
        return;
    }

    const size_t needed = index + len;
    if (needed > buf->capacity) {
        size_t newCap = buf->capacity ? buf->capacity : 256;
        while (newCap < needed) {
            newCap = std::min(MAX_JSON_BODY_BYTES, newCap * 2);
        }
        auto* grown = new (std::nothrow) uint8_t[newCap + 1];
        if (!grown) {
            buf->allocErr = true;
            return;
        }
        if (buf->length > 0) {
            std::memcpy(grown, buf->data, buf->length);
        }
        delete[] buf->data;
        buf->data     = grown;
        buf->capacity = newCap;
    }

    if (len > 0) {
        std::memcpy(buf->data + index, data, len);
        if (needed > buf->length) {
            buf->length = needed;
        }
    }
    buf->data[buf->length] = '\0';
}

bool isSameOrigin(const AsyncWebServerRequest* req) {
    if (!req || !req->hasHeader("Origin")) {
        // Non-browser clients (curl, Home Assistant, local scripts) omit Origin.
        return true;
    }
    const String origin = req->header("Origin");
    const String host   = req->host();
    if (host.isEmpty()) {
        return false;
    }

    const int schemeEnd = origin.indexOf("://");
    if (schemeEnd < 0) {
        return false;  // Reject opaque origins such as "null"
    }
    const String scheme = origin.substring(0, schemeEnd);
    String origHost = origin.substring(schemeEnd + 3);
    const int slash = origHost.indexOf('/');
    if (slash >= 0) {
        origHost = origHost.substring(0, slash);
    }

    auto stripDefaultPort = [](String& h, const String& sc) {
        if (sc.equalsIgnoreCase("http") && h.endsWith(":80")) {
            h.remove(h.length() - 3);
        } else if (sc.equalsIgnoreCase("https") && h.endsWith(":443")) {
            h.remove(h.length() - 4);
        }
    };

    String reqHost = host;
    stripDefaultPort(origHost, scheme);
    stripDefaultPort(reqHost, scheme);
    return origHost.equalsIgnoreCase(reqHost);
}

void sendJson(AsyncWebServerRequest* req, int code, const JsonDocument& doc) {
    String out;
    serializeJson(doc, out);
    auto* resp = req->beginResponse(code, "application/json; charset=utf-8", out);
    resp->addHeader("Cache-Control", "no-store");
    req->send(resp);
}

void sendError(AsyncWebServerRequest* req, int code, const char* msg) {
    JsonDocument doc;
    doc["ok"]    = false;
    doc["error"] = msg ? msg : "error";
    sendJson(req, code, doc);
}

void sendOk(AsyncWebServerRequest* req) {
    auto* resp = req->beginResponse(200, "application/json; charset=utf-8", "{\"ok\":true}");
    resp->addHeader("Cache-Control", "no-store");
    req->send(resp);
}

bool parseRequestJson(AsyncWebServerRequest* req, JsonDocument& doc, bool allowEmpty = false) {
    auto* buf = static_cast<JsonBodyBuffer*>(req->_tempObject);
    if (!buf) {
        if (allowEmpty) {
            doc.to<JsonObject>();
            return true;
        }
        sendError(req, 400, "Empty request body");
        return false;
    }
    if (buf->overflow) {
        cleanupBodyBuffer(req);
        sendError(req, 413, "Payload too large");
        return false;
    }
    if (buf->allocErr || !buf->data) {
        cleanupBodyBuffer(req);
        sendError(req, 500, "Out of memory");
        return false;
    }
    if (buf->length == 0) {
        cleanupBodyBuffer(req);
        if (allowEmpty) {
            doc.to<JsonObject>();
            return true;
        }
        sendError(req, 400, "Empty request body");
        return false;
    }

    const DeserializationError err = deserializeJson(doc, buf->data, buf->length);
    cleanupBodyBuffer(req);
    if (err) {
        sendError(req, 400, "Invalid JSON");
        return false;
    }
    return true;
}

float round2(float v) {
    return std::isfinite(v) ? (std::round(v * 100.0f) / 100.0f) : 0.0f;
}

double round4(double v) {
    return std::isfinite(v) ? (std::round(v * 10000.0) / 10000.0) : 0.0;
}

const char* armStateLower(ArmState s) {
    switch (s) {
        case ArmState::OFF:      return "off";
        case ArmState::IDLE:     return "idle";
        case ArmState::ARMED:    return "armed";
        case ArmState::COUNTING: return "counting";
        default:                 return "off";
    }
}

const char* fanModeLower(FanMode m) {
    switch (m) {
        case FanMode::AUTO:   return "auto";
        case FanMode::MANUAL: return "manual";
        case FanMode::CURVE:  return "curve";
        default:              return "auto";
    }
}

FanMode parseFanMode(JsonVariantConst v, FanMode fallback) {
    if (v.is<const char*>()) {
        const char* s = v.as<const char*>();
        if (s) {
            if (strcasecmp(s, "auto") == 0)   return FanMode::AUTO;
            if (strcasecmp(s, "manual") == 0) return FanMode::MANUAL;
            if (strcasecmp(s, "curve") == 0)  return FanMode::CURVE;
        }
        return fallback;
    }
    if (!v.isNull()) {
        const int n = v.as<int>();
        if (n == 0) return FanMode::AUTO;
        if (n == 1) return FanMode::MANUAL;
        if (n == 2) return FanMode::CURVE;
    }
    return fallback;
}

void buildTelemetryJson(JsonDocument& doc,
                        const PsuTelemetry& telem,
                        const DisplayStatus& disp,
                        const WifiStatus& wifi,
                        const MqttStatus& mqtt,
                        uint32_t countdownSec,
                        bool timeSynced,
                        const char* timeStr,
                        ArmState armState,
                        uint32_t armCutoffRemainSec,
                        float electricityPrice) {
    const bool hasFault =
        telem.online && (telem.activeFaults != 0 || telem.alertOverTemp || telem.alertFanStall);
    const double price = (std::isfinite(electricityPrice) && electricityPrice >= 0.0f)
                             ? static_cast<double>(electricityPrice)
                             : 0.0;

    doc["online"]   = telem.online;
    doc["powerOn"]  = telem.powerOn;
    doc["vin"]      = round2(telem.vin);
    doc["iin"]      = round2(telem.iin);
    doc["win"]      = round2(telem.win);
    doc["vout"]     = round2(telem.vout);
    doc["iout"]     = round2(telem.iout);
    doc["wout"]     = round2(telem.wout);
    doc["eff"]      = round2(telem.eff);
    doc["kwhIn"]    = round4(telem.kwhIn);
    doc["kwhOut"]   = round4(telem.kwhOut);

    JsonArray tArr = doc["temp"].to<JsonArray>();
    tArr.add(round2(telem.temp[0]));
    tArr.add(round2(telem.temp[1]));
    tArr.add(round2(telem.temp[2]));

    doc["fanRpm"]       = std::isfinite(telem.fanRpm) ? static_cast<int>(std::lround(telem.fanRpm)) : 0;
    doc["fanPct"]       = std::isfinite(telem.fanPct) ? static_cast<int>(std::lround(telem.fanPct)) : 0;
    doc["faultWord"]    = hasFault ? (telem.activeFaults ? telem.activeFaults : telem.faultWord) : 0;
    doc["faultText"]    = hasFault ? telem.faultText : "";
    doc["runSec"]       = telem.runSec;
    doc["countdownSec"] = countdownSec;
    doc["timeSynced"]   = timeSynced;
    doc["timeStr"]      = (timeSynced && timeStr) ? timeStr : "";

    // v2.1 telemetry fields
    doc["ratedPowerW"]        = telem.ratedPowerW;
    doc["ratedCurrentA"]      = round2(telem.ratedCurrentA);
    doc["sessionWh"]          = round2(telem.sessionWh);
    doc["sessionAh"]          = round2(telem.sessionAh);
    doc["peakW"]              = round2(telem.peakW);
    doc["peakA"]              = round2(telem.peakA);
    doc["maxTempC"]           = round2(telem.maxTempC);
    doc["sessionCost"]        = round4((static_cast<double>(telem.sessionWh) / 1000.0) * price);
    doc["totalCost"]          = round4(telem.kwhIn * price);
    doc["safetyLatched"]      = telem.safetyLatched;
    doc["safetyTripReason"]   = telem.safetyLatched ? telem.safetyTripReason : "";
    doc["appliedFanPct"]      = telem.appliedFanPct;
    doc["armState"]           = armStateLower(armState);
    doc["armCutoffRemainSec"] = armCutoffRemainSec;

    JsonObject dObj = doc["display"].to<JsonObject>();
    dObj["state"]      = displayStateToStr(disp.state);
    dObj["on"]         = disp.screenOn;
    dObj["brightness"] = disp.brightness;

    JsonObject wObj = doc["wifi"].to<JsonObject>();
    wObj["rssi"]    = wifi.staConnected ? static_cast<int>(wifi.rssi) : 0;
    wObj["ip"]      = wifi.staConnected ? wifi.ip : (wifi.apActive ? wifi.apIp : "");
    wObj["sta"]     = wifi.staConnected;
    wObj["ap"]      = wifi.apActive;
    wObj["ssid"]    = wifi.ssid;
    wObj["bssid"]   = wifi.staConnected ? wifi.bssid : "";
    wObj["channel"] = wifi.staConnected ? static_cast<int>(wifi.channel) : 0;

    JsonObject mObj = doc["mqtt"].to<JsonObject>();
    mObj["enabled"]   = mqtt.enabled;
    mObj["connected"] = mqtt.connected;

    JsonObject sObj = doc["sys"].to<JsonObject>();
    sObj["fw"]          = MYNOVA_FW_VERSION;
    sObj["flashMb"]     = MYNOVA_FLASH_MB;
    sObj["heap"]        = ESP.getFreeHeap();
    sObj["uptime"]      = static_cast<uint64_t>(esp_timer_get_time() / 1000000LL);
    sObj["resetReason"] = resetReasonToStr(static_cast<int>(esp_reset_reason()));
}

const char* timeTaskTypeToStr(TimeTaskType t) {
    switch (t) {
        case TimeTaskType::PERIOD:    return "period";
        case TimeTaskType::TIMER_ON:  return "on";
        case TimeTaskType::TIMER_OFF: return "off";
        default:                      return "period";
    }
}

TimeTaskType parseTimeTaskType(JsonVariantConst v) {
    if (v.is<const char*>()) {
        const char* s = v.as<const char*>();
        if (std::strcmp(s, "on") == 0)  return TimeTaskType::TIMER_ON;
        if (std::strcmp(s, "off") == 0) return TimeTaskType::TIMER_OFF;
        return TimeTaskType::PERIOD;
    }
    const int n = v | 0;
    if (n == 1) return TimeTaskType::TIMER_ON;
    if (n == 2) return TimeTaskType::TIMER_OFF;
    return TimeTaskType::PERIOD;
}

const char* repeatTypeToStr(RepeatType r) {
    switch (r) {
        case RepeatType::ONCE:   return "once";
        case RepeatType::DAILY:  return "daily";
        case RepeatType::WEEKLY: return "weekly";
        default:                 return "daily";
    }
}

RepeatType parseRepeatType(JsonVariantConst v) {
    if (v.is<const char*>()) {
        const char* s = v.as<const char*>();
        if (std::strcmp(s, "once") == 0)   return RepeatType::ONCE;
        if (std::strcmp(s, "weekly") == 0) return RepeatType::WEEKLY;
        return RepeatType::DAILY;
    }
    const int n = v | 1;
    if (n == 0) return RepeatType::ONCE;
    if (n == 2) return RepeatType::WEEKLY;
    return RepeatType::DAILY;
}

enum class PendingAction : uint8_t {
    NONE = 0,
    REBOOT,
    FACTORY_RESET
};

struct OtaRequestState {
    bool ownsSession  = false;
    bool success      = false;
    bool authFailed   = false;
    bool originFailed = false;
    bool busy         = false;
    char error[96]    = "";
};

struct OtaChunkBuffer {
    uint8_t* data         = nullptr;
    size_t   capacity     = 0;
    size_t   length       = 0;
    bool     exactSize    = true;
    bool     overflow     = false;
    bool     allocErr     = false;
    bool     authFailed   = false;
    bool     originFailed = false;
    bool     noSession    = false;
    bool     verifying    = false;

    ~OtaChunkBuffer() {
        delete[] data;
        data = nullptr;
    }
};

void cleanupOtaChunkBuffer(AsyncWebServerRequest* req) {
    if (!req || !req->_tempObject) return;
    auto* buf = static_cast<OtaChunkBuffer*>(req->_tempObject);
    req->_tempObject = nullptr;
    delete buf;
}

bool isValidHexString(const char* s, size_t expectedLen) {
    if (!s) return false;
    size_t len = 0;
    while (s[len] != '\0') {
        if (len >= expectedLen) return false;
        if (!std::isxdigit(static_cast<unsigned char>(s[len]))) return false;
        ++len;
    }
    return len == expectedLen;
}

void toLowerHex64(const char* src, char dst[65]) {
    for (size_t i = 0; i < 64; ++i) {
        dst[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(src[i])));
    }
    dst[64] = '\0';
}

bool parseHexU32(const char* s, uint32_t& out) {
    if (!s || s[0] == '\0') return false;
    size_t len = 0;
    uint32_t val = 0;
    while (s[len] != '\0') {
        if (len >= 8) return false;
        const unsigned char c = static_cast<unsigned char>(s[len]);
        uint32_t nib = 0;
        if (c >= '0' && c <= '9') {
            nib = static_cast<uint32_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            nib = static_cast<uint32_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            nib = static_cast<uint32_t>(c - 'A' + 10);
        } else {
            return false;
        }
        val = (val << 4) | nib;
        ++len;
    }
    out = val;
    return len > 0;
}

bool parseSizeStrict(const char* s, size_t& out) {
    if (!s || s[0] == '\0') return false;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    errno = 0;
    char* endPtr = nullptr;
    const unsigned long val = std::strtoul(s, &endPtr, 10);
    if (errno == ERANGE || !endPtr || *endPtr != '\0') return false;
    out = static_cast<size_t>(val);
    return true;
}

bool computePartitionSha256(const esp_partition_t* part, size_t totalSize, char outHex[65]) {
    if (!part || totalSize == 0 || !outHex) return false;
    outHex[0] = '\0';

    std::unique_ptr<uint8_t[]> readBuf(new (std::nothrow) uint8_t[FLASH_SECTOR_SIZE]);
    if (!readBuf) {
        return false;
    }

    uint8_t digest[32] = {};
#if MBEDTLS_VERSION_MAJOR >= 4
    if (psa_crypto_init() != PSA_SUCCESS) {
        return false;
    }
    psa_hash_operation_t op = psa_hash_operation_init();
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        psa_hash_abort(&op);
        return false;
    }
    size_t offset = 0;
    while (offset < totalSize) {
        const size_t n = std::min(FLASH_SECTOR_SIZE, totalSize - offset);
        if (esp_partition_read(part, offset, readBuf.get(), n) != ESP_OK) {
            psa_hash_abort(&op);
            return false;
        }
        if (psa_hash_update(&op, readBuf.get(), n) != PSA_SUCCESS) {
            psa_hash_abort(&op);
            return false;
        }
        offset += n;
    }
    size_t hashLen = 0;
    const psa_status_t fin = psa_hash_finish(&op, digest, sizeof(digest), &hashLen);
    if (fin != PSA_SUCCESS || hashLen != sizeof(digest)) {
        psa_hash_abort(&op);
        return false;
    }
#else
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    if (mbedtls_sha256_starts(&ctx, 0) != 0) {
        mbedtls_sha256_free(&ctx);
        return false;
    }
    size_t offset = 0;
    while (offset < totalSize) {
        const size_t n = std::min(FLASH_SECTOR_SIZE, totalSize - offset);
        if (esp_partition_read(part, offset, readBuf.get(), n) != ESP_OK) {
            mbedtls_sha256_free(&ctx);
            return false;
        }
        if (mbedtls_sha256_update(&ctx, readBuf.get(), n) != 0) {
            mbedtls_sha256_free(&ctx);
            return false;
        }
        offset += n;
    }
    if (mbedtls_sha256_finish(&ctx, digest) != 0) {
        mbedtls_sha256_free(&ctx);
        return false;
    }
    mbedtls_sha256_free(&ctx);
#endif

    static constexpr char HEX_DIGITS[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); ++i) {
        outHex[i * 2]     = HEX_DIGITS[(digest[i] >> 4) & 0x0F];
        outHex[i * 2 + 1] = HEX_DIGITS[digest[i] & 0x0F];
    }
    outHex[64] = '\0';
    return true;
}

uint16_t clampU16(JsonVariantConst v) {
    const long val = v.as<long>();
    if (val <= 0L) return 0u;
    if (val > 65535L) return 65535u;
    return static_cast<uint16_t>(val);
}

void populateConfigJson(JsonObject root, const AppConfig& cfg) {
    root["acAutoOn"]         = cfg.acAutoOn;
    root["fanTargetPct"]     = cfg.fanTargetPct;
    root["electricityPrice"] = round4(cfg.electricityPrice);

    JsonObject d = root["display"].to<JsonObject>();
    d["brightness"]  = cfg.display.brightness;
    d["dimSec"]      = cfg.display.dimSec;
    d["offOnSec"]    = cfg.display.offOnSec;
    d["offStbSec"]   = cfg.display.offStbSec;
    d["screensaver"] = cfg.display.screensaver;
    d["wakeOnLoad"]  = cfg.display.wakeOnLoad;
    d["loadDeltaW"]  = round2(cfg.display.loadDeltaW);
    d["nightMode"]   = cfg.display.nightMode;
    d["nightStart"]  = cfg.display.nightStartHour;
    d["nightEnd"]    = cfg.display.nightEndHour;

    JsonObject w = root["wifi"].to<JsonObject>();
    w["staEnabled"]       = cfg.wifi.staEnabled;
    w["ssid"]             = cfg.wifi.staSsid;
    w["hasPassword"]      = (cfg.wifi.staPass[0] != '\0');
    w["txPowerDbm"]       = (cfg.wifi.txPowerDbm >= 19)
                                ? 19.5f
                                : (cfg.wifi.txPowerDbm <= 8 ? 8.5f : static_cast<float>(cfg.wifi.txPowerDbm));
    w["staticIp"]         = cfg.wifi.useStaticIp;
    w["ip"]               = cfg.wifi.staticIp;
    w["gateway"]          = cfg.wifi.gateway;
    w["subnet"]           = cfg.wifi.subnet;
    w["dns"]              = cfg.wifi.dns;
    w["apEnabled"]        = cfg.wifi.apEnabled;
    w["apSsid"]           = cfg.wifi.apSsid;
    w["hasApPassword"]    = (cfg.wifi.apPass[0] != '\0');
    w["apAutoOffSec"]     = cfg.wifi.apAutoOffSec;
    w["hostname"]         = cfg.wifi.hostname;
    w["roamEnabled"]      = cfg.wifi.roamEnabled;
    w["roamThresholdDbm"] = cfg.wifi.roamThresholdDbm;
    w["roamHysteresisDb"] = cfg.wifi.roamHysteresisDb;
    w["roamCooldownSec"]  = cfg.wifi.roamCooldownSec;
    w["bssidLock"]        = cfg.wifi.bssidLock;
    w["lockedBssid"]      = cfg.wifi.lockedBssid;

    JsonObject n = root["ntp"].to<JsonObject>();
    n["enabled"]     = cfg.ntp.enabled;
    n["server"]      = cfg.ntp.server;
    n["tzOffsetMin"] = cfg.ntp.tzOffsetMin;

    JsonObject m = root["mqtt"].to<JsonObject>();
    m["enabled"]           = cfg.mqtt.enabled;
    m["haDiscovery"]       = cfg.mqtt.haDiscovery;
    m["host"]              = cfg.mqtt.host;
    m["port"]              = cfg.mqtt.port;
    m["user"]              = cfg.mqtt.user;
    m["hasPassword"]       = (cfg.mqtt.pass[0] != '\0');
    m["topicPrefix"]       = cfg.mqtt.topicPrefix;
    m["haDiscoveryPrefix"] = cfg.mqtt.haDiscoveryPrefix;
    m["intervalSec"]       = cfg.mqtt.publishIntervalSec;

    JsonObject a = root["auth"].to<JsonObject>();
    a["enabled"]     = cfg.auth.enabled;
    a["user"]        = cfg.auth.user;
    a["hasPassword"] = (cfg.auth.pass[0] != '\0');

    JsonObject s = root["safety"].to<JsonObject>();
    s["enabled"]        = cfg.safety.enabled;
    s["ocpA"]           = round2(cfg.safety.ocpA);
    s["oppW"]           = round2(cfg.safety.oppW);
    s["otpC"]           = round2(cfg.safety.otpC);
    s["uvpVinV"]        = round2(cfg.safety.uvpVinV);
    s["fanStallCutoff"] = cfg.safety.fanStallCutoff;
    s["blankingSec"]    = cfg.safety.blankingSec;
    s["latchEnabled"]   = cfg.safety.latchEnabled;

    JsonObject ac = root["armCutoff"].to<JsonObject>();
    ac["enabled"] = cfg.armCutoff.enabled;
    ac["armW"]    = round2(cfg.armCutoff.armW);
    ac["cutoffW"] = round2(cfg.armCutoff.cutoffW);
    ac["holdMin"] = cfg.armCutoff.holdMin;

    JsonObject f = root["fan"].to<JsonObject>();
    f["mode"]                = fanModeLower(cfg.fan.mode);
    f["manualPct"]           = cfg.fan.manualPct;
    f["keepAliveSec"]        = cfg.fan.keepAliveSec;
    JsonArray ct = f["curveT"].to<JsonArray>();
    ct.add(cfg.fan.curveT[0]);
    ct.add(cfg.fan.curveT[1]);
    ct.add(cfg.fan.curveT[2]);
    JsonArray cp = f["curveP"].to<JsonArray>();
    cp.add(cfg.fan.curveP[0]);
    cp.add(cfg.fan.curveP[1]);
    cp.add(cfg.fan.curveP[2]);
    f["ratedPowerOverrideW"] = cfg.fan.ratedPowerOverrideW;
}

void applyConfigJsonToAppConfig(JsonObjectConst doc, AppConfig& cfg, bool preserveEmptyPasswords) {
    if (!doc["acAutoOn"].isNull()) {
        cfg.acAutoOn = doc["acAutoOn"].as<bool>();
    }
    if (!doc["fanTargetPct"].isNull()) {
        int v = doc["fanTargetPct"].as<int>();
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        cfg.fanTargetPct = static_cast<uint8_t>(v);
        if (!doc["fan"].is<JsonObjectConst>()) {
            cfg.fan.manualPct = cfg.fanTargetPct;
        }
    }
    if (!doc["electricityPrice"].isNull()) {
        const float p = doc["electricityPrice"].as<float>();
        if (std::isfinite(p) && p >= 0.0f) {
            cfg.electricityPrice = std::min(100.0f, p);
        }
    }

    if (doc["display"].is<JsonObjectConst>()) {
        JsonObjectConst d = doc["display"].as<JsonObjectConst>();
        if (!d["brightness"].isNull()) {
            int v = d["brightness"].as<int>();
            cfg.display.brightness = static_cast<uint8_t>(std::max(0, std::min(100, v)));
        }
        if (!d["dimSec"].isNull())      cfg.display.dimSec      = clampU16(d["dimSec"]);
        if (!d["offOnSec"].isNull())    cfg.display.offOnSec    = clampU16(d["offOnSec"]);
        if (!d["offStbSec"].isNull())   cfg.display.offStbSec   = clampU16(d["offStbSec"]);
        if (!d["screensaver"].isNull()) cfg.display.screensaver = d["screensaver"].as<bool>();
        if (!d["wakeOnLoad"].isNull())  cfg.display.wakeOnLoad  = d["wakeOnLoad"].as<bool>();
        if (!d["loadDeltaW"].isNull())  cfg.display.loadDeltaW  = d["loadDeltaW"].as<float>();
        if (!d["nightMode"].isNull())   cfg.display.nightMode   = d["nightMode"].as<bool>();
        if (!d["nightStart"].isNull()) {
            cfg.display.nightStartHour = d["nightStart"].as<uint8_t>();
        } else if (!d["nightStartHour"].isNull()) {
            cfg.display.nightStartHour = d["nightStartHour"].as<uint8_t>();
        }
        if (!d["nightEnd"].isNull()) {
            cfg.display.nightEndHour = d["nightEnd"].as<uint8_t>();
        } else if (!d["nightEndHour"].isNull()) {
            cfg.display.nightEndHour = d["nightEndHour"].as<uint8_t>();
        }
    }

    if (doc["wifi"].is<JsonObjectConst>()) {
        JsonObjectConst w = doc["wifi"].as<JsonObjectConst>();
        if (!w["staEnabled"].isNull()) cfg.wifi.staEnabled = w["staEnabled"].as<bool>();
        if (w["ssid"].is<const char*>()) {
            copyStr(cfg.wifi.staSsid, sizeof(cfg.wifi.staSsid), w["ssid"].as<const char*>());
        }
        // Web UI omits password when unchanged; explicit "" or clearPassword:true clears it
        // (unless preserveEmptyPasswords is true for JSON config import).
        if (!preserveEmptyPasswords && w["clearPassword"].as<bool>()) {
            cfg.wifi.staPass[0] = '\0';
        } else if (w["password"].is<const char*>()) {
            const char* pw = w["password"].as<const char*>();
            if (!preserveEmptyPasswords || (pw && pw[0] != '\0')) {
                copyStr(cfg.wifi.staPass, sizeof(cfg.wifi.staPass), pw ? pw : "");
            }
        }
        if (!w["txPowerDbm"].isNull()) {
            const float dbm = w["txPowerDbm"].as<float>();
            int clamped = static_cast<int>(std::floor(dbm));
            if (clamped < 8) clamped = 8;
            if (clamped > 20) clamped = 20;
            cfg.wifi.txPowerDbm = static_cast<int8_t>(clamped);
        }
        if (!w["staticIp"].isNull()) {
            cfg.wifi.useStaticIp = w["staticIp"].as<bool>();
        } else if (!w["useStaticIp"].isNull()) {
            cfg.wifi.useStaticIp = w["useStaticIp"].as<bool>();
        }
        if (w["ip"].is<const char*>()) {
            copyStr(cfg.wifi.staticIp, sizeof(cfg.wifi.staticIp), w["ip"].as<const char*>());
        }
        if (w["gateway"].is<const char*>()) {
            copyStr(cfg.wifi.gateway, sizeof(cfg.wifi.gateway), w["gateway"].as<const char*>());
        }
        if (w["subnet"].is<const char*>()) {
            copyStr(cfg.wifi.subnet, sizeof(cfg.wifi.subnet), w["subnet"].as<const char*>());
        }
        if (w["dns"].is<const char*>()) {
            copyStr(cfg.wifi.dns, sizeof(cfg.wifi.dns), w["dns"].as<const char*>());
        }
        if (!w["apEnabled"].isNull()) cfg.wifi.apEnabled = w["apEnabled"].as<bool>();
        if (w["apSsid"].is<const char*>()) {
            const char* s = w["apSsid"].as<const char*>();
            if (s && s[0] != '\0') {
                copyStr(cfg.wifi.apSsid, sizeof(cfg.wifi.apSsid), s);
            }
        }
        if (!preserveEmptyPasswords && w["clearApPassword"].as<bool>()) {
            cfg.wifi.apPass[0] = '\0';
        } else if (w["apPassword"].is<const char*>()) {
            const char* pw = w["apPassword"].as<const char*>();
            if (!preserveEmptyPasswords || (pw && pw[0] != '\0')) {
                copyStr(cfg.wifi.apPass, sizeof(cfg.wifi.apPass), pw ? pw : "");
            }
        }
        if (!w["apAutoOffSec"].isNull()) {
            cfg.wifi.apAutoOffSec = clampU16(w["apAutoOffSec"]);
        }
        if (w["hostname"].is<const char*>()) {
            const char* h = w["hostname"].as<const char*>();
            if (h && h[0] != '\0') {
                copyStr(cfg.wifi.hostname, sizeof(cfg.wifi.hostname), h);
            }
        }
        if (!w["roamEnabled"].isNull()) {
            cfg.wifi.roamEnabled = w["roamEnabled"].as<bool>();
        }
        if (!w["roamThresholdDbm"].isNull()) {
            int v = w["roamThresholdDbm"].as<int>();
            if (v < -90) v = -90;
            if (v > -50) v = -50;
            cfg.wifi.roamThresholdDbm = static_cast<int8_t>(v);
        }
        if (!w["roamHysteresisDb"].isNull()) {
            int v = w["roamHysteresisDb"].as<int>();
            if (v < 3) v = 3;
            if (v > 25) v = 25;
            cfg.wifi.roamHysteresisDb = static_cast<uint8_t>(v);
        }
        if (!w["roamCooldownSec"].isNull()) {
            uint16_t v = clampU16(w["roamCooldownSec"]);
            if (v < 30) v = 30;
            if (v > 3600) v = 3600;
            cfg.wifi.roamCooldownSec = v;
        }
        if (!w["bssidLock"].isNull()) {
            cfg.wifi.bssidLock = w["bssidLock"].as<bool>();
        }
        if (w["lockedBssid"].is<const char*>()) {
            copyStr(cfg.wifi.lockedBssid, sizeof(cfg.wifi.lockedBssid), w["lockedBssid"].as<const char*>());
        }
    }

    if (doc["ntp"].is<JsonObjectConst>()) {
        JsonObjectConst n = doc["ntp"].as<JsonObjectConst>();
        if (!n["enabled"].isNull()) cfg.ntp.enabled = n["enabled"].as<bool>();
        if (n["server"].is<const char*>()) {
            const char* s = n["server"].as<const char*>();
            if (s && s[0] != '\0') {
                copyStr(cfg.ntp.server, sizeof(cfg.ntp.server), s);
            }
        }
        if (!n["tzOffsetMin"].isNull()) cfg.ntp.tzOffsetMin = n["tzOffsetMin"].as<int16_t>();
    }

    if (doc["mqtt"].is<JsonObjectConst>()) {
        JsonObjectConst m = doc["mqtt"].as<JsonObjectConst>();
        if (!m["enabled"].isNull())     cfg.mqtt.enabled     = m["enabled"].as<bool>();
        if (!m["haDiscovery"].isNull()) cfg.mqtt.haDiscovery = m["haDiscovery"].as<bool>();
        if (m["host"].is<const char*>()) {
            copyStr(cfg.mqtt.host, sizeof(cfg.mqtt.host), m["host"].as<const char*>());
        }
        if (!m["port"].isNull()) cfg.mqtt.port = clampU16(m["port"]);
        if (m["user"].is<const char*>()) {
            copyStr(cfg.mqtt.user, sizeof(cfg.mqtt.user), m["user"].as<const char*>());
        }
        if (!preserveEmptyPasswords && m["clearPassword"].as<bool>()) {
            cfg.mqtt.pass[0] = '\0';
        } else if (m["password"].is<const char*>()) {
            const char* pw = m["password"].as<const char*>();
            if (!preserveEmptyPasswords || (pw && pw[0] != '\0')) {
                copyStr(cfg.mqtt.pass, sizeof(cfg.mqtt.pass), pw ? pw : "");
            }
        }
        if (m["topicPrefix"].is<const char*>()) {
            const char* p = m["topicPrefix"].as<const char*>();
            if (p && p[0] != '\0') {
                copyStr(cfg.mqtt.topicPrefix, sizeof(cfg.mqtt.topicPrefix), p);
            }
        }
        if (m["haDiscoveryPrefix"].is<const char*>()) {
            const char* p = m["haDiscoveryPrefix"].as<const char*>();
            if (p && p[0] != '\0') {
                copyStr(cfg.mqtt.haDiscoveryPrefix, sizeof(cfg.mqtt.haDiscoveryPrefix), p);
            }
        }
        if (!m["intervalSec"].isNull()) {
            cfg.mqtt.publishIntervalSec = clampU16(m["intervalSec"]);
        } else if (!m["publishIntervalSec"].isNull()) {
            cfg.mqtt.publishIntervalSec = clampU16(m["publishIntervalSec"]);
        }
    }

    if (doc["auth"].is<JsonObjectConst>()) {
        JsonObjectConst a = doc["auth"].as<JsonObjectConst>();
        if (!a["enabled"].isNull()) cfg.auth.enabled = a["enabled"].as<bool>();
        if (a["user"].is<const char*>()) {
            const char* u = a["user"].as<const char*>();
            if (u && u[0] != '\0') {
                copyStr(cfg.auth.user, sizeof(cfg.auth.user), u);
            }
        }
        if (a["password"].is<const char*>()) {
            const char* pw = a["password"].as<const char*>();
            if (pw && pw[0] != '\0') {
                copyStr(cfg.auth.pass, sizeof(cfg.auth.pass), pw);
            }
        }
    }

    if (doc["safety"].is<JsonObjectConst>()) {
        JsonObjectConst s = doc["safety"].as<JsonObjectConst>();
        if (!s["enabled"].isNull())        cfg.safety.enabled        = s["enabled"].as<bool>();
        if (!s["ocpA"].isNull())           cfg.safety.ocpA           = s["ocpA"].as<float>();
        if (!s["oppW"].isNull())           cfg.safety.oppW           = s["oppW"].as<float>();
        if (!s["otpC"].isNull())           cfg.safety.otpC           = s["otpC"].as<float>();
        if (!s["uvpVinV"].isNull())        cfg.safety.uvpVinV        = s["uvpVinV"].as<float>();
        if (!s["fanStallCutoff"].isNull()) cfg.safety.fanStallCutoff = s["fanStallCutoff"].as<bool>();
        if (!s["blankingSec"].isNull()) {
            int v = s["blankingSec"].as<int>();
            if (v < 1) v = 1;
            if (v > 15) v = 15;
            cfg.safety.blankingSec = static_cast<uint8_t>(v);
        }
        if (!s["latchEnabled"].isNull())   cfg.safety.latchEnabled   = s["latchEnabled"].as<bool>();
    }

    if (doc["armCutoff"].is<JsonObjectConst>()) {
        JsonObjectConst ac = doc["armCutoff"].as<JsonObjectConst>();
        if (!ac["enabled"].isNull()) cfg.armCutoff.enabled = ac["enabled"].as<bool>();
        if (!ac["armW"].isNull())    cfg.armCutoff.armW    = ac["armW"].as<float>();
        if (!ac["cutoffW"].isNull()) cfg.armCutoff.cutoffW = ac["cutoffW"].as<float>();
        if (!ac["holdMin"].isNull()) {
            uint16_t m = clampU16(ac["holdMin"]);
            if (m < 1) m = 1;
            if (m > 1440) m = 1440;
            cfg.armCutoff.holdMin = m;
        }
    }

    if (doc["fan"].is<JsonObjectConst>()) {
        JsonObjectConst f = doc["fan"].as<JsonObjectConst>();
        if (!f["mode"].isNull()) {
            cfg.fan.mode = parseFanMode(f["mode"], cfg.fan.mode);
        }
        if (!f["manualPct"].isNull()) {
            int v = f["manualPct"].as<int>();
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            cfg.fan.manualPct = static_cast<uint8_t>(v);
            cfg.fanTargetPct  = static_cast<uint8_t>(v);
        }
        if (!f["keepAliveSec"].isNull()) {
            int v = f["keepAliveSec"].as<int>();
            if (v <= 0) {
                cfg.fan.keepAliveSec = 0;
            } else {
                if (v < 2) v = 2;
                if (v > 30) v = 30;
                cfg.fan.keepAliveSec = static_cast<uint8_t>(v);
            }
        }
        if (f["curveT"].is<JsonArrayConst>()) {
            JsonArrayConst ct = f["curveT"].as<JsonArrayConst>();
            if (ct.size() >= 3) {
                for (int i = 0; i < 3; ++i) {
                    int v = ct[i].as<int>();
                    if (v < 20) v = 20;
                    if (v > 95) v = 95;
                    cfg.fan.curveT[i] = static_cast<uint8_t>(v);
                }
            }
        }
        if (f["curveP"].is<JsonArrayConst>()) {
            JsonArrayConst cp = f["curveP"].as<JsonArrayConst>();
            if (cp.size() >= 3) {
                for (int i = 0; i < 3; ++i) {
                    int v = cp[i].as<int>();
                    if (v < 0) v = 0;
                    if (v > 100) v = 100;
                    cfg.fan.curveP[i] = static_cast<uint8_t>(v);
                }
            }
        }
        if (!f["ratedPowerOverrideW"].isNull()) {
            cfg.fan.ratedPowerOverrideW = clampU16(f["ratedPowerOverrideW"]);
        }
    }
}

void populateTasksJson(JsonObject root,
                       const std::vector<PeriodTask>& pTasks,
                       const std::vector<CondTask>& cTasks) {
    JsonArray pArr = root["period"].to<JsonArray>();
    for (const auto& t : pTasks) {
        JsonObject o = pArr.add<JsonObject>();
        o["id"]       = t.id;
        o["taskType"] = timeTaskTypeToStr(t.type);
        if (t.type == TimeTaskType::TIMER_OFF) {
            o["startHour"]   = t.endHour;
            o["startMinute"] = t.endMinute;
        } else {
            o["startHour"]   = t.startHour;
            o["startMinute"] = t.startMinute;
        }
        o["endHour"]   = t.endHour;
        o["endMinute"] = t.endMinute;
        o["repeat"]    = repeatTypeToStr(t.repeatType);
        o["weekDays"]  = t.weekDays;
        o["enabled"]   = t.enabled;
    }

    JsonArray cArr = root["cond"].to<JsonArray>();
    for (const auto& t : cTasks) {
        JsonObject o = cArr.add<JsonObject>();
        o["id"]      = t.id;
        o["target"]  = (t.source == CondSource::SRC_INPUT) ? "in" : "out";
        o["metric"]  = (t.metric == CondMetric::CURRENT) ? "current" : "power";
        o["op"]      = (t.compare == CompareOp::GREATER_THAN) ? "gt" : "lt";
        o["value"]   = round2(t.threshold);
        o["minutes"] = t.durationMin;
        o["enabled"] = t.enabled;
    }
}

}  // namespace

struct WebServer::Impl {
    mutable SemaphoreHandle_t mutex = nullptr;

    AsyncWebServer   server{80};
    AsyncEventSource events{"/api/events"};
    WebServerDeps    deps;
    AuthConfig       auth;
    bool             started = false;

    // Deferred system action (allows HTTP 200 response to flush cleanly before restart)
    PendingAction    pendingAction     = PendingAction::NONE;
    uint32_t         pendingActionAtMs = 0;

    // Web OTA exclusive session lock (per-request state lives in req->_tempObject)
    bool             otaActive         = false;

    // Resumable chunked Web OTA session state (guarded by mutex)
    struct ChunkedOtaSession {
        bool                   active             = false;
        bool                   verifying          = false;
        const esp_partition_t* part               = nullptr;
        size_t                 totalSize          = 0;
        size_t                 received           = 0;
        size_t                 erasedUpTo         = 0;
        uint32_t               chunkSize          = DEFAULT_OTA_CHUNK;
        char                   expectedSha256[65] = "";
        uint32_t               lastActivityMs     = 0;

        void reset() {
            active            = false;
            verifying         = false;
            part              = nullptr;
            totalSize         = 0;
            received          = 0;
            erasedUpTo        = 0;
            chunkSize         = DEFAULT_OTA_CHUNK;
            expectedSha256[0] = '\0';
            lastActivityMs    = 0;
        }
    };
    ChunkedOtaSession chunkOta;

    Impl() {
        mutex = xSemaphoreCreateRecursiveMutex();
    }

    ~Impl() {
        if (mutex) {
            vSemaphoreDelete(mutex);
            mutex = nullptr;
        }
    }

    AuthConfig getAuthSnapshot() const {
        LockGuard lock(mutex);
        return auth;
    }

    bool checkAuth(AsyncWebServerRequest* req) const {
        const AuthConfig a = getAuthSnapshot();
        if (!a.enabled || a.user[0] == '\0') {
            return true;
        }
        if (req->authenticate(a.user, a.pass)) {
            return true;
        }
        req->requestAuthentication(AsyncAuthType::AUTH_BASIC, AUTH_REALM);
        return false;
    }

    bool checkMutationAllowed(AsyncWebServerRequest* req) const {
        if (!isSameOrigin(req)) {
            sendError(req, 403, "Cross-origin request forbidden");
            return false;
        }
        return checkAuth(req);
    }

    void scheduleAction(PendingAction action, uint32_t delayMs) {
        LockGuard lock(mutex);
        pendingAction     = action;
        pendingActionAtMs = millis() + delayMs;
    }

    // Must be called OUTSIDE mutex: pauses/resumes Mesh roaming immediately and logs OTA event.
    void notifyOtaState(bool active) const {
        if (deps.netManager) {
            deps.netManager->setOtaActive(active);
        }
        if (deps.postEvent) {
            AppEvent ev;
            ev.type   = AppEventType::OTA_STATE;
            ev.arg1   = active ? 1 : 0;
            ev.source = EventSource::OTA;
            deps.postEvent(ev);
        }
    }

    String buildLiveTelemetryString() const {
        PsuTelemetry  telem;
        DisplayStatus disp;
        WifiStatus    wifi;
        MqttStatus    mqtt;
        uint32_t      cd         = 0;
        ArmState      armState   = ArmState::OFF;
        uint32_t      armRemain  = 0;
        float         price      = 0.60f;
        bool          timeSynced = false;
        char          timeStr[24] = "";

        if (deps.pmbus)      telem = deps.pmbus->getTelemetry();
        if (deps.displayUI)  disp  = deps.displayUI->getStatus();
        if (deps.netManager) {
            wifi       = deps.netManager->getStatus();
            timeSynced = deps.netManager->isTimeSynced();
            if (timeSynced) {
                deps.netManager->getFormattedTime(timeStr, sizeof(timeStr));
            }
        }
        if (deps.mqttHa)     mqtt  = deps.mqttHa->getStatus();
        if (deps.scheduler) {
            cd        = deps.scheduler->getCountdownRemaining();
            armState  = deps.scheduler->getArmState();
            armRemain = deps.scheduler->getArmCutoffRemainingSec();
        }
        if (deps.configStore) {
            price = deps.configStore->getConfig().electricityPrice;
        }

        JsonDocument doc;
        buildTelemetryJson(doc, telem, disp, wifi, mqtt, cd, timeSynced, timeStr,
                           armState, armRemain, price);
        String out;
        serializeJson(doc, out);
        return out;
    }

    void handleGetConfig(AsyncWebServerRequest* req) {
        if (!checkAuth(req)) return;
        if (!deps.configStore) {
            sendError(req, 503, "ConfigStore unavailable");
            return;
        }

        const AppConfig cfg = deps.configStore->getConfig();
        JsonDocument doc;
        populateConfigJson(doc.to<JsonObject>(), cfg);
        sendJson(req, 200, doc);
    }

    void handlePostConfig(AsyncWebServerRequest* req) {
        if (!checkMutationAllowed(req)) {
            cleanupBodyBuffer(req);
            return;
        }
        if (!deps.configStore) {
            cleanupBodyBuffer(req);
            sendError(req, 503, "ConfigStore unavailable");
            return;
        }

        JsonDocument doc;
        if (!parseRequestJson(req, doc)) return;
        if (!doc.is<JsonObject>()) {
            sendError(req, 400, "JSON body must be an object");
            return;
        }

        // Pre-validate AP password length before acquiring ConfigStore mutex
        if (doc["wifi"].is<JsonObject>()) {
            JsonObjectConst w = doc["wifi"].as<JsonObjectConst>();
            if (w["apPassword"].is<const char*>()) {
                const char* pw = w["apPassword"].as<const char*>();
                if (pw && pw[0] != '\0' && std::strlen(pw) < 8) {
                    sendError(req, 400, "AP password must be at least 8 characters");
                    return;
                }
            }
        }

        // Atomically mutate and persist config under ConfigStore mutex (prevents cross-core RMW lost updates)
        const JsonObjectConst rootObj = doc.as<JsonObjectConst>();
        const bool saved = deps.configStore->updateConfig([&rootObj](AppConfig& cfg) {
            applyConfigJsonToAppConfig(rootObj, cfg, false);
        });

        if (!saved) {
            sendError(req, 500, "Failed to save config");
            return;
        }

        if (deps.postEvent) {
            AppEvent ev;
            ev.type   = AppEventType::CONFIG_CHANGED;
            ev.source = EventSource::WEB;
            deps.postEvent(ev);
        }
        sendOk(req);
    }

    void handleGetConfigExport(AsyncWebServerRequest* req) {
        if (!checkAuth(req)) return;
        if (!deps.configStore) {
            sendError(req, 503, "ConfigStore unavailable");
            return;
        }

        JsonDocument doc;
        doc["schema"] = 2;
        doc["fw"]     = MYNOVA_FW_VERSION;

        const AppConfig cfg = deps.configStore->getConfig();
        populateConfigJson(doc["config"].to<JsonObject>(), cfg);

        JsonObject tasksObj = doc["tasks"].to<JsonObject>();
        std::vector<PeriodTask> pTasks;
        std::vector<CondTask>   cTasks;
        if (deps.scheduler) {
            pTasks = deps.scheduler->getPeriodTasks();
            cTasks = deps.scheduler->getCondTasks();
        }
        populateTasksJson(tasksObj, pTasks, cTasks);

        String out;
        serializeJson(doc, out);
        auto* resp = req->beginResponse(200, "application/json; charset=utf-8", out);
        resp->addHeader("Cache-Control", "no-store");
        resp->addHeader("Content-Disposition", "attachment; filename=\"mynova-config.json\"");
        req->send(resp);
    }

    void handlePostConfigImport(AsyncWebServerRequest* req) {
        if (!checkMutationAllowed(req)) {
            cleanupBodyBuffer(req);
            return;
        }
        if (!deps.configStore) {
            cleanupBodyBuffer(req);
            sendError(req, 503, "ConfigStore unavailable");
            return;
        }

        JsonDocument doc;
        if (!parseRequestJson(req, doc)) return;
        if (!doc.is<JsonObject>()) {
            sendError(req, 400, "Invalid config import JSON");
            return;
        }

        if (!doc["schema"].isNull()) {
            const int schema = doc["schema"].as<int>();
            if (schema < 1 || schema > 2) {
                sendError(req, 400, "Unsupported config schema version");
                return;
            }
        }

        const bool hasConfig = doc["config"].is<JsonObject>();
        const bool hasTasks  = doc["tasks"].is<JsonObject>();
        if (!hasConfig && !hasTasks) {
            sendError(req, 400, "Import JSON must contain 'config' or 'tasks'");
            return;
        }

        if (hasConfig) {
            JsonObjectConst cfgObj = doc["config"].as<JsonObjectConst>();
            if (cfgObj["wifi"].is<JsonObjectConst>()) {
                JsonObjectConst w = cfgObj["wifi"].as<JsonObjectConst>();
                if (w["apPassword"].is<const char*>()) {
                    const char* pw = w["apPassword"].as<const char*>();
                    if (pw && pw[0] != '\0' && std::strlen(pw) < 8) {
                        sendError(req, 400, "AP password must be at least 8 characters");
                        return;
                    }
                }
            }

            // Preserve existing stored passwords whenever import omits or leaves them empty
            const bool saved = deps.configStore->updateConfig([&cfgObj](AppConfig& cfg) {
                applyConfigJsonToAppConfig(cfgObj, cfg, true);
            });
            if (!saved) {
                sendError(req, 500, "Failed to save imported config");
                return;
            }
        }

        if (hasTasks && deps.scheduler) {
            JsonObjectConst tasksObj = doc["tasks"].as<JsonObjectConst>();
            std::vector<PeriodTask> pTasks;
            std::vector<CondTask>   cTasks;
            uint32_t nextId = 1;

            if (tasksObj["period"].is<JsonArrayConst>()) {
                JsonArrayConst pArr = tasksObj["period"].as<JsonArrayConst>();
                for (JsonVariantConst item : pArr) {
                    if (pTasks.size() >= Scheduler::MAX_PERIOD_TASKS) break;
                    if (!item.is<JsonObjectConst>()) continue;
                    JsonObjectConst o = item.as<JsonObjectConst>();

                    PeriodTask t;
                    t.type = !o["taskType"].isNull()
                                 ? parseTimeTaskType(o["taskType"])
                                 : (!o["type"].isNull() ? parseTimeTaskType(o["type"])
                                                        : TimeTaskType::PERIOD);
                    const int sh = o["startHour"] | 0;
                    const int sm = o["startMinute"] | 0;
                    int eh       = o["endHour"] | 0;
                    int em       = o["endMinute"] | 0;
                    if (t.type == TimeTaskType::TIMER_OFF && o["endHour"].isNull()) {
                        eh = sh;
                        em = sm;
                    }
                    if (sh < 0 || sh > 23 || sm < 0 || sm > 59 ||
                        eh < 0 || eh > 23 || em < 0 || em > 59) {
                        continue;
                    }
                    t.startHour   = static_cast<uint8_t>(sh);
                    t.startMinute = static_cast<uint8_t>(sm);
                    t.endHour     = static_cast<uint8_t>(eh);
                    t.endMinute   = static_cast<uint8_t>(em);
                    t.repeatType  = !o["repeat"].isNull() ? parseRepeatType(o["repeat"])
                                                          : parseRepeatType(o["repeatType"]);
                    t.weekDays    = static_cast<uint8_t>((o["weekDays"] | static_cast<int>(WDAY_ALL)) & 0x7F);
                    if (t.repeatType == RepeatType::WEEKLY && t.weekDays == 0) {
                        continue;
                    }
                    t.enabled = o["enabled"] | true;
                    t.started = false;
                    t.id      = nextId++;
                    pTasks.push_back(t);
                }
            }

            if (tasksObj["cond"].is<JsonArrayConst>()) {
                JsonArrayConst cArr = tasksObj["cond"].as<JsonArrayConst>();
                for (JsonVariantConst item : cArr) {
                    if (cTasks.size() >= Scheduler::MAX_COND_TASKS) break;
                    if (!item.is<JsonObjectConst>()) continue;
                    JsonObjectConst o = item.as<JsonObjectConst>();

                    CondTask t;
                    if (o["target"].is<const char*>()) {
                        t.source = (std::strcmp(o["target"].as<const char*>(), "in") == 0)
                                       ? CondSource::SRC_INPUT
                                       : CondSource::SRC_OUTPUT;
                    } else if (!o["conditionType"].isNull()) {
                        t.source = (o["conditionType"].as<int>() == 0)
                                       ? CondSource::SRC_INPUT
                                       : CondSource::SRC_OUTPUT;
                    }
                    if (o["metric"].is<const char*>()) {
                        t.metric = (std::strcmp(o["metric"].as<const char*>(), "current") == 0)
                                       ? CondMetric::CURRENT
                                       : CondMetric::POWER;
                    } else if (!o["conditionQuantity"].isNull()) {
                        t.metric = (o["conditionQuantity"].as<int>() == 0)
                                       ? CondMetric::CURRENT
                                       : CondMetric::POWER;
                    }
                    if (o["op"].is<const char*>()) {
                        t.compare = (std::strcmp(o["op"].as<const char*>(), "gt") == 0)
                                        ? CompareOp::GREATER_THAN
                                        : CompareOp::LESS_THAN;
                    } else if (!o["compareType"].isNull()) {
                        t.compare = (o["compareType"].as<int>() == 0)
                                        ? CompareOp::GREATER_THAN
                                        : CompareOp::LESS_THAN;
                    }
                    t.threshold = !o["value"].isNull() ? o["value"].as<float>()
                                                       : (o["conditionValue"] | 0.0f);
                    t.durationMin = !o["minutes"].isNull() ? clampU16(o["minutes"])
                                                           : static_cast<uint16_t>(o["conditionMinutes"] | 1);
                    if (!std::isfinite(t.threshold) || t.threshold < 0.0f ||
                        t.durationMin < 1 || t.durationMin > 1440) {
                        continue;
                    }
                    t.enabled       = o["enabled"] | true;
                    t.activeSinceMs = 0;
                    t.id            = nextId++;
                    cTasks.push_back(t);
                }
            }

            deps.scheduler->loadTasks(pTasks, cTasks);
            if (!deps.configStore->saveTasks(deps.scheduler->getPeriodTasks(),
                                             deps.scheduler->getCondTasks())) {
                sendError(req, 500, "Failed to save imported tasks");
                return;
            }
        }

        if (deps.postEvent) {
            AppEvent ev;
            ev.type   = AppEventType::CONFIG_CHANGED;
            ev.source = EventSource::WEB;
            deps.postEvent(ev);
        }
        sendOk(req);
    }

    void handleGetLog(AsyncWebServerRequest* req) {
        if (!checkAuth(req)) return;
        if (!deps.eventLog) {
            sendError(req, 503, "EventLog unavailable");
            return;
        }

        const int16_t tzOffsetMin = deps.netManager ? deps.netManager->getTzOffsetMin() : 480;
        const auto    entries     = deps.eventLog->getEntries(true);

        JsonDocument doc;
        JsonArray arr = doc["entries"].to<JsonArray>();
        size_t count = 0;
        for (const auto& e : entries) {
            if (count++ >= EventLog::MAX_ENTRIES) break;
            JsonObject o = arr.add<JsonObject>();
            o["seq"]       = e.seq;
            o["uptimeSec"] = e.uptimeSec;
            o["epochSec"]  = e.epochSec;

            char timeBuf[24] = "";
            if (e.epochSec > 0) {
                struct tm tmBuf {};
                if (getLocalTm(static_cast<time_t>(e.epochSec), tzOffsetMin, &tmBuf)) {
                    std::strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", &tmBuf);
                }
            }
            o["timeStr"] = timeBuf;
            o["type"]    = eventTypeToStr(static_cast<EventType>(e.type));
            o["source"]  = e.source;
            o["detail"]  = e.detail;
        }
        sendJson(req, 200, doc);
    }

    void handleDeleteLog(AsyncWebServerRequest* req) {
        if (!checkMutationAllowed(req)) return;
        if (!deps.eventLog) {
            sendError(req, 503, "EventLog unavailable");
            return;
        }
        deps.eventLog->clear(true);
        sendOk(req);
    }

    void handleGetInfo(AsyncWebServerRequest* req) {
        if (!checkAuth(req)) return;
        PsuTelemetry telem;
        WifiStatus   wifi;
        if (deps.pmbus)      telem = deps.pmbus->getTelemetry();
        if (deps.netManager) wifi  = deps.netManager->getStatus();

        JsonDocument doc;
        doc["mfrId"]       = telem.mfrValid ? telem.mfrId : "";
        doc["mfrModel"]    = telem.mfrValid ? telem.mfrModel : "";
        doc["mfrRev"]      = telem.mfrValid ? telem.mfrRevision : "";
        doc["mfrLoc"]      = telem.mfrValid ? telem.mfrLocation : "";
        doc["mfrDate"]     = telem.mfrValid ? telem.mfrDate : "";
        doc["mfrSerial"]   = telem.mfrValid ? telem.mfrSerial : "";
        doc["fw"]          = MYNOVA_FW_VERSION;
        doc["flashMb"]     = MYNOVA_FLASH_MB;
        doc["heap"]        = ESP.getFreeHeap();
        doc["rssi"]        = wifi.staConnected ? static_cast<int>(wifi.rssi) : 0;
        doc["ip"]          = wifi.staConnected ? wifi.ip : (wifi.apActive ? wifi.apIp : "");
        doc["uptime"]      = static_cast<uint64_t>(esp_timer_get_time() / 1000000LL);
        doc["resetReason"] = resetReasonToStr(static_cast<int>(esp_reset_reason()));
        sendJson(req, 200, doc);
    }

    void handleGetTasks(AsyncWebServerRequest* req) {
        if (!checkAuth(req)) return;
        if (!deps.scheduler) {
            sendError(req, 503, "Scheduler unavailable");
            return;
        }

        const auto pTasks = deps.scheduler->getPeriodTasks();
        const auto cTasks = deps.scheduler->getCondTasks();

        JsonDocument doc;
        populateTasksJson(doc.to<JsonObject>(), pTasks, cTasks);
        sendJson(req, 200, doc);
    }

    void handlePostTasks(AsyncWebServerRequest* req) {
        if (!checkMutationAllowed(req)) {
            cleanupBodyBuffer(req);
            return;
        }
        if (!deps.scheduler) {
            cleanupBodyBuffer(req);
            sendError(req, 503, "Scheduler unavailable");
            return;
        }

        JsonDocument doc;
        if (!parseRequestJson(req, doc)) return;

        const char* typeStr = doc["type"] | "period";
        const bool isCond = (std::strcmp(typeStr, "cond") == 0);

        // Toggle existing task if id > 0
        const uint32_t existingId = doc["id"] | 0u;
        if (existingId > 0) {
            const bool en = doc["enabled"] | true;
            const bool ok = isCond ? deps.scheduler->toggleCondTask(existingId, en)
                                   : deps.scheduler->togglePeriodTask(existingId, en);
            if (!ok) {
                sendError(req, 404, "Task not found or invalid");
                return;
            }
            sendOk(req);
            return;
        }

        // Create new task
        if (isCond) {
            CondSource src = CondSource::SRC_OUTPUT;
            if (doc["target"].is<const char*>()) {
                src = (std::strcmp(doc["target"].as<const char*>(), "in") == 0)
                          ? CondSource::SRC_INPUT
                          : CondSource::SRC_OUTPUT;
            } else if (!doc["conditionType"].isNull()) {
                src = (doc["conditionType"].as<int>() == 0) ? CondSource::SRC_INPUT : CondSource::SRC_OUTPUT;
            }

            CondMetric met = CondMetric::POWER;
            if (doc["metric"].is<const char*>()) {
                met = (std::strcmp(doc["metric"].as<const char*>(), "current") == 0)
                          ? CondMetric::CURRENT
                          : CondMetric::POWER;
            } else if (!doc["conditionQuantity"].isNull()) {
                met = (doc["conditionQuantity"].as<int>() == 0) ? CondMetric::CURRENT : CondMetric::POWER;
            }

            CompareOp op = CompareOp::LESS_THAN;
            if (doc["op"].is<const char*>()) {
                op = (std::strcmp(doc["op"].as<const char*>(), "gt") == 0)
                         ? CompareOp::GREATER_THAN
                         : CompareOp::LESS_THAN;
            } else if (!doc["compareType"].isNull()) {
                op = (doc["compareType"].as<int>() == 0) ? CompareOp::GREATER_THAN : CompareOp::LESS_THAN;
            }

            const float val = !doc["value"].isNull() ? doc["value"].as<float>()
                                                     : (doc["conditionValue"] | 0.0f);
            const uint16_t mins = !doc["minutes"].isNull() ? doc["minutes"].as<uint16_t>()
                                                           : static_cast<uint16_t>(doc["conditionMinutes"] | 1);
            const bool en = doc["enabled"] | true;

            const uint32_t newId = deps.scheduler->addCondTask(src, met, op, val, mins, en);
            if (newId == 0) {
                sendError(req, 400, "Invalid conditional task or limit reached");
                return;
            }
            JsonDocument resp;
            resp["ok"] = true;
            resp["id"] = newId;
            sendJson(req, 200, resp);
            return;
        }

        // Period task
        const TimeTaskType tt = !doc["taskType"].isNull() ? parseTimeTaskType(doc["taskType"])
                                                          : TimeTaskType::PERIOD;
        const uint8_t sh = doc["startHour"] | 0;
        const uint8_t sm = doc["startMinute"] | 0;
        uint8_t eh       = doc["endHour"] | 0;
        uint8_t em       = doc["endMinute"] | 0;
        if (tt == TimeTaskType::TIMER_OFF) {
            // Frontend enters single scheduled time in startHour:startMinute while Scheduler checks endHour:endMinute
            eh = sh;
            em = sm;
        }
        const RepeatType rep = !doc["repeat"].isNull() ? parseRepeatType(doc["repeat"])
                                                       : parseRepeatType(doc["repeatType"]);
        const uint8_t wd = doc["weekDays"] | static_cast<uint8_t>(WDAY_ALL);
        const bool en    = doc["enabled"] | true;

        const uint32_t newId = deps.scheduler->addPeriodTask(tt, sh, sm, eh, em, rep, wd, en);
        if (newId == 0) {
            sendError(req, 400, "Invalid period task or limit reached");
            return;
        }
        JsonDocument resp;
        resp["ok"] = true;
        resp["id"] = newId;
        sendJson(req, 200, resp);
    }

    void handleDeleteTasks(AsyncWebServerRequest* req) {
        if (!checkMutationAllowed(req)) return;
        if (!deps.scheduler) {
            sendError(req, 503, "Scheduler unavailable");
            return;
        }
        if (!req->hasParam("id")) {
            sendError(req, 400, "Missing id parameter");
            return;
        }
        const uint32_t id = static_cast<uint32_t>(req->getParam("id")->value().toInt());
        if (id == 0) {
            sendError(req, 400, "Invalid id");
            return;
        }

        bool removed = false;
        if (req->hasParam("type")) {
            const String t = req->getParam("type")->value();
            if (t == "cond") {
                removed = deps.scheduler->removeCondTask(id);
            } else {
                removed = deps.scheduler->removePeriodTask(id);
            }
        } else {
            removed = deps.scheduler->removePeriodTask(id) || deps.scheduler->removeCondTask(id);
        }

        if (!removed) {
            sendError(req, 404, "Task not found");
            return;
        }
        sendOk(req);
    }

    void handleOtaUpload(AsyncWebServerRequest* req,
                         const String& filename,
                         size_t index,
                         uint8_t* data,
                         size_t len,
                         bool final) {
        bool notifyStart = false;
        bool notifyStop  = false;

        if (index == 0) {
            LockGuard lock(mutex);

            auto* st = static_cast<OtaRequestState*>(req->_tempObject);
            if (st) {
                // Ignore any extra multipart file parts on the same request.
                return;
            }

            st = new (std::nothrow) OtaRequestState();
            if (!st) {
                return;
            }
            req->_tempObject = st;
            req->onDisconnect([this, req]() {
                bool aborted = false;
                {
                    LockGuard l(mutex);
                    auto* s = static_cast<OtaRequestState*>(req->_tempObject);
                    if (s) {
                        if (s->ownsSession && otaActive && !s->success) {
                            Update.abort();
                            otaActive = false;
                            aborted   = true;
                            Serial.println("[WebServer] OTA aborted on client disconnect");
                        }
                        s->ownsSession   = false;
                        req->_tempObject = nullptr;
                        delete s;
                    }
                }
                if (aborted) {
                    notifyOtaState(false);
                }
            });

            if (!isSameOrigin(req)) {
                st->originFailed = true;
                copyStr(st->error, sizeof(st->error), "Cross-origin request forbidden");
                return;
            }
            const AuthConfig a = auth;
            if (a.enabled && a.user[0] != '\0' && !req->authenticate(a.user, a.pass)) {
                st->authFailed = true;
                copyStr(st->error, sizeof(st->error), "Unauthorized");
                return;
            }
            if (otaActive || chunkOta.active || chunkOta.verifying) {
                // Reject only this concurrent request without touching the in-flight OTA.
                st->busy = true;
                copyStr(st->error, sizeof(st->error), "OTA already in progress");
                return;
            }
            if (len > 0 && data[0] != 0xE9) {
                copyStr(st->error, sizeof(st->error), "Invalid ESP32 firmware image header");
                return;
            }

            Serial.printf("[WebServer] OTA start: %s\n", filename.c_str());
            if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
                copyStr(st->error, sizeof(st->error), Update.errorString());
                Serial.printf("[WebServer] Update.begin failed: %s\n", st->error);
                return;
            }

            otaActive       = true;
            st->ownsSession = true;
            notifyStart     = true;
        }

        if (notifyStart) {
            notifyOtaState(true);
        }

        {
            LockGuard lock(mutex);
            auto* st = static_cast<OtaRequestState*>(req->_tempObject);
            if (!st || !st->ownsSession || st->error[0] != '\0' || !otaActive) return;

            if (len > 0) {
                if (Update.write(data, len) != len) {
                    copyStr(st->error, sizeof(st->error), Update.errorString());
                    Update.abort();
                    otaActive       = false;
                    st->ownsSession = false;
                    notifyStop      = true;
                    Serial.printf("[WebServer] Update.write failed: %s\n", st->error);
                }
            }

            if (!notifyStop && final) {
                if (Update.end(true)) {
                    st->success     = true;
                    otaActive       = false;
                    st->ownsSession = false;
                    notifyStop      = true;
                    Serial.printf("[WebServer] OTA success (%u bytes)\n",
                                  static_cast<unsigned>(index + len));
                } else {
                    copyStr(st->error, sizeof(st->error), Update.errorString());
                    otaActive       = false;
                    st->ownsSession = false;
                    notifyStop      = true;
                    Serial.printf("[WebServer] Update.end failed: %s\n", st->error);
                }
            }
        }

        if (notifyStop) {
            notifyOtaState(false);
        }
    }

    void handleOtaComplete(AsyncWebServerRequest* req) {
        bool ok         = false;
        bool originFail = false;
        bool authFail   = false;
        bool busy       = false;
        bool aborted    = false;
        char errMsg[96] = "";
        {
            LockGuard lock(mutex);
            auto* st = static_cast<OtaRequestState*>(req->_tempObject);
            if (st) {
                ok         = st->success;
                originFail = st->originFailed;
                authFail   = st->authFailed;
                busy       = st->busy;
                copyStr(errMsg, sizeof(errMsg), st->error);
                if (st->ownsSession && !ok && otaActive) {
                    Update.abort();
                    otaActive = false;
                    aborted   = true;
                }
                st->ownsSession  = false;
                req->_tempObject = nullptr;
                delete st;
            }
        }
        if (aborted) {
            notifyOtaState(false);
        }

        if (originFail || !isSameOrigin(req)) {
            sendError(req, 403, "Cross-origin request forbidden");
            return;
        }
        if (authFail || !checkAuth(req)) {
            if (authFail) {
                req->requestAuthentication(AsyncAuthType::AUTH_BASIC, AUTH_REALM);
            }
            return;
        }

        if (ok) {
            auto* resp = req->beginResponse(200, "application/json; charset=utf-8", "{\"ok\":true}");
            resp->addHeader("Connection", "close");
            resp->addHeader("Cache-Control", "no-store");
            req->send(resp);
            scheduleAction(PendingAction::REBOOT, OTA_REBOOT_DELAY_MS);
        } else if (busy) {
            sendError(req, 409, errMsg[0] ? errMsg : "OTA already in progress");
        } else {
            sendError(req, 400, errMsg[0] ? errMsg : "OTA failed");
        }
    }

    // ------------------------------------------------------------------------
    // Weak-WiFi Resumable Chunked Web OTA (/api/ota/*)
    // ------------------------------------------------------------------------
    void handleOtaStatus(AsyncWebServerRequest* req) {
        if (!checkAuth(req)) return;
        JsonDocument doc;
        {
            LockGuard lock(mutex);
            doc["active"]    = chunkOta.active;
            doc["size"]      = chunkOta.totalSize;
            doc["received"]  = chunkOta.received;
            doc["sha256"]    = chunkOta.expectedSha256;
            doc["chunkSize"] = chunkOta.chunkSize;
        }
        sendJson(req, 200, doc);
    }

    void handleOtaBegin(AsyncWebServerRequest* req) {
        if (!checkMutationAllowed(req)) {
            cleanupBodyBuffer(req);
            return;
        }
        JsonDocument doc;
        if (!parseRequestJson(req, doc)) return;

        if (doc["size"].isNull() || !doc["sha256"].is<const char*>()) {
            sendError(req, 400, "Missing size or sha256");
            return;
        }

        const long long rawSize = doc["size"].as<long long>();
        if (rawSize < static_cast<long long>(MIN_OTA_FW_SIZE)) {
            sendError(req, 400, "Firmware size must be >= 4096 bytes");
            return;
        }
        const size_t fwSize = static_cast<size_t>(rawSize);

        const char* rawSha = doc["sha256"].as<const char*>();
        if (!isValidHexString(rawSha, 64)) {
            sendError(req, 400, "Invalid sha256 (expected 64 hex chars)");
            return;
        }
        char shaLower[65];
        toLowerHex64(rawSha, shaLower);

        long reqChunk = doc["chunkSize"] | static_cast<long>(DEFAULT_OTA_CHUNK);
        if (reqChunk < static_cast<long>(MIN_OTA_CHUNK_BYTES)) {
            reqChunk = static_cast<long>(MIN_OTA_CHUNK_BYTES);
        } else if (reqChunk > static_cast<long>(MAX_OTA_CHUNK_BYTES)) {
            reqChunk = static_cast<long>(MAX_OTA_CHUNK_BYTES);
        }
        const uint32_t clampedChunk = static_cast<uint32_t>(reqChunk);

        bool     resumed       = false;
        size_t   curReceived   = 0;
        uint32_t curChunkSize  = clampedChunk;
        bool     expiredOld    = false;
        bool     freshStarted  = false;
        int      errCode       = 0;
        const char* errMsg     = nullptr;
        {
            LockGuard lock(mutex);
            const uint32_t nowMs = millis();
            if (chunkOta.active && !chunkOta.verifying &&
                (nowMs - chunkOta.lastActivityMs) >= OTA_SESSION_IDLE_TIMEOUT_MS) {
                chunkOta.reset();
                expiredOld = true;
                Serial.println("[WebServer] Expired idle chunked OTA session before begin");
            }
            if (otaActive || chunkOta.verifying) {
                errCode = 409;
                errMsg  = "OTA already in progress";
            } else {
                const esp_partition_t* nextPart = esp_ota_get_next_update_partition(nullptr);
                if (!nextPart) {
                    errCode = 500;
                    errMsg  = "No OTA update partition available";
                } else if (fwSize > nextPart->size) {
                    errCode = 400;
                    errMsg  = "Firmware exceeds OTA partition size";
                } else {
                    const bool sameSession =
                        chunkOta.active &&
                        chunkOta.part != nullptr &&
                        chunkOta.part == nextPart &&
                        chunkOta.totalSize == fwSize &&
                        strcasecmp(chunkOta.expectedSha256, shaLower) == 0;

                    if (chunkOta.active && !sameSession &&
                        (nowMs - chunkOta.lastActivityMs) < OTA_ACTIVE_HIJACK_GUARD_MS) {
                        errCode = 409;
                        errMsg  = "Another OTA upload is actively in progress";
                    } else if (sameSession) {
                        // Resume existing upload without re-erasing written sectors
                        chunkOta.chunkSize      = clampedChunk;
                        chunkOta.lastActivityMs = nowMs;
                        resumed                 = true;
                        curReceived             = chunkOta.received;
                        curChunkSize            = chunkOta.chunkSize;
                        Serial.printf("[WebServer] Chunked OTA resumed: %u/%u bytes\n",
                                      static_cast<unsigned>(curReceived),
                                      static_cast<unsigned>(fwSize));
                    } else {
                        // Fresh session: zero upfront erase (sectors erased lazily during chunk writes)
                        chunkOta.reset();
                        chunkOta.active         = true;
                        chunkOta.part           = nextPart;
                        chunkOta.totalSize      = fwSize;
                        chunkOta.received       = 0;
                        chunkOta.erasedUpTo     = 0;
                        chunkOta.chunkSize      = clampedChunk;
                        copyStr(chunkOta.expectedSha256, sizeof(chunkOta.expectedSha256), shaLower);
                        chunkOta.lastActivityMs = nowMs;
                        resumed                 = false;
                        curReceived             = 0;
                        curChunkSize            = chunkOta.chunkSize;
                        freshStarted            = true;
                        Serial.printf("[WebServer] Chunked OTA begin: size=%u part=%s chunk=%u\n",
                                      static_cast<unsigned>(fwSize),
                                      nextPart->label,
                                      static_cast<unsigned>(curChunkSize));
                    }
                }
            }
        }

        if (errCode != 0) {
            if (expiredOld) {
                notifyOtaState(false);
            }
            sendError(req, errCode, errMsg);
            return;
        }
        if (freshStarted) {
            notifyOtaState(true);
        } else if (resumed && deps.netManager) {
            deps.netManager->setOtaActive(true);
        }

        JsonDocument resp;
        resp["ok"]        = true;
        resp["resumed"]   = resumed;
        resp["received"]  = curReceived;
        resp["chunkSize"] = curChunkSize;
        sendJson(req, 200, resp);
    }

    void handleOtaChunkBody(AsyncWebServerRequest* req,
                            uint8_t* data,
                            size_t len,
                            size_t index,
                            size_t total) {
        if (index == 0) {
            cleanupOtaChunkBuffer(req);
            auto* buf = new (std::nothrow) OtaChunkBuffer();
            if (!buf) return;
            req->_tempObject = buf;
            req->onDisconnect([req]() { cleanupOtaChunkBuffer(req); });

            if (!isSameOrigin(req)) {
                buf->originFailed = true;
                return;
            }
            // Avoid allocating up to 32KB heap for unauthenticated requests
            const AuthConfig a = getAuthSnapshot();
            if (a.enabled && a.user[0] != '\0' && !req->authenticate(a.user, a.pass)) {
                buf->authFailed = true;
                return;
            }

            // Reject before heap allocation if no active chunked OTA session is ready
            {
                LockGuard lock(mutex);
                if (!chunkOta.active || !chunkOta.part) {
                    buf->noSession = true;
                    return;
                }
                if (chunkOta.verifying) {
                    buf->verifying = true;
                    return;
                }
            }

            if (total > MAX_OTA_CHUNK_BYTES) {
                buf->overflow = true;
                return;
            }
            const size_t allocSize = (total > 0) ? total : MAX_OTA_CHUNK_BYTES;
            buf->exactSize = (total > 0);
            buf->capacity  = allocSize;
            buf->data      = new (std::nothrow) uint8_t[allocSize];
            if (!buf->data) {
                buf->allocErr = true;
                return;
            }
        }

        auto* buf = static_cast<OtaChunkBuffer*>(req->_tempObject);
        if (!buf || buf->originFailed || buf->authFailed || buf->noSession || buf->verifying ||
            buf->overflow || buf->allocErr || !buf->data) {
            return;
        }

        if (index > buf->capacity || len > buf->capacity - index) {
            buf->overflow = true;
            return;
        }
        if (len > 0) {
            std::memcpy(buf->data + index, data, len);
            if (index + len > buf->length) {
                buf->length = index + len;
            }
        }
    }

    void handleOtaChunk(AsyncWebServerRequest* req) {
        // Take ownership immediately so onDisconnect cannot double-free
        auto* rawBuf = static_cast<OtaChunkBuffer*>(req->_tempObject);
        req->_tempObject = nullptr;
        std::unique_ptr<OtaChunkBuffer> buf(rawBuf);

        if ((buf && buf->originFailed) || !isSameOrigin(req)) {
            sendError(req, 403, "Cross-origin request forbidden");
            return;
        }
        if ((buf && buf->authFailed) || !checkAuth(req)) {
            if (buf && buf->authFailed) {
                req->requestAuthentication(AsyncAuthType::AUTH_BASIC, AUTH_REALM);
            }
            return;
        }
        if (buf && buf->noSession) {
            sendError(req, 400, "No active OTA session");
            return;
        }
        if (buf && buf->verifying) {
            sendError(req, 409, "OTA verification in progress");
            return;
        }

        if (!buf || buf->length == 0) {
            sendError(req, 400, "Empty chunk body");
            return;
        }
        if (buf->overflow) {
            sendError(req, 413, "Chunk too large");
            return;
        }
        if (buf->allocErr || !buf->data) {
            sendError(req, 500, "Out of memory");
            return;
        }
        if (buf->exactSize && buf->length != buf->capacity) {
            sendError(req, 400, "Incomplete chunk body");
            return;
        }

        if (!req->hasParam("offset") || !req->hasParam("crc32")) {
            sendError(req, 400, "Missing offset or crc32");
            return;
        }
        size_t offset = 0;
        uint32_t expectedCrc = 0;
        if (!parseSizeStrict(req->getParam("offset")->value().c_str(), offset) ||
            !parseHexU32(req->getParam("crc32")->value().c_str(), expectedCrc)) {
            sendError(req, 400, "Invalid offset or crc32");
            return;
        }

        const uint32_t actualCrc = esp_rom_crc32_le(0, buf->data, static_cast<uint32_t>(buf->length));

        bool sessionReset = false;
        int  resetErrCode = 0;
        const char* resetErrMsg = nullptr;
        {
            LockGuard lock(mutex);
            if (!chunkOta.active || !chunkOta.part) {
                sendError(req, 400, "No active OTA session");
                return;
            }
            if (chunkOta.verifying) {
                sendError(req, 409, "OTA verification in progress");
                return;
            }

            if (offset > chunkOta.received) {
                JsonDocument errDoc;
                errDoc["ok"]       = false;
                errDoc["error"]    = "offset mismatch";
                errDoc["expected"] = chunkOta.received;
                sendJson(req, 409, errDoc);
                return;
            }

            if (actualCrc != expectedCrc) {
                JsonDocument errDoc;
                errDoc["ok"]       = false;
                errDoc["error"]    = "crc mismatch";
                errDoc["expected"] = chunkOta.received;
                sendJson(req, 400, errDoc);
                return;
            }

            if (offset < chunkOta.received) {
                if (buf->length <= chunkOta.received - offset) {
                    // Idempotent retry after ACK was lost on weak WiFi
                    chunkOta.lastActivityMs = millis();
                    JsonDocument dupDoc;
                    dupDoc["ok"]        = true;
                    dupDoc["received"]  = chunkOta.received;
                    dupDoc["duplicate"] = true;
                    sendJson(req, 200, dupDoc);
                    return;
                }
                JsonDocument errDoc;
                errDoc["ok"]       = false;
                errDoc["error"]    = "offset mismatch";
                errDoc["expected"] = chunkOta.received;
                sendJson(req, 409, errDoc);
                return;
            }

            // offset == chunkOta.received
            if (offset == 0 && (buf->length < 1 || buf->data[0] != 0xE9)) {
                chunkOta.reset();
                sessionReset = true;
                resetErrCode = 400;
                resetErrMsg  = "Invalid ESP32 firmware image header";
            } else if (offset > chunkOta.totalSize || buf->length > chunkOta.totalSize - offset) {
                sendError(req, 400, "Chunk exceeds firmware size");
                return;
            } else {
                const size_t writeEnd = offset + buf->length;
                if (writeEnd > chunkOta.erasedUpTo) {
                    const size_t eraseStart = chunkOta.erasedUpTo;
                    const size_t eraseEnd   = (writeEnd + FLASH_SECTOR_SIZE - 1) & ~(FLASH_SECTOR_SIZE - 1);
                    if (eraseEnd > chunkOta.part->size) {
                        chunkOta.reset();
                        sessionReset = true;
                        resetErrCode = 400;
                        resetErrMsg  = "Erase exceeds OTA partition size";
                    } else {
                        const size_t eraseLen = eraseEnd - eraseStart;
                        const esp_err_t err   = esp_partition_erase_range(chunkOta.part, eraseStart, eraseLen);
                        if (err != ESP_OK) {
                            Serial.printf("[WebServer] Chunked OTA erase failed at 0x%x (err=%d)\n",
                                          static_cast<unsigned>(eraseStart), static_cast<int>(err));
                            sendError(req, 500, "Flash erase failed");
                            return;
                        }
                        chunkOta.erasedUpTo = eraseEnd;
                    }
                }

                if (!sessionReset) {
                    const esp_err_t wErr = esp_partition_write(chunkOta.part, offset, buf->data, buf->length);
                    if (wErr != ESP_OK) {
                        Serial.printf("[WebServer] Chunked OTA write failed at 0x%x (err=%d)\n",
                                      static_cast<unsigned>(offset), static_cast<int>(wErr));
                        chunkOta.reset();
                        sessionReset = true;
                        resetErrCode = 500;
                        resetErrMsg  = "Flash write failed";
                    } else {
                        chunkOta.received       = writeEnd;
                        chunkOta.lastActivityMs = millis();

                        JsonDocument okDoc;
                        okDoc["ok"]       = true;
                        okDoc["received"] = chunkOta.received;
                        sendJson(req, 200, okDoc);
                        return;
                    }
                }
            }
        }

        if (sessionReset) {
            notifyOtaState(false);
            sendError(req, resetErrCode, resetErrMsg);
        }
    }

    void handleOtaFinish(AsyncWebServerRequest* req) {
        cleanupBodyBuffer(req);
        if (!checkMutationAllowed(req)) return;

        const esp_partition_t* part = nullptr;
        size_t                 totalSize = 0;
        char                   expectedSha[65] = "";
        {
            LockGuard lock(mutex);
            if (!chunkOta.active || !chunkOta.part) {
                sendError(req, 400, "No active OTA session");
                return;
            }
            if (chunkOta.verifying) {
                sendError(req, 409, "OTA verification already in progress");
                return;
            }
            if (chunkOta.received != chunkOta.totalSize) {
                JsonDocument errDoc;
                errDoc["ok"]       = false;
                errDoc["error"]    = "Upload incomplete";
                errDoc["received"] = chunkOta.received;
                errDoc["size"]     = chunkOta.totalSize;
                sendJson(req, 400, errDoc);
                return;
            }
            chunkOta.verifying = true;
            part               = chunkOta.part;
            totalSize          = chunkOta.totalSize;
            copyStr(expectedSha, sizeof(expectedSha), chunkOta.expectedSha256);
        }

        // Read back full flash image & compute SHA-256 outside mutex (~120ms for 1.4MB)
        char actualSha[65] = "";
        const bool hashed = computePartitionSha256(part, totalSize, actualSha);

        int         errCode = 0;
        const char* errMsg  = nullptr;
        {
            LockGuard lock(mutex);
            if (!hashed) {
                chunkOta.reset();
                errCode = 500;
                errMsg  = "Failed to read flash for SHA-256 verification";
            } else if (strcasecmp(actualSha, expectedSha) != 0) {
                Serial.printf("[WebServer] Chunked OTA SHA-256 mismatch: got=%.16s... exp=%.16s...\n",
                              actualSha, expectedSha);
                chunkOta.reset();
                errCode = 400;
                errMsg  = "sha256 mismatch";
            } else {
                const esp_err_t bootErr = esp_ota_set_boot_partition(part);
                chunkOta.reset();
                if (bootErr != ESP_OK) {
                    Serial.printf("[WebServer] esp_ota_set_boot_partition failed (err=%d)\n",
                                  static_cast<int>(bootErr));
                    errCode = 500;
                    errMsg  = "Failed to activate OTA boot partition";
                }
            }
        }

        notifyOtaState(false);

        if (errCode != 0) {
            sendError(req, errCode, errMsg);
            return;
        }

        Serial.printf("[WebServer] Chunked OTA verified (SHA-256 OK, %u bytes) -> rebooting\n",
                      static_cast<unsigned>(totalSize));
        auto* resp = req->beginResponse(200, "application/json; charset=utf-8",
                                        "{\"ok\":true,\"rebooting\":true}");
        resp->addHeader("Connection", "close");
        resp->addHeader("Cache-Control", "no-store");
        req->send(resp);
        scheduleAction(PendingAction::REBOOT, OTA_REBOOT_DELAY_MS);
    }

    void handleOtaAbort(AsyncWebServerRequest* req) {
        cleanupBodyBuffer(req);
        if (!checkMutationAllowed(req)) return;
        bool wasActive = false;
        {
            LockGuard lock(mutex);
            if (chunkOta.verifying) {
                sendError(req, 409, "OTA verification in progress");
                return;
            }
            wasActive = chunkOta.active;
            chunkOta.reset();
        }
        if (wasActive) {
            notifyOtaState(false);
        }
        Serial.println("[WebServer] Chunked OTA session aborted");
        sendOk(req);
    }
};

WebServer::WebServer() : _impl(new Impl()) {}

WebServer::~WebServer() {
    if (_impl) {
        if (_impl->started) {
            _impl->events.close();
            _impl->server.end();
            _impl->started = false;
        }
        delete _impl;
        _impl = nullptr;
    }
}

bool WebServer::begin(const WebServerDeps& deps) {
    _impl->deps = deps;
    {
        LockGuard lock(_impl->mutex);
        if (deps.configStore) {
            _impl->auth = deps.configStore->getConfig().auth;
        }
    }

    // SSE /api/events: enforce thread-safe Basic Auth (with unified AUTH_REALM and empty-pass
    // safety) and hard client cap BEFORE AsyncEventSourceClient is constructed (prevents permanent
    // client leak & off-by-one cap in ESPAsyncWebServer::_addClient).
    _impl->events.addMiddleware([this](AsyncWebServerRequest* req, ArMiddlewareNext next) {
        if (!_impl->checkAuth(req)) {
            return;
        }
        if (_impl->events.count() >= MAX_SSE_CLIENTS) {
            auto* resp = req->beginResponse(503, "application/json; charset=utf-8",
                                            "{\"ok\":false,\"error\":\"Too many SSE clients\"}");
            resp->addHeader("Cache-Control", "no-store");
            resp->addHeader("Retry-After", "5");
            req->send(resp);
            return;
        }
        next();
    });

    // Send immediate telemetry snapshot upon SSE connect
    _impl->events.onConnect([this](AsyncEventSourceClient* client) {
        if (!client) return;
        String snap = _impl->buildLiveTelemetryString();
        client->send(snap.c_str(), "telemetry", millis(), 3000);
    });
    _impl->server.addHandler(&_impl->events);

    // GET / (PROGMEM gzipped single-file Web UI + ETag 304)
    _impl->server.on("/", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_impl->checkAuth(req)) return;
#if MYNOVA_HAS_WEB_ASSETS
        if (req->hasHeader("If-None-Match")) {
            const String inm = req->header("If-None-Match");
            if (inm == WEB_INDEX_ETAG || inm.indexOf(WEB_INDEX_ETAG) >= 0) {
                auto* resp = req->beginResponse(304);
                resp->addHeader("ETag", WEB_INDEX_ETAG);
                resp->addHeader("Cache-Control", "no-cache");
                req->send(resp);
                return;
            }
        }
        auto* resp = req->beginResponse(200, "text/html; charset=utf-8",
                                        WEB_INDEX_HTML_GZ, WEB_INDEX_HTML_GZ_LEN);
        resp->addHeader("Content-Encoding", "gzip");
        resp->addHeader("ETag", WEB_INDEX_ETAG);
        resp->addHeader("Cache-Control", "no-cache");
        req->send(resp);
#else
        (void)WEB_INDEX_ETAG;
        (void)WEB_INDEX_HTML_GZ_LEN;
        (void)WEB_INDEX_HTML_GZ;
        req->send(200, "text/plain", "MYNOVA SmartPower v" MYNOVA_FW_VERSION);
#endif
    });

    // GET /api/telemetry
    _impl->server.on("/api/telemetry", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_impl->checkAuth(req)) return;
        String out = _impl->buildLiveTelemetryString();
        auto* resp = req->beginResponse(200, "application/json; charset=utf-8", out);
        resp->addHeader("Cache-Control", "no-store");
        req->send(resp);
    });

    // GET /api/info
    _impl->server.on("/api/info", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _impl->handleGetInfo(req);
    });

    // GET /api/config/export & POST /api/config/import (register before /api/config)
    _impl->server.on("/api/config/export", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _impl->handleGetConfigExport(req);
    });
    _impl->server.on(
        "/api/config/import", HTTP_POST,
        [this](AsyncWebServerRequest* req) { _impl->handlePostConfigImport(req); },
        nullptr, accumulateJsonBody);

    // GET /api/config & POST /api/config
    _impl->server.on("/api/config", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _impl->handleGetConfig(req);
    });
    _impl->server.on(
        "/api/config", HTTP_POST,
        [this](AsyncWebServerRequest* req) { _impl->handlePostConfig(req); },
        nullptr, accumulateJsonBody);

    // POST /api/power {on}
    _impl->server.on(
        "/api/power", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            if (!_impl->checkMutationAllowed(req)) { cleanupBodyBuffer(req); return; }
            JsonDocument doc;
            if (!parseRequestJson(req, doc)) return;
            if (doc["on"].isNull()) {
                sendError(req, 400, "Missing 'on' field");
                return;
            }
            const bool turnOn = doc["on"].as<bool>();
            if (turnOn && _impl->deps.pmbus && _impl->deps.pmbus->isSafetyLatched()) {
                const PsuTelemetry t = _impl->deps.pmbus->getTelemetry();
                JsonDocument errDoc;
                errDoc["ok"]     = false;
                errDoc["error"]  = "safety latched";
                errDoc["reason"] = t.safetyTripReason;
                sendJson(req, 409, errDoc);
                return;
            }
            if (_impl->deps.postEvent) {
                AppEvent ev;
                ev.type   = AppEventType::POWER_SET;
                ev.arg1   = turnOn ? 1 : 0;
                ev.source = EventSource::WEB;
                _impl->deps.postEvent(ev);
            }
            sendOk(req);
        },
        nullptr, accumulateJsonBody);

    // POST /api/safety/unlatch
    _impl->server.on(
        "/api/safety/unlatch", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            cleanupBodyBuffer(req);
            if (!_impl->checkMutationAllowed(req)) return;
            if (_impl->deps.postEvent) {
                AppEvent ev;
                ev.type   = AppEventType::SAFETY_UNLATCH;
                ev.source = EventSource::WEB;
                _impl->deps.postEvent(ev);
            }
            sendOk(req);
        },
        nullptr, accumulateJsonBody);

    // GET /api/log & DELETE /api/log
    _impl->server.on("/api/log", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _impl->handleGetLog(req);
    });
    _impl->server.on("/api/log", HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        _impl->handleDeleteLog(req);
    });

    // POST /api/fan {pct}
    _impl->server.on(
        "/api/fan", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            if (!_impl->checkMutationAllowed(req)) { cleanupBodyBuffer(req); return; }
            JsonDocument doc;
            if (!parseRequestJson(req, doc)) return;
            if (doc["pct"].isNull()) {
                sendError(req, 400, "Missing 'pct' field");
                return;
            }
            int pct = doc["pct"].as<int>();
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            if (_impl->deps.postEvent) {
                AppEvent ev;
                ev.type   = AppEventType::FAN_SET;
                ev.arg1   = pct;
                ev.source = EventSource::WEB;
                _impl->deps.postEvent(ev);
            }
            sendOk(req);
        },
        nullptr, accumulateJsonBody);

    // POST /api/countdown {minutes}
    _impl->server.on(
        "/api/countdown", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            if (!_impl->checkMutationAllowed(req)) { cleanupBodyBuffer(req); return; }
            JsonDocument doc;
            if (!parseRequestJson(req, doc)) return;
            uint32_t seconds = 0;
            if (!doc["minutes"].isNull()) {
                int mins = doc["minutes"].as<int>();
                if (mins < 0) mins = 0;
                if (mins > 1440) mins = 1440;
                seconds = static_cast<uint32_t>(mins) * 60UL;
            } else if (!doc["seconds"].isNull()) {
                int sec = doc["seconds"].as<int>();
                if (sec < 0) sec = 0;
                if (sec > 86400) sec = 86400;
                seconds = static_cast<uint32_t>(sec);
            } else {
                sendError(req, 400, "Missing 'minutes' field");
                return;
            }
            if (_impl->deps.postEvent) {
                AppEvent ev;
                ev.type   = AppEventType::COUNTDOWN_SET;
                ev.arg3   = seconds;
                ev.source = EventSource::WEB;
                _impl->deps.postEvent(ev);
            }
            sendOk(req);
        },
        nullptr, accumulateJsonBody);

    // POST /api/display {on?, brightness?}
    _impl->server.on(
        "/api/display", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            if (!_impl->checkMutationAllowed(req)) { cleanupBodyBuffer(req); return; }
            JsonDocument doc;
            if (!parseRequestJson(req, doc)) return;
            AppEvent ev;
            ev.type   = AppEventType::DISPLAY_SET;
            ev.source = EventSource::WEB;
            ev.arg1   = doc["on"].isNull() ? -1 : (doc["on"].as<bool>() ? 1 : 0);
            if (!doc["brightness"].isNull()) {
                int bri = doc["brightness"].as<int>();
                if (bri < 0) bri = 0;
                if (bri > 100) bri = 100;
                ev.arg3 = static_cast<uint32_t>(bri);
            } else {
                ev.arg3 = 255u;  // >100 = unchanged per AppTypes.h & main.cpp
            }
            if (_impl->deps.postEvent) {
                _impl->deps.postEvent(ev);
            }
            sendOk(req);
        },
        nullptr, accumulateJsonBody);

    // POST /api/energy/reset
    _impl->server.on(
        "/api/energy/reset", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            cleanupBodyBuffer(req);
            if (!_impl->checkMutationAllowed(req)) return;
            if (_impl->deps.postEvent) {
                AppEvent ev;
                ev.type   = AppEventType::ENERGY_RESET;
                ev.source = EventSource::WEB;
                _impl->deps.postEvent(ev);
            }
            sendOk(req);
        },
        nullptr, accumulateJsonBody);

    // POST /api/faults/clear
    _impl->server.on(
        "/api/faults/clear", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            cleanupBodyBuffer(req);
            if (!_impl->checkMutationAllowed(req)) return;
            if (_impl->deps.postEvent) {
                AppEvent ev;
                ev.type   = AppEventType::FAULT_CLEAR;
                ev.source = EventSource::WEB;
                _impl->deps.postEvent(ev);
            }
            sendOk(req);
        },
        nullptr, accumulateJsonBody);

    // GET /api/wifi/scan
    _impl->server.on("/api/wifi/scan", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_impl->checkAuth(req)) return;
        if (!_impl->deps.netManager) {
            sendError(req, 503, "NetManager unavailable");
            return;
        }
        String res = _impl->deps.netManager->scanNetworksJson();
        auto* resp = req->beginResponse(200, "application/json; charset=utf-8", res);
        resp->addHeader("Cache-Control", "no-store");
        req->send(resp);
    });

    // POST /api/time/sync
    _impl->server.on(
        "/api/time/sync", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            cleanupBodyBuffer(req);
            if (!_impl->checkMutationAllowed(req)) return;
            if (!_impl->deps.netManager) {
                sendError(req, 503, "NetManager unavailable");
                return;
            }
            _impl->deps.netManager->triggerTimeSync();
            const bool synced = _impl->deps.netManager->isTimeSynced();
            char timeStr[24] = "";
            if (synced) {
                _impl->deps.netManager->getFormattedTime(timeStr, sizeof(timeStr));
            }
            JsonDocument doc;
            doc["ok"]         = true;
            doc["timeSynced"] = synced;
            doc["timeStr"]    = synced ? timeStr : "";
            sendJson(req, 200, doc);
        },
        nullptr, accumulateJsonBody);

    // GET / POST / DELETE /api/tasks
    _impl->server.on("/api/tasks", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _impl->handleGetTasks(req);
    });
    _impl->server.on(
        "/api/tasks", HTTP_POST,
        [this](AsyncWebServerRequest* req) { _impl->handlePostTasks(req); },
        nullptr, accumulateJsonBody);
    _impl->server.on("/api/tasks", HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        _impl->handleDeleteTasks(req);
    });

    // Weak-WiFi Resumable Chunked Web OTA (/api/ota/*)
    _impl->server.on("/api/ota/status", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _impl->handleOtaStatus(req);
    });
    _impl->server.on(
        "/api/ota/begin", HTTP_POST,
        [this](AsyncWebServerRequest* req) { _impl->handleOtaBegin(req); },
        nullptr, accumulateJsonBody);
    _impl->server.on(
        "/api/ota/chunk", HTTP_POST,
        [this](AsyncWebServerRequest* req) { _impl->handleOtaChunk(req); },
        nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
            _impl->handleOtaChunkBody(req, data, len, index, total);
        });
    _impl->server.on(
        "/api/ota/finish", HTTP_POST,
        [this](AsyncWebServerRequest* req) { _impl->handleOtaFinish(req); },
        nullptr, accumulateJsonBody);
    _impl->server.on(
        "/api/ota/abort", HTTP_POST,
        [this](AsyncWebServerRequest* req) { _impl->handleOtaAbort(req); },
        nullptr, accumulateJsonBody);

    // POST /api/ota (legacy multipart streaming firmware upload for curl/direct upload)
    _impl->server.on(
        "/api/ota", HTTP_POST,
        [this](AsyncWebServerRequest* req) { _impl->handleOtaComplete(req); },
        [this](AsyncWebServerRequest* req, const String& filename, size_t index,
               uint8_t* data, size_t len, bool final) {
            _impl->handleOtaUpload(req, filename, index, data, len, final);
        });

    // POST /api/reboot
    _impl->server.on(
        "/api/reboot", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            cleanupBodyBuffer(req);
            if (!_impl->checkMutationAllowed(req)) return;
            sendOk(req);
            _impl->scheduleAction(PendingAction::REBOOT, ACTION_DELAY_MS);
        },
        nullptr, accumulateJsonBody);

    // POST /api/factory-reset
    _impl->server.on(
        "/api/factory-reset", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            cleanupBodyBuffer(req);
            if (!_impl->checkMutationAllowed(req)) return;
            sendOk(req);
            _impl->scheduleAction(PendingAction::FACTORY_RESET, ACTION_DELAY_MS);
        },
        nullptr, accumulateJsonBody);

    // NotFound: reject cross-origin OPTIONS preflight, 404 JSON for /api/*, captive portal redirect when AP active
    _impl->server.onNotFound([this](AsyncWebServerRequest* req) {
        if (req->method() == HTTP_OPTIONS) {
            sendError(req, 403, "Cross-origin preflight not allowed");
            return;
        }
        if (req->url().startsWith("/api/")) {
            sendError(req, 404, "Endpoint not found");
            return;
        }
        if (_impl->deps.netManager) {
            const WifiStatus ws = _impl->deps.netManager->getStatus();
            if (ws.apActive) {
                String target = "http://";
                target += (ws.apIp[0] != '\0') ? ws.apIp : "10.0.10.1";
                target += "/";
                req->redirect(target);
                return;
            }
        }
        req->redirect("/");
    });

    _impl->server.begin();
    _impl->started = true;
    Serial.println("[WebServer] Started on port 80 (PROGMEM gzip + SSE + OTA)");
    return true;
}

void WebServer::applyAuthConfig(const AuthConfig& auth) {
    bool shouldCloseSse = false;
    {
        LockGuard lock(_impl->mutex);
        const bool changed = (_impl->auth != auth);
        if (changed && auth.enabled) {
            // Revoke existing SSE streams whenever auth is enabled or credentials change
            shouldCloseSse = true;
        }
        _impl->auth = auth;
    }
    if (shouldCloseSse && _impl->started) {
        _impl->events.close();
    }
}

void WebServer::broadcastTelemetry(const PsuTelemetry& telem,
                                   const DisplayStatus& disp,
                                   const WifiStatus& wifi,
                                   const MqttStatus& mqtt,
                                   uint32_t countdownSec,
                                   ArmState armState,
                                   uint32_t armCutoffRemainSec) {
    if (!_impl->started || _impl->events.count() == 0) return;

    // Backpressure guard: skip frame if slow/zombie weak-WiFi SSE clients are backed up
    if (_impl->events.avgPacketsWaiting() > MAX_SSE_QUEUE_DEPTH) {
        return;
    }

    bool timeSynced = false;
    char timeStr[24] = "";
    if (_impl->deps.netManager) {
        timeSynced = _impl->deps.netManager->isTimeSynced();
        if (timeSynced) {
            _impl->deps.netManager->getFormattedTime(timeStr, sizeof(timeStr));
        }
    }

    float price = 0.60f;
    if (_impl->deps.configStore) {
        price = _impl->deps.configStore->getConfig().electricityPrice;
    }

    JsonDocument doc;
    buildTelemetryJson(doc, telem, disp, wifi, mqtt, countdownSec, timeSynced, timeStr,
                       armState, armCutoffRemainSec, price);

    // Serialize into fixed stack buffer to eliminate 1 Hz heap String reallocations
    char buf[1408];
    const size_t n = serializeJson(doc, buf, sizeof(buf));
    if (n > 0 && n < sizeof(buf)) {
        _impl->events.send(buf, "telemetry", millis());
    } else {
        String payload;
        serializeJson(doc, payload);
        _impl->events.send(payload.c_str(), "telemetry", millis());
    }
}

void WebServer::loop() {
    if (!_impl->started) return;

    PendingAction actionToRun = PendingAction::NONE;
    bool          otaExpired  = false;
    {
        LockGuard lock(_impl->mutex);
        const uint32_t nowMs = millis();
        if (_impl->pendingAction != PendingAction::NONE &&
            static_cast<int32_t>(nowMs - _impl->pendingActionAtMs) >= 0) {
            actionToRun = _impl->pendingAction;
            _impl->pendingAction = PendingAction::NONE;
        }
        if (_impl->chunkOta.active && !_impl->chunkOta.verifying &&
            (nowMs - _impl->chunkOta.lastActivityMs) >= OTA_SESSION_IDLE_TIMEOUT_MS) {
            _impl->chunkOta.reset();
            otaExpired = true;
        }
    }
    if (otaExpired) {
        _impl->notifyOtaState(false);
        Serial.println("[WebServer] Chunked OTA session expired after 10 min idle");
    }

    if (actionToRun == PendingAction::REBOOT) {
        if (_impl->deps.postEvent) {
            AppEvent ev;
            ev.type   = AppEventType::REBOOT;
            ev.source = EventSource::WEB;
            _impl->deps.postEvent(ev);
        } else {
            ESP.restart();
        }
    } else if (actionToRun == PendingAction::FACTORY_RESET) {
        if (_impl->deps.postEvent) {
            AppEvent ev;
            ev.type   = AppEventType::FACTORY_RESET;
            ev.source = EventSource::WEB;
            _impl->deps.postEvent(ev);
        }
    }
}

size_t WebServer::getSseClientCount() const {
    return _impl->started ? _impl->events.count() : 0;
}

}  // namespace mynova
