"""Run the real decode/output tasks with checked-codec boundary receipts."""

from pathlib import Path
import subprocess
import tempfile
import unittest

from test_audio_capture_pause import PLATFORM, method, source, without_includes
from test_checked_settings import compiler_command
from test_local_sound import LOCAL_PLATFORM


CHECKS = r'''
struct Receipt {
    uint64_t token, interaction;
    uint32_t generation;
};
int main(int argc, char** argv) {
    assert(argc == 2);
    const std::string scenario = argv[1];
    AudioCodec codec;
    AudioService audio;
    audio.codec_ = &codec;
    audio.service_stopped_ = false;
    audio.opus_decoder_ = reinterpret_cast<void*>(1);
    audio.decoder_frame_size_ = 960;
    audio.decoder_sample_rate_ = 16000;
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<Receipt> starts;
    std::vector<std::string> order;
    int drains = 0;
    AudioServiceCallbacks callbacks;
#if CONFIG_HOME_LOCAL_LOGS
    callbacks.on_conversation_output_started = [&](uint64_t token, uint64_t interaction,
                                                   uint32_t generation) {
        // A synchronous service query would deadlock if the callback held its lock.
        audio.IsPlaybackIdle();
        std::lock_guard<std::mutex> lock(mutex);
        starts.push_back({token, interaction, generation});
        order.push_back("started");
        cv.notify_all();
    };
#endif
    callbacks.on_playback_drained = [&] {
        std::lock_guard<std::mutex> lock(mutex);
        ++drains;
        order.push_back("drained");
        cv.notify_all();
    };
    audio.SetCallbacks(callbacks);
    std::thread decoder([&] { audio.OpusCodecTask(); });
    std::thread output([&] { audio.AudioOutputTask(); });
    auto enqueue = [&](uint64_t token = 77, uint64_t interaction = 42,
                       uint32_t playback_id = 0) {
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->payload = {24};
        packet->source_channel_token = token;
        packet->source_request_id = 999; // Health request must not become a log interaction.
        packet->playback_id = playback_id;
#if CONFIG_HOME_LOCAL_LOGS
        packet->log_interaction_id = interaction;
#else
        (void)interaction;
#endif
        assert(audio.PushPacketToDecodeQueue(std::move(packet)));
    };
    auto drained = [&](int count) {
        std::unique_lock<std::mutex> lock(mutex);
        assert(cv.wait_for(lock, 3s, [&] { return drains >= count; }));
    };
    if (scenario == "success") {
        enqueue(); drained(1);
        // Queue starvation inside one generation must not create another start.
        enqueue(); drained(2);
        assert(starts.size() == 1);
        assert(starts[0].token == 77 && starts[0].interaction == 42 && starts[0].generation == 0);
        assert(order == std::vector<std::string>({"started", "drained", "drained"}));
        assert(output_attempts == 2 && legacy_writes == 0);
    } else if (scenario == "failure-retry") {
        output_fail_visit = 1;
        enqueue(); drained(1);
        assert(starts.empty());
        enqueue(); drained(2);
        enqueue(); drained(3);
        assert(starts.size() == 1 && starts[0].interaction == 42);
        assert(output_attempts == 3 && legacy_writes == 0);
    } else if (scenario == "muted" || scenario == "write-failed" ||
               scenario == "enable-failed" || scenario == "empty" || scenario == "decode-failed") {
        if (scenario == "muted") codec.volume = 0;
        if (scenario == "write-failed") codec.write_ok = false;
        if (scenario == "enable-failed") codec.enable_ok = false;
        if (scenario == "empty") decode_empty = true;
        if (scenario == "decode-failed") decode_ok = false;
        enqueue(); drained(1);
        assert(starts.empty() && legacy_writes == 0);
    } else if (scenario == "provenance") {
        enqueue(0); drained(1);       // Local Ogg / audio test has no conversation channel.
        enqueue(77, 0); drained(2);   // Missing log identity must not be inferred from health.
        enqueue(77, 42, 9); drained(3); // Notify retains its own output path.
        {
            std::lock_guard<std::mutex> lock(audio.audio_queue_mutex_);
            audio.local_sound_active_generation_ = 1;
            audio.local_sound_live_generation_ = 1;
            audio.local_sound_deadline_ = std::chrono::steady_clock::now() + 3s;
            audio.local_sound_pending_packets_ = 1;
            AudioTask task;
            task.type = kAudioTaskTypeDecodeToPlaybackQueue;
            task.pcm = {1, 2};
            task.local_sound_generation = 1;
            // Even a mislabelled local task can never emit a conversation receipt.
#if CONFIG_HOME_LOCAL_LOGS
            task.source_channel_token = 77;
            task.log_interaction_id = 42;
#endif
            audio.audio_playback_queue_.push_back(std::move(task));
            audio.playback_drained_notified_ = false;
            audio.audio_queue_cv_.notify_all();
        }
        drained(4);
        assert(starts.empty() && legacy_writes == 3 && output_attempts == 1);
        enqueue(); drained(5);
        assert(starts.size() == 1 && starts[0].interaction == 42);
    } else if (scenario == "unsupported") {
        codec.supported = false;
        enqueue(); drained(1);
        assert(starts.empty() && legacy_writes == 1 && output_attempts == 0);
        codec.supported = true;
        enqueue(); drained(2);
        assert(starts.size() == 1 && output_attempts == 1);
    } else if (scenario == "disabled") {
        enqueue(); drained(1);
        enqueue(); drained(2);
        assert(starts.empty() && output_attempts == 0 && legacy_writes == 2);
    } else if (scenario == "reset") {
        enqueue(); drained(1);
        audio.ResetDecoder();
        enqueue(88, 43); drained(2);
        assert(starts.size() == 2);
        assert(starts[0].generation == 0 && starts[1].generation == 1);
        assert(starts[1].token == 88 && starts[1].interaction == 43);
    } else if (scenario == "inflight-reset") {
        hold_output = true;
        enqueue(); output_gate.Until(1);
        audio.ResetDecoder();
        {
            std::lock_guard<std::mutex> lock(mutex);
            assert(starts.empty() && drains == 0);
        }
        enqueue(88, 43);
        output_gate.Release();
        drained(1);
        assert(starts.size() == 2);
        assert(starts[0].token == 77 && starts[0].interaction == 42 && starts[0].generation == 0);
        assert(starts[1].token == 88 && starts[1].interaction == 43 && starts[1].generation == 1);
        assert(order == std::vector<std::string>({"started", "started", "drained"}));
    }
    audio.service_stopped_ = true;
    audio.audio_queue_cv_.notify_all();
    decoder.join();
    output.join();
}
'''


class HomePlaybackLogTests(unittest.TestCase):
    def run_driver(self, scenario, enabled=True):
        header = source("main/audio/audio_service.h")
        self.assertIn("on_conversation_output_started", header,
                      "checked conversation output receipt has not been implemented")
        platform = PLATFORM[:PLATFORM.index("    struct AudioCodec {")]
        platform = platform.replace(
            "inline int esp_opus_dec_decode(void*, void*, void*, void*) { return -1; }", "")
        packet_header = source("main/protocols/protocol.h")
        start = packet_header.index("struct AudioStreamPacket {")
        packet_header = packet_header[start:packet_header.index("\n};", start) + 3]
        platform += LOCAL_PLATFORM + packet_header + "\nstruct AudioDebugger {};\nstruct AudioEngine {};\n"
        header = without_includes(header).replace("private:", "public:")
        header = header.replace("std::condition_variable audio_queue_cv_;",
                                "TrackedConditionVariable audio_queue_cv_;")
        names = ["AudioService::AudioService()", "AudioService::~AudioService()",
                 "AudioService::CancelLocalSound(", "AudioService::IsLocalSoundCurrentLocked(",
                 "AudioService::FinishLocalSoundPacketLocked(",
                 "AudioService::RemoveLocalSoundPacketsLocked(", "AudioService::ResetDecoder()",
                 "AudioService::AudioOutputTask()", "AudioService::OpusCodecTask()",
                 "AudioService::IsPlaybackIdle()", "AudioService::IsPlaybackDrainedLocked()",
                 "AudioService::MarkPlaybackDrainedLocked()",
                 "AudioService::PushPacketToDecodeQueue(", "AudioService::SetCallbacks("]
        program = (platform + without_includes(source("main/audio/fixed_queue.h")) +
                   without_includes(source("main/audio/demuxer/ogg_demuxer.h")) + header +
                   "\n".join(method("main/audio/audio_service.cc", name) for name in names) +
                   "\nvoid AudioService::SetDecodeSampleRate(int,int) {}\n" + CHECKS)
        with tempfile.TemporaryDirectory() as folder:
            build = Path(folder)
            cpp, binary = build / "playback.cc", build / "playback"
            cpp.write_text(program, encoding="utf-8")
            result = subprocess.run(compiler_command() + ["-std=c++17", "-pthread",
                                    f"-DCONFIG_HOME_LOCAL_LOGS={int(enabled)}", str(cpp),
                                    "-o", str(binary)], capture_output=True, text=True, timeout=45)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary), scenario], capture_output=True,
                                    text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_first_successful_output_emits_original_interaction_once_per_generation(self):
        self.run_driver("success")

    def test_failed_write_does_not_consume_first_successful_output_receipt(self):
        self.run_driver("failure-retry")

    def test_silent_or_failed_output_never_claims_started(self):
        for scenario in ("muted", "write-failed", "enable-failed", "empty", "decode-failed"):
            with self.subTest(scenario=scenario):
                self.run_driver(scenario)

    def test_local_notify_and_missing_provenance_never_claim_conversation_output(self):
        self.run_driver("provenance")

    def test_unsupported_codec_keeps_legacy_output_without_claiming_started(self):
        self.run_driver("unsupported")

    def test_disabled_logging_keeps_legacy_output(self):
        self.run_driver("disabled", enabled=False)

    def test_decoder_reset_allows_the_next_generation_receipt(self):
        self.run_driver("reset")

    def test_inflight_write_after_reset_keeps_original_source_before_drained(self):
        self.run_driver("inflight-reset")


if __name__ == "__main__":
    unittest.main()
