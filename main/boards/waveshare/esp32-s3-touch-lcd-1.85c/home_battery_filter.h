#ifndef HOME_BATTERY_FILTER_H
#define HOME_BATTERY_FILTER_H

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include "battery_status.h"
#include "home_battery_calibration.h"
#include "home_low_battery_filter.h"

class HomeBatteryFilter {
public:
    static constexpr size_t kWindowSize = 5;
    static constexpr int64_t kStaleUs = 3000000;
    static constexpr int kMinimumMv = 2500;
    static constexpr int kMaximumMv = 4400;

    // Approximate display bands based on reference single-cell LiPo curves.
    // These do not estimate capacity or enable the calibrated speech policy.
    static constexpr int kOneToTwoMv = 3500;
    static constexpr int kTwoToThreeMv = 3900;
    static constexpr int kHysteresisMv = 30;
    static constexpr uint32_t kBandConfirmMs = 3000;

    explicit HomeBatteryFilter(HomeBatteryCalibration calibration = kHomeBatteryCalibration,
                               bool low_battery_alerts_enabled = false)
        : calibration_(calibration),
          calibrated_(low_battery_alerts_enabled && calibration.IsValid()),
          low_battery_(calibration, low_battery_alerts_enabled) {}

    void Invalidate() {
        count_ = 0;
        next_ = 0;
        median_mv_ = 0;
        band_ = BatteryBand::Unknown;
        pending_band_ = BatteryBand::Unknown;
        low_battery_.Invalidate();
    }

    void AddSample(int millivolts, int64_t now_us) {
        Expire(now_us);
        if (millivolts < kMinimumMv || millivolts > kMaximumMv) {
            Invalidate();
            return;
        }
        samples_[next_] = millivolts;
        next_ = (next_ + 1) % kWindowSize;
        if (count_ < kWindowSize) {
            ++count_;
        }
        last_valid_us_ = now_us;
        if (count_ == kWindowSize) {
            auto sorted = samples_;
            std::sort(sorted.begin(), sorted.end());
            median_mv_ = sorted[kWindowSize / 2];
            const auto candidate = Classify(median_mv_);
            // Initial normal/high readings can be displayed immediately after
            // the median is complete; entering red always needs confirmation.
            if (candidate == band_ || (!calibrated_ && band_ == BatteryBand::Unknown &&
                                      candidate != BatteryBand::OneBar)) {
                band_ = candidate;
                pending_band_ = BatteryBand::Unknown;
            } else {
                if (candidate != pending_band_) {
                    pending_band_ = candidate;
                    band_started_us_ = now_us;
                }
                const auto confirm_ms = calibrated_ ? calibration_.band_confirm_ms : kBandConfirmMs;
                if (now_us - band_started_us_ >= static_cast<int64_t>(confirm_ms) * 1000) {
                    band_ = candidate;
                    pending_band_ = BatteryBand::Unknown;
                }
            }
            low_battery_.Observe(median_mv_, now_us);
        }
    }

    // This also discards stale partial windows. A task that stops sampling
    // cannot leave either a displayed band or four old recovery samples alive.
    BatteryStatus GetStatus(int64_t now_us) {
        Expire(now_us);
        auto state = BatteryState::Unknown;
        if (count_ == kWindowSize) {
            state = low_battery_.IsEnabled() ? low_battery_.GetState(now_us)
                                            : BatteryState::Unclassified;
        }
        if (state == BatteryState::Normal && band_ == BatteryBand::ThreeBars) {
            state = BatteryState::High;
        }
        return {true, state, band_, count_ == kWindowSize && low_battery_.RecoveryConfirmed()};
    }

    int GetMedianMillivolts() const { return median_mv_; }

private:
    std::array<int, kWindowSize> samples_{};
    size_t count_ = 0;
    size_t next_ = 0;
    int64_t last_valid_us_ = 0;
    int median_mv_ = 0;
    BatteryBand band_ = BatteryBand::Unknown;
    BatteryBand pending_band_ = BatteryBand::Unknown;
    int64_t band_started_us_ = 0;
    HomeBatteryCalibration calibration_;
    bool calibrated_ = false;
    HomeLowBatteryFilter low_battery_;

    void Expire(int64_t now_us) {
        if (count_ && (now_us < last_valid_us_ || now_us - last_valid_us_ >= kStaleUs)) {
            Invalidate();
        }
    }

    BatteryBand Classify(int millivolts) const {
        if (!calibrated_) {
            // Enter red below 3.50V, recover at 3.53V; enter green at
            // 3.90V, leave at 3.87V. Retain the current band in between.
            if (band_ == BatteryBand::OneBar && millivolts < kOneToTwoMv + kHysteresisMv) {
                return BatteryBand::OneBar;
            }
            if (band_ == BatteryBand::ThreeBars && millivolts > kTwoToThreeMv - kHysteresisMv) {
                return BatteryBand::ThreeBars;
            }
            return millivolts < kOneToTwoMv ? BatteryBand::OneBar
                   : millivolts < kTwoToThreeMv ? BatteryBand::TwoBars : BatteryBand::ThreeBars;
        }
        const int one_to_two = calibrated_ ? calibration_.one_to_two_mv : kOneToTwoMv;
        const int two_to_three = calibrated_ ? calibration_.two_to_three_mv : kTwoToThreeMv;
        const int hysteresis = calibrated_ ? calibration_.band_hysteresis_mv : kHysteresisMv;
        switch (band_) {
            case BatteryBand::OneBar:
                if (millivolts >= two_to_three + hysteresis) {
                    return BatteryBand::ThreeBars;
                }
                return millivolts >= one_to_two + hysteresis ? BatteryBand::TwoBars
                                                             : BatteryBand::OneBar;
            case BatteryBand::TwoBars:
                if (millivolts <= one_to_two - hysteresis) {
                    return BatteryBand::OneBar;
                }
                return millivolts >= two_to_three + hysteresis ? BatteryBand::ThreeBars
                                                               : BatteryBand::TwoBars;
            case BatteryBand::ThreeBars:
                if (millivolts <= one_to_two - hysteresis) {
                    return BatteryBand::OneBar;
                }
                return millivolts <= two_to_three - hysteresis ? BatteryBand::TwoBars
                                                               : BatteryBand::ThreeBars;
            default:
                if (millivolts < one_to_two) {
                    return BatteryBand::OneBar;
                }
                return millivolts < two_to_three ? BatteryBand::TwoBars : BatteryBand::ThreeBars;
        }
    }
};

#endif
