#include <Arduino.h>
#include "LogBuffer.h"
#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <esp_ota_ops.h>
#include <esp_partition.h>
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

// Override arduino-esp32 3.x weak verifyRollbackLater() so initArduino() does NOT
// prematurely mark new OTA images ESP_OTA_IMG_VALID at t=0ms before setup()/PmbusTask verify.
extern "C" bool verifyRollbackLater() {
    return true;
}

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

bool                  gOtaValidated   = false;
std::atomic<uint32_t> gPmbusTicks{0};
uint32_t              gBootMs         = 0;
uint32_t              gLastSseMs      = 0;
bool                  gImmediateSync  = false;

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
        Console.printf("[Main] Event queue full, dropped event type=%u\n",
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
        Console.printf("[Main] Blocked Power ON (%s): safety latched\n", srcStr);
        gDisplay.showToastLang("已锁存 请先解锁", "Latched! Unlatch first", 3000);
        gImmediateSync = true;
        return;
    }

    const PsuTelemetry before = gPmbus.getTelemetry();
    gPmbus.setPower(on);
    gDisplay.notifyPowerChange(on);

    if (fromSchedule) {
        if (src == EventSource::ARM_CUTOFF) {
            gDisplay.showToastLang("回落自动关机", "ArmCutoff: OFF", 2500);
        } else if (src == EventSource::COUNTDOWN) {
            gDisplay.showToastLang("倒计时关机", "Countdown: OFF", 2500);
        } else {
            gDisplay.showToastLang(on ? "定时任务: 开" : "定时任务: 关",
                                   on ? "Schedule: ON" : "Schedule: OFF");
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
                            if (b.id == ButtonId::LEFT) {
                                // Left (SET) fires SINGLE_CLICK immediately on release (0ms latency)
                                // so 3-tap power confirmation counts 1 -> 2 -> 3 cleanly at any speed.
                                postButtonEvent(b.id, ButtonAction::SINGLE_CLICK);
                            } else if (b.pendingClick && (nowMs - b.lastReleaseMs) <= DOUBLE_CLICK_MS) {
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
    // Subscribe PmbusTask to TWDT so I2C lockups or safety-task hangs trigger recovery
    const esp_err_t wdtErr = esp_task_wdt_add(nullptr);
    if (wdtErr != ESP_OK && wdtErr != ESP_ERR_INVALID_ARG) {
        Console.printf("[PmbusTask] Warning: esp_task_wdt_add failed (%d)\n", static_cast<int>(wdtErr));
    }

    bool     prevPowerOn            = false;
    bool     prevOverTemp           = false;
    bool     prevFanStall           = false;
    uint16_t prevActiveFault        = 0;
    float    baselineWout           = 0.0f;
    uint8_t  loadStepStreak         = 0;
    bool     baselineInit           = false;
    uint8_t  latchedLiveStreak      = 0;
    bool     shutdownFailedReported = false;
    bool     nonLatchTripCooldown   = false;
    uint32_t nonLatchTripMs         = 0;

    TickType_t lastWake = xTaskGetTickCount();
    for (;;) {
        esp_task_wdt_reset();

        gPmbus.poll();
        PsuTelemetry telem = gPmbus.getTelemetry();
        const ConfigStore::PmbusRuntimeConfig rtCfg = gConfigStore.getPmbusRuntimeConfig();

        // Stuck-rail / slow-bleed protection while safety latched:
        // silently re-assert powerOff without duplicating SAFETY_TRIP or writing NVS,
        // and emit a one-shot SHUTDOWN_FAILED alert if Vout >= 1.0V persists >= 3s.
        if (telem.online && telem.safetyLatched) {
            if (telem.vout >= 1.0f) {
                gPmbus.reassertPowerOff();
                if (latchedLiveStreak < 255) {
                    ++latchedLiveStreak;
                }
                if (latchedLiveStreak >= 3 && !shutdownFailedReported) {
                    shutdownFailedReported = true;
                    Console.println("[Safety] SHUTDOWN_FAILED: 12V rail remained >= 1.0V for >= 3s while latched");
                    gEventLog.record(EventType::FAULT,
                                     "Safety",
                                     "SHUTDOWN_FAILED: 12V rail stuck ON",
                                     currentEpochSec());
                    AppEvent alertEv;
                    alertEv.type   = AppEventType::SAFETY_ALERT;
                    alertEv.arg1   = 0x08;
                    alertEv.source = EventSource::PMBUS;
                    postAppEvent(alertEv);
                }
            } else {
                latchedLiveStreak      = 0;
                shutdownFailedReported = false;
            }
        } else {
            latchedLiveStreak      = 0;
            shutdownFailedReported = false;
        }

        // Non-latching trip cooldown: suppress repeat SAFETY_TRIP / NVS writes until
        // Vout drops < 1.0V or >= 30s cooldown elapses.
        if (nonLatchTripCooldown) {
            if (!telem.online || telem.vout < 1.0f || (millis() - nonLatchTripMs) >= 30000UL) {
                nonLatchTripCooldown = false;
            } else if (!gPmbus.isCommandedOn() && telem.vout >= 1.0f) {
                gPmbus.reassertPowerOff();
            }
        }

        // v2.1 Software Safety Protection:
        // On any threshold violation while commanded ON and unlatched, immediately switch to
        // 200ms fast re-check (3 consecutive live samples = ~400ms confirmation) before cutting power.
        char        tripReason[48] = "";
        EventSource tripSource     = EventSource::UNKNOWN;
        if (!telem.safetyLatched && !nonLatchTripCooldown &&
            telem.online && telem.powerOn &&
            gPmbus.hasSafetyViolationCached(tripReason, sizeof(tripReason), &tripSource)) {
            bool confirmed = true;
            for (int attempt = 0; attempt < 2; ++attempt) {
                vTaskDelay(pdMS_TO_TICKS(200));
                esp_task_wdt_reset();
                if (!gPmbus.checkSafetyThresholdFast(tripReason, sizeof(tripReason), &tripSource)) {
                    confirmed = false;
                    break;
                }
            }
            if (confirmed && gPmbus.isCommandedOn() && !gPmbus.isSafetyLatched()) {
                gPmbus.triggerSafetyLatch(tripReason);
                telem = gPmbus.getTelemetry();
                if (telem.safetyLatched) {
                    gConfigStore.saveSafetyLatch(true, telem.safetyTripReason);
                } else {
                    nonLatchTripCooldown = true;
                    nonLatchTripMs       = millis();
                }
                gEventLog.record(EventType::SAFETY_TRIP,
                                 eventSourceToStr(tripSource),
                                 telem.safetyTripReason,
                                 currentEpochSec());
                AppEvent tripEv;
                tripEv.type   = AppEventType::SAFETY_TRIP;
                tripEv.source = tripSource;
                postAppEvent(tripEv);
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

        gPmbusTicks.fetch_add(1, std::memory_order_relaxed);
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
            gConfigStore.updateConfig([pct](AppConfig& cfg) {
                cfg.fanTargetPct  = pct;
                cfg.fan.manualPct = pct;
                cfg.fan.mode      = (pct > 0) ? FanMode::MANUAL : FanMode::AUTO;
            });
            const ConfigStore::PmbusRuntimeConfig rtCfg = gConfigStore.getPmbusRuntimeConfig();
            gPmbus.setFanControlConfig(rtCfg.fan);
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
            gMqtt.setDeviceName(cfg.wifi.hostname);
            gMqtt.applyConfig(cfg.mqtt);
            gWeb.applyAuthConfig(cfg.auth);
            gImmediateSync = true;
            break;
        }

        case AppEventType::TASKS_CHANGED: {
            if (!gConfigStore.saveTasks(gScheduler.getPeriodTasks(), gScheduler.getCondTasks())) {
                Console.println("[Main] Warning: failed to persist scheduled tasks to NVS");
            }
            break;
        }

        case AppEventType::FAULT_CLEAR: {
            const bool wasLatched = gPmbus.unlatchSafety();
            gConfigStore.clearSafetyLatch();
            gPmbus.clearFaults();
            gDisplay.setSafetyLatched(false, "");
            if (wasLatched) {
                const char* srcStr = (ev.source != EventSource::UNKNOWN) ? eventSourceToStr(ev.source) : "Web";
                gEventLog.record(EventType::SAFETY_UNLATCH, srcStr, "Safety latch cleared", currentEpochSec());
                gDisplay.showToastLang("已解除安全锁存", "Safety Unlatched", 2200);
            } else {
                gDisplay.showToastLang("已清除故障", "Faults Cleared");
            }
            gImmediateSync = true;
            break;
        }

        case AppEventType::SAFETY_TRIP: {
            const PsuTelemetry t = gPmbus.getTelemetry();
            gDisplay.setSafetyLatched(t.safetyLatched, t.safetyTripReason);
            gDisplay.notifyPowerChange(false);
            gDisplay.notifyAlertLang("安全保护跳闸!",
                                     "SAFETY TRIP!",
                                     t.safetyTripReason[0] != '\0' ? t.safetyTripReason : "Protection Tripped");
            gImmediateSync = true;
            break;
        }

        case AppEventType::SAFETY_UNLATCH: {
            const bool wasLatched = gPmbus.unlatchSafety();
            gConfigStore.clearSafetyLatch();
            gPmbus.clearFaults();
            gDisplay.setSafetyLatched(false, "");
            const char* srcStr = (ev.source != EventSource::UNKNOWN) ? eventSourceToStr(ev.source) : "Web";
            if (wasLatched) {
                gEventLog.record(EventType::SAFETY_UNLATCH, srcStr, "Safety latch cleared", currentEpochSec());
                gDisplay.showToastLang("已解除安全锁存", "Safety Unlatched", 2200);
            } else {
                gDisplay.showToastLang("已清除故障", "Faults Cleared");
            }
            gImmediateSync = true;
            break;
        }

        case AppEventType::ARM_CUTOFF_SET: {
            const bool en = (ev.arg1 != 0);
            bool            acAutoOn = false;
            uint16_t        offOnSec = 0;
            ArmCutoffConfig armCfg;
            gConfigStore.updateConfig([en, &acAutoOn, &offOnSec, &armCfg](AppConfig& c) {
                c.armCutoff.enabled = en;
                acAutoOn = c.acAutoOn;
                offOnSec = c.display.offOnSec;
                armCfg   = c.armCutoff;
            });
            gScheduler.setArmCutoffConfig(armCfg);
            gMqtt.syncRuntimeConfig(acAutoOn, offOnSec, armCfg.enabled);
            gDisplay.showToastLang(en ? "回落断电: 开" : "回落断电: 关",
                                   en ? "ArmCutoff: ON" : "ArmCutoff: OFF",
                                   1800);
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
            gDisplay.showToastLang("电量统计已清零", "Energy Reset");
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
            const char* zhTitle = "电源故障告警";
            const char* enTitle = "PSU FAULT";
            const char* detail  = t.faultText;
            if (ev.arg1 & 0x08) {
                zhTitle = "关机失败告警!";
                enTitle = "SHUTDOWN FAIL!";
                detail  = "12V rail stuck ON";
            } else if (ev.arg1 & 0x01) {
                zhTitle = "温度过高!";
                enTitle = "OVER TEMP!";
            } else if (ev.arg1 & 0x02) {
                zhTitle = "风扇停转!";
                enTitle = "FAN STALL!";
            }
            gDisplay.notifyAlertLang(zhTitle, enTitle, detail);
            gImmediateSync = true;
            break;
        }

        case AppEventType::WIFI_AP_RECOVERY: {
            gNet.startApRecovery();
            gDisplay.showToastLang("已强制开启热点", "Hotspot Rescue ON", 3000);
            break;
        }

        case AppEventType::REBOOT: {
            const PsuTelemetry t = gPmbus.getTelemetry();
            const bool wasEnergized = t.powerOn || gPmbus.isCommandedOn();
            // Sequenced Dell power-off (PS_ON_L -> 20ms -> PS_KILL_L) before reset
            gPmbus.powerOff();
            if (wasEnergized) {
                const char* srcStr = (ev.source != EventSource::UNKNOWN) ? eventSourceToStr(ev.source) : "System";
                char detail[48];
                std::snprintf(detail, sizeof(detail), "Reboot OFF %.1fW / %.1fWh",
                              static_cast<double>(t.wout),
                              static_cast<double>(t.sessionWh));
                gEventLog.record(EventType::POWER_OFF, srcStr, detail, currentEpochSec());
            }
            gConfigStore.saveEnergy(t.kwhIn, t.kwhOut, true);
            gDisplay.showToastLang("正在重启设备...", "Rebooting...", 1500, true);
            Console.flush();
            vTaskDelay(pdMS_TO_TICKS(500));
            ESP.restart();
            break;
        }

        case AppEventType::FACTORY_RESET: {
            const PsuTelemetry t = gPmbus.getTelemetry();
            const bool wasEnergized = t.powerOn || gPmbus.isCommandedOn();
            // Sequenced Dell power-off (PS_ON_L -> 20ms -> PS_KILL_L) before reset
            gPmbus.powerOff();
            if (wasEnergized) {
                const char* srcStr = (ev.source != EventSource::UNKNOWN) ? eventSourceToStr(ev.source) : "System";
                char detail[48];
                std::snprintf(detail, sizeof(detail), "Reset OFF %.1fW / %.1fWh",
                              static_cast<double>(t.wout),
                              static_cast<double>(t.sessionWh));
                gEventLog.record(EventType::POWER_OFF, srcStr, detail, currentEpochSec());
            }
            gPmbus.unlatchSafety();
            gScheduler.clearAll();
            gPmbus.resetEnergy();
            gEventLog.clear(true);
            gConfigStore.factoryReset();
            gDisplay.showToastLang("恢复出厂中...", "Factory Reset...", 1500, true);
            Console.flush();
            vTaskDelay(pdMS_TO_TICKS(600));
            ESP.restart();
            break;
        }

        case AppEventType::BOOT_RESCUE: {
            const esp_partition_t* factoryPart = esp_partition_find_first(
                ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
            if (!factoryPart) {
                Console.println("[Main] Boot Rescue ignored: no factory partition");
                gDisplay.showToastLang("无救援分区!", "No Rescue Slot!", 2500);
                break;
            }
            const PsuTelemetry t = gPmbus.getTelemetry();
            const bool wasEnergized = t.powerOn || gPmbus.isCommandedOn();
            // Sequenced Dell power-off (PS_ON_L -> 20ms -> PS_KILL_L) before switching to Rescue
            gPmbus.powerOff();
            const char* srcStr = (ev.source != EventSource::UNKNOWN) ? eventSourceToStr(ev.source) : "System";
            if (wasEnergized) {
                char detail[48];
                std::snprintf(detail, sizeof(detail), "Rescue OFF %.1fW / %.1fWh",
                              static_cast<double>(t.wout),
                              static_cast<double>(t.sessionWh));
                gEventLog.record(EventType::POWER_OFF, srcStr, detail, currentEpochSec());
            }
            gConfigStore.saveEnergy(t.kwhIn, t.kwhOut, true);
            const esp_err_t err = esp_ota_set_boot_partition(factoryPart);
            if (err != ESP_OK) {
                Console.printf("[Main] esp_ota_set_boot_partition(factory) failed (%d)\n",
                              static_cast<int>(err));
                gDisplay.showToastLang("进救援失败", "Rescue Boot Err", 2500);
                break;
            }
            gEventLog.record(EventType::BOOT, srcStr, "Boot Rescue Mode", currentEpochSec());
            Console.println("[Main] Boot partition set to factory -> restarting into Rescue Mode");
            gDisplay.showToastLang("进入救援模式...", "Booting Rescue...", 1500, true);
            Console.flush();
            vTaskDelay(pdMS_TO_TICKS(500));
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
    Console.begin(115200);
    gBootMs = millis();

    const esp_reset_reason_t reason = esp_reset_reason();
    Console.println();
    Console.printf("=== MYNOVA-SmartPower v%s (%dMB Flash) ===\n",
                  MYNOVA_FW_VERSION, MYNOVA_FLASH_MB);
    Console.printf("[Boot] Reset reason: %s (%d), Free heap: %lu B\n",
                  resetReasonToStr(static_cast<int>(reason)),
                  static_cast<int>(reason),
                  static_cast<unsigned long>(ESP.getFreeHeap()));

    // Inspect flash coredump partition once at boot on Core 1 so /api/crash is zero-I/O
    LogBuffer::refreshCrashSummary();
    {
        const CrashSummary cs = LogBuffer::getCrashSummary();
        if (cs.hasCrash) {
            Console.printf("[Crash] Stored CoreDump (%lu B, valid=%d): task=%s pc=0x%08lX %s\n",
                           static_cast<unsigned long>(cs.imageSize),
                           cs.valid ? 1 : 0,
                           cs.taskName[0] ? cs.taskName : "?",
                           static_cast<unsigned long>(cs.excPc),
                           cs.panicReason[0] ? cs.panicReason : "");
        }
    }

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
    gDisplay.begin(cfg.display, cfg.wifi.hostname);
    gDisplay.setAcAutoOn(cfg.acAutoOn);
    gDisplay.setStaEnabled(cfg.wifi.staEnabled);
    gDisplay.setFanTargetPct(cfg.fanTargetPct);
    gDisplay.setTzOffsetMin(cfg.ntp.tzOffsetMin);

    // 3. Initialize PMBus hardware, v2.1 safety & fan curve configs, energy counters, and persisted latch
    gPmbus.begin(&Wire1, PIN_PMBUS_SDA, PIN_PMBUS_SCL, PIN_SW_PSON, PIN_SW_PSKILL, PMBUS_ADDR);
    gPmbus.setSafetyConfig(cfg.safety);
    gPmbus.setFanControlConfig(cfg.fan);
    gPmbus.setEnergy(energy.kwhIn, energy.kwhOut);
    {
        bool savedLatched = false;
        char savedLatchReason[48] = "";
        if (gConfigStore.loadSafetyLatch(savedLatched, savedLatchReason, sizeof(savedLatchReason)) &&
            savedLatched) {
            gPmbus.restoreSafetyLatch(true, savedLatchReason);
            gDisplay.setSafetyLatched(true, savedLatchReason);
            Console.printf("[Boot] Restored persisted safety latch: %s\n", savedLatchReason);
        }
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
            gDisplay.showToastLang(updated.wifi.staSsid[0] != '\0' ? "家庭WiFi: 开" : "WiFi开(未设名称)",
                                   updated.wifi.staSsid[0] != '\0' ? "Home WiFi: ON" : "WiFi ON (No SSID)",
                                   1800);
        } else if (apForced) {
            gDisplay.showToastLang("WiFi关(热点已开)", "WiFi OFF (AP ON)", 2000);
        } else {
            const bool apNow = gNet.getStatus().apActive;
            gDisplay.showToastLang(apNow ? "WiFi关(保留热点)" : "家庭WiFi: 关",
                                   apNow ? "WiFi OFF (AP Kept)" : "Home WiFi: OFF",
                                   1800);
        }
        gImmediateSync = true;
    };
    gDisplay.onApToggleRequest = [](bool apEn) {
        gNet.setApEnabled(apEn);
        const bool nowActive = gNet.getStatus().apActive;
        if (apEn) {
            gDisplay.showToastLang(nowActive ? "设备热点已开启" : "热点开启失败",
                                   nowActive ? "Hotspot ON" : "Hotspot Failed",
                                   1800);
        } else {
            gDisplay.showToastLang(!nowActive ? "设备热点已关闭" : "未连WiFi 保留热点",
                                   !nowActive ? "Hotspot OFF" : "AP Kept: No WiFi",
                                   2000);
        }
        gImmediateSync = true;
    };
    gDisplay.onLanguageCommit = [](DisplayLang lang) {
        gConfigStore.updateConfig([lang](AppConfig& c) { c.display.lang = lang; });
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
    gDisplay.onRescueBootRequest = []() {
        AppEvent ev;
        ev.type   = AppEventType::BOOT_RESCUE;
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
    gMqtt.begin(cfg.mqtt, deviceId, cfg.wifi.hostname);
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

    // 9. Configure Task Watchdog before launching PmbusTask (which subscribes itself to TWDT)
    setupWatchdog();

    // 10. Launch FreeRTOS worker tasks
    xTaskCreatePinnedToCore(buttonTaskFunc, "ButtonTask", 3072, nullptr, 3, &gButtonTask, 1);
    xTaskCreatePinnedToCore(pmbusSchedulerTaskFunc, "PmbusTask", 8192, nullptr, 2, &gPmbusTask, 1);

    // 11. AC Auto Power-On: run ONLY at end of setup() after all subsystems initialize,
    // strictly gated on genuine AC power-on (POWERON/EXT) AND unlatched safety state.
    const bool genuineAcPowerOn = (reason == ESP_RST_POWERON || reason == ESP_RST_EXT);
    if (cfg.acAutoOn) {
        if (!genuineAcPowerOn) {
            Console.printf("[Boot] AC Auto Power-On skipped (reset=%s, requires POWERON/EXT)\n",
                          resetReasonToStr(static_cast<int>(reason)));
        } else if (gPmbus.isSafetyLatched()) {
            Console.println("[Boot] AC Auto Power-On blocked by persisted safety latch");
        } else {
            Console.println("[Boot] AC Auto Power-On enabled (genuine AC power-on) -> powering ON PSU");
            gPmbus.powerOn();
            gEventLog.record(EventType::POWER_ON, "ACAuto", "Boot AC Auto Power-On", 0);
        }
    }

    Console.println("[Boot] All subsystems started cleanly");
}

void loop() {
    esp_task_wdt_reset();

    // Mark OTA image valid after 15s uptime AND >= 2 PmbusTask cycles to verify system health
    if (!gOtaValidated &&
        (millis() - gBootMs) >= OTA_VALIDATE_DELAY_MS &&
        gPmbusTicks.load(std::memory_order_relaxed) >= 2u) {
        gOtaValidated = true;
        const esp_partition_t* running = esp_ota_get_running_partition();
        esp_ota_img_states_t   otaState = ESP_OTA_IMG_UNDEFINED;
        if (running &&
            esp_ota_get_state_partition(running, &otaState) == ESP_OK &&
            otaState == ESP_OTA_IMG_PENDING_VERIFY) {
            const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
            if (err == ESP_OK) {
                Console.println("[OTA] Running image marked valid (rollback cancelled)");
            } else {
                Console.printf("[OTA] Warning: esp_ota_mark_app_valid_cancel_rollback failed (%d)\n",
                              static_cast<int>(err));
            }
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

    // Service MQTT & Web SSE (ALWAYS run gMqtt.loop() before publishImmediate() so pending
    // configDirty teardowns stop the old broker on its old topics first)
    gMqtt.loop(telem, disp, wifi, countdown, armState, armRemain);
    if (gImmediateSync) {
        gImmediateSync = false;
        gMqtt.publishImmediate(telem, disp, wifi, countdown, armState, armRemain);
        gWeb.broadcastTelemetry(telem, disp, wifi, gMqtt.getStatus(), countdown, armState, armRemain);
        gLastSseMs = millis();
    } else {
        const uint32_t nowMs = millis();
        if ((nowMs - gLastSseMs) >= SSE_BROADCAST_INT_MS) {
            gLastSseMs = nowMs;
            gWeb.broadcastTelemetry(telem, disp, wifi, gMqtt.getStatus(), countdown, armState, armRemain);
        }
    }
    gWeb.loop();

    // Yield (~60 Hz cadence for smooth OLED animations without starving idle/WiFi)
    vTaskDelay(pdMS_TO_TICKS(15));
}
