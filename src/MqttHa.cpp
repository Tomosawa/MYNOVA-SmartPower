#include "MqttHa.h"
#include "LogBuffer.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <memory>
#include <mqtt_client.h>
#include <new>
#include <vector>

namespace mynova {

namespace {

constexpr uint8_t  TOTAL_DISCOVERY_ENTITIES = 38;
constexpr uint8_t  DISCOVERY_BATCH_SIZE     = 3;
constexpr uint32_t DISCOVERY_PACE_MS        = 60UL;
constexpr uint32_t STATE_RETRY_BACKOFF_MS   = 1000UL;
constexpr size_t   MAX_PENDING_CMDS         = 16;

const char* armStateLowerStr(ArmState s) {
    switch (s) {
        case ArmState::OFF:      return "off";
        case ArmState::IDLE:     return "idle";
        case ArmState::ARMED:    return "armed";
        case ArmState::COUNTING: return "counting";
        default:                 return "off";
    }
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

struct PendingMqttCmd {
    char entity[32]  = "";
    char payload[64] = "";
};

float round1(float v) {
    return std::isfinite(v) ? (std::round(v * 10.0f) / 10.0f) : 0.0f;
}

float round2(float v) {
    return std::isfinite(v) ? (std::round(v * 100.0f) / 100.0f) : 0.0f;
}

double round3(double v) {
    return std::isfinite(v) ? (std::round(v * 1000.0) / 1000.0) : 0.0;
}

bool parseBoolPayload(const char* s, bool& out) {
    if (!s) return false;
    if (strcasecmp(s, "ON") == 0 || std::strcmp(s, "1") == 0 || strcasecmp(s, "true") == 0) {
        out = true;
        return true;
    }
    if (strcasecmp(s, "OFF") == 0 || std::strcmp(s, "0") == 0 || strcasecmp(s, "false") == 0) {
        out = false;
        return true;
    }
    return false;
}

bool parseIntPayload(const char* s, long& out) {
    if (!s || s[0] == '\0') return false;
    while (*s != '\0' && std::isspace(static_cast<unsigned char>(*s))) {
        ++s;
    }
    if (*s == '\0') return false;
    errno = 0;
    char* endPtr = nullptr;
    const long val = std::strtol(s, &endPtr, 10);
    if (endPtr == s || errno == ERANGE) {
        return false;
    }
    while (*endPtr != '\0') {
        if (!std::isspace(static_cast<unsigned char>(*endPtr))) {
            return false;
        }
        ++endPtr;
    }
    out = val;
    return true;
}

void trimTrailingSlash(char* buf) {
    if (!buf) return;
    size_t len = std::strlen(buf);
    while (len > 1 && buf[len - 1] == '/') {
        buf[--len] = '\0';
    }
}

void feedWatchdogIfSubscribed() {
    if (esp_task_wdt_status(nullptr) == ESP_OK) {
        esp_task_wdt_reset();
    }
}

struct MqttCleanupCtx {
    esp_mqtt_client_handle_t           client       = nullptr;
    bool                               wasConnected = false;
    char                               availTopic[96] = "";
    std::shared_ptr<std::atomic<bool>> cleanupFlag;
};

// Detached short-lived cleanup task so esp_mqtt_client_stop() waiting on a blocked
// getaddrinfo()/connect() can never stall loopTask and trip the 15s TWDT.
void mqttCleanupTaskFunc(void* arg) {
    auto* ctx = static_cast<MqttCleanupCtx*>(arg);
    if (ctx) {
        if (ctx->client) {
            if (ctx->wasConnected && ctx->availTopic[0] != '\0') {
                esp_mqtt_client_enqueue(ctx->client, ctx->availTopic, "offline", 7, 1, 1, true);
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            esp_mqtt_client_stop(ctx->client);
            esp_mqtt_client_destroy(ctx->client);
            Console.println("[MqttHa] Retired client cleaned up asynchronously");
        }
        if (ctx->cleanupFlag) {
            ctx->cleanupFlag->store(false, std::memory_order_release);
        }
        delete ctx;
    }
    vTaskDelete(nullptr);
}

}  // namespace

struct MqttHa::Impl {
    mutable SemaphoreHandle_t mutex = nullptr;

    MqttConfig cfg;
    MqttStatus status;
    char       deviceId[32]         = "mynova";
    char       deviceName[40]       = "MYNOVA SmartPower";
    char       baseTopic[80]        = "";
    char       availTopic[96]       = "";
    char       activeAvailTopic[96] = "";
    char       stateTopic[96]       = "";
    char       cmdPrefix[96]        = "";
    char       cmdWildcard[96]      = "";
    char       haBirthTopic[64]     = "homeassistant/status";

    esp_mqtt_client_handle_t           client = nullptr;
    std::shared_ptr<std::atomic<bool>> cleanupInProgress;
    bool     clientStarted      = false;
    bool     staConnected       = false;
    bool     configDirty        = false;
    bool     startPending       = false;
    bool     reconnectPending   = false;

    // Discovery state machine (paced incremental publishing for weak WiFi)
    bool     discoveryPending   = false;
    uint8_t  discoveryIndex     = 0;
    uint32_t lastDiscoveryMs    = 0;
    bool     discoveryHadMfr    = false;
    char     discoveryIp[16]    = "";

    // Periodic state publish tracking
    uint32_t lastStatePubMs     = 0;
    uint32_t lastStateFailMs    = 0;
    bool     immediatePubNeeded = false;

    // Cached runtime settings not carried in PsuTelemetry/DisplayStatus
    bool     cachedAcAutoOn         = false;
    uint16_t cachedScreenOffSec     = 180;
    bool     cachedArmCutoffEnabled = false;

    // Incoming commands queued from MQTT event task, dispatched in loop()
    std::vector<PendingMqttCmd> pendingCmds;

    Impl() {
        mutex             = xSemaphoreCreateRecursiveMutex();
        cleanupInProgress = std::make_shared<std::atomic<bool>>(false);
        pendingCmds.reserve(MAX_PENDING_CMDS);
    }

    bool isCleanupInProgress() const {
        return cleanupInProgress && cleanupInProgress->load(std::memory_order_acquire);
    }

    ~Impl() {
        if (mutex) {
            vSemaphoreDelete(mutex);
            mutex = nullptr;
        }
    }

    void refreshCachedSettingsFromNvsLocked() {
        Preferences prefs;
        if (prefs.begin("mynova_v2", true)) {
            cachedAcAutoOn     = prefs.getBool("p_acon", cachedAcAutoOn);
            cachedScreenOffSec = prefs.getUShort("d_off_on", cachedScreenOffSec);
            prefs.end();
        }
    }

    void rebuildTopicsLocked() {
        char prefix[33];
        copyStr(prefix, sizeof(prefix), (cfg.topicPrefix[0] != '\0') ? cfg.topicPrefix : "mynova");
        trimTrailingSlash(prefix);

        char haPrefix[33];
        copyStr(haPrefix, sizeof(haPrefix),
                (cfg.haDiscoveryPrefix[0] != '\0') ? cfg.haDiscoveryPrefix : "homeassistant");
        trimTrailingSlash(haPrefix);

        std::snprintf(baseTopic, sizeof(baseTopic), "%s/%s", prefix, deviceId);
        std::snprintf(availTopic, sizeof(availTopic), "%s/availability", baseTopic);
        std::snprintf(stateTopic, sizeof(stateTopic), "%s/state", baseTopic);
        std::snprintf(cmdPrefix, sizeof(cmdPrefix), "%s/cmd/", baseTopic);
        std::snprintf(cmdWildcard, sizeof(cmdWildcard), "%s/cmd/#", baseTopic);
        std::snprintf(haBirthTopic, sizeof(haBirthTopic), "%s/status", haPrefix);
    }

    static void mqttEventHandler(void* arg, esp_event_base_t /*base*/, int32_t eventId, void* eventData) {
        auto* self = static_cast<Impl*>(arg);
        if (!self || !eventData) return;
        self->onMqttEvent(static_cast<esp_mqtt_event_id_t>(eventId),
                          static_cast<esp_mqtt_event_handle_t>(eventData));
    }

    void onMqttEvent(esp_mqtt_event_id_t eventId, esp_mqtt_event_handle_t ev) {
        switch (eventId) {
            case MQTT_EVENT_CONNECTED: {
                char avail[96];
                char wild[96];
                char birth[64];
                bool doDiscovery = false;
                {
                    LockGuard lock(mutex);
                    if (ev->client != client) return;
                    status.connected   = true;
                    doDiscovery        = cfg.haDiscovery;
                    discoveryPending   = doDiscovery;
                    discoveryIndex     = 0;
                    immediatePubNeeded = true;
                    lastStateFailMs    = 0;
                    copyStr(avail, sizeof(avail), availTopic);
                    copyStr(wild, sizeof(wild), cmdWildcard);
                    copyStr(birth, sizeof(birth), haBirthTopic);
                }

                // Publish online availability & subscribe at QoS 1
                esp_mqtt_client_enqueue(ev->client, avail, "online", 6, 1, 1, true);
                esp_mqtt_client_subscribe_single(ev->client, wild, 1);
                if (doDiscovery) {
                    esp_mqtt_client_subscribe_single(ev->client, birth, 1);
                }
                Console.println("[MqttHa] Connected to broker");
                break;
            }

            case MQTT_EVENT_DISCONNECTED: {
                LockGuard lock(mutex);
                if (ev->client != client) return;
                status.connected = false;
                Console.println("[MqttHa] Disconnected from broker");
                break;
            }

            case MQTT_EVENT_DATA: {
                if (!ev->topic || ev->topic_len <= 0 || ev->current_data_offset != 0) {
                    return;
                }

                char topicBuf[128];
                const size_t tLen = std::min(static_cast<size_t>(ev->topic_len), sizeof(topicBuf) - 1);
                std::memcpy(topicBuf, ev->topic, tLen);
                topicBuf[tLen] = '\0';

                char dataBuf[64];
                const size_t dLen = (ev->data && ev->data_len > 0)
                                        ? std::min(static_cast<size_t>(ev->data_len), sizeof(dataBuf) - 1)
                                        : 0;
                if (dLen > 0) {
                    std::memcpy(dataBuf, ev->data, dLen);
                }
                dataBuf[dLen] = '\0';

                LockGuard lock(mutex);
                if (ev->client != client) return;
                // Home Assistant birth message -> re-publish all discovery configs + state
                if (std::strcmp(topicBuf, haBirthTopic) == 0) {
                    if (strcasecmp(dataBuf, "online") == 0) {
                        if (cfg.haDiscovery) {
                            discoveryPending = true;
                            discoveryIndex   = 0;
                        }
                        immediatePubNeeded = true;
                        Console.println("[MqttHa] HA birth 'online' received -> re-publishing discovery");
                    }
                    return;
                }

                // Device command topic: <prefix>/<deviceId>/cmd/<entity>
                const size_t cmdPfxLen = std::strlen(cmdPrefix);
                if (std::strncmp(topicBuf, cmdPrefix, cmdPfxLen) == 0) {
                    if (pendingCmds.size() < MAX_PENDING_CMDS) {
                        PendingMqttCmd cmd;
                        copyStr(cmd.entity, sizeof(cmd.entity), topicBuf + cmdPfxLen);
                        copyStr(cmd.payload, sizeof(cmd.payload), dataBuf);
                        pendingCmds.push_back(cmd);
                    }
                }
                break;
            }

            case MQTT_EVENT_ERROR: {
                {
                    LockGuard lock(mutex);
                    if (ev->client != client) return;
                }
                if (ev->error_handle) {
                    Console.printf("[MqttHa] Transport/protocol error type=%d code=%d\n",
                                  static_cast<int>(ev->error_handle->error_type),
                                  static_cast<int>(ev->error_handle->connect_return_code));
                }
                break;
            }

            default:
                break;
        }
    }

    void stopClient(bool synchronous = false) {
        esp_mqtt_client_handle_t oldClient = nullptr;
        bool wasConnected = false;
        char avail[96];
        {
            LockGuard lock(mutex);
            oldClient        = client;
            wasConnected     = status.connected;
            client           = nullptr;
            clientStarted    = false;
            status.connected = false;
            discoveryPending = false;
            discoveryIndex   = 0;
            lastStateFailMs  = 0;
            // Always publish "offline" to the OLD broker's OLD availability topic
            const char* oldAvail = (activeAvailTopic[0] != '\0') ? activeAvailTopic : availTopic;
            copyStr(avail, sizeof(avail), oldAvail);
            activeAvailTopic[0] = '\0';
        }

        if (!oldClient) {
            return;
        }

        // Unregister event handler before retiring so oldClient can never invoke mqttEventHandler
        // on stale/destroyed Impl state.
        esp_mqtt_client_unregister_event(oldClient, MQTT_EVENT_ANY, &Impl::mqttEventHandler);

        if (!synchronous && cleanupInProgress) {
            auto* ctx = new (std::nothrow) MqttCleanupCtx();
            if (ctx) {
                ctx->client       = oldClient;
                ctx->wasConnected = wasConnected;
                copyStr(ctx->availTopic, sizeof(ctx->availTopic), avail);
                ctx->cleanupFlag  = cleanupInProgress;
                cleanupInProgress->store(true, std::memory_order_release);
                if (xTaskCreate(mqttCleanupTaskFunc, "MqttCleanup", 4096, ctx, 1, nullptr) == pdPASS) {
                    Console.println("[MqttHa] Scheduled async client teardown");
                    return;
                }
                cleanupInProgress->store(false, std::memory_order_release);
                delete ctx;
            }
        }

        // Synchronous fallback (destructor or task-creation OOM)
        if (wasConnected && avail[0] != '\0') {
            esp_mqtt_client_enqueue(oldClient, avail, "offline", 7, 1, 1, true);
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        feedWatchdogIfSubscribed();
        esp_mqtt_client_stop(oldClient);
        feedWatchdogIfSubscribed();
        esp_mqtt_client_destroy(oldClient);
        Console.println("[MqttHa] Client stopped");
    }

    void startClientIfReady() {
        MqttConfig c;
        char devId[32];
        char avail[96];
        {
            LockGuard lock(mutex);
            if (!cfg.enabled || cfg.host[0] == '\0' || !staConnected) {
                return;
            }
            if (client != nullptr) {
                return;
            }
            // Serialize teardown: never allocate a replacement client while an old cleanup task is running
            if (isCleanupInProgress()) {
                startPending = true;
                return;
            }
            rebuildTopicsLocked();
            copyStr(activeAvailTopic, sizeof(activeAvailTopic), availTopic);
            c = cfg;
            copyStr(devId, sizeof(devId), deviceId);
            copyStr(avail, sizeof(avail), activeAvailTopic);
        }

        esp_mqtt_client_config_t mc{};
        mc.broker.address.hostname  = c.host;
        mc.broker.address.port      = (c.port != 0) ? c.port : 1883u;
        mc.broker.address.transport = MQTT_TRANSPORT_OVER_TCP;

        mc.credentials.client_id = devId;
        if (c.user[0] != '\0') {
            mc.credentials.username = c.user;
        }
        if (c.pass[0] != '\0') {
            mc.credentials.authentication.password = c.pass;
        }

        mc.session.last_will.topic   = avail;
        mc.session.last_will.msg     = "offline";
        mc.session.last_will.msg_len = 7;
        mc.session.last_will.qos     = 1;
        mc.session.last_will.retain  = 1;
        mc.session.keepalive         = 30;

        mc.network.reconnect_timeout_ms   = 5000;
        mc.network.timeout_ms             = 4000;
        mc.network.disable_auto_reconnect = false;

        mc.buffer.size     = 2048;
        mc.buffer.out_size = 2048;
        mc.outbox.limit    = 16384;
        mc.task.stack_size = 6144;

        esp_mqtt_client_handle_t handle = esp_mqtt_client_init(&mc);
        if (!handle) {
            Console.println("[MqttHa] esp_mqtt_client_init failed");
            return;
        }

        esp_mqtt_client_register_event(handle, MQTT_EVENT_ANY, &Impl::mqttEventHandler, this);

        {
            LockGuard lock(mutex);
            client = handle;
        }

        if (esp_mqtt_client_start(handle) == ESP_OK) {
            LockGuard lock(mutex);
            clientStarted = true;
            Console.printf("[MqttHa] Starting client -> %s:%u (id=%s)\n",
                          c.host, static_cast<unsigned>(c.port), devId);
        } else {
            Console.println("[MqttHa] esp_mqtt_client_start failed");
            stopClient(true);
        }
    }

    void addDeviceBlock(JsonDocument& doc, const PsuTelemetry& telem, const WifiStatus& wifi,
                        const char* devId, const char* devName) const {
        JsonObject dev = doc["device"].to<JsonObject>();
        JsonArray ids  = dev["identifiers"].to<JsonArray>();
        ids.add((devId && devId[0] != '\0') ? devId : deviceId);
        dev["name"]         = (devName && devName[0] != '\0') ? devName : "MYNOVA SmartPower";
        dev["manufacturer"] = (telem.mfrValid && telem.mfrId[0] != '\0') ? telem.mfrId : "MYNOVA";
        dev["model"]        = (telem.mfrValid && telem.mfrModel[0] != '\0') ? telem.mfrModel : "SmartPower S3";
        if (telem.mfrValid && telem.mfrRevision[0] != '\0') {
            dev["hw_version"] = telem.mfrRevision;
        }
        if (telem.mfrValid && telem.mfrSerial[0] != '\0') {
            dev["serial_number"] = telem.mfrSerial;
        }
        dev["sw_version"] = MYNOVA_FW_VERSION;
        if (wifi.staConnected && wifi.ip[0] != '\0' && std::strcmp(wifi.ip, "0.0.0.0") != 0) {
            char url[40];
            std::snprintf(url, sizeof(url), "http://%s", wifi.ip);
            dev["configuration_url"] = url;
        }
    }

    // Returns: 1 = queued ok, 0 = outbox full (retry next tick), -1 = not connected
    int publishDiscoveryEntity(uint8_t idx, const PsuTelemetry& telem, const WifiStatus& wifi) {
        esp_mqtt_client_handle_t handle = nullptr;
        char haPrefix[33];
        char avail[96];
        char statT[96];
        char cmdPfx[96];
        char devId[32];
        char devName[40];
        {
            LockGuard lock(mutex);
            if (!client || !status.connected) return -1;
            handle = client;
            copyStr(haPrefix, sizeof(haPrefix),
                    (cfg.haDiscoveryPrefix[0] != '\0') ? cfg.haDiscoveryPrefix : "homeassistant");
            trimTrailingSlash(haPrefix);
            copyStr(avail, sizeof(avail), availTopic);
            copyStr(statT, sizeof(statT), stateTopic);
            copyStr(cmdPfx, sizeof(cmdPfx), cmdPrefix);
            copyStr(devId, sizeof(devId), deviceId);
            copyStr(devName, sizeof(devName), deviceName);
        }

        const char* domain = nullptr;
        const char* objId  = nullptr;

        JsonDocument doc;
        doc["availability_topic"]    = avail;
        doc["payload_available"]     = "online";
        doc["payload_not_available"] = "offline";
        addDeviceBlock(doc, telem, wifi, devId, devName);

        auto setSensor = [&](const char* obj, const char* name, const char* devClass,
                             const char* stateClass, const char* unit, const char* valTpl,
                             const char* entCat, const char* icon, int precision) {
            domain = "sensor";
            objId  = obj;
            doc["name"]           = name;
            doc["state_topic"]    = statT;
            doc["value_template"] = valTpl;
            if (devClass)   doc["device_class"]        = devClass;
            if (stateClass) doc["state_class"]         = stateClass;
            if (unit)       doc["unit_of_measurement"] = unit;
            if (entCat)     doc["entity_category"]     = entCat;
            if (icon)       doc["icon"]                = icon;
            if (precision >= 0) doc["suggested_display_precision"] = precision;
        };

        char cmdTopic[128];
        char briCmdTopic[128];

        switch (idx) {
            case 0: {
                domain = "switch";
                objId  = "power";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%spower", cmdPfx);
                doc["name"]           = "Main 12V Power";
                doc["device_class"]   = "outlet";
                doc["state_topic"]    = statT;
                doc["value_template"] = "{{ value_json.power }}";
                doc["command_topic"]  = cmdTopic;
                doc["payload_on"]     = "ON";
                doc["payload_off"]    = "OFF";
                break;
            }
            case 1: {
                domain = "switch";
                objId  = "ac_auto_on";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%sac_auto_on", cmdPfx);
                doc["name"]            = "AC Auto Power-On";
                doc["entity_category"] = "config";
                doc["icon"]            = "mdi:power-plug-outline";
                doc["state_topic"]     = statT;
                doc["value_template"]  = "{{ value_json.ac_auto_on }}";
                doc["command_topic"]   = cmdTopic;
                doc["payload_on"]      = "ON";
                doc["payload_off"]     = "OFF";
                break;
            }
            case 2: {
                domain = "light";
                objId  = "oled";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%soled", cmdPfx);
                std::snprintf(briCmdTopic, sizeof(briCmdTopic), "%soled_bri", cmdPfx);
                doc["name"]                      = "OLED Display";
                doc["entity_category"]           = "config";
                doc["icon"]                      = "mdi:monitor";
                doc["state_topic"]               = statT;
                doc["state_value_template"]      = "{{ value_json.oled }}";
                doc["command_topic"]             = cmdTopic;
                doc["payload_on"]                = "ON";
                doc["payload_off"]               = "OFF";
                doc["brightness_state_topic"]    = statT;
                doc["brightness_value_template"] = "{{ value_json.oled_bri }}";
                doc["brightness_command_topic"]  = briCmdTopic;
                doc["brightness_scale"]          = 100;
                doc["on_command_type"]           = "last";
                break;
            }
            case 3: {
                domain = "number";
                objId  = "screen_off_timeout";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%sscreen_off_timeout", cmdPfx);
                doc["name"]                = "Screen Auto-Off Timeout";
                doc["entity_category"]     = "config";
                doc["device_class"]        = "duration";
                doc["unit_of_measurement"] = "s";
                doc["min"]                 = 0;
                doc["max"]                 = 3600;
                doc["step"]                = 10;
                doc["mode"]                = "box";
                doc["state_topic"]         = statT;
                doc["value_template"]      = "{{ value_json.screen_off }}";
                doc["command_topic"]       = cmdTopic;
                break;
            }
            case 4: {
                domain = "number";
                objId  = "countdown";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%scountdown", cmdPfx);
                doc["name"]                = "Shutdown Countdown";
                doc["entity_category"]     = "config";
                doc["device_class"]        = "duration";
                doc["unit_of_measurement"] = "min";
                doc["min"]                 = 0;
                doc["max"]                 = 1440;
                doc["step"]                = 1;
                doc["mode"]                = "box";
                doc["state_topic"]         = statT;
                doc["value_template"]      = "{{ value_json.countdown }}";
                doc["command_topic"]       = cmdTopic;
                break;
            }
            case 5: {
                domain = "number";
                objId  = "fan_speed";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%sfan_speed", cmdPfx);
                doc["name"]                = "Fan Speed Target";
                doc["entity_category"]     = "config";
                doc["enabled_by_default"]  = false;
                doc["icon"]                = "mdi:fan";
                doc["unit_of_measurement"] = "%";
                doc["min"]                 = 0;
                doc["max"]                 = 100;
                doc["step"]                = 5;
                doc["mode"]                = "slider";
                doc["state_topic"]         = statT;
                doc["value_template"]      = "{{ value_json.fan_pct }}";
                doc["command_topic"]       = cmdTopic;
                break;
            }
            case 6:  setSensor("vin", "Input Voltage", "voltage", "measurement", "V", "{{ value_json.vin }}", nullptr, nullptr, 1); break;
            case 7:  setSensor("iin", "Input Current", "current", "measurement", "A", "{{ value_json.iin }}", nullptr, nullptr, 2); break;
            case 8:  setSensor("win", "Input Power", "power", "measurement", "W", "{{ value_json.win }}", nullptr, nullptr, 1); break;
            case 9:  setSensor("vout", "Output Voltage", "voltage", "measurement", "V", "{{ value_json.vout }}", nullptr, nullptr, 2); break;
            case 10: setSensor("iout", "Output Current", "current", "measurement", "A", "{{ value_json.iout }}", nullptr, nullptr, 2); break;
            case 11: setSensor("wout", "Output Power", "power", "measurement", "W", "{{ value_json.wout }}", nullptr, nullptr, 1); break;
            case 12: setSensor("eff", "Conversion Efficiency", nullptr, "measurement", "%", "{{ value_json.eff }}", nullptr, "mdi:percent", 1); break;
            case 13: setSensor("kwh_in", "Input Energy", "energy", "total_increasing", "kWh", "{{ value_json.kwh_in }}", nullptr, nullptr, 3); break;
            case 14: setSensor("kwh_out", "Output Energy", "energy", "total_increasing", "kWh", "{{ value_json.kwh_out }}", nullptr, nullptr, 3); break;
            case 15: setSensor("temp1", "Temperature 1", "temperature", "measurement", "°C", "{{ value_json.t1 }}", nullptr, nullptr, 1); break;
            case 16: setSensor("temp2", "Temperature 2", "temperature", "measurement", "°C", "{{ value_json.t2 }}", nullptr, nullptr, 1); break;
            case 17: setSensor("temp3", "Temperature 3", "temperature", "measurement", "°C", "{{ value_json.t3 }}", nullptr, nullptr, 1); break;
            case 18: setSensor("fan_rpm", "Fan Speed", nullptr, "measurement", "RPM", "{{ value_json.fan_rpm }}", nullptr, "mdi:fan", 0); break;
            case 19: setSensor("run_sec", "Session Runtime", "duration", "measurement", "s", "{{ value_json.run_sec }}", "diagnostic", nullptr, 0); break;
            case 20: setSensor("countdown_rem", "Shutdown Remaining", "duration", "measurement", "s", "{{ value_json.cd_rem }}", "diagnostic", nullptr, 0); break;
            case 21: setSensor("rssi", "WiFi Signal", "signal_strength", "measurement", "dBm", "{{ value_json.rssi }}", "diagnostic", nullptr, 0); break;
            case 22: setSensor("ip", "IP Address", nullptr, nullptr, nullptr, "{{ value_json.ip }}", "diagnostic", "mdi:ip-network", -1); break;
            case 23: {
                domain = "binary_sensor";
                objId  = "psu_online";
                doc["name"]            = "PSU Online";
                doc["device_class"]    = "connectivity";
                doc["entity_category"] = "diagnostic";
                doc["state_topic"]     = statT;
                doc["value_template"]  = "{{ value_json.online }}";
                doc["payload_on"]      = "ON";
                doc["payload_off"]     = "OFF";
                break;
            }
            case 24: {
                domain = "binary_sensor";
                objId  = "psu_fault";
                doc["name"]                     = "PSU Fault";
                doc["device_class"]             = "problem";
                doc["entity_category"]          = "diagnostic";
                doc["state_topic"]              = statT;
                doc["value_template"]           = "{{ value_json.fault }}";
                doc["payload_on"]               = "ON";
                doc["payload_off"]              = "OFF";
                doc["json_attributes_topic"]    = statT;
                doc["json_attributes_template"] = "{{ {'fault_text': value_json.fault_text} | tojson }}";
                break;
            }
            case 25: {
                domain = "button";
                objId  = "clear_faults";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%sclear_faults", cmdPfx);
                doc["name"]            = "Clear PSU Faults";
                doc["entity_category"] = "diagnostic";
                doc["icon"]            = "mdi:alert-remove-outline";
                doc["command_topic"]   = cmdTopic;
                doc["payload_press"]   = "PRESS";
                break;
            }
            case 26: {
                domain = "button";
                objId  = "wake_display";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%swake_display", cmdPfx);
                doc["name"]            = "Wake OLED Display";
                doc["entity_category"] = "config";
                doc["icon"]            = "mdi:monitor-eye";
                doc["command_topic"]   = cmdTopic;
                doc["payload_press"]   = "PRESS";
                break;
            }
            case 27: {
                domain = "button";
                objId  = "reboot";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%sreboot", cmdPfx);
                doc["name"]            = "Reboot Controller";
                doc["device_class"]    = "restart";
                doc["entity_category"] = "diagnostic";
                doc["command_topic"]   = cmdTopic;
                doc["payload_press"]   = "PRESS";
                break;
            }
            // v2.1 Home Assistant entities
            case 28: {
                domain = "binary_sensor";
                objId  = "safety_latched";
                doc["name"]                     = "Safety Latched";
                doc["device_class"]             = "problem";
                doc["entity_category"]          = "diagnostic";
                doc["state_topic"]              = statT;
                doc["value_template"]           = "{{ value_json.safety_latched }}";
                doc["payload_on"]               = "ON";
                doc["payload_off"]              = "OFF";
                doc["json_attributes_topic"]    = statT;
                doc["json_attributes_template"] = "{{ {'safety_trip_reason': value_json.safety_trip_reason} | tojson }}";
                break;
            }
            case 29: {
                domain = "button";
                objId  = "unlatch_safety";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%sunlatch_safety", cmdPfx);
                doc["name"]            = "Unlatch Safety";
                doc["entity_category"] = "config";
                doc["icon"]            = "mdi:lock-open-alert-outline";
                doc["command_topic"]   = cmdTopic;
                doc["payload_press"]   = "PRESS";
                break;
            }
            case 30: {
                domain = "switch";
                objId  = "arm_cutoff";
                std::snprintf(cmdTopic, sizeof(cmdTopic), "%sarm_cutoff", cmdPfx);
                doc["name"]            = "Arm-then-Cutoff";
                doc["entity_category"] = "config";
                doc["icon"]            = "mdi:power-sleep";
                doc["state_topic"]     = statT;
                doc["value_template"]  = "{{ value_json.arm_cutoff }}";
                doc["command_topic"]   = cmdTopic;
                doc["payload_on"]      = "ON";
                doc["payload_off"]     = "OFF";
                break;
            }
            case 31: setSensor("rated_power", "Rated Power", "power", "measurement", "W", "{{ value_json.rated_power }}", "diagnostic", "mdi:flash-outline", 0); break;
            case 32: setSensor("session_wh", "Session Energy", "energy", "total_increasing", "Wh", "{{ value_json.session_wh }}", nullptr, nullptr, 2); break;
            case 33: setSensor("peak_w", "Session Peak Power", "power", "measurement", "W", "{{ value_json.peak_w }}", nullptr, nullptr, 1); break;
            case 34: setSensor("wifi_bssid", "WiFi BSSID", nullptr, nullptr, nullptr, "{{ value_json.wifi_bssid }}", "diagnostic", "mdi:access-point-network", -1); break;
            case 35: setSensor("wifi_channel", "WiFi Channel", nullptr, nullptr, nullptr, "{{ value_json.wifi_channel }}", "diagnostic", "mdi:wifi-settings", 0); break;
            case 36: setSensor("arm_state", "Arm-Cutoff State", nullptr, nullptr, nullptr, "{{ value_json.arm_state }}", "diagnostic", "mdi:shield-check-outline", -1); break;
            case 37: setSensor("safety_trip_reason", "Safety Trip Reason", nullptr, nullptr, nullptr, "{{ value_json.safety_trip_reason }}", "diagnostic", "mdi:alert-octagon-outline", -1); break;
            default:
                return 1;
        }

        char uniqueId[64];
        std::snprintf(uniqueId, sizeof(uniqueId), "%s_%s", devId, objId);
        doc["unique_id"] = uniqueId;
        doc["object_id"] = uniqueId;

        char discTopic[128];
        std::snprintf(discTopic, sizeof(discTopic), "%s/%s/%s/config", haPrefix, domain, uniqueId);

        String payload;
        serializeJson(doc, payload);

        const int msgId = esp_mqtt_client_enqueue(handle, discTopic, payload.c_str(),
                                                  static_cast<int>(payload.length()), 1, 1, true);
        if (msgId == -2) {
            return 0;  // Outbox temporarily full; retry on next loop tick
        }
        return (msgId >= 0) ? 1 : -1;
    }

    bool publishState(const PsuTelemetry& telem,
                      const DisplayStatus& disp,
                      const WifiStatus& wifi,
                      uint32_t countdownSec,
                      ArmState armState,
                      uint32_t armCutoffRemainSec) {
        (void)armCutoffRemainSec;
        esp_mqtt_client_handle_t handle = nullptr;
        char statT[96];
        bool acAutoOn         = false;
        uint16_t screenOff    = 180;
        bool armCutoffEnabled = false;
        {
            LockGuard lock(mutex);
            if (!client || !status.connected) return false;
            handle           = client;
            acAutoOn         = cachedAcAutoOn;
            screenOff        = cachedScreenOffSec;
            armCutoffEnabled = cachedArmCutoffEnabled;
            copyStr(statT, sizeof(statT), stateTopic);
        }

        const bool hasFault =
            telem.online && (telem.activeFaults != 0 || telem.alertOverTemp || telem.alertFanStall);
        const uint32_t cdMin = (countdownSec > 0) ? ((countdownSec + 59UL) / 60UL) : 0UL;

        JsonDocument doc;
        doc["power"]      = telem.powerOn ? "ON" : "OFF";
        doc["ac_auto_on"] = acAutoOn ? "ON" : "OFF";
        doc["oled"]       = disp.screenOn ? "ON" : "OFF";
        doc["oled_bri"]   = disp.brightness;
        doc["screen_off"] = screenOff;
        doc["countdown"]  = cdMin;
        doc["fan_pct"]    = std::isfinite(telem.fanPct) ? static_cast<int>(std::lround(telem.fanPct)) : 0;

        doc["vin"]        = round1(telem.vin);
        doc["iin"]        = round2(telem.iin);
        doc["win"]        = round1(telem.win);
        doc["vout"]       = round2(telem.vout);
        doc["iout"]       = round2(telem.iout);
        doc["wout"]       = round1(telem.wout);
        doc["eff"]        = round1(telem.eff);
        doc["kwh_in"]     = round3(telem.kwhIn);
        doc["kwh_out"]    = round3(telem.kwhOut);
        doc["t1"]         = round1(telem.temp[0]);
        doc["t2"]         = round1(telem.temp[1]);
        doc["t3"]         = round1(telem.temp[2]);
        doc["fan_rpm"]    = std::isfinite(telem.fanRpm) ? static_cast<int>(std::lround(telem.fanRpm)) : 0;
        doc["run_sec"]    = telem.runSec;
        doc["cd_rem"]     = countdownSec;
        doc["rssi"]       = wifi.staConnected ? static_cast<int>(wifi.rssi) : 0;
        doc["ip"]         = wifi.staConnected ? wifi.ip : "";
        doc["online"]     = telem.online ? "ON" : "OFF";
        doc["fault"]      = hasFault ? "ON" : "OFF";
        doc["fault_text"] = hasFault ? telem.faultText : "OK";

        // v2.1 state fields
        doc["safety_latched"]     = telem.safetyLatched ? "ON" : "OFF";
        doc["safety_trip_reason"] = (telem.safetyLatched && telem.safetyTripReason[0] != '\0')
                                        ? telem.safetyTripReason
                                        : "OK";
        doc["arm_cutoff"]         = armCutoffEnabled ? "ON" : "OFF";
        doc["arm_state"]          = armStateLowerStr(armState);
        doc["rated_power"]        = telem.ratedPowerW;
        doc["session_wh"]         = round2(telem.sessionWh);
        doc["peak_w"]             = round1(telem.peakW);
        doc["wifi_bssid"]         = wifi.staConnected ? wifi.bssid : "";
        doc["wifi_channel"]       = wifi.staConnected ? static_cast<int>(wifi.channel) : 0;

        // Serialize into fixed stack buffer to avoid heap String reallocations on hot path.
        // Use QoS 0 (retain=1) for periodic telemetry so stale snapshots cannot starve discovery/commands.
        char payloadBuf[1280];
        const size_t n = serializeJson(doc, payloadBuf, sizeof(payloadBuf));
        int res = -1;
        if (n > 0 && n < sizeof(payloadBuf)) {
            res = esp_mqtt_client_enqueue(handle, statT, payloadBuf, static_cast<int>(n), 0, 1, true);
        } else {
            String payload;
            serializeJson(doc, payload);
            res = esp_mqtt_client_enqueue(handle, statT, payload.c_str(),
                                          static_cast<int>(payload.length()), 0, 1, true);
        }
        if (res >= 0) {
            LockGuard lock(mutex);
            ++status.publishCount;
            lastStatePubMs  = millis();
            lastStateFailMs = 0;
            return true;
        }
        {
            LockGuard lock(mutex);
            const uint32_t nowMs = millis();
            lastStateFailMs = nowMs ? nowMs : 1UL;
        }
        return false;
    }
};

MqttHa::MqttHa() : _impl(new Impl()) {}

MqttHa::~MqttHa() {
    if (_impl) {
        _impl->stopClient(true);
        delete _impl;
        _impl = nullptr;
    }
}

bool MqttHa::begin(const MqttConfig& cfg, const char* deviceId, const char* deviceName) {
    LockGuard lock(_impl->mutex);
    _impl->cfg            = cfg;
    _impl->status.enabled = cfg.enabled;
    _impl->status.connected = false;
    copyStr(_impl->deviceId, sizeof(_impl->deviceId),
            (deviceId && deviceId[0] != '\0') ? deviceId : "mynova");
    copyStr(_impl->deviceName, sizeof(_impl->deviceName),
            (deviceName && deviceName[0] != '\0') ? deviceName : _impl->deviceId);
    _impl->refreshCachedSettingsFromNvsLocked();
    _impl->rebuildTopicsLocked();
    _impl->configDirty = true;

    Console.printf("[MqttHa] Initialized (enabled=%d, id=%s, name=%s, prefix=%s)\n",
                  cfg.enabled ? 1 : 0, _impl->deviceId, _impl->deviceName, _impl->baseTopic);
    return true;
}

void MqttHa::setDeviceName(const char* deviceName) {
    LockGuard lock(_impl->mutex);
    const char* next = (deviceName && deviceName[0] != '\0') ? deviceName : _impl->deviceId;
    if (std::strcmp(_impl->deviceName, next) == 0) {
        return;
    }
    copyStr(_impl->deviceName, sizeof(_impl->deviceName), next);
    if (_impl->status.connected && _impl->cfg.haDiscovery) {
        _impl->discoveryPending = true;
        _impl->discoveryIndex   = 0;
    }
}

void MqttHa::applyConfig(const MqttConfig& cfg) {
    LockGuard lock(_impl->mutex);
    _impl->refreshCachedSettingsFromNvsLocked();
    if (cfg == _impl->cfg) {
        return;
    }
    _impl->cfg            = cfg;
    _impl->status.enabled = cfg.enabled;
    // Defer rebuildTopicsLocked() to startClientIfReady() so teardown always publishes
    // "offline" to the OLD broker's OLD availability topic (activeAvailTopic).
    _impl->configDirty = true;
}

void MqttHa::syncRuntimeConfig(bool acAutoOn, uint16_t offOnSec, bool armCutoffEnabled) {
    LockGuard lock(_impl->mutex);
    _impl->cachedAcAutoOn         = acAutoOn;
    _impl->cachedScreenOffSec     = offOnSec;
    _impl->cachedArmCutoffEnabled = armCutoffEnabled;
}

void MqttHa::onNetworkStateChange(bool staConnected) {
    LockGuard lock(_impl->mutex);
    if (_impl->staConnected != staConnected) {
        _impl->staConnected = staConnected;
        if (!staConnected) {
            // Do NOT destroy/recreate esp_mqtt_client on transient WiFi drops;
            // let its own task handle disconnect/reconnect without stalling loopTask.
            _impl->status.connected  = false;
            _impl->discoveryPending  = false;
            _impl->reconnectPending  = false;
        } else if (_impl->cfg.enabled && _impl->cfg.host[0] != '\0') {
            if (_impl->client == nullptr) {
                _impl->startPending = true;
            } else {
                _impl->reconnectPending = true;
            }
        }
    }
}

void MqttHa::loop(const PsuTelemetry& telem,
                  const DisplayStatus& disp,
                  const WifiStatus& wifi,
                  uint32_t countdownSec,
                  ArmState armState,
                  uint32_t armCutoffRemainSec) {
    // 1. Apply deferred start/stop/reconfig/reconnect safely on main loop task
    bool needRestart   = false;
    bool shouldRun     = false;
    bool needStart     = false;
    esp_mqtt_client_handle_t reconnHandle = nullptr;
    {
        LockGuard lock(_impl->mutex);
        // Wait for any in-flight async MqttCleanup teardown to finish before starting or
        // stopping again so cleanup tasks and client allocations can never stack on 0MB PSRAM.
        if (!_impl->isCleanupInProgress()) {
            if (_impl->configDirty) {
                _impl->configDirty      = false;
                _impl->startPending     = false;
                _impl->reconnectPending = false;
                needRestart             = true;
                shouldRun               = _impl->cfg.enabled && (_impl->cfg.host[0] != '\0') && _impl->staConnected;
            } else if (_impl->startPending) {
                _impl->startPending = false;
                needStart           = _impl->cfg.enabled && (_impl->cfg.host[0] != '\0') && _impl->staConnected;
            } else if (_impl->reconnectPending) {
                _impl->reconnectPending = false;
                if (_impl->client && !_impl->status.connected && _impl->staConnected) {
                    reconnHandle = _impl->client;
                }
            }
        }
    }
    if (needRestart) {
        _impl->stopClient(false);
        if (shouldRun) {
            if (_impl->isCleanupInProgress()) {
                LockGuard lock(_impl->mutex);
                _impl->startPending = true;
            } else {
                _impl->startClientIfReady();
            }
        }
    } else if (needStart) {
        _impl->startClientIfReady();
    } else if (reconnHandle) {
        esp_mqtt_client_reconnect(reconnHandle);
    }

    // 2. Drain and dispatch queued incoming MQTT commands on main loop task
    std::vector<PendingMqttCmd> cmds;
    {
        LockGuard lock(_impl->mutex);
        if (!_impl->pendingCmds.empty()) {
            cmds.swap(_impl->pendingCmds);
        }
    }
    for (const auto& cmd : cmds) {
        if (std::strcmp(cmd.entity, "power") == 0) {
            bool on = false;
            if (parseBoolPayload(cmd.payload, on) && onPowerCmd) {
                onPowerCmd(on);
            }
        } else if (std::strcmp(cmd.entity, "ac_auto_on") == 0) {
            bool on = false;
            if (parseBoolPayload(cmd.payload, on)) {
                {
                    LockGuard lock(_impl->mutex);
                    _impl->cachedAcAutoOn = on;
                }
                if (onAcAutoOnCmd) onAcAutoOnCmd(on);
            }
        } else if (std::strcmp(cmd.entity, "oled") == 0) {
            bool on = false;
            if (parseBoolPayload(cmd.payload, on) && onDisplayCmd) {
                onDisplayCmd(on, 255u);  // 255 = keep existing brightness
            }
        } else if (std::strcmp(cmd.entity, "oled_bri") == 0) {
            long bri = 0;
            if (parseIntPayload(cmd.payload, bri)) {
                if (bri < 0) bri = 0;
                if (bri > 100) bri = 100;
                if (onDisplayCmd) {
                    onDisplayCmd(bri > 0, static_cast<uint8_t>(bri));
                }
            }
        } else if (std::strcmp(cmd.entity, "screen_off_timeout") == 0) {
            long sec = 0;
            if (parseIntPayload(cmd.payload, sec)) {
                if (sec < 0) sec = 0;
                if (sec > 3600) sec = 3600;
                {
                    LockGuard lock(_impl->mutex);
                    _impl->cachedScreenOffSec = static_cast<uint16_t>(sec);
                }
                if (onScreenOffTimeoutCmd) {
                    onScreenOffTimeoutCmd(static_cast<uint16_t>(sec));
                }
            }
        } else if (std::strcmp(cmd.entity, "countdown") == 0) {
            long mins = 0;
            if (parseIntPayload(cmd.payload, mins)) {
                if (mins < 0) mins = 0;
                if (mins > 1440) mins = 1440;
                if (onCountdownCmd) {
                    onCountdownCmd(static_cast<uint32_t>(mins) * 60UL);
                }
            }
        } else if (std::strcmp(cmd.entity, "fan_speed") == 0) {
            long pct = 0;
            if (parseIntPayload(cmd.payload, pct)) {
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;
                if (onFanCmd) {
                    onFanCmd(static_cast<uint8_t>(pct));
                }
            }
        } else if (std::strcmp(cmd.entity, "clear_faults") == 0) {
            if (strcasecmp(cmd.payload, "PRESS") == 0 && onFaultClearCmd) onFaultClearCmd();
        } else if (std::strcmp(cmd.entity, "wake_display") == 0) {
            if (strcasecmp(cmd.payload, "PRESS") == 0 && onWakeDisplayCmd) onWakeDisplayCmd();
        } else if (std::strcmp(cmd.entity, "reboot") == 0) {
            if (strcasecmp(cmd.payload, "PRESS") == 0 && onRebootCmd) onRebootCmd();
        } else if (std::strcmp(cmd.entity, "unlatch_safety") == 0) {
            if (strcasecmp(cmd.payload, "PRESS") == 0 && onSafetyUnlatchCmd) onSafetyUnlatchCmd();
        } else if (std::strcmp(cmd.entity, "arm_cutoff") == 0) {
            bool en = false;
            if (parseBoolPayload(cmd.payload, en)) {
                {
                    LockGuard lock(_impl->mutex);
                    _impl->cachedArmCutoffEnabled = en;
                }
                if (onArmCutoffCmd) onArmCutoffCmd(en);
            }
        }
    }

    // 3. Bail early if not connected
    bool connected    = false;
    bool discPending  = false;
    bool immNeeded    = false;
    uint32_t intervalMs = 5000UL;
    uint32_t lastPubMs  = 0;
    uint32_t lastFailMs = 0;
    uint32_t lastDiscMs = 0;
    {
        LockGuard lock(_impl->mutex);
        connected = _impl->status.connected;
        if (!connected) return;

        // Re-publish discovery once if PSU MFR metadata or STA IP becomes available after initial connect
        if (_impl->cfg.haDiscovery && !_impl->discoveryPending) {
            const bool mfrNewlyValid = telem.mfrValid && !_impl->discoveryHadMfr;
            const bool ipChanged     = wifi.staConnected && (std::strcmp(wifi.ip, _impl->discoveryIp) != 0);
            if (mfrNewlyValid || ipChanged) {
                _impl->discoveryPending = true;
                _impl->discoveryIndex   = 0;
            }
        }

        discPending = _impl->discoveryPending;
        immNeeded   = _impl->immediatePubNeeded;
        intervalMs  = static_cast<uint32_t>(std::max<uint16_t>(1, _impl->cfg.publishIntervalSec)) * 1000UL;
        lastPubMs   = _impl->lastStatePubMs;
        lastFailMs  = _impl->lastStateFailMs;
        lastDiscMs  = _impl->lastDiscoveryMs;
    }

    const uint32_t nowMs = millis();

    // 4. Paced incremental HA Auto-Discovery publication (weak-WiFi friendly)
    if (discPending && (nowMs - lastDiscMs) >= DISCOVERY_PACE_MS) {
        uint8_t sent = 0;
        while (sent < DISCOVERY_BATCH_SIZE) {
            uint8_t idx = 0;
            {
                LockGuard lock(_impl->mutex);
                if (!_impl->discoveryPending || _impl->discoveryIndex >= TOTAL_DISCOVERY_ENTITIES) {
                    _impl->discoveryPending = false;
                    _impl->discoveryHadMfr  = telem.mfrValid;
                    copyStr(_impl->discoveryIp, sizeof(_impl->discoveryIp), wifi.ip);
                    break;
                }
                idx = _impl->discoveryIndex;
            }

            const int r = _impl->publishDiscoveryEntity(idx, telem, wifi);
            if (r == 1) {
                LockGuard lock(_impl->mutex);
                ++_impl->discoveryIndex;
                _impl->lastDiscoveryMs = nowMs;
                if (_impl->discoveryIndex >= TOTAL_DISCOVERY_ENTITIES) {
                    _impl->discoveryPending   = false;
                    _impl->discoveryHadMfr    = telem.mfrValid;
                    copyStr(_impl->discoveryIp, sizeof(_impl->discoveryIp), wifi.ip);
                    _impl->immediatePubNeeded = true;
                    Console.printf("[MqttHa] Published all %u HA discovery entities\n",
                                  static_cast<unsigned>(TOTAL_DISCOVERY_ENTITIES));
                    break;
                }
                ++sent;
            } else {
                // Outbox full or disconnected; retry on next tick
                LockGuard lock(_impl->mutex);
                _impl->lastDiscoveryMs = nowMs;
                break;
            }
        }
    }

    // 5. Periodic or immediate compact JSON state publication (rate-limited backoff on outbox full)
    const bool backoffReady = (lastFailMs == 0) || (nowMs - lastFailMs) >= STATE_RETRY_BACKOFF_MS;
    if (backoffReady && (immNeeded || (nowMs - lastPubMs) >= intervalMs)) {
        if (_impl->publishState(telem, disp, wifi, countdownSec, armState, armCutoffRemainSec)) {
            LockGuard lock(_impl->mutex);
            _impl->immediatePubNeeded = false;
        }
    }
}

void MqttHa::publishImmediate(const PsuTelemetry& telem,
                              const DisplayStatus& disp,
                              const WifiStatus& wifi,
                              uint32_t countdownSec,
                              ArmState armState,
                              uint32_t armCutoffRemainSec) {
    bool connected = false;
    {
        LockGuard lock(_impl->mutex);
        // Do not publish to a retiring client while configDirty awaits restart in loop()
        if (_impl->configDirty || !_impl->status.connected) {
            _impl->immediatePubNeeded = true;
            return;
        }
        connected = _impl->status.connected;
    }
    if (connected && !_impl->publishState(telem, disp, wifi, countdownSec, armState, armCutoffRemainSec)) {
        LockGuard lock(_impl->mutex);
        _impl->immediatePubNeeded = true;
    }
}

MqttStatus MqttHa::getStatus() const {
    LockGuard lock(_impl->mutex);
    return _impl->status;
}

}  // namespace mynova
