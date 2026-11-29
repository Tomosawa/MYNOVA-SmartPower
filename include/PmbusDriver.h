#pragma once

#include <Arduino.h>
#include <Wire.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "AppTypes.h"
#include "PinConfig.h"

namespace mynova {

class PmbusDriver {
public:
    static constexpr float OVERTEMP_ALERT_C       = 75.0f;
    static constexpr float FAN_STALL_MIN_WOUT     = 50.0f;
    static constexpr float FAN_STALL_MIN_RPM      = 100.0f;
    static constexpr uint8_t FAN_STALL_POLL_COUNT = 5;

    PmbusDriver();
    ~PmbusDriver();

    // Initialize PS_ON_L / PS_KILL_L pins and Wire1 PMBus I2C @ 100kHz.
    bool begin(TwoWire* wire = &Wire1,
               uint8_t sdaPin = PIN_PMBUS_SDA,
               uint8_t sclPin = PIN_PMBUS_SCL,
               uint8_t psonPin = PIN_SW_PSON,
               uint8_t pskillPin = PIN_SW_PSKILL,
               uint8_t addr = PMBUS_ADDR);

    // Perform one complete 1Hz telemetry poll (thread-safe).
    // Returns true if PSU responded online.
    bool poll();

    // Switch PSU main 12V output using verified Dell PS_ON_L / PS_KILL_L sequence.
    void setPower(bool on);
    void powerOn();
    void powerOff();

    // Send PMBus CLEAR_FAULTS (0x03).
    bool clearFaults();

    // Command fan speed percentage (0..100). Note: Dell PSU thermal loop may override.
    bool setFanSpeedPct(uint8_t pct);

    // Restore / reset accumulated kWh energy counters.
    void setEnergy(double kwhIn, double kwhOut);
    void resetEnergy();

    // Thread-safe copy of latest telemetry snapshot.
    PsuTelemetry getTelemetry() const;

    // Pure conversion helpers (public for unit-testing / diagnostics).
    static float    linear11ToFloat(uint16_t raw);
    static uint16_t floatToLinear11(float value);
    static float    linear16ToFloat(uint16_t rawVout, int8_t voutExp = -9);
    static float    dellDecodeVout(uint16_t rawVout, int8_t voutExp = -9);

private:
    void recoverI2cBusLocked();
    bool checkOnlineLocked();
    bool readByteLocked(uint8_t reg, uint8_t& out);
    bool writeByteLocked(uint8_t reg, uint8_t value);
    bool readWordLocked(uint8_t reg, uint16_t& out);
    bool writeWordLocked(uint8_t reg, uint16_t value);
    bool readLinear11Locked(uint8_t reg, float& out);
    bool readStringLocked(uint8_t reg, char* out, size_t maxLen);
    void readMfrInfoLocked();
    void pollStatusLocked();
    void formatFaultTextLocked();

    mutable SemaphoreHandle_t _mutex = nullptr;
    TwoWire*     _wire               = nullptr;
    uint8_t      _sdaPin             = PIN_PMBUS_SDA;
    uint8_t      _sclPin             = PIN_PMBUS_SCL;
    uint8_t      _psonPin            = PIN_SW_PSON;
    uint8_t      _pskillPin          = PIN_SW_PSKILL;
    uint8_t      _addr               = PMBUS_ADDR;
    bool         _fanRpmMode         = false;
    bool         _fanConfigRead      = false;
    bool         _voutModeRead       = false;
    int8_t       _voutExp            = -9;
    bool         _temp3Probed        = false;
    bool         _temp3Supported     = true;
    bool         _fanCmdProbed       = false;
    bool         _fanCmdSupported    = true;
    uint8_t      _offlineStreak      = 0;
    bool         _prevPowerOn        = false;
    bool         _hasPowerTransition = false;
    uint32_t     _powerTransitionMs  = 0;
    uint32_t     _powerOnStartMs     = 0;
    uint32_t     _lastIntegrateMs    = 0;
    uint8_t      _fanStallStreak     = 0;
    PsuTelemetry _telem;
};

}  // namespace mynova
