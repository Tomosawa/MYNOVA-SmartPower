#include "Scheduler.h"

#include <Arduino.h>
#include <algorithm>
#include <cmath>
#include <ctime>

namespace mynova {

namespace {

constexpr uint8_t  POWER_OFF_DEBOUNCE_POLLS = 3;
constexpr uint32_t COUNTDOWN_GRACE_MS       = 5000UL;

struct LockGuard {
    SemaphoreHandle_t m;
    explicit LockGuard(SemaphoreHandle_t mtx) : m(mtx) {
        if (m) xSemaphoreTakeRecursive(m, portMAX_DELAY);
    }
    ~LockGuard() {
        if (m) xSemaphoreGiveRecursive(m);
    }
};

bool weekdayMatches(RepeatType repeat, uint8_t weekDaysMask, int tmWday) {
    if (repeat != RepeatType::WEEKLY) return true;
    if (tmWday < 0 || tmWday > 6) return false;
    return (weekDaysMask & (1u << tmWday)) != 0;
}

}  // namespace

Scheduler::Scheduler() {
    _mutex = xSemaphoreCreateRecursiveMutex();
}

Scheduler::~Scheduler() {
    if (_mutex) {
        vSemaphoreDelete(_mutex);
        _mutex = nullptr;
    }
}

void Scheduler::begin(PowerActionCallback powerCb, TasksChangedCallback changedCb) {
    LockGuard lock(_mutex);
    _powerCb   = std::move(powerCb);
    _changedCb = std::move(changedCb);
}

void Scheduler::setCountdown(uint32_t seconds) {
    LockGuard lock(_mutex);
    if (seconds == 0) {
        _countdownActive  = false;
        _countdownRemSec  = 0;
        _countdownSetAtMs = 0;
        Serial.println("[Scheduler] Countdown cancelled");
    } else {
        _countdownActive  = true;
        _countdownRemSec  = seconds;
        _countdownSetAtMs = millis();
        _powerOffStreak   = 0;
        Serial.printf("[Scheduler] Countdown set: %lu s\n", static_cast<unsigned long>(seconds));
    }
}

void Scheduler::cancelCountdown() {
    setCountdown(0);
}

uint32_t Scheduler::getCountdownRemaining() const {
    LockGuard lock(_mutex);
    return _countdownActive ? _countdownRemSec : 0;
}

bool Scheduler::isCountdownActive() const {
    LockGuard lock(_mutex);
    return _countdownActive;
}

void Scheduler::loadTasks(const std::vector<PeriodTask>& periodTasks,
                          const std::vector<CondTask>& condTasks) {
    LockGuard lock(_mutex);
    _periodTasks = periodTasks;
    if (_periodTasks.size() > MAX_PERIOD_TASKS) {
        _periodTasks.resize(MAX_PERIOD_TASKS);
    }
    _condTasks = condTasks;
    if (_condTasks.size() > MAX_COND_TASKS) {
        _condTasks.resize(MAX_COND_TASKS);
    }

    uint32_t maxId = 0;
    for (auto& t : _periodTasks) {
        if (t.id > maxId) maxId = t.id;
        t.started = false;
        // Defensive guard against legacy invalid WEEKLY tasks with weekDays == 0
        if (t.repeatType == RepeatType::WEEKLY && (t.weekDays & 0x7F) == 0) {
            t.enabled = false;
        }
    }
    for (auto& t : _condTasks) {
        if (t.id > maxId) maxId = t.id;
        t.activeSinceMs = 0;
    }
    _lastTaskId = maxId;
}

std::vector<PeriodTask> Scheduler::getPeriodTasks() const {
    LockGuard lock(_mutex);
    return _periodTasks;
}

std::vector<CondTask> Scheduler::getCondTasks() const {
    LockGuard lock(_mutex);
    return _condTasks;
}

uint32_t Scheduler::nextTaskIdLocked() {
    return ++_lastTaskId;
}

uint32_t Scheduler::addPeriodTask(TimeTaskType type,
                                  uint8_t startHour, uint8_t startMinute,
                                  uint8_t endHour, uint8_t endMinute,
                                  RepeatType repeatType, uint8_t weekDays,
                                  bool enabled) {
    if (startHour > 23 || startMinute > 59 || endHour > 23 || endMinute > 59) {
        return 0;
    }
    // Prevent legacy infinite-loop bug when WEEKLY task has empty weekday bitmask
    if (repeatType == RepeatType::WEEKLY && (weekDays & 0x7F) == 0) {
        Serial.println("[Scheduler] Rejected WEEKLY period task with weekDays == 0");
        return 0;
    }

    uint32_t id = 0;
    TasksChangedCallback cb;
    {
        LockGuard lock(_mutex);
        if (_periodTasks.size() >= MAX_PERIOD_TASKS) {
            Serial.println("[Scheduler] Rejected period task: limit reached");
            return 0;
        }
        id = nextTaskIdLocked();
        PeriodTask t;
        t.id          = id;
        t.type        = type;
        t.startHour   = startHour;
        t.startMinute = startMinute;
        t.endHour     = endHour;
        t.endMinute   = endMinute;
        t.repeatType  = repeatType;
        t.weekDays    = static_cast<uint8_t>(weekDays & 0x7F);
        t.enabled     = enabled;
        t.started     = false;
        _periodTasks.push_back(t);
        cb = _changedCb;
    }
    if (cb) cb();
    return id;
}

bool Scheduler::removePeriodTask(uint32_t id) {
    bool removed = false;
    TasksChangedCallback cb;
    {
        LockGuard lock(_mutex);
        auto it = std::remove_if(_periodTasks.begin(), _periodTasks.end(),
                                 [id](const PeriodTask& t) { return t.id == id; });
        if (it != _periodTasks.end()) {
            _periodTasks.erase(it, _periodTasks.end());
            removed = true;
            cb = _changedCb;
        }
    }
    if (removed && cb) cb();
    return removed;
}

bool Scheduler::togglePeriodTask(uint32_t id, bool enabled) {
    bool updated = false;
    TasksChangedCallback cb;
    {
        LockGuard lock(_mutex);
        for (auto& t : _periodTasks) {
            if (t.id == id) {
                if (enabled && t.repeatType == RepeatType::WEEKLY && (t.weekDays & 0x7F) == 0) {
                    return false;
                }
                t.enabled = enabled;
                t.started = false;
                updated = true;
                cb = _changedCb;
                break;
            }
        }
    }
    if (updated && cb) cb();
    return updated;
}

uint32_t Scheduler::addCondTask(CondSource source, CondMetric metric, CompareOp compare,
                                float threshold, uint16_t durationMin, bool enabled) {
    if (!std::isfinite(threshold) || durationMin == 0) {
        return 0;
    }

    uint32_t id = 0;
    TasksChangedCallback cb;
    {
        LockGuard lock(_mutex);
        if (_condTasks.size() >= MAX_COND_TASKS) {
            Serial.println("[Scheduler] Rejected cond task: limit reached");
            return 0;
        }
        id = nextTaskIdLocked();
        CondTask t;
        t.id            = id;
        t.source        = source;
        t.metric        = metric;
        t.compare       = compare;
        t.threshold     = threshold;
        t.durationMin   = durationMin;
        t.enabled       = enabled;
        t.activeSinceMs = 0;
        _condTasks.push_back(t);
        cb = _changedCb;
    }
    if (cb) cb();
    return id;
}

bool Scheduler::removeCondTask(uint32_t id) {
    bool removed = false;
    TasksChangedCallback cb;
    {
        LockGuard lock(_mutex);
        auto it = std::remove_if(_condTasks.begin(), _condTasks.end(),
                                 [id](const CondTask& t) { return t.id == id; });
        if (it != _condTasks.end()) {
            _condTasks.erase(it, _condTasks.end());
            removed = true;
            cb = _changedCb;
        }
    }
    if (removed && cb) cb();
    return removed;
}

bool Scheduler::toggleCondTask(uint32_t id, bool enabled) {
    bool updated = false;
    TasksChangedCallback cb;
    {
        LockGuard lock(_mutex);
        for (auto& t : _condTasks) {
            if (t.id == id) {
                t.enabled = enabled;
                if (!enabled) t.activeSinceMs = 0;
                updated = true;
                cb = _changedCb;
                break;
            }
        }
    }
    if (updated && cb) cb();
    return updated;
}

void Scheduler::clearAll() {
    TasksChangedCallback cb;
    {
        LockGuard lock(_mutex);
        _periodTasks.clear();
        _condTasks.clear();
        _countdownActive = false;
        _countdownRemSec = 0;
        cb = _changedCb;
    }
    if (cb) cb();
}

float Scheduler::extractMetricValue(const PsuTelemetry& telem,
                                    CondSource source,
                                    CondMetric metric) {
    if (source == CondSource::SRC_INPUT) {
        return (metric == CondMetric::CURRENT) ? telem.iin : telem.win;
    }
    return (metric == CondMetric::CURRENT) ? telem.iout : telem.wout;
}

void Scheduler::tick(const PsuTelemetry& telem, bool timeSynced, int16_t tzOffsetMin) {
    bool triggerPowerOn  = false;
    bool triggerPowerOff = false;
    bool tasksModified   = false;
    PowerActionCallback  powerCb;
    TasksChangedCallback changedCb;

    const uint32_t nowMs = millis();
    const uint32_t nonZeroMs = (nowMs == 0) ? 1UL : nowMs;

    {
        LockGuard lock(_mutex);
        powerCb   = _powerCb;
        changedCb = _changedCb;

        // Require >= 3 consecutive powerOn==false/offline polls before treating rail as off,
        // so a single transient 1 Hz I2C glitch cannot wipe countdown or conditional timers.
        if (telem.online && telem.powerOn) {
            _powerOffStreak = 0;
        } else if (_powerOffStreak < POWER_OFF_DEBOUNCE_POLLS) {
            ++_powerOffStreak;
        }
        const bool confirmedPowerOff = (_powerOffStreak >= POWER_OFF_DEBOUNCE_POLLS);

        // 1. Countdown shutdown timer (offline — does not depend on NTP)
        if (_countdownActive) {
            const bool inGrace = (nowMs - _countdownSetAtMs) < COUNTDOWN_GRACE_MS;
            if (!telem.powerOn && confirmedPowerOff && !inGrace) {
                // Confirmed powered off
                _countdownActive  = false;
                _countdownRemSec  = 0;
                _countdownSetAtMs = 0;
            } else if (telem.powerOn && _countdownRemSec > 0) {
                --_countdownRemSec;
                if (_countdownRemSec == 0) {
                    _countdownActive  = false;
                    _countdownSetAtMs = 0;
                    triggerPowerOff   = true;
                    Serial.println("[Scheduler] Countdown expired -> power OFF");
                }
            }
        }

        // 2. Conditional auto-off tasks (offline — runs without waiting for NTP)
        for (auto& task : _condTasks) {
            if (!task.enabled) {
                task.activeSinceMs = 0;
                continue;
            }
            if (!telem.online || !telem.powerOn) {
                if (confirmedPowerOff) {
                    task.activeSinceMs = 0;
                }
                continue;
            }

            const float curVal = extractMetricValue(telem, task.source, task.metric);
            const bool met = (task.compare == CompareOp::GREATER_THAN)
                                 ? (curVal > task.threshold)
                                 : (curVal < task.threshold);

            if (met) {
                if (task.activeSinceMs == 0) {
                    task.activeSinceMs = nonZeroMs;
                } else {
                    const uint32_t elapsedMs = nonZeroMs - task.activeSinceMs;
                    const uint32_t targetMs  = static_cast<uint32_t>(task.durationMin) * 60000UL;
                    if (elapsedMs >= targetMs) {
                        triggerPowerOff = true;
                        task.activeSinceMs = 0;
                        Serial.printf("[Scheduler] Cond task #%lu triggered (val=%.2f) -> power OFF\n",
                                      static_cast<unsigned long>(task.id), curVal);
                    }
                }
            } else {
                task.activeSinceMs = 0;
            }
        }

        // 3. Calendar / Period tasks (minute-boundary evaluation when SNTP time is valid)
        if (timeSynced && !_periodTasks.empty()) {
            time_t nowSec = 0;
            time(&nowSec);
            struct tm tmNow {};
            if (getLocalTm(nowSec, tzOffsetMin, &tmNow) && (tmNow.tm_year + 1900 >= 2023)) {
                const int64_t currentMinute =
                    static_cast<int64_t>((nowSec + static_cast<time_t>(tzOffsetMin) * 60) / 60);
                if (currentMinute != _lastEvalMinute) {
                    _lastEvalMinute = currentMinute;

                    for (auto& task : _periodTasks) {
                        if (!task.enabled) continue;
                        if (task.repeatType == RepeatType::WEEKLY && (task.weekDays & 0x7F) == 0) {
                            continue;
                        }

                        const bool matchStart =
                            (tmNow.tm_hour == task.startHour && tmNow.tm_min == task.startMinute);
                        const bool matchEnd =
                            (tmNow.tm_hour == task.endHour && tmNow.tm_min == task.endMinute);

                        if (task.type == TimeTaskType::TIMER_ON) {
                            if (matchStart && weekdayMatches(task.repeatType, task.weekDays, tmNow.tm_wday)) {
                                triggerPowerOn = true;
                                Serial.printf("[Scheduler] Timer ON #%lu fired\n",
                                              static_cast<unsigned long>(task.id));
                                if (task.repeatType == RepeatType::ONCE) {
                                    task.enabled = false;
                                    tasksModified = true;
                                }
                            }
                        } else if (task.type == TimeTaskType::TIMER_OFF) {
                            if (matchEnd && weekdayMatches(task.repeatType, task.weekDays, tmNow.tm_wday)) {
                                triggerPowerOff = true;
                                Serial.printf("[Scheduler] Timer OFF #%lu fired\n",
                                              static_cast<unsigned long>(task.id));
                                if (task.repeatType == RepeatType::ONCE) {
                                    task.enabled = false;
                                    tasksModified = true;
                                }
                            }
                        } else if (task.type == TimeTaskType::PERIOD) {
                            const uint16_t startMinOfDay = task.startHour * 60u + task.startMinute;
                            const uint16_t endMinOfDay   = task.endHour * 60u + task.endMinute;
                            const bool spansMidnight     = (endMinOfDay < startMinOfDay);

                            if (matchStart && weekdayMatches(task.repeatType, task.weekDays, tmNow.tm_wday)) {
                                triggerPowerOn = true;
                                task.started   = true;
                                Serial.printf("[Scheduler] Period #%lu start -> power ON\n",
                                              static_cast<unsigned long>(task.id));
                            }
                            if (matchEnd) {
                                // Gate ONCE PERIOD end on runtime started flag so a task created
                                // before its start window doesn't trigger end & disable itself early.
                                if (task.repeatType == RepeatType::ONCE && !task.started) {
                                    continue;
                                }
                                const int endWday = spansMidnight ? ((tmNow.tm_wday + 6) % 7) : tmNow.tm_wday;
                                if (weekdayMatches(task.repeatType, task.weekDays, endWday)) {
                                    triggerPowerOff = true;
                                    Serial.printf("[Scheduler] Period #%lu end -> power OFF\n",
                                                  static_cast<unsigned long>(task.id));
                                    if (task.repeatType == RepeatType::ONCE) {
                                        task.enabled = false;
                                        task.started = false;
                                        tasksModified = true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Invoke callbacks outside mutex to prevent lock-order inversions
    if (powerCb) {
        if (triggerPowerOff) {
            powerCb(false);
        } else if (triggerPowerOn) {
            powerCb(true);
        }
    }
    if (tasksModified && changedCb) {
        changedCb();
    }
}

}  // namespace mynova
