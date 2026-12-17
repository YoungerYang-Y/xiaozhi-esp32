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

    def _cjson_flags_and_libs(self, compiler, build_dir):
        cjson_flags = shlex.split(os.environ.get("ASSETS_CJSON_CFLAGS", "-I/usr/include/cjson"))
        cjson_libs = shlex.split(os.environ.get("ASSETS_CJSON_LIBS", "-lcjson"))
        probe = subprocess.run(
            compiler + ["-std=c++23", *cjson_flags, "-x", "c++", "-", *cjson_libs,
                        "-o", str(build_dir / "cjson_probe")],
            input="#include <cJSON.h>\nint main() { cJSON_Delete(cJSON_CreateObject()); }",
            text=True, capture_output=True,
        )
        if probe.returncode == 0:
            return cjson_flags, cjson_libs
        cjson = ROOT / "managed_components/espressif__cjson/cJSON"
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not (cjson / "cJSON.c").is_file() or not cc or not shutil.which(cc[0]):
            self.skipTest("requires cJSON development files: " + probe.stderr)
        cjson_flags = [f"-I{cjson}"]
        cjson_object = build_dir / "cjson.o"
        subprocess.run(
            cc + ["-std=c99", *cjson_flags, "-c", str(cjson / "cJSON.c"), "-o", str(cjson_object)],
            check=True, capture_output=True, text=True,
        )
        return cjson_flags, [str(cjson_object), "-lm"]

    def test_home_tf_player_mcp_corrupt_skip_nvs_budget_and_unmount_barrier(self):
        compiler = self._compiler()
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            cjson_flags, cjson_libs = self._cjson_flags_and_libs(compiler, base)
            card = base / "sdcard"
            sub = card / "儿童绘本故事" / "格子酱姐姐"
            sub.mkdir(parents=True)
            (card / ".Trash").mkdir()
            (card / ".Trash" / "hidden.mp3").write_bytes(b"OKMP3")
            (card / "System Volume Information").mkdir()
            (card / "System Volume Information" / "sys.mp3").write_bytes(b"OKMP3")

            # Valid ID3v2 header (16 bytes tag) + OKMP3 payload.
            id3_hdr = bytes([ord('I'), ord('D'), ord('3'), 3, 0, 0, 0, 0, 0, 16]) + (b'\x00' * 16)
            (sub / "小猪佩奇绘本故事《乔治的赛车》.mp3").write_bytes(b"BAD_CORRUPT_DATA_0123456789")
            (sub / "小猪佩奇绘本故事《佩奇和家人一起去游泳》.mp3").write_bytes(id3_hdr + b"OKMP3" * 4)
            (sub / "小猪佩奇绘本故事《冰淇淋》.mp3").write_bytes(id3_hdr + b"OKMP3" * 4)
            (sub / "小猪佩奇绘本故事《更大的汽车》.mp3").write_bytes(id3_hdr + b"OKMP3" * 4)
            (sub / "小猪佩奇绘本故事《瘦腿先生》.mp3").write_bytes(id3_hdr + b"OKMP3" * 4)

            corrupt_card = base / "corrupt_card"
            corrupt_card.mkdir()
            (corrupt_card / "broken1.mp3").write_bytes(b"BAD1_CORRUPT")
            (corrupt_card / "broken2.mp3").write_bytes(b"BAD2_CORRUPT")

            big_card = base / "big_card"
            big_sub = big_card / "儿童绘本故事" / "超级长目录名字测试"
            big_sub.mkdir(parents=True)
            for i in range(500):
                (big_sub / f"小猪佩奇绘本故事第{i:03d}集《超长中文标题测试故事名称》.mp3").write_bytes(b"OKMP3")

            (base / "freertos").mkdir()
            (base / "sdkconfig.h").write_text(
                "#define CONFIG_WAVESHARE_1_85C_HOME_USB_MSC 1\n"
                "#define CONFIG_HOME_LOCAL_LOGS 0\n",
                encoding="utf-8",
            )
            (base / "esp_log.h").write_text(
                "#pragma once\n"
                "#define ESP_LOGI(...) ((void)0)\n"
                "#define ESP_LOGW(...) ((void)0)\n"
                "#define ESP_LOGE(...) ((void)0)\n",
                encoding="utf-8",
            )
            (base / "esp_system.h").write_text(
                "#pragma once\n#include <cstdlib>\n"
                "inline void esp_system_abort(const char*) { std::abort(); }\n",
                encoding="utf-8",
            )
            (base / "esp_err.h").write_text(
                "#pragma once\nusing esp_err_t = int;\nconstexpr int ESP_OK = 0;\n"
                "constexpr int ESP_ERR_NVS_NOT_FOUND = 0x1102;\n",
                encoding="utf-8",
            )
            (base / "esp_timer.h").write_text(
                "#pragma once\n#include <atomic>\n#include <cstdint>\n"
                "inline std::atomic<int64_t> g_now_us{1000000};\n"
                "inline int64_t esp_timer_get_time() { return g_now_us.load(); }\n",
                encoding="utf-8",
            )
            (base / "freertos/FreeRTOS.h").write_text(
                "#pragma once\n#include <cstdint>\nusing TickType_t = uint32_t;\n"
                "constexpr int pdPASS = 1;\nconstexpr int tskIDLE_PRIORITY = 0;\n"
                "#define pdMS_TO_TICKS(ms) (ms)\n",
                encoding="utf-8",
            )
            (base / "freertos/task.h").write_text(
                "#pragma once\n#include <thread>\n#include <chrono>\n"
                "using TaskHandle_t = void*;\n"
                "inline int xTaskCreate(void (*fn)(void*), const char*, unsigned, void* arg, int, TaskHandle_t* out) {\n"
                "    std::thread([fn, arg]() { fn(arg); }).detach();\n"
                "    if (out) *out = reinterpret_cast<void*>(1);\n"
                "    return 1;\n"
                "}\n"
                "inline void vTaskDelete(void*) {}\n"
                "inline void vTaskDelay(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }\n",
                encoding="utf-8",
            )
            (base / "nvs.h").write_text(
                "#pragma once\n#include <cstring>\n#include <map>\n#include <mutex>\n#include <string>\n#include \"esp_err.h\"\n"
                "using nvs_handle_t = uint32_t;\n"
                "enum nvs_open_mode_t { NVS_READONLY = 0, NVS_READWRITE = 1 };\n"
                "inline std::mutex g_nvs_mu;\n"
                "inline std::map<std::string, std::string> g_nvs_str;\n"
                "inline std::map<std::string, int32_t> g_nvs_int;\n"
                "inline int g_nvs_commits = 0;\n"
                "inline esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* h) { *h = 1; return ESP_OK; }\n"
                "inline void nvs_close(nvs_handle_t) {}\n"
                "inline esp_err_t nvs_get_str(nvs_handle_t, const char* k, char* out, size_t* len) {\n"
                "    std::lock_guard<std::mutex> lk(g_nvs_mu);\n"
                "    auto it = g_nvs_str.find(k); if (it == g_nvs_str.end()) return ESP_ERR_NVS_NOT_FOUND;\n"
                "    if (*len <= it->second.size()) return -1;\n"
                "    std::memcpy(out, it->second.c_str(), it->second.size() + 1);\n"
                "    *len = it->second.size() + 1; return ESP_OK;\n"
                "}\n"
                "inline esp_err_t nvs_set_str(nvs_handle_t, const char* k, const char* v) {\n"
                "    std::lock_guard<std::mutex> lk(g_nvs_mu); g_nvs_str[k] = v; return ESP_OK;\n"
                "}\n"
                "inline esp_err_t nvs_get_i32(nvs_handle_t, const char* k, int32_t* out) {\n"
                "    std::lock_guard<std::mutex> lk(g_nvs_mu);\n"
                "    auto it = g_nvs_int.find(k); if (it == g_nvs_int.end()) return ESP_ERR_NVS_NOT_FOUND;\n"
                "    *out = it->second; return ESP_OK;\n"
                "}\n"
                "inline esp_err_t nvs_set_i32(nvs_handle_t, const char* k, int32_t v) {\n"
                "    std::lock_guard<std::mutex> lk(g_nvs_mu); g_nvs_int[k] = v; return ESP_OK;\n"
                "}\n"
                "inline esp_err_t nvs_commit(nvs_handle_t) {\n"
                "    std::lock_guard<std::mutex> lk(g_nvs_mu); ++g_nvs_commits; return ESP_OK;\n"
                "}\n",
                encoding="utf-8",
            )
            (base / "audio_codec.h").write_text(
                "#pragma once\nclass AudioCodec { public: int output_sample_rate() const { return 24000; } };\n",
                encoding="utf-8",
            )
            (base / "board.h").write_text(
                "#pragma once\n#include \"audio_codec.h\"\n"
                "class Board {\npublic:\n"
                "    static Board& GetInstance() { static Board b; return b; }\n"
                "    AudioCodec* GetAudioCodec() { return &codec_; }\n"
                "private:\n    AudioCodec codec_;\n};\n",
                encoding="utf-8",
            )
            (base / "application.h").write_text(
                "#pragma once\n#include <atomic>\n#include <functional>\n#include <mutex>\n#include <vector>\n#include <cstdint>\n"
                "class AudioService {\npublic:\n"
                "    std::atomic<uint32_t> active_gen{0};\n"
                "    std::atomic<uint32_t> next_gen{0};\n"
                "    std::atomic<int> pushed_frames{0};\n"
                "    std::atomic<int> cancel_calls{0};\n"
                "    std::atomic<bool> block_push{false};\n"
                "    uint32_t BeginExternalPlayback() { uint32_t g = ++next_gen; active_gen.store(g); return g; }\n"
                "    bool PushExternalPlaybackPcm(uint32_t g, std::vector<int16_t>&& pcm, uint32_t) {\n"
                "        if (active_gen.load() != g || pcm.empty()) return false;\n"
                "        if (block_push.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(15)); return false; }\n"
                "        ++pushed_frames; return true;\n"
                "    }\n"
                "    void CancelExternalPlayback(uint32_t g = 0) {\n"
                "        ++cancel_calls;\n"
                "        if (g == 0 || active_gen.load() == g) active_gen.store(0);\n"
                "    }\n"
                "    bool IsExternalPlaybackActive() const { return active_gen.load() != 0; }\n"
                "    bool IsPlaybackIdle() const { return true; }\n"
                "};\n"
                "class Application {\npublic:\n"
                "    AudioService audio_;\n"
                "    std::atomic<int> ui_refreshes{0};\n"
                "    std::atomic<int> unplayable_notifies{0};\n"
                "    static Application& GetInstance() { static Application a; return a; }\n"
                "    AudioService& GetAudioService() { return audio_; }\n"
                "    void Schedule(std::function<void()>&& cb) { if (cb) cb(); }\n"
                "    void HomeRefreshStoryDisplay(bool notify_unplayable = false) {\n"
                "        ++ui_refreshes;\n"
                "        if (notify_unplayable) ++unplayable_notifies;\n"
                "    }\n"
                "};\n",
                encoding="utf-8",
            )
            (base / "esp_mp3_dec.h").write_text(
                "#pragma once\n#include <atomic>\nusing esp_audio_err_t = int;\n"
                "constexpr int ESP_AUDIO_ERR_OK = 0;\nconstexpr int ESP_AUDIO_ERR_FAIL = -1;\n"
                "constexpr int ESP_AUDIO_ERR_BUFF_NOT_ENOUGH = -2;\n"
                "inline std::atomic<int> g_mp3_reg_calls{0};\n"
                "inline esp_audio_err_t esp_mp3_dec_register() { ++g_mp3_reg_calls; return 0; }\n",
                encoding="utf-8",
            )
            (base / "esp_audio_simple_dec.h").write_text(
                "#pragma once\n#include <cstring>\n#include <cstdint>\n#include \"esp_mp3_dec.h\"\n"
                "using esp_audio_simple_dec_handle_t = void*;\n"
                "enum esp_audio_simple_dec_type_t { ESP_AUDIO_SIMPLE_DEC_TYPE_MP3 = 1 };\n"
                "struct esp_audio_simple_dec_cfg_t { esp_audio_simple_dec_type_t dec_type; void* dec_cfg; int cfg_size; bool use_frame_dec; };\n"
                "struct esp_audio_simple_dec_raw_t { uint8_t* buffer; uint32_t len; bool eos; uint32_t consumed; int frame_recover; };\n"
                "struct esp_audio_simple_dec_out_t { uint8_t* buffer; uint32_t len; uint32_t needed_size; uint32_t decoded_size; };\n"
                "struct esp_audio_simple_dec_info_t { uint32_t sample_rate; uint8_t bits_per_sample; uint8_t channel; uint32_t bitrate; uint32_t frame_size; };\n"
                "inline esp_audio_err_t esp_audio_simple_dec_open(esp_audio_simple_dec_cfg_t*, esp_audio_simple_dec_handle_t* h) { *h = reinterpret_cast<void*>(1); return 0; }\n"
                "inline void esp_audio_simple_dec_close(esp_audio_simple_dec_handle_t) {}\n"
                "inline esp_audio_err_t esp_audio_simple_dec_get_info(esp_audio_simple_dec_handle_t, esp_audio_simple_dec_info_t* i) {\n"
                "    i->sample_rate = 24000; i->bits_per_sample = 16; i->channel = 1; return 0;\n"
                "}\n"
                "inline esp_audio_err_t esp_audio_simple_dec_process(esp_audio_simple_dec_handle_t, esp_audio_simple_dec_raw_t* raw, esp_audio_simple_dec_out_t* out) {\n"
                "    if (raw->len >= 5 && std::memcmp(raw->buffer, \"OKMP3\", 5) == 0) {\n"
                "        raw->consumed = 5;\n"
                "        out->decoded_size = 1440 * sizeof(int16_t);\n"
                "        std::memset(out->buffer, 0, out->decoded_size);\n"
                "        return ESP_AUDIO_ERR_OK;\n"
                "    }\n"
                "    raw->consumed = 1; out->decoded_size = 0; return ESP_AUDIO_ERR_FAIL;\n"
                "}\n",
                encoding="utf-8",
            )
            (base / "esp_ae_rate_cvt.h").write_text(
                "#pragma once\n#include <cstdint>\n"
                "using esp_ae_rate_cvt_handle_t = void*;\nusing esp_ae_err_t = int;\nusing esp_ae_sample_t = void*;\n"
                "constexpr int ESP_AE_ERR_OK = 0;\n"
                "enum esp_ae_rate_cvt_perf_type_t { ESP_AE_RATE_CVT_PERF_TYPE_MEMORY = 0 };\n"
                "struct esp_ae_rate_cvt_cfg_t { uint32_t src_rate; uint32_t dest_rate; uint8_t channel; uint8_t bits_per_sample; uint8_t complexity; esp_ae_rate_cvt_perf_type_t perf_type; };\n"
                "inline esp_ae_err_t esp_ae_rate_cvt_open(esp_ae_rate_cvt_cfg_t*, esp_ae_rate_cvt_handle_t* h) { *h = reinterpret_cast<void*>(1); return 0; }\n"
                "inline void esp_ae_rate_cvt_close(esp_ae_rate_cvt_handle_t) {}\n"
                "inline esp_ae_err_t esp_ae_rate_cvt_get_max_out_sample_num(esp_ae_rate_cvt_handle_t, uint32_t n, uint32_t* o) { *o = n; return 0; }\n"
                "inline esp_ae_err_t esp_ae_rate_cvt_process(esp_ae_rate_cvt_handle_t, esp_ae_sample_t, uint32_t n, esp_ae_sample_t, uint32_t* o) { *o = n; return 0; }\n",
                encoding="utf-8",
            )
            # Copy home_tf_player.cc into tempdir so quoted #include resolves host stubs in base/ first.
            (base / "home_tf_player_tu.cc").write_text(
                (ROOT / "main/home_tf_player.cc").read_text(encoding="utf-8"), encoding="utf-8"
            )
            # Minimal host McpServer wrapper reusing real McpTool::Call from main/mcp_server.h!
            test_cc = base / "player_host_test.cc"
            test_cc.write_text(
                '#include <cassert>\n#include <chrono>\n#include <iostream>\n#include <thread>\n'
                '#include "mcp_server.h"\n'
                'static std::vector<std::shared_ptr<McpTool>> g_test_tools;\n'
                'McpServer::McpServer() {}\nMcpServer::~McpServer() = default;\n'
                'void McpServer::AddTool(std::unique_ptr<McpTool> t) { g_test_tools.push_back(std::move(t)); }\n'
                'void McpServer::AddTool(const std::string& n, const std::string& d, const PropertyList& p, ToolCallback cb) {\n'
                '    AddTool(std::make_unique<McpTool>(n, d, p, std::move(cb)));\n'
                '}\n'
                'template <typename T> static void SetProp(PropertyList& props, const char* key, const T& val) {\n'
                '    for (auto& p : props) if (p.name() == key) { assert(p.set_value<T>(val).has_value()); return; }\n'
                '    assert(false);\n'
                '}\n'
                '#include "home_tf_player_tu.cc"\n'
                'static cJSON* CallAndParse(McpServer&, const char* name, std::function<void(PropertyList&)> fill, size_t* wire_len = nullptr) {\n'
                '    std::shared_ptr<McpTool> t;\n'
                '    for (auto& item : g_test_tools) if (item->name() == name) { t = item; break; }\n'
                '    assert(t);\n'
                '    PropertyList props = t->properties();\n'
                '    if (fill) fill(props);\n'
                '    McpRequestContext ctx; ctx.id_json = "1";\n'
                '    auto res = t->Call(props, ctx); assert(res.has_value());\n'
                '    std::string wire = "{\\"jsonrpc\\":\\"2.0\\",\\"id\\":1,\\"result\\":" + *res + "}";\n'
                '    if (wire_len) *wire_len = wire.size();\n'
                '    cJSON* outer = cJSON_Parse(res->c_str()); assert(outer);\n'
                '    cJSON* content = cJSON_GetObjectItem(outer, "content"); assert(cJSON_IsArray(content));\n'
                '    cJSON* text = cJSON_GetObjectItem(cJSON_GetArrayItem(content, 0), "text"); assert(cJSON_IsString(text));\n'
                '    cJSON* inner = cJSON_Parse(text->valuestring); assert(inner);\n'
                '    cJSON_Delete(outer);\n'
                '    return inner;\n'
                '}\n'
                'int main(int argc, char** argv) {\n'
                '    assert(argc == 4);\n'
                '    const char* card_dir = argv[1];\n'
                '    const char* corrupt_dir = argv[2];\n'
                '    const char* big_dir = argv[3];\n'
                '    auto& player = HomeTfPlayer::GetInstance();\n'
                '    auto& mcp = McpServer::GetInstance();\n'
                '    player.RegisterMcpTools(mcp);\n'
                '    // 1. Mount 5 Peppa tracks, wait for scan.\n'
                '    player.OnStorageMountedLocal(card_dir);\n'
                '    for (int i = 0; i < 200 && player.TrackCount() != 5; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));\n'
                '    assert(player.TrackCount() == 5);\n'
                '    // 2. list_tracks filter & play/stop error/success codes.\n'
                '    cJSON* list_ice = CallAndParse(mcp, "self.sdcard.list_tracks", [](PropertyList& p) { SetProp<std::string>(p, "query", "冰淇淋"); });\n'
                '    assert(std::string(cJSON_GetObjectItem(list_ice, "storage_state")->valuestring) == "local");\n'
                '    assert(cJSON_GetObjectItem(list_ice, "matched_tracks")->valueint == 1);\n'
                '    cJSON_Delete(list_ice);\n'
                '    cJSON* bad_idx = CallAndParse(mcp, "self.sdcard.play", [](PropertyList& p) { SetProp<int>(p, "index", 999); });\n'
                '    assert(cJSON_IsFalse(cJSON_GetObjectItem(bad_idx, "ok")));\n'
                '    assert(std::string(cJSON_GetObjectItem(bad_idx, "reason")->valuestring) == "invalid_index");\n'
                '    cJSON_Delete(bad_idx);\n'
                '    cJSON* not_found = CallAndParse(mcp, "self.sdcard.play", [](PropertyList& p) { SetProp<std::string>(p, "query", "不存在的故事名"); });\n'
                '    assert(std::string(cJSON_GetObjectItem(not_found, "reason")->valuestring) == "not_found");\n'
                '    cJSON_Delete(not_found);\n'
                '    cJSON* stop_idle = CallAndParse(mcp, "self.sdcard.stop", nullptr);\n'
                '    assert(cJSON_IsTrue(cJSON_GetObjectItem(stop_idle, "ok")));\n'
                '    assert(cJSON_IsFalse(cJSON_GetObjectItem(stop_idle, "stopped")));\n'
                '    cJSON_Delete(stop_idle);\n'
                '    // 3. Play starting at index 0 (corrupt): skips corrupt track 0, plays 3 valid episodes, caps cleanly, NVS <= 2 commits/episode.\n'
                '    g_nvs_commits = 0;\n'
                '    cJSON* play0 = CallAndParse(mcp, "self.sdcard.play", [](PropertyList& p) { SetProp<int>(p, "index", 0); });\n'
                '    assert(cJSON_IsTrue(cJSON_GetObjectItem(play0, "ok")));\n'
                '    cJSON_Delete(play0);\n'
                '    assert(player.HasPendingPlay());\n'
                '    assert(player.CommitPendingPlay());\n'
                '    for (int i = 0; i < 300 && player.IsPlaying(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));\n'
                '    assert(!player.IsPlaying());\n'
                '    assert(g_mp3_reg_calls.load() == 1);\n'
                '    assert(Application::GetInstance().audio_.pushed_frames.load() >= 12);\n'
                '    assert(g_nvs_commits == 7);  // 1 corrupt start + 3 valid episodes * 2 commits (start + EOF)\n'
                '    // 4. All-corrupt card triggers notify_unplayable.\n'
                '    player.OnBeforeStorageUnmount();\n'
                '    player.OnStorageMountedLocal(corrupt_dir);\n'
                '    for (int i = 0; i < 200 && player.TrackCount() != 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));\n'
                '    assert(player.TrackCount() == 2);\n'
                '    assert(player.StartMenuResume());\n'
                '    for (int i = 0; i < 200 && player.IsPlaying(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));\n'
                '    assert(!player.IsPlaying());\n'
                '    assert(Application::GetInstance().unplayable_notifies.load() == 1);\n'
                '    // 5. Unmount barrier mid-playback + usb_busy MCP responses.\n'
                '    player.OnBeforeStorageUnmount();\n'
                '    player.OnStorageMountedLocal(card_dir);\n'
                '    for (int i = 0; i < 200 && player.TrackCount() != 5; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));\n'
                '    Application::GetInstance().audio_.block_push.store(true);\n'
                '    assert(player.StartMenuResume());\n'
                '    std::this_thread::sleep_for(std::chrono::milliseconds(40));\n'
                '    player.OnBeforeStorageUnmount();\n'
                '    assert(!player.IsPlaying());\n'
                '    assert(player.storage_state() == HomeTfStorageState::UsbBusy);\n'
                '    cJSON* usb_play = CallAndParse(mcp, "self.sdcard.play", [](PropertyList& p) { SetProp<std::string>(p, "query", "冰淇淋"); });\n'
                '    assert(std::string(cJSON_GetObjectItem(usb_play, "reason")->valuestring) == "usb_busy");\n'
                '    cJSON_Delete(usb_play);\n'
                '    cJSON* usb_list = CallAndParse(mcp, "self.sdcard.list_tracks", nullptr);\n'
                '    assert(std::string(cJSON_GetObjectItem(usb_list, "storage_state")->valuestring) == "usb_busy");\n'
                '    cJSON_Delete(usb_list);\n'
                '    Application::GetInstance().audio_.block_push.store(false);\n'
                '    // 6. 500 long Chinese tracks through real McpTool::Call stays <= 8000 bytes.\n'
                '    player.OnStorageMountedLocal(big_dir);\n'
                '    for (int i = 0; i < 300 && player.TrackCount() != 500; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));\n'
                '    assert(player.TrackCount() == 500);\n'
                '    size_t wire_len = 0;\n'
                '    cJSON* big_list = CallAndParse(mcp, "self.sdcard.list_tracks", [](PropertyList& p) {\n'
                '        SetProp<int>(p, "offset", 10); SetProp<int>(p, "limit", 50);\n'
                '    }, &wire_len);\n'
                '    assert(wire_len <= 8000);\n'
                '    assert(cJSON_GetObjectItem(big_list, "returned")->valueint > 0);\n'
                '    assert(cJSON_GetObjectItem(big_list, "returned")->valueint <= 50);\n'
                '    cJSON_Delete(big_list);\n'
                '    // 7. Cancelling armed pending_play via self.sdcard.stop does not schedule standby UI refresh.\n'
                '    player.OnBeforeStorageUnmount();\n'
                '    player.OnStorageMountedLocal(card_dir);\n'
                '    for (int i = 0; i < 200 && player.TrackCount() != 5; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));\n'
                '    cJSON* arm_play = CallAndParse(mcp, "self.sdcard.play", [](PropertyList& p) { SetProp<int>(p, "index", 1); });\n'
                '    assert(cJSON_IsTrue(cJSON_GetObjectItem(arm_play, "ok")));\n'
                '    cJSON_Delete(arm_play);\n'
                '    const int ui_before_cancel = Application::GetInstance().ui_refreshes.load();\n'
                '    cJSON* cancel_pending = CallAndParse(mcp, "self.sdcard.stop", nullptr);\n'
                '    assert(cJSON_IsTrue(cJSON_GetObjectItem(cancel_pending, "stopped")));\n'
                '    cJSON_Delete(cancel_pending);\n'
                '    assert(Application::GetInstance().ui_refreshes.load() == ui_before_cancel);\n'
                '    // 8. Immediate back-to-back PauseForMenu -> ResumeFromMenu (0ms gap) + natural EOF cap\n'
                '    //    resumes cleanly without restarting track and leaves zero leaked external generation.\n'
                '    Application::GetInstance().audio_.block_push.store(true);\n'
                '    assert(player.StartMenuResume());\n'
                '    std::this_thread::sleep_for(std::chrono::milliseconds(40));\n'
                '    assert(player.PauseForMenu());\n'
                '    assert(!Application::GetInstance().audio_.IsExternalPlaybackActive());\n'
                '    assert(player.ResumeFromMenu());\n'
                '    Application::GetInstance().audio_.block_push.store(false);\n'
                '    for (int i = 0; i < 400 && player.IsPlaying(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));\n'
                '    assert(!player.IsPlaying());\n'
                '    assert(!Application::GetInstance().audio_.IsExternalPlaybackActive());\n'
                '    player.OnBeforeStorageUnmount();\n'
                '    return 0;\n'
                '}\n',
                encoding="utf-8",
            )
            exe = base / "player_host_test"
            res = subprocess.run(
                compiler + ["-std=c++23", "-pthread", "-fsanitize=undefined",
                            "-fno-sanitize-recover=undefined",
                            *cjson_flags, "-I", str(base), "-I", str(ROOT / "main"),
                            str(test_cc), *cjson_libs, "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe), str(card), str(corrupt_card), str(big_card)],
                                 capture_output=True, text=True, timeout=15)
            self.assertEqual(run.returncode, 0, run.stderr)
            # Verify 0 files created on the simulated TF card during scan & playback.
            self.assertEqual(sorted(p.name for p in sub.iterdir()), [
                "小猪佩奇绘本故事《乔治的赛车》.mp3",
                "小猪佩奇绘本故事《佩奇和家人一起去游泳》.mp3",
                "小猪佩奇绘本故事《冰淇淋》.mp3",
                "小猪佩奇绘本故事《更大的汽车》.mp3",
                "小猪佩奇绘本故事《瘦腿先生》.mp3",
            ])

    def test_home_tf_usb_storage_event_routing_and_bootloader_unmount_order(self):
        from test_startup_wake_word_hint import definition
        compiler = self._compiler()
        src_text = (ROOT / "main/boards/waveshare/esp32-s3-touch-lcd-1.85c/home_tf_usb_storage.cc").read_text(encoding="utf-8")
        on_msc = definition(src_text, "void HomeTfUsbStorage::OnMscStorageEvent(")
        enter_boot = definition(src_text, "void HomeTfUsbStorage::EnterRomDownloadBoot()")
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            driver = base / "usb_events_test.cc"
            driver.write_text(r'''
#include <atomic>
#include <cassert>
#include <string>
#include <vector>
#define HOME_TF_MOUNT_POINT "/sdcard"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
#define RTC_CNTL_OPTION1_REG 0
#define RTC_CNTL_FORCE_DOWNLOAD_BOOT 1
#define REG_WRITE(a, b) ((void)(a), (void)(b))
using esp_err_t = int;
constexpr int ESP_OK = 0;
inline void vTaskDelay(unsigned) {}
inline void xTaskNotifyGive(void*) {}
inline bool tud_mounted() { return true; }
inline bool tud_suspended() { return false; }
inline std::vector<std::string> g_events;
inline void tinyusb_msc_delete_storage(void*) { g_events.push_back("delete_storage"); }
inline void tinyusb_driver_uninstall() { g_events.push_back("uninstall_usb"); }
inline void esp_restart() { g_events.push_back("restart"); }
using usb_phy_handle_t = void*;
enum { USB_PHY_CTRL_SERIAL_JTAG = 1, USB_PHY_TARGET_INT = 1 };
struct usb_phy_config_t { int controller; int target; };
inline int usb_new_phy(usb_phy_config_t*, usb_phy_handle_t*) { return ESP_OK; }
class HomeUsbCdc {
public:
    static HomeUsbCdc& GetInstance() { static HomeUsbCdc c; return c; }
    void StopConsole() { g_events.push_back("stop_console"); }
};
class HomeTfPlayer {
public:
    static HomeTfPlayer& GetInstance() { static HomeTfPlayer p; return p; }
    void OnBeforeStorageUnmount() { g_events.push_back("before_unmount"); }
    void OnStorageMountedLocal(const char* mp) { g_events.push_back(std::string("mount_local:") + mp); }
    void OnStorageUsbExposed() { g_events.push_back("usb_exposed"); }
    void OnStorageAbsent() { g_events.push_back("absent"); }
};
using tinyusb_msc_storage_handle_t = void*;
enum tinyusb_msc_mount_point_t { TINYUSB_MSC_STORAGE_MOUNT_USB = 0, TINYUSB_MSC_STORAGE_MOUNT_APP = 1 };
enum tinyusb_msc_event_id_t {
    TINYUSB_MSC_EVENT_MOUNT_START,
    TINYUSB_MSC_EVENT_MOUNT_COMPLETE,
    TINYUSB_MSC_EVENT_MOUNT_FAILED,
    TINYUSB_MSC_EVENT_FORMAT_REQUIRED,
    TINYUSB_MSC_EVENT_FORMAT_FAILED,
};
struct tinyusb_msc_event_t { tinyusb_msc_event_id_t id; tinyusb_msc_mount_point_t mount_point; };
struct HomeTfUsbStorage {
    void* task_ = nullptr;
    void* storage_hdl_ = reinterpret_cast<void*>(1);
    std::atomic<bool> mounted_to_app_{false}, exposed_to_usb_{false};
    std::atomic<bool> self_changing_mount_{false}, host_ejected_pending_{false};
    std::atomic<bool> format_required_seen_{false};
    static void OnMscStorageEvent(tinyusb_msc_storage_handle_t, tinyusb_msc_event_t*, void*);
    void EnterRomDownloadBoot();
};
static constexpr char kTag[] = "Test";
''' + on_msc + "\n" + enter_boot + r'''
int main() {
    HomeTfUsbStorage s;
    tinyusb_msc_event_t e{};
    // MOUNT_START with MOUNT_APP triggers OnBeforeStorageUnmount.
    e = {TINYUSB_MSC_EVENT_MOUNT_START, TINYUSB_MSC_STORAGE_MOUNT_APP};
    HomeTfUsbStorage::OnMscStorageEvent(nullptr, &e, &s);
    assert(g_events.size() == 1 && g_events[0] == "before_unmount");
    // MOUNT_START with MOUNT_USB does NOT trigger OnBeforeStorageUnmount.
    e = {TINYUSB_MSC_EVENT_MOUNT_START, TINYUSB_MSC_STORAGE_MOUNT_USB};
    HomeTfUsbStorage::OnMscStorageEvent(nullptr, &e, &s);
    assert(g_events.size() == 1);
    // MOUNT_COMPLETE(MOUNT_APP) triggers OnStorageMountedLocal.
    e = {TINYUSB_MSC_EVENT_MOUNT_COMPLETE, TINYUSB_MSC_STORAGE_MOUNT_APP};
    HomeTfUsbStorage::OnMscStorageEvent(nullptr, &e, &s);
    assert(g_events.back() == "mount_local:/sdcard");
    // FORMAT_REQUIRED and FORMAT_FAILED both trigger OnStorageAbsent.
    e = {TINYUSB_MSC_EVENT_FORMAT_REQUIRED, TINYUSB_MSC_STORAGE_MOUNT_APP};
    HomeTfUsbStorage::OnMscStorageEvent(nullptr, &e, &s);
    assert(g_events.back() == "absent" && s.format_required_seen_.load());
    g_events.clear();
    e = {TINYUSB_MSC_EVENT_FORMAT_FAILED, TINYUSB_MSC_STORAGE_MOUNT_APP};
    HomeTfUsbStorage::OnMscStorageEvent(nullptr, &e, &s);
    assert(g_events.size() == 1 && g_events[0] == "absent");
    // EnterRomDownloadBoot calls before_unmount strictly before delete_storage.
    g_events.clear();
    s.EnterRomDownloadBoot();
    assert(g_events.size() == 5);
    assert(g_events[0] == "stop_console");
    assert(g_events[1] == "before_unmount");
    assert(g_events[2] == "delete_storage");
    assert(g_events[3] == "uninstall_usb");
    assert(g_events[4] == "restart");
    return 0;
}
''', encoding="utf-8")
            exe = base / "usb_events_test"
            res = subprocess.run(
                compiler + ["-std=c++17", "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
                            str(driver), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
