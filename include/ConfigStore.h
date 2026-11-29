#pragma once

#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "AppTypes.h"

namespace mynova {

class ConfigStore {
public:
    ConfigStore();
    ~ConfigStore();

    // Initialize NVS and load saved configuration + energy counters into RAM.
    bool begin();

    // Thread-safe snapshot of current AppConfig.
    AppConfig getConfig() const;

    // Persist AppConfig with per-key dirty checking (avoids unnecessary NVS writes).
    // Returns true if any keys were updated or config was already in sync.
    bool saveConfig(const AppConfig& cfg);

    // Load/save scheduled tasks as a single versioned JSON blob (no orphan NVS keys).
    bool loadTasks(std::vector<PeriodTask>& periodOut, std::vector<CondTask>& condOut) const;
    bool saveTasks(const std::vector<PeriodTask>& periodTasks, const std::vector<CondTask>& condTasks);

    // Energy kWh wear-leveled persistence.
    EnergyStats getEnergy() const;
    // Saves only when delta >= 0.01 kWh and interval >= 10 min, unless force == true.
    bool saveEnergy(double kwhIn, double kwhOut, bool force = false);

    // Erase all MYNOVA v2 NVS data and restore factory defaults.
    bool factoryReset();

    // Populate a fresh AppConfig with verified v2 defaults.
    static AppConfig defaultConfig();

private:
    bool loadFromNvsLocked();

    mutable SemaphoreHandle_t _mutex = nullptr;
    AppConfig   _cfg;
    AppConfig   _persistedCfg;
    EnergyStats _energy;
    EnergyStats _persistedEnergy;
    uint32_t    _lastEnergySaveMs = 0;
    bool        _initialized      = false;
};

}  // namespace mynova
