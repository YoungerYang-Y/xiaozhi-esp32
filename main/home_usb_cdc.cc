#include "home_usb_cdc.h"

#include "sdkconfig.h"

#if defined(CONFIG_WAVESHARE_1_85C_HOME_USB_MSC) && CONFIG_WAVESHARE_1_85C_HOME_USB_MSC

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/semphr.h>
#include <freertos/stream_buffer.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <utility>

#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"

namespace {
constexpr char kTag[] = "HomeUsbCdc";
constexpr size_t kRxStreamCapacity = 512;

struct State {
    StreamBufferHandle_t rx_stream = nullptr;
    SemaphoreHandle_t tx_mutex = nullptr;
    std::atomic<bool> prepared{false};
    std::atomic<bool> cdc_ready{false};
    std::atomic<int> pause_depth{0};
    vprintf_like_t prev_vprintf = nullptr;
    HomeCdcDownloadDetector download_detector;
    std::function<void()> on_download_requested;
};

State g_state;

int CdcLogVprintf(const char* fmt, va_list args) {
    char buf[256];
    va_list copy;
    va_copy(copy, args);
    const int formatted_len = vsnprintf(buf, sizeof(buf), fmt, copy);
    va_end(copy);

    const int ret = g_state.prev_vprintf ? g_state.prev_vprintf(fmt, args) : vprintf(fmt, args);

    if (formatted_len > 0 && g_state.cdc_ready.load() && g_state.pause_depth.load() == 0 &&
        g_state.tx_mutex != nullptr && tud_mounted()) {
        // Non-blocking try-lock so real-time audio/network tasks never stall on USB I/O.
        if (xSemaphoreTake(g_state.tx_mutex, 0) == pdTRUE) {
            if (g_state.cdc_ready.load() && g_state.pause_depth.load() == 0 && tud_mounted()) {
                const size_t to_send =
                    std::min<size_t>(static_cast<size_t>(formatted_len), sizeof(buf) - 1);
                tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0,
                                           reinterpret_cast<const uint8_t*>(buf), to_send);
                tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
            }
            xSemaphoreGive(g_state.tx_mutex);
        }
    }
    return ret;
}

void OnCdcRx(int itf, cdcacm_event_t* /*event*/) {
    if (!g_state.rx_stream) {
        return;
    }
    uint8_t buf[64];
    for (;;) {
        size_t rx_size = 0;
        esp_err_t err = tinyusb_cdcacm_read(static_cast<tinyusb_cdcacm_itf_t>(itf), buf, sizeof(buf),
                                            &rx_size);
        if (err != ESP_OK || rx_size == 0) {
            break;
        }
        xStreamBufferSend(g_state.rx_stream, buf, rx_size, 0);
    }
}

void OnCdcLineCodingChanged(int /*itf*/, cdcacm_event_t* event) {
    if (!event || !event->line_coding_changed_data.p_line_coding) {
        return;
    }
    const uint32_t bit_rate = event->line_coding_changed_data.p_line_coding->bit_rate;
    if (g_state.download_detector.OnLineCodingChanged(bit_rate) && g_state.on_download_requested) {
        g_state.on_download_requested();
    }
}

void OnCdcLineStateChanged(int /*itf*/, cdcacm_event_t* event) {
    if (!event) {
        return;
    }
    const bool dtr = event->line_state_changed_data.dtr;
    const bool rts = event->line_state_changed_data.rts;
    if (g_state.download_detector.OnLineStateChanged(dtr, rts) && g_state.on_download_requested) {
        g_state.on_download_requested();
    }
}
}  // namespace

HomeUsbCdc& HomeUsbCdc::GetInstance() {
    static HomeUsbCdc instance;
    return instance;
}

bool HomeUsbCdc::Prepare() {
    if (g_state.prepared.load()) {
        return true;
    }
    if (!g_state.tx_mutex) {
        g_state.tx_mutex = xSemaphoreCreateMutex();
        if (!g_state.tx_mutex) {
            return false;
        }
    }
    if (!g_state.rx_stream) {
        g_state.rx_stream = xStreamBufferCreate(kRxStreamCapacity, 1);
        if (!g_state.rx_stream) {
            return false;
        }
    }
    g_state.prepared.store(true);
    return true;
}

bool HomeUsbCdc::StartCdc(std::function<void()> on_download_requested) {
    if (!Prepare()) {
        return false;
    }
    g_state.on_download_requested = std::move(on_download_requested);
    g_state.download_detector.Reset();

    tinyusb_config_cdcacm_t acm_cfg = {};
    acm_cfg.cdc_port = TINYUSB_CDC_ACM_0;
    acm_cfg.callback_rx = &OnCdcRx;
    acm_cfg.callback_rx_wanted_char = nullptr;
    acm_cfg.callback_line_state_changed = &OnCdcLineStateChanged;
    acm_cfg.callback_line_coding_changed = &OnCdcLineCodingChanged;

    esp_err_t err = tinyusb_cdcacm_init(&acm_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "tinyusb_cdcacm_init failed: %s", esp_err_to_name(err));
        return false;
    }
    g_state.cdc_ready.store(true);

    if (!g_state.prev_vprintf) {
        g_state.prev_vprintf = esp_log_set_vprintf(&CdcLogVprintf);
    }
    return true;
}

void HomeUsbCdc::StopConsole() {
    g_state.pause_depth.fetch_add(1);
    g_state.cdc_ready.store(false);
    if (g_state.tx_mutex) {
        if (xSemaphoreTake(g_state.tx_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            xSemaphoreGive(g_state.tx_mutex);
        }
    }
    if (g_state.prev_vprintf) {
        esp_log_set_vprintf(g_state.prev_vprintf);
        g_state.prev_vprintf = nullptr;
    }
}

int HomeUsbCdc::ReadBytes(void* dst, size_t max_len, TickType_t ticks_to_wait) {
    if (!g_state.rx_stream || !dst || max_len == 0) {
        vTaskDelay(ticks_to_wait);
        return 0;
    }
    return static_cast<int>(xStreamBufferReceive(g_state.rx_stream, dst, max_len, ticks_to_wait));
}

bool HomeUsbCdc::WriteAll(const char* data, size_t size, int64_t deadline_us) {
    if (!g_state.cdc_ready.load() || !data || !g_state.tx_mutex) {
        return false;
    }
    const int64_t wait_us = deadline_us - esp_timer_get_time();
    if (wait_us <= 0) {
        return false;
    }
    const TickType_t wait_ticks = pdMS_TO_TICKS(static_cast<uint32_t>(
        std::min<int64_t>(wait_us / 1000 + 1, 10000)));
    if (xSemaphoreTake(g_state.tx_mutex, wait_ticks) != pdTRUE) {
        return false;
    }
    // Intentionally do not gate on DTR (tud_cdc_n_connected) because
    // scripts/export_home_logs.py opens native USB serial with dtr=False.
    while (size > 0 && esp_timer_get_time() < deadline_us && g_state.cdc_ready.load()) {
        if (!tud_mounted()) {
            vTaskDelay(1);
            continue;
        }
        const size_t queued = tinyusb_cdcacm_write_queue(
            TINYUSB_CDC_ACM_0, reinterpret_cast<const uint8_t*>(data), size);
        if (queued > 0) {
            data += queued;
            size -= queued;
            tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
        } else {
            tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
            vTaskDelay(1);
        }
    }
    if (size == 0) {
        tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
    }
    xSemaphoreGive(g_state.tx_mutex);
    return size == 0;
}

void HomeUsbCdc::SetConsolePaused(bool paused) {
    if (paused) {
        g_state.pause_depth.fetch_add(1);
        // Barrier: wait for any in-flight CdcLogVprintf write to finish before returning.
        if (g_state.tx_mutex && xSemaphoreTake(g_state.tx_mutex, portMAX_DELAY) == pdTRUE) {
            xSemaphoreGive(g_state.tx_mutex);
        }
    } else {
        int current = g_state.pause_depth.load();
        while (current > 0 && !g_state.pause_depth.compare_exchange_weak(current, current - 1)) {
        }
    }
}

void HomeUsbCdc::RequestDownloadBoot() {
    if (g_state.on_download_requested) {
        g_state.on_download_requested();
    }
}

#endif  // CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
