#include "EventLog.h"
#include "LogBuffer.h"

#include <Arduino.h>
#include <esp_timer.h>
#include "ConfigStore.h"

namespace mynova {

namespace {

struct LockGuard {
    SemaphoreHandle_t m;
    explicit LockGuard(SemaphoreHandle_t mtx) : m(mtx) {
        if (m) xSemaphoreTakeRecursive(m, portMAX_DELAY);
    }
    ~LockGuard() {
        if (m) xSemaphoreGiveRecursive(m);
    }
};

}  // namespace

EventLog::EventLog() {
    _mutex = xSemaphoreCreateRecursiveMutex();
}

EventLog::~EventLog() {
    if (_mutex) {
        vSemaphoreDelete(_mutex);
        _mutex = nullptr;
    }
}

void EventLog::begin(ConfigStore* store) {
    EventLogEntry restored{};
    bool hasRestored = false;
    if (store) {
        hasRestored = store->loadLastEvent(restored);
    }

    LockGuard lock(_mutex);
    _store   = store;
    _head    = 0;
    _count   = 0;
    _nextSeq = 1;

    if (hasRestored) {
        restored.seq = _nextSeq++;
        _entries[0]  = restored;
        _head        = 1 % MAX_ENTRIES;
        _count       = 1;
        Console.printf("[EventLog] Restored last critical event: [%s] %s - %s\n",
                      eventTypeToStr(static_cast<EventType>(restored.type)),
                      restored.source,
                      restored.detail);
    }
}

uint32_t EventLog::record(EventType type, const char* source, const char* detail, int64_t epochSec) {
    EventLogEntry entry{};
    ConfigStore* storePtr = nullptr;

    {
        LockGuard lock(_mutex);
        entry.seq       = _nextSeq++;
        const uint64_t upSec = static_cast<uint64_t>(esp_timer_get_time() / 1000000LL);
        entry.uptimeSec = (upSec > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<uint32_t>(upSec);
        entry.epochSec  = (epochSec > 0) ? epochSec : 0;
        entry.type      = static_cast<uint8_t>(type);
        copyStr(entry.source, sizeof(entry.source), source ? source : "System");
        copyStr(entry.detail, sizeof(entry.detail), detail ? detail : "");

        _entries[_head] = entry;
        _head = (_head + 1) % MAX_ENTRIES;
        if (_count < MAX_ENTRIES) {
            ++_count;
        }
        storePtr = _store;
    }

    Console.printf("[EventLog] #%lu [%s] (%s) %s\n",
                  static_cast<unsigned long>(entry.seq),
                  eventTypeToStr(type),
                  entry.source,
                  entry.detail);

    // Persist ONLY critical shutdown/safety-trip entries to NVS (near-zero flash wear)
    if (storePtr && (type == EventType::SAFETY_TRIP || type == EventType::POWER_OFF)) {
        storePtr->saveLastEvent(entry);
    }

    return entry.seq;
}

std::vector<EventLogEntry> EventLog::getEntries(bool newestFirst) const {
    LockGuard lock(_mutex);
    std::vector<EventLogEntry> out;
    out.reserve(_count);
    if (_count == 0) {
        return out;
    }

    // Oldest slot in circular buffer
    const size_t oldestIdx = (_count < MAX_ENTRIES) ? 0 : _head;
    if (newestFirst) {
        for (size_t i = 0; i < _count; ++i) {
            const size_t idx = (_head + MAX_ENTRIES - 1 - i) % MAX_ENTRIES;
            out.push_back(_entries[idx]);
        }
    } else {
        for (size_t i = 0; i < _count; ++i) {
            const size_t idx = (oldestIdx + i) % MAX_ENTRIES;
            out.push_back(_entries[idx]);
        }
    }
    return out;
}

size_t EventLog::getCount() const {
    LockGuard lock(_mutex);
    return _count;
}

bool EventLog::getLastEntry(EventLogEntry& out) const {
    LockGuard lock(_mutex);
    if (_count == 0) {
        return false;
    }
    const size_t newestIdx = (_head + MAX_ENTRIES - 1) % MAX_ENTRIES;
    out = _entries[newestIdx];
    return true;
}

void EventLog::clear(bool clearPersisted) {
    ConfigStore* storePtr = nullptr;
    {
        LockGuard lock(_mutex);
        _head  = 0;
        _count = 0;
        storePtr = _store;
    }
    if (clearPersisted && storePtr) {
        storePtr->clearLastEvent();
    }
}

}  // namespace mynova
