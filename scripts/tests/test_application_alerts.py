"""Exercise production application alert scheduling and recovery evidence."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_audio_capture_pause import without_includes
from test_startup_wake_word_hint import definition
from test_checked_settings import NVS_PLATFORM, compiler_command, settings_source

ROOT = Path(__file__).resolve().parents[2]

PLATFORM = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include "main/connection_health.h"
#include "main/low_battery_reminder.h"
#include "main/waiting_response.h"
#include "main/home_offline_policy.h"
#include "main/device_state_machine.h"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)

uint64_t now_ms = 100;
int64_t esp_timer_get_time() { return now_ms * 1000; }
void esp_timer_stop(void*) {}
void esp_timer_start_once(void*, int) {}
uint64_t HomeNow() { return now_ms; }
constexpr int pdPASS = 1;
int xTaskCreate(void (*run)(void*), const char*, int, void* arg, int, void*) { run(arg); return pdPASS; }
void vTaskDelete(void*) {}
bool restarted = false;
#define pdMS_TO_TICKS(ms) (ms)
void vTaskDelay(int) {}
void esp_restart() { restarted = true; }
struct HomeWork { std::function<void()> run; };
constexpr uint32_t MAIN_EVENT_VAD_CHANGE = 1 << 3;
constexpr uint32_t MAIN_EVENT_WAKE_WORD_DETECTED = 1 << 2;
constexpr uint32_t MAIN_EVENT_START_LISTENING = 1 << 10;
constexpr uint32_t MAIN_EVENT_TOGGLE_CHAT = 1 << 9;
constexpr uint32_t MAIN_EVENT_PRIMARY_BUTTON = 1 << 16;
constexpr uint32_t MAIN_EVENT_LISTENING_PAUSE = 1 << 17;
void xEventGroupSetBits(uint32_t* bits, uint32_t value) { *bits |= value; }
void xEventGroupClearBits(uint32_t* bits, uint32_t value) { *bits &= ~value; }
enum ListeningMode { kListeningModeAutoStop, kListeningModeManualStop, kListeningModeRealtime };
enum AbortReason { kAbortReasonNone, kAbortReasonWakeWordDetected };
enum class PowerSaveLevel { LOW_POWER, PERFORMANCE };
namespace Lang::Strings {
constexpr const char* WIFI_UNAVAILABLE = "wifi disconnected";
constexpr const char* SERVICE_UNAVAILABLE = "service unavailable";
constexpr const char* LISTENING_PAUSED = "paused";
constexpr const char* STANDBY = "standby";
constexpr const char* ACTIVATION = "activation";
constexpr const char* CONNECTING = "connecting";
constexpr const char* LISTENING = "listening";
constexpr const char* SPEAKING = "speaking";
}
namespace Lang::Sounds {
constexpr std::string_view OGG_LOW_BATTERY = "low";
constexpr std::string_view OGG_EXCLAMATION = "network";
constexpr std::string_view OGG_POPUP = "popup";
}
struct Display {
    std::string status, message;
    void ShowNotification(const char*) {}
    void SetStatus(const char* text) { status = text; }
    void SetChatMessage(const char*, const char* text) { message = text; }
    void ClearChatMessages() { message.clear(); }
    bool SetEmotion(const char*) { return true; }
    void RemoveChatMessage(const char*, const char* text) { if (message == text) message.clear(); }
};
struct Codec {
    int volume = 30;
    struct Status { int volume; };
    Status GetOutputVolumeStatus() const { return {volume}; }
};
struct Led { void OnStateChanged() {} };
struct Board {
    Display display; Codec codec; Led led;
    BatteryStatus battery{true, BatteryState::Unknown, BatteryBand::Unknown};
    static Board& GetInstance() { static Board board; return board; }
    Display* GetDisplay() { return &display; }
    Codec* GetAudioCodec() { return &codec; }
    Led* GetLed() { return &led; }
    BatteryStatus GetBatteryStatus() { return battery; }
    void SetPowerSaveLevel(PowerSaveLevel) {}
};
struct AudioServiceCallbacks {
    std::function<void(uint32_t)> on_local_sound_started;
    std::function<void(uint32_t, bool)> on_local_sound_finished;
    std::function<void(uint64_t,uint64_t)> on_incoming_audio_decoded;
    std::function<void(bool)> on_vad_change;
};
struct AudioService {
    AudioServiceCallbacks callbacks;
    bool idle = true, busy = false, voice = false, wake = false, detected = false;
    bool admit = true, input_paused = false;
    int requests = 0, cancels = 0, resets = 0;
    uint32_t id = 0;
    std::function<void()> on_stop;
    void Stop() { if (on_stop) on_stop(); }
    void SetCallbacks(AudioServiceCallbacks& value) { callbacks = value; }
    bool TryPlayLocalSound(std::string_view, uint32_t value) {
        ++requests; if (!admit) return false; busy = true; id = value; return true;
    }
    void CancelLocalSound(uint32_t) { ++cancels; }
    bool IsLocalSoundBusy() const { return busy; }
    bool IsPlaybackIdle() const { return idle; }
    bool IsVoiceDetected() const { return detected; }
    bool IsAudioProcessorRunning() const { return voice; }
    bool IsAfeWakeWord() const { return false; }
    void ResetDecoder() { ++resets; }
    void ResetCapture() {}
    bool HasLocalCommands() const { return true; }
    bool StartLocalCommands(uint64_t) { ++command_starts; return true; }
    int command_starts = 0;
    void StopLocalCommands() { ++command_stops; }
    int command_stops = 0;
    void EnableVoiceProcessing(bool enabled) { voice = enabled && !input_paused; }
    void EnableWakeWordDetection(bool enabled) { wake = enabled && !input_paused; }
    void SetInputPaused(bool paused) { input_paused = paused; if (paused) voice = wake = false; }
    void EnableAudioTesting(bool) {}
    void PlaySound(std::string_view) {}
    void Started() { if (callbacks.on_local_sound_started) callbacks.on_local_sound_started(id); }
    void Finished(bool completed) {
        busy = false; if (callbacks.on_local_sound_finished) callbacks.on_local_sound_finished(id, completed);
    }
    void Decoded(uint64_t token,uint64_t request) { if (callbacks.on_incoming_audio_decoded) callbacks.on_incoming_audio_decoded(token,request); }
};
struct NotifyPlayer {
    bool busy = false;
    bool IsBusy() const { return busy; }
    void OnPlaybackDrained() {}
};
struct TokenProbe {
    std::atomic<uint64_t> value{0};
    mutable std::function<void()> after_load;
    void store(uint64_t next) { value.store(next); }
    void operator=(uint64_t next) { store(next); }
    uint64_t load() const {
        const auto observed = value.load();
        if (after_load) { auto run = std::move(after_load); after_load = {}; run(); }
        return observed;
    }
};
'''

CHECKS = r'''
#if CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS
void Base(Application& app) {
    auto& board = Board::GetInstance();
    board.battery = {true, BatteryState::Unknown, BatteryBand::Unknown};
    board.codec.volume = 30;
    app.InitializeLowBatteryReminder();
    app.SetDeviceState(kDeviceStateStarting);
    app.SetDeviceState(kDeviceStateActivating);
    app.SetDeviceState(kDeviceStateIdle);
    app.wifi_link_connected_.store(true);
    app.HandleConnectionWifiEvent(true);
    app.InstallAudioCallbacks();
}
void Channel(Application& app, uint64_t token, bool probe) {
    using S = Protocol::HealthStage;
    using O = Protocol::HealthOutcome;
    app.protocol_->token = token;
    app.HandleProtocolHealthEvent({S::Handshake, O::Started, token, token});
    app.HandleProtocolHealthEvent({S::Handshake, O::Succeeded, token, token});
    app.HandleProtocolHealthEvent({S::Media, O::Started, token, token, probe});
}
void HealthyConfiguration(Application& app) {
    using S = ConnectionHealth::Stage;
    for (auto stage : {S::Configuration, S::Activation, S::Control}) {
        app.connection_health_.BeginAttempt(stage, 7);
        app.connection_health_.ReportSuccess(stage, 7);
    }
}
void Listen(Application& app, uint64_t token) {
    app.SetDeviceState(kDeviceStateConnecting);
    app.SetDeviceState(kDeviceStateListening);
    app.protocol_->token = token;
    assert(app.AcceptConversationChannel());
    app.BeginWaitingResponseTurn();
}
#endif
int main(int argc, char** argv) {
    assert(argc == 2);
    const std::string scenario = argv[1];
    Application app;
#if CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS
    Base(app);
#if CONFIG_WAVESHARE_1_85C_HOME_NETWORK_ALERTS
    using S = Protocol::HealthStage;
    using O = Protocol::HealthOutcome;
    if (scenario == "phase-evidence") {
        HealthyConfiguration(app);
        Channel(app, 100, true);
        app.HandleProtocolHealthEvent({S::Media, O::Failed, 100, 100});
        assert(app.HasConnectionAlert());
        Channel(app, 101, true);
        app.HandleProtocolHealthEvent({S::Control, O::Succeeded, 7, 0});
        assert(std::string(app.GetServiceStateName()) == "unavailable");
        app.HandleProtocolHealthEvent({S::Media, O::Succeeded, 100, 100});
        assert(app.HasConnectionAlert());
        app.HandleProtocolHealthEvent({S::Media, O::Succeeded, 101, 101});
        assert(std::string(app.GetServiceStateName()) == "available");
        assert(!app.HasConnectionAlert());
        return 0;
    }
    if (scenario == "decoded-media") {
        HealthyConfiguration(app);
        Channel(app, 200, false);
        app.HandleProtocolHealthEvent({S::Media, O::Failed, 200, 200});
        Channel(app, 201, false);
        Listen(app, 201);
        app.InstallVadCallback();
        app.audio_service_.callbacks.on_vad_change(true);
        app.Drain();
        const auto speech = app.media_speech_sequence_.load();
        assert(speech != 0);
        app.RecordMediaRecognition(201, speech, true);
        app.audio_service_.Decoded(201, app.media_decode_request_.load());
        app.Drain();
        assert(std::string(app.GetServiceStateName()) == "available");
        return 0;
    }
    if (scenario == "wifi-retirement") {
        HealthyConfiguration(app);
        Channel(app, 300, true);
        Listen(app, 300);
        app.audio_service_.voice = true;
        app.wifi_link_connected_.store(false);
        app.HandleConnectionWifiEvent(false);
        assert(app.GetDeviceState() == kDeviceStateIdle && !app.audio_service_.voice);
        assert(app.protocol_->closes == 1);
        app.wifi_link_connected_.store(true);
        app.HandleConnectionWifiEvent(true);
        assert(std::string(app.GetServiceStateName()) == "unknown");
        assert(app.protocol_->listens == 0 && !app.audio_service_.voice);
        return 0;
    }
    if (scenario == "copied-health-event") {
        app.InstallHealthCallback(0);
        Protocol::HealthEvent event{S::Control, O::Started, 77, 0};
        app.protocol_->Emit(event);
        event.attempt_id = 88;
        app.Drain();
        assert(app.connection_health_.ReportSuccess(ConnectionHealth::Stage::Control, 77));
        app.protocol_callback_epoch_.store(1);
        app.protocol_->Emit({S::Control, O::Failed, 77, 0});
        app.Drain();
        assert(app.connection_health_.GetStageState(ConnectionHealth::Stage::Control) ==
               ConnectionHealth::StageState::Healthy);
        return 0;
    }
    if (scenario == "withdraw-before-start") {
        HealthyConfiguration(app);
        Channel(app, 500, true);
        app.HandleProtocolHealthEvent({S::Media, O::Failed, 500, 500});
        app.TickLocalPrompts();
        assert(app.audio_service_.requests == 1);
        app.HandleProtocolHealthEvent({S::Media, O::Succeeded, 500, 500});
        assert(app.local_prompt_.cancelled && app.audio_service_.cancels == 1);
        app.audio_service_.Finished(false);
        app.Drain();
        assert(app.local_prompt_.id == 0 && app.protocol_->listens == 0);
        return 0;
    }
    if (scenario == "raw-link-priority") {
        HealthyConfiguration(app);
        Channel(app, 600, true);
        app.HandleProtocolHealthEvent({S::Media, O::Failed, 600, 600});
        // The actual link edge precedes processing of the queued board event.
        app.wifi_link_connected_.store(false);
        app.TickLocalPrompts();
        assert(app.audio_service_.requests == 0);
        return 0;
    }
    if (scenario == "decoded-request-race") {
        HealthyConfiguration(app);
        Channel(app, 700, false);
        Listen(app, 700);
        app.InstallVadCallback();
        app.audio_service_.callbacks.on_vad_change(true);
        app.Drain();
        app.RecordMediaRecognition(700, app.media_speech_sequence_.load(), true);
        const auto old_request = app.media_decode_request_.load();
        app.accepted_channel_token_.after_load = [&]() {
            // The old decode observer passed its eligibility check; the main
            // task replaces the channel and arms a new recovery request.
            app.SetDeviceState(kDeviceStateIdle);
            Channel(app, 701, false);
            Listen(app, 701);
            app.audio_service_.callbacks.on_vad_change(true);
            app.Drain();
            app.RecordMediaRecognition(701, app.media_speech_sequence_.load(), true);
        };
        app.audio_service_.Decoded(700, old_request);
        app.audio_service_.Decoded(701, app.media_decode_request_.load());
        app.Drain();
        assert(std::string(app.GetServiceStateName()) == "available");
        return 0;
    }
    if (scenario == "same-token-old-request") {
        HealthyConfiguration(app);
        Channel(app, 900, false);
        app.HandleProtocolHealthEvent({S::Media, O::Failed, 900, 900});
        Channel(app, 901, false);
        Listen(app, 901);
        app.InstallVadCallback();
        app.audio_service_.callbacks.on_vad_change(true);
        app.Drain();
        app.RecordMediaRecognition(901, app.media_speech_sequence_.load(), true);
        const auto old_request = app.media_decode_request_.load();
        app.HandleStopListeningEvent();
        app.HandleStartListeningEvent(); // retains the same open channel
        app.HandleStateChangedEvent();
        app.audio_service_.Decoded(901, old_request);
        app.Drain();
        assert(std::string(app.GetServiceStateName()) == "unavailable");
        app.audio_service_.callbacks.on_vad_change(true);
        app.Drain();
        app.RecordMediaRecognition(901, app.media_speech_sequence_.load(), true);
        const auto current_request = app.media_decode_request_.load();
        assert(current_request != 0 && current_request != old_request);
        app.audio_service_.Decoded(901, old_request);
        app.Drain();
        assert(std::string(app.GetServiceStateName()) == "unavailable");
        app.audio_service_.Decoded(901, current_request);
        app.Drain();
        assert(std::string(app.GetServiceStateName()) == "available");
        return 0;
    }
#endif
#if CONFIG_WAVESHARE_1_85C_HOME_LOW_BATTERY_ALERTS
#if CONFIG_WAVESHARE_1_85C_HOME_OFFLINE
    if (scenario == "barrier-retry" || scenario == "barrier-mute" ||
        scenario == "barrier-unknown" || scenario == "barrier-recovery" ||
        scenario == "barrier-user-cancel" || scenario == "barrier-failed-playback") {
        auto& board = Board::GetInstance();
        board.battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        app.home_policy_.ManualOffline();
        app.SetDeviceState(kDeviceStateOffline);
        app.home_policy_.BeginCommand(now_ms);
        app.SetDeviceState(kDeviceStateLocalCommand);
        app.TickLocalPrompts();
        now_ms += 30000;
        if (scenario == "barrier-retry") app.audio_service_.admit = false;
        app.TickLocalPrompts();
        const auto intent = app.ConversationIntentSequence();
        if (scenario == "barrier-retry") {
            assert(!app.low_battery_input_barrier_ && !app.audio_service_.input_paused);
            assert(app.low_battery_reminder_.HasPending() && saved.count("played_v1") == 0);
            now_ms += 5000;
            app.audio_service_.admit = true;
            app.TickLocalPrompts();
        }
        assert(app.low_battery_input_barrier_ && app.audio_service_.input_paused && !app.audio_service_.wake);
        app.HomeRestoreStandby();
        app.HomeStartConversation("wake during prompt");
        app.HomeStartCommand();
        assert(app.ConversationIntentSequence() == intent && !app.home_policy_.CommandActive());
        assert(app.audio_service_.input_paused && !app.audio_service_.wake);
        if (scenario == "barrier-mute") board.codec.volume = 0;
        else if (scenario == "barrier-unknown") board.battery = {true, BatteryState::Unknown, BatteryBand::Unknown};
        else if (scenario == "barrier-recovery") board.battery = {true, BatteryState::Normal, BatteryBand::TwoBars, true};
        else if (scenario == "barrier-user-cancel") {
            app.audio_service_.Started(); // late receipt must still consume its own episode
            app.HandleHomePrimaryButton();
        } else if (scenario == "barrier-failed-playback") {
            app.audio_service_.Finished(false);
            app.Drain();
        } else {
            app.audio_service_.Started();
            app.Drain();
            assert(app.low_battery_input_barrier_ && app.audio_service_.input_paused);
            app.audio_service_.Finished(true);
            app.Drain();
        }
        app.TickLocalPrompts();
        assert(!app.low_battery_input_barrier_ && !app.audio_service_.input_paused && app.audio_service_.wake);
        assert(!app.IsListeningPaused() && !app.audio_service_.voice);
        if (scenario == "barrier-user-cancel") {
            app.Drain();
            assert(saved.at("played_v1") == 1);
        }
        return 0;
    }
    if (scenario == "barrier-gap-user-cancel") {
        Board::GetInstance().battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        app.home_policy_.RecoverySucceeded();
        assert(app.home_policy_.ApplyRecovery());
        Channel(app, 880, false);
        Listen(app, 880);
        auto old_protocol = app.protocol_;
        assert(app.TryStartPendingLocalPrompt(true));
        app.audio_service_.Started();
        app.HandleHomePrimaryButton();
        assert(app.GetDeviceState() == kDeviceStateIdle);
        assert(!app.audio_service_.voice && !app.low_battery_input_barrier_);
        app.audio_service_.Finished(false);
        app.Drain();
        assert(app.GetDeviceState() == kDeviceStateIdle && old_protocol->listens == 0);
        assert(saved.at("played_v1") == 1);
        return 0;
    }
    if (scenario == "barrier-preserves-pause") {
        Board::GetInstance().battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        app.listening_paused_ = true;
        app.pause_requests_ = 1;
        app.processed_pause_requests_ = 1;
        app.home_policy_.ManualOffline();
        app.SetDeviceState(kDeviceStateOffline);
        app.TickLocalPrompts();
        assert(app.low_battery_input_barrier_ && app.audio_service_.input_paused);
        app.audio_service_.Started();
        app.audio_service_.Finished(true);
        app.Drain();
        assert(!app.low_battery_input_barrier_ && app.IsListeningPaused());
        assert(app.audio_service_.input_paused && !app.audio_service_.wake && !app.audio_service_.voice);
        return 0;
    }
    if (scenario == "barrier-async-open") {
        app.home_policy_.RecoverySucceeded();
        assert(app.home_policy_.ApplyRecovery());
        app.protocol_.reset(); // no old close worker: exercise the new opener completion
        app.HomeStartConversation("queued wake");
        // The opener's completion is already queued while the main task is
        // starting a low-battery prompt. Execute that actual completion later.
        app.low_battery_input_barrier_ = true;
        app.audio_service_.SetInputPaused(true);
        app.Drain();
        assert(app.audio_service_.input_paused && !app.audio_service_.wake && !app.audio_service_.voice);
        assert(app.protocol_->listens == 0);
        return 0;
    }
    if (scenario == "offline-battery" || scenario == "local-command-timeout" ||
        scenario == "assets-block-wait") {
        auto& board = Board::GetInstance();
        board.battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        app.home_policy_.ManualOffline();
        app.SetDeviceState(kDeviceStateOffline);
        auto old_protocol = app.protocol_;
        uint64_t command = 0;
        uint32_t intent = app.ConversationIntentSequence();
        if (scenario != "offline-battery") {
            command = app.home_policy_.BeginCommand(now_ms);
            app.SetDeviceState(kDeviceStateLocalCommand);
            app.audio_service_.voice = true;
            app.TickLocalPrompts();
            now_ms += 29999;
            app.TickLocalPrompts();
            assert(app.audio_service_.requests == 0 && app.home_policy_.CommandActive());
            if (scenario == "assets-block-wait") {
                app.home_assets_busy_ = true;
                now_ms += 1;
                app.TickLocalPrompts();
                now_ms += 60000;
                app.TickLocalPrompts();
                assert(app.home_policy_.CommandActive() && app.audio_service_.requests == 0);
                app.home_assets_busy_ = false;
                app.TickLocalPrompts();
                now_ms += 29999;
                app.TickLocalPrompts();
                assert(app.audio_service_.requests == 0);
            }
            now_ms += 1;
        }
        app.TickLocalPrompts();
        app.Drain();
        assert(app.GetDeviceState() == kDeviceStateOffline && app.audio_service_.requests == 1);
        assert(!app.audio_service_.voice && !app.home_policy_.CommandActive());
        if (command) {
            assert(app.ConversationIntentSequence() != intent);
            assert(!app.home_policy_.AcceptCommand(command, now_ms));
            assert(!app.conversation_events_enabled_.load() && app.accepted_channel_token_.load() == 0);
            assert(old_protocol->closes == 1 && app.audio_service_.command_stops >= 1);
        }
        assert(app.audio_service_.input_paused && !app.audio_service_.wake);
        app.HomeRestoreStandby();
        assert(app.audio_service_.input_paused && !app.audio_service_.wake);
        app.audio_service_.Started();
        app.audio_service_.Finished(true);
        app.Drain();
        assert(!app.audio_service_.input_paused && app.audio_service_.wake);
        assert(app.GetDeviceState() == kDeviceStateOffline && !app.audio_service_.voice);
        assert(old_protocol->listens == 0 && saved.at("played_v1") == 1);
        return 0;
    }
#endif
    if (scenario == "reboot-queued-start" || scenario == "reboot-start-during-stop" ||
        scenario == "reboot-no-output" || scenario == "reboot-unrelated-receipt") {
        Board::GetInstance().battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        app.TickLocalPrompts();
        assert(app.audio_service_.requests == 1 && saved.count("played_v1") == 0);
        bool unrelated_work_ran = false;
        app.Schedule([&] { unrelated_work_ran = true; });
        if (scenario == "reboot-queued-start") {
            app.audio_service_.Started(); // notification enqueued before reboot begins
            assert(!app.local_prompt_.started && app.local_sound_started_receipt_.load() == app.local_prompt_.id);
        } else if (scenario == "reboot-start-during-stop") {
            app.audio_service_.on_stop = [&] { app.audio_service_.Started(); app.audio_service_.Finished(false); };
        } else if (scenario == "reboot-unrelated-receipt") {
            app.local_sound_started_receipt_.store(app.local_prompt_.id + 1);
        }
        app.Reboot();
        assert(restarted && !unrelated_work_ran);
        if (scenario == "reboot-no-output" || scenario == "reboot-unrelated-receipt") {
            assert(saved.count("played_v1") == 0 && app.low_battery_reminder_.HasPending());
        } else {
            assert(saved.count("played_v1") && saved.at("played_v1") == 1 &&
                   !app.low_battery_reminder_.HasPending());
        }
        return 0;
    }
    if (scenario == "receipt-persistence" || scenario == "commit-retry") {
        auto& board = Board::GetInstance();
        board.battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        app.TickLocalPrompts();
        assert(app.audio_service_.requests == 1 && saved.count("played_v1") == 0);
        if (scenario == "commit-retry") commit_results = {ESP_FAIL};
        app.audio_service_.Started();
        app.Drain();
        if (scenario == "commit-retry") {
            assert(saved.count("played_v1") == 0 && app.low_battery_reminder_.NeedsPersistence());
            now_ms += 5000;
            app.TickLocalPrompts();
        }
        assert(saved.at("played_v1") == 1 && !app.low_battery_reminder_.NeedsPersistence());
        app.audio_service_.Finished(true);
        app.Drain();
        Application rebooted;
        Base(rebooted);
        rebooted.TickLocalPrompts();
        assert(rebooted.audio_service_.requests == 0);
        board.battery = {true, BatteryState::Normal, BatteryBand::TwoBars};
        rebooted.TickLocalPrompts();
        assert(saved.at("played_v1") == 1);
        board.battery = {true, BatteryState::Normal, BatteryBand::TwoBars, true};
        rebooted.TickLocalPrompts();
        assert(saved.at("played_v1") == 0);
        board.battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        rebooted.TickLocalPrompts();
        assert(rebooted.audio_service_.requests == 1);
        return 0;
    }
    if (scenario == "load-error") {
        Application deferred;
        get_results = {ESP_FAIL};
        Base(deferred);
        Board::GetInstance().battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        deferred.TickLocalPrompts();
        assert(deferred.audio_service_.requests == 0 && !deferred.low_battery_store_loaded_);
        now_ms += 5000;
        deferred.TickLocalPrompts();
        assert(deferred.audio_service_.requests == 1);
        return 0;
    }
    if (scenario == "force-after-wait" || scenario == "mute-resets-wait" ||
        scenario == "unknown-resets-wait") {
        auto& board = Board::GetInstance();
        board.battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        Channel(app, 450, false);
        Listen(app, 450);
        app.audio_service_.voice = true;
        app.TickLocalPrompts();
        now_ms += 29999;
        app.TickLocalPrompts();
        assert(app.GetDeviceState() == kDeviceStateListening && app.audio_service_.requests == 0);
        if (scenario != "force-after-wait") {
            if (scenario == "mute-resets-wait") board.codec.volume = 0;
            else board.battery = {true, BatteryState::Unknown, BatteryBand::Unknown};
            app.TickLocalPrompts();
            now_ms += 60000;
            app.TickLocalPrompts();
            assert(app.GetDeviceState() == kDeviceStateListening && app.audio_service_.requests == 0);
            board.codec.volume = 30;
            board.battery = {true, BatteryState::Critical, BatteryBand::OneBar};
            app.TickLocalPrompts();
            now_ms += 29999;
            app.TickLocalPrompts();
            assert(app.audio_service_.requests == 0);
        }
        now_ms += 1;
        app.TickLocalPrompts();
        assert(app.GetDeviceState() == kDeviceStateIdle && app.audio_service_.requests == 1);
        assert(!app.audio_service_.voice && !app.conversation_events_enabled_.load());
        assert(app.low_battery_reminder_.HasPending() && saved.count("played_v1") == 0);
        app.audio_service_.Started();
        app.audio_service_.Finished(true);
        app.Drain();
        assert(app.protocol_->listens == 0 && !app.audio_service_.voice);
        assert(saved.at("played_v1") == 1);
        return 0;
    }
    if (scenario == "listen-gap" || scenario == "drained-gap") {
        auto& board = Board::GetInstance();
        board.battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        Channel(app, 400, false);
        Listen(app, 400);
        app.SetDeviceState(kDeviceStateSpeaking);
        app.TtsStopped();
        app.Drain();
        if (scenario == "drained-gap") {
            app.audio_service_.idle = false;
            app.HandleStateChangedEvent();
            assert(app.pending_listening_start_ && app.audio_service_.requests == 0);
            app.audio_service_.idle = true;
            app.PlaybackDrained();
        } else {
            app.HandleStateChangedEvent();
        }
        assert(app.audio_service_.requests == 1 && app.protocol_->listens == 0);
        app.audio_service_.Started();
        app.audio_service_.Finished(true);
        app.Drain();
        assert(app.protocol_->listens == 1 && app.audio_service_.voice);
        assert(!app.low_battery_reminder_.HasPending());
        return 0;
    }
    if (scenario == "paused-late-start") {
        Board::GetInstance().battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        app.TickLocalPrompts();
        assert(app.audio_service_.requests == 1);
        app.audio_service_.Started(); // receipt is queued, not yet consumed
        app.pause_requests_.store(1);
        app.ApplyPendingListeningPause();
        app.audio_service_.Finished(false);
        app.Drain();
        assert(app.IsListeningPaused() && !app.low_battery_reminder_.HasPending());
        app.TickLocalPrompts();
        assert(app.audio_service_.requests == 1 && app.protocol_->listens == 0);
        assert(!app.audio_service_.voice);
        return 0;
    }
    if (scenario == "mute-and-retry") {
        auto& board = Board::GetInstance();
        board.battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        board.codec.volume = 0;
        app.TickLocalPrompts();
        assert(app.audio_service_.requests == 0 && app.low_battery_reminder_.HasPending());
        board.codec.volume = 30;
        app.TickLocalPrompts();
        assert(app.audio_service_.requests == 1);
        return 0;
    }
    if (scenario == "active-user-first-listen") {
        auto& board = Board::GetInstance();
        board.battery = {true, BatteryState::Critical, BatteryBand::OneBar};
        app.low_battery_reminder_.Observe(board.battery);
        Channel(app, 800, false);
        Listen(app, 800);
        app.SetListeningMode(kListeningModeAutoStop);
        app.HandleStateChangedEvent();
        assert(app.audio_service_.requests == 0 && app.protocol_->listens == 1);
        assert(app.audio_service_.voice && app.low_battery_reminder_.HasPending());
        return 0;
    }
#endif
    assert(false && "unknown scenario");
#else
    assert(!app.HasConnectionAlert());
    assert(std::string(app.GetServiceStateName()) == "unknown");
#endif
}
'''


class ApplicationAlertsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            raise unittest.SkipTest("requires a host C++ compiler")
        cls.directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.directory.cleanup)
        directory = Path(cls.directory.name)
        (directory / "esp_log.h").write_text(
            '#pragma once\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n')
        source = (ROOT / "main/application.cc").read_text()
        header = (ROOT / "main/application.h").read_text()
        protocol = (ROOT / "main/protocols/protocol.h").read_text()
        begin = protocol.index("    using ChannelToken")
        end = protocol.index("    virtual ~Protocol", begin)
        protocol_stub = 'struct Protocol {\n' + protocol[begin:end] + r'''
            uint64_t token = 1; int closes = 0, listens = 0;
            std::function<void(const HealthEvent&)> health;
            void OnHealthEvent(std::function<void(const HealthEvent&)> cb) { health = std::move(cb); }
            void Emit(const HealthEvent& event) { if (health) health(event); }
            uint64_t channel_token() const { return token; }
            bool IsAudioChannelOpened() const { return true; }
            bool Start() { return true; }
            void SendWakeWordDetected(const std::string&) {}
            bool OpenAudioChannel() { return true; }
            void CloseAudioChannel() { ++closes; }
            void SendStartListening(ListeningMode) { ++listens; }
            void SendStopListening() {}
            void SendAbortSpeaking(AbortReason) {}
        };
'''
        begin = header.index("    std::atomic<uint32_t> pause_requests_")
        end = header.index("\n#endif", begin)
        home_members = header[begin:end]
        home_members = home_members.replace(
            "std::atomic<Protocol::ChannelToken> accepted_channel_token_{0};",
            "TokenProbe accepted_channel_token_;")
        begin = header.index("    enum class LocalPromptKind")
        end = header.index("    void HandleConnectionWifiEvent", begin)
        local_members = header[begin:end]
        begin_methods = header.index("    void HandleConnectionWifiEvent", begin)
        end_methods = header.index("\n#endif", begin_methods)
        local_declarations = header[begin_methods:end_methods]
        public = definition(header, "bool HasConnectionAlert() const") + '\n'
        public += definition(header, "const char* GetServiceStateName() const")
        app = r'''
struct Application {
    DeviceStateMachine state_machine_;
    AudioService audio_service_; NotifyPlayer notify_player_;
    std::shared_ptr<Protocol> protocol_ = std::make_shared<Protocol>();
#if CONFIG_WAVESHARE_1_85C_HOME_OFFLINE
    HomeOfflinePolicy home_policy_;
    std::atomic_bool home_assets_busy_{false}, home_configuring_{false}, home_menu_open_{false};
    std::atomic_bool home_async_busy_{false};
    bool home_pending_conversation_ = false;
    std::atomic_bool home_disconnect_pending_{false}, home_online_{true};
    std::string home_pending_wake_;
    void HomeStartCommand();
    void HomeStartConversation(const std::string& wake = "");
    bool HomeAllowsConversation() const;
    void InitializeProtocol() { protocol_ = std::make_shared<Protocol>(); }
    ListeningMode GetDefaultListeningMode() const { return kListeningModeAutoStop; }
    void HomeSetManualOffline() { assert(false); }
    std::string home_reason_;
    void* home_command_timer_ = nullptr;
    void HomeCancelInteraction();
    void HomeRestoreStandby();
    void HomeRetireProtocol();
    void HomeShowMenu() { assert(false); }
    bool HandleHomePrimaryButton();
#endif
    std::deque<std::function<void()>> tasks;
    uint32_t events = 0; uint32_t* event_group_ = &events;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    bool pending_listening_start_ = false, play_popup_on_listening_ = false, aborted_ = false;
    int clock_ticks_ = 0;
    std::string last_error_message_;
    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    void Schedule(std::function<void()>&& work) { tasks.push_back(std::move(work)); }
    void Drain() { while (!tasks.empty()) { auto work = std::move(tasks.front()); tasks.pop_front(); work(); } }
    void StopNotification() { SetDeviceState(kDeviceStateIdle); }
    void InstallAudioCallbacks(); void InstallVadCallback();
    void InstallHealthCallback(uint32_t callback_epoch);
    void PlaybackDrained();
    void TtsStopped();
    void Reboot();
    void SetListeningMode(ListeningMode);
    bool SetDeviceState(DeviceState);
    bool IsListeningPaused() const;
    uint32_t ListeningPauseSequence() const;
    uint32_t ConversationIntentSequence() const;
    bool IsConversationEventCurrent(Protocol::ChannelToken, uint32_t) const;
    bool AcceptConversationChannel();
    bool ApplyPendingListeningPause();
    void BeginWaitingResponseTurn();
    void EndWaitingResponseTurn();
    void HandleWaitingSpeech(uint64_t, Protocol::ChannelToken, uint32_t);
    void StartListeningAudio();
    void ConfigureWakeWordForListening();
    void HandleStateChangedEvent();
    void HandleStartListeningEvent();
    void HandleStopListeningEvent();
    void AbortSpeaking(AbortReason);
    void ContinueOpenAudioChannel(ListeningMode);
'''
        app += public + '\n' + home_members
        app += '\n#if CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS\n' + local_members + local_declarations + '\n#endif\n};\n'
        methods = '\n'.join(definition(source, name) for name in [
            "bool Application::SetDeviceState(", "bool Application::IsListeningPaused() const",
            "uint32_t Application::ListeningPauseSequence() const",
            "uint32_t Application::ConversationIntentSequence() const",
            "bool Application::IsConversationEventCurrent(",
            "bool Application::AcceptConversationChannel()",
            "bool Application::ApplyPendingListeningPause()",
            "void Application::BeginWaitingResponseTurn()",
            "void Application::EndWaitingResponseTurn()",
            "void Application::HandleWaitingSpeech(",
            "void Application::StartListeningAudio()",
            "void Application::ConfigureWakeWordForListening()",
            "void Application::HandleStateChangedEvent()",
            "void Application::SetListeningMode(",
            "void Application::HandleStartListeningEvent()",
            "void Application::HandleStopListeningEvent()",
            "void Application::AbortSpeaking(",
            "void Application::ContinueOpenAudioChannel(",
            "void Application::Reboot()",
        ])
        home = (ROOT / "main/application_home.cc").read_text()
        methods += '\n#if CONFIG_WAVESHARE_1_85C_HOME_OFFLINE\n' + '\n'.join(
            definition(home, name) for name in ["bool RunHomeWork(",
                "void Application::HomeCancelInteraction()", "void Application::HomeRestoreStandby()",
                "void Application::HomeRetireProtocol()", "void Application::HomeStartCommand()",
                "void Application::HomeStartConversation(", "bool Application::HomeAllowsConversation() const",
                "bool Application::HandleHomePrimaryButton()"]
        ) + '\n#endif\n'
        install = '\n#if CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS\n'
        install += 'void Application::InstallAudioCallbacks() { AudioServiceCallbacks callbacks;\n'
        install += definition(source, "callbacks.on_local_sound_started =") + ';\n'
        install += definition(source, "callbacks.on_local_sound_finished =") + ';\n'
        install += '#if CONFIG_WAVESHARE_1_85C_HOME_NETWORK_ALERTS\n'
        install += definition(source, "callbacks.on_incoming_audio_decoded =") + ';\n#endif\n'
        install += 'audio_service_.SetCallbacks(callbacks); }\n'
        install += 'void Application::InstallVadCallback() { auto& callbacks = audio_service_.callbacks;\n'
        install += definition(source, "callbacks.on_vad_change =") + '; }\n'
        install += '#if CONFIG_WAVESHARE_1_85C_HOME_NETWORK_ALERTS\n'
        install += 'void Application::InstallHealthCallback(uint32_t callback_epoch) {\n'
        install += definition(source, "protocol_->OnHealthEvent([this, callback_epoch]") + '); }\n#endif\n'
        install += 'void Application::PlaybackDrained() {\n'
        drain = definition(source, "if ((bits & MAIN_EVENT_PLAYBACK_DRAINED)")
        install += drain[drain.index('{') + 1:-1] + '\n}\n'
        install += 'void Application::TtsStopped() { const auto token = accepted_channel_token_.load();\n'
        install += 'const auto pause_sequence = ListeningPauseSequence();\n'
        install += definition(source, "Schedule([this, token, pause_sequence]()", occurrence=1) + '); }\n#endif\n'
        cpp = directory / "app.cc"
        nvs = NVS_PLATFORM.replace('assert(std::string(ns) == "audio");',
                                   'assert(std::string(ns) == "home_battery");')
        cpp.write_text(nvs + settings_source() + PLATFORM + protocol_stub + app + methods +
                       without_includes((ROOT / "main/application_alerts.cc").read_text()) +
                       install + CHECKS, encoding="utf-8")
        cls.binaries = {}
        for network, low, offline in ((1, 1, 0), (1, 0, 0), (0, 1, 0), (0, 0, 0), (0, 1, 1)):
            local = int(network or low)
            binary = directory / f"app-{network}-{low}-{offline}"
            result = subprocess.run(compiler + ["-std=c++23", "-pthread", "-I", str(ROOT),
                                    "-I", str(directory), "-DCONFIG_WAVESHARE_1_85C_HOME=1",
                                    f"-DCONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS={local}",
                                    f"-DCONFIG_WAVESHARE_1_85C_HOME_NETWORK_ALERTS={network}",
                                    f"-DCONFIG_WAVESHARE_1_85C_HOME_LOW_BATTERY_ALERTS={low}",
                                    f"-DCONFIG_WAVESHARE_1_85C_HOME_OFFLINE={offline}",
                                    str(cpp), str(ROOT / "main/device_state_machine.cc"),
                                    "-o", str(binary)], capture_output=True, text=True, timeout=30)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
            cls.binaries[(network, low, offline)] = binary

    def scenario(self, name, configuration=(1, 1)):
        if len(configuration) == 2:
            configuration += (0,)
        result = subprocess.run([str(self.binaries[configuration]), name],
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_stage_specific_positive_evidence(self):
        self.scenario("phase-evidence")

    def test_stt_and_actual_decode_receipt_recover_unprobed_media(self):
        self.scenario("decoded-media")

    def test_wifi_recovery_does_not_resume_microphone(self):
        self.scenario("wifi-retirement")

    def test_health_events_are_copied_and_old_protocol_epoch_is_ignored(self):
        self.scenario("copied-health-event")

    def test_recovery_withdraws_an_unstarted_sound_before_the_next_tick(self):
        self.scenario("withdraw-before-start")

    def test_link_edge_prevents_a_stale_service_sound(self):
        self.scenario("raw-link-priority")

    def test_old_decode_observer_cannot_consume_the_new_recovery_request(self):
        self.scenario("decoded-request-race")

    def test_old_media_evidence_is_rejected_after_same_channel_restart(self):
        self.scenario("same-token-old-request")

    def test_reminder_precedes_listening_for_both_drain_orders(self):
        self.scenario("listen-gap")
        self.scenario("drained-gap")

    def test_pause_retains_delayed_started_receipt_without_reopening_microphone(self):
        self.scenario("paused-late-start")

    def test_muted_reminder_remains_pending(self):
        self.scenario("mute-and-retry")

    def test_active_user_start_is_not_delayed_by_an_unstarted_reminder(self):
        self.scenario("active-user-first-listen")

    def test_feature_switches_preserve_independent_paths(self):
        self.scenario("phase-evidence", (1, 0))
        self.scenario("mute-and-retry", (0, 1))
        self.scenario("disabled", (0, 0))

    def test_only_actual_output_persists_the_reminder_across_restarts(self):
        self.scenario("receipt-persistence")

    def test_failed_nvs_commit_retries_without_repeating_the_sound(self):
        self.scenario("commit-retry")

    def test_failed_nvs_load_defers_sound_and_retries(self):
        self.scenario("load-error")

    def test_continuous_thirty_second_wait_ends_interaction_without_reopening_it(self):
        self.scenario("force-after-wait")
        self.scenario("mute-resets-wait")
        self.scenario("unknown-resets-wait")

    def test_offline_battery_and_local_command_timeout_use_real_home_cancellation(self):
        for scenario in ("offline-battery", "local-command-timeout", "assets-block-wait"):
            self.scenario(scenario, (0, 1, 1))

    def test_reboot_flushes_only_actual_output_receipts_without_draining_other_work(self):
        for scenario in ("reboot-queued-start", "reboot-start-during-stop", "reboot-no-output",
                         "reboot-unrelated-receipt"):
            self.scenario(scenario)

    def test_low_battery_barrier_blocks_new_home_input_and_always_releases(self):
        for scenario in ("barrier-retry", "barrier-mute", "barrier-unknown", "barrier-recovery",
                         "barrier-user-cancel", "barrier-failed-playback", "barrier-preserves-pause",
                         "barrier-async-open", "barrier-gap-user-cancel"):
            with self.subTest(scenario=scenario):
                self.scenario(scenario, (0, 1, 1))


STORY_ALERT_PREEMPTION_HARNESS = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <string_view>
#include <vector>

#include "main/boards/common/battery_status.h"
#include "main/device_state.h"

static uint64_t g_now_ms = 50000;
static uint64_t NowMs() { return g_now_ms; }

namespace Lang {
namespace Sounds {
const char* OGG_LOW_BATTERY = "low_battery";
}
}

enum ListeningMode { kListeningModeAutoStop = 0, kListeningModeRealtime = 1 };
enum class HomeTfStopReason : uint8_t { Alert = 7 };

struct AudioService {
    bool playback_idle = false;
    bool local_sound_busy = false;
    bool voice_detected = false;
    bool input_paused = false;
    bool play_result = true;
    int play_calls = 0;
    std::string_view last_sound;
    bool IsPlaybackIdle() const { return playback_idle; }
    bool IsLocalSoundBusy() const { return local_sound_busy; }
    bool IsVoiceDetected() const { return voice_detected; }
    void SetInputPaused(bool v) { input_paused = v; }
    bool TryPlayLocalSound(const std::string_view& sound, uint32_t) {
        ++play_calls;
        last_sound = sound;
        return play_result;
    }
};

struct HomeTfPlayer {
    static HomeTfPlayer& GetInstance() {
        static HomeTfPlayer instance;
        return instance;
    }
    bool playing = false;
    AudioService* audio = nullptr;
    std::vector<HomeTfStopReason> stop_reasons;
    bool IsPlaying() const { return playing; }
    void Stop(HomeTfStopReason reason) {
        stop_reasons.push_back(reason);
        playing = false;
        if (audio) {
            audio->playback_idle = true;
        }
    }
};

struct OutputVolumeStatus {
    int volume = 60;
};

struct AudioCodec {
    int volume = 60;
    OutputVolumeStatus GetOutputVolumeStatus() const { return {volume}; }
};

struct Board {
    static Board& GetInstance() {
        static Board b;
        return b;
    }
    AudioCodec codec;
    BatteryStatus battery;
    AudioCodec* GetAudioCodec() { return &codec; }
    BatteryStatus GetBatteryStatus() const { return battery; }
};

struct LowBatteryReminderStub {
    uint64_t pending_episode = 0;
    int observe_calls = 0;
    void Observe(const BatteryStatus&) { ++observe_calls; }
    uint64_t PendingEpisode() const { return pending_episode; }
};

struct NotifyPlayer {
    bool busy = false;
    bool IsBusy() const { return busy; }
};

struct Application {
    enum class LocalPromptKind { None, LowBattery, Network };
    struct LocalPromptContext {
        uint32_t id = 0;
        LocalPromptKind kind = LocalPromptKind::None;
        uint64_t low_episode = 0;
        bool resume_listening = false;
        bool restore_standby = false;
        bool cancelled = false;
        uint32_t intent = 0;
        uint32_t pause_sequence = 0;
        uint64_t channel = 0;
    };

    DeviceState state_ = kDeviceStateIdle;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    AudioService audio_service_;
    NotifyPlayer notify_player_;
    LowBatteryReminderStub low_battery_reminder_;
    LocalPromptContext local_prompt_;
    std::atomic<bool> activation_guidance_pending_{false};
    std::atomic<bool> home_assets_busy_{false};
    std::atomic<bool> home_configuring_{false};
    std::atomic<bool> home_menu_open_{false};
    std::atomic<uint64_t> accepted_channel_token_{0};
    bool low_battery_store_loaded_ = true;
    bool low_battery_store_init_result_ = true;
    bool low_battery_input_barrier_ = false;
    bool low_battery_forced_standby_ = false;
    uint64_t local_prompt_retry_after_ms_ = 0;
    uint32_t next_id_ = 1;
    int story_ui_refreshes_ = 0;

    void HomeRefreshStoryDisplay(bool = false) { ++story_ui_refreshes_; }
    DeviceState GetDeviceState() const { return state_; }
    bool IsListeningPaused() const { return false; }
    bool InitializeLowBatteryReminder() {
        if (low_battery_store_init_result_) {
            low_battery_store_loaded_ = true;
        }
        return low_battery_store_loaded_;
    }
    void PersistLowBatteryReminder() {}
    uint32_t AllocatePlaybackId() { return next_id_++; }
    uint32_t ConversationIntentSequence() const { return 1; }
    uint32_t ListeningPauseSequence() const { return 1; }
    void ReleaseLowBatteryInputBarrier() { low_battery_input_barrier_ = false; }
    bool TryStartPendingLocalPrompt(bool before_listening);
};
'''

STORY_ALERT_PREEMPTION_CHECKS = r'''
int main() {
    auto& player = HomeTfPlayer::GetInstance();
    auto& board = Board::GetInstance();
    Application app;
    player.audio = &app.audio_service_;

    // 1. Healthy battery (pending_episode == 0): never stops playing story
    player.playing = true;
    player.stop_reasons.clear();
    app.audio_service_.playback_idle = false;
    app.low_battery_reminder_.pending_episode = 0;
    assert(!app.TryStartPendingLocalPrompt(false));
    assert(player.playing && player.stop_reasons.empty());
    assert(app.audio_service_.play_calls == 0);

    // 2. Pending low battery but volume == 0 (muted): never stops playing story
    board.codec.volume = 0;
    app.low_battery_reminder_.pending_episode = 1;
    assert(!app.TryStartPendingLocalPrompt(false));
    assert(player.playing && player.stop_reasons.empty());
    assert(app.audio_service_.play_calls == 0);

    // 3. Pending low battery but NVS store failed to load: never stops playing story
    board.codec.volume = 60;
    app.low_battery_store_loaded_ = false;
    app.low_battery_store_init_result_ = false;
    assert(!app.TryStartPendingLocalPrompt(false));
    assert(player.playing && player.stop_reasons.empty());

    // 4. Pending low battery during retry backoff: never stops playing story
    app.low_battery_store_loaded_ = true;
    app.low_battery_store_init_result_ = true;
    app.local_prompt_retry_after_ms_ = g_now_ms + 5000;
    assert(!app.TryStartPendingLocalPrompt(false));
    assert(player.playing && player.stop_reasons.empty());

    // 5. Pending low battery during Activating: never stops playing story
    app.local_prompt_retry_after_ms_ = 0;
    app.state_ = kDeviceStateActivating;
    assert(!app.TryStartPendingLocalPrompt(false));
    assert(player.playing && player.stop_reasons.empty());

    // 6. Pending low battery in Idle with volume > 0: stops story with Alert BEFORE IsPlaybackIdle() and plays low_battery
    app.state_ = kDeviceStateIdle;
    assert(app.TryStartPendingLocalPrompt(false));
    assert(!player.playing);
    assert(player.stop_reasons.size() == 1 && player.stop_reasons[0] == HomeTfStopReason::Alert);
    assert(app.story_ui_refreshes_ == 1);
    assert(app.audio_service_.play_calls == 1);
    assert(app.audio_service_.last_sound == "low_battery");
    assert(app.low_battery_input_barrier_);
    assert(app.local_prompt_.kind == Application::LocalPromptKind::LowBattery);

    return 0;
}
'''


class HomeTfStoryAlertPreemptionTests(unittest.TestCase):
    def test_low_battery_alert_preempts_playing_story_only_when_ready_and_audible(self):
        compiler = compiler_command()
        alerts_source = (ROOT / "main/application_alerts.cc").read_text(encoding="utf-8")
        method = definition(alerts_source, "bool Application::TryStartPendingLocalPrompt(bool before_listening)")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            cpp = path / "story_alert_preempt.cc"
            cpp.write_text(
                STORY_ALERT_PREEMPTION_HARNESS + "\n" + method + "\n" + STORY_ALERT_PREEMPTION_CHECKS,
                encoding="utf-8",
            )
            binary = path / "story_alert_preempt"
            compiled = subprocess.run(
                compiler
                + [
                    "-std=c++20",
                    "-pthread",
                    "-fsanitize=undefined",
                    "-fno-sanitize-recover=undefined",
                    "-DCONFIG_WAVESHARE_1_85C_HOME=1",
                    "-DCONFIG_WAVESHARE_1_85C_HOME_OFFLINE=1",
                    "-DCONFIG_WAVESHARE_1_85C_HOME_USB_MSC=1",
                    "-DCONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS=1",
                    "-DCONFIG_WAVESHARE_1_85C_HOME_LOW_BATTERY_ALERTS=1",
                    "-DCONFIG_WAVESHARE_1_85C_HOME_NETWORK_ALERTS=0",
                    "-I",
                    str(ROOT),
                    str(cpp),
                    "-o",
                    str(binary),
                ],
                capture_output=True,
                text=True,
                timeout=30,
            )
            if compiled.returncode:
                raise AssertionError(compiled.stdout + compiled.stderr)
            executed = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(executed.returncode, 0, executed.stdout + executed.stderr)
