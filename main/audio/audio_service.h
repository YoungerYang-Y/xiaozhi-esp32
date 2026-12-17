#ifndef AUDIO_SERVICE_H
#define AUDIO_SERVICE_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string_view>

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <model_path.h>
#include "esp_ae_rate_cvt.h"
#include "esp_audio_enc.h"
#include "esp_audio_types.h"
#include "esp_opus_dec.h"
#include "esp_opus_enc.h"

#include "audio_codec.h"
#include "audio_debugger.h"
#include "audio_engine.h"
#include "fixed_queue.h"
#include "ogg_demuxer.h"
#include "protocol.h"
#if CONFIG_HOME_LOCAL_LOGS
#include "conversation_audio_diagnostics.h"
#endif

/*
 * There are two types of audio data flow:
 * 1. (MIC) -> [Audio Engine] -> {Encode Queue} -> [Opus Encoder] -> {Send Queue} -> (Server)
 * 2. (Server) -> {Decode Queue} -> [Opus Decoder] -> {Playback Queue} -> (Speaker)
 *
 * We use dedicated tasks for input, output, and Opus encoding/decoding.
 *
 * Decode Queue and Send Queue are the main queues, because Opus packets are quite smaller than PCM
 * packets.
 *
 */

#define OPUS_FRAME_DURATION_MS 60
#define MAX_ENCODE_TASKS_IN_QUEUE 2
#define MAX_PLAYBACK_TASKS_IN_QUEUE 2
#define MAX_DECODE_PACKETS_IN_QUEUE (1200 / OPUS_FRAME_DURATION_MS)
#define MAX_SEND_PACKETS_IN_QUEUE (2400 / OPUS_FRAME_DURATION_MS)
#define AUDIO_TESTING_MAX_DURATION_MS 10000
#define MAX_TIMESTAMPS_IN_QUEUE 3

#define AUDIO_POWER_TIMEOUT_MS 15000
#define AUDIO_POWER_CHECK_INTERVAL_MS 1000

#define AS_EVENT_AUDIO_TESTING_RUNNING (1 << 0)
#define AS_EVENT_WAKE_WORD_RUNNING (1 << 1)
#define AS_EVENT_AUDIO_PROCESSOR_RUNNING (1 << 2)
#define AS_EVENT_LOCAL_COMMAND_RUNNING (1 << 3)
#define AS_EVENT_AUDIO_INPUT_STOP_REQUEST (1 << 4)

#define AS_OPUS_GET_FRAME_DRU_ENUM(duration_ms)                  \
    ((duration_ms) == 5     ? ESP_OPUS_ENC_FRAME_DURATION_5_MS   \
     : (duration_ms) == 10  ? ESP_OPUS_ENC_FRAME_DURATION_10_MS  \
     : (duration_ms) == 20  ? ESP_OPUS_ENC_FRAME_DURATION_20_MS  \
     : (duration_ms) == 40  ? ESP_OPUS_ENC_FRAME_DURATION_40_MS  \
     : (duration_ms) == 60  ? ESP_OPUS_ENC_FRAME_DURATION_60_MS  \
     : (duration_ms) == 80  ? ESP_OPUS_ENC_FRAME_DURATION_80_MS  \
     : (duration_ms) == 100 ? ESP_OPUS_ENC_FRAME_DURATION_100_MS \
     : (duration_ms) == 120 ? ESP_OPUS_ENC_FRAME_DURATION_120_MS \
                            : -1)

#define AS_OPUS_ENC_CONFIG()                                                                   \
    {                                                                                          \
        .sample_rate = ESP_AUDIO_SAMPLE_RATE_16K,                                              \
        .channel = ESP_AUDIO_MONO,                                                             \
        .bits_per_sample = ESP_AUDIO_BIT16,                                                    \
        .bitrate = ESP_OPUS_BITRATE_AUTO,                                                      \
        .frame_duration =                                                                      \
            (esp_opus_enc_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(OPUS_FRAME_DURATION_MS), \
        .application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO,                                    \
        .complexity = 0,                                                                       \
        .enable_fec = false,                                                                   \
        .enable_dtx = true,                                                                    \
        .enable_vbr = true,                                                                    \
    }

struct AudioServiceCallbacks {
    std::function<void(void)> on_send_queue_available;
    std::function<void(const std::string&)> on_wake_word_detected;
    std::function<void(bool)> on_vad_change;
    std::function<void(const std::string&, uint64_t)> on_local_command;
    std::function<void(void)> on_audio_testing_queue_full;
    // Fired when the decode/playback queues and their in-flight work are drained.
    std::function<void(void)> on_playback_drained;
    std::function<void(uint32_t playback_id, uint32_t media_position_ms)> on_playback_progress;
    // Called outside service locks on the local worker. Callers must Schedule
    // application mutations and correlate ids. Admission alone never fires started.
    // A successful in-flight write is a monotonic fact: started can arrive after
    // cancellation, always before finished. Keep cancelled ids until finished.
    std::function<void(uint32_t id)> on_local_sound_started;
    std::function<void(uint32_t id, bool completed)> on_local_sound_finished;
    // PCM decoded for accepted conversation audio; caller correlates the channel
    // token/request captured in the packet, then Schedules application work.
    // Never emitted for local/notify audio.
    std::function<void(uint64_t source_channel_token, uint64_t source_request_id)>
        on_incoming_audio_decoded;
#if CONFIG_HOME_LOCAL_LOGS
    // First successful checked codec write for conversation PCM in each playback
    // generation, outside service locks on the output task. Never local/notify audio.
    // A driver write already in flight may succeed after cancellation: retain its
    // original provenance instead of associating it with the current conversation.
    // This proves codec acceptance, not acoustic playback or full-answer completion.
    std::function<void(uint64_t source_channel_token, uint64_t log_interaction_id,
                       uint32_t playback_generation)>
        on_conversation_output_started;
    std::function<void(const ConversationAudioDiagnostics::Summary&)> on_conversation_diagnostic;
#endif
};

enum AudioTaskType {
    kAudioTaskTypeEncodeToSendQueue,
    kAudioTaskTypeEncodeToTestingQueue,
    kAudioTaskTypeDecodeToPlaybackQueue,
};

struct AudioTask {
    AudioTaskType type;
    std::vector<int16_t> pcm;
    uint32_t timestamp = 0;
    uint32_t playback_id = 0;
    uint32_t media_position_ms = 0;
    uint32_t capture_generation = 0;
    uint32_t local_sound_generation = 0;
    uint32_t external_playback_generation = 0;
    uint32_t playback_generation = 0;
#if CONFIG_HOME_LOCAL_LOGS
    uint64_t source_channel_token = 0;
    uint64_t log_interaction_id = 0;
    uint32_t diagnostic_round = 0;
#endif
};

// Keep local producer ownership out of the transport-neutral packet contract.
struct QueuedAudioPacket {
    std::unique_ptr<AudioStreamPacket> packet;
    uint32_t local_sound_generation = 0;
#if CONFIG_HOME_LOCAL_LOGS
    uint32_t diagnostic_round = 0;
#endif
    QueuedAudioPacket(std::unique_ptr<AudioStreamPacket> value, uint32_t generation = 0)
        : packet(std::move(value)), local_sound_generation(generation) {}
    AudioStreamPacket* operator->() const { return packet.get(); }
};

struct DebugStatistics {
    uint32_t input_count = 0;
    uint32_t decode_count = 0;
    uint32_t encode_count = 0;
    uint32_t playback_count = 0;
    uint32_t encode_drop_count = 0;
};

class AudioService {
public:
    AudioService();
    ~AudioService();

    void Initialize(AudioCodec* codec);
    void Start();
    void Stop();
    void EncodeWakeWord();
    std::unique_ptr<AudioStreamPacket> PopWakeWordPacket();
    const std::string& GetLastWakeWord() const;
    std::vector<std::string> GetWakeWords() const;
    bool IsVoiceDetected() const { return voice_detected_.load(); }
    bool IsIdle();
    bool IsPlaybackIdle();
    bool IsWakeWordRunning() const {
        return xEventGroupGetBits(event_group_) & AS_EVENT_WAKE_WORD_RUNNING;
    }
    bool IsAudioProcessorRunning() const {
        return xEventGroupGetBits(event_group_) & AS_EVENT_AUDIO_PROCESSOR_RUNNING;
    }
    bool IsAfeWakeWord();

    bool HasLocalCommands();
    bool StartLocalCommands(uint64_t generation);
    void StopLocalCommands();
    // Worker-only update fence. Application owns admission and restores capture
    // after Resume; the user's persistent input pause is never changed here.
    bool PrepareForAssetUpdate();
    void ResumeAfterAssetUpdate();
    void EnableWakeWordDetection(bool enable);
    void ReleaseWakeWordResources();
    void EnableVoiceProcessing(bool enable);
    void EnableAudioTesting(bool enable);
    void EnableDeviceAec(bool enable);
    void SetInputPaused(bool paused);
    bool input_paused() const { return input_paused_.load(); }
    void ResetCapture();

    void SetCallbacks(AudioServiceCallbacks& callbacks);

    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait = false,
                                 uint32_t diagnostic_round = 0);
#if CONFIG_HOME_LOCAL_LOGS
    uint32_t DiagnoseConversationStart(uint64_t channel, uint64_t interaction) {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        return conversation_diagnostics_.Start(channel, interaction, playback_generation_);
    }
    uint32_t DiagnoseConversationReceive(uint64_t channel, uint64_t interaction, bool current,
                                         bool speaking) {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        return conversation_diagnostics_.Receive(channel, interaction, playback_generation_,
                                                 current, speaking);
    }
    uint32_t DiagnoseConversationRound(uint64_t channel, uint64_t interaction) {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        return conversation_diagnostics_.CurrentId(channel, interaction);
    }
    void DiagnoseConversationEnd(uint32_t round, const char* reason) {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        conversation_diagnostics_.Close(round, reason);
    }
    void DiagnoseConversationCancel(const char* reason) {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        conversation_diagnostics_.Cancel(reason);
    }
#endif
    std::unique_ptr<AudioStreamPacket> PopPacketFromSendQueue();
    void PlaySound(const std::string_view& sound);
    // At most one owned request (64 KiB, 10 seconds, 2000 packets). Returns
    // immediately on contention/busy/unsupported; parsing and hardware run off caller.
    bool TryPlayLocalSound(std::string_view sound, uint32_t id);
    // Lock-free invalidation; the worker removes only this request's queued data.
    // id=0 cancels whichever request is current. In-flight writes still report any
    // successful start before finished(false); busy lasts until those results arrive.
    void CancelLocalSound(uint32_t id = 0);
    bool IsLocalSoundBusy() const { return local_sound_active_generation_.load() != 0; }
    uint32_t BeginExternalPlayback();
    bool PushExternalPlaybackPcm(uint32_t external_generation, std::vector<int16_t>&& pcm,
                                 uint32_t timeout_ms = 200);
    void CancelExternalPlayback(uint32_t external_generation = 0);
    bool IsExternalPlaybackActive() const;
    bool ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples);
    void ResetDecoder();
    void SetModelsList(srmodel_list_t* models_list);

private:
    AudioCodec* codec_ = nullptr;
    AudioServiceCallbacks callbacks_;
#if CONFIG_HOME_LOCAL_LOGS
    ConversationAudioDiagnostics conversation_diagnostics_;
#endif
    std::unique_ptr<AudioEngine> audio_engine_;
    std::unique_ptr<AudioDebugger> audio_debugger_;
    void* opus_encoder_ = nullptr;
    void* opus_decoder_ = nullptr;
    std::mutex decoder_mutex_;
    std::mutex input_resampler_mutex_;
    esp_ae_rate_cvt_handle_t input_resampler_ = nullptr;
    esp_ae_rate_cvt_handle_t output_resampler_ = nullptr;

    // Encoder/Decoder state
    int encoder_sample_rate_ = 16000;
    int encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    int encoder_frame_size_ = 0;
    int encoder_outbuf_size_ = 0;
    int decoder_sample_rate_ = 0;
    int decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    int decoder_frame_size_ = 0;
    DebugStatistics debug_statistics_;
    int64_t last_encode_drop_log_time_ = 0;
    srmodel_list_t* models_list_ = nullptr;

    EventGroupHandle_t event_group_;

    // Audio encode / decode
    TaskHandle_t audio_input_task_handle_ = nullptr;
    TaskHandle_t audio_output_task_handle_ = nullptr;
    TaskHandle_t opus_codec_task_handle_ = nullptr;
    std::mutex audio_queue_mutex_;
    std::condition_variable audio_queue_cv_;
    // Testing records up to AUDIO_TESTING_MAX_DURATION_MS, then swaps into the
    // decode queue. Both queues must share this capacity so swap() is valid.
    static constexpr size_t kAudioTestingPacketCapacity =
        AUDIO_TESTING_MAX_DURATION_MS / OPUS_FRAME_DURATION_MS;
    FixedQueue<QueuedAudioPacket, kAudioTestingPacketCapacity> audio_decode_queue_;
    FixedQueue<std::unique_ptr<AudioStreamPacket>, MAX_SEND_PACKETS_IN_QUEUE> audio_send_queue_;
    FixedQueue<QueuedAudioPacket, kAudioTestingPacketCapacity> audio_testing_queue_;
    FixedQueue<AudioTask, MAX_ENCODE_TASKS_IN_QUEUE> audio_encode_queue_;
    FixedQueue<AudioTask, MAX_PLAYBACK_TASKS_IN_QUEUE> audio_playback_queue_;
    bool decode_in_flight_ = false;
    bool output_in_flight_ = false;
    bool playback_drained_notified_ = true;
    uint32_t playback_generation_ = 0;
    static constexpr size_t kLocalSoundMaxBytes = 64 * 1024;
    static constexpr size_t kLocalSoundMaxPackets = 2000;
    static constexpr int kLocalSoundMaxDurationMs = 10000;
    // Stops further production/commits; not a hard abort of an in-flight driver call.
    static constexpr int kLocalSoundTimeoutMs = 12000;
    TaskHandle_t local_sound_task_handle_ = nullptr;
    std::unique_ptr<uint8_t[]> local_sound_data_;
    size_t local_sound_size_ = 0;
    uint32_t local_sound_next_generation_ = 0;
    std::atomic<uint32_t> local_sound_active_generation_{0};
    std::atomic<uint32_t> local_sound_live_generation_{0};
    std::atomic<uint32_t> local_sound_id_{0};
    uint32_t external_playback_next_generation_ = 0;
    std::atomic<uint32_t> external_playback_active_generation_{0};
    uint32_t local_sound_decoder_generation_ = 0;
    std::chrono::steady_clock::time_point local_sound_deadline_;
    size_t local_sound_pending_packets_ = 0;
    bool local_sound_started_ = false;
    bool local_sound_start_notified_ = false;
    bool local_sound_failed_ = false;
    std::atomic<uint32_t> capture_generation_{0};
    std::atomic<bool> input_paused_{false};
    // Lock order: control -> feed -> engine callback/input -> audio_queue.
    // Never hold feed while waiting for codec input, AFE fetch or Opus encoding.
    // Engine callbacks only enqueue/post events; they must not take control.
    mutable std::mutex capture_control_mutex_;
    std::atomic<bool> asset_update_prepared_{false};
    std::mutex capture_feed_mutex_;
    // For server AEC
    FixedQueue<uint32_t, MAX_TIMESTAMPS_IN_QUEUE> timestamp_queue_;

    bool audio_engine_initialized_ = false;
    std::atomic<bool> voice_detected_{false};
#if CONFIG_USE_DEVICE_AEC
    bool device_aec_enabled_ = true;
#else
    bool device_aec_enabled_ = false;
#endif
    std::atomic<bool> service_stopped_{true};
    std::atomic<bool> audio_input_need_warmup_{false};

    esp_timer_handle_t audio_power_timer_ = nullptr;
    std::chrono::steady_clock::time_point last_input_time_;
    std::chrono::steady_clock::time_point last_output_time_;

    void AudioInputTask();
    void AudioOutputTask();
    void OpusCodecTask();
    void PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm);
    void CreateAudioEngine();
    bool InitializeAudioEngine();
    void SetDecodeSampleRate(int sample_rate, int frame_duration);
    void CheckAndUpdateAudioPowerState();
    bool IsPlaybackDrainedLocked() const;
    bool MarkPlaybackDrainedLocked();
    void ResetCaptureLocked();
    void LocalSoundTask();
    bool IsLocalSoundCurrentLocked(uint32_t generation) const;
    bool CommitLocalSoundPacket(std::unique_ptr<AudioStreamPacket> packet, uint32_t generation,
                                std::chrono::steady_clock::time_point deadline);
    void FinishLocalSoundPacketLocked(uint32_t generation, bool written);
    void NotifyLocalSoundStartedLocked(uint32_t generation, std::unique_lock<std::mutex>& lock);
    void RemoveLocalSoundPacketsLocked(uint32_t generation);
    void RemoveExternalPlaybackTasksLocked(uint32_t generation);
};

#endif
