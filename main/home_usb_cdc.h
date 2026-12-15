#ifndef HOME_USB_CDC_H_
#define HOME_USB_CDC_H_

#include <cstddef>
#include <cstdint>
#include <functional>

#include <freertos/FreeRTOS.h>

class HomeCdcDownloadDetector {
public:
    static constexpr uint32_t kTouchBaudRate = 1200;

    bool OnLineCodingChanged(uint32_t bit_rate) {
        baud_rate_ = bit_rate;
        return false;
    }

    bool OnLineStateChanged(bool dtr, bool /*rts*/) {
        dtr_ = dtr;
        if (!dtr_ && baud_rate_ == kTouchBaudRate && !triggered_) {
            triggered_ = true;
            return true;
        }
        return false;
    }

    void Reset() {
        baud_rate_ = 115200;
        dtr_ = false;
        triggered_ = false;
    }

    uint32_t baud_rate() const { return baud_rate_; }
    bool dtr() const { return dtr_; }
    bool triggered() const { return triggered_; }

private:
    uint32_t baud_rate_ = 115200;
    bool dtr_ = false;
    bool triggered_ = false;
};

class HomeUsbCdc {
public:
    class ConsolePauseGuard {
    public:
        ConsolePauseGuard() { HomeUsbCdc::GetInstance().SetConsolePaused(true); }
        ~ConsolePauseGuard() { HomeUsbCdc::GetInstance().SetConsolePaused(false); }
        ConsolePauseGuard(const ConsolePauseGuard&) = delete;
        ConsolePauseGuard& operator=(const ConsolePauseGuard&) = delete;
    };

    static HomeUsbCdc& GetInstance();

    bool Prepare();
    bool StartCdc(std::function<void()> on_download_requested);
    void StopConsole();

    int ReadBytes(void* dst, size_t max_len, TickType_t ticks_to_wait);
    bool WriteAll(const char* data, size_t size, int64_t deadline_us);
    void SetConsolePaused(bool paused);
    void RequestDownloadBoot();
};

#endif  // HOME_USB_CDC_H_
