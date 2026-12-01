#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>

// 每个传输通道独立持有；回调保留原对象，不把迟到数据记到新通道。
// 计数从通道创建起累计，TTS 快照可差分；只表示端侧 API 边界。
class TransportAudioDiagnostics {
public:
    enum Counter {
        RawAudio,
        Delivered,
        FormatRejected,
        SequenceRejected,
        SequenceGap,
        DecryptRejected,
        OldChannel,
        NoConsumer,
        ProbeReceived,
        ProbeOldChannel,
        ControlOldSession,
        CounterCount
    };
    struct Snapshot {
        uint64_t channel = 0;
        const char* transport = "";
        uint32_t round = 0;
        uint32_t counts[CounterCount]{};
        uint32_t uplink_ok = 0, uplink_failed = 0;
        int64_t base_ms = 0, first_raw_ms = -1, first_uplink_ms = -1;
        int64_t detect_begin_ms = -1, detect_end_ms = -1;
        int64_t first_tts_ms = -1, tts_start_ms = -1, tts_stop_ms = -1;
        bool detect_ok = false;
    };
    using Reporter = std::function<void(const Snapshot&, const char*)>;
    using Clock = int64_t (*)();

    TransportAudioDiagnostics(uint64_t channel, const char* transport, Clock clock, Reporter report)
        : clock_(clock), reporter_(std::move(report)) {
        state_.channel = channel;
        state_.transport = transport;
        state_.base_ms = clock_() / 1000;
    }
    ~TransportAudioDiagnostics() { Report("retired"); }

    void Count(Counter counter) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++state_.counts[counter];
        if (counter == RawAudio && state_.first_raw_ms < 0) {
            state_.first_raw_ms = Now();
            Emit("raw_first");
        }
    }
    void Uplink(bool sent) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sent) {
            ++state_.uplink_ok;
            if (state_.first_uplink_ms < 0) {
                state_.first_uplink_ms = Now();
                Emit("up_first");
            }
        } else {
            ++state_.uplink_failed;
        }
    }
    void DetectBegin() {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.detect_begin_ms = Now();
        state_.detect_end_ms = -1;
        state_.detect_ok = false;
    }
    void DetectEnd(bool sent) {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.detect_end_ms = Now();
        state_.detect_ok = sent;
        Emit("detect");
    }
    void Tts(bool start) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (start) {
            ++state_.round;
            state_.tts_start_ms = Now();
            state_.tts_stop_ms = -1;
            if (state_.first_tts_ms < 0) {
                state_.first_tts_ms = state_.tts_start_ms;
            }
        } else {
            state_.tts_stop_ms = Now();
        }
        Emit(start ? "tts_start" : "tts_stop");
    }

private:
    Snapshot state_;
    std::mutex mutex_;
    Clock clock_;
    Reporter reporter_;

    int64_t Now() const { return clock_() / 1000 - state_.base_ms; }
    void Emit(const char* reason) {
        // 只可零等待写本地日志，不可重入诊断或协议对象。
        if (reporter_) {
            reporter_(state_, reason);
        }
    }
    void Report(const char* reason) {
        std::lock_guard<std::mutex> lock(mutex_);
        Emit(reason);
    }
};
