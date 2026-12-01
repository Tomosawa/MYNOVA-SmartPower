#pragma once

#include <Arduino.h>
#include <Print.h>
#include <cstddef>
#include <cstdint>

namespace mynova {

struct CrashSummary {
    bool     hasCrash        = false;
    bool     valid           = false;
    uint32_t imageAddr       = 0;
    uint32_t imageSize       = 0;
    char     taskName[20]    = "";
    uint32_t excPc           = 0;
    uint32_t excCause        = 0;
    uint32_t excVaddr        = 0;
    char     elfSha256[68]   = "";
    char     panicReason[160]= "";
    bool     btCorrupted     = false;
    uint8_t  btDepth         = 0;
    uint32_t bt[16]          = {};
};

class LogBuffer {
public:
    static constexpr size_t RING_CAPACITY = 12288;  // 12 KB static ring buffer (~200 log lines)

    // Initialize Serial + install ESP-IDF esp_log vprintf tee hook.
    static void begin(unsigned long baud = 115200);

    // Append raw bytes into the thread-safe ring buffer (strips CR / ANSI CSI escapes, adds uptime prefix).
    static void append(const uint8_t* data, size_t len);

    // Clear buffered runtime console text (keeps monotonic cursor so incremental pollers stay synced).
    static void clear();

    // Read full or incremental console snapshot safely without holding locks during heap allocation.
    static void snapshot(uint32_t sinceCursor,
                         bool hasSince,
                         String& outText,
                         uint32_t& outCursor,
                         bool& outTruncated,
                         size_t maxBytes = RING_CAPACITY);

    // Inspect flash coredump partition once at boot (Core 1) and cache parsed CrashSummary in RAM.
    static void refreshCrashSummary();

    // Fast lock-safe snapshot of cached CrashSummary (zero flash I/O; safe for Core 0 HTTP handlers).
    static CrashSummary getCrashSummary();

    // Erase flash coredump partition and clear cached CrashSummary.
    static bool eraseCrashDump();
};

// Tee stream that mirrors all application prints to both UART Serial and LogBuffer.
class ConsolePrint : public Print {
public:
    void   begin(unsigned long baud = 115200) { LogBuffer::begin(baud); }
    size_t write(uint8_t b) override;
    size_t write(const uint8_t* buf, size_t size) override;
    void   flush() override;
};

extern ConsolePrint Console;

}  // namespace mynova
