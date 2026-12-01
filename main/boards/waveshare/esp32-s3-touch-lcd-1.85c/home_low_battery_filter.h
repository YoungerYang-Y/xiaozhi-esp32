#ifndef HOME_LOW_BATTERY_FILTER_H
#define HOME_LOW_BATTERY_FILTER_H

#include <cstdint>

#include "battery_status.h"
#include "home_battery_calibration.h"

// Consumes only fresh, valid filtered samples. GetState is a snapshot and never
// advances either dwell timer. Invalidation clears dwell while preserving a
// previously confirmed low latch.
class HomeLowBatteryFilter {
public:
    explicit constexpr HomeLowBatteryFilter(
        HomeBatteryCalibration calibration = kHomeBatteryCalibration, bool feature_enabled = false)
        : calibration_(calibration), enabled_(feature_enabled && calibration.IsValid()) {}

    constexpr bool IsEnabled() const { return enabled_; }

    void Invalidate() {
        entering_low_ = false;
        recovering_ = false;
        has_sample_time_ = false;
        entering_critical_ = exiting_critical_ = false;
        recovery_confirmed_ = false;
        if (!low_latched_) {
            state_ = BatteryState::Unknown;
        }
    }

    void Observe(int millivolts, int64_t now_us) {
        if (!enabled_) {
            state_ = BatteryState::Unclassified;
            return;
        }
        if (has_sample_time_ &&
            (now_us < last_sample_us_ || now_us - last_sample_us_ >= kMaximumSampleGapUs)) {
            entering_low_ = false;
            recovering_ = false;
            entering_critical_ = exiting_critical_ = false;
            recovery_confirmed_ = false;
        }
        has_sample_time_ = true;
        last_sample_us_ = now_us;

        // Recovery is confirmed at boot too: persistent reminder latches may
        // only be cleared after this complete fresh-sample dwell.
        if (millivolts >= calibration_.recovery_mv) {
            if (!recovering_) {
                recovering_ = true;
                recovery_started_us_ = now_us;
            }
            recovery_confirmed_ =
                ElapsedAtLeast(now_us, recovery_started_us_, calibration_.recover_normal_ms);
        } else {
            recovering_ = false;
            recovery_confirmed_ = false;
        }
        if (low_latched_) {
            entering_low_ = false;
            if (recovery_confirmed_) {
                low_latched_ = critical_latched_ = false;
                entering_critical_ = exiting_critical_ = false;
                state_ = BatteryState::Normal;
                return;
            }
            ObserveCritical(millivolts, now_us);
            state_ = critical_latched_ ? BatteryState::Critical : BatteryState::Low;
            return;
        }

        if (millivolts >= calibration_.low_mv) {
            entering_low_ = false;
            state_ = BatteryState::Normal;
            return;
        }
        if (!entering_low_) {
            entering_low_ = true;
            low_started_us_ = now_us;
        }
        if (ElapsedAtLeast(now_us, low_started_us_, calibration_.enter_low_ms)) {
            low_latched_ = true;
            entering_low_ = false;
            ObserveCritical(millivolts, now_us);
            state_ = critical_latched_ ? BatteryState::Critical : BatteryState::Low;
            return;
        }
        state_ = BatteryState::Normal;
    }

    bool RecoveryConfirmed() const { return recovery_confirmed_; }

    BatteryState GetState(int64_t now_us) {
        if (!enabled_) {
            return BatteryState::Unclassified;
        }
        if (has_sample_time_ &&
            (now_us < last_sample_us_ || now_us - last_sample_us_ >= kMaximumSampleGapUs)) {
            Invalidate();
        }
        return state_;
    }

private:
    static constexpr int64_t kMaximumSampleGapUs = 3000000;
    HomeBatteryCalibration calibration_;
    bool enabled_ = false;
    bool low_latched_ = false;
    bool critical_latched_ = false;
    bool entering_critical_ = false;
    bool exiting_critical_ = false;
    bool recovery_confirmed_ = false;
    int64_t critical_started_us_ = 0;
    int64_t critical_exit_started_us_ = 0;
    BatteryState state_ = BatteryState::Unknown;
    bool entering_low_ = false;
    bool recovering_ = false;
    bool has_sample_time_ = false;
    int64_t last_sample_us_ = 0;
    int64_t low_started_us_ = 0;
    int64_t recovery_started_us_ = 0;

    void ObserveCritical(int millivolts, int64_t now_us) {
        if (critical_latched_) {
            entering_critical_ = false;
            if (millivolts < calibration_.critical_exit_mv) {
                exiting_critical_ = false;
            } else {
                if (!exiting_critical_) {
                    exiting_critical_ = true;
                    critical_exit_started_us_ = now_us;
                }
                if (ElapsedAtLeast(now_us, critical_exit_started_us_, calibration_.exit_critical_ms)) {
                    critical_latched_ = false;
                    exiting_critical_ = false;
                }
            }
        } else {
            exiting_critical_ = false;
            if (millivolts >= calibration_.critical_mv) {
                entering_critical_ = false;
            } else {
                if (!entering_critical_) {
                    entering_critical_ = true;
                    critical_started_us_ = now_us;
                }
                if (ElapsedAtLeast(now_us, critical_started_us_, calibration_.enter_critical_ms)) {
                    critical_latched_ = true;
                    entering_critical_ = false;
                }
            }
        }
    }

    static bool ElapsedAtLeast(int64_t now_us, int64_t start_us, uint32_t duration_ms) {
        return now_us >= start_us && now_us - start_us >= static_cast<int64_t>(duration_ms) * 1000;
    }
};

#endif
