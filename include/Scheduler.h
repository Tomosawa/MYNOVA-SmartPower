#pragma once

#include <functional>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "AppTypes.h"

namespace mynova {

class Scheduler {
public:
    static constexpr size_t MAX_PERIOD_TASKS = 16;
    static constexpr size_t MAX_COND_TASKS   = 16;

    using PowerActionCallback  = std::function<void(bool powerOn)>;
    using PowerCommandCallback = std::function<void(bool powerOn, EventSource source)>;
    using TasksChangedCallback = std::function<void()>;

    Scheduler();
    ~Scheduler();

    // Register callbacks (legacy overload without source, plus v2.1 overload with EventSource).
    void begin(PowerActionCallback powerCb, TasksChangedCallback changedCb = nullptr);
    void beginWithSource(PowerCommandCallback powerCmdCb, TasksChangedCallback changedCb = nullptr);

    // 1 Hz scheduler tick.
    // - Countdown timer, Arm-then-Cutoff FSM, and conditional auto-off tasks run offline (independent of NTP).
    // - Period/calendar tasks execute whenever timeSynced == true using tzOffsetMin (thread-safe).
    void tick(const PsuTelemetry& telem, bool timeSynced, int16_t tzOffsetMin = 480);

    // v2.1 Arm-then-Cutoff automatic idle shutdown
    void            setArmCutoffConfig(const ArmCutoffConfig& cfg);
    ArmCutoffConfig getArmCutoffConfig() const;
    ArmState        getArmState() const;
    uint32_t        getArmCutoffRemainingSec() const;

    // Countdown shutdown timer (0 cancels).
    void     setCountdown(uint32_t seconds);
    void     cancelCountdown();
    uint32_t getCountdownRemaining() const;
    bool     isCountdownActive() const;

    // Bulk load from ConfigStore on boot.
    void loadTasks(const std::vector<PeriodTask>& periodTasks,
                   const std::vector<CondTask>& condTasks);

    // Thread-safe snapshots.
    std::vector<PeriodTask> getPeriodTasks() const;
    std::vector<CondTask>   getCondTasks() const;

    // Period task CRUD (returns task ID, or 0 on validation failure e.g. WEEKLY with weekDays==0).
    uint32_t addPeriodTask(TimeTaskType type,
                           uint8_t startHour, uint8_t startMinute,
                           uint8_t endHour, uint8_t endMinute,
                           RepeatType repeatType, uint8_t weekDays,
                           bool enabled = true);
    bool removePeriodTask(uint32_t id);
    bool togglePeriodTask(uint32_t id, bool enabled);

    // Conditional auto-off task CRUD (returns task ID, or 0 on validation failure).
    uint32_t addCondTask(CondSource source, CondMetric metric, CompareOp compare,
                         float threshold, uint16_t durationMin,
                         bool enabled = true);
    bool removeCondTask(uint32_t id);
    bool toggleCondTask(uint32_t id, bool enabled);

    // Clear all tasks and cancel countdown.
    void clearAll();

private:
    static float extractMetricValue(const PsuTelemetry& telem, CondSource source, CondMetric metric);
    uint32_t nextTaskIdLocked();

    mutable SemaphoreHandle_t _mutex = nullptr;
    PowerCommandCallback      _powerCmdCb;
    TasksChangedCallback      _changedCb;

    std::vector<PeriodTask>   _periodTasks;
    std::vector<CondTask>     _condTasks;
    uint32_t                  _lastTaskId        = 0;
    uint32_t                  _countdownRemSec   = 0;
    bool                      _countdownActive   = false;
    uint32_t                  _countdownSetAtMs  = 0;
    uint8_t                   _powerOffStreak    = 0;
    int64_t                   _lastEvalMinute    = -1;

    // v2.1 Arm-then-Cutoff FSM state
    ArmCutoffConfig           _armCfg;
    ArmState                  _armState          = ArmState::OFF;
    uint32_t                  _armCountingSinceMs = 0;
    uint32_t                  _armRemainSec      = 0;
};

}  // namespace mynova
