"""Host regression tests for AudioService external streaming PCM ingress & cancellation."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_audio_capture_pause import method, without_includes

ROOT = Path(__file__).resolve().parents[2]

DRIVER_PREFIX = r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGD(...) ((void)0)

using EventBits_t = uint32_t;
using EventGroupHandle_t = uint32_t*;
using TaskHandle_t = void*;
using esp_timer_handle_t = void*;
using esp_ae_rate_cvt_handle_t = void*;
using srmodel_list_t = int;

inline void esp_timer_stop(esp_timer_handle_t) {}
inline void esp_timer_start_periodic(esp_timer_handle_t, uint64_t) {}
inline EventBits_t xEventGroupGetBits(EventGroupHandle_t g) { return g ? *g : 0; }
inline void esp_opus_dec_reset(void*) {}

struct AudioStreamPacket {
    int sample_rate = 16000;
    int frame_duration = 60;
    uint32_t timestamp = 0;
    uint32_t playback_id = 0;
    uint32_t media_position_ms = 0;
    uint64_t source_channel_token = 0;
    uint64_t source_request_id = 0;
    std::vector<uint8_t> payload;
};

struct OutputVolumeStatus { int volume = 50; bool applied = true; };

struct AudioCodec {
    bool output_en = false;
    std::mutex io_mutex;
    std::condition_variable io_cv;
    bool block_output = false;
    bool in_output = false;
    int output_calls = 0;
    size_t total_samples = 0;
    bool output_enabled() const { return output_en; }
    void EnableOutput(bool en) { output_en = en; }
    bool SupportsCheckedOutput() const { return true; }
    OutputVolumeStatus GetOutputVolumeStatus() const { return {50, output_en}; }
    void OutputData(std::vector<int16_t>& pcm) {
        std::unique_lock<std::mutex> lock(io_mutex);
        in_output = true;
        io_cv.notify_all();
        io_cv.wait(lock, [&] { return !block_output; });
        ++output_calls;
        total_samples += pcm.size();
        in_output = false;
        io_cv.notify_all();
    }
    bool OutputDataChecked(std::vector<int16_t>& pcm) {
        OutputData(pcm);
        return true;
    }
};

struct AudioEngine {};
struct AudioDebugger {};
struct OggDemuxer {};

#define private public
'''

DRIVER_MAIN = r'''
AudioService::AudioService() { event_group_ = nullptr; }
AudioService::~AudioService() {}
void AudioService::CancelLocalSound(uint32_t) {}
bool AudioService::IsLocalSoundCurrentLocked(uint32_t) const { return false; }
void AudioService::FinishLocalSoundPacketLocked(uint32_t, bool) {}
void AudioService::RemoveLocalSoundPacketsLocked(uint32_t) {}

int main() {
    AudioService svc;
    AudioCodec codec;
    svc.codec_ = &codec;
    int drained_events = 0;
    AudioServiceCallbacks cbs;
    cbs.on_playback_drained = [&] { ++drained_events; };
    svc.SetCallbacks(cbs);

    // 1. Rejected when service_stopped_ or asset_update_prepared_.
    assert(svc.service_stopped_.load());
    assert(svc.BeginExternalPlayback() == 0);
    svc.service_stopped_.store(false);
    svc.asset_update_prepared_.store(true);
    assert(svc.BeginExternalPlayback() == 0);
    svc.asset_update_prepared_.store(false);

    // 2. Enqueue up to MAX_PLAYBACK_TASKS_IN_QUEUE (2), third push hits backpressure timeout.
    const uint32_t gen1 = svc.BeginExternalPlayback();
    assert(gen1 != 0);
    assert(svc.IsExternalPlaybackActive());
    assert(!svc.PushExternalPlaybackPcm(0, std::vector<int16_t>(16, 1), 10));
    assert(!svc.PushExternalPlaybackPcm(gen1, std::vector<int16_t>{}, 10));
    assert(svc.PushExternalPlaybackPcm(gen1, std::vector<int16_t>(1440, 100), 50));
    assert(!svc.IsPlaybackIdle());
    assert(!svc.playback_drained_notified_);
    assert(svc.PushExternalPlaybackPcm(gen1, std::vector<int16_t>(1440, 200), 50));
    // Queue is full (2/2): third push times out cleanly.
    assert(!svc.PushExternalPlaybackPcm(gen1, std::vector<int16_t>(1440, 300), 30));

    // 3. CancelExternalPlayback immediately drains queued tasks and fires on_playback_drained.
    svc.CancelExternalPlayback(gen1);
    assert(!svc.IsExternalPlaybackActive());
    assert(svc.IsPlaybackIdle());
    assert(drained_events == 1);
    // Repeated cancel is idempotent and does not double-fire drained.
    svc.CancelExternalPlayback(gen1);
    assert(drained_events == 1);

    // 4. AudioOutputTask outputs external PCM, refreshes last_output_time_, and ignores diagnostics.
    const auto before_time = svc.last_output_time_;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const uint32_t gen2 = svc.BeginExternalPlayback();
    assert(gen2 != 0 && gen2 != gen1);
    std::thread output_thread([&] { svc.AudioOutputTask(); });
    assert(svc.PushExternalPlaybackPcm(gen2, std::vector<int16_t>(1440, 42), 200));
    {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!svc.IsPlaybackIdle() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    assert(codec.output_en);
    assert(codec.output_calls == 1);
    assert(codec.total_samples == 1440);
    assert(svc.last_output_time_ > before_time);
    assert(svc.debug_statistics_.playback_count == 1);
    assert(drained_events == 2);

    // 5. Blocked push wakes immediately when CancelExternalPlayback(0) is called.
    {
        std::lock_guard<std::mutex> lk(codec.io_mutex);
        codec.block_output = true;
    }
    assert(svc.PushExternalPlaybackPcm(gen2, std::vector<int16_t>(1440, 1), 200));
    {
        std::unique_lock<std::mutex> lk(codec.io_mutex);
        codec.io_cv.wait(lk, [&] { return codec.in_output; });
    }
    assert(svc.PushExternalPlaybackPcm(gen2, std::vector<int16_t>(1440, 2), 200));
    assert(svc.PushExternalPlaybackPcm(gen2, std::vector<int16_t>(1440, 3), 200));
    std::atomic<bool> push_done{false};
    bool push_result = true;
    std::thread producer([&] {
        push_result = svc.PushExternalPlaybackPcm(gen2, std::vector<int16_t>(1440, 4), 2000);
        push_done.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    assert(!push_done.load());
    const auto cancel_start = std::chrono::steady_clock::now();
    svc.CancelExternalPlayback(0);
    producer.join();
    const auto cancel_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - cancel_start).count();
    assert(!push_result);
    assert(cancel_ms < 200);
    assert(!svc.IsExternalPlaybackActive());

    // Unblock in-flight output and shut down AudioOutputTask cleanly.
    {
        std::lock_guard<std::mutex> lk(codec.io_mutex);
        codec.block_output = false;
    }
    codec.io_cv.notify_all();
    {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!svc.IsPlaybackIdle() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    // Cancelled queued tasks (2 & 3) were purged and never written to codec.
    assert(codec.output_calls == 2);

    // 6. ResetDecoder cancels active external playback too.
    const uint32_t gen3 = svc.BeginExternalPlayback();
    assert(gen3 != 0 && svc.IsExternalPlaybackActive());
    svc.ResetDecoder();
    assert(!svc.IsExternalPlaybackActive());

    svc.service_stopped_.store(true);
    svc.audio_queue_cv_.notify_all();
    output_thread.join();
    return 0;
}
'''


class AudioServiceExternalIngressTests(unittest.TestCase):
    def test_external_pcm_ingress_backpressure_cancel_and_power_timestamp(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires a host C++ compiler")
        header = without_includes((ROOT / "main/audio/audio_service.h").read_text(encoding="utf-8"))
        header = '#include "fixed_queue.h"\n' + header
        names = [
            "AudioService::SetCallbacks(",
            "AudioService::BeginExternalPlayback()",
            "AudioService::PushExternalPlaybackPcm(",
            "AudioService::CancelExternalPlayback(",
            "AudioService::IsExternalPlaybackActive() const",
            "AudioService::RemoveExternalPlaybackTasksLocked(",
            "AudioService::AudioOutputTask()",
            "AudioService::IsPlaybackDrainedLocked() const",
            "AudioService::MarkPlaybackDrainedLocked()",
            "AudioService::IsPlaybackIdle()",
            "AudioService::ResetDecoder()",
        ]
        methods = "\n".join(method("main/audio/audio_service.cc", name) for name in names)
        program = DRIVER_PREFIX + header + "\n#undef private\n" + methods + DRIVER_MAIN
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            (base / "esp_system.h").write_text(
                "#pragma once\n#include <cstdlib>\n"
                "inline void esp_system_abort(const char*) { std::abort(); }\n",
                encoding="utf-8",
            )
            src = base / "ingress_test.cc"
            exe = base / "ingress_test"
            src.write_text(program, encoding="utf-8")
            compiled = subprocess.run(
                compiler + ["-std=c++17", "-pthread", "-fsanitize=undefined",
                            "-fno-sanitize-recover=undefined",
                            "-DCONFIG_HOME_LOCAL_LOGS=0",
                            "-I", str(base), "-I", str(ROOT / "main/audio"),
                            str(src), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stderr)


if __name__ == "__main__":
    unittest.main()
