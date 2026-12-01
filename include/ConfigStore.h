#pragma once

#include <functional>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "AppTypes.h"

namespace mynova {

class ConfigStore {
public:
    // Lightweight snapshot for PmbusTask (avoids ~800B AppConfig stack copy every 1s)
    struct PmbusRuntimeConfig {
        bool             wakeOnLoad   = true;
        float            loadDeltaW   = 15.0f;
        uint8_t          fanTargetPct = 0;
        FanControlConfig fan;
        SafetyConfig     safety;
        ArmCutoffConfig  armCutoff;
    };

    ConfigStore();
    ~ConfigStore();

    // Initialize NVS and load saved configuration + energy counters into RAM.
    // Gracefully migrates v2.0 (schema v1) configs to v2.1 (schema v2) preserving all keys.
    bool begin();

    // Thread-safe snapshot of current AppConfig.
    AppConfig getConfig() const;

    // Lightweight thread-safe getter for 1 Hz PmbusTask loop.
    PmbusRuntimeConfig getPmbusRuntimeConfig() const;

    // Lightweight thread-safe getter for electricityPrice (avoids copying full AppConfig).
    float getElectricityPrice() const;

    // Persist AppConfig with per-key dirty checking + compact v21_ext_cfg blob.
    // Returns true if all NVS writes succeeded (or config was already in sync).
    bool saveConfig(const AppConfig& cfg);

    // Atomically mutate and persist AppConfig under internal mutex (prevents cross-core RMW races).
    // If outCfg != nullptr, receives the resulting committed AppConfig snapshot.
    bool updateConfig(const std::function<void(AppConfig&)>& mutator, AppConfig* outCfg = nullptr);

    // Load/save scheduled tasks as a compact binary blob ("tasks_bin_v2") with
    // backwards-compatible migration from legacy JSON "tasks_v2".
    bool loadTasks(std::vector<PeriodTask>& periodOut, std::vector<CondTask>& condOut) const;
    bool saveTasks(const std::vector<PeriodTask>& periodTasks, const std::vector<CondTask>& condTasks);

    // Energy kWh wear-leveled persistence.
    EnergyStats getEnergy() const;
    // Saves only when delta >= 0.01 kWh and interval >= 10 min, unless force == true.
    bool saveEnergy(double kwhIn, double kwhOut, bool force = false);

    // v2.1 Black-Box last critical event persistence ("last_evt_v2", near-zero wear).
    // Written ONLY on SAFETY_TRIP or POWER_OFF so last shutdown reason survives power loss.
    bool saveLastEvent(const EventLogEntry& entry);
    bool loadLastEvent(EventLogEntry& out) const;
    bool clearLastEvent();

    // v2.1.1 Persistent software safety latch ("latch_v2") so trips survive reboot/brownout.
    bool saveSafetyLatch(bool latched, const char* reason);
    bool loadSafetyLatch(bool& latchedOut, char* reasonOut, size_t reasonSize) const;
    bool clearSafetyLatch();

    // Erase all MYNOVA v2 (and legacy v1 "MYNOVA") NVS data and restore factory defaults.
    bool factoryReset();

    // Populate a fresh AppConfig with verified defaults (including per-chip mynova-<sn> hostname & AP SSID).
    static AppConfig defaultConfig();

    // Per-chip hardware identity derived from factory eFuse STA MAC (always valid even in AP-only mode).
    static void getHardwareMac(char* out, size_t outSize);
    static void getShortSn(char* out, size_t outSize, bool uppercase = false);
    static void defaultHostname(char* out, size_t outSize);
    static void defaultApSsid(char* out, size_t outSize);
    static void sanitizeHostname(char* buf, size_t bufSize);

private:
    bool loadFromNvsLocked();
    bool saveConfigLocked(AppConfig& clean);
    bool writeTasksBlobLocked(const std::vector<PeriodTask>& periodTasks,
                              const std::vector<CondTask>& condTasks) const;

    mutable SemaphoreHandle_t _mutex = nullptr;
    AppConfig   _cfg;
    AppConfig   _persistedCfg;
    EnergyStats _energy;
    EnergyStats _persistedEnergy;
    uint32_t    _lastEnergySaveMs = 0;
    bool        _initialized      = false;
};

}  // namespace mynova
