#pragma once

#include <cstdint>

#include "boards/common/battery_status.h"

// Main-task-owned reminder bookkeeping. The board alone confirms low/recovery
// using measured thresholds; this class never classifies voltage or capacity.
class LowBatteryReminder {
public:
    // The versioned NVS latch is restored before observing any voltage. A
    // boot-time normal snapshot alone must not clear a previous receipt.
    void RestorePlayed(bool played) {
        active_ = played;
        started_ = played;
        persisted_played_ = played;
        persistence_dirty_ = false;
        reading_low_ = false;
        waiting_ = false;
        if (played && ++episode_ == 0) {
            ++episode_;
        }
    }

    void Observe(const BatteryStatus& status) {
        const bool known = status.supported && status.band != BatteryBand::Unknown;
        reading_low_ = known && status.state == BatteryState::Critical;
        if (reading_low_ && !active_) {
            active_ = true;
            started_ = false;
            if (++episode_ == 0) {
                ++episode_;
            }
        } else if (known && status.recovery_confirmed &&
                   (status.state == BatteryState::Normal || status.state == BatteryState::High)) {
            active_ = false;
            started_ = false;
            persistence_dirty_ = persisted_played_;
            waiting_ = false;
        }
    }
    uint64_t PendingEpisode() const { return HasPending() && reading_low_ ? episode_ : 0; }
    bool HasPending() const { return active_ && !started_; }
    bool MarkStarted(uint64_t episode) {
        // This receipt can follow an unknown reading or user interruption.
        // Successful output is still consumed for the same active episode.
        if (!active_ || started_ || episode == 0 || episode != episode_) {
            return false;
        }
        started_ = true;
        waiting_ = false;
        persistence_dirty_ = true;
        return true;
    }

    bool NeedsPersistence() const { return persistence_dirty_; }
    bool Played() const { return active_ && started_; }
    void MarkPersisted() {
        persisted_played_ = Played();
        persistence_dirty_ = false;
    }

    // Qualification must remain continuous. Mute, stale data, a critical exit,
    // and noninterruptible work restart this wait without consuming the latch.
    bool InteractionWaitExpired(uint64_t now_ms, bool audible, bool interacting) {
        if (!PendingEpisode() || !audible || !interacting) {
            waiting_ = false;
            return false;
        }
        if (!waiting_ || now_ms < wait_started_ms_) {
            waiting_ = true;
            wait_started_ms_ = now_ms;
        }
        return now_ms - wait_started_ms_ >= 30000;
    }

private:
    uint64_t episode_ = 0;
    bool active_ = false;
    bool started_ = false;
    bool reading_low_ = false;
    bool persisted_played_ = false;
    bool persistence_dirty_ = false;
    bool waiting_ = false;
    uint64_t wait_started_ms_ = 0;
};
