#include "Scheduler.h"
#include "LogBuffer.h"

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
    if (powerCb) {
        _powerCmdCb = [cb = std::move(powerCb)](bool powerOn, EventSource /*src*/) {
            cb(powerOn);
        };
    } else {
        _powerCmdCb = nullptr;
    }
    _changedCb = std::move(changedCb);
}

void Scheduler::beginWithSource(PowerCommandCallback powerCmdCb, TasksChangedCallback changedCb) {
    LockGuard lock(_mutex);
    _powerCmdCb = std::move(powerCmdCb);
    _changedCb  = std::move(changedCb);
}

void Scheduler::setArmCutoffConfig(const ArmCutoffConfig& cfg) {
    LockGuard lock(_mutex);
    const bool holdChanged = (_armCfg.holdMin != cfg.holdMin);
    _armCfg = cfg;
    if (!_armCfg.enabled) {
        _armState           = ArmState::OFF;
        _armCountingSinceMs = 0;
        _armRemainSec       = 0;
    } else if (_armState == ArmState::OFF) {
        _armState           = ArmState::IDLE;
        _armCountingSinceMs = 0;
        _armRemainSec       = 0;
    } else if (holdChanged && _armState == ArmState::COUNTING) {
        // Re-anchor remaining countdown cleanly if holdMin changed mid-countdown
        _armCountingSinceMs = millis();
        if (_armCountingSinceMs == 0) _armCountingSinceMs = 1;
        _armRemainSec       = static_cast<uint32_t>(_armCfg.holdMin) * 60UL;
    }
}

ArmCutoffConfig Scheduler::getArmCutoffConfig() const {
    LockGuard lock(_mutex);
    return _armCfg;
}

ArmState Scheduler::getArmState() const {
    LockGuard lock(_mutex);
    return _armState;
}

uint32_t Scheduler::getArmCutoffRemainingSec() const {
    LockGuard lock(_mutex);
    return (_armState == ArmState::COUNTING) ? _armRemainSec : 0;
}

void Scheduler::setCountdown(uint32_t seconds) {
    LockGuard lock(_mutex);
    if (seconds == 0) {
        _countdownActive  = false;
        _countdownRemSec  = 0;
        _countdownSetAtMs = 0;
        Console.println("[Scheduler] Countdown cancelled");
    } else {
        _countdownActive  = true;
        _countdownRemSec  = seconds;
        _countdownSetAtMs = millis();
        _powerOffStreak   = 0;
        Console.printf("[Scheduler] Countdown set: %lu s\n", static_cast<unsigned long>(seconds));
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
        // Defensive guard against legacy invalid WEEKLY tasks with weekDays == 0
        if (t.repeatType == RepeatType::WEEKLY && (t.weekDays & 0x7F) == 0) {
            t.enabled = false;
        }
        // Defensive guard against invalid PERIOD tasks with start == end
        if (t.type == TimeTaskType::PERIOD &&
            t.startHour == t.endHour && t.startMinute == t.endMinute) {
            t.enabled = false;
        }
        // Preserve persisted started state ONLY for active ONCE PERIOD tasks across reboot
        if (!(t.enabled && t.type == TimeTaskType::PERIOD && t.repeatType == RepeatType::ONCE)) {
            t.started = false;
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
    if (type == TimeTaskType::PERIOD && startHour == endHour && startMinute == endMinute) {
        Console.println("[Scheduler] Rejected PERIOD task with start == end");
        return 0;
    }
    // Prevent legacy infinite-loop bug when WEEKLY task has empty weekday bitmask
    if (repeatType == RepeatType::WEEKLY && (weekDays & 0x7F) == 0) {
        Console.println("[Scheduler] Rejected WEEKLY period task with weekDays == 0");
        return 0;
    }

    uint32_t id = 0;
    TasksChangedCallback cb;
    {
        LockGuard lock(_mutex);
        if (_periodTasks.size() >= MAX_PERIOD_TASKS) {
            Console.println("[Scheduler] Rejected period task: limit reached");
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
                if (enabled && t.type == TimeTaskType::PERIOD &&
                    t.startHour == t.endHour && t.startMinute == t.endMinute) {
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
            Console.println("[Scheduler] Rejected cond task: limit reached");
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
        _countdownActive    = false;
        _countdownRemSec    = 0;
        _armCountingSinceMs = 0;
        _armRemainSec       = 0;
        if (_armCfg.enabled) {
            _armState = ArmState::IDLE;
        } else {
            _armState = ArmState::OFF;
        }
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
    bool                 triggerPowerOn  = false;
    bool                 triggerPowerOff = false;
    EventSource          powerOffSource  = EventSource::SCHEDULE;
    EventSource          powerOnSource   = EventSource::SCHEDULE;
    bool                 tasksModified   = false;
    PowerCommandCallback powerCmdCb;
    TasksChangedCallback changedCb;

    const uint32_t nowMs = millis();
    const uint32_t nonZeroMs = (nowMs == 0) ? 1UL : nowMs;

    {
        LockGuard lock(_mutex);
        powerCmdCb = _powerCmdCb;
        changedCb  = _changedCb;

        // Require >= 3 consecutive powerOn==false/offline polls before treating rail as off,
        // so a single transient 1 Hz I2C glitch cannot wipe countdown, ArmCutoff, or conditional timers.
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
                    powerOffSource    = EventSource::COUNTDOWN;
                    Console.println("[Scheduler] Countdown expired -> power OFF");
                }
            }
        }

        // 2. v2.1 Arm-then-Cutoff FSM (offline — does not depend on NTP)
        if (!_armCfg.enabled) {
            _armState           = ArmState::OFF;
            _armCountingSinceMs = 0;
            _armRemainSec       = 0;
        } else {
            if (_armState == ArmState::OFF) {
                _armState = ArmState::IDLE;
            }

            if (!telem.online || !telem.powerOn) {
                if (confirmedPowerOff) {
                    _armState           = ArmState::IDLE;
                    _armCountingSinceMs = 0;
                    _armRemainSec       = 0;
                }
            } else {
                const float wout = telem.wout;
                switch (_armState) {
                    case ArmState::IDLE:
                        if (wout >= _armCfg.armW) {
                            _armState           = ArmState::ARMED;
                            _armCountingSinceMs = 0;
                            _armRemainSec       = 0;
                            Console.printf("[Scheduler] ArmCutoff ARMED (wout=%.1fW >= %.1fW)\n",
                                          static_cast<double>(wout),
                                          static_cast<double>(_armCfg.armW));
                        }
                        break;

                    case ArmState::ARMED:
                        if (wout <= _armCfg.cutoffW) {
                            _armState           = ArmState::COUNTING;
                            _armCountingSinceMs = nonZeroMs;
                            _armRemainSec       = static_cast<uint32_t>(_armCfg.holdMin) * 60UL;
                            Console.printf("[Scheduler] ArmCutoff COUNTING (wout=%.1fW <= %.1fW, hold=%um)\n",
                                          static_cast<double>(wout),
                                          static_cast<double>(_armCfg.cutoffW),
                                          static_cast<unsigned>(_armCfg.holdMin));
                        }
                        break;

                    case ArmState::COUNTING:
                        if (wout > _armCfg.cutoffW) {
                            _armState           = ArmState::ARMED;
                            _armCountingSinceMs = 0;
                            _armRemainSec       = 0;
                            Console.printf("[Scheduler] ArmCutoff resumed ARMED (wout=%.1fW > %.1fW)\n",
                                          static_cast<double>(wout),
                                          static_cast<double>(_armCfg.cutoffW));
                        } else {
                            const uint32_t elapsedMs = nonZeroMs - _armCountingSinceMs;
                            const uint32_t targetMs  = static_cast<uint32_t>(_armCfg.holdMin) * 60000UL;
                            if (elapsedMs >= targetMs) {
                                triggerPowerOff     = true;
                                powerOffSource      = EventSource::ARM_CUTOFF;
                                _armState           = ArmState::IDLE;
                                _armCountingSinceMs = 0;
                                _armRemainSec       = 0;
                                Console.println("[Scheduler] ArmCutoff hold expired -> power OFF");
                            } else {
                                _armRemainSec = (targetMs - elapsedMs + 999UL) / 1000UL;
                            }
                        }
                        break;

                    case ArmState::OFF:
                    default:
                        _armState = ArmState::IDLE;
                        break;
                }
            }
        }

        // 3. Conditional auto-off tasks (offline — runs without waiting for NTP)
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
                        if (!triggerPowerOff) {
                            powerOffSource = EventSource::SCHEDULE;
                        }
                        triggerPowerOff = true;
                        task.activeSinceMs = 0;
                        Console.printf("[Scheduler] Cond task #%lu triggered (val=%.2f) -> power OFF\n",
                                      static_cast<unsigned long>(task.id), curVal);
                    }
                }
            } else {
                task.activeSinceMs = 0;
            }
        }

        // 4. Calendar / Period tasks (minute-boundary evaluation when SNTP time is valid)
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
                                powerOnSource  = EventSource::SCHEDULE;
                                Console.printf("[Scheduler] Timer ON #%lu fired\n",
                                              static_cast<unsigned long>(task.id));
                                if (task.repeatType == RepeatType::ONCE) {
                                    task.enabled = false;
                                    tasksModified = true;
                                }
                            }
                        } else if (task.type == TimeTaskType::TIMER_OFF) {
                            if (matchEnd && weekdayMatches(task.repeatType, task.weekDays, tmNow.tm_wday)) {
                                if (!triggerPowerOff) powerOffSource = EventSource::SCHEDULE;
                                triggerPowerOff = true;
                                Console.printf("[Scheduler] Timer OFF #%lu fired\n",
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
                                powerOnSource  = EventSource::SCHEDULE;
                                if (task.repeatType == RepeatType::ONCE && !task.started) {
                                    task.started  = true;
                                    tasksModified = true;  // Persist started flag so ONCE PERIOD end survives reboot
                                } else {
                                    task.started = true;
                                }
                                Console.printf("[Scheduler] Period #%lu start -> power ON\n",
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
                                    if (!triggerPowerOff) powerOffSource = EventSource::SCHEDULE;
                                    triggerPowerOff = true;
                                    Console.printf("[Scheduler] Period #%lu end -> power OFF\n",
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
    if (powerCmdCb) {
        if (triggerPowerOff) {
            powerCmdCb(false, powerOffSource);
        } else if (triggerPowerOn) {
            powerCmdCb(true, powerOnSource);
        }
    }
    if (tasksModified && changedCb) {
        changedCb();
    }
}

}  // namespace mynova
