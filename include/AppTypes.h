#pragma once

#include <cstdint>
#include <cstring>
#include <ctime>

#ifndef MYNOVA_FW_VERSION
#define MYNOVA_FW_VERSION "2.2.2"
#endif

#ifndef MYNOVA_FLASH_MB
#define MYNOVA_FLASH_MB 8
#endif

namespace mynova {

// Safe fixed-buffer string copy helper (always NUL-terminated)
inline void copyStr(char* dst, size_t dstSize, const char* src) {
    if (!dst || dstSize == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = std::strlen(src);
    if (len >= dstSize) len = dstSize - 1;
    std::memcpy(dst, src, len);
    dst[len] = '\0';
}

// Thread-safe UTC-to-local calendar conversion using fixed minute offset.
// Avoids runtime setenv("TZ") / tzset() races with concurrent localtime_r().
inline bool getLocalTm(time_t utcSec, int16_t tzOffsetMin, struct tm* outTm) {
    if (!outTm) return false;
    const time_t localSec = utcSec + static_cast<time_t>(tzOffsetMin) * 60;
    return gmtime_r(&localSec, outTm) != nullptr;
}

// ============================================================================
// Configuration Structures (POD / fixed-buffer for lock-safe snapshot copies)
// ============================================================================

enum class DisplayLang : uint8_t {
    ZH = 0,  // Simplified Chinese (default)
    EN = 1   // English
};

struct DisplayConfig {
    uint8_t     brightness     = 65;               // 0..100% (factory default 65% for OLED longevity)
    uint16_t    dimSec         = 30;               // Inactivity seconds before DIM (0 = disable dim)
    uint16_t    offOnSec       = 180;              // Inactivity seconds before SLEEP when PSU ON (0 = never)
    uint16_t    offStbSec      = 20;               // Inactivity seconds before SLEEP when PSU OFF (0 = never)
    bool        screensaver    = true;             // Low-pixel-ratio moving readout before SLEEP
    bool        wakeOnLoad     = true;             // Wake display on significant load step
    float       loadDeltaW     = 15.0f;            // Load change threshold in Watts
    bool        nightMode      = false;            // Ultra-dim + quick sleep during night window
    uint8_t     nightStartHour = 23;               // 0..23
    uint8_t     nightEndHour   = 7;                // 0..23
    DisplayLang lang           = DisplayLang::ZH;  // OLED UI language (ZH / EN)

    bool operator==(const DisplayConfig& o) const {
        return brightness == o.brightness &&
               dimSec == o.dimSec &&
               offOnSec == o.offOnSec &&
               offStbSec == o.offStbSec &&
               screensaver == o.screensaver &&
               wakeOnLoad == o.wakeOnLoad &&
               loadDeltaW == o.loadDeltaW &&
               nightMode == o.nightMode &&
               nightStartHour == o.nightStartHour &&
               nightEndHour == o.nightEndHour &&
               lang == o.lang;
    }
    bool operator!=(const DisplayConfig& o) const { return !(*this == o); }
};

struct WifiConfig {
    bool     staEnabled       = false;
    char     staSsid[33]      = "";
    char     staPass[65]      = "";
    bool     useStaticIp      = false;  // false = DHCP, true = staticIp/gateway/subnet/dns
    char     staticIp[16]     = "";
    char     gateway[16]      = "";
    char     subnet[16]       = "";
    char     dns[16]          = "";
    int8_t   txPowerDbm       = 19;     // 8..20 dBm (19 -> ~19.5 dBm)
    bool     apEnabled        = true;   // Active on fresh boot / fallback
    char     apSsid[33]       = "MYNOVA";
    char     apPass[65]       = "MyNova123";
    uint16_t apAutoOffSec     = 300;    // Auto-disable AP after STA connected (0 = keep on)
    char     hostname[33]     = "mynova";

    // v2.1 Mesh WiFi roaming & BSSID lock
    bool     roamEnabled      = true;   // Auto Mesh RSSI roaming
    int8_t   roamThresholdDbm = -75;    // -90..-50 dBm trigger threshold
    uint8_t  roamHysteresisDb = 8;      // 3..25 dB minimum gain to roam
    uint16_t roamCooldownSec  = 180;    // 30..3600 s cooldown between roams
    bool     bssidLock        = false;  // Pin STA to lockedBssid
    char     lockedBssid[18]  = "";     // "AA:BB:CC:DD:EE:FF"

    bool operator==(const WifiConfig& o) const {
        return staEnabled == o.staEnabled &&
               std::strcmp(staSsid, o.staSsid) == 0 &&
               std::strcmp(staPass, o.staPass) == 0 &&
               useStaticIp == o.useStaticIp &&
               std::strcmp(staticIp, o.staticIp) == 0 &&
               std::strcmp(gateway, o.gateway) == 0 &&
               std::strcmp(subnet, o.subnet) == 0 &&
               std::strcmp(dns, o.dns) == 0 &&
               txPowerDbm == o.txPowerDbm &&
               apEnabled == o.apEnabled &&
               std::strcmp(apSsid, o.apSsid) == 0 &&
               std::strcmp(apPass, o.apPass) == 0 &&
               apAutoOffSec == o.apAutoOffSec &&
               std::strcmp(hostname, o.hostname) == 0 &&
               roamEnabled == o.roamEnabled &&
               roamThresholdDbm == o.roamThresholdDbm &&
               roamHysteresisDb == o.roamHysteresisDb &&
               roamCooldownSec == o.roamCooldownSec &&
               bssidLock == o.bssidLock &&
               std::strcmp(lockedBssid, o.lockedBssid) == 0;
    }
    bool operator!=(const WifiConfig& o) const { return !(*this == o); }
};

struct NtpConfig {
    bool    enabled     = true;
    char    server[64]  = "pool.ntp.org";
    int16_t tzOffsetMin = 480;        // Minutes from UTC (480 = UTC+8)

    bool operator==(const NtpConfig& o) const {
        return enabled == o.enabled &&
               std::strcmp(server, o.server) == 0 &&
               tzOffsetMin == o.tzOffsetMin;
    }
    bool operator!=(const NtpConfig& o) const { return !(*this == o); }
};

struct MqttConfig {
    bool     enabled            = false;
    char     host[64]           = "";
    uint16_t port               = 1883;
    char     user[33]           = "";
    char     pass[65]           = "";
    char     topicPrefix[33]    = "mynova";
    bool     haDiscovery        = true;
    char     haDiscoveryPrefix[33] = "homeassistant";
    uint16_t publishIntervalSec = 5;  // 1..300 s

    bool operator==(const MqttConfig& o) const {
        return enabled == o.enabled &&
               std::strcmp(host, o.host) == 0 &&
               port == o.port &&
               std::strcmp(user, o.user) == 0 &&
               std::strcmp(pass, o.pass) == 0 &&
               std::strcmp(topicPrefix, o.topicPrefix) == 0 &&
               haDiscovery == o.haDiscovery &&
               std::strcmp(haDiscoveryPrefix, o.haDiscoveryPrefix) == 0 &&
               publishIntervalSec == o.publishIntervalSec;
    }
    bool operator!=(const MqttConfig& o) const { return !(*this == o); }
};

struct AuthConfig {
    bool enabled  = false;
    char user[33] = "admin";
    char pass[65] = "mynova";

    bool operator==(const AuthConfig& o) const {
        return enabled == o.enabled &&
               std::strcmp(user, o.user) == 0 &&
               std::strcmp(pass, o.pass) == 0;
    }
    bool operator!=(const AuthConfig& o) const { return !(*this == o); }
};

// v2.1 Software Safety Protection configuration
struct SafetyConfig {
    bool    enabled        = true;
    float   ocpA           = 0.0f;   // 0 = disabled, else 1.0..200.0 A
    float   oppW           = 0.0f;   // 0 = disabled, else 10.0..3000.0 W
    float   otpC           = 75.0f;  // 0 = disabled, else 40.0..110.0 C
    float   uvpVinV        = 0.0f;   // 0 = disabled, else 80.0..220.0 V
    bool    fanStallCutoff = true;   // Cut power if fan stalls >= 5s while wout >= 50W
    uint8_t blankingSec    = 4;      // 1..15 s power-on inrush blanking (OCP/OPP only)
    bool    latchEnabled   = true;   // Require manual unlatch before power-on after safety trip

    bool operator==(const SafetyConfig& o) const {
        return enabled == o.enabled &&
               ocpA == o.ocpA &&
               oppW == o.oppW &&
               otpC == o.otpC &&
               uvpVinV == o.uvpVinV &&
               fanStallCutoff == o.fanStallCutoff &&
               blankingSec == o.blankingSec &&
               latchEnabled == o.latchEnabled;
    }
    bool operator!=(const SafetyConfig& o) const { return !(*this == o); }
};

// v2.1 Arm-then-Cutoff automatic idle shutdown configuration
struct ArmCutoffConfig {
    bool     enabled = false;
    float    armW    = 40.0f;  // 5..2000 W (load must reach armW to arm)
    float    cutoffW = 15.0f;  // 1..1000 W, strictly < armW
    uint16_t holdMin = 5;      // 1..1440 min hold below cutoffW before power-off

    bool operator==(const ArmCutoffConfig& o) const {
        return enabled == o.enabled &&
               armW == o.armW &&
               cutoffW == o.cutoffW &&
               holdMin == o.holdMin;
    }
    bool operator!=(const ArmCutoffConfig& o) const { return !(*this == o); }
};

// v2.1 Fan Control (Keep-Alive & 3-Point Thermal Curve) + Rated Power Override
enum class FanMode : uint8_t {
    AUTO   = 0,
    MANUAL = 1,
    CURVE  = 2
};

inline const char* fanModeToStr(FanMode m) {
    switch (m) {
        case FanMode::AUTO:   return "AUTO";
        case FanMode::MANUAL: return "MANUAL";
        case FanMode::CURVE:  return "CURVE";
        default:              return "AUTO";
    }
}

struct FanControlConfig {
    FanMode  mode                = FanMode::AUTO;
    uint8_t  manualPct           = 0;             // 0..100% (synced with AppConfig::fanTargetPct)
    uint8_t  keepAliveSec        = 4;             // 0 = off, 2..30 s periodic FAN_COMMAND_1 rewrite
    uint8_t  curveT[3]           = {35, 50, 65};  // °C, strictly ascending
    uint8_t  curveP[3]           = {30, 60, 90};  // %, 0..100
    uint16_t ratedPowerOverrideW = 0;             // 0 = auto-detect from PSU

    bool operator==(const FanControlConfig& o) const {
        return mode == o.mode &&
               manualPct == o.manualPct &&
               keepAliveSec == o.keepAliveSec &&
               curveT[0] == o.curveT[0] &&
               curveT[1] == o.curveT[1] &&
               curveT[2] == o.curveT[2] &&
               curveP[0] == o.curveP[0] &&
               curveP[1] == o.curveP[1] &&
               curveP[2] == o.curveP[2] &&
               ratedPowerOverrideW == o.ratedPowerOverrideW;
    }
    bool operator!=(const FanControlConfig& o) const { return !(*this == o); }
};

struct AppConfig {
    DisplayConfig    display;
    WifiConfig       wifi;
    NtpConfig        ntp;
    MqttConfig       mqtt;
    AuthConfig       auth;
    bool             acAutoOn         = false;
    uint8_t          fanTargetPct     = 0;      // 0 = PSU auto, 1..100 = target % (synced with fan.manualPct)

    // v2.1 extensions
    SafetyConfig     safety;
    ArmCutoffConfig  armCutoff;
    FanControlConfig fan;
    float            electricityPrice = 0.60f;  // Currency per kWh for cost estimation

    bool operator==(const AppConfig& o) const {
        return display == o.display &&
               wifi == o.wifi &&
               ntp == o.ntp &&
               mqtt == o.mqtt &&
               auth == o.auth &&
               acAutoOn == o.acAutoOn &&
               fanTargetPct == o.fanTargetPct &&
               safety == o.safety &&
               armCutoff == o.armCutoff &&
               fan == o.fan &&
               electricityPrice == o.electricityPrice;
    }
    bool operator!=(const AppConfig& o) const { return !(*this == o); }
};

// ============================================================================
// Telemetry & Runtime Status Structures
// ============================================================================

struct EnergyStats {
    double kwhIn  = 0.0;
    double kwhOut = 0.0;
};

struct PsuTelemetry {
    bool     online        = false;
    bool     powerOn       = false;
    float    vin           = 0.0f;
    float    iin           = 0.0f;
    float    win           = 0.0f;
    float    vout          = 0.0f;
    float    iout          = 0.0f;
    float    wout          = 0.0f;
    float    eff           = 0.0f;     // Conversion efficiency 0..100%
    double   kwhIn         = 0.0;
    double   kwhOut        = 0.0;
    float    temp[3]       = {0.0f, 0.0f, 0.0f};
    float    fanRpm        = 0.0f;
    float    fanPct        = 0.0f;     // Readback of FAN_COMMAND_1 (or commanded %)
    uint16_t faultWord     = 0;        // Raw PMBus STATUS_WORD (0x79)
    uint16_t activeFaults  = 0;        // Masked active faults (excludes standby OFF/PG#)
    uint8_t  statusVout    = 0;
    uint8_t  statusIout    = 0;
    uint8_t  statusInput   = 0;
    uint8_t  statusTemp    = 0;
    uint8_t  statusFans    = 0;
    uint8_t  statusCml     = 0;
    bool     alertOverTemp = false;
    bool     alertFanStall = false;
    char     faultText[96] = "OK";
    uint32_t runSec        = 0;        // Current power-on session duration in seconds
    uint32_t lastUpdateMs  = 0;

    // v2.1 Rated Power, Session Stats, Safety Latch & Effective Fan %
    uint16_t ratedPowerW          = 0;
    float    ratedCurrentA        = 0.0f;
    float    sessionWh            = 0.0f;
    float    sessionAh            = 0.0f;
    float    peakW                = 0.0f;
    float    peakA                = 0.0f;
    float    maxTempC             = 0.0f;
    bool     safetyLatched        = false;
    char     safetyTripReason[48] = "";
    uint8_t  appliedFanPct        = 0;

    // Static MFR metadata (read once when PSU comes online)
    bool     mfrValid        = false;
    char     mfrId[32]       = "";
    char     mfrModel[32]    = "";
    char     mfrRevision[24] = "";
    char     mfrLocation[32] = "";
    char     mfrDate[24]     = "";
    char     mfrSerial[32]   = "";
};

// ============================================================================
// Scheduler & Arm-then-Cutoff Structures
// ============================================================================

enum class ArmState : uint8_t {
    OFF      = 0,
    IDLE     = 1,
    ARMED    = 2,
    COUNTING = 3
};

inline const char* armStateToStr(ArmState s) {
    switch (s) {
        case ArmState::OFF:      return "OFF";
        case ArmState::IDLE:     return "IDLE";
        case ArmState::ARMED:    return "ARMED";
        case ArmState::COUNTING: return "COUNTING";
        default:                 return "OFF";
    }
}

enum class RepeatType : uint8_t {
    ONCE   = 0,
    DAILY  = 1,
    WEEKLY = 2
};

enum class TimeTaskType : uint8_t {
    PERIOD    = 0,  // Start -> ON, End -> OFF
    TIMER_ON  = 1,  // Turn ON at startHour:startMinute
    TIMER_OFF = 2   // Turn OFF at endHour:endMinute
};

enum class CondSource : uint8_t {
    SRC_INPUT  = 0,
    SRC_OUTPUT = 1
};

enum class CondMetric : uint8_t {
    CURRENT = 0,
    POWER   = 1
};

enum class CompareOp : uint8_t {
    GREATER_THAN = 0,
    LESS_THAN    = 1
};

// Weekday bitmask matching tm_wday (bit 0 = Sunday .. bit 6 = Saturday)
constexpr uint8_t WDAY_SUN = 0x01;
constexpr uint8_t WDAY_MON = 0x02;
constexpr uint8_t WDAY_TUE = 0x04;
constexpr uint8_t WDAY_WED = 0x08;
constexpr uint8_t WDAY_THU = 0x10;
constexpr uint8_t WDAY_FRI = 0x20;
constexpr uint8_t WDAY_SAT = 0x40;
constexpr uint8_t WDAY_ALL = 0x7F;

struct PeriodTask {
    uint32_t     id          = 0;
    TimeTaskType type        = TimeTaskType::PERIOD;
    uint8_t      startHour   = 0;
    uint8_t      startMinute = 0;
    uint8_t      endHour     = 0;
    uint8_t      endMinute   = 0;
    RepeatType   repeatType  = RepeatType::DAILY;
    uint8_t      weekDays    = WDAY_ALL;  // Bitmask (bit 0 = Sun .. bit 6 = Sat)
    bool         enabled     = true;
    bool         started     = false;     // Persisted in tasks_bin_v2 for ONCE PERIOD reboot safety
};

struct CondTask {
    uint32_t   id            = 0;
    CondSource source        = CondSource::SRC_OUTPUT;
    CondMetric metric        = CondMetric::POWER;
    CompareOp  compare       = CompareOp::LESS_THAN;
    float      threshold     = 10.0f;
    uint16_t   durationMin   = 5;
    bool       enabled       = true;
    uint32_t   activeSinceMs = 0;  // Runtime-only (not persisted)
};

// ============================================================================
// Black-Box Event Log Structures (v2.1)
// ============================================================================

enum class EventType : uint8_t {
    BOOT           = 0,
    POWER_ON       = 1,
    POWER_OFF      = 2,
    SAFETY_TRIP    = 3,
    SAFETY_UNLATCH = 4,
    FAULT          = 5,
    MESH_ROAM      = 6,
    OTA            = 7
};

inline const char* eventTypeToStr(EventType t) {
    switch (t) {
        case EventType::BOOT:           return "BOOT";
        case EventType::POWER_ON:       return "POWER_ON";
        case EventType::POWER_OFF:      return "POWER_OFF";
        case EventType::SAFETY_TRIP:    return "SAFETY_TRIP";
        case EventType::SAFETY_UNLATCH: return "SAFETY_UNLATCH";
        case EventType::FAULT:          return "FAULT";
        case EventType::MESH_ROAM:      return "MESH_ROAM";
        case EventType::OTA:            return "OTA";
        default:                        return "UNKNOWN";
    }
}

enum class EventSource : uint8_t {
    UNKNOWN    = 0,
    BUTTON     = 1,
    WEB        = 2,
    HA         = 3,
    SCHEDULE   = 4,
    COUNTDOWN  = 5,
    ARM_CUTOFF = 6,
    AC_AUTO    = 7,
    BOOT       = 8,
    SOFT_OCP   = 9,
    SOFT_OPP   = 10,
    SOFT_OTP   = 11,
    SOFT_UVP   = 12,
    FAN_STALL  = 13,
    MESH       = 14,
    OTA        = 15,
    PMBUS      = 16
};

inline const char* eventSourceToStr(EventSource s) {
    switch (s) {
        case EventSource::BUTTON:     return "Button";
        case EventSource::WEB:        return "Web";
        case EventSource::HA:         return "HA";
        case EventSource::SCHEDULE:   return "Schedule";
        case EventSource::COUNTDOWN:  return "Countdown";
        case EventSource::ARM_CUTOFF: return "ArmCutoff";
        case EventSource::AC_AUTO:    return "ACAuto";
        case EventSource::BOOT:       return "Boot";
        case EventSource::SOFT_OCP:   return "SoftOCP";
        case EventSource::SOFT_OPP:   return "SoftOPP";
        case EventSource::SOFT_OTP:   return "SoftOTP";
        case EventSource::SOFT_UVP:   return "SoftUVP";
        case EventSource::FAN_STALL:  return "FanStall";
        case EventSource::MESH:       return "Mesh";
        case EventSource::OTA:        return "OTA";
        case EventSource::PMBUS:      return "PMBus";
        default:                      return "System";
    }
}

struct EventLogEntry {
    uint32_t seq        = 0;
    uint32_t uptimeSec  = 0;
    int64_t  epochSec   = 0;   // 0 if SNTP unsynced
    uint8_t  type       = 0;   // EventType
    char     source[16] = "";  // Button / Web / HA / Schedule / Countdown / ArmCutoff / SoftOCP / ...
    char     detail[48] = "";
};

// ============================================================================
// Display, Network, MQTT, Button & App Events
// ============================================================================

enum class DisplayState : uint8_t {
    ACTIVE      = 0,
    DIM         = 1,
    SCREENSAVER = 2,
    SLEEP       = 3
};

inline const char* displayStateToStr(DisplayState s) {
    switch (s) {
        case DisplayState::ACTIVE:      return "ACTIVE";
        case DisplayState::DIM:         return "DIM";
        case DisplayState::SCREENSAVER: return "SCREENSAVER";
        case DisplayState::SLEEP:       return "SLEEP";
        default:                        return "UNKNOWN";
    }
}

struct DisplayStatus {
    DisplayState state      = DisplayState::ACTIVE;
    bool         screenOn   = true;
    uint8_t      brightness = 65;
    uint8_t      activePage = 0;
    DisplayLang  lang       = DisplayLang::ZH;
};

struct WifiStatus {
    bool    staEnabled   = false;
    bool    staConnected = false;
    bool    apActive     = false;
    int8_t  rssi         = 0;
    char    ip[16]       = "0.0.0.0";
    char    apIp[16]     = "10.0.10.1";
    char    ssid[33]     = "";
    char    apSsid[33]   = "";
    char    hostname[33] = "";
    char    mac[18]      = "";

    // v2.1 Mesh WiFi telemetry
    char    bssid[18]    = "";
    uint8_t channel      = 0;
};

struct MqttStatus {
    bool     enabled      = false;
    bool     connected    = false;
    uint32_t publishCount = 0;
};

enum class ButtonId : uint8_t {
    LEFT  = 0,
    RIGHT = 1,
    BOTH  = 2
};

enum class ButtonAction : uint8_t {
    SINGLE_CLICK = 0,
    DOUBLE_CLICK = 1,
    LONG_PRESS   = 2,
    DUAL_HOLD_5S = 3
};

struct ButtonEvent {
    ButtonId     id          = ButtonId::LEFT;
    ButtonAction action      = ButtonAction::SINGLE_CLICK;
    uint32_t     timestampMs = 0;
};

enum class AppEventType : uint8_t {
    NONE = 0,
    BUTTON,
    POWER_SET,        // arg1: 0=OFF, 1=ON
    FAN_SET,          // arg1: pct 0..100
    DISPLAY_SET,      // arg1: screenOn (-1=unchanged, 0=off, 1=on), arg3: brightness (0..100, >100=unchanged)
    DISPLAY_WAKE,     // Wake OLED (e.g. load step / remote wake)
    CONFIG_CHANGED,   // Reload/apply updated AppConfig across subsystems
    TASKS_CHANGED,    // Persist tasks to NVS
    FAULT_CLEAR,      // Clear PMBus latched faults (also unlatches software safety)
    ENERGY_RESET,     // Reset kWh counters
    COUNTDOWN_SET,    // arg3: seconds (0 = cancel)
    ALARM_TRIGGER,    // arg1: 0=OFF, 1=ON (from Scheduler / Countdown / ArmCutoff)
    SAFETY_ALERT,     // arg1: bitmask (1=overtemp, 2=fanstall, 4=pmbus_fault)
    WIFI_AP_RECOVERY, // Force-enable SoftAP rescue portal
    REBOOT,
    FACTORY_RESET,
    // v2.1 events
    SAFETY_TRIP,      // Software safety protection tripped (power already cut in PmbusTask)
    SAFETY_UNLATCH,   // Clear software safety latch + PMBus faults
    ARM_CUTOFF_SET,   // arg1: 0=disable, 1=enable Arm-then-Cutoff
    OTA_STATE,        // arg1: 0=idle/finished, 1=active (pauses Mesh roaming + logs OTA)
    // v2.2 events
    BOOT_RESCUE       // Switch boot partition to immutable factory Rescue firmware and reboot
};

struct AppEvent {
    AppEventType type   = AppEventType::NONE;
    int32_t      arg1   = 0;
    float        arg2   = 0.0f;
    uint32_t     arg3   = 0;
    EventSource  source = EventSource::UNKNOWN;
};

inline const char* resetReasonToStr(int reason) {
    switch (reason) {
        case 1:  return "POWERON";
        case 2:  return "EXT";
        case 3:  return "SW";
        case 4:  return "PANIC";
        case 5:  return "INT_WDT";
        case 6:  return "TASK_WDT";
        case 7:  return "WDT";
        case 8:  return "DEEPSLEEP";
        case 9:  return "BROWNOUT";
        case 10: return "SDIO";
        case 11: return "USB";
        case 12: return "JTAG";
        case 13: return "EFUSE";
        case 14: return "PWR_GLITCH";
        case 15: return "CPU_LOCKUP";
        default: return "UNKNOWN";
    }
}

}  // namespace mynova
