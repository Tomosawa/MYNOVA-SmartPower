#include "PmbusDriver.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace mynova {

namespace {

// PMBus command codes
constexpr uint8_t CMD_CLEAR_FAULTS       = 0x03;
constexpr uint8_t CMD_WRITE_PROTECT      = 0x10;
constexpr uint8_t CMD_VOUT_MODE          = 0x20;
constexpr uint8_t CMD_FAN_CONFIG_1_2     = 0x3A;
constexpr uint8_t CMD_FAN_COMMAND_1      = 0x3B;
constexpr uint8_t CMD_STATUS_WORD        = 0x79;
constexpr uint8_t CMD_STATUS_VOUT        = 0x7A;
constexpr uint8_t CMD_STATUS_IOUT        = 0x7B;
constexpr uint8_t CMD_STATUS_INPUT       = 0x7C;
constexpr uint8_t CMD_STATUS_TEMPERATURE = 0x7D;
constexpr uint8_t CMD_STATUS_CML         = 0x7E;
constexpr uint8_t CMD_STATUS_FANS_1_2    = 0x81;
constexpr uint8_t CMD_READ_VIN           = 0x88;
constexpr uint8_t CMD_READ_IIN           = 0x89;
constexpr uint8_t CMD_READ_VOUT          = 0x8B;
constexpr uint8_t CMD_READ_IOUT          = 0x8C;
constexpr uint8_t CMD_READ_TEMP_1        = 0x8D;
constexpr uint8_t CMD_READ_TEMP_2        = 0x8E;
constexpr uint8_t CMD_READ_TEMP_3        = 0x8F;
constexpr uint8_t CMD_READ_FAN_SPEED_1   = 0x90;
constexpr uint8_t CMD_READ_POUT          = 0x96;
constexpr uint8_t CMD_READ_PIN           = 0x97;
constexpr uint8_t CMD_MFR_ID             = 0x99;
constexpr uint8_t CMD_MFR_MODEL          = 0x9A;
constexpr uint8_t CMD_MFR_REVISION       = 0x9B;
constexpr uint8_t CMD_MFR_LOCATION       = 0x9C;
constexpr uint8_t CMD_MFR_DATE           = 0x9D;
constexpr uint8_t CMD_MFR_SERIAL         = 0x9E;
constexpr uint8_t CMD_MFR_IOUT_MAX       = 0xA6;
constexpr uint8_t CMD_MFR_POUT_MAX       = 0xA7;

// STATUS_WORD bits
constexpr uint16_t SW_CML_BIT       = (1u << 1);
constexpr uint16_t SW_TEMP_BIT      = (1u << 2);
constexpr uint16_t SW_VIN_UV_BIT    = (1u << 3);
constexpr uint16_t SW_IOUT_OC_BIT   = (1u << 4);
constexpr uint16_t SW_VOUT_OV_BIT   = (1u << 5);
constexpr uint16_t SW_OFF_BIT       = (1u << 6);
constexpr uint16_t SW_BUSY_BIT      = (1u << 7);
constexpr uint16_t SW_UNKNOWN_BIT   = (1u << 8);
constexpr uint16_t SW_OTHER_BIT     = (1u << 9);
constexpr uint16_t SW_FANS_BIT      = (1u << 10);
constexpr uint16_t SW_PG_NEG_BIT    = (1u << 11);
constexpr uint16_t SW_MFR_BIT       = (1u << 12);
constexpr uint16_t SW_INPUT_BIT     = (1u << 13);
constexpr uint16_t SW_IOUT_BIT      = (1u << 14);
constexpr uint16_t SW_VOUT_BIT      = (1u << 15);

// Bits that are normal in standby (PSU OFF) or during power-ramp transitions
constexpr uint16_t SW_STANDBY_MASK  = SW_OFF_BIT | SW_PG_NEG_BIT;
constexpr uint32_t POWER_TRANSITION_BLANK_MS = 2000UL;
constexpr uint8_t  OFFLINE_RECOVERY_POLLS    = 3;

void releaseI2cBusPins(uint8_t sdaPin, uint8_t sclPin) {
    pinMode(sdaPin, INPUT_PULLUP);
    pinMode(sclPin, INPUT_PULLUP);
    delayMicroseconds(10);

    // Clock up to 9 SCL pulses while SDA is held low by a stuck PMBus slave
    for (int i = 0; i < 9; ++i) {
        if (digitalRead(sdaPin) == HIGH) {
            break;
        }
        digitalWrite(sclPin, LOW);
        pinMode(sclPin, OUTPUT);
        delayMicroseconds(10);
        pinMode(sclPin, INPUT_PULLUP);
        delayMicroseconds(10);
    }

    // Generate an explicit STOP condition (SDA LOW -> SCL HIGH -> SDA HIGH)
    digitalWrite(sdaPin, LOW);
    pinMode(sdaPin, OUTPUT);
    delayMicroseconds(10);
    pinMode(sclPin, INPUT_PULLUP);
    delayMicroseconds(10);
    pinMode(sdaPin, INPUT_PULLUP);
    delayMicroseconds(10);
}

struct LockGuard {
    SemaphoreHandle_t m;
    explicit LockGuard(SemaphoreHandle_t mtx) : m(mtx) {
        if (m) xSemaphoreTakeRecursive(m, portMAX_DELAY);
    }
    ~LockGuard() {
        if (m) xSemaphoreGiveRecursive(m);
    }
};

void appendToken(char* buf, size_t bufSize, const char* token) {
    if (!buf || bufSize == 0 || !token || token[0] == '\0') return;
    size_t curLen = std::strlen(buf);
    if (curLen > 0 && curLen + 1 < bufSize) {
        buf[curLen++] = ' ';
        buf[curLen] = '\0';
    }
    size_t tokLen = std::strlen(token);
    if (curLen + tokLen >= bufSize) {
        if (bufSize - 1 <= curLen) return;
        tokLen = bufSize - 1 - curLen;
    }
    std::memcpy(buf + curLen, token, tokLen);
    buf[curLen + tokLen] = '\0';
}

}  // namespace

PmbusDriver::PmbusDriver() {
    _mutex = xSemaphoreCreateRecursiveMutex();
}

PmbusDriver::~PmbusDriver() {
    if (_mutex) {
        vSemaphoreDelete(_mutex);
        _mutex = nullptr;
    }
}

bool PmbusDriver::begin(TwoWire* wire,
                        uint8_t sdaPin,
                        uint8_t sclPin,
                        uint8_t psonPin,
                        uint8_t pskillPin,
                        uint8_t addr) {
    LockGuard lock(_mutex);
    _wire      = wire ? wire : &Wire1;
    _sdaPin    = sdaPin;
    _sclPin    = sclPin;
    _psonPin   = psonPin;
    _pskillPin = pskillPin;
    _addr      = addr;

    // Safe startup state: write LOW latch BEFORE switching to OUTPUT to prevent soft-reset glitch.
    digitalWrite(_psonPin, LOW);
    digitalWrite(_pskillPin, LOW);
    pinMode(_psonPin, OUTPUT);
    pinMode(_pskillPin, OUTPUT);

    // Release any stuck slave holding SDA low after a mid-transaction reset.
    releaseI2cBusPins(_sdaPin, _sclPin);

    const bool ok = _wire->begin(_sdaPin, _sclPin, PMBUS_I2C_FREQ_HZ);
    _wire->setTimeOut(50);  // Prevent indefinite I2C clock-stretch lockups
    _lastIntegrateMs = millis();

    Serial.printf("[PmbusDriver] Init %s (SDA=%u, SCL=%u, addr=0x%02X @ %luHz)\n",
                  ok ? "OK" : "FAILED", _sdaPin, _sclPin, addr,
                  static_cast<unsigned long>(PMBUS_I2C_FREQ_HZ));
    return ok;
}

void PmbusDriver::recoverI2cBusLocked() {
    if (!_wire) return;
    Serial.println("[PmbusDriver] Attempting I2C stuck-bus recovery (9x SCL + STOP)");
    _wire->end();
    releaseI2cBusPins(_sdaPin, _sclPin);
    _wire->begin(_sdaPin, _sclPin, PMBUS_I2C_FREQ_HZ);
    _wire->setTimeOut(50);
}

void PmbusDriver::setPower(bool on) {
    if (on) {
        powerOn();
    } else {
        powerOff();
    }
}

void PmbusDriver::powerOn() {
    LockGuard lock(_mutex);
    if (_safetyLatched) {
        Serial.printf("[PmbusDriver] Blocked powerOn: safety latched (%s)\n", _telem.safetyTripReason);
        return;
    }
    // Verified Dell PSU turn-on sequence: assert PS_KILL_L first, wait 20ms, then PS_ON_L.
    digitalWrite(_pskillPin, HIGH);
    vTaskDelay(pdMS_TO_TICKS(20));
    digitalWrite(_psonPin, HIGH);
    _powerTransitionMs  = millis();
    _hasPowerTransition = true;
    _inrushBlankPending = true;
    Serial.println("[PmbusDriver] PSU Power ON commanded");
}

void PmbusDriver::powerOff() {
    LockGuard lock(_mutex);
    // Verified Dell PSU turn-off sequence: deassert PS_ON_L first, wait 20ms, then PS_KILL_L.
    digitalWrite(_psonPin, LOW);
    vTaskDelay(pdMS_TO_TICKS(20));
    digitalWrite(_pskillPin, LOW);
    _powerTransitionMs  = millis();
    _hasPowerTransition = true;
    Serial.println("[PmbusDriver] PSU Power OFF commanded");
}

bool PmbusDriver::clearFaults() {
    LockGuard lock(_mutex);
    if (!_wire) return false;
    _wire->beginTransmission(_addr);
    _wire->write(CMD_CLEAR_FAULTS);
    const bool ok = (_wire->endTransmission(true) == 0);
    if (ok) {
        _telem.faultWord = 0;
        _telem.activeFaults = 0;
        _telem.statusVout = 0;
        _telem.statusIout = 0;
        _telem.statusInput = 0;
        _telem.statusTemp = 0;
        _telem.statusFans = 0;
        _telem.statusCml = 0;
        _fanStallStreak = 0;
        _telem.alertFanStall = false;
        formatFaultTextLocked();
    }
    return ok;
}

bool PmbusDriver::writeFanSpeedLocked(uint8_t pct) {
    if (!_wire) return false;
    if (pct > 100) pct = 100;

    if (!checkOnlineLocked()) return false;

    // Disable write protect on-demand before commanding fan
    writeByteLocked(CMD_WRITE_PROTECT, 0x00);

    if (!_fanConfigRead) {
        uint8_t fanCfg = 0;
        if (readByteLocked(CMD_FAN_CONFIG_1_2, fanCfg)) {
            // Bit 6: 0 = Duty Cycle (%), 1 = RPM
            _fanRpmMode = (fanCfg & 0x40u) != 0;
            _fanConfigRead = true;
        }
    }

    const float cmdVal = _fanRpmMode ? static_cast<float>(pct) * 100.0f : static_cast<float>(pct);
    const uint16_t raw = floatToLinear11(cmdVal);
    const bool ok = writeWordLocked(CMD_FAN_COMMAND_1, raw);
    if (ok) {
        _telem.fanPct = static_cast<float>(pct);
    }
    return ok;
}

bool PmbusDriver::setFanSpeedPct(uint8_t pct) {
    LockGuard lock(_mutex);
    if (pct > 100) pct = 100;
    const bool ok = writeFanSpeedLocked(pct);
    if (ok) {
        _lastWrittenFanPct  = pct;
        _lastFanWriteMs     = millis();
        _telem.appliedFanPct = pct;
    }
    return ok;
}

void PmbusDriver::setFanControlConfig(const FanControlConfig& cfg) {
    LockGuard lock(_mutex);
    const bool modeOrManualChanged = (_fanCfg.mode != cfg.mode || _fanCfg.manualPct != cfg.manualPct);
    _fanCfg = cfg;
    if (_fanCfg.mode != FanMode::CURVE) {
        _curveActive = false;
    }
    if (modeOrManualChanged) {
        // Force immediate re-apply on next applyFanControl() tick
        if (_fanCfg.mode == FanMode::AUTO && _lastWrittenFanPct == 255) {
            // Keep unwritten sentinel so AUTO doesn't needlessly write 0 on fresh boot
        } else if (_fanCfg.mode != FanMode::AUTO) {
            _lastWrittenFanPct = 255;
        }
    }
    updateEffectiveRatedPowerLocked();
}

FanControlConfig PmbusDriver::getFanControlConfig() const {
    LockGuard lock(_mutex);
    return _fanCfg;
}

uint8_t PmbusDriver::computeCurveFanPct(float maxTempC, const FanControlConfig& cfg, bool& curveActive) {
    const float t0 = static_cast<float>(cfg.curveT[0]);
    const float t1 = static_cast<float>(cfg.curveT[1]);
    const float t2 = static_cast<float>(cfg.curveT[2]);
    const float p0 = static_cast<float>(cfg.curveP[0]);
    const float p1 = static_cast<float>(cfg.curveP[1]);
    const float p2 = static_cast<float>(cfg.curveP[2]);

    if (!std::isfinite(maxTempC)) {
        curveActive = false;
        return 0;
    }

    // 3°C hysteresis below t0 to prevent rapid fan cycling around threshold
    if (!curveActive) {
        if (maxTempC >= t0) {
            curveActive = true;
        } else {
            return 0;
        }
    } else if (maxTempC < (t0 - 3.0f)) {
        curveActive = false;
        return 0;
    }

    float pct = p0;
    if (maxTempC <= t0) {
        pct = p0;
    } else if (maxTempC <= t1) {
        const float span = std::max(1.0f, t1 - t0);
        pct = p0 + (p1 - p0) * ((maxTempC - t0) / span);
    } else if (maxTempC <= t2) {
        const float span = std::max(1.0f, t2 - t1);
        pct = p1 + (p2 - p1) * ((maxTempC - t1) / span);
    } else {
        pct = p2;
    }

    if (pct < 0.0f) pct = 0.0f;
    if (pct > 100.0f) pct = 100.0f;
    return static_cast<uint8_t>(std::lround(pct));
}

void PmbusDriver::applyFanControl(uint32_t nowMs) {
    LockGuard lock(_mutex);
    if (!_telem.online || !_telem.powerOn) {
        if (_fanCfg.mode == FanMode::AUTO) {
            _telem.appliedFanPct = 0;
        }
        return;
    }

    uint8_t targetPct = 0;
    if (_fanCfg.mode == FanMode::AUTO) {
        targetPct = 0;
        _telem.appliedFanPct = 0;
        // Release previous manual/curve override back to PSU thermal loop once
        if (_lastWrittenFanPct != 0 && _lastWrittenFanPct != 255) {
            if (writeFanSpeedLocked(0)) {
                _lastWrittenFanPct = 0;
                _lastFanWriteMs = nowMs;
            }
        }
        return;
    } else if (_fanCfg.mode == FanMode::MANUAL) {
        targetPct = std::min<uint8_t>(100, _fanCfg.manualPct);
    } else {
        const float maxTemp = std::max({_telem.temp[0], _telem.temp[1], _telem.temp[2]});
        targetPct = computeCurveFanPct(maxTemp, _fanCfg, _curveActive);
    }

    _telem.appliedFanPct = targetPct;

    const bool changed = (targetPct != _lastWrittenFanPct);
    const bool keepAliveDue =
        (targetPct > 0) &&
        (_fanCfg.keepAliveSec > 0) &&
        ((nowMs - _lastFanWriteMs) >= static_cast<uint32_t>(_fanCfg.keepAliveSec) * 1000UL);

    if (changed || keepAliveDue) {
        if (writeFanSpeedLocked(targetPct)) {
            _lastWrittenFanPct = targetPct;
            _lastFanWriteMs = nowMs;
        }
    }
}

void PmbusDriver::setSafetyConfig(const SafetyConfig& cfg) {
    LockGuard lock(_mutex);
    _safetyCfg = cfg;
}

SafetyConfig PmbusDriver::getSafetyConfig() const {
    LockGuard lock(_mutex);
    return _safetyCfg;
}

bool PmbusDriver::isSafetyLatched() const {
    LockGuard lock(_mutex);
    return _safetyLatched;
}

bool PmbusDriver::unlatchSafety() {
    LockGuard lock(_mutex);
    const bool wasLatched = _safetyLatched;
    _safetyLatched = false;
    _telem.safetyLatched = false;
    _telem.safetyTripReason[0] = '\0';
    formatFaultTextLocked();
    if (wasLatched) {
        Serial.println("[PmbusDriver] Software safety latch cleared");
    }
    return wasLatched;
}

void PmbusDriver::triggerSafetyLatch(const char* reason) {
    LockGuard lock(_mutex);
    // Immediately cut PSU main output
    powerOff();
    _telem.powerOn = false;
    copyStr(_telem.safetyTripReason,
            sizeof(_telem.safetyTripReason),
            (reason && reason[0] != '\0') ? reason : "Safety Tripped");
    if (_safetyCfg.latchEnabled) {
        _safetyLatched = true;
        _telem.safetyLatched = true;
    }
    formatFaultTextLocked();
    Serial.printf("[PmbusDriver] SAFETY TRIP! latched=%u reason=%s\n",
                  _safetyLatched ? 1u : 0u,
                  _telem.safetyTripReason);
}

bool PmbusDriver::isInrushBlankActiveLocked(uint32_t nowMs) const {
    if (!_inrushBlankPending) return false;
    const uint32_t blankMs = static_cast<uint32_t>(_safetyCfg.blankingSec) * 1000UL;
    if (blankMs == 0) return false;
    if (_telem.powerOn && (nowMs - _powerOnStartMs) < blankMs) {
        return true;
    }
    if (_hasPowerTransition && (nowMs - _powerTransitionMs) < blankMs) {
        return true;
    }
    return false;
}

bool PmbusDriver::evaluateSafetyValuesLocked(float vout,
                                             float iout,
                                             float wout,
                                             float vin,
                                             float maxTemp,
                                             float fanRpm,
                                             bool fanStallSustained,
                                             uint32_t nowMs,
                                             char* reasonBuf,
                                             size_t len,
                                             EventSource* outSource) const {
    if (!_safetyCfg.enabled || vout < 1.0f) {
        return false;
    }

    const bool inInrushBlank = isInrushBlankActiveLocked(nowMs);

    // 1. Over-Temperature Protection (NEVER blanked during power-on inrush!)
    if (_safetyCfg.otpC > 0.0f && std::isfinite(maxTemp) && maxTemp >= _safetyCfg.otpC) {
        if (reasonBuf && len > 0) {
            std::snprintf(reasonBuf, len, "SoftOTP %.1fC >= %.1fC",
                          static_cast<double>(maxTemp), static_cast<double>(_safetyCfg.otpC));
        }
        if (outSource) *outSource = EventSource::SOFT_OTP;
        return true;
    }

    // 2. Over-Current Protection (blanked during power-on inrush window)
    if (!inInrushBlank && _safetyCfg.ocpA > 0.0f && std::isfinite(iout) && iout >= _safetyCfg.ocpA) {
        if (reasonBuf && len > 0) {
            std::snprintf(reasonBuf, len, "SoftOCP %.1fA >= %.1fA",
                          static_cast<double>(iout), static_cast<double>(_safetyCfg.ocpA));
        }
        if (outSource) *outSource = EventSource::SOFT_OCP;
        return true;
    }

    // 3. Over-Power Protection (blanked during power-on inrush window)
    if (!inInrushBlank && _safetyCfg.oppW > 0.0f && std::isfinite(wout) && wout >= _safetyCfg.oppW) {
        if (reasonBuf && len > 0) {
            std::snprintf(reasonBuf, len, "SoftOPP %.0fW >= %.0fW",
                          static_cast<double>(wout), static_cast<double>(_safetyCfg.oppW));
        }
        if (outSource) *outSource = EventSource::SOFT_OPP;
        return true;
    }

    // 4. Input AC Under-Voltage Protection
    if (_safetyCfg.uvpVinV > 0.0f && std::isfinite(vin) && vin <= _safetyCfg.uvpVinV) {
        if (reasonBuf && len > 0) {
            std::snprintf(reasonBuf, len, "SoftUVP %.1fV <= %.1fV",
                          static_cast<double>(vin), static_cast<double>(_safetyCfg.uvpVinV));
        }
        if (outSource) *outSource = EventSource::SOFT_UVP;
        return true;
    }

    // 5. Fan Stall Cutoff (requires >= 5s sustained stall while wout >= 50W)
    if (_safetyCfg.fanStallCutoff && fanStallSustained &&
        wout >= FAN_STALL_MIN_WOUT && fanRpm < FAN_STALL_MIN_RPM) {
        if (reasonBuf && len > 0) {
            std::snprintf(reasonBuf, len, "FanStall %.0fRPM @ %.0fW",
                          static_cast<double>(fanRpm), static_cast<double>(wout));
        }
        if (outSource) *outSource = EventSource::FAN_STALL;
        return true;
    }

    return false;
}

bool PmbusDriver::hasSafetyViolationCached(char* reasonBuf, size_t len, EventSource* outSource) const {
    LockGuard lock(_mutex);
    if (!_telem.online || !_telem.powerOn || !_safetyCfg.enabled) {
        return false;
    }
    const float maxTemp = std::max({_telem.temp[0], _telem.temp[1], _telem.temp[2]});
    return evaluateSafetyValuesLocked(_telem.vout,
                                      _telem.iout,
                                      _telem.wout,
                                      _telem.vin,
                                      maxTemp,
                                      _telem.fanRpm,
                                      _telem.alertFanStall,
                                      millis(),
                                      reasonBuf,
                                      len,
                                      outSource);
}

bool PmbusDriver::checkSafetyThresholdFast(char* reasonBuf, size_t len, EventSource* outSource) {
    LockGuard lock(_mutex);
    if (!_wire || !_telem.online || !_telem.powerOn || !_safetyCfg.enabled) {
        return false;
    }

    const uint32_t nowMs = millis();

    // Verify PSU main rail is still energized via live READ_VOUT
    uint16_t rawVout = 0;
    float vout = _telem.vout;
    if (readWordLocked(CMD_READ_VOUT, rawVout)) {
        vout = std::max(0.0f, linear16ToFloat(rawVout, _voutExp));
        _telem.vout = vout;
    }
    if (vout < 1.0f) {
        return false;
    }

    const bool inInrushBlank = isInrushBlankActiveLocked(nowMs);
    float iout    = _telem.iout;
    float wout    = _telem.wout;
    float vin     = _telem.vin;
    float fanRpm  = _telem.fanRpm;
    float t0      = _telem.temp[0];
    float t1      = _telem.temp[1];
    float t2      = _telem.temp[2];
    float val     = 0.0f;

    if (_safetyCfg.otpC > 0.0f) {
        if (readLinear11Locked(CMD_READ_TEMP_1, val)) t0 = val;
        if (readLinear11Locked(CMD_READ_TEMP_2, val)) t1 = val;
        if (_temp3Supported && readLinear11Locked(CMD_READ_TEMP_3, val)) t2 = val;
    }
    if (!inInrushBlank && _safetyCfg.ocpA > 0.0f) {
        if (readLinear11Locked(CMD_READ_IOUT, val)) iout = std::max(0.0f, val);
    }
    if ((!inInrushBlank && _safetyCfg.oppW > 0.0f) || (_safetyCfg.fanStallCutoff && _telem.alertFanStall)) {
        if (readLinear11Locked(CMD_READ_POUT, val)) wout = std::max(0.0f, val);
    }
    if (_safetyCfg.uvpVinV > 0.0f) {
        if (readLinear11Locked(CMD_READ_VIN, val)) vin = std::max(0.0f, val);
    }
    if (_safetyCfg.fanStallCutoff && _telem.alertFanStall) {
        if (readLinear11Locked(CMD_READ_FAN_SPEED_1, val)) fanRpm = std::max(0.0f, val);
    }

    const float maxTemp = std::max({t0, t1, t2});
    return evaluateSafetyValuesLocked(vout,
                                      iout,
                                      wout,
                                      vin,
                                      maxTemp,
                                      fanRpm,
                                      _telem.alertFanStall,
                                      nowMs,
                                      reasonBuf,
                                      len,
                                      outSource);
}

void PmbusDriver::setEnergy(double kwhIn, double kwhOut) {
    LockGuard lock(_mutex);
    _telem.kwhIn  = (std::isfinite(kwhIn) && kwhIn >= 0.0) ? kwhIn : 0.0;
    _telem.kwhOut = (std::isfinite(kwhOut) && kwhOut >= 0.0) ? kwhOut : 0.0;
}

void PmbusDriver::resetEnergy() {
    LockGuard lock(_mutex);
    _telem.kwhIn = 0.0;
    _telem.kwhOut = 0.0;
}

PsuTelemetry PmbusDriver::getTelemetry() const {
    LockGuard lock(_mutex);
    return _telem;
}

bool PmbusDriver::poll() {
    LockGuard lock(_mutex);
    const uint32_t nowMs = millis();

    if (!_wire || !checkOnlineLocked()) {
        if (_offlineStreak < 255) {
            ++_offlineStreak;
        }
        if (_wire && (_offlineStreak == OFFLINE_RECOVERY_POLLS ||
                      (_offlineStreak > OFFLINE_RECOVERY_POLLS && (_offlineStreak % 10) == 0))) {
            recoverI2cBusLocked();
        }
        _telem.online = false;
        _telem.powerOn = false;
        _telem.vin = 0.0f;
        _telem.iin = 0.0f;
        _telem.win = 0.0f;
        _telem.vout = 0.0f;
        _telem.iout = 0.0f;
        _telem.wout = 0.0f;
        _telem.eff = 0.0f;
        _telem.temp[0] = 0.0f;
        _telem.temp[1] = 0.0f;
        _telem.temp[2] = 0.0f;
        _telem.fanRpm = 0.0f;
        _telem.runSec = 0;
        _telem.alertFanStall = false;
        _telem.alertOverTemp = false;
        _fanStallStreak = 0;
        _prevPowerOn = false;
        _lastIntegrateMs = nowMs;
        if (_offlineStreak >= OFFLINE_RECOVERY_POLLS) {
            _fanConfigRead         = false;
            _voutModeRead          = false;
            _voutExp               = -9;
            _temp3Probed           = false;
            _temp3Supported        = true;
            _fanCmdProbed          = false;
            _fanCmdSupported       = true;
            _ratedProbed           = false;
            _detectedRatedPowerW   = 0;
            _detectedRatedCurrentA = 0.0f;
            _lastWrittenFanPct     = 255;
            _curveActive           = false;
            _telem.mfrValid        = false;
            updateEffectiveRatedPowerLocked();
        }
        copyStr(_telem.faultText, sizeof(_telem.faultText), "PSU OFFLINE");
        return false;
    }

    _offlineStreak = 0;
    _telem.online = true;

    // One-time MFR, rated power, VOUT_MODE, & FAN_CONFIG_1_2 read when PSU first comes online
    if (!_telem.mfrValid) {
        readMfrInfoLocked();
    }
    if (!_ratedProbed) {
        detectRatedPowerLocked();
    }
    if (!_voutModeRead) {
        uint8_t mode = 0;
        if (readByteLocked(CMD_VOUT_MODE, mode) && ((mode >> 5) == 0)) {
            // LINEAR16: 5-bit signed two's complement exponent in bits [4:0]
            _voutExp = (mode & 0x10u) ? static_cast<int8_t>(mode | 0xE0u)
                                      : static_cast<int8_t>(mode & 0x1Fu);
        } else {
            _voutExp = -9;  // Standard Dell PSU LINEAR16 fallback exponent
        }
        _voutModeRead = true;
    }
    if (!_fanConfigRead) {
        uint8_t fanCfg = 0;
        if (readByteLocked(CMD_FAN_CONFIG_1_2, fanCfg)) {
            _fanRpmMode = (fanCfg & 0x40u) != 0;
            _fanConfigRead = true;
        }
    }

    float val = 0.0f;
    uint16_t rawWord = 0;

    if (readLinear11Locked(CMD_READ_VIN, val))  _telem.vin  = std::max(0.0f, val);
    if (readLinear11Locked(CMD_READ_IIN, val))  _telem.iin  = std::max(0.0f, val);
    if (readLinear11Locked(CMD_READ_PIN, val))  _telem.win  = std::max(0.0f, val);

    // PMBus ULINEAR16 READ_VOUT decoded using VOUT_MODE exponent (default -9)
    if (readWordLocked(CMD_READ_VOUT, rawWord)) {
        _telem.vout = std::max(0.0f, linear16ToFloat(rawWord, _voutExp));
    }

    if (readLinear11Locked(CMD_READ_IOUT, val)) _telem.iout = std::max(0.0f, val);
    if (readLinear11Locked(CMD_READ_POUT, val)) _telem.wout = std::max(0.0f, val);

    if (readLinear11Locked(CMD_READ_TEMP_1, val)) _telem.temp[0] = val;
    if (readLinear11Locked(CMD_READ_TEMP_2, val)) _telem.temp[1] = val;
    if (_temp3Supported) {
        if (readLinear11Locked(CMD_READ_TEMP_3, val)) {
            _telem.temp[2] = val;
            _temp3Probed = true;
        } else if (!_temp3Probed) {
            _temp3Probed = true;
            _temp3Supported = false;
            _telem.temp[2] = 0.0f;
        }
    }

    if (readLinear11Locked(CMD_READ_FAN_SPEED_1, val)) {
        _telem.fanRpm = std::max(0.0f, val);
    }

    if (_fanCmdSupported) {
        if (readLinear11Locked(CMD_FAN_COMMAND_1, val)) {
            float pct = _fanRpmMode ? (val / 100.0f) : val;
            if (pct < 0.0f) pct = 0.0f;
            if (pct > 100.0f) pct = 100.0f;
            _telem.fanPct = pct;
            _fanCmdProbed = true;
        } else if (!_fanCmdProbed) {
            _fanCmdProbed = true;
            _fanCmdSupported = false;
        }
    }

    const float maxTemp = std::max({_telem.temp[0], _telem.temp[1], _telem.temp[2]});

    // Main 12V rail state (Vout >= 1.0V indicates main rail energized)
    _telem.powerOn = (_telem.vout >= 1.0f);

    if (_telem.powerOn != _prevPowerOn) {
        _powerTransitionMs  = nowMs;
        _hasPowerTransition = true;
    }

    // Session runtime & v2.1 Session Stats (reset on powerOn rising edge)
    if (_telem.powerOn) {
        if (!_prevPowerOn) {
            _powerOnStartMs     = nowMs;
            _inrushBlankPending = true;
            _telem.runSec       = 0;
            _telem.sessionWh    = 0.0f;
            _telem.sessionAh    = 0.0f;
            _telem.peakW        = _telem.wout;
            _telem.peakA        = _telem.iout;
            _telem.maxTempC     = maxTemp;
            _lastWrittenFanPct  = 255;  // Re-apply fan mode promptly on power-on
        } else {
            _telem.runSec = (nowMs - _powerOnStartMs) / 1000UL;
            if (_telem.wout > _telem.peakW) _telem.peakW = _telem.wout;
            if (_telem.iout > _telem.peakA) _telem.peakA = _telem.iout;
            if (maxTemp > _telem.maxTempC)  _telem.maxTempC = maxTemp;
        }
    } else {
        _telem.runSec       = 0;
        _inrushBlankPending = false;
    }
    _prevPowerOn = _telem.powerOn;

    // Expire transition/inrush flags cleanly to remain immune to 49.7-day millis() wraparound
    const uint32_t blankMs = static_cast<uint32_t>(_safetyCfg.blankingSec) * 1000UL;
    if (_hasPowerTransition && (nowMs - _powerTransitionMs) >= std::max(POWER_TRANSITION_BLANK_MS, blankMs)) {
        _hasPowerTransition = false;
    }
    if (_inrushBlankPending && _telem.powerOn &&
        (nowMs - _powerOnStartMs) >= blankMs &&
        (!_hasPowerTransition || (nowMs - _powerTransitionMs) >= blankMs)) {
        _inrushBlankPending = false;
    }

    // Conversion efficiency (%)
    if (_telem.powerOn && _telem.win > 5.0f && _telem.wout >= 0.0f) {
        float eff = (_telem.wout / _telem.win) * 100.0f;
        _telem.eff = std::min(100.0f, std::max(0.0f, eff));
    } else {
        _telem.eff = 0.0f;
    }

    // Accurate software kWh + session Wh/Ah integration
    const uint32_t dtMs = nowMs - _lastIntegrateMs;
    _lastIntegrateMs = nowMs;
    if (dtMs > 0 && dtMs < 10000UL) {
        const double dtHours = static_cast<double>(dtMs) / 3600000.0;
        if (_telem.win > 0.0f && _telem.win < 5000.0f) {
            _telem.kwhIn += (static_cast<double>(_telem.win) * dtHours) / 1000.0;
        }
        if (_telem.wout > 0.0f && _telem.wout < 5000.0f) {
            _telem.kwhOut += (static_cast<double>(_telem.wout) * dtHours) / 1000.0;
            if (_telem.powerOn) {
                _telem.sessionWh += static_cast<float>(static_cast<double>(_telem.wout) * dtHours);
            }
        }
        if (_telem.powerOn && _telem.iout > 0.0f && _telem.iout < 500.0f) {
            _telem.sessionAh += static_cast<float>(static_cast<double>(_telem.iout) * dtHours);
        }
    }

    // Safety alert checks: over-temperature & fan stall
    const float effectiveOtpC =
        (_safetyCfg.enabled && _safetyCfg.otpC > 0.0f) ? _safetyCfg.otpC : OVERTEMP_ALERT_C;
    _telem.alertOverTemp = (maxTemp >= effectiveOtpC);

    if (_telem.powerOn && _telem.wout >= FAN_STALL_MIN_WOUT && _telem.fanRpm < FAN_STALL_MIN_RPM) {
        if (_fanStallStreak < FAN_STALL_POLL_COUNT) {
            ++_fanStallStreak;
        }
    } else {
        _fanStallStreak = 0;
    }
    _telem.alertFanStall = (_fanStallStreak >= FAN_STALL_POLL_COUNT);

    // Keep safetyLatched synced into telemetry snapshot
    _telem.safetyLatched = _safetyLatched;

    // Poll STATUS_WORD (0x79) and decode active faults
    pollStatusLocked();

    _telem.lastUpdateMs = nowMs;
    return true;
}

bool PmbusDriver::checkOnlineLocked() {
    if (!_wire) return false;
    _wire->beginTransmission(_addr);
    return (_wire->endTransmission(true) == 0);
}

bool PmbusDriver::readByteLocked(uint8_t reg, uint8_t& out) {
    if (!_wire) return false;
    _wire->beginTransmission(_addr);
    _wire->write(reg);
    if (_wire->endTransmission(false) != 0) {
        return false;
    }
    const size_t got = _wire->requestFrom(static_cast<uint8_t>(_addr), static_cast<uint8_t>(1), static_cast<uint8_t>(true));
    if (got != 1 || _wire->available() < 1) {
        return false;
    }
    const int val = _wire->read();
    if (val < 0) {
        return false;
    }
    out = static_cast<uint8_t>(val & 0xFF);
    return true;
}

bool PmbusDriver::writeByteLocked(uint8_t reg, uint8_t value) {
    if (!_wire) return false;
    _wire->beginTransmission(_addr);
    _wire->write(reg);
    _wire->write(value);
    return (_wire->endTransmission(true) == 0);
}

bool PmbusDriver::readWordLocked(uint8_t reg, uint16_t& out) {
    if (!_wire) return false;
    _wire->beginTransmission(_addr);
    _wire->write(reg);
    if (_wire->endTransmission(false) != 0) {
        return false;
    }
    const size_t got = _wire->requestFrom(static_cast<uint8_t>(_addr), static_cast<uint8_t>(2), static_cast<uint8_t>(true));
    if (got != 2 || _wire->available() < 2) {
        return false;
    }
    const int lo = _wire->read();
    const int hi = _wire->read();
    if (lo < 0 || hi < 0) {
        return false;
    }
    out = static_cast<uint16_t>((static_cast<uint16_t>(hi & 0xFF) << 8) | static_cast<uint16_t>(lo & 0xFF));
    return true;
}

bool PmbusDriver::writeWordLocked(uint8_t reg, uint16_t value) {
    if (!_wire) return false;
    _wire->beginTransmission(_addr);
    _wire->write(reg);
    _wire->write(static_cast<uint8_t>(value & 0xFF));
    _wire->write(static_cast<uint8_t>((value >> 8) & 0xFF));
    return (_wire->endTransmission(true) == 0);
}

bool PmbusDriver::readLinear11Locked(uint8_t reg, float& out) {
    uint16_t raw = 0;
    if (!readWordLocked(reg, raw)) {
        return false;
    }
    const float f = linear11ToFloat(raw);
    if (!std::isfinite(f)) {
        return false;
    }
    out = f;
    return true;
}

bool PmbusDriver::readStringLocked(uint8_t reg, char* out, size_t maxLen) {
    if (!out || maxLen == 0) return false;
    out[0] = '\0';

    // SMBus block read: first byte returns string length
    uint8_t lenByte = 0;
    if (!readByteLocked(reg, lenByte) || lenByte == 0 || lenByte > 31) {
        return false;
    }

    const uint8_t reqLen = static_cast<uint8_t>(lenByte + 1);
    _wire->beginTransmission(_addr);
    _wire->write(reg);
    if (_wire->endTransmission(false) != 0) {
        return false;
    }
    const size_t got = _wire->requestFrom(static_cast<uint8_t>(_addr), reqLen, static_cast<uint8_t>(true));
    if (got < 2) {
        return false;
    }

    // Discard leading length byte
    const int countHdr = _wire->read();
    if (countHdr < 0) return false;

    size_t idx = 0;
    for (size_t i = 1; i < got && _wire->available() > 0; ++i) {
        const int ch = _wire->read();
        if (ch < 0) break;
        if (std::isprint(ch) && idx + 1 < maxLen) {
            out[idx++] = static_cast<char>(ch);
        }
    }
    // Trim trailing whitespace
    while (idx > 0 && out[idx - 1] == ' ') {
        --idx;
    }
    out[idx] = '\0';
    return idx > 0;
}

void PmbusDriver::readMfrInfoLocked() {
    bool anyOk = false;
    anyOk |= readStringLocked(CMD_MFR_ID, _telem.mfrId, sizeof(_telem.mfrId));
    anyOk |= readStringLocked(CMD_MFR_MODEL, _telem.mfrModel, sizeof(_telem.mfrModel));
    anyOk |= readStringLocked(CMD_MFR_REVISION, _telem.mfrRevision, sizeof(_telem.mfrRevision));
    anyOk |= readStringLocked(CMD_MFR_LOCATION, _telem.mfrLocation, sizeof(_telem.mfrLocation));
    anyOk |= readStringLocked(CMD_MFR_DATE, _telem.mfrDate, sizeof(_telem.mfrDate));
    anyOk |= readStringLocked(CMD_MFR_SERIAL, _telem.mfrSerial, sizeof(_telem.mfrSerial));

    if (anyOk) {
        _telem.mfrValid = true;
        Serial.printf("[PmbusDriver] PSU MFR: %s %s rev=%s sn=%s\n",
                      _telem.mfrId, _telem.mfrModel, _telem.mfrRevision, _telem.mfrSerial);
    }
}

uint16_t PmbusDriver::inferRatedPowerFromModel(const char* model) {
    if (!model || model[0] == '\0') return 0;

    // Known common Dell/server PSU wattage ratings (ordered largest-first)
    static constexpr uint16_t KNOWN_WATTS[] = {
        2800, 2400, 2200, 2000, 1800, 1600, 1400, 1200,
        1100, 1000, 900, 800, 750, 700, 600, 550, 500, 495, 460
    };

    const size_t modelLen = std::strlen(model);
    for (uint16_t w : KNOWN_WATTS) {
        char numStr[8];
        std::snprintf(numStr, sizeof(numStr), "%u", static_cast<unsigned>(w));
        const size_t numLen = std::strlen(numStr);

        const char* pos = model;
        while ((pos = std::strstr(pos, numStr)) != nullptr) {
            const size_t offset = static_cast<size_t>(pos - model);
            const bool prevDigit = (offset > 0) && std::isdigit(static_cast<unsigned char>(model[offset - 1]));
            const bool nextDigit = (offset + numLen < modelLen) &&
                                   std::isdigit(static_cast<unsigned char>(model[offset + numLen]));
            if (!prevDigit && !nextDigit) {
                return w;
            }
            pos += numLen;
        }
    }
    return 0;
}

void PmbusDriver::detectRatedPowerLocked() {
    _ratedProbed = true;
    _detectedRatedPowerW = 0;
    _detectedRatedCurrentA = 0.0f;

    float poutMax = 0.0f;
    if (readLinear11Locked(CMD_MFR_POUT_MAX, poutMax) &&
        poutMax >= 100.0f && poutMax <= 5000.0f) {
        _detectedRatedPowerW = static_cast<uint16_t>(std::lround(poutMax));
    }

    float ioutMax = 0.0f;
    if (readLinear11Locked(CMD_MFR_IOUT_MAX, ioutMax) &&
        ioutMax >= 5.0f && ioutMax <= 450.0f) {
        _detectedRatedCurrentA = ioutMax;
    }

    // Fallback: infer rated power from MFR_MODEL string (e.g., D750E-S6 -> 750W)
    if (_detectedRatedPowerW == 0 && _telem.mfrModel[0] != '\0') {
        _detectedRatedPowerW = inferRatedPowerFromModel(_telem.mfrModel);
    }

    if (_detectedRatedPowerW > 0 && _detectedRatedCurrentA <= 0.0f) {
        _detectedRatedCurrentA = static_cast<float>(_detectedRatedPowerW) / 12.0f;
    } else if (_detectedRatedPowerW == 0 && _detectedRatedCurrentA > 0.0f) {
        _detectedRatedPowerW = static_cast<uint16_t>(std::lround(_detectedRatedCurrentA * 12.0f));
    }

    updateEffectiveRatedPowerLocked();
    Serial.printf("[PmbusDriver] Rated power: detected=%uW (%.1fA), effective=%uW (%.1fA)\n",
                  static_cast<unsigned>(_detectedRatedPowerW),
                  static_cast<double>(_detectedRatedCurrentA),
                  static_cast<unsigned>(_telem.ratedPowerW),
                  static_cast<double>(_telem.ratedCurrentA));
}

void PmbusDriver::updateEffectiveRatedPowerLocked() {
    if (_fanCfg.ratedPowerOverrideW > 0) {
        _telem.ratedPowerW   = _fanCfg.ratedPowerOverrideW;
        _telem.ratedCurrentA = static_cast<float>(_fanCfg.ratedPowerOverrideW) / 12.0f;
    } else {
        _telem.ratedPowerW   = _detectedRatedPowerW;
        _telem.ratedCurrentA = (_detectedRatedCurrentA > 0.0f)
                                   ? _detectedRatedCurrentA
                                   : (static_cast<float>(_detectedRatedPowerW) / 12.0f);
    }
}

void PmbusDriver::pollStatusLocked() {
    uint16_t sw = 0;
    if (!readWordLocked(CMD_STATUS_WORD, sw)) {
        return;
    }
    _telem.faultWord = sw;

    // Mask out bit 0 (NONE_OF_THE_ABOVE summary) and normal standby OFF/PG# bits when PSU is off
    // or during the 2s power-on/off capacitor ramp blanking window.
    const bool inTransitionBlank =
        _hasPowerTransition && (millis() - _powerTransitionMs) < POWER_TRANSITION_BLANK_MS;
    uint16_t mask = static_cast<uint16_t>(~0x0001u);
    if (!_telem.powerOn || inTransitionBlank) {
        mask = static_cast<uint16_t>(mask & ~SW_STANDBY_MASK);
    }
    _telem.activeFaults = static_cast<uint16_t>(sw & mask);

    if (_telem.activeFaults != 0) {
        uint8_t b = 0;
        if (readByteLocked(CMD_STATUS_VOUT, b))        _telem.statusVout  = b;
        if (readByteLocked(CMD_STATUS_IOUT, b))        _telem.statusIout  = b;
        if (readByteLocked(CMD_STATUS_INPUT, b))       _telem.statusInput = b;
        if (readByteLocked(CMD_STATUS_TEMPERATURE, b)) _telem.statusTemp  = b;
        if (readByteLocked(CMD_STATUS_FANS_1_2, b))    _telem.statusFans  = b;
        if (readByteLocked(CMD_STATUS_CML, b))         _telem.statusCml   = b;
    } else {
        _telem.statusVout = 0;
        _telem.statusIout = 0;
        _telem.statusInput = 0;
        _telem.statusTemp = 0;
        _telem.statusFans = 0;
        _telem.statusCml = 0;
    }

    formatFaultTextLocked();
}

void PmbusDriver::formatFaultTextLocked() {
    _telem.faultText[0] = '\0';
    const uint16_t af = _telem.activeFaults;

    if (_safetyLatched) appendToken(_telem.faultText, sizeof(_telem.faultText), "SAFETY_LATCH");
    if (af & (SW_VOUT_OV_BIT | SW_VOUT_BIT)) appendToken(_telem.faultText, sizeof(_telem.faultText), "VOUT");
    if (af & (SW_IOUT_OC_BIT | SW_IOUT_BIT)) appendToken(_telem.faultText, sizeof(_telem.faultText), "OCP");
    if (af & (SW_VIN_UV_BIT | SW_INPUT_BIT)) appendToken(_telem.faultText, sizeof(_telem.faultText), "VIN");
    if ((af & SW_TEMP_BIT) || _telem.alertOverTemp) {
        appendToken(_telem.faultText, sizeof(_telem.faultText), "OVERTEMP");
    }
    if (af & SW_FANS_BIT)    appendToken(_telem.faultText, sizeof(_telem.faultText), "FAN_FAULT");
    if (_telem.alertFanStall) appendToken(_telem.faultText, sizeof(_telem.faultText), "FAN_STALL");
    if (af & SW_CML_BIT)     appendToken(_telem.faultText, sizeof(_telem.faultText), "CML");
    if (af & SW_OFF_BIT)     appendToken(_telem.faultText, sizeof(_telem.faultText), "OFF");
    if (af & SW_PG_NEG_BIT)  appendToken(_telem.faultText, sizeof(_telem.faultText), "PG_LOW");
    if (af & SW_BUSY_BIT)    appendToken(_telem.faultText, sizeof(_telem.faultText), "BUSY");
    if (af & SW_UNKNOWN_BIT) appendToken(_telem.faultText, sizeof(_telem.faultText), "UNKNOWN");
    if (af & (SW_OTHER_BIT | SW_MFR_BIT)) appendToken(_telem.faultText, sizeof(_telem.faultText), "MFR");

    if (_telem.faultText[0] == '\0') {
        copyStr(_telem.faultText, sizeof(_telem.faultText), "OK");
    }
}

// ============================================================================
// Pure PMBus Data Conversions
// ============================================================================

float PmbusDriver::linear11ToFloat(uint16_t raw) {
    int16_t exponent = static_cast<int16_t>((raw >> 11) & 0x1Fu);
    if (exponent > 15) {
        exponent -= 32;  // 5-bit two's complement [-16, +15]
    }
    int16_t mantissa = static_cast<int16_t>(raw & 0x07FFu);
    if (mantissa > 1023) {
        mantissa -= 2048;  // 11-bit two's complement [-1024, +1023]
    }
    return std::ldexp(static_cast<float>(mantissa), exponent);
}

uint16_t PmbusDriver::floatToLinear11(float value) {
    if (!std::isfinite(value) || value == 0.0f) {
        return 0;
    }

    // Prefer exponent = 0 for exact integers in [0, 1023] (e.g. FAN_COMMAND_1 duty %):
    // many Dell PSUs reject negative-exponent encodings of integer fan commands with STATUS_CML.
    const float rounded = std::round(value);
    if (value >= 0.0f && value <= 1023.0f && std::fabs(value - rounded) < 1e-4f) {
        return static_cast<uint16_t>(static_cast<long>(rounded) & 0x07FF);
    }

    // Choose smallest 5-bit signed exponent [-16, 15] whose scaled mantissa fits in [-1024, 1023]
    int exponent = -16;
    while (exponent < 15) {
        const float scaled = std::ldexp(value, -exponent);
        if (scaled >= -1024.0f && scaled <= 1023.0f) {
            break;
        }
        ++exponent;
    }

    long mantissa = std::lround(std::ldexp(value, -exponent));
    if (mantissa < -1024L) mantissa = -1024L;
    if (mantissa > 1023L)  mantissa = 1023L;

    const uint16_t expBits = static_cast<uint16_t>(exponent & 0x1F) << 11;
    const uint16_t manBits = static_cast<uint16_t>(mantissa & 0x07FF);
    return static_cast<uint16_t>(expBits | manBits);
}

float PmbusDriver::linear16ToFloat(uint16_t rawVout, int8_t voutExp) {
    return std::ldexp(static_cast<float>(rawVout), voutExp);
}

float PmbusDriver::dellDecodeVout(uint16_t rawVout, int8_t voutExp) {
    return linear16ToFloat(rawVout, voutExp);
}

}  // namespace mynova
