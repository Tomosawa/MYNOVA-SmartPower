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
    // Verified Dell PSU turn-on sequence: assert PS_KILL_L first, wait 20ms, then PS_ON_L.
    digitalWrite(_pskillPin, HIGH);
    vTaskDelay(pdMS_TO_TICKS(20));
    digitalWrite(_psonPin, HIGH);
    _powerTransitionMs  = millis();
    _hasPowerTransition = true;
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

bool PmbusDriver::setFanSpeedPct(uint8_t pct) {
    LockGuard lock(_mutex);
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
            _fanConfigRead   = false;
            _voutModeRead    = false;
            _voutExp         = -9;
            _temp3Probed     = false;
            _temp3Supported  = true;
            _fanCmdProbed    = false;
            _fanCmdSupported = true;
            _telem.mfrValid  = false;
        }
        copyStr(_telem.faultText, sizeof(_telem.faultText), "PSU OFFLINE");
        return false;
    }

    _offlineStreak = 0;
    _telem.online = true;

    // One-time MFR, VOUT_MODE, & FAN_CONFIG_1_2 read when PSU first comes online
    if (!_telem.mfrValid) {
        readMfrInfoLocked();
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

    // Main 12V rail state (Vout >= 1.0V indicates main rail energized)
    _telem.powerOn = (_telem.vout >= 1.0f);

    if (_telem.powerOn != _prevPowerOn) {
        _powerTransitionMs  = nowMs;
        _hasPowerTransition = true;
    }

    // Session runtime in seconds (fixes legacy ms-as-seconds bug)
    if (_telem.powerOn) {
        if (!_prevPowerOn) {
            _powerOnStartMs = nowMs;
            _telem.runSec = 0;
        } else {
            _telem.runSec = (nowMs - _powerOnStartMs) / 1000UL;
        }
    } else {
        _telem.runSec = 0;
    }
    _prevPowerOn = _telem.powerOn;

    // Conversion efficiency (%)
    if (_telem.powerOn && _telem.win > 5.0f && _telem.wout >= 0.0f) {
        float eff = (_telem.wout / _telem.win) * 100.0f;
        _telem.eff = std::min(100.0f, std::max(0.0f, eff));
    } else {
        _telem.eff = 0.0f;
    }

    // Accurate software kWh integration from win / wout (PMBus EIN/EOUT are 6-byte blocks)
    const uint32_t dtMs = nowMs - _lastIntegrateMs;
    _lastIntegrateMs = nowMs;
    if (dtMs > 0 && dtMs < 10000UL) {
        const double dtHours = static_cast<double>(dtMs) / 3600000.0;
        if (_telem.win > 0.0f && _telem.win < 5000.0f) {
            _telem.kwhIn += (static_cast<double>(_telem.win) * dtHours) / 1000.0;
        }
        if (_telem.wout > 0.0f && _telem.wout < 5000.0f) {
            _telem.kwhOut += (static_cast<double>(_telem.wout) * dtHours) / 1000.0;
        }
    }

    // Safety alert checks: over-temperature & fan stall
    const float maxTemp = std::max({_telem.temp[0], _telem.temp[1], _telem.temp[2]});
    _telem.alertOverTemp = (maxTemp >= OVERTEMP_ALERT_C);

    if (_telem.powerOn && _telem.wout >= FAN_STALL_MIN_WOUT && _telem.fanRpm < FAN_STALL_MIN_RPM) {
        if (_fanStallStreak < FAN_STALL_POLL_COUNT) {
            ++_fanStallStreak;
        }
    } else {
        _fanStallStreak = 0;
    }
    _telem.alertFanStall = (_fanStallStreak >= FAN_STALL_POLL_COUNT);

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
