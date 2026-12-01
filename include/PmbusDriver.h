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
    // Note: powerOn() refuses to energize if safetyLatched is active (defense-in-depth).
    void setPower(bool on);
    void powerOn();
    void powerOff();
    // Silently re-assert OFF GPIO sequence (for stuck-rail/slow-bleed safety enforcement).
    void reassertPowerOff();
    bool isCommandedOn() const;

    // Send PMBus CLEAR_FAULTS (0x03).
    bool clearFaults();

    // Command fan speed percentage (0..100). Note: Dell PSU thermal loop may override
    // unless keep-alive is active via applyFanControl().
    bool setFanSpeedPct(uint8_t pct);

    // v2.1 Fan Keep-Alive & 3-Point Thermal Curve + Rated Power Override
    void setFanControlConfig(const FanControlConfig& cfg);
    FanControlConfig getFanControlConfig() const;
    void applyFanControl(uint32_t nowMs);

    // v2.1 Software Safety Protection (Fast 200ms 3-sample re-check + Blanking + Latch)
    void setSafetyConfig(const SafetyConfig& cfg);
    SafetyConfig getSafetyConfig() const;
    bool isSafetyLatched() const;
    // Restore persisted safety latch state at boot BEFORE any power-on check.
    void restoreSafetyLatch(bool latched, const char* reason);
    // Clear software safety latch. Returns true if a latch was active and cleared.
    bool unlatchSafety();
    // Cut PSU power immediately and engage safety latch (if latchEnabled).
    void triggerSafetyLatch(const char* reason);
    // Zero-I2C check against latest polled telemetry (pre-filter before fast 200ms re-check).
    bool hasSafetyViolationCached(char* reasonBuf, size_t len, EventSource* outSource = nullptr) const;
    // Live PMBus register re-check for fast 200ms 3-sample confirmation.
    bool checkSafetyThresholdFast(char* reasonBuf, size_t len, EventSource* outSource = nullptr);

    // Restore / reset accumulated kWh energy counters.
    void setEnergy(double kwhIn, double kwhOut);
    void resetEnergy();

    // Thread-safe copy of latest telemetry snapshot.
    PsuTelemetry getTelemetry() const;

    // Pure conversion & helper functions (public for unit-testing / diagnostics).
    static float    linear11ToFloat(uint16_t raw);
    static uint16_t floatToLinear11(float value);
    static float    linear16ToFloat(uint16_t rawVout, int8_t voutExp = -9);
    static float    dellDecodeVout(uint16_t rawVout, int8_t voutExp = -9);
    static uint16_t inferRatedPowerFromModel(const char* model);
    static uint8_t  computeCurveFanPct(float maxTempC, const FanControlConfig& cfg, bool& curveActive);

private:
    struct SafetySample {
        float vout              = 0.0f;
        bool  hasVout           = false;
        float iout              = 0.0f;
        bool  hasIout           = false;
        float wout              = 0.0f;
        bool  hasWout           = false;
        float vin               = 0.0f;
        bool  hasVin            = false;
        float maxTemp           = 0.0f;
        bool  hasTemp           = false;
        float fanRpm            = 0.0f;
        bool  hasFanRpm         = false;
        bool  fanStallSustained = false;
    };

    void recoverI2cBusLocked();
    bool checkOnlineLocked();
    bool sendClearFaultsLocked();
    bool readByteLocked(uint8_t reg, uint8_t& out);
    bool writeByteLocked(uint8_t reg, uint8_t value);
    bool readWordLocked(uint8_t reg, uint16_t& out);
    bool writeWordLocked(uint8_t reg, uint16_t value);
    bool readLinear11Locked(uint8_t reg, float& out);
    bool readUnsignedLinear11Locked(uint8_t reg, float& out);
    bool readTempLocked(uint8_t reg, float& out);
    bool readStringLocked(uint8_t reg, char* out, size_t maxLen);
    void readMfrInfoLocked();
    void detectRatedPowerLocked();
    void updateEffectiveRatedPowerLocked();
    bool writeFanSpeedLocked(uint8_t pct);
    void pollStatusLocked();
    void formatFaultTextLocked();
    bool getMaxValidTempLocked(float& outMaxTemp) const;
    bool isInrushBlankActiveLocked(uint32_t nowMs) const;
    bool evaluateSafetyValuesLocked(const SafetySample& sample,
                                    uint32_t nowMs,
                                    char* reasonBuf,
                                    size_t len,
                                    EventSource* outSource) const;

    mutable SemaphoreHandle_t _mutex = nullptr;
    TwoWire*         _wire                  = nullptr;
    uint8_t          _sdaPin                = PIN_PMBUS_SDA;
    uint8_t          _sclPin                = PIN_PMBUS_SCL;
    uint8_t          _psonPin               = PIN_SW_PSON;
    uint8_t          _pskillPin             = PIN_SW_PSKILL;
    uint8_t          _addr                  = PMBUS_ADDR;
    bool             _commandedOn           = false;
    bool             _fanRpmMode            = false;
    bool             _fanConfigRead         = false;
    uint8_t          _fanConfigAttempts     = 0;
    bool             _voutModeRead          = false;
    uint8_t          _voutModeAttempts      = 0;
    int8_t           _voutExp               = -9;
    bool             _temp3Probed           = false;
    bool             _temp3Supported        = true;
    bool             _fanCmdProbed          = false;
    bool             _fanCmdSupported       = true;
    bool             _ratedProbed           = false;
    bool             _mfrProbed             = false;
    uint8_t          _mfrAttempts           = 0;
    bool             _writeProtectDone      = false;
    bool             _writeProtectSupported = true;
    bool             _probeCmlCleared       = false;
    uint16_t         _detectedRatedPowerW   = 0;
    float            _detectedRatedCurrentA = 0.0f;
    uint32_t         _offlineStreak         = 0;
    bool             _prevPowerOn           = false;
    bool             _hasPowerTransition    = false;
    bool             _inrushBlankPending    = false;
    uint32_t         _powerTransitionMs     = 0;
    uint32_t         _powerOnStartMs        = 0;
    uint64_t         _powerOnStartSec       = 0;
    uint32_t         _lastIntegrateMs       = 0;
    uint8_t          _fanStallStreak        = 0;

    // Live-sample validity flags from most recent poll (prevents stale/NACK safety trips)
    bool             _validVout             = false;
    bool             _validIout             = false;
    bool             _validWout             = false;
    bool             _validVin              = false;
    bool             _validFanRpm           = false;
    bool             _tempValid[3]          = {false, false, false};

    // v2.1 Fan Control & Safety state
    FanControlConfig _fanCfg;
    bool             _curveActive           = false;
    uint8_t          _lastWrittenFanPct     = 255;  // 255 = unwritten sentinel
    uint32_t         _lastFanWriteMs        = 0;
    SafetyConfig     _safetyCfg;
    bool             _safetyLatched         = false;

    PsuTelemetry     _telem;
};

}  // namespace mynova
