"""Run the production worker/exporter with only IDF OS, USB and flash replaced."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_home_local_log_export import Decoder

ROOT = Path(__file__).resolve().parents[2]

FAKE = r'''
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
#include <thread>
#include <vector>
constexpr int ESP_OK=0, pdTRUE=1, pdPASS=1;
constexpr int MALLOC_CAP_SPIRAM=1, MALLOC_CAP_8BIT=2;
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGE(tag,...) ((void)(tag))
inline std::atomic<bool> stop_worker{false};
struct Stop {};
struct Queue {
    size_t capacity,size; std::mutex mutex; std::condition_variable changed;
    std::deque<std::vector<char>> values;
};
using QueueHandle_t=Queue*;
inline QueueHandle_t xQueueCreate(size_t count,size_t size) { return new Queue{count,size,{},{},{}}; }
inline void vQueueDelete(QueueHandle_t q) { delete q; }
inline int xQueueSend(QueueHandle_t q,const void* data,unsigned ticks) {
    assert(ticks==0); std::lock_guard<std::mutex> lock(q->mutex);
    if(q->values.size()==q->capacity) return 0;
    auto p=static_cast<const char*>(data); q->values.emplace_back(p,p+q->size);
    q->changed.notify_all(); return pdTRUE;
}
inline int xQueueReceive(QueueHandle_t q,void* data,unsigned ticks) {
    std::unique_lock<std::mutex> lock(q->mutex);
    q->changed.wait_for(lock,std::chrono::milliseconds(ticks),[&]{return !q->values.empty() || stop_worker;});
    if(stop_worker) throw Stop{};
    if(q->values.empty()) return 0;
    memcpy(data,q->values.front().data(),q->size); q->values.pop_front(); return pdTRUE;
}
inline bool task_ok=true, alloc_ok=true;
inline std::vector<unsigned> task_stacks;
inline int xTaskCreate(void (*)(void*),const char*,unsigned stack,void*,int,void*) {
    task_stacks.push_back(stack); return task_ok?pdPASS:0;
}
inline void vTaskDelete(void*) {}
inline void vTaskDelay(unsigned) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
inline std::atomic<int64_t> clock_offset{0};
inline int64_t esp_timer_get_time() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count()+clock_offset;
}
inline uint32_t esp_random() { return 0x12345678; }
inline void* heap_caps_malloc(size_t size,int flags) { assert(flags==3); return alloc_ok?malloc(size):nullptr; }
inline void heap_caps_free(void* p) { free(p); }
enum esp_partition_subtype_t { LOG_SUBTYPE=0x40 };
constexpr int ESP_PARTITION_TYPE_DATA=1;
struct esp_partition_t { size_t size,address; bool encrypted; };
inline esp_partition_t partition{1024*1024,0xf00000,false};
inline std::vector<uint8_t> flash(1024*1024,255);
inline std::atomic<unsigned> writes{0};
inline const esp_partition_t* esp_partition_find_first(int type,esp_partition_subtype_t subtype,const char* label) {
    assert(type==1 && subtype==0x40 && strcmp(label,"logs")==0); return &partition;
}
inline int esp_partition_read(const esp_partition_t*,size_t off,void* data,size_t size) {
    assert(off+size<=flash.size()); memcpy(data,flash.data()+off,size); return ESP_OK;
}
inline int esp_partition_write(const esp_partition_t*,size_t off,const void* data,size_t size) {
    assert(off+size<=flash.size()); auto p=static_cast<const uint8_t*>(data);
    for(size_t i=0;i<size;++i) { assert((flash[off+i]&p[i])==p[i]); flash[off+i]&=p[i]; }
    ++writes; return ESP_OK;
}
inline int esp_partition_erase_range(const esp_partition_t*,size_t off,size_t size) {
    assert(off%4096==0 && size%4096==0 && off+size<=flash.size());
    std::fill(flash.begin()+off,flash.begin()+off+size,255); return ESP_OK;
}
struct usb_serial_jtag_driver_config_t { unsigned tx_buffer_size,rx_buffer_size; };
inline bool usb_serial_jtag_is_driver_installed() { return true; }
inline int usb_serial_jtag_driver_install(usb_serial_jtag_driver_config_t*) { return ESP_OK; }
inline void usb_serial_jtag_vfs_use_driver() {}
inline int usb_serial_jtag_read_bytes(void*,unsigned,unsigned) { return 0; }
inline std::string serial_output;
inline std::function<void()> on_send;
inline int usb_serial_jtag_write_bytes(const void* data,size_t size,unsigned timeout) {
    assert(timeout<=20); serial_output.append(static_cast<const char*>(data),size);
    if(on_send) on_send(); return size;
}
'''

SOURCE = r'''
#include "home_local_log.cc"
int main() {
    auto& log=HomeLocalLog::GetInstance();
    assert(!log.Record("boot","app",0));
    partition.address=0xe00000; assert(!log.Start()); partition.address=0xf00000;
    partition.encrypted=true; assert(!log.Start()); partition.encrypted=false;
    task_ok=false; assert(!log.Start()); task_ok=true;
    assert(log.Start()); assert(task_stacks[1]>=12288);
    assert(!log.Record("bad type","app",0));
    assert(log.Record("stt","server",42,"你好小妹妹\n\"test\""));
    log.SetTimeReliable(true);
    assert(log.Record("tts_text","server",42,std::string(600,'x')));
    assert(log.Record("unicode","server",42,std::string(511,'x')+"你"));
    assert(log.Record("invalid_utf8","server",42,std::string("\xff",1)));
    unsigned accepted=4;
    while(log.Record("state","app",42)) ++accepted;
    assert(accepted==32 && log.GetStats().dropped==3 && log.GetStats().truncated==2);
    std::thread worker([] { try { StorageTask(nullptr); } catch(const Stop&) {} });
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(writes<64 && std::chrono::steady_clock::now()<deadline) std::this_thread::yield();
    assert(log.GetStats().ready && writes>=64);
    alloc_ok=false; assert(!Export()); alloc_ok=true;
    std::atomic<unsigned> live_accepted{0};
    on_send=[&] { if(log.Record("during_export","app",99,"still recording")) ++live_accepted; };
    assert(Export()); assert(live_accepted>0);
    const auto first=serial_output;
    serial_output.clear(); on_send=nullptr;
    assert(Export());
    stop_worker=true; runtime.queue->changed.notify_all(); worker.join();
    std::cout<<first<<"\nTEST_SECOND_EXPORT\n"<<serial_output;
    vQueueDelete(runtime.queue);
}
'''


class HomeLogRuntimeTests(unittest.TestCase):
    def compile_run(self, source, fake=FAKE):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires a host C++ compiler")
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            for name in ("driver/usb_serial_jtag.h", "driver/usb_serial_jtag_vfs.h", "esp_heap_caps.h",
                         "esp_log.h", "esp_partition.h", "esp_random.h", "esp_timer.h",
                         "freertos/FreeRTOS.h", "freertos/queue.h", "freertos/task.h"):
                path = base / name
                path.parent.mkdir(exist_ok=True)
                path.write_text('#include "fake.h"\n')
            (base / "fake.h").write_text(fake)
            (base / "sdkconfig.h").write_text("#define CONFIG_HOME_LOCAL_LOGS 1\n")
            (base / "test.cc").write_text(source)
            result = subprocess.run(compiler + ["-std=c++17", "-pthread", "-I", str(base), "-I",
                str(ROOT / "main"), str(base / "test.cc"), str(ROOT / "main/home_local_log_store.cc"),
                "-o", str(base / "test")], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(base / "test")], capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            return result.stdout

    def test_bounded_producers_real_encoder_and_live_writes_during_export(self):
        first, second = self.compile_run(SOURCE).split(b"TEST_SECOND_EXPORT\n")
        decoded = []
        for stream in (first, second):
            decoder = Decoder()
            for line in stream.splitlines(keepends=True):
                if not decoder.done:
                    decoder.feed(line)
            self.assertTrue(decoder.done)
            import json
            decoded.append([json.loads(line) for line in decoder.data.splitlines()])
        stt = next(row for row in decoded[0] if row.get("type") == "stt")
        self.assertEqual(stt["text"], '你好小妹妹\n"test"')
        self.assertIsNone(stt["unix_ms"])
        tts = next(row for row in decoded[0] if row.get("type") == "tts_text")
        self.assertGreater(tts["unix_ms"], 0)
        self.assertEqual(len(tts["text"]), 512)
        self.assertFalse(any(row.get("type") == "during_export" for row in decoded[0]))
        self.assertTrue(any(row.get("type") == "during_export" for row in decoded[1]))

    def test_nearly_full_export_at_100hz_ticks_has_no_per_frame_sleep(self):
        # At 100Hz, the old vTaskDelay(1) per 64-byte frame spent >150s on
        # scheduler delays alone. Advance a virtual clock so regression fails
        # against the real 90-second deadline without a 90-second wall-clock test.
        fake = FAKE.replace("#define pdMS_TO_TICKS(ms) (ms)", "#define pdMS_TO_TICKS(ms) ((ms)/10)")
        fake = fake.replace(
            "inline void vTaskDelay(unsigned) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }\n"
            "inline std::atomic<int64_t> clock_offset{0};",
            "inline std::atomic<int64_t> clock_offset{0};\n"
            "inline void vTaskDelay(unsigned ticks) { clock_offset+=ticks*10000; "
            "std::this_thread::sleep_for(std::chrono::milliseconds(1)); }")
        source = r'''
        #include "home_local_log.cc"
        int main() {
            runtime.flash.partition=&partition; home_log::Store seed(runtime.flash); assert(seed.Open());
            const std::string record="{\"text\":\""+std::string(3990,'x')+"\"}";
            for(int i=0;i<256;++i) assert(seed.Append(record));
            auto& log=HomeLocalLog::GetInstance(); assert(log.Start());
            std::thread worker([] { try { StorageTask(nullptr); } catch(const Stop&) {} });
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
            while(!log.GetStats().ready && std::chrono::steady_clock::now()<deadline) std::this_thread::yield();
            assert(log.GetStats().ready && Export());
            assert(clock_offset<5000000); // no frame-count-dependent scheduling delay
            stop_worker=true; runtime.queue->changed.notify_all(); worker.join();
            std::cout<<serial_output; vQueueDelete(runtime.queue);
        }
        '''
        stream = self.compile_run(source, fake)
        decoder = Decoder()
        for line in stream.splitlines(keepends=True):
            if not decoder.done:
                decoder.feed(line)
        self.assertTrue(decoder.done)
        self.assertGreater(len(decoder.data), 900000)


if __name__ == "__main__":
    unittest.main()
