#pragma once

#include <cstdint>
#include <string_view>

// Explicitly selected HOME events only. Never hook ESP_LOG or pass raw network
// packets, credentials, or microphone data to Record(). Singleton lifetime.
class HomeLocalLog {
public:
    struct Stats {
        uint32_t dropped;
        uint32_t truncated;
        uint32_t write_failures;
        uint32_t recovered_tails;
        uint32_t invalid_segments;
        uint32_t export_failures;
        bool ready;
    };
    static HomeLocalLog& GetInstance();
    // Starts background recovery and USB Serial/JTAG command processing.
    // Success means workers started; GetStats().ready confirms media recovery.
    bool Start();
    // Task context only, zero-wait bounded queue. Identifiers must fit 31/23
    // ASCII characters; text is capped at 512 UTF-8 bytes with truncation counted.
    bool Record(const char* event, const char* source, uint64_t interaction,
                std::string_view text = {});
    // Only set true after the application has evidence its wall clock is valid.
    // Earlier events retain unix_ms=null; dates never control retention.
    void SetTimeReliable(bool reliable);
    Stats GetStats() const;

private:
    HomeLocalLog() = default;
};
