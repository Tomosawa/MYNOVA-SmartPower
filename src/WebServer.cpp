#include "WebServer.h"
#include "LogBuffer.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <Update.h>
#include <WiFi.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <esp_app_format.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_rom_crc.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <mbedtls/base64.h>
#include <mbedtls/build_info.h>
#if MBEDTLS_VERSION_MAJOR >= 4
#include <psa/crypto.h>
#else
#include <mbedtls/sha256.h>
#endif
#include <memory>
#include <new>
#include <strings.h>
#include <vector>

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
constexpr uint32_t RESCUE_ACTION_DELAY_MS      = 800UL;
constexpr const char* AUTH_REALM       = "MYNOVA SmartPower";

bool hasFactoryRescuePartition() {
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                    ESP_PARTITION_SUBTYPE_APP_FACTORY,
                                    nullptr) != nullptr;
}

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
    dObj["lang"]       = (disp.lang == DisplayLang::EN) ? "en" : "zh";

    JsonObject wObj = doc["wifi"].to<JsonObject>();
    wObj["rssi"]     = wifi.staConnected ? static_cast<int>(wifi.rssi) : 0;
    wObj["ip"]       = wifi.staConnected ? wifi.ip : (wifi.apActive ? wifi.apIp : "");
    wObj["sta"]      = wifi.staConnected;
    wObj["ap"]       = wifi.apActive;
    wObj["ssid"]     = wifi.ssid;
    wObj["apSsid"]   = wifi.apSsid;
    wObj["hostname"] = wifi.hostname;
    wObj["bssid"]    = wifi.staConnected ? wifi.bssid : "";
    wObj["channel"]  = wifi.staConnected ? static_cast<int>(wifi.channel) : 0;

    JsonObject mObj = doc["mqtt"].to<JsonObject>();
    mObj["enabled"]   = mqtt.enabled;
    mObj["connected"] = mqtt.connected;

    char chipSn[12] = "";
    ConfigStore::getShortSn(chipSn, sizeof(chipSn), false);
    JsonObject sObj = doc["sys"].to<JsonObject>();
    sObj["fw"]          = MYNOVA_FW_VERSION;
    sObj["sn"]          = chipSn;
    sObj["flashMb"]     = MYNOVA_FLASH_MB;
    sObj["heap"]        = ESP.getFreeHeap();
    sObj["uptime"]      = static_cast<uint64_t>(esp_timer_get_time() / 1000000LL);
    sObj["resetReason"] = resetReasonToStr(static_cast<int>(esp_reset_reason()));
    sObj["hasRescue"]   = hasFactoryRescuePartition();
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
    OTA_REBOOT,
    FACTORY_RESET,
    BOOT_RESCUE
};

constexpr size_t OTA_HEADER_CAPTURE_LEN =
    sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t);

struct OtaRequestState {
    bool    ownsSession     = false;
    bool    success         = false;
    bool    authFailed      = false;
    bool    originFailed    = false;
    bool    busy            = false;
    int     errorCode       = 400;
    char    error[96]       = "";
    uint8_t headerBuf[OTA_HEADER_CAPTURE_LEN] = {};
    size_t  headerCaptured  = 0;
    bool    headerValidated = false;
};

struct OtaChunkBuffer {
    uint8_t* data            = nullptr;
    size_t   capacity        = 0;
    size_t   length          = 0;
    bool     exactSize       = true;
    bool     overflow        = false;
    bool     allocErr        = false;
    bool     authFailed      = false;
    bool     originFailed    = false;
    bool     noSession       = false;
    bool     verifying       = false;
    bool     busy            = false;
    bool     holdsFlightLock = false;

    ~OtaChunkBuffer() {
        delete[] data;
        data = nullptr;
    }
};

// Constant-time byte comparison of two exact strings (avoids early-exit timing oracle)
bool constantTimeEqual(const char* a, size_t aLen, const char* b, size_t bLen) {
    if (!a || !b) return false;
    uint8_t diff = (aLen != bLen) ? 1u : 0u;
    for (size_t i = 0; i < bLen; ++i) {
        const uint8_t ca = (aLen > 0) ? static_cast<uint8_t>(a[i < aLen ? i : 0]) : 0u;
        const uint8_t cb = static_cast<uint8_t>(b[i]);
        diff |= static_cast<uint8_t>(ca ^ cb);
    }
    return diff == 0;
}

// Strict RFC 7617 HTTP Basic Auth verifier with exact case-sensitive, constant-time Base64 comparison.
// Replaces ESPAsyncWebServer's req->authenticate() which uses case-insensitive Base64 matching.
bool verifyBasicAuthHeader(const AsyncWebServerRequest* req, const AuthConfig& a) {
    if (!a.enabled || a.user[0] == '\0') {
        return true;
    }
    if (!req || !req->hasHeader("Authorization")) {
        return false;
    }

    const String hdr = req->header("Authorization");
    if (hdr.length() < 6) {
        return false;
    }
    const char* s = hdr.c_str();
    if (strncasecmp(s, "Basic", 5) != 0 || s[5] != ' ') {
        return false;
    }

    const char* token = s + 6;
    while (*token == ' ') {
        ++token;
    }
    size_t tokenLen = std::strlen(token);
    while (tokenLen > 0 && (token[tokenLen - 1] == ' ' || token[tokenLen - 1] == '\t')) {
        --tokenLen;
    }
    if (tokenLen == 0) {
        return false;
    }

    char plain[sizeof(a.user) + sizeof(a.pass) + 2];
    const int plainLen = std::snprintf(plain, sizeof(plain), "%s:%s", a.user, a.pass);
    if (plainLen <= 0 || static_cast<size_t>(plainLen) >= sizeof(plain)) {
        return false;
    }

    unsigned char expectedB64[160];
    size_t expectedLen = 0;
    const int rc = mbedtls_base64_encode(expectedB64, sizeof(expectedB64), &expectedLen,
                                         reinterpret_cast<const unsigned char*>(plain),
                                         static_cast<size_t>(plainLen));
    volatile char* pWipe = plain;
    for (size_t i = 0; i < sizeof(plain); ++i) {
        pWipe[i] = 0;
    }
    if (rc != 0 || expectedLen == 0) {
        return false;
    }

    const bool ok = constantTimeEqual(token, tokenLen,
                                      reinterpret_cast<const char*>(expectedB64), expectedLen);
    volatile unsigned char* bWipe = expectedB64;
    for (size_t i = 0; i < sizeof(expectedB64); ++i) {
        bWipe[i] = 0;
    }
    return ok;
}

bool isRunningOtaPendingVerify() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (!running) return false;
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    return (esp_ota_get_state_partition(running, &st) == ESP_OK &&
            st == ESP_OTA_IMG_PENDING_VERIFY);
}

uint32_t decodeImageFlashSizeBytes(uint8_t spiSize) {
    if (spiSize >= ESP_IMAGE_FLASH_SIZE_MAX) {
        return UINT32_MAX;
    }
    return (1UL << (20u + spiSize));
}

bool validateOtaImageHeaderBytes(const uint8_t* data, size_t len, const char*& errMsg) {
    if (!data || len < 1 || data[0] != ESP_IMAGE_HEADER_MAGIC) {
        errMsg = "Invalid ESP32 firmware image header";
        return false;
    }
    if (len >= sizeof(esp_image_header_t)) {
        esp_image_header_t hdr{};
        std::memcpy(&hdr, data, sizeof(hdr));
        if (hdr.magic != ESP_IMAGE_HEADER_MAGIC) {
            errMsg = "Invalid ESP32 firmware image header";
            return false;
        }
        if (static_cast<uint16_t>(hdr.chip_id) != CONFIG_IDF_FIRMWARE_CHIP_ID) {
            errMsg = "Firmware chip ID mismatch (expected ESP32-S3)";
            return false;
        }
        const uint32_t imgFlashBytes = decodeImageFlashSizeBytes(hdr.spi_size);
        if (imgFlashBytes == 0 || imgFlashBytes > ESP.getFlashChipSize()) {
            errMsg = "Firmware flash size exceeds device flash";
            return false;
        }
    }
    if (len >= sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(uint32_t)) {
        uint32_t appMagic = 0;
        std::memcpy(&appMagic, data + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t),
                    sizeof(appMagic));
        if (appMagic != ESP_APP_DESC_MAGIC_WORD) {
            errMsg = "Invalid app image (factory.bin not allowed; use *_ota.bin)";
            return false;
        }
    }
    return true;
}

bool validateOtaHeaderBuffer(const uint8_t* buf, size_t len, const char*& errMsg) {
    if (!validateOtaImageHeaderBytes(buf, len, errMsg)) {
        return false;
    }
    if (len < OTA_HEADER_CAPTURE_LEN) {
        errMsg = "Firmware image too small";
        return false;
    }
    esp_image_header_t hdr{};
    std::memcpy(&hdr, buf, sizeof(hdr));
    esp_app_desc_t desc{};
    std::memcpy(&desc, buf + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof(desc));
    if (desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        errMsg = "Invalid app image (factory.bin not allowed; use *_ota.bin)";
        return false;
    }
    const esp_err_t validErr = esp_ota_check_image_validity(ESP_PARTITION_TYPE_APP, &hdr, &desc);
    if (validErr != ESP_OK) {
        errMsg = (validErr == ESP_ERR_OTA_SPI_MODE_MISMATCH)
                     ? "Firmware SPI flash mode mismatch"
                     : "Firmware image invalid for this chip";
        return false;
    }
    return true;
}

bool validateOtaPartitionImage(const esp_partition_t* part, const char*& errMsg) {
    if (!part) {
        errMsg = "No OTA update partition available";
        return false;
    }
    esp_image_header_t hdr{};
    if (esp_partition_read(part, 0, &hdr, sizeof(hdr)) != ESP_OK) {
        errMsg = "Failed to read firmware image header";
        return false;
    }
    if (hdr.magic != ESP_IMAGE_HEADER_MAGIC) {
        errMsg = "Invalid ESP32 firmware image header";
        return false;
    }
    if (static_cast<uint16_t>(hdr.chip_id) != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        errMsg = "Firmware chip ID mismatch (expected ESP32-S3)";
        return false;
    }
    const uint32_t imgFlashBytes = decodeImageFlashSizeBytes(hdr.spi_size);
    if (imgFlashBytes == 0 || imgFlashBytes > ESP.getFlashChipSize()) {
        errMsg = "Firmware flash size exceeds device flash";
        return false;
    }
    esp_app_desc_t desc{};
    if (esp_ota_get_partition_description(part, &desc) != ESP_OK ||
        desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        errMsg = "Invalid app image (factory.bin not allowed; use *_ota.bin)";
        return false;
    }
    const esp_err_t validErr = esp_ota_check_image_validity(ESP_PARTITION_TYPE_APP, &hdr, &desc);
    if (validErr != ESP_OK) {
        errMsg = (validErr == ESP_ERR_OTA_SPI_MODE_MISMATCH)
                     ? "Firmware SPI flash mode mismatch"
                     : "Firmware image invalid for this chip";
        return false;
    }
    return true;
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
    d["lang"]        = (cfg.display.lang == DisplayLang::EN) ? "en" : "zh";

    JsonObject w = root["wifi"].to<JsonObject>();
    w["staEnabled"]       = cfg.wifi.staEnabled;
    w["ssid"]             = cfg.wifi.staSsid;
    w["hasPassword"]      = (cfg.wifi.staPass[0] != '\0');
    w["txPowerDbm"]       = (cfg.wifi.txPowerDbm >= 20)
                                ? 20.0f
                                : (cfg.wifi.txPowerDbm == 19
                                       ? 19.5f
                                       : (cfg.wifi.txPowerDbm <= 8 ? 8.5f : static_cast<float>(cfg.wifi.txPowerDbm)));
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
        auto clampHour = [](JsonVariantConst v) -> uint8_t {
            int h = v.as<int>();
            if (h < 0) h = 0;
            if (h > 23) h = 23;
            return static_cast<uint8_t>(h);
        };
        if (!d["nightStart"].isNull()) {
            cfg.display.nightStartHour = clampHour(d["nightStart"]);
        } else if (!d["nightStartHour"].isNull()) {
            cfg.display.nightStartHour = clampHour(d["nightStartHour"]);
        }
        if (!d["nightEnd"].isNull()) {
            cfg.display.nightEndHour = clampHour(d["nightEnd"]);
        } else if (!d["nightEndHour"].isNull()) {
            cfg.display.nightEndHour = clampHour(d["nightEndHour"]);
        }
        if (d["lang"].is<const char*>()) {
            const char* ls = d["lang"].as<const char*>();
            cfg.display.lang = (ls && strcasecmp(ls, "en") == 0) ? DisplayLang::EN : DisplayLang::ZH;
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
            copyStr(cfg.wifi.apSsid, sizeof(cfg.wifi.apSsid), s ? s : "");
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
            copyStr(cfg.wifi.hostname, sizeof(cfg.wifi.hostname), h ? h : "");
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
        }
        cfg.fanTargetPct = (cfg.fan.mode == FanMode::MANUAL) ? cfg.fan.manualPct : 0;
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
    mutable SemaphoreHandle_t mutex    = nullptr;
    mutable SemaphoreHandle_t sseMutex = nullptr;

    AsyncWebServer   server{80};
    AsyncEventSource events{"/api/events"};
    WebServerDeps    deps;
    AuthConfig       auth;
    bool             started = false;

    // Safe SSE client tracking (avoids ESPAsyncWebServer 3.12.1 AsyncEventSource::close() UAF).
    // Strictly mutated/closed on async_tcp (Core 0) so AsyncEventSourceClient::close() is never
    // invoked cross-core from loopTask (Core 1).
    std::vector<AsyncEventSourceClient*> sseClients;

    // Deferred system action (allows HTTP 200 response to flush cleanly before restart)
    PendingAction    pendingAction     = PendingAction::NONE;
    uint32_t         pendingActionAtMs = 0;

    // Web OTA exclusive session lock (per-request state lives in req->_tempObject)
    bool             otaActive             = false;
    bool             otaIoBusy             = false;
    size_t           crashDownloadInFlight = 0;
    bool             chunkBodyInFlight = false;

    // Resumable chunked Web OTA session state (guarded by mutex)
    struct ChunkedOtaSession {
        bool                   active             = false;
        bool                   verifying          = false;
        bool                   ioBusy             = false;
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
            ioBusy            = false;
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
        mutex    = xSemaphoreCreateRecursiveMutex();
        sseMutex = xSemaphoreCreateRecursiveMutex();
    }

    ~Impl() {
        if (sseMutex) {
            vSemaphoreDelete(sseMutex);
            sseMutex = nullptr;
        }
        if (mutex) {
            vSemaphoreDelete(mutex);
            mutex = nullptr;
        }
    }

    void safeCloseSseClients() {
        // Must ONLY be called from async_tcp (Core 0) handlers so close() is strictly serialized
        // with AsyncEventSourceClient ctor, _poll, _sent, _fin, _error, and _onTimeout.
        // Never call ESPAsyncWebServer 3.12.1 AsyncEventSource::close(), which UAF-crashes
        // by erasing from std::list inside a range-for loop during synchronous onDisconnect.
        LockGuard lock(sseMutex);
        while (!sseClients.empty()) {
            AsyncEventSourceClient* c = sseClients.front();
            const size_t before       = sseClients.size();
            if (c && c->connected()) {
                c->close();
            }
            if (sseClients.size() == before || (!sseClients.empty() && sseClients.front() == c)) {
                auto it = std::find(sseClients.begin(), sseClients.end(), c);
                if (it != sseClients.end()) {
                    sseClients.erase(it);
                }
            }
        }
    }

    // Must ONLY be called from async_tcp (Core 0) HTTP handlers (handlePostConfig /
    // handlePostConfigImport). Updates auth under mutex and revokes existing SSE streams
    // right on Core 0 whenever auth changed and is enabled.
    void applyAuthOnCore0(const AuthConfig& newAuth) {
        bool shouldCloseSse = false;
        {
            LockGuard lock(mutex);
            const bool changed = (auth != newAuth);
            if (changed && newAuth.enabled) {
                // Revoke existing SSE streams whenever auth is enabled or credentials change
                shouldCloseSse = true;
            }
            auth = newAuth;
        }
        if (shouldCloseSse && started) {
            safeCloseSseClients();
        }
    }

    void releaseOtaChunkBuffer(AsyncWebServerRequest* req) {
        if (!req || !req->_tempObject) return;
        auto* buf = static_cast<OtaChunkBuffer*>(req->_tempObject);
        req->_tempObject = nullptr;
        if (buf->holdsFlightLock) {
            LockGuard lock(mutex);
            chunkBodyInFlight    = false;
            buf->holdsFlightLock = false;
        }
        delete buf;
    }

    AuthConfig getAuthSnapshot() const {
        LockGuard lock(mutex);
        return auth;
    }

    bool checkAuth(AsyncWebServerRequest* req) const {
        const AuthConfig a = getAuthSnapshot();
        if (verifyBasicAuthHeader(req, a)) {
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
            price = deps.configStore->getElectricityPrice();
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
        AuthConfig committedAuth;
        const JsonObjectConst rootObj = doc.as<JsonObjectConst>();
        const bool saved = deps.configStore->updateConfig([&rootObj, &committedAuth](AppConfig& cfg) {
            applyConfigJsonToAppConfig(rootObj, cfg, false);
            committedAuth = cfg.auth;
        });

        if (!saved) {
            sendError(req, 500, "Failed to save config");
            return;
        }

        if (committedAuth.user[0] == '\0') {
            copyStr(committedAuth.user, sizeof(committedAuth.user), "admin");
        }
        applyAuthOnCore0(committedAuth);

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
        char hostFile[33] = "";
        copyStr(hostFile, sizeof(hostFile), cfg.wifi.hostname);
        ConfigStore::sanitizeHostname(hostFile, sizeof(hostFile));
        char dispHdr[96];
        std::snprintf(dispHdr, sizeof(dispHdr), "attachment; filename=\"%s-config.json\"", hostFile);
        resp->addHeader("Content-Disposition", dispHdr);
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

        const bool hasConfigKey = !doc["config"].isNull();
        const bool hasTasksKey  = !doc["tasks"].isNull();
        if (hasConfigKey && !doc["config"].is<JsonObject>()) {
            sendError(req, 400, "Invalid 'config' field (expected object)");
            return;
        }
        if (hasTasksKey && !doc["tasks"].is<JsonObject>()) {
            sendError(req, 400, "Invalid 'tasks' field (expected object)");
            return;
        }
        const bool hasConfig = doc["config"].is<JsonObject>();
        const bool hasTasks  = doc["tasks"].is<JsonObject>();
        if (!hasConfig && !hasTasks) {
            sendError(req, 400, "Import JSON must contain 'config' or 'tasks'");
            return;
        }

        // Upfront validation of config and tasks BEFORE mutating NVS or Scheduler
        JsonObjectConst cfgObj;
        if (hasConfig) {
            cfgObj = doc["config"].as<JsonObjectConst>();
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
        }

        bool hasPeriodArr = false;
        bool hasCondArr   = false;
        std::vector<PeriodTask> newPeriodTasks;
        std::vector<CondTask>   newCondTasks;
        if (hasTasks) {
            JsonObjectConst tasksObj = doc["tasks"].as<JsonObjectConst>();
            if (!tasksObj["period"].isNull() && !tasksObj["period"].is<JsonArrayConst>()) {
                sendError(req, 400, "Invalid 'tasks.period' field (expected array)");
                return;
            }
            if (!tasksObj["cond"].isNull() && !tasksObj["cond"].is<JsonArrayConst>()) {
                sendError(req, 400, "Invalid 'tasks.cond' field (expected array)");
                return;
            }
            hasPeriodArr = tasksObj["period"].is<JsonArrayConst>();
            hasCondArr   = tasksObj["cond"].is<JsonArrayConst>();

            if (deps.scheduler && (hasPeriodArr || hasCondArr)) {
                // Only replace the task lists whose JSON array keys are explicitly present;
                // importing {"tasks":{}} preserves all existing scheduled tasks.
                if (!hasPeriodArr) {
                    newPeriodTasks = deps.scheduler->getPeriodTasks();
                }
                if (!hasCondArr) {
                    newCondTasks = deps.scheduler->getCondTasks();
                }

                uint32_t nextId = 1;
                for (const auto& existing : newPeriodTasks) {
                    if (existing.id >= nextId) nextId = existing.id + 1;
                }
                for (const auto& existing : newCondTasks) {
                    if (existing.id >= nextId) nextId = existing.id + 1;
                }

                if (hasPeriodArr) {
                    JsonArrayConst pArr = tasksObj["period"].as<JsonArrayConst>();
                    for (JsonVariantConst item : pArr) {
                        if (newPeriodTasks.size() >= Scheduler::MAX_PERIOD_TASKS) break;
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
                        if (t.type == TimeTaskType::PERIOD && sh == eh && sm == em) {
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
                        newPeriodTasks.push_back(t);
                    }
                }

                if (hasCondArr) {
                    JsonArrayConst cArr = tasksObj["cond"].as<JsonArrayConst>();
                    for (JsonVariantConst item : cArr) {
                        if (newCondTasks.size() >= Scheduler::MAX_COND_TASKS) break;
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
                        newCondTasks.push_back(t);
                    }
                }
            }
        }

        bool configCommitted = false;
        if (hasConfig) {
            // Preserve existing stored passwords whenever import omits or leaves them empty
            AuthConfig committedAuth;
            const bool saved = deps.configStore->updateConfig([&cfgObj, &committedAuth](AppConfig& cfg) {
                applyConfigJsonToAppConfig(cfgObj, cfg, true);
                committedAuth = cfg.auth;
            });
            if (!saved) {
                sendError(req, 500, "Failed to save imported config");
                return;
            }
            if (committedAuth.user[0] == '\0') {
                copyStr(committedAuth.user, sizeof(committedAuth.user), "admin");
            }
            configCommitted = true;
            applyAuthOnCore0(committedAuth);
        }

        auto emitConfigChanged = [this]() {
            if (deps.postEvent) {
                AppEvent ev;
                ev.type   = AppEventType::CONFIG_CHANGED;
                ev.source = EventSource::WEB;
                deps.postEvent(ev);
            }
        };

        if (hasTasks && deps.scheduler && (hasPeriodArr || hasCondArr)) {
            const auto prevPeriod = deps.scheduler->getPeriodTasks();
            const auto prevCond   = deps.scheduler->getCondTasks();
            deps.scheduler->loadTasks(newPeriodTasks, newCondTasks);
            if (!deps.configStore->saveTasks(deps.scheduler->getPeriodTasks(),
                                             deps.scheduler->getCondTasks())) {
                // Roll back in-RAM tasks and still notify subsystems if config was already committed
                deps.scheduler->loadTasks(prevPeriod, prevCond);
                if (configCommitted) {
                    emitConfigChanged();
                }
                sendError(req, 500, "Failed to save imported tasks");
                return;
            }
        }

        if (configCommitted) {
            emitConfigChanged();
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

    bool isOtaBusyLocked() const {
        return otaActive || otaIoBusy || chunkOta.active || chunkOta.verifying ||
               chunkOta.ioBusy || chunkBodyInFlight ||
               (pendingAction == PendingAction::OTA_REBOOT);
    }

    void handleGetConsole(AsyncWebServerRequest* req) {
        if (!checkAuth(req)) return;

        bool     hasSince = false;
        uint32_t sinceCur = 0;
        if (req->hasParam("since")) {
            const String val = req->getParam("since")->value();
            if (val.length() > 0) {
                char* endp = nullptr;
                const unsigned long parsed = std::strtoul(val.c_str(), &endp, 10);
                if (endp && *endp == '\0') {
                    hasSince = true;
                    sinceCur = static_cast<uint32_t>(parsed);
                }
            }
        }
        const bool isDownload = req->hasParam("download") && req->getParam("download")->value() == "1";
        if (isDownload) {
            hasSince = false;
        }

        String   text;
        uint32_t nextCursor = 0;
        bool     truncated  = false;
        LogBuffer::snapshot(sinceCur, hasSince, text, nextCursor, truncated);

        auto* resp = req->beginResponse(200, "text/plain; charset=utf-8", text);
        resp->addHeader("Cache-Control", "no-store");
        resp->addHeader("X-Console-Cursor", String(static_cast<unsigned long>(nextCursor)));
        resp->addHeader("X-Console-Truncated", truncated ? "1" : "0");
        resp->addHeader("X-Console-Capacity", String(static_cast<unsigned long>(LogBuffer::RING_CAPACITY)));
        if (isDownload) {
            char hostFile[33] = "";
            if (deps.configStore) {
                copyStr(hostFile, sizeof(hostFile), deps.configStore->getConfig().wifi.hostname);
            }
            ConfigStore::sanitizeHostname(hostFile, sizeof(hostFile));
            char dispHdr[96];
            std::snprintf(dispHdr, sizeof(dispHdr), "attachment; filename=\"%s-console.log\"", hostFile);
            resp->addHeader("Content-Disposition", dispHdr);
        }
        req->send(resp);
    }

    void handleDeleteConsole(AsyncWebServerRequest* req) {
        if (!checkMutationAllowed(req)) return;
        LogBuffer::clear();
        sendOk(req);
    }

    void handleGetCrash(AsyncWebServerRequest* req) {
        if (!checkAuth(req)) return;
        const CrashSummary cs = LogBuffer::getCrashSummary();

        JsonDocument doc;
        doc["hasCrash"] = cs.hasCrash;
        if (cs.hasCrash) {
            doc["valid"]  = cs.valid;
            doc["size"]   = cs.imageSize;
            doc["reason"] = cs.panicReason;
            if (cs.valid) {
                doc["task"]      = cs.taskName;
                char hexBuf[16];
                std::snprintf(hexBuf, sizeof(hexBuf), "0x%08lX", static_cast<unsigned long>(cs.excPc));
                doc["pc"]        = hexBuf;
                doc["excCause"]  = cs.excCause;
                std::snprintf(hexBuf, sizeof(hexBuf), "0x%08lX", static_cast<unsigned long>(cs.excVaddr));
                doc["excVaddr"]  = hexBuf;
                doc["elfSha256"] = cs.elfSha256;
                doc["corrupted"] = cs.btCorrupted;
                JsonArray btArr  = doc["backtrace"].to<JsonArray>();
                for (uint8_t i = 0; i < cs.btDepth && i < 16u; ++i) {
                    std::snprintf(hexBuf, sizeof(hexBuf), "0x%08lX", static_cast<unsigned long>(cs.bt[i]));
                    btArr.add(hexBuf);
                }
            }
        }
        sendJson(req, 200, doc);
    }

    void handleDownloadCrash(AsyncWebServerRequest* req) {
        if (!checkAuth(req)) return;
        {
            LockGuard lock(mutex);
            if (isOtaBusyLocked()) {
                sendError(req, 409, "OTA in progress");
                return;
            }
            ++crashDownloadInFlight;
        }
        std::shared_ptr<void> dlGuard(nullptr, [this](void*) {
            LockGuard lock(mutex);
            if (crashDownloadInFlight > 0) {
                --crashDownloadInFlight;
            }
        });

        const CrashSummary cs = LogBuffer::getCrashSummary();
        if (!cs.hasCrash || cs.imageSize == 0) {
            sendError(req, 404, "No stored crash dump");
            return;
        }
        const esp_partition_t* part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
        if (!part || part->size == 0) {
            sendError(req, 404, "No coredump partition");
            return;
        }
        const size_t relOffset = (cs.imageAddr >= part->address && cs.imageAddr < part->address + part->size)
                                     ? static_cast<size_t>(cs.imageAddr - part->address)
                                     : 0u;
        const size_t totalSize = std::min<size_t>(cs.imageSize, part->size - relOffset);
        if (totalSize == 0) {
            sendError(req, 404, "Empty crash dump");
            return;
        }

        auto* resp = req->beginChunkedResponse(
            "application/octet-stream",
            [part, relOffset, totalSize, dlGuard](uint8_t* buffer, size_t maxLen, size_t index) -> size_t {
                (void)dlGuard;
                if (index >= totalSize || maxLen == 0) {
                    return 0;
                }
                const size_t toRead = std::min<size_t>(std::min<size_t>(maxLen, 1024u), totalSize - index);
                if (esp_partition_read(part, relOffset + index, buffer, toRead) != ESP_OK) {
                    return 0;
                }
                return toRead;
            });
        char hostFile[33] = "";
        if (deps.configStore) {
            copyStr(hostFile, sizeof(hostFile), deps.configStore->getConfig().wifi.hostname);
        }
        ConfigStore::sanitizeHostname(hostFile, sizeof(hostFile));
        char dispHdr[96];
        std::snprintf(dispHdr, sizeof(dispHdr), "attachment; filename=\"%s-coredump.bin\"", hostFile);
        resp->addHeader("Content-Disposition", dispHdr);
        resp->addHeader("Cache-Control", "no-store");
        req->send(resp);
    }

    void handleDeleteCrash(AsyncWebServerRequest* req) {
        if (!checkMutationAllowed(req)) return;
        {
            LockGuard lock(mutex);
            if (isOtaBusyLocked()) {
                sendError(req, 409, "OTA in progress");
                return;
            }
            if (crashDownloadInFlight > 0) {
                sendError(req, 409, "Crash dump download in progress");
                return;
            }
        }
        if (!LogBuffer::eraseCrashDump()) {
            sendError(req, 500, "Failed to erase coredump");
            return;
        }
        Console.println("[Crash] Stored CoreDump erased via Web");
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
        char chipSn[12] = "";
        ConfigStore::getShortSn(chipSn, sizeof(chipSn), false);
        doc["fw"]          = MYNOVA_FW_VERSION;
        doc["sn"]          = chipSn;
        doc["hostname"]    = wifi.hostname;
        doc["flashMb"]     = MYNOVA_FLASH_MB;
        doc["heap"]        = ESP.getFreeHeap();
        doc["rssi"]        = wifi.staConnected ? static_cast<int>(wifi.rssi) : 0;
        doc["ip"]          = wifi.staConnected ? wifi.ip : (wifi.apActive ? wifi.apIp : "");
        doc["uptime"]      = static_cast<uint64_t>(esp_timer_get_time() / 1000000LL);
        doc["resetReason"] = resetReasonToStr(static_cast<int>(esp_reset_reason()));
        doc["hasRescue"]   = hasFactoryRescuePartition();
        doc["hasCrash"]    = LogBuffer::getCrashSummary().hasCrash;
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
        if (index == 0) {
            bool beginUpdate = false;
            {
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
                                otaActive = false;
                                otaIoBusy = false;
                                aborted   = true;
                            }
                            s->ownsSession   = false;
                            req->_tempObject = nullptr;
                            delete s;
                        }
                    }
                    if (aborted) {
                        Update.abort();
                        Console.println("[WebServer] OTA aborted on client disconnect");
                        notifyOtaState(false);
                    }
                });

                if (!isSameOrigin(req)) {
                    st->originFailed = true;
                    st->errorCode    = 403;
                    copyStr(st->error, sizeof(st->error), "Cross-origin request forbidden");
                    return;
                }
                const AuthConfig a = auth;
                if (!verifyBasicAuthHeader(req, a)) {
                    st->authFailed = true;
                    st->errorCode  = 401;
                    copyStr(st->error, sizeof(st->error), "Unauthorized");
                    return;
                }
                if (otaActive || otaIoBusy || chunkOta.active || chunkOta.verifying ||
                    chunkOta.ioBusy || chunkBodyInFlight ||
                    pendingAction == PendingAction::BOOT_RESCUE) {
                    // Reject only this concurrent request without touching the in-flight OTA.
                    st->busy      = true;
                    st->errorCode = 409;
                    copyStr(st->error, sizeof(st->error),
                            (pendingAction == PendingAction::BOOT_RESCUE)
                                ? "System rebooting into Rescue mode"
                                : "OTA already in progress");
                    return;
                }
                if (isRunningOtaPendingVerify()) {
                    st->errorCode = 409;
                    copyStr(st->error, sizeof(st->error), "Firmware pending verify; wait 15s before OTA");
                    return;
                }
                // Reject 0-byte uploads before Update.begin() so Update.end(true) never writes nullptr _skipBuffer
                if (len == 0) {
                    st->errorCode = 400;
                    copyStr(st->error, sizeof(st->error), "Empty firmware upload");
                    return;
                }

                const size_t cap = std::min(len, OTA_HEADER_CAPTURE_LEN);
                std::memcpy(st->headerBuf, data, cap);
                st->headerCaptured = cap;

                const char* hdrErr = nullptr;
                if (cap >= OTA_HEADER_CAPTURE_LEN) {
                    if (!validateOtaHeaderBuffer(st->headerBuf, st->headerCaptured, hdrErr)) {
                        st->errorCode = 400;
                        copyStr(st->error, sizeof(st->error), hdrErr ? hdrErr : "Invalid ESP32 firmware image header");
                        return;
                    }
                    st->headerValidated = true;
                } else {
                    if (!validateOtaImageHeaderBytes(st->headerBuf, st->headerCaptured, hdrErr)) {
                        st->errorCode = 400;
                        copyStr(st->error, sizeof(st->error), hdrErr ? hdrErr : "Invalid ESP32 firmware image header");
                        return;
                    }
                }

                otaActive       = true;
                otaIoBusy       = true;
                st->ownsSession = true;
                beginUpdate     = true;
            }

            if (beginUpdate) {
                Console.printf("[WebServer] OTA start: %s\n", filename.c_str());
                const bool begun = Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH);
                const char* errStr = begun ? "" : Update.errorString();
                {
                    LockGuard lock(mutex);
                    otaIoBusy = false;
                    auto* st  = static_cast<OtaRequestState*>(req->_tempObject);
                    if (!begun) {
                        otaActive = false;
                        if (st) {
                            st->ownsSession = false;
                            st->errorCode   = 500;
                            copyStr(st->error, sizeof(st->error), errStr);
                        }
                        Console.printf("[WebServer] Update.begin failed: %s\n", errStr);
                        return;
                    }
                }
                notifyOtaState(true);
            }
        }

        bool        doIo          = false;
        bool        headerInvalid = false;
        const char* hdrErr        = nullptr;
        {
            LockGuard lock(mutex);
            auto* st = static_cast<OtaRequestState*>(req->_tempObject);
            if (!st || !st->ownsSession || st->error[0] != '\0' || !otaActive || otaIoBusy) {
                return;
            }

            // Capture remaining bytes of the 288-byte image header + esp_app_desc_t if packet 0 was small
            if (index < OTA_HEADER_CAPTURE_LEN && len > 0) {
                const size_t copyEnd = std::min(index + len, OTA_HEADER_CAPTURE_LEN);
                if (copyEnd > index) {
                    std::memcpy(st->headerBuf + index, data, copyEnd - index);
                    if (copyEnd > st->headerCaptured) {
                        st->headerCaptured = copyEnd;
                    }
                }
                if (!st->headerValidated && st->headerCaptured >= OTA_HEADER_CAPTURE_LEN) {
                    if (!validateOtaHeaderBuffer(st->headerBuf, st->headerCaptured, hdrErr)) {
                        headerInvalid = true;
                    } else {
                        st->headerValidated = true;
                    }
                }
            }

            if (final && !headerInvalid && !st->headerValidated) {
                headerInvalid = true;
                hdrErr        = "Invalid app image (factory.bin not allowed; use *_ota.bin)";
            }

            otaIoBusy = true;
            doIo      = true;
        }
        if (!doIo) return;

        // Perform flash writes / Update.end() / Update.abort() OUTSIDE mutex so loopTask is never stalled
        bool notifyStop = false;
        if (headerInvalid) {
            Update.abort();
            {
                LockGuard lock(mutex);
                otaIoBusy = false;
                otaActive = false;
                auto* st  = static_cast<OtaRequestState*>(req->_tempObject);
                if (st) {
                    st->ownsSession = false;
                    st->errorCode   = 400;
                    copyStr(st->error, sizeof(st->error), hdrErr ? hdrErr : "Invalid firmware image");
                }
            }
            notifyStop = true;
        } else {
            bool        writeFailed = false;
            const char* writeErr    = "";
            if (len > 0) {
                if (Update.write(data, len) != len) {
                    writeFailed = true;
                    writeErr    = Update.errorString();
                    Update.abort();
                }
            }

            if (writeFailed) {
                {
                    LockGuard lock(mutex);
                    otaIoBusy = false;
                    otaActive = false;
                    auto* st  = static_cast<OtaRequestState*>(req->_tempObject);
                    if (st) {
                        st->ownsSession = false;
                        st->errorCode   = 500;
                        copyStr(st->error, sizeof(st->error), writeErr);
                    }
                }
                Console.printf("[WebServer] Update.write failed: %s\n", writeErr);
                notifyStop = true;
            } else if (final) {
                const bool  endOk  = Update.end(true);
                const char* endErr = endOk ? "" : Update.errorString();
                {
                    LockGuard lock(mutex);
                    otaIoBusy = false;
                    otaActive = false;
                    auto* st  = static_cast<OtaRequestState*>(req->_tempObject);
                    if (st) {
                        st->ownsSession = false;
                        if (endOk) {
                            st->success = true;
                        } else {
                            st->errorCode = 400;
                            copyStr(st->error, sizeof(st->error), endErr);
                        }
                    }
                }
                if (endOk) {
                    Console.printf("[WebServer] OTA success (%u bytes)\n",
                                  static_cast<unsigned>(index + len));
                } else {
                    Console.printf("[WebServer] Update.end failed: %s\n", endErr);
                }
                notifyStop = true;
            } else {
                LockGuard lock(mutex);
                otaIoBusy = false;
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
        int  errCode    = 400;
        char errMsg[96] = "";
        {
            LockGuard lock(mutex);
            auto* st = static_cast<OtaRequestState*>(req->_tempObject);
            if (st) {
                ok         = st->success;
                originFail = st->originFailed;
                authFail   = st->authFailed;
                busy       = st->busy;
                errCode    = st->errorCode;
                copyStr(errMsg, sizeof(errMsg), st->error);
                if (st->ownsSession && !ok && otaActive) {
                    otaActive = false;
                    otaIoBusy = false;
                    aborted   = true;
                }
                st->ownsSession  = false;
                req->_tempObject = nullptr;
                delete st;
            }
        }
        if (aborted) {
            Update.abort();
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
            scheduleAction(PendingAction::OTA_REBOOT, OTA_REBOOT_DELAY_MS);
        } else if (busy) {
            sendError(req, 409, errMsg[0] ? errMsg : "OTA already in progress");
        } else {
            sendError(req, errCode ? errCode : 400, errMsg[0] ? errMsg : "OTA failed");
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
        if (isRunningOtaPendingVerify()) {
            cleanupBodyBuffer(req);
            sendError(req, 409, "Firmware pending verify; wait 15s before OTA");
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
            if (chunkOta.active && !chunkOta.verifying && !chunkOta.ioBusy && !chunkBodyInFlight &&
                (nowMs - chunkOta.lastActivityMs) >= OTA_SESSION_IDLE_TIMEOUT_MS) {
                chunkOta.reset();
                expiredOld = true;
                Console.println("[WebServer] Expired idle chunked OTA session before begin");
            }
            if (otaActive || otaIoBusy || chunkOta.verifying || chunkOta.ioBusy || chunkBodyInFlight ||
                pendingAction == PendingAction::BOOT_RESCUE) {
                errCode = 409;
                errMsg  = (pendingAction == PendingAction::BOOT_RESCUE)
                              ? "System rebooting into Rescue mode"
                              : "OTA already in progress";
            } else {
                const esp_partition_t* nextPart = esp_ota_get_next_update_partition(nullptr);
                if (!nextPart) {
                    errCode = 500;
                    errMsg  = "No OTA update partition available";
                } else if (rawSize > static_cast<long long>(nextPart->size)) {
                    // Validate 64-bit rawSize against partition size BEFORE narrowing to 32-bit size_t
                    errCode = 400;
                    errMsg  = "Firmware exceeds OTA partition size";
                } else {
                    const size_t fwSize = static_cast<size_t>(rawSize);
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
                        Console.printf("[WebServer] Chunked OTA resumed: %u/%u bytes\n",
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
                        Console.printf("[WebServer] Chunked OTA begin: size=%u part=%s chunk=%u\n",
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
            releaseOtaChunkBuffer(req);
            auto* buf = new (std::nothrow) OtaChunkBuffer();
            if (!buf) return;
            req->_tempObject = buf;
            req->onDisconnect([this, req]() { releaseOtaChunkBuffer(req); });

            if (!isSameOrigin(req)) {
                buf->originFailed = true;
                return;
            }
            // Avoid allocating heap for unauthenticated requests
            const AuthConfig a = getAuthSnapshot();
            if (!verifyBasicAuthHeader(req, a)) {
                buf->authFailed = true;
                return;
            }

            // Single-in-flight guard and session chunkSize cap (protects 0MB-PSRAM internal DRAM)
            size_t maxChunk = MAX_OTA_CHUNK_BYTES;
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
                if (chunkBodyInFlight || chunkOta.ioBusy) {
                    buf->busy = true;
                    return;
                }
                maxChunk = std::min<size_t>(
                    std::max<size_t>(chunkOta.chunkSize, MIN_OTA_CHUNK_BYTES),
                    MAX_OTA_CHUNK_BYTES);
                if (total > maxChunk) {
                    buf->overflow = true;
                    return;
                }
                chunkBodyInFlight    = true;
                buf->holdsFlightLock = true;
            }

            const size_t allocSize = (total > 0) ? total : maxChunk;
            buf->exactSize = (total > 0);
            buf->capacity  = allocSize;
            buf->data      = new (std::nothrow) uint8_t[allocSize];
            if (!buf->data) {
                buf->allocErr = true;
                LockGuard lock(mutex);
                chunkBodyInFlight    = false;
                buf->holdsFlightLock = false;
                return;
            }
        }

        auto* buf = static_cast<OtaChunkBuffer*>(req->_tempObject);
        if (!buf || buf->originFailed || buf->authFailed || buf->noSession || buf->verifying ||
            buf->busy || buf->overflow || buf->allocErr || !buf->data) {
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

        // Always release chunkBodyInFlight on every return path
        struct FlightGuard {
            Impl*           self;
            OtaChunkBuffer* b;
            ~FlightGuard() {
                if (self && b && b->holdsFlightLock) {
                    LockGuard lock(self->mutex);
                    self->chunkBodyInFlight = false;
                    b->holdsFlightLock      = false;
                }
            }
        } flightGuard{this, buf.get()};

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
        if (buf && buf->busy) {
            sendError(req, 409, "OTA chunk already in flight");
            return;
        }
        if (!buf) {
            sendError(req, 400, "Empty chunk body");
            return;
        }
        // Check overflow (413) and OOM (500) BEFORE length == 0 (400) so retryable errors stay retryable
        if (buf->overflow) {
            sendError(req, 413, "Chunk too large");
            return;
        }
        if (buf->allocErr || !buf->data) {
            sendError(req, 500, "Out of memory");
            return;
        }
        if (buf->length == 0) {
            sendError(req, 400, "Empty chunk body");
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

        bool                   sessionReset = false;
        int                    resetErrCode = 0;
        const char*            resetErrMsg  = nullptr;
        bool                   doFlashIo    = false;
        const esp_partition_t* targetPart   = nullptr;
        bool                   needErase    = false;
        size_t                 eraseStart   = 0;
        size_t                 eraseEnd     = 0;
        size_t                 writeEnd     = 0;

        {
            LockGuard lock(mutex);
            if (!chunkOta.active || !chunkOta.part) {
                sendError(req, 400, "No active OTA session");
                return;
            }
            if (chunkOta.verifying || chunkOta.ioBusy) {
                sendError(req, 409, "OTA operation in progress");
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
            const char* hdrErr = nullptr;
            if (offset == 0 && !validateOtaImageHeaderBytes(buf->data, buf->length, hdrErr)) {
                chunkOta.reset();
                sessionReset = true;
                resetErrCode = 400;
                resetErrMsg  = hdrErr ? hdrErr : "Invalid ESP32 firmware image header";
            } else if (offset > chunkOta.totalSize || buf->length > chunkOta.totalSize - offset) {
                sendError(req, 400, "Chunk exceeds firmware size");
                return;
            } else {
                writeEnd = offset + buf->length;
                if (writeEnd > chunkOta.erasedUpTo) {
                    eraseStart = chunkOta.erasedUpTo;
                    eraseEnd   = (writeEnd + FLASH_SECTOR_SIZE - 1) & ~(FLASH_SECTOR_SIZE - 1);
                    if (eraseEnd > chunkOta.part->size) {
                        chunkOta.reset();
                        sessionReset = true;
                        resetErrCode = 400;
                        resetErrMsg  = "Erase exceeds OTA partition size";
                    } else {
                        needErase = true;
                    }
                }
                if (!sessionReset) {
                    targetPart      = chunkOta.part;
                    chunkOta.ioBusy = true;
                    doFlashIo       = true;
                }
            }
        }

        if (doFlashIo) {
            // Execute flash erase + write OUTSIDE mutex so loopTask is never blocked
            esp_err_t eraseErr = ESP_OK;
            esp_err_t writeErr = ESP_OK;
            if (needErase) {
                eraseErr = esp_partition_erase_range(targetPart, eraseStart, eraseEnd - eraseStart);
            }
            if (eraseErr == ESP_OK) {
                writeErr = esp_partition_write(targetPart, offset, buf->data, buf->length);
            }

            size_t newReceived = 0;
            bool   eraseFailed = false;
            {
                LockGuard lock(mutex);
                chunkOta.ioBusy = false;
                if (eraseErr != ESP_OK) {
                    eraseFailed = true;
                } else {
                    if (needErase) {
                        chunkOta.erasedUpTo = eraseEnd;
                    }
                    if (writeErr != ESP_OK) {
                        chunkOta.reset();
                        sessionReset = true;
                        resetErrCode = 500;
                        resetErrMsg  = "Flash write failed";
                    } else {
                        chunkOta.received       = writeEnd;
                        chunkOta.lastActivityMs = millis();
                        newReceived             = chunkOta.received;
                    }
                }
            }

            if (eraseFailed) {
                Console.printf("[WebServer] Chunked OTA erase failed at 0x%x (err=%d)\n",
                              static_cast<unsigned>(eraseStart), static_cast<int>(eraseErr));
                sendError(req, 500, "Flash erase failed");
                return;
            }
            if (writeErr != ESP_OK) {
                Console.printf("[WebServer] Chunked OTA write failed at 0x%x (err=%d)\n",
                              static_cast<unsigned>(offset), static_cast<int>(writeErr));
            } else {
                JsonDocument okDoc;
                okDoc["ok"]       = true;
                okDoc["received"] = newReceived;
                sendJson(req, 200, okDoc);
                return;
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
            if (chunkOta.verifying || chunkOta.ioBusy || chunkBodyInFlight) {
                sendError(req, 409, "OTA operation in progress");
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

        // Read back full flash image, compute SHA-256, validate app header/descriptor,
        // and activate boot partition OUTSIDE mutex so loopTask is never stalled.
        char actualSha[65] = "";
        const bool hashed = computePartitionSha256(part, totalSize, actualSha);

        int         errCode = 0;
        const char* errMsg  = nullptr;
        if (!hashed) {
            errCode = 500;
            errMsg  = "Failed to read flash for SHA-256 verification";
        } else if (strcasecmp(actualSha, expectedSha) != 0) {
            Console.printf("[WebServer] Chunked OTA SHA-256 mismatch: got=%.16s... exp=%.16s...\n",
                          actualSha, expectedSha);
            errCode = 400;
            errMsg  = "sha256 mismatch";
        } else if (!validateOtaPartitionImage(part, errMsg)) {
            Console.printf("[WebServer] Chunked OTA image validation failed: %s\n",
                          errMsg ? errMsg : "invalid image");
            errCode = 400;
        } else {
            const esp_err_t bootErr = esp_ota_set_boot_partition(part);
            if (bootErr != ESP_OK) {
                Console.printf("[WebServer] esp_ota_set_boot_partition failed (err=%d)\n",
                              static_cast<int>(bootErr));
                errCode = 500;
                errMsg  = "Failed to activate OTA boot partition";
            }
        }

        {
            LockGuard lock(mutex);
            chunkOta.reset();
        }

        notifyOtaState(false);

        if (errCode != 0) {
            sendError(req, errCode, errMsg);
            return;
        }

        Console.printf("[WebServer] Chunked OTA verified (SHA-256 OK, %u bytes) -> rebooting\n",
                      static_cast<unsigned>(totalSize));
        auto* resp = req->beginResponse(200, "application/json; charset=utf-8",
                                        "{\"ok\":true,\"rebooting\":true}");
        resp->addHeader("Connection", "close");
        resp->addHeader("Cache-Control", "no-store");
        req->send(resp);
        scheduleAction(PendingAction::OTA_REBOOT, OTA_REBOOT_DELAY_MS);
    }

    void handleOtaAbort(AsyncWebServerRequest* req) {
        cleanupBodyBuffer(req);
        if (!checkMutationAllowed(req)) return;
        bool wasActive = false;
        {
            LockGuard lock(mutex);
            if (chunkOta.verifying || chunkOta.ioBusy || chunkBodyInFlight) {
                sendError(req, 409, "OTA operation in progress");
                return;
            }
            wasActive = chunkOta.active;
            chunkOta.reset();
        }
        if (wasActive) {
            notifyOtaState(false);
        }
        Console.println("[WebServer] Chunked OTA session aborted");
        sendOk(req);
    }
};

WebServer::WebServer() : _impl(new Impl()) {}

WebServer::~WebServer() {
    if (_impl) {
        if (_impl->started) {
            _impl->safeCloseSseClients();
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

    // Track SSE clients safely for non-crashing revocation (avoids AsyncEventSource::close() UAF)
    _impl->events.onDisconnect([this](AsyncEventSourceClient* client) {
        LockGuard lock(_impl->sseMutex);
        auto it = std::find(_impl->sseClients.begin(), _impl->sseClients.end(), client);
        if (it != _impl->sseClients.end()) {
            _impl->sseClients.erase(it);
        }
    });

    // Send immediate telemetry snapshot upon SSE connect
    _impl->events.onConnect([this](AsyncEventSourceClient* client) {
        if (!client) return;
        String snap = _impl->buildLiveTelemetryString();
        client->send(snap.c_str(), "telemetry", millis(), 3000);
        {
            LockGuard lock(_impl->sseMutex);
            if (client->connected() &&
                std::find(_impl->sseClients.begin(), _impl->sseClients.end(), client) == _impl->sseClients.end()) {
                _impl->sseClients.push_back(client);
            }
        }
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

    // WiFi Console log ring buffer (/api/console) & Flash CoreDump summary (/api/crash)
    _impl->server.on("/api/console", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _impl->handleGetConsole(req);
    });
    _impl->server.on("/api/console", HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        _impl->handleDeleteConsole(req);
    });
    _impl->server.on("/api/crash/download", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _impl->handleDownloadCrash(req);
    });
    _impl->server.on("/api/crash", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _impl->handleGetCrash(req);
    });
    _impl->server.on("/api/crash", HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        _impl->handleDeleteCrash(req);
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

    // POST /api/system/rescue
    _impl->server.on(
        "/api/system/rescue", HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            cleanupBodyBuffer(req);
            if (!_impl->checkMutationAllowed(req)) return;
            if (!hasFactoryRescuePartition()) {
                sendError(req, 404, "No rescue partition");
                return;
            }
            bool otaBusy = false;
            {
                LockGuard lock(_impl->mutex);
                otaBusy = _impl->otaActive || _impl->otaIoBusy ||
                          _impl->chunkOta.active || _impl->chunkOta.verifying ||
                          _impl->chunkOta.ioBusy || _impl->chunkBodyInFlight ||
                          (_impl->pendingAction == PendingAction::OTA_REBOOT);
                if (!otaBusy) {
                    _impl->pendingAction     = PendingAction::BOOT_RESCUE;
                    _impl->pendingActionAtMs = millis() + RESCUE_ACTION_DELAY_MS;
                }
            }
            if (otaBusy) {
                sendError(req, 409, "OTA in progress");
                return;
            }
            auto* resp = req->beginResponse(200, "application/json; charset=utf-8",
                                            "{\"ok\":true,\"rescue\":true}");
            resp->addHeader("Connection", "close");
            resp->addHeader("Cache-Control", "no-store");
            req->send(resp);
        },
        nullptr, accumulateJsonBody);

    // NotFound: reject cross-origin OPTIONS preflight, 404 JSON for /api/*, captive portal redirect ONLY on SoftAP interface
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
            if (ws.apActive && req->client()) {
                const IPAddress apIp = WiFi.softAPIP();
                if (apIp != IPAddress(0, 0, 0, 0) && req->client()->localIP() == apIp) {
                    String target = "http://";
                    target += (ws.apIp[0] != '\0') ? ws.apIp : "10.0.10.1";
                    target += "/";
                    req->redirect(target);
                    return;
                }
            }
        }
        req->redirect("/");
    });

    _impl->server.begin();
    _impl->started = true;
    Console.println("[WebServer] Started on port 80 (PROGMEM gzip + SSE + OTA)");
    return true;
}

void WebServer::applyAuthConfig(const AuthConfig& auth) {
    // Called from loopTask (Core 1): ONLY update the cached auth config under mutex.
    // NEVER call AsyncEventSourceClient::close() from Core 1 (AsyncTCP runs on Core 0;
    // SSE stream revocation runs on Core 0 in handlePostConfig / handlePostConfigImport).
    LockGuard lock(_impl->mutex);
    _impl->auth = auth;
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
        price = _impl->deps.configStore->getElectricityPrice();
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
            !_impl->chunkOta.ioBusy && !_impl->chunkBodyInFlight &&
            (nowMs - _impl->chunkOta.lastActivityMs) >= OTA_SESSION_IDLE_TIMEOUT_MS) {
            _impl->chunkOta.reset();
            otaExpired = true;
        }
    }
    if (otaExpired) {
        _impl->notifyOtaState(false);
        Console.println("[WebServer] Chunked OTA session expired after 10 min idle");
    }

    if (actionToRun != PendingAction::NONE) {
        if (_impl->deps.postEvent) {
            // main.cpp REBOOT / FACTORY_RESET / BOOT_RESCUE handlers already perform sequenced
            // gPmbus.powerOff() and record a single POWER_OFF entry before ESP.restart().
            AppEvent ev;
            if (actionToRun == PendingAction::FACTORY_RESET) {
                ev.type   = AppEventType::FACTORY_RESET;
                ev.source = EventSource::WEB;
            } else if (actionToRun == PendingAction::BOOT_RESCUE) {
                ev.type   = AppEventType::BOOT_RESCUE;
                ev.source = EventSource::WEB;
            } else {
                ev.type   = AppEventType::REBOOT;
                ev.source = (actionToRun == PendingAction::OTA_REBOOT) ? EventSource::OTA : EventSource::WEB;
            }
            _impl->deps.postEvent(ev);
        } else {
            // Fallback when postEvent is unwired: perform safe sequenced 12V shutdown
            // (PS_ON_L -> 20ms -> PS_KILL_L) + Black-Box log before direct ESP.restart().
            const esp_partition_t* factoryPart = nullptr;
            if (actionToRun == PendingAction::BOOT_RESCUE) {
                factoryPart = esp_partition_find_first(
                    ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
                if (!factoryPart) {
                    return;
                }
            }
            int64_t epochSec = 0;
            if (_impl->deps.netManager && _impl->deps.netManager->isTimeSynced()) {
                time_t nowSec = 0;
                time(&nowSec);
                if (nowSec > 1672531200) {
                    epochSec = static_cast<int64_t>(nowSec);
                }
            }
            if (_impl->deps.pmbus) {
                const PsuTelemetry t = _impl->deps.pmbus->getTelemetry();
                const bool wasOn     = t.powerOn || _impl->deps.pmbus->isCommandedOn();
                _impl->deps.pmbus->powerOff();
                if (wasOn && _impl->deps.eventLog) {
                    const char* srcStr = (actionToRun == PendingAction::OTA_REBOOT) ? "OTA" : "Web";
                    const char* detail = (actionToRun == PendingAction::OTA_REBOOT)
                                             ? "Safe power-off before OTA reboot"
                                             : (actionToRun == PendingAction::FACTORY_RESET
                                                    ? "Safe power-off before factory reset"
                                                    : (actionToRun == PendingAction::BOOT_RESCUE
                                                           ? "Safe power-off before rescue boot"
                                                           : "Safe power-off before Web reboot"));
                    _impl->deps.eventLog->record(EventType::POWER_OFF, srcStr, detail, epochSec);
                }
            }
            if (actionToRun == PendingAction::BOOT_RESCUE) {
                if (esp_ota_set_boot_partition(factoryPart) != ESP_OK) {
                    return;
                }
                if (_impl->deps.eventLog) {
                    _impl->deps.eventLog->record(EventType::BOOT, "Web", "Boot Rescue Mode", epochSec);
                }
            }
            ESP.restart();
        }
    }
}

size_t WebServer::getSseClientCount() const {
    return _impl->started ? _impl->events.count() : 0;
}

}  // namespace mynova
