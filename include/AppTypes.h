#pragma once

#include <cstdint>
#include <cstring>
#include <ctime>

#ifndef MYNOVA_FW_VERSION
#define MYNOVA_FW_VERSION "2.0.0"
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

struct DisplayConfig {
    uint8_t  brightness     = 65;     // 0..100% (factory default 65% for OLED longevity)
    uint16_t dimSec         = 30;     // Inactivity seconds before DIM (0 = disable dim)
    uint16_t offOnSec       = 180;    // Inactivity seconds before SLEEP when PSU ON (0 = never)
    uint16_t offStbSec      = 20;     // Inactivity seconds before SLEEP when PSU OFF (0 = never)
    bool     screensaver    = true;   // Low-pixel-ratio moving readout before SLEEP
    bool     wakeOnLoad     = true;   // Wake display on significant load step
    float    loadDeltaW     = 15.0f;  // Load change threshold in Watts
    bool     nightMode      = false;  // Ultra-dim + quick sleep during night window
    uint8_t  nightStartHour = 23;     // 0..23
    uint8_t  nightEndHour   = 7;      // 0..23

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
               nightEndHour == o.nightEndHour;
    }
    bool operator!=(const DisplayConfig& o) const { return !(*this == o); }
};

struct WifiConfig {
    bool     staEnabled     = false;
    char     staSsid[33]    = "";
    char     staPass[65]    = "";
    bool     useStaticIp    = false;  // false = DHCP, true = staticIp/gateway/subnet/dns
    char     staticIp[16]   = "";
    char     gateway[16]    = "";
    char     subnet[16]     = "";
    char     dns[16]        = "";
    int8_t   txPowerDbm     = 19;     // 8..20 dBm (19 -> ~19.5 dBm)
    bool     apEnabled      = true;   // Active on fresh boot / fallback
    char     apSsid[33]     = "MYNOVA";
    char     apPass[65]     = "MyNova123";
    uint16_t apAutoOffSec   = 300;    // Auto-disable AP after STA connected (0 = keep on)
    char     hostname[33]   = "mynova";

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
               std::strcmp(hostname, o.hostname) == 0;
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

struct AppConfig {
    DisplayConfig display;
    WifiConfig    wifi;
    NtpConfig     ntp;
    MqttConfig    mqtt;
    AuthConfig    auth;
    bool          acAutoOn     = false;
    uint8_t       fanTargetPct = 0;   // 0 = PSU auto, 1..100 = target %

    bool operator==(const AppConfig& o) const {
        return display == o.display &&
               wifi == o.wifi &&
               ntp == o.ntp &&
               mqtt == o.mqtt &&
               auth == o.auth &&
               acAutoOn == o.acAutoOn &&
               fanTargetPct == o.fanTargetPct;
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
// Scheduler Task Structures
// ============================================================================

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
    bool         started     = false;     // Runtime-only (not persisted): tracks ONCE PERIOD start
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
};

struct WifiStatus {
    bool   staEnabled   = false;
    bool   staConnected = false;
    bool   apActive     = false;
    int8_t rssi         = 0;
    char   ip[16]       = "0.0.0.0";
    char   apIp[16]     = "10.0.10.1";
    char   ssid[33]     = "";
    char   apSsid[33]   = "";
    char   mac[18]      = "";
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
    FAULT_CLEAR,      // Clear PMBus latched faults
    ENERGY_RESET,     // Reset kWh counters
    COUNTDOWN_SET,    // arg3: seconds (0 = cancel)
    ALARM_TRIGGER,    // arg1: 0=OFF, 1=ON
    SAFETY_ALERT,     // arg1: bitmask (1=overtemp, 2=fanstall, 4=pmbus_fault)
    WIFI_AP_RECOVERY, // Force-enable SoftAP rescue portal
    REBOOT,
    FACTORY_RESET
};

struct AppEvent {
    AppEventType type = AppEventType::NONE;
    int32_t      arg1 = 0;
    float        arg2 = 0.0f;
    uint32_t     arg3 = 0;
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
