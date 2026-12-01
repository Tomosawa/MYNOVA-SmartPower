#include "DisplayUI.h"

#include <Arduino.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "ConfigStore.h"
#include "PinConfig.h"

namespace mynova {

namespace {

// Display physical & safe orbiting canvas bounds (128x64 OLED, 1px orbit margin)
constexpr int16_t DISP_W        = 128;
constexpr int16_t DISP_H        = 64;
constexpr int16_t STATUS_BAR_H  = 11;
constexpr uint8_t NUM_PAGES     = 5;
constexpr uint8_t SPARK_SAMPLES = 60;

// Timing constants
constexpr uint32_t FRAME_ANIM_MS       = 16UL;     // ~60 FPS during transitions
constexpr uint32_t FRAME_FAN_MS        = 80UL;     // ~12.5 FPS for smooth fan glyph on Page 2
constexpr uint32_t FRAME_IDLE_MS       = 500UL;    // 2 Hz max dirty redraw when idle
constexpr uint32_t FRAME_HEARTBEAT_MS  = 1000UL;   // 1 Hz periodic refresh while awake
constexpr uint32_t ORBIT_INTERVAL_MS   = 60000UL;  // 1-pixel burn-in orbiting every 60s
constexpr uint32_t SS_MOVE_INTERVAL_MS = 15000UL;  // Screensaver reposition every 15s
constexpr uint32_t HIST_SAMPLE_MS      = 1000UL;   // 1 Hz power sparkline sampling
constexpr uint32_t CONFIRM_TIMEOUT_MS  = 3000UL;   // 2-step confirmation window
constexpr uint32_t ALERT_DURATION_MS   = 6000UL;   // Safety alert overlay duration
constexpr uint16_t NIGHT_OFF_SEC       = 15U;      // Fast sleep timeout in Night Mode
constexpr uint16_t NIGHT_DIM_SEC       = 6U;       // Fast dim timeout in Night Mode

// 9-point 1-pixel orbiting pattern keeping all draws inside [0..127, 0..63]
constexpr int8_t ORBIT_DX[9] = {0, 1, 1, 0, -1, -1, -1, 0, 1};
constexpr int8_t ORBIT_DY[9] = {0, 0, 1, 1, 1, 0, -1, -1, -1};

// Auto-Off timeout presets cycled in Settings Menu (0 = Never)
constexpr uint16_t AUTO_OFF_PRESETS[] = {30U, 60U, 180U, 300U, 0U};
constexpr size_t   AUTO_OFF_COUNT     = sizeof(AUTO_OFF_PRESETS) / sizeof(AUTO_OFF_PRESETS[0]);

enum MenuItem : uint8_t {
    MENU_POWER = 0,
    MENU_UNLATCH_SAFETY,
    MENU_FAN_SPEED,
    MENU_BRIGHTNESS,
    MENU_AUTO_OFF,
    MENU_AC_AUTO_ON,
    MENU_WIFI_STA,
    MENU_AP_HOTSPOT,
    MENU_LANGUAGE,
    MENU_CLEAR_FAULTS,
    MENU_SLEEP_NOW,
    MENU_REBOOT,
    MENU_BOOT_RESCUE,
    MENU_COUNT
};

constexpr uint8_t MENU_VISIBLE_ROWS = 3;
constexpr int16_t MENU_ROW_H        = 16;
constexpr int16_t MENU_BOX_H        = 15;
constexpr int16_t MENU_TOP_Y        = 14;

// RAII wrapper for FreeRTOS recursive mutex
class RecursiveLock {
public:
    explicit RecursiveLock(SemaphoreHandle_t mtx) : _mtx(mtx) {
        if (_mtx) {
            xSemaphoreTakeRecursive(_mtx, portMAX_DELAY);
        }
    }
    ~RecursiveLock() {
        if (_mtx) {
            xSemaphoreGiveRecursive(_mtx);
        }
    }
    RecursiveLock(const RecursiveLock&) = delete;
    RecursiveLock& operator=(const RecursiveLock&) = delete;

private:
    SemaphoreHandle_t _mtx;
};

inline float clampf(float v, float lo, float hi) {
    if (!std::isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline int16_t clampi16(int16_t v, int16_t lo, int16_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// Frame-rate-independent exponential smoothing (Astra/WouoUI feel)
inline bool easeTo(float& cur, float target, float speed, float dt, float eps = 0.05f) {
    if (!std::isfinite(target)) return false;
    if (!std::isfinite(cur)) {
        cur = target;
        return true;
    }
    if (!std::isfinite(dt) || dt <= 0.0f) return false;
    const float diff = target - cur;
    if (std::fabs(diff) <= eps) {
        if (cur != target) {
            cur = target;
            return true;
        }
        return false;
    }
    const float alpha = 1.0f - std::exp(-speed * dt);
    cur += diff * alpha;
    if (!std::isfinite(cur) || std::fabs(target - cur) <= eps) {
        cur = target;
    }
    return true;
}

// Blended perceptual contrast curve (0..100% -> 1..255) for OLED longevity & smooth stepping
uint8_t brightnessToContrast(uint8_t pct) {
    if (pct == 0) return 1;
    if (pct >= 100) return 255;
    const float norm   = static_cast<float>(pct) / 100.0f;
    const float curved = 0.5f * (norm + norm * norm);
    const int   val    = static_cast<int>(std::lround(1.0f + curved * 254.0f));
    return static_cast<uint8_t>(val < 1 ? 1 : (val > 255 ? 255 : val));
}

bool isNightModeActive(const DisplayConfig& cfg, bool timeSynced, int16_t tzOffsetMin) {
    if (!cfg.nightMode || !timeSynced) {
        return false;
    }
    const time_t now = std::time(nullptr);
    if (now < 1672531200L) {  // Sanity floor: 2023-01-01
        return false;
    }
    struct tm tmBuf {};
    if (!getLocalTm(now, tzOffsetMin, &tmBuf)) {
        return false;
    }
    const uint8_t hour  = static_cast<uint8_t>(tmBuf.tm_hour % 24);
    const uint8_t start = static_cast<uint8_t>(cfg.nightStartHour % 24);
    const uint8_t end   = static_cast<uint8_t>(cfg.nightEndHour % 24);
    if (start == end) {
        return false;
    }
    if (start < end) {
        return (hour >= start && hour < end);
    }
    // Midnight wrap (e.g., 23:00 -> 07:00)
    return (hour >= start || hour < end);
}

float choosePowerScale(float watts) {
    static constexpr float TIERS[] = {50.0f, 100.0f, 250.0f, 500.0f, 750.0f, 1100.0f, 1500.0f, 2000.0f, 2400.0f};
    for (float t : TIERS) {
        if (watts <= t * 0.92f) {
            return t;
        }
    }
    return 2400.0f;
}

void formatCompactWatts(float w, char* out, size_t outSize) {
    if (w < 0.0f) w = 0.0f;
    if (w >= 999.5f) {
        std::snprintf(out, outSize, "%.0f", w);
    } else if (w >= 99.95f) {
        std::snprintf(out, outSize, "%.0f", w);
    } else {
        std::snprintf(out, outSize, "%.1f", w);
    }
}

void formatCountdownBadge(uint32_t sec, char* out, size_t outSize) {
    if (sec >= 3600UL) {
        const unsigned hrs = static_cast<unsigned>((sec + 1800UL) / 3600UL);
        std::snprintf(out, outSize, "T-%uh", hrs);
    } else if (sec >= 60UL) {
        const unsigned mins = static_cast<unsigned>((sec + 30UL) / 60UL);
        std::snprintf(out, outSize, "T-%um", mins);
    } else {
        std::snprintf(out, outSize, "T-%us", static_cast<unsigned>(sec));
    }
}

void formatArmCountdownBadge(uint32_t sec, char* out, size_t outSize) {
    if (sec >= 3600UL) {
        const unsigned hrs = static_cast<unsigned>((sec + 1800UL) / 3600UL);
        std::snprintf(out, outSize, "A-%uh", hrs);
    } else if (sec >= 60UL) {
        const unsigned mins = static_cast<unsigned>((sec + 30UL) / 60UL);
        std::snprintf(out, outSize, "A-%um", mins);
    } else {
        std::snprintf(out, outSize, "A-%us", static_cast<unsigned>(sec));
    }
}

void formatRuntime(uint32_t sec, char* out, size_t outSize) {
    const unsigned hrs  = static_cast<unsigned>(sec / 3600UL);
    const unsigned mins = static_cast<unsigned>((sec % 3600UL) / 60UL);
    const unsigned secs = static_cast<unsigned>(sec % 60UL);
    if (hrs > 0) {
        std::snprintf(out, outSize, "%u:%02u:%02u", hrs, mins, secs);
    } else {
        std::snprintf(out, outSize, "%02u:%02u", mins, secs);
    }
}

// Deferred callback invocation outside the DisplayUI mutex to prevent deadlocks
struct DeferredAction {
    enum class Type : uint8_t {
        NONE = 0,
        POWER,
        FAN_SPEED,
        BRIGHTNESS,
        AUTO_OFF,
        AC_AUTO_ON,
        STA_TOGGLE,
        AP_TOGGLE,
        LANGUAGE,
        FAULT_CLEAR,
        SAFETY_UNLATCH,
        REBOOT,
        BOOT_RESCUE
    };
    Type        type    = Type::NONE;
    bool        bVal    = false;
    uint8_t     u8Val   = 0;
    uint16_t    u16Val  = 0;
    DisplayLang langVal = DisplayLang::ZH;
};

bool hasNonAsciiUtf8(const char* s) {
    if (!s) return false;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        if (static_cast<uint8_t>(s[i]) >= 0x80u) return true;
    }
    return false;
}

void popUtf8Char(char* buf, size_t& len) {
    if (len == 0) return;
    while (len > 0 && (static_cast<uint8_t>(buf[len - 1]) & 0xC0u) == 0x80u) {
        --len;
    }
    if (len > 0) --len;
    buf[len] = '\0';
}

template <typename U8g2T>
void truncateUtf8ToWidth(U8g2T& u8g2, char* buf, size_t bufSize, int16_t maxW, bool addEllipsis) {
    if (!buf || bufSize == 0 || maxW <= 0) return;
    if (static_cast<int16_t>(u8g2.getUTF8Width(buf)) <= maxW) return;

    size_t len = std::strlen(buf);
    while (len > 0 && static_cast<int16_t>(u8g2.getUTF8Width(buf)) > maxW) {
        popUtf8Char(buf, len);
    }
    if (addEllipsis && bufSize >= 4) {
        while (len > 0) {
            if (len + 2 < bufSize) {
                buf[len]     = '.';
                buf[len + 1] = '.';
                buf[len + 2] = '\0';
                if (static_cast<int16_t>(u8g2.getUTF8Width(buf)) <= maxW) {
                    return;
                }
                buf[len] = '\0';
            }
            popUtf8Char(buf, len);
        }
    }
}

}  // namespace

struct DisplayUI::Impl {
    U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2{U8G2_R0, U8X8_PIN_NONE, PIN_OLED_SCL, PIN_OLED_SDA};
    SemaphoreHandle_t mutex = nullptr;

    DisplayConfig cfg;
    DisplayStatus status;
    bool          initialized  = false;
    bool          acAutoOn     = false;
    bool          staEnabled   = false;
    uint8_t       fanTargetPct = 0;
    int16_t       tzOffsetMin  = 480;

    // v2.1 Safety latch & Arm-then-Cutoff UI state
    bool     safetyLatched        = false;
    char     safetyTripReason[48] = "";
    ArmState armState             = ArmState::OFF;
    uint32_t armCutoffRemainSec   = 0;

    // Power FSM & anti-burn-in state
    uint32_t lastActivityMs   = 0;
    uint32_t lastTickMs       = 0;
    uint32_t lastDrawMs       = 0;
    uint32_t lastOrbitMs      = 0;
    uint32_t lastSsMoveMs     = 0;
    uint8_t  orbitIdx         = 0;
    int16_t  ssX              = 16;
    int16_t  ssY              = 34;
    uint32_t ssRngState       = 0x5A3C91D7UL;
    bool     nightActive      = false;
    bool     ultraDimApplied  = false;
    float    curContrast      = 140.0f;
    uint8_t  hwContrast       = 140;
    bool     dirty            = true;
    bool     urgentRedraw     = false;

    // Smooth animation state (Astra / WouoUI)
    float   pagePos           = 0.0f;  // Smooth horizontal page position
    float   pageTarget        = 0.0f;  // Target page position (supports circular 3->4->0)
    bool    menuOpen          = false;
    uint8_t menuIdx           = 0;
    uint8_t menuTopIdx        = 0;
    float   menuSlide         = 0.0f;  // 0.0 = closed, 1.0 = fully open
    float   menuScrollY       = 0.0f;  // Smoothed scroll pixel offset
    float   menuCursorY       = 0.0f;  // Smoothed highlight box Y (relative to MENU_TOP_Y)
    float   menuCursorW       = 72.0f; // Smoothed highlight box width

    // Confirmation state for safe 3-step PSU power, reboot & rescue boot
    uint8_t  powerConfirmStep     = 0;
    bool     powerConfirmTargetOn = false;
    uint32_t powerConfirmUntilMs  = 0;
    uint32_t rebootConfirmUntilMs = 0;
    uint32_t rescueConfirmUntilMs = 0;

    // Smooth numeric & load bar telemetry easing
    bool  telemSmoothInit = false;
    float dispVout        = 0.0f;
    float dispIout        = 0.0f;
    float dispWout        = 0.0f;
    float dispLoadRatio   = 0.0f;
    float fanAngleRad     = 0.0f;  // Strictly time-based rotation

    // Rolling 60-sample power sparkline ring buffer
    float    sparkBuf[SPARK_SAMPLES] = {};
    uint8_t  sparkHead               = 0;
    uint8_t  sparkCount              = 0;
    uint32_t lastSparkMs             = 0;
    float    peakWout                = 0.0f;

    // Cached snapshot fingerprint for dirty-driven idle redraws
    uint32_t lastTelemMs      = 0;
    bool     lastOnline       = false;
    bool     lastPowerOn      = false;
    uint16_t lastFaultMask    = 0;
    uint16_t lastRatedPowerW  = 0;
    uint8_t  lastAppliedFanPct = 0;
    uint32_t lastCountdown    = 0;
    ArmState lastArmState     = ArmState::OFF;
    uint32_t lastArmRemain    = 0;
    bool     lastStaConn      = false;
    bool     lastApActive     = false;
    int8_t   lastRssi         = 0;
    uint8_t  lastChannel      = 0;
    char     lastBssid[18]    = "";
    bool     lastMqttConn     = false;

    // Toast & Alert overlays (sized generously for 3-byte UTF-8 Chinese strings)
    char     toastMsg[64]     = "";
    uint32_t toastUntilMs     = 0;
    float    toastY           = 66.0f;

    char     alertTitle[48]   = "";
    char     alertDetail[64]  = "";
    uint32_t alertUntilMs     = 0;
    float    alertY           = -38.0f;

    bool isZh() const { return cfg.lang != DisplayLang::EN; }

    Impl() {
        mutex = xSemaphoreCreateRecursiveMutex();
    }

    ~Impl() {
        if (mutex) {
            vSemaphoreDelete(mutex);
            mutex = nullptr;
        }
    }

    // ------------------------------------------------------------------------
    // Hardware SSD1306 Command Helpers (MUST ONLY run while mutex held)
    // ------------------------------------------------------------------------
    void applyUltraDimLocked(bool enable, bool force = false) {
        if (!initialized || !status.screenOn || status.state == DisplayState::SLEEP) {
            return;
        }
        if (!force && ultraDimApplied == enable) {
            return;
        }
        if (enable) {
            // SSD1306 ultra-dim: short pre-charge (0x11) + lowest VCOMH deselect (0x00)
            u8g2.sendF("caca", 0xD9, 0x11, 0xDB, 0x00);
        } else {
            // Restore SSD1306 nominal pre-charge (0xF1) + VCOMH deselect (0x40)
            u8g2.sendF("caca", 0xD9, 0xF1, 0xDB, 0x40);
        }
        ultraDimApplied = enable;
    }

    void applyHardwareContrastLocked(uint8_t contrast, bool force = false) {
        if (!initialized || !status.screenOn || status.state == DisplayState::SLEEP) {
            return;
        }
        if (force || hwContrast != contrast) {
            u8g2.setContrast(contrast);
            hwContrast = contrast;
        }
    }

    void enterSleepLocked() {
        if (status.state == DisplayState::SLEEP && !status.screenOn) {
            return;
        }
        status.state    = DisplayState::SLEEP;
        status.screenOn = false;
        menuOpen        = false;
        menuSlide       = 0.0f;
        toastUntilMs    = 0;
        toastY          = 66.0f;
        alertUntilMs    = 0;
        alertY          = -38.0f;
        powerConfirmStep     = 0;
        powerConfirmUntilMs  = 0;
        rebootConfirmUntilMs = 0;
        rescueConfirmUntilMs = 0;

        if (initialized) {
            // SSD1306 0xAE Display OFF: disables charge pump (<10uA), halts all I2C thereafter
            u8g2.setPowerSave(1);
        }
    }

    void wakeLocked(uint32_t nowMs) {
        const bool wasSleeping = (!status.screenOn || status.state == DisplayState::SLEEP);
        lastActivityMs         = nowMs;
        status.state           = DisplayState::ACTIVE;
        status.screenOn        = true;
        dirty                  = true;
        urgentRedraw           = true;

        if (!initialized) {
            return;
        }
        if (wasSleeping) {
            u8g2.setPowerSave(0);
            const bool wantUltra = nightActive || (status.brightness <= 5);
            applyUltraDimLocked(wantUltra, true);
            const uint8_t target = wantUltra && nightActive ? 1 : brightnessToContrast(status.brightness);
            curContrast          = static_cast<float>(target);
            applyHardwareContrastLocked(target, true);
        } else {
            const bool wantUltra = nightActive || (status.brightness <= 5);
            applyUltraDimLocked(wantUltra, false);
        }
    }

    void openMenuLocked(const PsuTelemetry& telem) {
        powerConfirmStep     = 0;
        powerConfirmUntilMs  = 0;
        rebootConfirmUntilMs = 0;
        rescueConfirmUntilMs = 0;
        if (safetyLatched || telem.safetyLatched) {
            menuIdx    = MENU_UNLATCH_SAFETY;
            menuTopIdx = 0;
        }
        menuOpen     = true;
        dirty        = true;
        urgentRedraw = true;
    }

    void showToastLocked(const char* msg, uint16_t durationMs, uint32_t nowMs) {
        copyStr(toastMsg, sizeof(toastMsg), msg ? msg : "");
        const uint32_t dur = static_cast<uint32_t>(durationMs < 400U ? 400U : (durationMs > 10000U ? 10000U : durationMs));
        toastUntilMs       = nowMs + dur;
        dirty              = true;
    }

    // Immediate blocking banner draw for pre-reboot / factory-reset toasts
    // (main.cpp calls vTaskDelay + ESP.restart right after showToast without returning to loop())
    void flushImmediateNoticeLocked(const char* msg) {
        if (!initialized || !status.screenOn || status.state == DisplayState::SLEEP || !msg) {
            return;
        }
        u8g2.clearBuffer();
        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);
        u8g2.drawRFrame(4, 18, 120, 28, 3);
        const bool useZh = isZh() || hasNonAsciiUtf8(msg);
        u8g2.setFont(useZh ? u8g2_font_wqy12_t_gb2312 : u8g2_font_6x10_tf);
        char buf[64];
        copyStr(buf, sizeof(buf), msg);
        truncateUtf8ToWidth(u8g2, buf, sizeof(buf), 112, true);
        const int16_t w = static_cast<int16_t>(u8g2.getUTF8Width(buf));
        const int16_t x = clampi16(static_cast<int16_t>((DISP_W - w) / 2), 8, 110);
        u8g2.drawUTF8(x, useZh ? 36 : 35, buf);
        u8g2.sendBuffer();
    }

    void pickNextScreensaverPosLocked(const char* text) {
        // Simple deterministic xorshift32 PRNG for clean anti-burn-in movement
        uint32_t x = ssRngState;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        ssRngState = x;

        u8g2.setFont(u8g2_font_7x13B_tr);
        const int16_t textW = static_cast<int16_t>(u8g2.getStrWidth(text));
        const int16_t maxX  = clampi16(static_cast<int16_t>(DISP_W - textW - 4), 4, 96);
        const int16_t minY  = 16;
        const int16_t maxY  = 58;

        int16_t nextX = static_cast<int16_t>(4 + (x % static_cast<uint32_t>(maxX - 3)));
        int16_t nextY = static_cast<int16_t>(minY + ((x >> 16) % static_cast<uint32_t>(maxY - minY + 1)));

        // Ensure noticeable relocation to avoid lingering on the same rows
        if (std::abs(nextY - ssY) < 10) {
            nextY = (ssY > 36) ? static_cast<int16_t>(minY + 4) : static_cast<int16_t>(maxY - 4);
        }
        ssX = clampi16(nextX, 2, maxX);
        ssY = clampi16(nextY, minY, maxY);
    }

    // ------------------------------------------------------------------------
    // FSM Transition & Contrast Ramping
    // ------------------------------------------------------------------------
    bool updatePowerFsmLocked(uint32_t nowMs, float dt, bool powerOn, bool timeSynced) {
        nightActive = isNightModeActive(cfg, timeSynced, tzOffsetMin);

        if (status.state == DisplayState::SLEEP || !status.screenOn) {
            return false;
        }

        const uint32_t idleSec = (nowMs - lastActivityMs) / 1000UL;

        uint32_t effOffSec = powerOn ? static_cast<uint32_t>(cfg.offOnSec) : static_cast<uint32_t>(cfg.offStbSec);
        uint32_t effDimSec = static_cast<uint32_t>(cfg.dimSec);

        if (nightActive) {
            // Night mode forces ultra-dim + fast 15s sleep
            effOffSec = (effOffSec == 0 || effOffSec > NIGHT_OFF_SEC) ? NIGHT_OFF_SEC : effOffSec;
            effDimSec = (effDimSec == 0 || effDimSec > NIGHT_DIM_SEC) ? NIGHT_DIM_SEC : effDimSec;
        }

        // 1. Check SLEEP transition
        if (effOffSec > 0 && idleSec >= effOffSec) {
            enterSleepLocked();
            return false;
        }

        // 2. Determine target awake state (ACTIVE -> DIM -> SCREENSAVER)
        DisplayState nextState = DisplayState::ACTIVE;
        const bool   ssAllowed = cfg.screensaver && powerOn && !menuOpen;

        uint32_t ssStartSec = 0;
        if (ssAllowed) {
            if (effDimSec > 0) {
                uint32_t dimHold = 15UL;
                if (effOffSec > effDimSec) {
                    const uint32_t span = effOffSec - effDimSec;
                    dimHold             = std::min<uint32_t>(15UL, std::max<uint32_t>(5UL, span / 3UL));
                }
                ssStartSec = effDimSec + dimHold;
                if (effOffSec > 0 && ssStartSec >= effOffSec) {
                    ssStartSec = 0;  // Not enough gap before sleep; stay in DIM until SLEEP
                }
            } else {
                // Dim disabled, screensaver still available when PSU ON
                ssStartSec = (effOffSec == 0 || effOffSec > 35UL) ? 30UL : 0UL;
            }
        }

        if (ssStartSec > 0 && idleSec >= ssStartSec) {
            nextState = DisplayState::SCREENSAVER;
        } else if (effDimSec > 0 && idleSec >= effDimSec) {
            nextState = DisplayState::DIM;
        } else {
            nextState = DisplayState::ACTIVE;
        }

        if (nextState != status.state) {
            status.state = nextState;
            dirty        = true;
            if (nextState == DisplayState::SCREENSAVER) {
                lastSsMoveMs = nowMs;
                pickNextScreensaverPosLocked("12.0V 45W");
            }
        }

        // 3. Apply SSD1306 ultra-dim register regime & smooth contrast easing
        const uint8_t activeContrast = nightActive ? 1U : brightnessToContrast(status.brightness);
        float         targetContrast = static_cast<float>(activeContrast);
        bool          wantUltraDim   = nightActive || (status.brightness <= 5);

        if (status.state == DisplayState::DIM) {
            targetContrast = nightActive ? 1.0f : std::max(1.0f, std::min(14.0f, activeContrast * 0.12f));
            wantUltraDim   = true;
        } else if (status.state == DisplayState::SCREENSAVER) {
            targetContrast = nightActive ? 1.0f : 8.0f;
            wantUltraDim   = true;
        }

        const bool contrastMoving = easeTo(curContrast, targetContrast, 4.5f, dt, 0.5f);
        const uint8_t nextHw      = static_cast<uint8_t>(clampf(std::round(curContrast), 1.0f, 255.0f));

        applyUltraDimLocked(wantUltraDim, false);
        applyHardwareContrastLocked(nextHw, false);

        return contrastMoving;
    }

    // ------------------------------------------------------------------------
    // Drawing Primitives (Anti-Burn-In: Crisp 1px Outlines, Zero Solid Slabs)
    // ------------------------------------------------------------------------
    void drawDottedHLine(int16_t x0, int16_t x1, int16_t y) {
        if (y < 0 || y >= DISP_H) return;
        const int16_t start = clampi16(x0, 0, DISP_W - 1);
        const int16_t end   = clampi16(x1, 0, DISP_W - 1);
        for (int16_t x = start; x <= end; x += 2) {
            u8g2.drawPixel(x, y);
        }
    }

    // Liang-Barsky clipped line helper: u8g2_DrawLine uses unsigned coordinates
    // without clipping, so off-screen slide coordinates MUST be clipped first.
    void drawClippedLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1) {
        float t0 = 0.0f;
        float t1 = 1.0f;
        const float dx = static_cast<float>(x1 - x0);
        const float dy = static_cast<float>(y1 - y0);

        const float p[4] = {-dx, dx, -dy, dy};
        const float q[4] = {
            static_cast<float>(x0),
            static_cast<float>((DISP_W - 1) - x0),
            static_cast<float>(y0),
            static_cast<float>((DISP_H - 1) - y0),
        };

        for (int i = 0; i < 4; ++i) {
            if (p[i] == 0.0f) {
                if (q[i] < 0.0f) return;
            } else {
                const float r = q[i] / p[i];
                if (p[i] < 0.0f) {
                    if (r > t1) return;
                    if (r > t0) t0 = r;
                } else {
                    if (r < t0) return;
                    if (r < t1) t1 = r;
                }
            }
        }

        const int16_t cx0 = clampi16(static_cast<int16_t>(std::lround(static_cast<float>(x0) + t0 * dx)), 0, DISP_W - 1);
        const int16_t cy0 = clampi16(static_cast<int16_t>(std::lround(static_cast<float>(y0) + t0 * dy)), 0, DISP_H - 1);
        const int16_t cx1 = clampi16(static_cast<int16_t>(std::lround(static_cast<float>(x0) + t1 * dx)), 0, DISP_W - 1);
        const int16_t cy1 = clampi16(static_cast<int16_t>(std::lround(static_cast<float>(y0) + t1 * dy)), 0, DISP_H - 1);
        u8g2.drawLine(cx0, cy0, cx1, cy1);
    }

    void drawHaHouseIcon(int16_t x, int16_t y) {
        // 7x7 minimal outline house icon (Home Assistant / MQTT connected)
        u8g2.drawLine(x + 3, y, x, y + 3);
        u8g2.drawLine(x + 3, y, x + 6, y + 3);
        u8g2.drawVLine(x + 1, y + 3, 4);
        u8g2.drawVLine(x + 5, y + 3, 4);
        u8g2.drawHLine(x + 1, y + 6, 5);
        u8g2.drawPixel(x + 3, y + 5);
    }

    void drawWifiIcon(int16_t x, int16_t y, const WifiStatus& wifi) {
        if (wifi.staConnected) {
            uint8_t bars = 0;
            if (wifi.rssi >= -55)      bars = 4;
            else if (wifi.rssi >= -67) bars = 3;
            else if (wifi.rssi >= -78) bars = 2;
            else if (wifi.rssi >= -92) bars = 1;

            for (uint8_t i = 0; i < 4; ++i) {
                const int16_t bx = static_cast<int16_t>(x + i * 3);
                const int16_t bh = static_cast<int16_t>(2 + i * 2);
                const int16_t by = static_cast<int16_t>(y + 8 - bh);
                if (i < bars) {
                    u8g2.drawBox(bx, by, 2, bh);
                } else {
                    u8g2.drawPixel(bx, y + 7);
                }
            }
        } else if (wifi.apActive) {
            u8g2.drawRFrame(x - 2, y, 14, 9, 1);
            u8g2.setFont(u8g2_font_5x7_tf);
            u8g2.drawStr(x, y + 7, "AP");
        } else {
            // Minimal disconnected WiFi 'x' glyph
            u8g2.drawLine(x + 3, y + 2, x + 8, y + 7);
            u8g2.drawLine(x + 8, y + 2, x + 3, y + 7);
        }
    }

    void drawStatusBar(int16_t ox,
                       int16_t oy,
                       uint32_t nowMs,
                       const PsuTelemetry& telem,
                       const WifiStatus& wifi,
                       const MqttStatus& mqtt,
                       uint32_t countdownSec) {
        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);
        u8g2.setFont(u8g2_font_5x7_tf);

        // Left: Countdown / Arm-Cutoff / Power state pill (1px outline)
        const bool hasFault = (telem.activeFaults != 0 || telem.alertOverTemp || telem.alertFanStall);
        char leftBadge[16];
        if (countdownSec > 0) {
            formatCountdownBadge(countdownSec, leftBadge, sizeof(leftBadge));
        } else if (armState == ArmState::COUNTING) {
            formatArmCountdownBadge(armCutoffRemainSec, leftBadge, sizeof(leftBadge));
        } else if (armState == ArmState::ARMED && telem.online && telem.powerOn && !safetyLatched && !hasFault) {
            copyStr(leftBadge, sizeof(leftBadge), "ARM");
        } else if (!telem.online) {
            copyStr(leftBadge, sizeof(leftBadge), "N/C");
        } else if (telem.powerOn) {
            copyStr(leftBadge, sizeof(leftBadge), "ON");
        } else {
            copyStr(leftBadge, sizeof(leftBadge), "STB");
        }

        const int16_t badgeW = static_cast<int16_t>(u8g2.getStrWidth(leftBadge) + 6);
        u8g2.drawRFrame(2 + ox, 1 + oy, badgeW, 9, 2);
        u8g2.drawStr(5 + ox, 8 + oy, leftBadge);

        if (nightActive) {
            u8g2.drawStr(4 + badgeW + ox, 8 + oy, "N");
        }

        // Center: Blinking LOCK (safety latch) / FAULT outline, or 4 compact page indicator dots
        if (safetyLatched) {
            const bool blinkOn = ((nowMs / 500UL) & 1UL) == 0;
            if (blinkOn) {
                const int16_t lw = static_cast<int16_t>(u8g2.getStrWidth("LOCK"));
                const int16_t fw = static_cast<int16_t>(lw + 6);
                const int16_t fx = static_cast<int16_t>((DISP_W - fw) / 2 + ox);
                u8g2.drawRFrame(fx, 1 + oy, fw, 9, 2);
                u8g2.drawStr(fx + 3, 8 + oy, "LOCK");
            }
        } else if (hasFault) {
            const bool blinkOn = ((nowMs / 500UL) & 1UL) == 0;
            if (blinkOn) {
                u8g2.drawRFrame(48 + ox, 1 + oy, 31, 9, 2);
                u8g2.drawStr(51 + ox, 8 + oy, "FAULT");
            }
        } else {
            const int16_t startX = 49 + ox;
            const int16_t dotY   = 5 + oy;
            for (uint8_t i = 0; i < NUM_PAGES; ++i) {
                const int16_t px = static_cast<int16_t>(startX + i * 7);
                if (i == status.activePage) {
                    u8g2.drawRBox(px - 2, dotY - 1, 5, 3, 1);
                } else {
                    u8g2.drawBox(px, dotY, 2, 2);
                }
            }
        }

        // Right: MQTT/HA house icon + WiFi RSSI / AP badge
        if (mqtt.connected) {
            drawHaHouseIcon(100 + ox, 2 + oy);
        }
        drawWifiIcon(113 + ox, 1 + oy, wifi);

        // Subtle dotted separator
        drawDottedHLine(2 + ox, 125 + ox, STATUS_BAR_H + oy);
    }

    // ------------------------------------------------------------------------
    // Page 0: Main Output Dashboard
    // ------------------------------------------------------------------------
    void drawPageMain(int16_t baseX, int16_t oy, const PsuTelemetry& telem, uint32_t countdownSec) {
        if (baseX <= -DISP_W || baseX >= DISP_W) return;

        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);

        const bool zh = isZh();

        if (!telem.online) {
            if (zh) {
                u8g2.setFont(u8g2_font_wqy12_t_gb2312);
                const char*   t1 = "电源未连接";
                const int16_t w1 = static_cast<int16_t>(u8g2.getUTF8Width(t1));
                u8g2.drawRFrame(baseX + (DISP_W - w1) / 2 - 6, 17 + oy, w1 + 12, 18, 3);
                u8g2.drawUTF8(baseX + (DISP_W - w1) / 2, 30 + oy, t1);

                const char*   t2 = "请检查电源/PMBus";
                const int16_t w2 = static_cast<int16_t>(u8g2.getUTF8Width(t2));
                u8g2.drawUTF8(baseX + (DISP_W - w2) / 2, 47 + oy, t2);

                const char*   t3 = "长按SET菜单 >切页";
                const int16_t w3 = static_cast<int16_t>(u8g2.getUTF8Width(t3));
                u8g2.drawUTF8(baseX + (DISP_W - w3) / 2, 60 + oy, t3);
            } else {
                u8g2.setFont(u8g2_font_7x13B_tr);
                const char*   t1 = "PSU OFFLINE";
                const int16_t w1 = static_cast<int16_t>(u8g2.getStrWidth(t1));
                u8g2.drawRFrame(baseX + (DISP_W - w1) / 2 - 6, 20 + oy, w1 + 12, 18, 3);
                u8g2.drawStr(baseX + (DISP_W - w1) / 2, 34 + oy, t1);

                u8g2.setFont(u8g2_font_5x7_tf);
                const char*   t2 = "Check PMBus I2C (0x58)";
                const int16_t w2 = static_cast<int16_t>(u8g2.getStrWidth(t2));
                u8g2.drawStr(baseX + (DISP_W - w2) / 2, 49 + oy, t2);

                const char*   t3 = "Hold SET: Menu  >: Next";
                const int16_t w3 = static_cast<int16_t>(u8g2.getStrWidth(t3));
                u8g2.drawStr(baseX + (DISP_W - w3) / 2, 60 + oy, t3);
            }
            return;
        }

        if (!telem.powerOn) {
            if (safetyLatched) {
                // Crisp 1px-outlined Safety Latch banner + truncated trip reason
                const int16_t boxX = baseX + 2;
                const int16_t boxY = 14 + oy;
                const int16_t boxW = 124;
                const int16_t boxH = 33;
                u8g2.drawRFrame(boxX, boxY, boxW, boxH, 3);

                if (zh) {
                    u8g2.setFont(u8g2_font_wqy12_t_gb2312);
                    const char*   title = "安全保护锁存";
                    const int16_t tw    = static_cast<int16_t>(u8g2.getUTF8Width(title));
                    u8g2.drawUTF8(baseX + (DISP_W - tw) / 2, 28 + oy, title);
                } else {
                    u8g2.setFont(u8g2_font_6x10_tf);
                    const char*   title = "SAFETY LATCH";
                    const int16_t tw    = static_cast<int16_t>(u8g2.getStrWidth(title));
                    u8g2.drawStr(baseX + (DISP_W - tw) / 2, 27 + oy, title);
                }

                u8g2.setFont(u8g2_font_5x7_tf);
                const char* rawReason = (safetyTripReason[0] != '\0')
                                            ? safetyTripReason
                                            : ((telem.safetyTripReason[0] != '\0')
                                                   ? telem.safetyTripReason
                                                   : "Protection Tripped");
                char reasonBuf[26];
                copyStr(reasonBuf, sizeof(reasonBuf), rawReason);
                size_t rLen = std::strlen(reasonBuf);
                while (rLen > 3 && u8g2.getStrWidth(reasonBuf) > (boxW - 6)) {
                    reasonBuf[--rLen] = '\0';
                }
                const int16_t rw = static_cast<int16_t>(u8g2.getStrWidth(reasonBuf));
                u8g2.drawStr(baseX + (DISP_W - rw) / 2, 41 + oy, reasonBuf);

                if (zh) {
                    u8g2.setFont(u8g2_font_wqy12_t_gb2312);
                    const char*   hint = "长按SET进入解锁";
                    const int16_t hw   = static_cast<int16_t>(u8g2.getUTF8Width(hint));
                    u8g2.drawUTF8(baseX + (DISP_W - hw) / 2, 60 + oy, hint);
                } else {
                    const char*   hint = "Hold SET->Unlatch";
                    const int16_t hw   = static_cast<int16_t>(u8g2.getStrWidth(hint));
                    u8g2.drawStr(baseX + (DISP_W - hw) / 2, 59 + oy, hint);
                }
                return;
            }

            // Ultra-clean anti-burn-in Standby layout
            if (zh) {
                u8g2.setFont(u8g2_font_wqy12_t_gb2312);
                const char*   lbl = "待机 OFF";
                const int16_t lw  = static_cast<int16_t>(u8g2.getUTF8Width(lbl));
                u8g2.drawRFrame(baseX + (DISP_W - lw) / 2 - 8, 15 + oy, lw + 16, 18, 3);
                u8g2.drawUTF8(baseX + (DISP_W - lw) / 2, 28 + oy, lbl);

                char info[48];
                std::snprintf(info, sizeof(info), "输入:%.0fV  温:%.0fC", telem.vin, telem.temp[0]);
                const int16_t iw = static_cast<int16_t>(u8g2.getUTF8Width(info));
                u8g2.drawUTF8(baseX + (DISP_W - iw) / 2, 46 + oy, info);

                char hint[48];
                if (countdownSec > 0) {
                    char cd[16];
                    formatRuntime(countdownSec, cd, sizeof(cd));
                    std::snprintf(hint, sizeof(hint), "定时: %s", cd);
                } else {
                    copyStr(hint, sizeof(hint), "3次SET开机 长按菜单");
                }
                truncateUtf8ToWidth(u8g2, hint, sizeof(hint), 124, false);
                const int16_t hw = static_cast<int16_t>(u8g2.getUTF8Width(hint));
                u8g2.drawUTF8(baseX + (DISP_W - hw) / 2, 60 + oy, hint);
            } else {
                u8g2.setFont(u8g2_font_7x13B_tr);
                const char*   lbl = "OFF";
                const int16_t lw  = static_cast<int16_t>(u8g2.getStrWidth(lbl));
                u8g2.drawRFrame(baseX + (DISP_W - lw) / 2 - 12, 17 + oy, lw + 24, 19, 3);
                u8g2.drawStr(baseX + (DISP_W - lw) / 2, 31 + oy, lbl);

                u8g2.setFont(u8g2_font_6x10_tf);
                char info[32];
                std::snprintf(info, sizeof(info), "Vin:%.0fV  T:%.0fC", telem.vin, telem.temp[0]);
                const int16_t iw = static_cast<int16_t>(u8g2.getStrWidth(info));
                u8g2.drawStr(baseX + (DISP_W - iw) / 2, 48 + oy, info);

                u8g2.setFont(u8g2_font_5x7_tf);
                char hint[32];
                if (countdownSec > 0) {
                    char cd[16];
                    formatRuntime(countdownSec, cd, sizeof(cd));
                    std::snprintf(hint, sizeof(hint), "Timer: %s", cd);
                } else if (telem.ratedPowerW > 0) {
                    std::snprintf(hint, sizeof(hint), "%uW 3xSET:On Hold:Menu", static_cast<unsigned>(telem.ratedPowerW));
                } else {
                    copyStr(hint, sizeof(hint), "3xSET:Power Hold:Menu");
                }
                const int16_t hw = static_cast<int16_t>(u8g2.getStrWidth(hint));
                u8g2.drawStr(baseX + (DISP_W - hw) / 2, 60 + oy, hint);
            }
            return;
        }

        // Active Output: Large V_out (left) & W_out (right)
        char vBuf[16];
        char wBuf[16];
        std::snprintf(vBuf, sizeof(vBuf), "%.2f", dispVout);
        formatCompactWatts(dispWout, wBuf, sizeof(wBuf));

        const int16_t bigY = 33 + oy;
        u8g2.setFont(u8g2_font_fub17_tn);
        const int16_t vNumW = static_cast<int16_t>(u8g2.getStrWidth(vBuf));
        const int16_t wNumW = static_cast<int16_t>(u8g2.getStrWidth(wBuf));

        // Left: Voltage
        u8g2.drawStr(baseX + 2, bigY, vBuf);
        u8g2.setFont(u8g2_font_6x10_tf);
        u8g2.drawStr(baseX + 3 + vNumW, bigY, "V");

        // Right-aligned: Wattage
        const int16_t wUnitX = static_cast<int16_t>(baseX + 125 - 6);
        const int16_t wNumX  = static_cast<int16_t>(wUnitX - wNumW - 1);
        u8g2.setFont(u8g2_font_fub17_tn);
        u8g2.drawStr(wNumX, bigY, wBuf);
        u8g2.setFont(u8g2_font_6x10_tf);
        u8g2.drawStr(wUnitX, bigY, "W");

        // Middle Row: I_out (left) & Efficiency % (right)
        char iBuf[20];
        if (dispIout < 10.0f) {
            std::snprintf(iBuf, sizeof(iBuf), "I:%.2fA", dispIout);
        } else {
            std::snprintf(iBuf, sizeof(iBuf), "I:%.1fA", dispIout);
        }
        char eBuf[20];
        if (telem.eff > 1.0f) {
            std::snprintf(eBuf, sizeof(eBuf), "Eff:%.0f%%", telem.eff);
        } else {
            copyStr(eBuf, sizeof(eBuf), "Eff:--%");
        }
        const int16_t eW = static_cast<int16_t>(u8g2.getStrWidth(eBuf));
        u8g2.drawStr(baseX + 2, 47 + oy, iBuf);
        u8g2.drawStr(baseX + 125 - eW, 47 + oy, eBuf);

        // Bottom thin load progress bar (real ratedPowerW scale + load % when known)
        const bool    hasRated = (telem.ratedPowerW > 0);
        const int16_t barX     = baseX + 2;
        const int16_t barY     = 54 + oy;
        const int16_t barW     = hasRated ? 99 : 123;
        const int16_t barH     = 6;
        u8g2.drawRFrame(barX, barY, barW, barH, 1);

        // Quarter scale ticks along top edge of bar
        for (int16_t q = 1; q <= 3; ++q) {
            u8g2.drawPixel(barX + (barW * q) / 4, barY - 1);
        }

        const int16_t innerMax = barW - 4;
        const int16_t fillW    = clampi16(static_cast<int16_t>(std::lround(dispLoadRatio * innerMax)), 0, innerMax);
        if (fillW > 0) {
            u8g2.drawBox(barX + 2, barY + 2, fillW, 2);
        }

        if (hasRated) {
            const float rawPct = (dispWout / static_cast<float>(telem.ratedPowerW)) * 100.0f;
            const int   loadPct = static_cast<int>(std::lround(clampf(rawPct, 0.0f, 999.0f)));
            char pctBuf[10];
            std::snprintf(pctBuf, sizeof(pctBuf), "%d%%", loadPct);
            u8g2.setFont(u8g2_font_5x7_tf);
            const int16_t pw = static_cast<int16_t>(u8g2.getStrWidth(pctBuf));
            u8g2.drawStr(baseX + 125 - pw, 60 + oy, pctBuf);
        }
    }

    // ------------------------------------------------------------------------
    // Page 1: Live Power Sparkline (60 samples, auto-scaled Y)
    // ------------------------------------------------------------------------
    void drawPageSparkline(int16_t baseX, int16_t oy, const PsuTelemetry& telem) {
        if (baseX <= -DISP_W || baseX >= DISP_W) return;

        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);

        // Compute rolling window peak
        float winPeak = 0.0f;
        for (uint8_t i = 0; i < sparkCount; ++i) {
            if (sparkBuf[i] > winPeak) {
                winPeak = sparkBuf[i];
            }
        }
        const float yMax = std::max(10.0f, std::ceil((winPeak * 1.15f) / 10.0f) * 10.0f);

        // Top row: live W & session peak W (v2.1 telem.peakW with 60s window fallback)
        u8g2.setFont(u8g2_font_6x10_tf);
        char curBuf[24];
        char pkBuf[24];
        const float liveW    = telem.powerOn ? std::max(0.0f, telem.wout) : 0.0f;
        const float sessPeak = (telem.peakW > 0.0f) ? telem.peakW : winPeak;
        if (liveW >= 1000.0f) {
            std::snprintf(curBuf, sizeof(curBuf), "%.0fW", liveW);
        } else {
            std::snprintf(curBuf, sizeof(curBuf), "%.1fW", liveW);
        }
        if (sessPeak > 0.0f && sessPeak < 10.0f) {
            std::snprintf(pkBuf, sizeof(pkBuf), "PK:%.1fW", sessPeak);
        } else {
            std::snprintf(pkBuf, sizeof(pkBuf), "PK:%.0fW", sessPeak);
        }
        const int16_t pkW = static_cast<int16_t>(u8g2.getStrWidth(pkBuf));
        u8g2.drawStr(baseX + 2, 21 + oy, curBuf);
        u8g2.drawStr(baseX + 125 - pkW, 21 + oy, pkBuf);

        // Sparkline axes & plot region
        const int16_t gx = baseX + 3;
        const int16_t gy = 24 + oy;
        const int16_t gw = 121;
        const int16_t gh = 26;
        const int16_t gb = gy + gh;

        u8g2.drawVLine(gx, gy, gh + 1);
        u8g2.drawHLine(gx, gb, gw);
        drawDottedHLine(gx + 2, gx + gw - 1, gy + gh / 2);

        // Y-axis top scale label
        u8g2.setFont(u8g2_font_5x7_tf);
        char scaleBuf[16];
        std::snprintf(scaleBuf, sizeof(scaleBuf), "%.0f", yMax);
        u8g2.drawStr(gx + 2, gy + 6, scaleBuf);

        // Plot 60-sample rolling sparkline (oldest left -> newest right)
        if (sparkCount > 0) {
            const uint8_t oldest = (sparkCount < SPARK_SAMPLES) ? 0 : sparkHead;
            int16_t prevX = 0;
            int16_t prevY = 0;
            for (uint8_t i = 0; i < sparkCount; ++i) {
                const uint8_t idx = static_cast<uint8_t>((oldest + i) % SPARK_SAMPLES);
                const float   v   = clampf(sparkBuf[idx], 0.0f, yMax);
                const int16_t px  = static_cast<int16_t>(gx + 2 + i * 2);
                const int16_t py  = static_cast<int16_t>(gb - 1 - std::lround((v / yMax) * (gh - 2)));
                const int16_t cy  = clampi16(py, gy + 1, gb - 1);
                if (i > 0) {
                    drawClippedLine(prevX, prevY, px, cy);
                } else if (px >= 0 && px < DISP_W) {
                    u8g2.drawPixel(px, cy);
                }
                prevX = px;
                prevY = cy;
            }
            // Small live endpoint dot
            if (prevX >= 1 && prevX < DISP_W - 1) {
                u8g2.drawCircle(prevX, prevY, 1);
            }
        }

        // Bottom row: Session Wh (v2.1) + cumulative kWh
        char sesBuf[24];
        const float sesWh = std::max(0.0f, telem.sessionWh);
        if (sesWh >= 10000.0f) {
            std::snprintf(sesBuf, sizeof(sesBuf), "Ses:%.1fkWh", sesWh / 1000.0f);
        } else if (sesWh >= 1000.0f) {
            std::snprintf(sesBuf, sizeof(sesBuf), "Ses:%.2fkWh", sesWh / 1000.0f);
        } else if (sesWh >= 100.0f) {
            std::snprintf(sesBuf, sizeof(sesBuf), "Ses:%.0fWh", sesWh);
        } else {
            std::snprintf(sesBuf, sizeof(sesBuf), "Ses:%.1fWh", sesWh);
        }
        u8g2.drawStr(baseX + 2, 60 + oy, sesBuf);

        char kwhBuf[24];
        if (telem.kwhOut < 10.0) {
            std::snprintf(kwhBuf, sizeof(kwhBuf), "Tot:%.3fkWh", telem.kwhOut);
        } else if (telem.kwhOut < 100.0) {
            std::snprintf(kwhBuf, sizeof(kwhBuf), "Tot:%.2fkWh", telem.kwhOut);
        } else {
            std::snprintf(kwhBuf, sizeof(kwhBuf), "Tot:%.1fkWh", telem.kwhOut);
        }
        const int16_t kw = static_cast<int16_t>(u8g2.getStrWidth(kwhBuf));
        u8g2.drawStr(baseX + 125 - kw, 60 + oy, kwhBuf);
    }

    // ------------------------------------------------------------------------
    // Page 2: Input & Thermal / Fan (Time-based Fan Glyph)
    // ------------------------------------------------------------------------
    void drawAnimatedFan(int16_t cx, int16_t cy, int16_t radius, float angleRad) {
        if (cx + radius < 0 || cx - radius >= DISP_W) return;

        u8g2.drawCircle(cx, cy, radius);
        if (cx >= 1 && cx < DISP_W - 1) {
            u8g2.drawDisc(cx, cy, 1);
        }

        // 3 evenly spaced blades rotated by time-based angleRad
        constexpr float STEP = 2.0943951f;  // 2*PI / 3
        for (int b = 0; b < 3; ++b) {
            const float a  = angleRad + static_cast<float>(b) * STEP;
            const float a2 = a + 0.38f;
            const int16_t x1 = static_cast<int16_t>(cx + std::lround(std::cos(a) * (radius - 1)));
            const int16_t y1 = static_cast<int16_t>(cy + std::lround(std::sin(a) * (radius - 1)));
            const int16_t x2 = static_cast<int16_t>(cx + std::lround(std::cos(a2) * (radius - 2)));
            const int16_t y2 = static_cast<int16_t>(cy + std::lround(std::sin(a2) * (radius - 2)));
            drawClippedLine(cx, cy, x1, y1);
            drawClippedLine(x1, y1, x2, y2);
        }
    }

    void drawPageThermal(int16_t baseX, int16_t oy, const PsuTelemetry& telem) {
        if (baseX <= -DISP_W || baseX >= DISP_W) return;

        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);

        // AC Input block (top half)
        u8g2.setFont(u8g2_font_5x7_tf);
        u8g2.drawRFrame(baseX + 2, 14 + oy, 14, 9, 1);
        u8g2.drawStr(baseX + 4, 21 + oy, "IN");

        u8g2.setFont(u8g2_font_6x10_tf);
        char inLine1[32];
        std::snprintf(inLine1, sizeof(inLine1), "%.1fV  %.2fA", telem.vin, telem.iin);
        u8g2.drawStr(baseX + 20, 22 + oy, inLine1);

        char inLine2[24];
        std::snprintf(inLine2, sizeof(inLine2), "Pin:%.0fW", telem.win);
        u8g2.drawStr(baseX + 2, 33 + oy, inLine2);

        // Session runtime right-aligned
        char runBuf[16];
        formatRuntime(telem.runSec, runBuf, sizeof(runBuf));
        char runFull[24];
        std::snprintf(runFull, sizeof(runFull), "Up %s", runBuf);
        u8g2.setFont(u8g2_font_5x7_tf);
        const int16_t rw = static_cast<int16_t>(u8g2.getStrWidth(runFull));
        u8g2.drawStr(baseX + 125 - rw, 33 + oy, runFull);

        drawDottedHLine(baseX + 2, baseX + 125, 36 + oy);

        // Thermal 3x sensors (bottom left)
        u8g2.setFont(u8g2_font_6x10_tf);
        char tRow1[32];
        char tRow2[32];
        std::snprintf(tRow1, sizeof(tRow1), "T1:%2.0fC T2:%2.0fC", telem.temp[0], telem.temp[1]);
        const float dispFanPct = (telem.appliedFanPct > 0) ? static_cast<float>(telem.appliedFanPct)
                                                           : ((telem.fanPct > 0.5f) ? telem.fanPct : 0.0f);
        if (dispFanPct > 0.5f) {
            std::snprintf(tRow2, sizeof(tRow2), "T3:%2.0fC  F:%.0f%%", telem.temp[2], dispFanPct);
        } else {
            std::snprintf(tRow2, sizeof(tRow2), "T3:%2.0fC  Auto", telem.temp[2]);
        }
        u8g2.drawStr(baseX + 2, 48 + oy, tRow1);
        u8g2.drawStr(baseX + 2, 60 + oy, tRow2);

        // Animated fan glyph + RPM (bottom right)
        drawAnimatedFan(baseX + 111, 46 + oy, 7, fanAngleRad);

        u8g2.setFont(u8g2_font_5x7_tf);
        char rpmBuf[16];
        if (telem.fanRpm >= 10.0f) {
            std::snprintf(rpmBuf, sizeof(rpmBuf), "%.0f", telem.fanRpm);
        } else {
            copyStr(rpmBuf, sizeof(rpmBuf), "STOP");
        }
        const int16_t rpmW = static_cast<int16_t>(u8g2.getStrWidth(rpmBuf));
        u8g2.drawStr(baseX + 111 - rpmW / 2, 61 + oy, rpmBuf);
    }

    // ------------------------------------------------------------------------
    // Page 3: Network & Home Assistant (Never hardcoded SSID)
    // ------------------------------------------------------------------------
    void drawPageNetwork(int16_t baseX,
                         int16_t oy,
                         const WifiStatus& wifi,
                         const MqttStatus& mqtt,
                         bool timeSynced) {
        if (baseX <= -DISP_W || baseX >= DISP_W) return;

        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);

        const bool hasMeshInfo = wifi.staConnected && (wifi.bssid[0] != '\0');

        // Row 1: Home WiFi SSID (+ RSSI when no separate Mesh line; UTF-8 safe for Chinese SSIDs)
        const bool zh = isZh();
        char row1[48];
        if (wifi.staConnected) {
            std::snprintf(row1, sizeof(row1), "WiFi:%s", wifi.ssid[0] ? wifi.ssid : (zh ? "已连接" : "Connected"));
        } else if (wifi.staEnabled) {
            copyStr(row1, sizeof(row1), zh ? "WiFi:连接中..." : "WiFi:Connecting");
        } else {
            copyStr(row1, sizeof(row1), zh ? "WiFi:未开启" : "WiFi:OFF");
        }
        const bool useUtf8Row1 = zh || hasNonAsciiUtf8(row1);
        u8g2.setFont(useUtf8Row1 ? u8g2_font_wqy12_t_gb2312 : u8g2_font_6x10_tf);
        const int16_t maxRow1W = (wifi.staConnected && !hasMeshInfo) ? 92 : 122;
        truncateUtf8ToWidth(u8g2, row1, sizeof(row1), maxRow1W, true);
        const int16_t row1Y = hasMeshInfo ? static_cast<int16_t>(22 + oy) : static_cast<int16_t>(23 + oy);
        u8g2.drawUTF8(baseX + 2, row1Y, row1);

        if (wifi.staConnected && !hasMeshInfo) {
            u8g2.setFont(u8g2_font_5x7_tf);
            char rssiBuf[16];
            std::snprintf(rssiBuf, sizeof(rssiBuf), "%ddB", static_cast<int>(wifi.rssi));
            const int16_t rw = static_cast<int16_t>(u8g2.getStrWidth(rssiBuf));
            u8g2.drawStr(baseX + 125 - rw, row1Y, rssiBuf);
        }

        // Row 2: Active IP
        u8g2.setFont(u8g2_font_6x10_tf);
        char row2[32];
        if (wifi.staConnected) {
            std::snprintf(row2, sizeof(row2), "IP:%.15s", wifi.ip);
        } else if (wifi.apActive) {
            std::snprintf(row2, sizeof(row2), "AP:%.15s", wifi.apIp);
        } else {
            copyStr(row2, sizeof(row2), "IP:0.0.0.0");
        }
        const int16_t row2Y = hasMeshInfo ? static_cast<int16_t>(31 + oy) : static_cast<int16_t>(34 + oy);
        u8g2.drawStr(baseX + 2, row2Y, row2);

        // Optional Row 3 (v2.1): Mesh Node Channel + BSSID tail + RSSI (zero heap alloc)
        u8g2.setFont(u8g2_font_5x7_tf);
        if (hasMeshInfo) {
            const size_t bLen      = std::strlen(wifi.bssid);
            const char*  bssidTail = (bLen >= 8) ? (wifi.bssid + bLen - 8) : wifi.bssid;
            char meshBuf[28];
            if (wifi.channel > 0) {
                std::snprintf(meshBuf, sizeof(meshBuf), "Ch%u ..%.8s",
                              static_cast<unsigned>(wifi.channel), bssidTail);
            } else {
                std::snprintf(meshBuf, sizeof(meshBuf), "AP ..%.8s", bssidTail);
            }
            u8g2.drawStr(baseX + 2, 40 + oy, meshBuf);

            char rssiBuf[16];
            std::snprintf(rssiBuf, sizeof(rssiBuf), "%ddB", static_cast<int>(wifi.rssi));
            const int16_t rw = static_cast<int16_t>(u8g2.getStrWidth(rssiBuf));
            u8g2.drawStr(baseX + 125 - rw, 40 + oy, rssiBuf);
        }

        // AP status/SSID (or mDNS hostname when AP is OFF) + MQTT/HA status
        const int16_t apRowY = hasMeshInfo ? static_cast<int16_t>(49 + oy) : static_cast<int16_t>(46 + oy);
        const char*   haStr  = mqtt.connected ? "HA:OK" : (mqtt.enabled ? "HA:WAIT" : "HA:OFF");
        const int16_t haw    = static_cast<int16_t>(u8g2.getStrWidth(haStr));
        const int16_t maxLeftW = static_cast<int16_t>(120 - haw);

        char apBuf[48];
        if (wifi.apActive) {
            if (wifi.apSsid[0] != '\0') {
                std::snprintf(apBuf, sizeof(apBuf), "AP:%s", wifi.apSsid);
            } else {
                copyStr(apBuf, sizeof(apBuf), "AP:ON");
            }
        } else if (wifi.hostname[0] != '\0') {
            copyStr(apBuf, sizeof(apBuf), wifi.hostname);
        } else {
            copyStr(apBuf, sizeof(apBuf), "AP:OFF");
        }
        if (hasNonAsciiUtf8(apBuf)) {
            u8g2.setFont(u8g2_font_wqy12_t_gb2312);
            truncateUtf8ToWidth(u8g2, apBuf, sizeof(apBuf), maxLeftW, true);
            u8g2.drawUTF8(baseX + 2, apRowY + 1, apBuf);
            u8g2.setFont(u8g2_font_5x7_tf);
        } else {
            truncateUtf8ToWidth(u8g2, apBuf, sizeof(apBuf), maxLeftW, true);
            u8g2.drawStr(baseX + 2, apRowY, apBuf);
        }
        u8g2.drawStr(baseX + 125 - haw, apRowY, haStr);

        const int16_t divY = hasMeshInfo ? static_cast<int16_t>(52 + oy) : static_cast<int16_t>(50 + oy);
        drawDottedHLine(baseX + 2, baseX + 125, divY);

        // Bottom Row: FW version, Flash MB & NTP status
        const int16_t fwRowY = hasMeshInfo ? static_cast<int16_t>(61 + oy) : static_cast<int16_t>(60 + oy);
        char fwBuf[32];
        std::snprintf(fwBuf, sizeof(fwBuf), "v%s %dMB", MYNOVA_FW_VERSION, static_cast<int>(MYNOVA_FLASH_MB));
        u8g2.drawStr(baseX + 2, fwRowY, fwBuf);

        const char* ntpStr = timeSynced ? "NTP:OK" : "NTP:--";
        const int16_t nw   = static_cast<int16_t>(u8g2.getStrWidth(ntpStr));
        u8g2.drawStr(baseX + 125 - nw, fwRowY, ntpStr);
    }

    // ------------------------------------------------------------------------
    // Settings Menu Overlay (Astra/WouoUI Sliding Selector + Width Morph)
    // ------------------------------------------------------------------------
    void formatMenuLabel(uint8_t idx,
                         const PsuTelemetry& telem,
                         const WifiStatus& wifi,
                         char* out,
                         size_t outSize) const {
        const bool zh = isZh();
        switch (idx) {
            case MENU_POWER:
                if (safetyLatched && !telem.powerOn) {
                    copyStr(out, outSize, zh ? "主电源: 锁存" : "Power 12V: LOCK");
                } else if (zh) {
                    std::snprintf(out, outSize, "主电源: %s", telem.powerOn ? "开" : "关");
                } else {
                    std::snprintf(out, outSize, "Power 12V: %s", telem.powerOn ? "ON" : "OFF");
                }
                break;
            case MENU_UNLATCH_SAFETY:
                if (zh) {
                    copyStr(out, outSize, safetyLatched ? "解除安全锁存!" : "解除安全锁存");
                } else {
                    copyStr(out, outSize, safetyLatched ? "Unlatch Safety!" : "Unlatch Safety");
                }
                break;
            case MENU_FAN_SPEED:
                if (fanTargetPct > 0) {
                    std::snprintf(out, outSize, zh ? "风扇: 手动%u%%" : "Fan Speed: %u%%",
                                  static_cast<unsigned>(fanTargetPct));
                } else if (telem.appliedFanPct > 0) {
                    std::snprintf(out, outSize, zh ? "风扇: 温控%u%%" : "Fan Curve: %u%%",
                                  static_cast<unsigned>(telem.appliedFanPct));
                } else {
                    copyStr(out, outSize, zh ? "风扇: 自动" : "Fan Speed: Auto");
                }
                break;
            case MENU_BRIGHTNESS:
                std::snprintf(out, outSize, zh ? "屏幕亮度: %u%%" : "Bright: %u%%",
                              static_cast<unsigned>(status.brightness));
                break;
            case MENU_AUTO_OFF:
                if (cfg.offOnSec == 0) {
                    copyStr(out, outSize, zh ? "自动息屏: 常亮" : "AutoOff: Never");
                } else {
                    std::snprintf(out, outSize, zh ? "自动息屏: %us" : "AutoOff: %us",
                                  static_cast<unsigned>(cfg.offOnSec));
                }
                break;
            case MENU_AC_AUTO_ON:
                if (zh) {
                    std::snprintf(out, outSize, "来电自启: %s", acAutoOn ? "开" : "关");
                } else {
                    std::snprintf(out, outSize, "AC Auto: %s", acAutoOn ? "ON" : "OFF");
                }
                break;
            case MENU_WIFI_STA:
                if (zh) {
                    std::snprintf(out, outSize, "家庭WiFi: %s", staEnabled ? "开" : "关");
                } else {
                    std::snprintf(out, outSize, "Home WiFi: %s", staEnabled ? "ON" : "OFF");
                }
                break;
            case MENU_AP_HOTSPOT:
                if (zh) {
                    std::snprintf(out, outSize, "设备热点: %s", wifi.apActive ? "开" : "关");
                } else {
                    std::snprintf(out, outSize, "Hotspot AP: %s", wifi.apActive ? "ON" : "OFF");
                }
                break;
            case MENU_LANGUAGE:
                // Always show both "语言" and "Lang" so users can easily switch back from either language
                copyStr(out, outSize, zh ? "语言/Lang: 中文" : "Lang/语言: EN");
                break;
            case MENU_CLEAR_FAULTS:
                copyStr(out, outSize, zh ? "清除电源故障" : "Clear Faults");
                break;
            case MENU_SLEEP_NOW:
                copyStr(out, outSize, zh ? "立即息屏" : "Sleep Now");
                break;
            case MENU_REBOOT:
                copyStr(out, outSize, zh ? "重启设备" : "Reboot MCU");
                break;
            case MENU_BOOT_RESCUE:
                copyStr(out, outSize, zh ? "进入不死救援" : "Boot Rescue");
                break;
            default:
                copyStr(out, outSize, "");
                break;
        }
    }

    void drawSettingsMenu(int16_t ox,
                          int16_t oy,
                          const PsuTelemetry& telem,
                          const WifiStatus& wifi) {
        if (menuSlide <= 0.01f) return;

        // Slide menu smoothly up from bottom (64 -> 0)
        const int16_t slideY = static_cast<int16_t>(std::lround((1.0f - menuSlide) * static_cast<float>(DISP_H)));
        const bool    zh     = isZh();

        // Clear background under overlay so dashboard doesn't bleed through
        u8g2.setDrawColor(0);
        u8g2.drawBox(0, clampi16(slideY, 0, DISP_H), DISP_W, DISP_H - clampi16(slideY, 0, DISP_H));
        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);

        // Header bar with always-visible button guidance (baseline y=11 keeps 10px ascent >=0 at oy==-1)
        if (zh) {
            u8g2.setFont(u8g2_font_wqy12_t_gb2312);
            u8g2.drawUTF8(2 + ox, 11 + oy + slideY, "SET选>下 长按退");
            u8g2.setFont(u8g2_font_5x7_tf);
        } else {
            u8g2.setFont(u8g2_font_5x7_tf);
            u8g2.drawStr(2 + ox, 8 + oy + slideY, "SET:OK >Dn Hold:X");
        }
        char idxBuf[16];
        std::snprintf(idxBuf, sizeof(idxBuf), "%u/%u", static_cast<unsigned>(menuIdx + 1), static_cast<unsigned>(MENU_COUNT));
        const int16_t iw = static_cast<int16_t>(u8g2.getStrWidth(idxBuf));
        u8g2.drawStr(124 + ox - iw, 9 + oy + slideY, idxBuf);
        drawDottedHLine(2 + ox, 125 + ox, 12 + oy + slideY);

        // Clip viewport to rows area so scrolling rows never bleed into header
        const int16_t clipTop = static_cast<int16_t>(MENU_TOP_Y + oy + slideY - 1);
        if (clipTop < DISP_H - 1) {
            u8g2.setClipWindow(0, clampi16(clipTop, 0, DISP_H - 1), DISP_W - 1, DISP_H - 1);

            // Draw menu items (always use wqy12 in ZH or for MENU_LANGUAGE which has bilingual label)
            const int16_t scrollPx = static_cast<int16_t>(std::lround(menuScrollY));
            for (uint8_t i = 0; i < MENU_COUNT; ++i) {
                const int16_t rowTop = static_cast<int16_t>(MENU_TOP_Y + i * MENU_ROW_H - scrollPx + oy + slideY);
                if (rowTop < MENU_TOP_Y - MENU_ROW_H || rowTop > DISP_H) {
                    continue;
                }
                char itemStr[48];
                formatMenuLabel(i, telem, wifi, itemStr, sizeof(itemStr));
                const bool useUtf8 = zh || (i == MENU_LANGUAGE);
                u8g2.setFont(useUtf8 ? u8g2_font_wqy12_t_gb2312 : u8g2_font_6x10_tf);
                u8g2.drawUTF8(7 + ox, rowTop + (useUtf8 ? 12 : 11), itemStr);
            }

            // Smooth Astra/WouoUI rounded outline selector box (Y slide + width morph, zero solid fill)
            const int16_t boxY = static_cast<int16_t>(MENU_TOP_Y + std::lround(menuCursorY) + oy + slideY);
            const int16_t boxW = clampi16(static_cast<int16_t>(std::lround(menuCursorW)), 44, 118);
            u8g2.drawRFrame(3 + ox, boxY, boxW, MENU_BOX_H, 2);
            // Subtle 2px left accent bar inside selector
            u8g2.drawBox(4 + ox, boxY + 2, 2, MENU_BOX_H - 4);

            u8g2.setMaxClipWindow();
        }

        // Sleek 2px vertical scrollbar on right edge
        const int16_t trackX = 124 + ox;
        const int16_t trackY = MENU_TOP_Y + 1 + oy + slideY;
        const int16_t trackH = 44;
        for (int16_t y = trackY; y < trackY + trackH; y += 3) {
            u8g2.drawPixel(trackX, y);
        }
        const int16_t thumbH = 10;
        const float   maxSc  = static_cast<float>((MENU_COUNT - MENU_VISIBLE_ROWS) * MENU_ROW_H);
        const float   frac   = (maxSc > 0.0f) ? clampf(menuScrollY / maxSc, 0.0f, 1.0f) : 0.0f;
        const int16_t thumbY = static_cast<int16_t>(trackY + std::lround(frac * static_cast<float>(trackH - thumbH)));
        u8g2.drawBox(trackX - 1, thumbY, 2, thumbH);
    }

    // ------------------------------------------------------------------------
    // Floating Toast & Safety Alert Overlays
    // ------------------------------------------------------------------------
    void drawToastOverlay(int16_t ox) {
        if (toastY >= 64.5f || toastMsg[0] == '\0') return;

        const bool useUtf8 = isZh() || hasNonAsciiUtf8(toastMsg);
        u8g2.setFont(useUtf8 ? u8g2_font_wqy12_t_gb2312 : u8g2_font_5x7_tf);
        constexpr int16_t MAX_BOX_W  = 124;
        constexpr int16_t MAX_TEXT_W = MAX_BOX_W - 10;
        char dispMsg[sizeof(toastMsg)];
        copyStr(dispMsg, sizeof(dispMsg), toastMsg);
        truncateUtf8ToWidth(u8g2, dispMsg, sizeof(dispMsg), MAX_TEXT_W, true);

        const int16_t tw   = static_cast<int16_t>(u8g2.getUTF8Width(dispMsg));
        const int16_t boxW = clampi16(static_cast<int16_t>(tw + 10), 40, MAX_BOX_W);
        const int16_t boxH = useUtf8 ? 16 : 13;
        const int16_t boxX = clampi16(static_cast<int16_t>((DISP_W - boxW) / 2 + ox), 2, DISP_W - boxW - 2);
        const int16_t boxY = static_cast<int16_t>(std::lround(toastY));

        // Black-filled interior + crisp 1px white outline (high contrast, zero solid white slab)
        u8g2.setDrawColor(0);
        u8g2.drawRBox(boxX, boxY, boxW, boxH, 3);
        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);
        u8g2.drawRFrame(boxX, boxY, boxW, boxH, 3);
        if (boxY < DISP_H && (boxY + boxH) > 0) {
            u8g2.setClipWindow(boxX + 2,
                               clampi16(boxY, 0, DISP_H - 1),
                               boxX + boxW - 3,
                               clampi16(static_cast<int16_t>(boxY + boxH - 1), 0, DISP_H - 1));
            const int16_t textX = static_cast<int16_t>(boxX + std::max<int16_t>(3, static_cast<int16_t>((boxW - tw) / 2)));
            u8g2.drawUTF8(textX, boxY + (useUtf8 ? 12 : 9), dispMsg);
            u8g2.setMaxClipWindow();
        }
    }

    void drawAlertOverlay(int16_t ox, uint32_t nowMs) {
        if (alertY <= -36.0f || alertTitle[0] == '\0') return;

        const int16_t boxX = clampi16(static_cast<int16_t>(6 + ox), 2, 10);
        const int16_t boxY = static_cast<int16_t>(std::lround(alertY));
        const int16_t boxW = 116;
        const int16_t boxH = 34;

        u8g2.setDrawColor(0);
        u8g2.drawRBox(boxX, boxY, boxW, boxH, 3);
        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);
        u8g2.drawRFrame(boxX, boxY, boxW, boxH, 3);
        if (((nowMs / 350UL) & 1UL) == 0) {
            u8g2.drawRFrame(boxX + 2, boxY + 2, boxW - 4, boxH - 4, 2);
        }

        const bool useUtf8Title = isZh() || hasNonAsciiUtf8(alertTitle);
        u8g2.setFont(useUtf8Title ? u8g2_font_wqy12_t_gb2312 : u8g2_font_6x10_tf);
        char ttl[sizeof(alertTitle)];
        copyStr(ttl, sizeof(ttl), alertTitle);
        truncateUtf8ToWidth(u8g2, ttl, sizeof(ttl), boxW - 10, true);
        const int16_t tw = static_cast<int16_t>(u8g2.getUTF8Width(ttl));
        u8g2.drawUTF8(boxX + clampi16(static_cast<int16_t>((boxW - tw) / 2), 4, 90),
                      boxY + (useUtf8Title ? 15 : 14),
                      ttl);

        const bool useUtf8Det = hasNonAsciiUtf8(alertDetail);
        u8g2.setFont(useUtf8Det ? u8g2_font_wqy12_t_gb2312 : u8g2_font_5x7_tf);
        char det[sizeof(alertDetail)];
        copyStr(det, sizeof(det), alertDetail);
        truncateUtf8ToWidth(u8g2, det, sizeof(det), boxW - 10, true);
        const int16_t dw = static_cast<int16_t>(u8g2.getUTF8Width(det));
        u8g2.drawUTF8(boxX + clampi16(static_cast<int16_t>((boxW - dw) / 2), 4, 90),
                      boxY + (useUtf8Det ? 29 : 27),
                      det);
    }

    // ------------------------------------------------------------------------
    // Minimal Anti-Burn-In Screensaver (<8% lit pixels, repositions every 15s)
    // ------------------------------------------------------------------------
    void drawScreensaver(uint32_t nowMs, const PsuTelemetry& telem) {
        char ssBuf[24];
        char wStr[12];
        formatCompactWatts(telem.wout, wStr, sizeof(wStr));
        std::snprintf(ssBuf, sizeof(ssBuf), "%.1fV %sW", telem.vout, wStr);

        if ((nowMs - lastSsMoveMs) >= SS_MOVE_INTERVAL_MS) {
            lastSsMoveMs = nowMs;
            pickNextScreensaverPosLocked(ssBuf);
        }

        u8g2.clearBuffer();
        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);
        u8g2.setFont(u8g2_font_7x13B_tr);

        const int16_t textW = static_cast<int16_t>(u8g2.getStrWidth(ssBuf));
        const int16_t safeX = clampi16(ssX, 2, clampi16(static_cast<int16_t>(DISP_W - textW - 2), 2, 120));
        const int16_t safeY = clampi16(ssY, 15, 60);
        u8g2.drawStr(safeX, safeY, ssBuf);
        u8g2.sendBuffer();
    }

    // ------------------------------------------------------------------------
    // Page 4: Physical Button Cheat Sheet (Bilingual ZH / EN)
    // ------------------------------------------------------------------------
    void drawPageHelp(int16_t baseX, int16_t oy) {
        if (baseX <= -DISP_W || baseX >= DISP_W) return;

        u8g2.setDrawColor(1);
        u8g2.setFontMode(1);

        if (isZh()) {
            u8g2.setFont(u8g2_font_wqy12_t_gb2312);
            u8g2.drawUTF8(baseX + 3, 24 + oy, "SET三击:开关12V输出");
            u8g2.drawUTF8(baseX + 3, 36 + oy, "SET长按:打开设置菜单");
            u8g2.drawUTF8(baseX + 3, 48 + oy, ">单击:切页 双击:息屏");
            u8g2.drawUTF8(baseX + 3, 60 + oy, "双键5秒:强制开热点");
        } else {
            u8g2.setFont(u8g2_font_5x7_tf);
            u8g2.drawStr(baseX + 3, 23 + oy, "SET x3 : Toggle 12V");
            u8g2.drawStr(baseX + 3, 35 + oy, "SET Lng: Settings Menu");
            u8g2.drawStr(baseX + 3, 47 + oy, "> Tap  : Page  2x:Sleep");
            u8g2.drawStr(baseX + 3, 59 + oy, "BOTH 5s: Force Rescue AP");
        }
    }

    void drawPageByIndex(uint8_t pageIdx,
                         int16_t baseX,
                         int16_t oy,
                         const PsuTelemetry& telem,
                         const WifiStatus& wifi,
                         const MqttStatus& mqtt,
                         uint32_t countdownSec,
                         bool timeSynced) {
        switch (pageIdx % NUM_PAGES) {
            case 0:
                drawPageMain(baseX, oy, telem, countdownSec);
                break;
            case 1:
                drawPageSparkline(baseX, oy, telem);
                break;
            case 2:
                drawPageThermal(baseX, oy, telem);
                break;
            case 3:
                drawPageNetwork(baseX, oy, wifi, mqtt, timeSynced);
                break;
            case 4:
                drawPageHelp(baseX, oy);
                break;
            default:
                break;
        }
    }
};

// ============================================================================
// Public DisplayUI Implementation
// ============================================================================

DisplayUI::DisplayUI() : _impl(new Impl()) {}

DisplayUI::~DisplayUI() {
    delete _impl;
    _impl = nullptr;
}

bool DisplayUI::begin(const DisplayConfig& cfg, const char* bootHostname) {
    RecursiveLock lock(_impl->mutex);
    _impl->cfg               = cfg;
    _impl->status.brightness = (cfg.brightness > 100) ? 100 : cfg.brightness;
    _impl->status.state      = DisplayState::ACTIVE;
    _impl->status.screenOn   = true;
    _impl->status.activePage = 0;
    _impl->status.lang       = cfg.lang;

    _impl->u8g2.setBusClock(OLED_I2C_FREQ_HZ);
    _impl->u8g2.begin();
    _impl->u8g2.setBusClock(OLED_I2C_FREQ_HZ);
    Wire.setClock(OLED_I2C_FREQ_HZ);
    _impl->u8g2.setPowerSave(0);
    _impl->initialized = true;

    const uint32_t nowMs   = millis();
    _impl->lastActivityMs  = nowMs;
    _impl->lastTickMs      = nowMs;
    _impl->lastDrawMs      = nowMs;
    _impl->lastOrbitMs     = nowMs;
    _impl->lastSparkMs     = nowMs;
    _impl->lastSsMoveMs    = nowMs;

    const bool    wantUltra = (_impl->status.brightness <= 5);
    const uint8_t contrast  = brightnessToContrast(_impl->status.brightness);
    _impl->curContrast      = static_cast<float>(contrast);
    _impl->applyUltraDimLocked(wantUltra, true);
    _impl->applyHardwareContrastLocked(contrast, true);

    // Clean low-pixel-duty boot splash with per-chip identity (mynova-<sn>)
    _impl->u8g2.enableUTF8Print();
    _impl->u8g2.clearBuffer();
    _impl->u8g2.setDrawColor(1);
    _impl->u8g2.setFontMode(1);
    _impl->u8g2.drawRFrame(2, 2, 124, 60, 4);
    _impl->u8g2.setFont(u8g2_font_7x13B_tr);
    _impl->u8g2.drawStr(34, 23, "MYNOVA");
    _impl->u8g2.setFont(u8g2_font_5x7_tf);
    char ver[32];
    std::snprintf(ver, sizeof(ver), "SmartPower v%s", MYNOVA_FW_VERSION);
    const int16_t vw = static_cast<int16_t>(_impl->u8g2.getStrWidth(ver));
    _impl->u8g2.drawStr((DISP_W - vw) / 2, 36, ver);
    _impl->u8g2.drawHLine(24, 42, 80);
    char host[33] = "";
    if (bootHostname && bootHostname[0] != '\0') {
        copyStr(host, sizeof(host), bootHostname);
    } else {
        ConfigStore::defaultHostname(host, sizeof(host));
    }
    truncateUtf8ToWidth(_impl->u8g2, host, sizeof(host), 116, true);
    const int16_t hw = static_cast<int16_t>(_impl->u8g2.getStrWidth(host));
    _impl->u8g2.drawStr((DISP_W - hw) / 2, 54, host);
    _impl->u8g2.sendBuffer();

    return true;
}

void DisplayUI::applyConfig(const DisplayConfig& cfg) {
    RecursiveLock lock(_impl->mutex);
    _impl->cfg               = cfg;
    _impl->status.brightness = (cfg.brightness > 100) ? 100 : cfg.brightness;
    _impl->status.lang       = cfg.lang;
    _impl->dirty             = true;

    if (_impl->initialized && _impl->status.screenOn && _impl->status.state == DisplayState::ACTIVE) {
        const bool    wantUltra = _impl->nightActive || (_impl->status.brightness <= 5);
        const uint8_t target    = (wantUltra && _impl->nightActive) ? 1 : brightnessToContrast(_impl->status.brightness);
        _impl->applyUltraDimLocked(wantUltra, false);
        _impl->curContrast = static_cast<float>(target);
        _impl->applyHardwareContrastLocked(target, false);
    }
}

void DisplayUI::setAcAutoOn(bool enabled) {
    RecursiveLock lock(_impl->mutex);
    if (_impl->acAutoOn != enabled) {
        _impl->acAutoOn = enabled;
        _impl->dirty    = true;
    }
}

void DisplayUI::setStaEnabled(bool enabled) {
    RecursiveLock lock(_impl->mutex);
    if (_impl->staEnabled != enabled) {
        _impl->staEnabled = enabled;
        _impl->dirty      = true;
    }
}

void DisplayUI::setFanTargetPct(uint8_t pct) {
    RecursiveLock lock(_impl->mutex);
    if (pct > 100) pct = 100;
    if (_impl->fanTargetPct != pct) {
        _impl->fanTargetPct = pct;
        _impl->dirty        = true;
    }
}

void DisplayUI::setTzOffsetMin(int16_t tzOffsetMin) {
    RecursiveLock lock(_impl->mutex);
    _impl->tzOffsetMin = tzOffsetMin;
}

void DisplayUI::setBrightness(uint8_t pct) {
    RecursiveLock lock(_impl->mutex);
    if (pct > 100) pct = 100;
    _impl->cfg.brightness    = pct;
    _impl->status.brightness = pct;
    _impl->dirty             = true;

    // Never issue I2C commands while in SLEEP
    if (_impl->initialized && _impl->status.screenOn && _impl->status.state == DisplayState::ACTIVE) {
        const bool    wantUltra = _impl->nightActive || (pct <= 5);
        const uint8_t target    = (wantUltra && _impl->nightActive) ? 1 : brightnessToContrast(pct);
        _impl->applyUltraDimLocked(wantUltra, false);
        _impl->curContrast = static_cast<float>(target);
        _impl->applyHardwareContrastLocked(target, false);
    }
}

void DisplayUI::setScreenOn(bool on) {
    RecursiveLock lock(_impl->mutex);
    if (on) {
        _impl->wakeLocked(millis());
    } else {
        _impl->enterSleepLocked();
    }
}

void DisplayUI::wake() {
    RecursiveLock lock(_impl->mutex);
    _impl->wakeLocked(millis());
}

void DisplayUI::toggleSleep() {
    RecursiveLock lock(_impl->mutex);
    if (_impl->status.screenOn && _impl->status.state != DisplayState::SLEEP) {
        _impl->enterSleepLocked();
    } else {
        _impl->wakeLocked(millis());
    }
}

void DisplayUI::notifyPowerChange(bool powerOn) {
    RecursiveLock lock(_impl->mutex);
    const uint32_t nowMs = millis();
    _impl->wakeLocked(nowMs);
    _impl->powerConfirmStep    = 0;
    _impl->powerConfirmUntilMs = 0;
    const bool zh = _impl->isZh();
    _impl->showToastLocked(powerOn ? (zh ? "12V 输出: 已开启" : "Output: ON")
                                   : (zh ? "12V 输出: 已关闭" : "Output: OFF"),
                           1800,
                           nowMs);
}

void DisplayUI::notifyAlert(const char* title, const char* detail) {
    RecursiveLock lock(_impl->mutex);
    const uint32_t nowMs = millis();
    _impl->wakeLocked(nowMs);
    copyStr(_impl->alertTitle, sizeof(_impl->alertTitle), title ? title : "ALERT");
    copyStr(_impl->alertDetail, sizeof(_impl->alertDetail), detail ? detail : "");
    _impl->alertUntilMs = nowMs + ALERT_DURATION_MS;
    _impl->dirty        = true;
}

void DisplayUI::notifyAlertLang(const char* zhTitle, const char* enTitle, const char* detail) {
    RecursiveLock lock(_impl->mutex);
    const uint32_t nowMs = millis();
    _impl->wakeLocked(nowMs);
    const char* title = _impl->isZh() ? (zhTitle ? zhTitle : enTitle) : (enTitle ? enTitle : zhTitle);
    copyStr(_impl->alertTitle, sizeof(_impl->alertTitle), title ? title : "ALERT");
    copyStr(_impl->alertDetail, sizeof(_impl->alertDetail), detail ? detail : "");
    _impl->alertUntilMs = nowMs + ALERT_DURATION_MS;
    _impl->dirty        = true;
}

void DisplayUI::showToast(const char* msg, uint16_t durationMs) {
    RecursiveLock lock(_impl->mutex);
    const uint32_t nowMs = millis();
    _impl->wakeLocked(nowMs);
    _impl->showToastLocked(msg, durationMs, nowMs);

    // Synchronously flush critical reboot/factory-reset/rescue notices before ESP.restart()
    if (msg && (std::strstr(msg, "Reboot") != nullptr ||
                std::strstr(msg, "Factory Reset") != nullptr ||
                std::strstr(msg, "Booting Rescue") != nullptr)) {
        _impl->flushImmediateNoticeLocked(msg);
        _impl->toastUntilMs = 0;
        _impl->lastDrawMs   = millis();
        _impl->dirty        = false;
        _impl->urgentRedraw = false;
    }
}

void DisplayUI::showToastLang(const char* zhMsg,
                              const char* enMsg,
                              uint16_t durationMs,
                              bool flushImmediate) {
    RecursiveLock lock(_impl->mutex);
    const uint32_t nowMs = millis();
    _impl->wakeLocked(nowMs);
    const char* msg = _impl->isZh() ? (zhMsg ? zhMsg : enMsg) : (enMsg ? enMsg : zhMsg);
    if (flushImmediate && msg) {
        _impl->flushImmediateNoticeLocked(msg);
        _impl->toastUntilMs = 0;
        _impl->lastDrawMs   = millis();
        _impl->dirty        = false;
        _impl->urgentRedraw = false;
    } else {
        _impl->showToastLocked(msg, durationMs, nowMs);
    }
}

void DisplayUI::handleButton(const ButtonEvent& ev,
                             const PsuTelemetry& telem,
                             const WifiStatus& wifi,
                             const MqttStatus& mqtt) {
    (void)mqtt;
    DeferredAction action;
    std::function<void(bool)>        cbPower;
    std::function<void(uint8_t)>     cbFan;
    std::function<void(uint8_t)>     cbBright;
    std::function<void(uint16_t)>    cbAutoOff;
    std::function<void(bool)>        cbAcAuto;
    std::function<void(bool)>        cbStaToggle;
    std::function<void(bool)>        cbApToggle;
    std::function<void(DisplayLang)> cbLang;
    std::function<void()>            cbFaultClear;
    std::function<void()>            cbSafetyUnlatch;
    std::function<void()>            cbReboot;
    std::function<void()>            cbRescueBoot;

    {
        RecursiveLock lock(_impl->mutex);
        const uint32_t nowMs = millis();
        const bool     zh    = _impl->isZh();

        // Safe Wake & First-Click Swallow: any input while DIM/SCREENSAVER/SLEEP
        // wakes cleanly to ACTIVE and consumes that button event.
        if (!_impl->status.screenOn || _impl->status.state != DisplayState::ACTIVE) {
            _impl->wakeLocked(nowMs);
            return;
        }

        // Reset inactivity timer on active interaction
        _impl->lastActivityMs = nowMs;
        _impl->dirty          = true;
        _impl->urgentRedraw   = true;

        // Ignore DUAL_HOLD_5S here (main.cpp handles WIFI_AP_RECOVERY + toast)
        if (ev.id == ButtonId::BOTH) {
            return;
        }

        // If a safety alert overlay is active, dismiss it cleanly on first button press
        if (_impl->alertUntilMs != 0 && static_cast<int32_t>(_impl->alertUntilMs - nowMs) > 0) {
            _impl->alertUntilMs = 0;
            return;
        }

        // Right DOUBLE_CLICK always toggles manual SLEEP immediately
        if (ev.id == ButtonId::RIGHT && ev.action == ButtonAction::DOUBLE_CLICK) {
            _impl->enterSleepLocked();
            return;
        }

        if (!_impl->menuOpen) {
            // ---------------- Dashboard Mode ----------------
            if (ev.id == ButtonId::RIGHT && ev.action == ButtonAction::SINGLE_CLICK) {
                if (_impl->powerConfirmStep > 0) {
                    _impl->toastUntilMs = 0;
                }
                _impl->powerConfirmStep    = 0;
                _impl->powerConfirmUntilMs = 0;
                const uint8_t nextPage     = static_cast<uint8_t>((_impl->status.activePage + 1) % NUM_PAGES);
                _impl->status.activePage   = nextPage;
                // Circular slide: 3 -> 4 (which wraps cleanly to 0 once settled)
                _impl->pageTarget += 1.0f;
            } else if (ev.id == ButtonId::RIGHT && ev.action == ButtonAction::LONG_PRESS) {
                if (_impl->powerConfirmStep > 0) {
                    _impl->toastUntilMs = 0;
                }
                _impl->powerConfirmStep    = 0;
                _impl->powerConfirmUntilMs = 0;
                if (_impl->status.activePage != 0) {
                    _impl->status.activePage = 0;
                    _impl->pageTarget        = 0.0f;
                } else {
                    _impl->openMenuLocked(telem);
                }
            } else if (ev.id == ButtonId::LEFT && ev.action == ButtonAction::LONG_PRESS) {
                // Enter Settings Menu Overlay
                _impl->openMenuLocked(telem);
            } else if (ev.id == ButtonId::LEFT &&
                       (ev.action == ButtonAction::SINGLE_CLICK || ev.action == ButtonAction::DOUBLE_CLICK)) {
                // Safe 3-tap progressive power toggle confirmation (prevents accidental 1- or 2-tap cutoffs
                // and latches intended ON/OFF direction across taps 1 -> 3).
                const bool isLatched = _impl->safetyLatched || telem.safetyLatched;
                if (!telem.powerOn && isLatched) {
                    _impl->powerConfirmStep    = 0;
                    _impl->powerConfirmUntilMs = 0;
                    _impl->showToastLocked(zh ? "已锁存 请先解锁" : "Latched! Unlatch first", 2200, nowMs);
                } else {
                    const bool desiredOn = !telem.powerOn;
                    const bool activeWin = (_impl->powerConfirmUntilMs != 0 &&
                                            static_cast<int32_t>(_impl->powerConfirmUntilMs - nowMs) > 0);
                    if (!activeWin || _impl->powerConfirmStep == 0 ||
                        _impl->powerConfirmTargetOn != desiredOn) {
                        _impl->powerConfirmStep     = 0;
                        _impl->powerConfirmTargetOn = desiredOn;
                    }
                    ++_impl->powerConfirmStep;
                    if (_impl->powerConfirmStep >= 3) {
                        _impl->powerConfirmStep    = 0;
                        _impl->powerConfirmUntilMs = 0;
                        action.type = DeferredAction::Type::POWER;
                        action.bVal = _impl->powerConfirmTargetOn;
                        cbPower     = onPowerRequest;
                        _impl->showToastLocked(action.bVal ? (zh ? "正在开启 12V..." : "Powering ON...")
                                                           : (zh ? "正在关闭 12V..." : "Powering OFF..."),
                                               1500,
                                               nowMs);
                    } else {
                        _impl->powerConfirmUntilMs = nowMs + CONFIRM_TIMEOUT_MS;
                        const uint8_t rem = static_cast<uint8_t>(3 - _impl->powerConfirmStep);
                        char msg[48];
                        if (zh) {
                            std::snprintf(msg, sizeof(msg), "%s? 再按%u次",
                                          _impl->powerConfirmTargetOn ? "开启12V" : "关闭12V",
                                          static_cast<unsigned>(rem));
                        } else {
                            std::snprintf(msg, sizeof(msg), "%s? %u more",
                                          _impl->powerConfirmTargetOn ? "PWR ON" : "PWR OFF",
                                          static_cast<unsigned>(rem));
                        }
                        _impl->showToastLocked(msg, static_cast<uint16_t>(CONFIRM_TIMEOUT_MS), nowMs);
                    }
                }
            }
        } else {
            // ---------------- Settings Menu Overlay ----------------
            if ((ev.id == ButtonId::RIGHT && ev.action == ButtonAction::LONG_PRESS) ||
                (ev.id == ButtonId::LEFT && ev.action == ButtonAction::LONG_PRESS)) {
                _impl->menuOpen             = false;
                _impl->rebootConfirmUntilMs = 0;
                _impl->rescueConfirmUntilMs = 0;
            } else if (ev.id == ButtonId::RIGHT && ev.action == ButtonAction::SINGLE_CLICK) {
                _impl->rebootConfirmUntilMs = 0;
                _impl->rescueConfirmUntilMs = 0;
                _impl->menuIdx              = static_cast<uint8_t>((_impl->menuIdx + 1) % MENU_COUNT);
                if (_impl->menuIdx < _impl->menuTopIdx) {
                    _impl->menuTopIdx = _impl->menuIdx;
                } else if (_impl->menuIdx >= static_cast<uint8_t>(_impl->menuTopIdx + MENU_VISIBLE_ROWS)) {
                    _impl->menuTopIdx = static_cast<uint8_t>(_impl->menuIdx - MENU_VISIBLE_ROWS + 1);
                }
            } else if (ev.id == ButtonId::LEFT &&
                       (ev.action == ButtonAction::SINGLE_CLICK || ev.action == ButtonAction::DOUBLE_CLICK)) {
                switch (_impl->menuIdx) {
                    case MENU_POWER:
                        if (!telem.powerOn && (_impl->safetyLatched || telem.safetyLatched)) {
                            _impl->showToastLocked(zh ? "已锁存 请先解锁" : "Latched! Unlatch first", 2200, nowMs);
                        } else {
                            action.type = DeferredAction::Type::POWER;
                            action.bVal = !telem.powerOn;
                            cbPower     = onPowerRequest;
                            _impl->showToastLocked(action.bVal ? (zh ? "主电源: 已开启" : "Power ON")
                                                               : (zh ? "主电源: 已关闭" : "Power OFF"),
                                                   1500,
                                                   nowMs);
                        }
                        break;

                    case MENU_UNLATCH_SAFETY:
                        action.type     = DeferredAction::Type::SAFETY_UNLATCH;
                        cbSafetyUnlatch = onSafetyUnlatchRequest;
                        _impl->showToastLocked((_impl->safetyLatched || telem.safetyLatched)
                                                   ? (zh ? "正在解除锁存..." : "Unlatching...")
                                                   : (zh ? "清除锁存状态..." : "Clearing Latch..."),
                                               1500,
                                               nowMs);
                        break;

                    case MENU_FAN_SPEED: {
                        // Step 10% across 0..100%, wrapping 100 -> 0 (0 = PSU Auto)
                        const uint8_t cur   = _impl->fanTargetPct;
                        const uint8_t next  = (cur >= 100) ? 0 : static_cast<uint8_t>(((cur / 10) + 1) * 10);
                        _impl->fanTargetPct = next;
                        action.type         = DeferredAction::Type::FAN_SPEED;
                        action.u8Val        = next;
                        cbFan               = onFanCommit;
                        char msg[48];
                        if (next == 0) {
                            copyStr(msg, sizeof(msg), zh ? "风扇: 自动模式" : "Fan: Auto (0%)");
                        } else {
                            std::snprintf(msg, sizeof(msg), zh ? "风扇转速: %u%%" : "Fan Speed: %u%%",
                                          static_cast<unsigned>(next));
                        }
                        _impl->showToastLocked(msg, 1500, nowMs);
                        break;
                    }

                    case MENU_BRIGHTNESS: {
                        // Step 10% across 0..100% with live preview
                        const uint8_t cur  = _impl->status.brightness;
                        const uint8_t next = (cur >= 100) ? 0 : static_cast<uint8_t>(((cur / 10) + 1) * 10);
                        _impl->cfg.brightness    = next;
                        _impl->status.brightness = next;
                        const bool    wantUltra  = _impl->nightActive || (next <= 5);
                        const uint8_t contrast   = (wantUltra && _impl->nightActive) ? 1 : brightnessToContrast(next);
                        _impl->applyUltraDimLocked(wantUltra, false);
                        _impl->curContrast = static_cast<float>(contrast);
                        _impl->applyHardwareContrastLocked(contrast, false);

                        action.type  = DeferredAction::Type::BRIGHTNESS;
                        action.u8Val = next;
                        cbBright     = onBrightnessCommit;
                        break;
                    }

                    case MENU_AUTO_OFF: {
                        size_t nextIdx = 0;
                        for (size_t i = 0; i < AUTO_OFF_COUNT; ++i) {
                            if (AUTO_OFF_PRESETS[i] == _impl->cfg.offOnSec) {
                                nextIdx = (i + 1) % AUTO_OFF_COUNT;
                                break;
                            }
                        }
                        _impl->cfg.offOnSec = AUTO_OFF_PRESETS[nextIdx];
                        action.type         = DeferredAction::Type::AUTO_OFF;
                        action.u16Val       = _impl->cfg.offOnSec;
                        cbAutoOff           = onAutoOffCommit;
                        char msg[48];
                        if (_impl->cfg.offOnSec == 0) {
                            copyStr(msg, sizeof(msg), zh ? "自动息屏: 常亮" : "Auto-Off: Never");
                        } else {
                            std::snprintf(msg, sizeof(msg), zh ? "自动息屏: %u秒" : "Auto-Off: %us",
                                          static_cast<unsigned>(_impl->cfg.offOnSec));
                        }
                        _impl->showToastLocked(msg, 1500, nowMs);
                        break;
                    }

                    case MENU_AC_AUTO_ON:
                        _impl->acAutoOn = !_impl->acAutoOn;
                        action.type     = DeferredAction::Type::AC_AUTO_ON;
                        action.bVal     = _impl->acAutoOn;
                        cbAcAuto        = onAcAutoOnCommit;
                        _impl->showToastLocked(_impl->acAutoOn ? (zh ? "来电自启: 开" : "AC Auto-On: ON")
                                                               : (zh ? "来电自启: 关" : "AC Auto-On: OFF"),
                                               1500,
                                               nowMs);
                        break;

                    case MENU_WIFI_STA:
                        action.type = DeferredAction::Type::STA_TOGGLE;
                        action.bVal = !_impl->staEnabled;
                        cbStaToggle = onStaToggleRequest;
                        break;

                    case MENU_AP_HOTSPOT:
                        action.type = DeferredAction::Type::AP_TOGGLE;
                        action.bVal = !wifi.apActive;
                        cbApToggle  = onApToggleRequest;
                        break;

                    case MENU_LANGUAGE: {
                        const DisplayLang nextLang = (_impl->cfg.lang == DisplayLang::EN) ? DisplayLang::ZH : DisplayLang::EN;
                        _impl->cfg.lang    = nextLang;
                        _impl->status.lang = nextLang;
                        action.type     = DeferredAction::Type::LANGUAGE;
                        action.langVal  = nextLang;
                        cbLang          = onLanguageCommit;
                        _impl->showToastLocked(nextLang == DisplayLang::ZH ? "语言: 简体中文" : "Language: English",
                                               1500,
                                               nowMs);
                        break;
                    }

                    case MENU_CLEAR_FAULTS:
                        action.type  = DeferredAction::Type::FAULT_CLEAR;
                        cbFaultClear = onFaultClearRequest;
                        _impl->showToastLocked(zh ? "正在清除故障..." : "Clearing Faults...", 1500, nowMs);
                        break;

                    case MENU_SLEEP_NOW:
                        _impl->enterSleepLocked();
                        break;

                    case MENU_REBOOT:
                        _impl->rescueConfirmUntilMs = 0;
                        if (_impl->rebootConfirmUntilMs != 0 &&
                            static_cast<int32_t>(_impl->rebootConfirmUntilMs - nowMs) > 0) {
                            _impl->rebootConfirmUntilMs = 0;
                            action.type                 = DeferredAction::Type::REBOOT;
                            cbReboot                    = onRebootRequest;
                        } else {
                            _impl->rebootConfirmUntilMs = nowMs + CONFIRM_TIMEOUT_MS;
                            _impl->showToastLocked(zh ? "再按SET确认重启" : "SET again: Reboot",
                                                   static_cast<uint16_t>(CONFIRM_TIMEOUT_MS),
                                                   nowMs);
                        }
                        break;

                    case MENU_BOOT_RESCUE:
                        _impl->rebootConfirmUntilMs = 0;
                        if (_impl->rescueConfirmUntilMs != 0 &&
                            static_cast<int32_t>(_impl->rescueConfirmUntilMs - nowMs) > 0) {
                            _impl->rescueConfirmUntilMs = 0;
                            action.type                 = DeferredAction::Type::BOOT_RESCUE;
                            cbRescueBoot                = onRescueBootRequest;
                        } else {
                            _impl->rescueConfirmUntilMs = nowMs + CONFIRM_TIMEOUT_MS;
                            _impl->showToastLocked(zh ? "再按SET进入救援" : "SET again: Rescue",
                                                   static_cast<uint16_t>(CONFIRM_TIMEOUT_MS),
                                                   nowMs);
                        }
                        break;

                    default:
                        break;
                }
            }
        }
    }  // Mutex released BEFORE invoking external callbacks

    switch (action.type) {
        case DeferredAction::Type::POWER:
            if (cbPower) cbPower(action.bVal);
            break;
        case DeferredAction::Type::FAN_SPEED:
            if (cbFan) cbFan(action.u8Val);
            break;
        case DeferredAction::Type::BRIGHTNESS:
            if (cbBright) cbBright(action.u8Val);
            break;
        case DeferredAction::Type::AUTO_OFF:
            if (cbAutoOff) cbAutoOff(action.u16Val);
            break;
        case DeferredAction::Type::AC_AUTO_ON:
            if (cbAcAuto) cbAcAuto(action.bVal);
            break;
        case DeferredAction::Type::STA_TOGGLE:
            if (cbStaToggle) cbStaToggle(action.bVal);
            break;
        case DeferredAction::Type::AP_TOGGLE:
            if (cbApToggle) cbApToggle(action.bVal);
            break;
        case DeferredAction::Type::LANGUAGE:
            if (cbLang) cbLang(action.langVal);
            break;
        case DeferredAction::Type::FAULT_CLEAR:
            if (cbFaultClear) cbFaultClear();
            break;
        case DeferredAction::Type::SAFETY_UNLATCH:
            if (cbSafetyUnlatch) cbSafetyUnlatch();
            break;
        case DeferredAction::Type::REBOOT:
            if (cbReboot) cbReboot();
            break;
        case DeferredAction::Type::BOOT_RESCUE:
            if (cbRescueBoot) cbRescueBoot();
            break;
        default:
            break;
    }
}

void DisplayUI::setSafetyLatched(bool latched, const char* reason) {
    RecursiveLock lock(_impl->mutex);
    const char* safeReason = (latched && reason) ? reason : "";
    const bool  rising     = (!_impl->safetyLatched && latched);
    const bool  changed    = (_impl->safetyLatched != latched) ||
                             (std::strcmp(_impl->safetyTripReason, safeReason) != 0);
    _impl->safetyLatched = latched;
    copyStr(_impl->safetyTripReason, sizeof(_impl->safetyTripReason), safeReason);
    if (changed) {
        _impl->dirty = true;
    }
    if (rising) {
        _impl->wakeLocked(millis());
    }
}

void DisplayUI::setArmState(ArmState state, uint32_t remainSec) {
    RecursiveLock lock(_impl->mutex);
    if (_impl->armState != state || _impl->armCutoffRemainSec != remainSec) {
        _impl->armState           = state;
        _impl->armCutoffRemainSec = remainSec;
        _impl->dirty              = true;
    }
}

void DisplayUI::update(const PsuTelemetry& telem,
                       const WifiStatus& wifi,
                       const MqttStatus& mqtt,
                       uint32_t countdownSec,
                       bool timeSynced,
                       ArmState armState,
                       uint32_t armCutoffRemainSec) {
    RecursiveLock lock(_impl->mutex);
    if (!_impl->initialized) {
        return;
    }

    const uint32_t nowMs = millis();
    const float    dt    = clampf(static_cast<float>(nowMs - _impl->lastTickMs) / 1000.0f, 0.005f, 0.1f);
    _impl->lastTickMs    = nowMs;

    // 0. Sync v2.1 safety latch & Arm-then-Cutoff state from authoritative telemetry / scheduler args
    if (telem.safetyLatched != _impl->safetyLatched) {
        const bool rising = (!_impl->safetyLatched && telem.safetyLatched);
        _impl->safetyLatched = telem.safetyLatched;
        if (telem.safetyLatched) {
            if (telem.safetyTripReason[0] != '\0') {
                copyStr(_impl->safetyTripReason, sizeof(_impl->safetyTripReason), telem.safetyTripReason);
            }
        } else {
            _impl->safetyTripReason[0] = '\0';
        }
        _impl->dirty = true;
        if (rising) {
            _impl->wakeLocked(nowMs);
        }
    } else if (telem.safetyLatched && telem.safetyTripReason[0] != '\0' &&
               std::strcmp(_impl->safetyTripReason, telem.safetyTripReason) != 0) {
        copyStr(_impl->safetyTripReason, sizeof(_impl->safetyTripReason), telem.safetyTripReason);
        _impl->dirty = true;
    }

    if (armState != _impl->armState || armCutoffRemainSec != _impl->armCutoffRemainSec) {
        _impl->armState           = armState;
        _impl->armCutoffRemainSec = armCutoffRemainSec;
        _impl->dirty              = true;
    }

    // 1. Always sample 1 Hz rolling power sparkline (even while sleeping, pure RAM, zero I2C)
    if ((nowMs - _impl->lastSparkMs) >= HIST_SAMPLE_MS) {
        _impl->lastSparkMs = nowMs;
        if (telem.online) {
            const float sample = telem.powerOn ? std::max(0.0f, telem.wout) : 0.0f;
            _impl->sparkBuf[_impl->sparkHead] = sample;
            _impl->sparkHead                  = static_cast<uint8_t>((_impl->sparkHead + 1) % SPARK_SAMPLES);
            if (_impl->sparkCount < SPARK_SAMPLES) {
                ++_impl->sparkCount;
            }
            if (sample > _impl->peakWout) {
                _impl->peakWout = sample;
            }
        }
    }

    // 2. Run 4-state Power & Night Mode FSM
    const bool contrastAnimating = _impl->updatePowerFsmLocked(nowMs, dt, telem.powerOn, timeSynced);

    // 3. Hard I2C halt in SLEEP state
    if (!_impl->status.screenOn || _impl->status.state == DisplayState::SLEEP) {
        return;
    }

    // 4. SCREENSAVER mode: 1 Hz dirty/minimal redraw, no dashboard animations
    if (_impl->status.state == DisplayState::SCREENSAVER) {
        const bool ssRelocate = (nowMs - _impl->lastSsMoveMs) >= SS_MOVE_INTERVAL_MS;
        if (_impl->dirty || ssRelocate || (nowMs - _impl->lastDrawMs) >= FRAME_HEARTBEAT_MS) {
            _impl->lastDrawMs   = nowMs;
            _impl->dirty        = false;
            _impl->urgentRedraw = false;
            _impl->drawScreensaver(nowMs, telem);
        }
        return;
    }

    // 5. Update 1-pixel anti-burn-in orbiting every 60s
    if ((nowMs - _impl->lastOrbitMs) >= ORBIT_INTERVAL_MS) {
        _impl->lastOrbitMs = nowMs;
        _impl->orbitIdx    = static_cast<uint8_t>((_impl->orbitIdx + 1) % 9);
        _impl->dirty       = true;
    }

    // 6. Advance smooth Astra/WouoUI animations
    bool animating = contrastAnimating;

    // 6a. Horizontal page slide
    if (easeTo(_impl->pagePos, _impl->pageTarget, 14.0f, dt, 0.008f)) {
        animating = true;
    } else if (_impl->pageTarget >= static_cast<float>(NUM_PAGES)) {
        // Normalize circular wrap cleanly once settled
        _impl->pageTarget = static_cast<float>(_impl->status.activePage);
        _impl->pagePos    = _impl->pageTarget;
    }

    // 6b. Settings menu slide, scroll, and selector box morphing
    if (easeTo(_impl->menuSlide, _impl->menuOpen ? 1.0f : 0.0f, 15.0f, dt, 0.01f)) {
        animating = true;
    }
    if (_impl->powerConfirmUntilMs != 0 && static_cast<int32_t>(_impl->powerConfirmUntilMs - nowMs) <= 0) {
        _impl->powerConfirmUntilMs = 0;
        _impl->powerConfirmStep    = 0;
    }

    if (_impl->menuOpen || _impl->menuSlide > 0.01f) {
        const float targetScroll = static_cast<float>(_impl->menuTopIdx * MENU_ROW_H);
        const float targetCurY   = static_cast<float>((_impl->menuIdx - _impl->menuTopIdx) * MENU_ROW_H);

        char selStr[48];
        _impl->formatMenuLabel(_impl->menuIdx, telem, wifi, selStr, sizeof(selStr));
        const bool useUtf8Sel = _impl->isZh() || (_impl->menuIdx == MENU_LANGUAGE);
        _impl->u8g2.setFont(useUtf8Sel ? u8g2_font_wqy12_t_gb2312 : u8g2_font_6x10_tf);
        const float targetCurW = clampf(static_cast<float>(_impl->u8g2.getUTF8Width(selStr) + 12), 48.0f, 118.0f);

        if (easeTo(_impl->menuScrollY, targetScroll, 16.0f, dt, 0.25f)) animating = true;
        if (easeTo(_impl->menuCursorY, targetCurY, 18.0f, dt, 0.25f))   animating = true;
        if (easeTo(_impl->menuCursorW, targetCurW, 16.0f, dt, 0.4f))    animating = true;
    }

    // 6c. Toast & Alert slide transitions
    const bool  toastActive = (_impl->toastUntilMs != 0 && static_cast<int32_t>(_impl->toastUntilMs - nowMs) > 0);
    const bool  toastUtf8   = _impl->isZh() || hasNonAsciiUtf8(_impl->toastMsg);
    const float targetToast = toastActive ? (toastUtf8 ? 45.0f : 49.0f) : 66.0f;
    if (!toastActive && _impl->toastUntilMs != 0) {
        _impl->toastUntilMs = 0;
    }
    if (easeTo(_impl->toastY, targetToast, 16.0f, dt, 0.25f)) {
        animating = true;
    }

    const bool  alertActive = (_impl->alertUntilMs != 0 && static_cast<int32_t>(_impl->alertUntilMs - nowMs) > 0);
    const float targetAlert = alertActive ? 14.0f : -38.0f;
    if (!alertActive && _impl->alertUntilMs != 0) {
        _impl->alertUntilMs = 0;
    }
    if (easeTo(_impl->alertY, targetAlert, 15.0f, dt, 0.25f)) {
        animating = true;
    }

    // 6d. Smooth numeric & load bar telemetry easing (real ratedPowerW scale when > 0)
    const float scaleW    = (telem.ratedPowerW > 0)
                                ? static_cast<float>(telem.ratedPowerW)
                                : choosePowerScale(std::max(telem.wout, _impl->peakWout));
    const float tgtLoad   = (telem.online && telem.powerOn && scaleW > 0.0f)
                                ? clampf(telem.wout / scaleW, 0.0f, 1.0f)
                                : 0.0f;
    if (!_impl->telemSmoothInit || !telem.online || !telem.powerOn) {
        _impl->dispVout        = telem.vout;
        _impl->dispIout        = telem.iout;
        _impl->dispWout        = telem.wout;
        _impl->dispLoadRatio   = tgtLoad;
        _impl->telemSmoothInit = telem.online;
    } else {
        const bool numAnim =
            easeTo(_impl->dispVout, telem.vout, 12.0f, dt, 0.005f) |
            easeTo(_impl->dispIout, telem.iout, 12.0f, dt, 0.01f) |
            easeTo(_impl->dispWout, telem.wout, 10.0f, dt, 0.05f) |
            easeTo(_impl->dispLoadRatio, tgtLoad, 10.0f, dt, 0.004f);
        if (numAnim && _impl->status.activePage == 0 && !_impl->menuOpen) {
            animating = true;
        }
    }

    // 6e. Time-based fan rotation on Page 2 (independent of loop FPS)
    const bool fanSpinVisible = (_impl->status.activePage == 2 && !_impl->menuOpen &&
                                 _impl->status.state == DisplayState::ACTIVE && telem.fanRpm > 50.0f);
    if (telem.fanRpm > 50.0f) {
        const float omega = clampf(telem.fanRpm / 550.0f, 1.8f, 11.0f);  // rad/s
        _impl->fanAngleRad = std::fmod(_impl->fanAngleRad + omega * dt, 6.2831853f);
    }

    // 7. Dirty detection for telemetry / network / fault changes
    const uint16_t faultMask = static_cast<uint16_t>(
        telem.activeFaults | (telem.alertOverTemp ? 0x8000u : 0u) | (telem.alertFanStall ? 0x4000u : 0u));

    if (telem.lastUpdateMs != _impl->lastTelemMs ||
        telem.online != _impl->lastOnline ||
        telem.powerOn != _impl->lastPowerOn ||
        faultMask != _impl->lastFaultMask ||
        telem.ratedPowerW != _impl->lastRatedPowerW ||
        telem.appliedFanPct != _impl->lastAppliedFanPct ||
        countdownSec != _impl->lastCountdown ||
        _impl->armState != _impl->lastArmState ||
        _impl->armCutoffRemainSec != _impl->lastArmRemain ||
        wifi.staConnected != _impl->lastStaConn ||
        wifi.apActive != _impl->lastApActive ||
        std::abs(static_cast<int>(wifi.rssi) - static_cast<int>(_impl->lastRssi)) >= 4 ||
        wifi.channel != _impl->lastChannel ||
        std::strcmp(wifi.bssid, _impl->lastBssid) != 0 ||
        mqtt.connected != _impl->lastMqttConn) {
        _impl->lastTelemMs       = telem.lastUpdateMs;
        _impl->lastOnline        = telem.online;
        _impl->lastPowerOn       = telem.powerOn;
        _impl->lastFaultMask     = faultMask;
        _impl->lastRatedPowerW   = telem.ratedPowerW;
        _impl->lastAppliedFanPct = telem.appliedFanPct;
        _impl->lastCountdown     = countdownSec;
        _impl->lastArmState      = _impl->armState;
        _impl->lastArmRemain     = _impl->armCutoffRemainSec;
        _impl->lastStaConn       = wifi.staConnected;
        _impl->lastApActive      = wifi.apActive;
        _impl->lastRssi          = wifi.rssi;
        _impl->lastChannel       = wifi.channel;
        copyStr(_impl->lastBssid, sizeof(_impl->lastBssid), wifi.bssid);
        _impl->lastMqttConn      = mqtt.connected;
        _impl->dirty             = true;
    }

    // 8. Adaptive frame cadence: immediate on button interaction, 60 FPS animating, ~12.5 FPS fan icon, 1-2 Hz idle dirty redraw
    const uint32_t elapsed = nowMs - _impl->lastDrawMs;
    const bool     hasFaultBlink = (faultMask != 0) || _impl->safetyLatched;
    bool           shouldDraw    = false;

    if (_impl->urgentRedraw) {
        shouldDraw = (elapsed >= FRAME_ANIM_MS);
    } else if (animating) {
        shouldDraw = (elapsed >= FRAME_ANIM_MS);
    } else if (fanSpinVisible) {
        shouldDraw = (elapsed >= FRAME_FAN_MS);
    } else if (_impl->dirty && elapsed >= FRAME_IDLE_MS) {
        shouldDraw = true;
    } else if (hasFaultBlink && elapsed >= FRAME_IDLE_MS) {
        shouldDraw = true;
    } else if (elapsed >= FRAME_HEARTBEAT_MS) {
        shouldDraw = true;
    }

    if (!shouldDraw) {
        return;
    }

    _impl->lastDrawMs   = nowMs;
    _impl->dirty        = false;
    _impl->urgentRedraw = false;

    // 9. Render frame into 1KB framebuffer & flush over 400kHz Hardware I2C
    const int16_t ox = ORBIT_DX[_impl->orbitIdx];
    const int16_t oy = ORBIT_DY[_impl->orbitIdx];

    _impl->u8g2.clearBuffer();
    _impl->u8g2.setDrawColor(1);
    _impl->u8g2.setFontMode(1);

    // Draw Dashboard + Status Bar whenever Settings Menu isn't fully covering screen
    if (_impl->menuSlide < 0.99f) {
        _impl->drawStatusBar(ox, oy, nowMs, telem, wifi, mqtt, countdownSec);

        const int     baseIdx = static_cast<int>(std::floor(_impl->pagePos));
        const float   frac    = _impl->pagePos - static_cast<float>(baseIdx);
        const int16_t shiftX  = static_cast<int16_t>(std::lround(-frac * static_cast<float>(DISP_W)));

        const uint8_t p0 = static_cast<uint8_t>(((baseIdx % NUM_PAGES) + NUM_PAGES) % NUM_PAGES);
        _impl->drawPageByIndex(p0, shiftX + ox, oy, telem, wifi, mqtt, countdownSec, timeSynced);

        if (std::fabs(frac) > 0.005f) {
            const uint8_t p1 = static_cast<uint8_t>((p0 + 1) % NUM_PAGES);
            _impl->drawPageByIndex(p1, shiftX + DISP_W + ox, oy, telem, wifi, mqtt, countdownSec, timeSynced);
        }
    }

    // Settings Menu Overlay
    if (_impl->menuSlide > 0.01f) {
        _impl->drawSettingsMenu(ox, oy, telem, wifi);
    }

    // Floating Alert & Toast Overlays
    _impl->drawAlertOverlay(ox, nowMs);
    _impl->drawToastOverlay(ox);

    _impl->u8g2.sendBuffer();
}

DisplayStatus DisplayUI::getStatus() const {
    RecursiveLock lock(_impl->mutex);
    return _impl->status;
}

}  // namespace mynova
