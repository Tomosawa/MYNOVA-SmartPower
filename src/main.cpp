#include <Arduino.h>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "AppTypes.h"
#include "ConfigStore.h"
#include "DisplayUI.h"
#include "EventLog.h"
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
EventLog    gEventLog;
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

// Thread-safe helper to obtain current epoch seconds (0 if SNTP unsynced)
int64_t currentEpochSec() {
    if (!gNet.isTimeSynced()) {
        return 0;
    }
    time_t nowSec = 0;
    time(&nowSec);
    return (nowSec > 1672531200) ? static_cast<int64_t>(nowSec) : 0;
}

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
    ev.type   = AppEventType::BUTTON;
    ev.arg1   = static_cast<int32_t>(id);
    ev.arg3   = static_cast<uint32_t>(action);
    ev.source = EventSource::BUTTON;
    postAppEvent(ev);
}

// Centralized gated PSU power switching with safety latch enforcement + Black-Box logging
void executePowerCommand(bool on, EventSource src, bool fromSchedule) {
    const char* srcStr = (src != EventSource::UNKNOWN)
                             ? eventSourceToStr(src)
                             : (fromSchedule ? "Schedule" : "Web");

    if (on && gPmbus.isSafetyLatched()) {
        Serial.printf("[Main] Blocked Power ON (%s): safety latched\n", srcStr);
        gDisplay.showToast("Safety Latched! Clear first", 3000);
        gImmediateSync = true;
        return;
    }

    const PsuTelemetry before = gPmbus.getTelemetry();
    gPmbus.setPower(on);
    gDisplay.notifyPowerChange(on);

    if (fromSchedule) {
        if (src == EventSource::ARM_CUTOFF) {
            gDisplay.showToast("ArmCutoff: OFF", 2500);
        } else if (src == EventSource::COUNTDOWN) {
            gDisplay.showToast("Countdown: OFF", 2500);
        } else {
            gDisplay.showToast(on ? "Schedule: ON" : "Schedule: OFF");
        }
    }

    char detail[48];
    if (on) {
        std::snprintf(detail, sizeof(detail), "Power ON (%s)", srcStr);
        gEventLog.record(EventType::POWER_ON, srcStr, detail, currentEpochSec());
    } else {
        std::snprintf(detail, sizeof(detail), "OFF %.1fW / %.1fWh",
                      static_cast<double>(before.wout),
                      static_cast<double>(before.sessionWh));
        gEventLog.record(EventType::POWER_OFF, srcStr, detail, currentEpochSec());
    }
    gImmediateSync = true;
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
                apEv.type   = AppEventType::WIFI_AP_RECOVERY;
                apEv.source = EventSource::BUTTON;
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
// Dedicated 1 Hz PMBus Telemetry + Fast 200ms Safety Protection + Fan Curve +
// Offline Scheduler Task
// ============================================================================
void pmbusSchedulerTaskFunc(void* /*arg*/) {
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
        PsuTelemetry telem = gPmbus.getTelemetry();
        const ConfigStore::PmbusRuntimeConfig rtCfg = gConfigStore.getPmbusRuntimeConfig();

        // v2.1 Software Safety Protection:
        // On any threshold violation while powerOn, immediately switch to 200ms fast
        // re-check (3 consecutive samples = ~400ms confirmation) before cutting power.
        char        tripReason[48] = "";
        EventSource tripSource     = EventSource::UNKNOWN;
        if (telem.online && telem.powerOn &&
            gPmbus.hasSafetyViolationCached(tripReason, sizeof(tripReason), &tripSource)) {
            bool confirmed = true;
            for (int attempt = 0; attempt < 2; ++attempt) {
                vTaskDelay(pdMS_TO_TICKS(200));
                if (!gPmbus.checkSafetyThresholdFast(tripReason, sizeof(tripReason), &tripSource)) {
                    confirmed = false;
                    break;
                }
            }
            if (confirmed) {
                gPmbus.triggerSafetyLatch(tripReason);
                gEventLog.record(EventType::SAFETY_TRIP,
                                 eventSourceToStr(tripSource),
                                 tripReason,
                                 currentEpochSec());
                AppEvent tripEv;
                tripEv.type   = AppEventType::SAFETY_TRIP;
                tripEv.source = tripSource;
                postAppEvent(tripEv);
                telem = gPmbus.getTelemetry();
                lastWake = xTaskGetTickCount();
            }
        }

        // v2.1 Fan Keep-Alive & 3-Point Thermal Curve
        gPmbus.applyFanControl(millis());

        // Tick offline countdown + Arm-then-Cutoff + conditional tasks + NTP period tasks
        gScheduler.tick(telem, gNet.isTimeSynced(), gNet.getTzOffsetMin());

        // Wear-leveled periodic kWh energy save
        if (telem.online) {
            gConfigStore.saveEnergy(telem.kwhIn, telem.kwhOut, false);
        }

        // Detect main rail power transition
        if (telem.powerOn != prevPowerOn) {
            prevPowerOn    = telem.powerOn;
            baselineWout   = telem.wout;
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
                        baselineWout   = telem.wout;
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

        // Detect new hardware/PMBus safety alerts (over-temp, fan-stall, or PMBus fault)
        int32_t alertMask = 0;
        if (telem.alertOverTemp && !prevOverTemp) alertMask |= 0x01;
        if (telem.alertFanStall && !prevFanStall) alertMask |= 0x02;
        if (telem.activeFaults != 0 && telem.activeFaults != prevActiveFault) alertMask |= 0x04;
        prevOverTemp    = telem.alertOverTemp;
        prevFanStall    = telem.alertFanStall;
        prevActiveFault = telem.activeFaults;

        if (alertMask != 0) {
            gEventLog.record(EventType::FAULT, "PMBus", telem.faultText, currentEpochSec());
            AppEvent ev;
            ev.type   = AppEventType::SAFETY_ALERT;
            ev.arg1   = alertMask;
            ev.source = EventSource::PMBUS;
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
            executePowerCommand(on, ev.source, false);
            break;
        }

        case AppEventType::FAN_SET: {
            const uint8_t pct = static_cast<uint8_t>(ev.arg1 < 0 ? 0 : (ev.arg1 > 100 ? 100 : ev.arg1));
            AppConfig updated;
            gConfigStore.updateConfig([pct](AppConfig& cfg) {
                cfg.fanTargetPct  = pct;
                cfg.fan.manualPct = pct;
                cfg.fan.mode      = (pct > 0) ? FanMode::MANUAL : FanMode::AUTO;
            }, &updated);
            gPmbus.setFanControlConfig(updated.fan);
            gPmbus.setFanSpeedPct(pct);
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
            gPmbus.setSafetyConfig(cfg.safety);
            gPmbus.setFanControlConfig(cfg.fan);
            gScheduler.setArmCutoffConfig(cfg.armCutoff);
            gDisplay.applyConfig(cfg.display);
            gDisplay.setAcAutoOn(cfg.acAutoOn);
            gDisplay.setStaEnabled(cfg.wifi.staEnabled);
            gDisplay.setFanTargetPct(cfg.fanTargetPct);
            gDisplay.setTzOffsetMin(cfg.ntp.tzOffsetMin);
            gNet.applyWifiConfig(cfg.wifi);
            gNet.applyNtpConfig(cfg.ntp);
            gMqtt.syncRuntimeConfig(cfg.acAutoOn, cfg.display.offOnSec, cfg.armCutoff.enabled);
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
            const bool wasLatched = gPmbus.unlatchSafety();
            gPmbus.clearFaults();
            gDisplay.setSafetyLatched(false, "");
            if (wasLatched) {
                const char* srcStr = (ev.source != EventSource::UNKNOWN) ? eventSourceToStr(ev.source) : "Web";
                gEventLog.record(EventType::SAFETY_UNLATCH, srcStr, "Safety latch cleared", currentEpochSec());
                gDisplay.showToast("Safety Unlatched", 2200);
            } else {
                gDisplay.showToast("Faults Cleared");
            }
            gImmediateSync = true;
            break;
        }

        case AppEventType::SAFETY_TRIP: {
            const PsuTelemetry t = gPmbus.getTelemetry();
            gDisplay.setSafetyLatched(t.safetyLatched, t.safetyTripReason);
            gDisplay.notifyPowerChange(false);
            gDisplay.notifyAlert("SAFETY TRIP!",
                                 t.safetyTripReason[0] != '\0' ? t.safetyTripReason : "Protection Tripped");
            gImmediateSync = true;
            break;
        }

        case AppEventType::SAFETY_UNLATCH: {
            const bool wasLatched = gPmbus.unlatchSafety();
            gPmbus.clearFaults();
            gDisplay.setSafetyLatched(false, "");
            const char* srcStr = (ev.source != EventSource::UNKNOWN) ? eventSourceToStr(ev.source) : "Web";
            if (wasLatched) {
                gEventLog.record(EventType::SAFETY_UNLATCH, srcStr, "Safety latch cleared", currentEpochSec());
                gDisplay.showToast("Safety Unlatched", 2200);
            } else {
                gDisplay.showToast("Faults Cleared");
            }
            gImmediateSync = true;
            break;
        }

        case AppEventType::ARM_CUTOFF_SET: {
            const bool en = (ev.arg1 != 0);
            AppConfig updated;
            gConfigStore.updateConfig([en](AppConfig& c) { c.armCutoff.enabled = en; }, &updated);
            gScheduler.setArmCutoffConfig(updated.armCutoff);
            gMqtt.syncRuntimeConfig(updated.acAutoOn, updated.display.offOnSec, updated.armCutoff.enabled);
            gDisplay.showToast(en ? "ArmCutoff: ON" : "ArmCutoff: OFF", 1800);
            gImmediateSync = true;
            break;
        }

        case AppEventType::OTA_STATE: {
            const bool active = (ev.arg1 != 0);
            gNet.setOtaActive(active);
            gEventLog.record(EventType::OTA, "OTA",
                             active ? "Web OTA started" : "Web OTA finished",
                             currentEpochSec());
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
            executePowerCommand(on, ev.source, true);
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
            gEventLog.clear(true);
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

    // 1. Load NVS configuration, energy counters, and Black-Box event log
    gConfigStore.begin();
    gEventLog.begin(&gConfigStore);
    {
        char bootDetail[48];
        std::snprintf(bootDetail, sizeof(bootDetail), "Reset:%s v%s",
                      resetReasonToStr(static_cast<int>(reason)), MYNOVA_FW_VERSION);
        gEventLog.record(EventType::BOOT, "Boot", bootDetail, 0);
    }
    const AppConfig   cfg    = gConfigStore.getConfig();
    const EnergyStats energy = gConfigStore.getEnergy();

    // 2. Initialize OLED display early for immediate visual feedback
    gDisplay.begin(cfg.display);
    gDisplay.setAcAutoOn(cfg.acAutoOn);
    gDisplay.setStaEnabled(cfg.wifi.staEnabled);
    gDisplay.setFanTargetPct(cfg.fanTargetPct);
    gDisplay.setTzOffsetMin(cfg.ntp.tzOffsetMin);

    // 3. Initialize PMBus hardware, v2.1 safety & fan curve configs, and energy counters
    gPmbus.begin(&Wire1, PIN_PMBUS_SDA, PIN_PMBUS_SCL, PIN_SW_PSON, PIN_SW_PSKILL, PMBUS_ADDR);
    gPmbus.setSafetyConfig(cfg.safety);
    gPmbus.setFanControlConfig(cfg.fan);
    gPmbus.setEnergy(energy.kwhIn, energy.kwhOut);
    if (cfg.acAutoOn && !gPmbus.isSafetyLatched()) {
        Serial.println("[Boot] AC Auto Power-On enabled -> powering ON PSU");
        gPmbus.powerOn();
        gEventLog.record(EventType::POWER_ON, "ACAuto", "Boot AC Auto Power-On", 0);
    }

    // 4. Initialize Scheduler (with v2.1 Arm-then-Cutoff + EventSource tracking) and load saved tasks
    gScheduler.beginWithSource(
        [](bool powerOn, EventSource src) {
            AppEvent ev;
            ev.type   = AppEventType::ALARM_TRIGGER;
            ev.arg1   = powerOn ? 1 : 0;
            ev.source = src;
            postAppEvent(ev);
        },
        []() {
            AppEvent ev;
            ev.type = AppEventType::TASKS_CHANGED;
            postAppEvent(ev);
        });
    gScheduler.setArmCutoffConfig(cfg.armCutoff);
    {
        std::vector<PeriodTask> pTasks;
        std::vector<CondTask>   cTasks;
        gConfigStore.loadTasks(pTasks, cTasks);
        gScheduler.loadTasks(pTasks, cTasks);
    }

    // 5. Wire DisplayUI callbacks
    gDisplay.onPowerRequest = [](bool on) {
        AppEvent ev;
        ev.type   = AppEventType::POWER_SET;
        ev.arg1   = on ? 1 : 0;
        ev.source = EventSource::BUTTON;
        postAppEvent(ev);
    };
    gDisplay.onFanCommit = [](uint8_t pct) {
        AppEvent ev;
        ev.type   = AppEventType::FAN_SET;
        ev.arg1   = pct;
        ev.source = EventSource::BUTTON;
        postAppEvent(ev);
    };
    gDisplay.onBrightnessCommit = [](uint8_t pct) {
        AppEvent ev;
        ev.type   = AppEventType::DISPLAY_SET;
        ev.arg1   = -1;
        ev.arg3   = pct;
        ev.source = EventSource::BUTTON;
        postAppEvent(ev);
    };
    gDisplay.onAutoOffCommit = [](uint16_t sec) {
        AppConfig updated;
        gConfigStore.updateConfig([sec](AppConfig& c) { c.display.offOnSec = sec; }, &updated);
        gMqtt.syncRuntimeConfig(updated.acAutoOn, updated.display.offOnSec, updated.armCutoff.enabled);
        gImmediateSync = true;
    };
    gDisplay.onAcAutoOnCommit = [](bool acAutoOn) {
        AppConfig updated;
        gConfigStore.updateConfig([acAutoOn](AppConfig& c) { c.acAutoOn = acAutoOn; }, &updated);
        gMqtt.syncRuntimeConfig(updated.acAutoOn, updated.display.offOnSec, updated.armCutoff.enabled);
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
        ev.type   = AppEventType::FAULT_CLEAR;
        ev.source = EventSource::BUTTON;
        postAppEvent(ev);
    };
    gDisplay.onSafetyUnlatchRequest = []() {
        AppEvent ev;
        ev.type   = AppEventType::SAFETY_UNLATCH;
        ev.source = EventSource::BUTTON;
        postAppEvent(ev);
    };
    gDisplay.onRebootRequest = []() {
        AppEvent ev;
        ev.type   = AppEventType::REBOOT;
        ev.source = EventSource::BUTTON;
        postAppEvent(ev);
    };

    // 6. Initialize Network Manager (WiFi STA/AP + Mesh Roaming + mDNS + non-blocking SNTP)
    gNet.onStaStateChange = [](bool staConnected) {
        gMqtt.onNetworkStateChange(staConnected);
    };
    gNet.onMeshRoam = [](const char* oldBssid, const char* newBssid, int8_t oldRssi, int8_t newRssi) {
        char detail[48];
        std::snprintf(detail, sizeof(detail), "%s(%d)->%s(%d)",
                      oldBssid ? oldBssid : "?", static_cast<int>(oldRssi),
                      newBssid ? newBssid : "?", static_cast<int>(newRssi));
        gEventLog.record(EventType::MESH_ROAM, "Mesh", detail, currentEpochSec());
    };
    gNet.begin(cfg.wifi, cfg.ntp);

    // 7. Initialize Home Assistant MQTT client
    char deviceId[32];
    buildDeviceId(gNet.getStatus().mac, deviceId, sizeof(deviceId));
    gMqtt.onPowerCmd = [](bool on) {
        AppEvent ev;
        ev.type   = AppEventType::POWER_SET;
        ev.arg1   = on ? 1 : 0;
        ev.source = EventSource::HA;
        postAppEvent(ev);
    };
    gMqtt.onAcAutoOnCmd = [](bool acOn) {
        AppConfig updated;
        gConfigStore.updateConfig([acOn](AppConfig& c) { c.acAutoOn = acOn; }, &updated);
        gDisplay.setAcAutoOn(acOn);
        gMqtt.syncRuntimeConfig(updated.acAutoOn, updated.display.offOnSec, updated.armCutoff.enabled);
        gImmediateSync = true;
    };
    gMqtt.onDisplayCmd = [](bool on, uint8_t bri) {
        AppEvent ev;
        ev.type   = AppEventType::DISPLAY_SET;
        ev.arg1   = on ? 1 : 0;
        ev.arg3   = bri;
        ev.source = EventSource::HA;
        postAppEvent(ev);
    };
    gMqtt.onScreenOffTimeoutCmd = [](uint16_t sec) {
        gConfigStore.updateConfig([sec](AppConfig& c) { c.display.offOnSec = sec; });
        AppEvent ev;
        ev.type   = AppEventType::CONFIG_CHANGED;
        ev.source = EventSource::HA;
        postAppEvent(ev);
    };
    gMqtt.onCountdownCmd = [](uint32_t sec) {
        AppEvent ev;
        ev.type   = AppEventType::COUNTDOWN_SET;
        ev.arg3   = sec;
        ev.source = EventSource::HA;
        postAppEvent(ev);
    };
    gMqtt.onFanCmd = [](uint8_t pct) {
        AppEvent ev;
        ev.type   = AppEventType::FAN_SET;
        ev.arg1   = pct;
        ev.source = EventSource::HA;
        postAppEvent(ev);
    };
    gMqtt.onFaultClearCmd = []() {
        AppEvent ev;
        ev.type   = AppEventType::FAULT_CLEAR;
        ev.source = EventSource::HA;
        postAppEvent(ev);
    };
    gMqtt.onWakeDisplayCmd = []() {
        AppEvent ev;
        ev.type   = AppEventType::DISPLAY_WAKE;
        ev.arg1   = 3;
        ev.source = EventSource::HA;
        postAppEvent(ev);
    };
    gMqtt.onRebootCmd = []() {
        AppEvent ev;
        ev.type   = AppEventType::REBOOT;
        ev.source = EventSource::HA;
        postAppEvent(ev);
    };
    gMqtt.onSafetyUnlatchCmd = []() {
        AppEvent ev;
        ev.type   = AppEventType::SAFETY_UNLATCH;
        ev.source = EventSource::HA;
        postAppEvent(ev);
    };
    gMqtt.onArmCutoffCmd = [](bool enabled) {
        AppEvent ev;
        ev.type   = AppEventType::ARM_CUTOFF_SET;
        ev.arg1   = enabled ? 1 : 0;
        ev.source = EventSource::HA;
        postAppEvent(ev);
    };
    gMqtt.begin(cfg.mqtt, deviceId);
    gMqtt.syncRuntimeConfig(cfg.acAutoOn, cfg.display.offOnSec, cfg.armCutoff.enabled);

    // 8. Initialize Web Server (PROGMEM gzipped UI + REST + SSE + Web OTA + EventLog)
    WebServerDeps webDeps;
    webDeps.configStore = &gConfigStore;
    webDeps.pmbus       = &gPmbus;
    webDeps.scheduler   = &gScheduler;
    webDeps.displayUI   = &gDisplay;
    webDeps.netManager  = &gNet;
    webDeps.mqttHa      = &gMqtt;
    webDeps.eventLog    = &gEventLog;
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

    // Service non-blocking network/DNS/SNTP/Mesh loop
    gNet.loop();

    // Snapshot runtime state for UI, MQTT, and Web SSE
    const PsuTelemetry  telem     = gPmbus.getTelemetry();
    const WifiStatus    wifi      = gNet.getStatus();
    const MqttStatus    mqtt      = gMqtt.getStatus();
    const uint32_t      countdown = gScheduler.getCountdownRemaining();
    const ArmState      armState  = gScheduler.getArmState();
    const uint32_t      armRemain = gScheduler.getArmCutoffRemainingSec();
    const bool          synced    = gNet.isTimeSynced();

    // Update OLED display
    gDisplay.update(telem, wifi, mqtt, countdown, synced, armState, armRemain);
    const DisplayStatus disp = gDisplay.getStatus();

    // Service MQTT & Web SSE
    if (gImmediateSync) {
        gImmediateSync = false;
        gMqtt.publishImmediate(telem, disp, wifi, countdown, armState, armRemain);
        gWeb.broadcastTelemetry(telem, disp, wifi, mqtt, countdown, armState, armRemain);
        gLastSseMs = millis();
    } else {
        gMqtt.loop(telem, disp, wifi, countdown, armState, armRemain);
        const uint32_t nowMs = millis();
        if ((nowMs - gLastSseMs) >= SSE_BROADCAST_INT_MS) {
            gLastSseMs = nowMs;
            gWeb.broadcastTelemetry(telem, disp, wifi, mqtt, countdown, armState, armRemain);
        }
    }
    gWeb.loop();

    // Yield (~60 Hz cadence for smooth OLED animations without starving idle/WiFi)
    vTaskDelay(pdMS_TO_TICKS(15));
}
