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

    // Persist AppConfig with per-key dirty checking + compact v21_ext_cfg blob.
    // Returns true if all NVS writes succeeded (or config was already in sync).
    bool saveConfig(const AppConfig& cfg);

    // Atomically mutate and persist AppConfig under internal mutex (prevents cross-core RMW races).
    // If outCfg != nullptr, receives the resulting committed AppConfig snapshot.
    bool updateConfig(const std::function<void(AppConfig&)>& mutator, AppConfig* outCfg = nullptr);

    // Load/save scheduled tasks as a single versioned JSON blob (no orphan NVS keys).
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

    // Erase all MYNOVA v2 NVS data and restore factory defaults.
    bool factoryReset();

    // Populate a fresh AppConfig with verified v2.1 defaults.
    static AppConfig defaultConfig();

private:
    bool loadFromNvsLocked();
    bool saveConfigLocked(const AppConfig& newCfg);

    mutable SemaphoreHandle_t _mutex = nullptr;
    AppConfig   _cfg;
    AppConfig   _persistedCfg;
    EnergyStats _energy;
    EnergyStats _persistedEnergy;
    uint32_t    _lastEnergySaveMs = 0;
    bool        _initialized      = false;
};

}  // namespace mynova
