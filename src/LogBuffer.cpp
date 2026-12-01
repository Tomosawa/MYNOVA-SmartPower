#include "LogBuffer.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>

#include <esp_core_dump.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>

namespace mynova {

namespace {

portMUX_TYPE      s_ringMux       = portMUX_INITIALIZER_UNLOCKED;
char              s_ring[LogBuffer::RING_CAPACITY] = {};
size_t            s_head          = 0;
size_t            s_used          = 0;
uint32_t          s_seq           = 0;
bool              s_atLineStart   = true;
bool              s_inAnsiEsc     = false;
uint8_t           s_ansiLen       = 0;
bool              s_hookInstalled = false;
vprintf_like_t    s_origVprintf   = nullptr;

portMUX_TYPE      s_crashMux      = portMUX_INITIALIZER_UNLOCKED;
CrashSummary      s_crashSummary{};

inline void ringPushByteLocked(char c) {
    s_ring[s_head] = c;
    s_head = (s_head + 1u) % LogBuffer::RING_CAPACITY;
    if (s_used < LogBuffer::RING_CAPACITY) {
        ++s_used;
    }
    ++s_seq;
}

inline void ringPushBytesLocked(const char* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        ringPushByteLocked(p[i]);
    }
}

void formatUptimePrefix(char* out, size_t outSize) {
    const int64_t us    = esp_timer_get_time();
    const uint32_t decs = (us > 0) ? static_cast<uint32_t>(us / 100000LL) : 0u;
    const uint32_t sec  = decs / 10u;
    const uint32_t tent = decs % 10u;
    std::snprintf(out, outSize, "[%4lu.%u] ",
                  static_cast<unsigned long>(sec),
                  static_cast<unsigned>(tent));
}

// Keep 256-byte formatting buffer out of s_origVprintf's stack frame on tight ESP-IDF tasks.
__attribute__((noinline)) void captureEspLogFormatted(const char* fmt, va_list args) {
    char buf[256];
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
    if (n <= 0) return;

    size_t outLen = std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1u);
    if (n >= static_cast<int>(sizeof(buf))) {
        // Truncated >=256B log: trim any sliced trailing ANSI ESC sequence and terminate cleanly with '\n'
        const size_t scanStart = (outLen > 8u) ? (outLen - 8u) : 0u;
        for (size_t i = scanStart; i < outLen; ++i) {
            if (static_cast<unsigned char>(buf[i]) == 0x1Bu) {
                outLen = i;
                break;
            }
        }
        if (outLen == sizeof(buf) - 1u) {
            buf[outLen - 1u] = '\n';
        } else {
            buf[outLen++] = '\n';
        }
    }
    LogBuffer::append(reinterpret_cast<const uint8_t*>(buf), outLen);
}

int espLogVprintfHook(const char* fmt, va_list args) {
    int ret = 0;
    if (s_origVprintf) {
        va_list copy;
        va_copy(copy, args);
        ret = s_origVprintf(fmt, copy);
        va_end(copy);
    }
    captureEspLogFormatted(fmt, args);
    return ret;
}

}  // namespace

ConsolePrint Console;

void LogBuffer::begin(unsigned long baud) {
    Serial.begin(baud);
    if (!s_hookInstalled) {
        s_origVprintf   = esp_log_set_vprintf(&espLogVprintfHook);
        s_hookInstalled = true;
    }
}

void LogBuffer::append(const uint8_t* data, size_t len) {
    if (!data || len == 0) return;

    char prefix[20] = "";
    bool prefixPrepared = false;

    portENTER_CRITICAL(&s_ringMux);
    for (size_t i = 0; i < len; ++i) {
        const unsigned char ch = data[i];

        // Filter bounded ANSI CSI color escape sequences (e.g. "\x1b[0;31m") from ESP-IDF logs
        if (s_inAnsiEsc) {
            ++s_ansiLen;
            if (ch == '\n') {
                s_inAnsiEsc = false;
                s_ansiLen   = 0;
            } else if (s_ansiLen == 1u) {
                // Only CSI sequences ('[') stay in escape mode; any other byte exits cleanly
                if (ch != '[') {
                    s_inAnsiEsc = false;
                    s_ansiLen   = 0;
                }
                continue;
            } else if ((ch >= '@' && ch <= '~') || s_ansiLen >= 16u) {
                s_inAnsiEsc = false;
                s_ansiLen   = 0;
                continue;
            } else if ((ch >= '0' && ch <= '?') || (ch >= ' ' && ch <= '/')) {
                continue;
            } else {
                // Unexpected non-CSI byte: abort escape mode and emit this byte normally
                s_inAnsiEsc = false;
                s_ansiLen   = 0;
            }
        }
        if (ch == 0x1Bu) {
            s_inAnsiEsc = true;
            s_ansiLen   = 0;
            continue;
        }
        if (ch == '\r' || ch == '\0') {
            continue;
        }

        if (ch == '\n') {
            ringPushByteLocked('\n');
            s_atLineStart = true;
            continue;
        }

        if (s_atLineStart) {
            if (!prefixPrepared) {
                portEXIT_CRITICAL(&s_ringMux);
                formatUptimePrefix(prefix, sizeof(prefix));
                prefixPrepared = true;
                portENTER_CRITICAL(&s_ringMux);
            }
            if (s_atLineStart) {
                ringPushBytesLocked(prefix, std::strlen(prefix));
                s_atLineStart = false;
            }
        }
        ringPushByteLocked(static_cast<char>(ch));
    }
    portEXIT_CRITICAL(&s_ringMux);
}

void LogBuffer::clear() {
    portENTER_CRITICAL(&s_ringMux);
    s_used        = 0;
    ++s_seq;  // Advance cursor so pollers holding prior sinceCursor observe truncated=true
    s_atLineStart = true;
    s_inAnsiEsc   = false;
    s_ansiLen     = 0;
    portEXIT_CRITICAL(&s_ringMux);
}

void LogBuffer::snapshot(uint32_t sinceCursor,
                         bool hasSince,
                         String& outText,
                         uint32_t& outCursor,
                         bool& outTruncated,
                         size_t maxBytes) {
    outText      = "";
    outTruncated = false;

    const size_t cap = std::min<size_t>(std::max<size_t>(maxBytes, 256u), RING_CAPACITY);

    // Fast path: check under spinlock first so idle incremental polls do ZERO heap allocation
    size_t estCopy = 0;
    portENTER_CRITICAL(&s_ringMux);
    outCursor = s_seq;
    const uint32_t estDelta = hasSince ? static_cast<uint32_t>(s_seq - sinceCursor)
                                       : static_cast<uint32_t>(s_used);
    if (!hasSince) {
        estCopy = s_used;
    } else if (estDelta > s_used) {
        estCopy      = s_used;
        outTruncated = true;
    } else {
        estCopy = static_cast<size_t>(estDelta);
    }
    portEXIT_CRITICAL(&s_ringMux);

    if (estCopy == 0) {
        return;
    }

    const size_t allocSize = std::min<size_t>(cap, estCopy + 256u);
    std::unique_ptr<char[]> tmp(new (std::nothrow) char[allocSize]);
    if (!tmp) {
        return;
    }

    size_t toCopy      = 0;
    bool   wrappedFull = false;
    portENTER_CRITICAL(&s_ringMux);
    outCursor = s_seq;
    const uint32_t delta = hasSince ? static_cast<uint32_t>(s_seq - sinceCursor)
                                    : static_cast<uint32_t>(s_used);
    if (!hasSince) {
        toCopy       = s_used;
        outTruncated = false;
        wrappedFull  = (s_used == RING_CAPACITY);
    } else if (delta > s_used) {
        toCopy       = s_used;
        outTruncated = true;
        wrappedFull  = (s_used == RING_CAPACITY);
    } else {
        toCopy       = static_cast<size_t>(delta);
        outTruncated = false;
    }

    if (toCopy > allocSize) {
        toCopy       = allocSize;
        outTruncated = true;
        wrappedFull  = true;
    }

    if (toCopy > 0) {
        const size_t start = (s_head + RING_CAPACITY - toCopy) % RING_CAPACITY;
        const size_t first = std::min(toCopy, RING_CAPACITY - start);
        std::memcpy(tmp.get(), s_ring + start, first);
        if (toCopy > first) {
            std::memcpy(tmp.get() + first, s_ring, toCopy - first);
        }
    }
    portEXIT_CRITICAL(&s_ringMux);

    if (toCopy == 0) {
        return;
    }

    // Drop a chopped partial leading line when returning from a wrapped ring buffer
    size_t skip = 0;
    if (wrappedFull) {
        for (size_t i = 0; i < toCopy; ++i) {
            if (tmp[i] == '\n') {
                skip = i + 1u;
                break;
            }
        }
    }
    if (skip < toCopy) {
        outText.reserve(toCopy - skip + 1u);
        outText.concat(tmp.get() + skip, toCopy - skip);
    }
}

void LogBuffer::refreshCrashSummary() {
    CrashSummary cs{};

#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
    const esp_err_t chkErr = esp_core_dump_image_check();
    if (chkErr == ESP_OK) {
        cs.hasCrash = true;
        cs.valid    = true;

        size_t addr = 0;
        size_t size = 0;
        if (esp_core_dump_image_get(&addr, &size) == ESP_OK) {
            cs.imageAddr = static_cast<uint32_t>(addr);
            cs.imageSize = static_cast<uint32_t>(size);
        }

        std::unique_ptr<esp_core_dump_summary_t> sum(new (std::nothrow) esp_core_dump_summary_t{});
        if (sum && esp_core_dump_get_summary(sum.get()) == ESP_OK) {
            std::snprintf(cs.taskName, sizeof(cs.taskName), "%.*s",
                          static_cast<int>(sizeof(sum->exc_task)), sum->exc_task);
            cs.excPc       = sum->exc_pc;
            cs.excCause    = sum->ex_info.exc_cause;
            cs.excVaddr    = sum->ex_info.exc_vaddr;
            cs.btCorrupted = sum->exc_bt_info.corrupted;
            cs.btDepth     = static_cast<uint8_t>(std::min<uint32_t>(sum->exc_bt_info.depth, 16u));
            for (uint8_t i = 0; i < cs.btDepth; ++i) {
                cs.bt[i] = sum->exc_bt_info.bt[i];
            }
            const size_t shaCopy = std::min(sizeof(cs.elfSha256) - 1u, sizeof(sum->app_elf_sha256));
            std::memcpy(cs.elfSha256, sum->app_elf_sha256, shaCopy);
            cs.elfSha256[shaCopy] = '\0';
        }

        char reason[sizeof(cs.panicReason)] = "";
        if (esp_core_dump_get_panic_reason(reason, sizeof(reason)) == ESP_OK) {
            std::snprintf(cs.panicReason, sizeof(cs.panicReason), "%s", reason);
        }
    } else if (chkErr != ESP_ERR_NOT_FOUND) {
        // CoreDump partition has non-empty but invalid/corrupted data
        size_t addr = 0;
        size_t size = 0;
        if (esp_core_dump_image_get(&addr, &size) == ESP_OK && size > 0) {
            cs.hasCrash  = true;
            cs.valid     = false;
            cs.imageAddr = static_cast<uint32_t>(addr);
            cs.imageSize = static_cast<uint32_t>(size);
            std::snprintf(cs.panicReason, sizeof(cs.panicReason),
                          "CoreDump present but checksum/format invalid (err=%d)",
                          static_cast<int>(chkErr));
        }
    }
#endif

    portENTER_CRITICAL(&s_crashMux);
    s_crashSummary = cs;
    portEXIT_CRITICAL(&s_crashMux);
}

CrashSummary LogBuffer::getCrashSummary() {
    CrashSummary out{};
    portENTER_CRITICAL(&s_crashMux);
    out = s_crashSummary;
    portEXIT_CRITICAL(&s_crashMux);
    return out;
}

bool LogBuffer::eraseCrashDump() {
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
    const esp_err_t err = esp_core_dump_image_erase();
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        return false;
    }
    CrashSummary empty{};
    portENTER_CRITICAL(&s_crashMux);
    s_crashSummary = empty;
    portEXIT_CRITICAL(&s_crashMux);
    return true;
#else
    return false;
#endif
}

size_t ConsolePrint::write(uint8_t b) {
    LogBuffer::append(&b, 1u);
    return Serial.write(b);
}

size_t ConsolePrint::write(const uint8_t* buf, size_t size) {
    if (!buf || size == 0) return 0;
    LogBuffer::append(buf, size);
    return Serial.write(buf, size);
}

void ConsolePrint::flush() {
    Serial.flush();
}

}  // namespace mynova
