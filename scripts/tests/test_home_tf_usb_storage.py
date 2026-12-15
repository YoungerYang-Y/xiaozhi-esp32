"""Host tests for HOME TF/USB ownership policy, 1200-bps detector, and CDC log export."""

import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_home_local_log_export import Decoder

ROOT = Path(__file__).resolve().parents[2]


POLICY_TEST_SOURCE = r'''
#include <cassert>
#include <cstdint>
#include "boards/waveshare/esp32-s3-touch-lcd-1.85c/home_tf_usb_policy.h"
#include "home_usb_cdc.h"

int main() {
    // 1. No card present stays None regardless of USB state.
    {
        HomeTfUsbPolicy policy;
        policy.OnCardInitialized(false);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::None);
        policy.OnUsbState(true, false, 1'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::None);
        policy.OnUsbState(true, true, 5'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::None);
        policy.OnUsbState(false, false, 6'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::None);
    }

    // 2. Battery boot -> App; plug PC -> UsbHost; brief suspend < 1.5s -> stays UsbHost;
    //    sustained suspend >= 1.5s (battery unplug without VBUS GPIO) -> returns to App;
    //    resume/replug -> returns to UsbHost.
    {
        HomeTfUsbPolicy policy;
        policy.OnCardInitialized(true);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::App);

        policy.OnUsbState(true, false, 1'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::UsbHost);

        // Brief suspend (< 1500 ms) does not flap back to App.
        policy.OnUsbState(true, true, 2'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::UsbHost);
        policy.OnUsbState(true, true, 3'499'999);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::UsbHost);

        // Resume before threshold keeps UsbHost.
        policy.OnUsbState(true, false, 3'500'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::UsbHost);

        // Sustained suspend >= 1500 ms returns ownership to App.
        policy.OnUsbState(true, true, 4'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::UsbHost);
        policy.OnUsbState(true, true, 5'500'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::App);

        // Re-plug / resume restores UsbHost.
        policy.OnUsbState(true, false, 6'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::UsbHost);
    }

    // 3. Manual PC eject stays App while cable remains plugged in, until detach or
    //    sustained suspend clears host_ejected and a new attach/resume arrives.
    {
        HomeTfUsbPolicy policy;
        policy.OnCardInitialized(true);
        policy.OnUsbState(true, false, 1'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::UsbHost);

        policy.OnHostEjected();
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::App);

        // Continued polling while still connected must NOT force back to UsbHost.
        policy.OnUsbState(true, false, 2'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::App);

        // Detach and re-attach re-exposes UsbHost.
        policy.OnUsbState(false, false, 3'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::App);
        policy.OnUsbState(true, false, 4'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::UsbHost);

        // Eject followed by battery unplug (sustained suspend >= 1.5s) clears eject latch.
        policy.OnHostEjected();
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::App);
        policy.OnUsbState(true, true, 5'000'000);
        policy.OnUsbState(true, true, 6'500'000);
        assert(!policy.host_ejected());
        policy.OnUsbState(true, false, 7'000'000);
        assert(policy.desired_owner() == HomeTfUsbPolicy::StorageOwner::UsbHost);
    }

    // 4. 1200-bps touch detector ignores 115200 + dtr=false (export_home_logs.py)
    //    and triggers exactly once on 1200 + dtr=false.
    {
        HomeCdcDownloadDetector detector;
        assert(!detector.OnLineCodingChanged(115200));
        assert(!detector.OnLineStateChanged(false, false));
        assert(!detector.OnLineStateChanged(true, false));
        assert(!detector.OnLineStateChanged(false, false));
        assert(!detector.triggered());

        assert(!detector.OnLineCodingChanged(1200));
        assert(!detector.OnLineStateChanged(true, false));
        assert(detector.OnLineStateChanged(false, false));
        assert(detector.triggered());
        assert(!detector.OnLineStateChanged(false, false));
    }
    return 0;
}
'''


CDC_LOG_FAKE = r'''
#pragma once
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

constexpr int ESP_OK = 0, pdTRUE = 1, pdPASS = 1;
constexpr int MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2;
using TickType_t = unsigned;
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGE(tag, ...) ((void)(tag))

inline std::atomic<bool> stop_worker{false};
struct Stop {};
struct Queue {
    size_t capacity, size;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::vector<char>> values;
};
using QueueHandle_t = Queue*;
inline QueueHandle_t xQueueCreate(size_t count, size_t size) { return new Queue{count, size, {}, {}, {}}; }
inline void vQueueDelete(QueueHandle_t q) { delete q; }
inline int xQueueSend(QueueHandle_t q, const void* data, unsigned ticks) {
    assert(ticks == 0);
    std::lock_guard<std::mutex> lock(q->mutex);
    if (q->values.size() == q->capacity) return 0;
    auto p = static_cast<const char*>(data);
    q->values.emplace_back(p, p + q->size);
    q->changed.notify_all();
    return pdTRUE;
}
inline int xQueueReceive(QueueHandle_t q, void* data, unsigned ticks) {
    std::unique_lock<std::mutex> lock(q->mutex);
    q->changed.wait_for(lock, std::chrono::milliseconds(ticks), [&] { return !q->values.empty() || stop_worker; });
    if (stop_worker) throw Stop{};
    if (q->values.empty()) return 0;
    memcpy(data, q->values.front().data(), q->size);
    q->values.pop_front();
    return pdTRUE;
}
inline int xTaskCreate(void (*)(void*), const char*, unsigned, void*, int, void*) { return pdPASS; }
inline void vTaskDelete(void*) {}
inline void vTaskDelay(unsigned) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
inline int64_t esp_timer_get_time() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
inline uint32_t esp_random() { return 0xabcdef01; }
inline void* heap_caps_malloc(size_t size, int) { return malloc(size); }
inline void heap_caps_free(void* p) { free(p); }
enum esp_partition_subtype_t { LOG_SUBTYPE = 0x40 };
constexpr int ESP_PARTITION_TYPE_DATA = 1;
struct esp_partition_t { size_t size, address; bool encrypted; };
inline esp_partition_t partition{1024 * 1024, 0xf00000, false};
inline std::vector<uint8_t> flash(1024 * 1024, 255);
inline const esp_partition_t* esp_partition_find_first(int, esp_partition_subtype_t, const char*) { return &partition; }
inline int esp_partition_read(const esp_partition_t*, size_t off, void* data, size_t size) {
    memcpy(data, flash.data() + off, size);
    return ESP_OK;
}
inline int esp_partition_write(const esp_partition_t*, size_t off, const void* data, size_t size) {
    auto p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) flash[off + i] &= p[i];
    return ESP_OK;
}
inline int esp_partition_erase_range(const esp_partition_t*, size_t off, size_t size) {
    std::fill(flash.begin() + off, flash.begin() + off + size, 255);
    return ESP_OK;
}
'''

CDC_LOG_TEST_SOURCE = r'''
#include "home_usb_cdc.h"

namespace {
std::string g_rx_input;
size_t g_rx_pos = 0;
std::string g_tx_output;
int g_console_pause_calls = 0;
int g_console_resume_calls = 0;
bool g_console_paused_now = false;
bool g_all_writes_while_paused = true;
int g_download_boot_requests = 0;
struct ExitUsbTask {};
}

HomeUsbCdc& HomeUsbCdc::GetInstance() {
    static HomeUsbCdc instance;
    return instance;
}
bool HomeUsbCdc::Prepare() { return true; }
bool HomeUsbCdc::StartCdc(std::function<void()>) { return true; }
void HomeUsbCdc::StopConsole() {}
int HomeUsbCdc::ReadBytes(void* dst, size_t max_len, TickType_t) {
    if (g_rx_pos >= g_rx_input.size()) throw ExitUsbTask{};
    const size_t n = std::min(max_len, g_rx_input.size() - g_rx_pos);
    memcpy(dst, g_rx_input.data() + g_rx_pos, n);
    g_rx_pos += n;
    return static_cast<int>(n);
}
bool HomeUsbCdc::WriteAll(const char* data, size_t size, int64_t) {
    if (g_tx_output.find("@HOMELOG BOOTLOADER") == std::string::npos &&
        std::string(data, size).find("@HOMELOG BEGIN") != std::string::npos) {
        if (!g_console_paused_now) g_all_writes_while_paused = false;
    }
    if (std::string(data, size).find("@HOMELOG DATA") != std::string::npos) {
        if (!g_console_paused_now) g_all_writes_while_paused = false;
    }
    g_tx_output.append(data, size);
    return true;
}
void HomeUsbCdc::SetConsolePaused(bool paused) {
    g_console_paused_now = paused;
    if (paused) ++g_console_pause_calls;
    else ++g_console_resume_calls;
}
void HomeUsbCdc::RequestDownloadBoot() { ++g_download_boot_requests; }

#include "home_local_log.cc"

int main() {
    auto& log = HomeLocalLog::GetInstance();
    assert(log.Start());
    assert(log.Record("tf_storage", "usb_msc", 0, "present=1 mb=30436 owner=usb format_req=0"));
    std::thread worker([] { try { StorageTask(nullptr); } catch (const Stop&) {} });
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!log.GetStats().ready && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    assert(log.GetStats().ready);

    g_rx_input = "HOMELOG EXPORT\nHOMELOG BOOTLOADER\n";
    try { UsbTask(nullptr); } catch (const ExitUsbTask&) {}

    stop_worker = true;
    runtime.queue->changed.notify_all();
    worker.join();
    vQueueDelete(runtime.queue);

    assert(g_console_pause_calls == 1);
    assert(g_console_resume_calls == 1);
    assert(!g_console_paused_now);
    assert(g_all_writes_while_paused);
    assert(g_download_boot_requests == 1);
    assert(g_tx_output.find("@HOMELOG BOOTLOADER OK\n") != std::string::npos);
    std::cout << g_tx_output;
    return 0;
}
'''


class HomeTfUsbStorageTests(unittest.TestCase):
    def _compiler(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires a host C++ compiler")
        return compiler

    def test_tf_usb_policy_and_1200_bps_detector(self):
        compiler = self._compiler()
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            (base / "freertos").mkdir()
            (base / "freertos/FreeRTOS.h").write_text("using TickType_t = unsigned;\n")
            (base / "test.cc").write_text(POLICY_TEST_SOURCE)
            res = subprocess.run(
                compiler + ["-std=c++17", "-I", str(base), "-I", str(ROOT / "main"),
                            str(base / "test.cc"), "-o", str(base / "test")],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(base / "test")], capture_output=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stderr.decode())

    def test_home_local_log_over_tinyusb_cdc_and_bootloader_command(self):
        compiler = self._compiler()
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            for name in ("esp_heap_caps.h", "esp_log.h", "esp_partition.h", "esp_random.h",
                         "esp_timer.h", "freertos/FreeRTOS.h", "freertos/queue.h",
                         "freertos/task.h"):
                path = base / name
                path.parent.mkdir(exist_ok=True)
                path.write_text('#include "fake.h"\n')
            (base / "fake.h").write_text(CDC_LOG_FAKE)
            (base / "sdkconfig.h").write_text(
                "#define CONFIG_HOME_LOCAL_LOGS 1\n"
                "#define CONFIG_WAVESHARE_1_85C_HOME_USB_MSC 1\n"
            )
            (base / "test.cc").write_text(CDC_LOG_TEST_SOURCE)
            res = subprocess.run(
                compiler + ["-std=c++17", "-pthread", "-I", str(base), "-I", str(ROOT / "main"),
                            str(base / "test.cc"), str(ROOT / "main/home_local_log_store.cc"),
                            "-o", str(base / "test")],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(base / "test")], capture_output=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stderr.decode())
            decoder = Decoder()
            for line in run.stdout.splitlines(keepends=True):
                if not decoder.done:
                    decoder.feed(line)
            self.assertTrue(decoder.done)
            records = [json.loads(row) for row in decoder.data.splitlines()]
            self.assertTrue(any(r.get("type") == "tf_storage" and "mb=30436" in r.get("text", "")
                                for r in records))


if __name__ == "__main__":
    unittest.main()
