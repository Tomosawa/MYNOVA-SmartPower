#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "AppTypes.h"

namespace mynova {

class ConfigStore;

// Thread-safe 32-entry Black-Box Event Log (v2.1).
// Stores the latest 32 power/safety/fault/roam/OTA events in a fixed RAM ring buffer,
// and persists ONLY the last critical SAFETY_TRIP / POWER_OFF entry to NVS ("last_evt_v2")
// so the user can see the shutdown cause even after a complete mains power loss.
class EventLog {
public:
    static constexpr size_t MAX_ENTRIES = 32;

    EventLog();
    ~EventLog();

    // Attach ConfigStore and restore persisted last critical event (if any) as entry #0.
    void begin(ConfigStore* store = nullptr);

    // Record a new event into the ring buffer. Returns assigned monotonic sequence number.
    // Persists to NVS only when type == SAFETY_TRIP or type == POWER_OFF.
    uint32_t record(EventType type, const char* source, const char* detail, int64_t epochSec = 0);

    // Return a snapshot of logged entries (newest-first by default for UI/API).
    std::vector<EventLogEntry> getEntries(bool newestFirst = true) const;

    // Return current number of entries stored in ring buffer (0..MAX_ENTRIES).
    size_t getCount() const;

    // Copy the most recent entry into out; returns false if log is empty.
    bool getLastEntry(EventLogEntry& out) const;

    // Clear in-RAM entries (and optionally erase persisted last_evt_v2 from NVS).
    void clear(bool clearPersisted = false);

private:
    mutable SemaphoreHandle_t _mutex   = nullptr;
    ConfigStore*              _store   = nullptr;
    EventLogEntry             _entries[MAX_ENTRIES];
    size_t                    _head    = 0;  // Next write slot
    size_t                    _count   = 0;  // Number of valid entries (0..MAX_ENTRIES)
    uint32_t                  _nextSeq = 1;
};

}  // namespace mynova
