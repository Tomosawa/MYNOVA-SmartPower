#include <Arduino.h>
#include <cmath>
#include <cstdio>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "AppTypes.h"
#include "ConfigStore.h"
#include "DisplayUI.h"
#include "MqttHa.h"
#include "NetManager.h"
#include "PinConfig.h"
#include "PmbusDriver.h"
#include "Scheduler.h"
#include "WebServer.h"

namespace {

using namespace mynova;

// Global core subsystems
ConfigStore gConfigStore;
PmbusDriver gPmbus;
Scheduler   gScheduler;
DisplayUI   gDisplay;
NetManager  gNet;
MqttHa      gMqtt;
WebServer   gWeb;

QueueHandle_t gEventQueue     = nullptr;
TaskHandle_t  gButtonTask     = nullptr;
TaskHandle_t  gPmbusTask      = nullptr;

bool          gOtaValidated   = false;
uint32_t      gBootMs         = 0;
uint32_t      gLastSseMs      = 0;
bool          gImmediateSync  = false;

constexpr uint32_t OTA_VALIDATE_DELAY_MS = 15000UL;
constexpr uint32_t SSE_BROADCAST_INT_MS  = 1000UL;
constexpr uint32_t WDT_TIMEOUT_SEC       = 15;

// Thread-safe event posting (called ONLY from task context, never from ISR)
void postAppEvent(const AppEvent& ev) {
    if (!gEventQueue) return;
    if (xQueueSend(gEventQueue, &ev, pdMS_TO_TICKS(50)) != pdTRUE) {
        Serial.printf("[Main] Event queue full, dropped event type=%u\n",
                      static_cast<unsigned>(ev.type));
    }
}

void postButtonEvent(ButtonId id, ButtonAction action) {
    AppEvent ev;
    ev.type = AppEventType::BUTTON;
    ev.arg1 = static_cast<int32_t>(id);
    ev.arg3 = static_cast<uint32_t>(action);
    postAppEvent(ev);
}

// ============================================================================
// Dedicated 10ms FreeRTOS Button Polling Task (Zero ISR Queue Hazards)
// Supports SINGLE_CLICK, DOUBLE_CLICK, LONG_PRESS on PIN_BTN_L & PIN_BTN_R,
// plus DUAL_HOLD_5S (both buttons held >= 5s) for AP recovery.
// ============================================================================
struct SingleButtonState {
    uint8_t  pin              = 0;
    ButtonId id               = ButtonId::LEFT;
    bool     rawPrev          = false;
    bool     stable           = false;
    uint32_t debounceMs       = 0;
    uint32_t pressStartMs     = 0;
    bool     longFired        = false;
    bool     pendingClick     = false;
    uint32_t lastReleaseMs    = 0;
};

void buttonTaskFunc(void* /*arg*/) {
    constexpr uint32_t DEBOUNCE_MS      = 30;
    constexpr uint32_t LONG_PRESS_MS    = 1000;
    constexpr uint32_t DOUBLE_CLICK_MS  = 280;
    constexpr uint32_t DUAL_HOLD_MS     = 5000;

    pinMode(PIN_BTN_L, INPUT_PULLUP);
    pinMode(PIN_BTN_R, INPUT_PULLUP);

    SingleButtonState btns[2] = {
        {PIN_BTN_L, ButtonId::LEFT},
        {PIN_BTN_R, ButtonId::RIGHT},
    };

    bool     dualActive     = false;
    bool     dualFired      = false;
    uint32_t dualStartMs    = 0;
    bool     suppressSingle = false;

    TickType_t lastWake = xTaskGetTickCount();
    for (;;) {
        const uint32_t nowMs = millis();

        // Update debounced state for each button (active-LOW)
        for (auto& b : btns) {
            const bool rawPressed = (digitalRead(b.pin) == LOW);
            if (rawPressed != b.rawPrev) {
                b.rawPrev = rawPressed;
                b.debounceMs = nowMs;
            }
            if ((nowMs - b.debounceMs) >= DEBOUNCE_MS) {
                if (rawPressed != b.stable) {
                    b.stable = rawPressed;
                    if (b.stable) {
                        b.pressStartMs = nowMs;
                        b.longFired = false;
                    } else if (!suppressSingle) {
                        if (!b.longFired) {
                            if (b.pendingClick && (nowMs - b.lastReleaseMs) <= DOUBLE_CLICK_MS) {
                                b.pendingClick = false;
                                postButtonEvent(b.id, ButtonAction::DOUBLE_CLICK);
                            } else {
                                b.pendingClick = true;
                                b.lastReleaseMs = nowMs;
                            }
                        }
                    }
                }
            }
        }

        const bool bothHeld = btns[0].stable && btns[1].stable;
        if (bothHeld) {
            btns[0].pendingClick = false;
            btns[1].pendingClick = false;
            suppressSingle = true;
            if (!dualActive) {
                dualActive = true;
                dualFired = false;
                dualStartMs = nowMs;
            } else if (!dualFired && (nowMs - dualStartMs) >= DUAL_HOLD_MS) {
                dualFired = true;
                postButtonEvent(ButtonId::BOTH, ButtonAction::DUAL_HOLD_5S);
                AppEvent apEv;
                apEv.type = AppEventType::WIFI_AP_RECOVERY;
                postAppEvent(apEv);
            }
        } else {
            if (dualActive && !btns[0].stable && !btns[1].stable) {
                dualActive = false;
                suppressSingle = false;
            }

            if (!suppressSingle) {
                for (auto& b : btns) {
                    if (b.stable && !b.longFired && (nowMs - b.pressStartMs) >= LONG_PRESS_MS) {
                        b.longFired = true;
                        b.pendingClick = false;
                        postButtonEvent(b.id, ButtonAction::LONG_PRESS);
                    }
                    if (!b.stable && b.pendingClick && (nowMs - b.lastReleaseMs) > DOUBLE_CLICK_MS) {
                        b.pendingClick = false;
                        postButtonEvent(b.id, ButtonAction::SINGLE_CLICK);
                    }
                }
            }
        }

        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(10));
    }
}

// ============================================================================
// Dedicated 1 Hz PMBus Telemetry + Offline Scheduler Task
// ============================================================================
void pmbusSchedulerTaskFunc(void* /*arg*/) {
    bool     prevOnline      = false;
    bool     prevPowerOn     = false;
    bool     prevOverTemp    = false;
    bool     prevFanStall    = false;
    uint16_t prevActiveFault = 0;
    float    baselineWout    = 0.0f;
    uint8_t  loadStepStreak  = 0;
    bool     baselineInit    = false;

    TickType_t lastWake = xTaskGetTickCount();
    for (;;) {
        gPmbus.poll();
        const PsuTelemetry                    telem = gPmbus.getTelemetry();
        const ConfigStore::PmbusRuntimeConfig rtCfg = gConfigStore.getPmbusRuntimeConfig();

        // Apply saved manual fan target when PSU comes online (boot or hot-reconnect)
        if (telem.online && !prevOnline) {
            if (rtCfg.fanTargetPct > 0) {
                gPmbus.setFanSpeedPct(rtCfg.fanTargetPct);
            }
        }
        prevOnline = telem.online;

        // Tick offline countdown + conditional tasks + NTP period tasks (thread-safe tz offset)
        gScheduler.tick(telem, gNet.isTimeSynced(), gNet.getTzOffsetMin());

        // Wear-leveled periodic kWh energy save
        if (telem.online) {
            gConfigStore.saveEnergy(telem.kwhIn, telem.kwhOut, false);
        }

        // Detect main rail power transition
        if (telem.powerOn != prevPowerOn) {
            prevPowerOn = telem.powerOn;
            baselineWout = telem.wout;
            loadStepStreak = 0;
            AppEvent ev;
            ev.type = AppEventType::DISPLAY_WAKE;
            ev.arg1 = telem.powerOn ? 1 : 0;
            postAppEvent(ev);
        }

        // Detect load-step wake (|delta Wout| >= rtCfg.loadDeltaW sustained 2s)
        if (telem.online && rtCfg.wakeOnLoad) {
            if (!baselineInit) {
                baselineWout = telem.wout;
                baselineInit = true;
            } else {
                const float delta = std::fabs(telem.wout - baselineWout);
                if (delta >= rtCfg.loadDeltaW) {
                    if (++loadStepStreak >= 2) {
                        baselineWout = telem.wout;
                        loadStepStreak = 0;
                        AppEvent ev;
                        ev.type = AppEventType::DISPLAY_WAKE;
                        ev.arg1 = 2;  // load-step wake
                        postAppEvent(ev);
                    }
                } else {
                    loadStepStreak = 0;
                    // Slowly track gentle drift
                    baselineWout = baselineWout * 0.9f + telem.wout * 0.1f;
                }
            }
        }

        // Detect new safety alerts (over-temp, fan-stall, or PMBus fault)
        int32_t alertMask = 0;
        if (telem.alertOverTemp && !prevOverTemp) alertMask |= 0x01;
        if (telem.alertFanStall && !prevFanStall) alertMask |= 0x02;
        if (telem.activeFaults != 0 && telem.activeFaults != prevActiveFault) alertMask |= 0x04;
        prevOverTemp    = telem.alertOverTemp;
        prevFanStall    = telem.alertFanStall;
        prevActiveFault = telem.activeFaults;

        if (alertMask != 0) {
            AppEvent ev;
            ev.type = AppEventType::SAFETY_ALERT;
            ev.arg1 = alertMask;
            postAppEvent(ev);
        }

        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(1000));
    }
}

// ============================================================================
// Centralized Event Dispatcher (runs in loop() on Core 1)
// ============================================================================
void handleAppEvent(const AppEvent& ev) {
    switch (ev.type) {
        case AppEventType::BUTTON: {
            ButtonEvent bev;
            bev.id          = static_cast<ButtonId>(ev.arg1);
            bev.action      = static_cast<ButtonAction>(ev.arg3);
            bev.timestampMs = millis();
            gDisplay.handleButton(bev, gPmbus.getTelemetry(), gNet.getStatus(), gMqtt.getStatus());
            break;
        }

        case AppEventType::POWER_SET: {
            const bool on = (ev.arg1 != 0);
            gPmbus.setPower(on);
            gDisplay.notifyPowerChange(on);
            gImmediateSync = true;
            break;
        }

        case AppEventType::FAN_SET: {
            const uint8_t pct = static_cast<uint8_t>(ev.arg1 < 0 ? 0 : (ev.arg1 > 100 ? 100 : ev.arg1));
            gPmbus.setFanSpeedPct(pct);
            gConfigStore.updateConfig([pct](AppConfig& cfg) { cfg.fanTargetPct = pct; });
            gDisplay.setFanTargetPct(pct);
            gImmediateSync = true;
            break;
        }

        case AppEventType::DISPLAY_SET: {
            if (ev.arg3 <= 100u) {
                const uint8_t bri = static_cast<uint8_t>(ev.arg3);
                gDisplay.setBrightness(bri);
                gConfigStore.updateConfig([bri](AppConfig& cfg) { cfg.display.brightness = bri; });
            }
            if (ev.arg1 == 0) {
                gDisplay.setScreenOn(false);
            } else if (ev.arg1 == 1) {
                gDisplay.setScreenOn(true);
            }
            gImmediateSync = true;
            break;
        }

        case AppEventType::DISPLAY_WAKE: {
            gDisplay.wake();
            if (ev.arg1 == 0 || ev.arg1 == 1) {
                gImmediateSync = true;
            }
            break;
        }

        case AppEventType::CONFIG_CHANGED: {
            const AppConfig cfg = gConfigStore.getConfig();
            gDisplay.applyConfig(cfg.display);
            gDisplay.setAcAutoOn(cfg.acAutoOn);
            gDisplay.setStaEnabled(cfg.wifi.staEnabled);
            gDisplay.setFanTargetPct(cfg.fanTargetPct);
            gDisplay.setTzOffsetMin(cfg.ntp.tzOffsetMin);
            gNet.applyWifiConfig(cfg.wifi);
            gNet.applyNtpConfig(cfg.ntp);
            gMqtt.syncRuntimeConfig(cfg.acAutoOn, cfg.display.offOnSec);
            gMqtt.applyConfig(cfg.mqtt);
            gWeb.applyAuthConfig(cfg.auth);
            gImmediateSync = true;
            break;
        }

        case AppEventType::TASKS_CHANGED: {
            if (!gConfigStore.saveTasks(gScheduler.getPeriodTasks(), gScheduler.getCondTasks())) {
                Serial.println("[Main] Warning: failed to persist scheduled tasks to NVS");
            }
            break;
        }

        case AppEventType::FAULT_CLEAR: {
            gPmbus.clearFaults();
            gDisplay.showToast("Faults Cleared");
            gImmediateSync = true;
            break;
        }

        case AppEventType::ENERGY_RESET: {
            gPmbus.resetEnergy();
            gConfigStore.saveEnergy(0.0, 0.0, true);
            gDisplay.showToast("Energy Reset");
            gImmediateSync = true;
            break;
        }

        case AppEventType::COUNTDOWN_SET: {
            gScheduler.setCountdown(ev.arg3);
            gImmediateSync = true;
            break;
        }

        case AppEventType::ALARM_TRIGGER: {
            const bool on = (ev.arg1 != 0);
            gPmbus.setPower(on);
            gDisplay.notifyPowerChange(on);
            gDisplay.showToast(on ? "Schedule: ON" : "Schedule: OFF");
            gImmediateSync = true;
            break;
        }

        case AppEventType::SAFETY_ALERT: {
            const PsuTelemetry t = gPmbus.getTelemetry();
            const char* title = "PSU FAULT";
            if (ev.arg1 & 0x01) title = "OVER TEMP!";
            else if (ev.arg1 & 0x02) title = "FAN STALL!";
            gDisplay.notifyAlert(title, t.faultText);
            gImmediateSync = true;
            break;
        }

        case AppEventType::WIFI_AP_RECOVERY: {
            gNet.startApRecovery();
            gDisplay.showToast("AP Rescue Enabled", 3000);
            break;
        }

        case AppEventType::REBOOT: {
            const PsuTelemetry t = gPmbus.getTelemetry();
            gConfigStore.saveEnergy(t.kwhIn, t.kwhOut, true);
            gDisplay.showToast("Rebooting...", 1500);
            vTaskDelay(pdMS_TO_TICKS(500));
            ESP.restart();
            break;
        }

        case AppEventType::FACTORY_RESET: {
            gScheduler.clearAll();
            gPmbus.resetEnergy();
            gConfigStore.factoryReset();
            gDisplay.showToast("Factory Reset...", 1500);
            vTaskDelay(pdMS_TO_TICKS(600));
            ESP.restart();
            break;
        }

        default:
            break;
    }
}

void buildDeviceId(const char* mac, char* out, size_t outSize) {
    // Strip colons from MAC -> e.g. "mynova_aabbccddeeff"
    char hex[13] = {0};
    size_t j = 0;
    if (mac) {
        for (size_t i = 0; mac[i] != '\0' && j < 12; ++i) {
            if (mac[i] != ':') {
                char c = mac[i];
                if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
                hex[j++] = c;
            }
        }
    }
    if (j == 0) {
        std::snprintf(out, outSize, "mynova_s3");
    } else {
        std::snprintf(out, outSize, "mynova_%s", hex + (j >= 6 ? j - 6 : 0));
    }
}

void setupWatchdog() {
    // Arduino Core 3.x (ESP-IDF 5.x) initializes TWDT at boot; reconfigure cleanly.
    esp_task_wdt_config_t wdtCfg{};
    wdtCfg.timeout_ms     = WDT_TIMEOUT_SEC * 1000u;
    wdtCfg.idle_core_mask = 0;
    wdtCfg.trigger_panic  = true;

    esp_err_t err = esp_task_wdt_reconfigure(&wdtCfg);
    if (err == ESP_ERR_INVALID_STATE) {
        esp_task_wdt_init(&wdtCfg);
    }
    esp_task_wdt_add(nullptr);  // Subscribe loopTask
}

}  // namespace

void setup() {
    Serial.begin(115200);
    gBootMs = millis();

    const esp_reset_reason_t reason = esp_reset_reason();
    Serial.println();
    Serial.printf("=== MYNOVA-SmartPower v%s (%dMB Flash) ===\n",
                  MYNOVA_FW_VERSION, MYNOVA_FLASH_MB);
    Serial.printf("[Boot] Reset reason: %s (%d), Free heap: %lu B\n",
                  resetReasonToStr(static_cast<int>(reason)),
                  static_cast<int>(reason),
                  static_cast<unsigned long>(ESP.getFreeHeap()));

    gEventQueue = xQueueCreate(32, sizeof(AppEvent));

    // 1. Load NVS configuration, energy counters, and scheduled tasks
    gConfigStore.begin();
    const AppConfig   cfg    = gConfigStore.getConfig();
    const EnergyStats energy = gConfigStore.getEnergy();

    // 2. Initialize OLED display early for immediate visual feedback
    gDisplay.begin(cfg.display);
    gDisplay.setAcAutoOn(cfg.acAutoOn);
    gDisplay.setStaEnabled(cfg.wifi.staEnabled);
    gDisplay.setFanTargetPct(cfg.fanTargetPct);
    gDisplay.setTzOffsetMin(cfg.ntp.tzOffsetMin);

    // 3. Initialize PMBus hardware & restore persisted energy counters
    gPmbus.begin(&Wire1, PIN_PMBUS_SDA, PIN_PMBUS_SCL, PIN_SW_PSON, PIN_SW_PSKILL, PMBUS_ADDR);
    gPmbus.setEnergy(energy.kwhIn, energy.kwhOut);
    if (cfg.acAutoOn) {
        Serial.println("[Boot] AC Auto Power-On enabled -> powering ON PSU");
        gPmbus.powerOn();
    }

    // 4. Initialize Scheduler and load saved tasks (offline tasks work immediately)
    gScheduler.begin(
        [](bool powerOn) {
            AppEvent ev;
            ev.type = AppEventType::ALARM_TRIGGER;
            ev.arg1 = powerOn ? 1 : 0;
            postAppEvent(ev);
        },
        []() {
            AppEvent ev;
            ev.type = AppEventType::TASKS_CHANGED;
            postAppEvent(ev);
        });
    {
        std::vector<PeriodTask> pTasks;
        std::vector<CondTask>   cTasks;
        gConfigStore.loadTasks(pTasks, cTasks);
        gScheduler.loadTasks(pTasks, cTasks);
    }

    // 5. Wire DisplayUI callbacks
    gDisplay.onPowerRequest = [](bool on) {
        AppEvent ev;
        ev.type = AppEventType::POWER_SET;
        ev.arg1 = on ? 1 : 0;
        postAppEvent(ev);
    };
    gDisplay.onFanCommit = [](uint8_t pct) {
        if (pct > 100) pct = 100;
        gPmbus.setFanSpeedPct(pct);
        gConfigStore.updateConfig([pct](AppConfig& c) { c.fanTargetPct = pct; });
        gDisplay.setFanTargetPct(pct);
        gImmediateSync = true;
    };
    gDisplay.onBrightnessCommit = [](uint8_t pct) {
        AppEvent ev;
        ev.type = AppEventType::DISPLAY_SET;
        ev.arg1 = -1;
        ev.arg3 = pct;
        postAppEvent(ev);
    };
    gDisplay.onAutoOffCommit = [](uint16_t sec) {
        AppConfig updated;
        gConfigStore.updateConfig([sec](AppConfig& c) { c.display.offOnSec = sec; }, &updated);
        gMqtt.syncRuntimeConfig(updated.acAutoOn, updated.display.offOnSec);
        gImmediateSync = true;
    };
    gDisplay.onAcAutoOnCommit = [](bool acAutoOn) {
        AppConfig updated;
        gConfigStore.updateConfig([acAutoOn](AppConfig& c) { c.acAutoOn = acAutoOn; }, &updated);
        gMqtt.syncRuntimeConfig(updated.acAutoOn, updated.display.offOnSec);
        gImmediateSync = true;
    };
    gDisplay.onStaToggleRequest = [](bool staEn) {
        bool apForced = false;
        AppConfig updated;
        gConfigStore.updateConfig([staEn, &apForced](AppConfig& c) {
            c.wifi.staEnabled = staEn;
            if (!staEn && !c.wifi.apEnabled) {
                c.wifi.apEnabled = true;
                apForced = true;
            }
        }, &updated);
        gDisplay.setStaEnabled(updated.wifi.staEnabled);
        gNet.applyWifiConfig(updated.wifi);
        if (staEn) {
            gDisplay.showToast(updated.wifi.staSsid[0] != '\0' ? "WiFi STA: ON" : "STA ON (No SSID)", 1800);
        } else if (apForced) {
            gDisplay.showToast("STA OFF (AP ON)", 2000);
        } else {
            const bool apNow = gNet.getStatus().apActive;
            gDisplay.showToast(apNow ? "STA OFF (AP Kept)" : "WiFi STA: OFF", 1800);
        }
        gImmediateSync = true;
    };
    gDisplay.onApToggleRequest = [](bool apEn) {
        gNet.setApEnabled(apEn);
        const bool nowActive = gNet.getStatus().apActive;
        if (apEn) {
            gDisplay.showToast(nowActive ? "AP Enabled" : "AP Start Failed", 1800);
        } else {
            gDisplay.showToast(!nowActive ? "AP Disabled" : "AP Kept: No STA", 2000);
        }
        gImmediateSync = true;
    };
    gDisplay.onFaultClearRequest = []() {
        AppEvent ev;
        ev.type = AppEventType::FAULT_CLEAR;
        postAppEvent(ev);
    };
    gDisplay.onRebootRequest = []() {
        AppEvent ev;
        ev.type = AppEventType::REBOOT;
        postAppEvent(ev);
    };

    // 6. Initialize Network Manager (WiFi STA/AP + mDNS + non-blocking SNTP)
    gNet.onStaStateChange = [](bool staConnected) {
        gMqtt.onNetworkStateChange(staConnected);
    };
    gNet.begin(cfg.wifi, cfg.ntp);

    // 7. Initialize Home Assistant MQTT client
    char deviceId[32];
    buildDeviceId(gNet.getStatus().mac, deviceId, sizeof(deviceId));
    gMqtt.onPowerCmd = [](bool on) {
        AppEvent ev;
        ev.type = AppEventType::POWER_SET;
        ev.arg1 = on ? 1 : 0;
        postAppEvent(ev);
    };
    gMqtt.onAcAutoOnCmd = [](bool acOn) {
        AppConfig updated;
        gConfigStore.updateConfig([acOn](AppConfig& c) { c.acAutoOn = acOn; }, &updated);
        gDisplay.setAcAutoOn(acOn);
        gMqtt.syncRuntimeConfig(updated.acAutoOn, updated.display.offOnSec);
        gImmediateSync = true;
    };
    gMqtt.onDisplayCmd = [](bool on, uint8_t bri) {
        AppEvent ev;
        ev.type = AppEventType::DISPLAY_SET;
        ev.arg1 = on ? 1 : 0;
        ev.arg3 = bri;
        postAppEvent(ev);
    };
    gMqtt.onScreenOffTimeoutCmd = [](uint16_t sec) {
        gConfigStore.updateConfig([sec](AppConfig& c) { c.display.offOnSec = sec; });
        AppEvent ev;
        ev.type = AppEventType::CONFIG_CHANGED;
        postAppEvent(ev);
    };
    gMqtt.onCountdownCmd = [](uint32_t sec) {
        AppEvent ev;
        ev.type = AppEventType::COUNTDOWN_SET;
        ev.arg3 = sec;
        postAppEvent(ev);
    };
    gMqtt.onFanCmd = [](uint8_t pct) {
        AppEvent ev;
        ev.type = AppEventType::FAN_SET;
        ev.arg1 = pct;
        postAppEvent(ev);
    };
    gMqtt.onFaultClearCmd = []() {
        AppEvent ev;
        ev.type = AppEventType::FAULT_CLEAR;
        postAppEvent(ev);
    };
    gMqtt.onWakeDisplayCmd = []() {
        AppEvent ev;
        ev.type = AppEventType::DISPLAY_WAKE;
        ev.arg1 = 3;
        postAppEvent(ev);
    };
    gMqtt.onRebootCmd = []() {
        AppEvent ev;
        ev.type = AppEventType::REBOOT;
        postAppEvent(ev);
    };
    gMqtt.begin(cfg.mqtt, deviceId);
    gMqtt.syncRuntimeConfig(cfg.acAutoOn, cfg.display.offOnSec);

    // 8. Initialize Web Server (PROGMEM gzipped UI + REST + SSE + Web OTA)
    WebServerDeps webDeps;
    webDeps.configStore = &gConfigStore;
    webDeps.pmbus       = &gPmbus;
    webDeps.scheduler   = &gScheduler;
    webDeps.displayUI   = &gDisplay;
    webDeps.netManager  = &gNet;
    webDeps.mqttHa      = &gMqtt;
    webDeps.postEvent   = postAppEvent;
    gWeb.begin(webDeps);

    // 9. Launch FreeRTOS worker tasks
    xTaskCreatePinnedToCore(buttonTaskFunc, "ButtonTask", 3072, nullptr, 3, &gButtonTask, 1);
    xTaskCreatePinnedToCore(pmbusSchedulerTaskFunc, "PmbusTask", 8192, nullptr, 2, &gPmbusTask, 1);

    // 10. Subscribe main loop to Task Watchdog
    setupWatchdog();
    Serial.println("[Boot] All subsystems started cleanly");
}

void loop() {
    esp_task_wdt_reset();

    // Mark OTA image valid after 15s of healthy operation to prevent rollback
    if (!gOtaValidated && (millis() - gBootMs) >= OTA_VALIDATE_DELAY_MS) {
        gOtaValidated = true;
        const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            Serial.println("[OTA] Running image marked valid (rollback cancelled)");
        }
    }

    // Drain application event queue
    AppEvent ev;
    while (gEventQueue && xQueueReceive(gEventQueue, &ev, 0) == pdTRUE) {
        handleAppEvent(ev);
    }

    // Service non-blocking network/DNS/SNTP loop
    gNet.loop();

    // Snapshot runtime state for UI, MQTT, and Web SSE
    const PsuTelemetry  telem     = gPmbus.getTelemetry();
    const WifiStatus    wifi      = gNet.getStatus();
    const MqttStatus    mqtt      = gMqtt.getStatus();
    const uint32_t      countdown = gScheduler.getCountdownRemaining();
    const bool          synced    = gNet.isTimeSynced();

    // Update OLED display
    gDisplay.update(telem, wifi, mqtt, countdown, synced);
    const DisplayStatus disp = gDisplay.getStatus();

    // Service MQTT & Web SSE
    if (gImmediateSync) {
        gImmediateSync = false;
        gMqtt.publishImmediate(telem, disp, wifi, countdown);
        gWeb.broadcastTelemetry(telem, disp, wifi, mqtt, countdown);
        gLastSseMs = millis();
    } else {
        gMqtt.loop(telem, disp, wifi, countdown);
        const uint32_t nowMs = millis();
        if ((nowMs - gLastSseMs) >= SSE_BROADCAST_INT_MS) {
            gLastSseMs = nowMs;
            gWeb.broadcastTelemetry(telem, disp, wifi, mqtt, countdown);
        }
    }
    gWeb.loop();

    // Yield (~60 Hz cadence for smooth OLED animations without starving idle/WiFi)
    vTaskDelay(pdMS_TO_TICKS(15));
}
