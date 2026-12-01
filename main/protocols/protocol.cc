#include "protocol.h"
#include "assets.h"

#include <esp_log.h>

#define TAG "Protocol"

#if CONFIG_HOME_LOCAL_LOGS
#include <esp_timer.h>
#include <cstdio>
#include <cstring>
#include "home_local_log.h"

std::shared_ptr<TransportAudioDiagnostics> Protocol::BeginAudioDiagnostics(ChannelToken token,
                                                                           const char* transport) {
    std::shared_ptr<TransportAudioDiagnostics> diagnostic;
    if (!recovery_probe_) {
        diagnostic = std::make_shared<TransportAudioDiagnostics>(
            token, transport, esp_timer_get_time,
            [](const TransportAudioDiagnostics::Snapshot& s, const char* reason) {
                char text[512];
                snprintf(
                    text, sizeof(text),
                    "ch=%llu r=%lu why=%s raw=%lu ok=%lu fmt=%lu seq=%lu gap=%lu crypt=%lu "
                    "old=%lu cb=%lu probe=%lu probe_old=%lu ctl_old=%lu up=%lu upfail=%lu "
                    "base=%lld rx0=%lld up0=%lld det0=%lld det1=%lld detok=%u "
                    "tts0=%lld start=%lld stop=%lld",
                    static_cast<unsigned long long>(s.channel), static_cast<unsigned long>(s.round),
                    reason,
                    static_cast<unsigned long>(s.counts[TransportAudioDiagnostics::RawAudio]),
                    static_cast<unsigned long>(s.counts[TransportAudioDiagnostics::Delivered]),
                    static_cast<unsigned long>(s.counts[TransportAudioDiagnostics::FormatRejected]),
                    static_cast<unsigned long>(
                        s.counts[TransportAudioDiagnostics::SequenceRejected]),
                    static_cast<unsigned long>(s.counts[TransportAudioDiagnostics::SequenceGap]),
                    static_cast<unsigned long>(
                        s.counts[TransportAudioDiagnostics::DecryptRejected]),
                    static_cast<unsigned long>(s.counts[TransportAudioDiagnostics::OldChannel]),
                    static_cast<unsigned long>(s.counts[TransportAudioDiagnostics::NoConsumer]),
                    static_cast<unsigned long>(s.counts[TransportAudioDiagnostics::ProbeReceived]),
                    static_cast<unsigned long>(
                        s.counts[TransportAudioDiagnostics::ProbeOldChannel]),
                    static_cast<unsigned long>(
                        s.counts[TransportAudioDiagnostics::ControlOldSession]),
                    static_cast<unsigned long>(s.uplink_ok),
                    static_cast<unsigned long>(s.uplink_failed), static_cast<long long>(s.base_ms),
                    static_cast<long long>(s.first_raw_ms),
                    static_cast<long long>(s.first_uplink_ms),
                    static_cast<long long>(s.detect_begin_ms),
                    static_cast<long long>(s.detect_end_ms), unsigned(s.detect_ok),
                    static_cast<long long>(s.first_tts_ms), static_cast<long long>(s.tts_start_ms),
                    static_cast<long long>(s.tts_stop_ms));
                HomeLocalLog::GetInstance().Record("protocol_audio", s.transport, 0, text);
            });
    }
    audio_diagnostics_.store(diagnostic);
    return diagnostic;
}

void Protocol::DiagnoseIncomingJson(const cJSON* root,
                                    const std::shared_ptr<TransportAudioDiagnostics>& diagnostic) {
    if (!diagnostic)
        return;
    const auto type = cJSON_GetObjectItem(root, "type");
    const auto state = cJSON_GetObjectItem(root, "state");
    if (cJSON_IsString(type) && strcmp(type->valuestring, "tts") == 0 && cJSON_IsString(state)) {
        if (strcmp(state->valuestring, "start") == 0)
            diagnostic->Tts(true);
        else if (strcmp(state->valuestring, "stop") == 0)
            diagnostic->Tts(false);
    }
}
#endif

void Protocol::AddClientCapabilities(cJSON* root, bool include_text_font) {
    auto capability = Assets::GetInstance().text_font_capability();
    auto features = cJSON_AddObjectToObject(root, "features");
    if (features == nullptr) {
        return;
    }
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON_AddBoolToObject(features, "mcp_20260728", true);
    cJSON_AddBoolToObject(features, "udp_probe", true);
#if CONFIG_USE_SERVER_AEC
    cJSON_AddBoolToObject(features, "aec", true);
#else
    cJSON_AddBoolToObject(features, "aec", false);
#endif
    cJSON_AddBoolToObject(features, "glyph_push", capability.glyph_push);

    if (!include_text_font || !capability.glyph_push) {
        return;
    }
    auto font = cJSON_AddObjectToObject(root, "text_font");
    if (font == nullptr) {
        return;
    }
    cJSON_AddStringToObject(font, "bundle", capability.bundle.c_str());
    cJSON_AddStringToObject(font, "charset", capability.charset.c_str());
    cJSON_AddNumberToObject(font, "size", capability.size);
    cJSON_AddNumberToObject(font, "bpp", capability.bpp);
}

void Protocol::OnIncomingJson(std::function<void(const cJSON* root, ChannelToken)> callback) {
    on_incoming_json_ = callback;
}

void Protocol::OnIncomingAudio(
    std::function<void(std::unique_ptr<AudioStreamPacket> packet, ChannelToken)> callback) {
    on_incoming_audio_ = callback;
}

void Protocol::OnAudioChannelOpened(std::function<void(ChannelToken)> callback) {
    on_audio_channel_opened_ = callback;
}

void Protocol::OnAudioChannelClosed(std::function<void(ChannelToken)> callback) {
    on_audio_channel_closed_ = callback;
}

void Protocol::OnNetworkError(std::function<void(const std::string& message)> callback) {
    on_network_error_ = callback;
}

void Protocol::OnConnected(std::function<void()> callback) { on_connected_ = callback; }

void Protocol::OnDisconnected(std::function<void()> callback) { on_disconnected_ = callback; }

void Protocol::OnHealthEvent(std::function<void(const HealthEvent&)> callback) {
    on_health_event_ = std::move(callback);
}

void Protocol::EmitHealthEvent(const HealthEvent& event) {
    if (event.attempt_id != 0 && on_health_event_ != nullptr) {
        on_health_event_(event);
    }
}

std::string Protocol::session_id() const {
    std::lock_guard<std::mutex> lock(session_mutex_);
    return session_id_;
}

void Protocol::SetSessionId(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(session_mutex_);
    session_id_ = session_id;
}

void Protocol::SetError(const std::string& message) {
    error_occurred_ = true;
    if (on_network_error_ != nullptr) {
        on_network_error_(message);
    }
}

void Protocol::SetError(const std::string& message, const std::string& detail) {
    if (detail.empty()) {
        SetError(message);
        return;
    }
    SetError(message + "\n" + detail);
}

void Protocol::SendAbortSpeaking(AbortReason reason) {
    std::string message = "{\"session_id\":\"" + session_id() + "\",\"type\":\"abort\"";
    if (reason == kAbortReasonWakeWordDetected) {
        message += ",\"reason\":\"wake_word_detected\"";
    }
    message += "}";
    SendText(message);
}

void Protocol::SendWakeWordDetected(const std::string& wake_word) {
    std::string json = "{\"session_id\":\"" + session_id() +
                       "\",\"type\":\"listen\",\"state\":\"detect\",\"text\":\"" + wake_word +
                       "\"}";
#if CONFIG_HOME_LOCAL_LOGS
    // 记录本次调用原通道与 API 起止时刻；成功不代表服务端收到 detect。
    auto diagnostic = AudioDiagnostics();
    if (diagnostic)
        diagnostic->DetectBegin();
    const bool sent = SendText(json);
    if (diagnostic)
        diagnostic->DetectEnd(sent);
#else
    SendText(json);
#endif
}

void Protocol::SendStartListening(ListeningMode mode) {
    std::string message = "{\"session_id\":\"" + session_id() + "\"";
    message += ",\"type\":\"listen\",\"state\":\"start\"";
    if (mode == kListeningModeRealtime) {
        message += ",\"mode\":\"realtime\"";
    } else if (mode == kListeningModeAutoStop) {
        message += ",\"mode\":\"auto\"";
    } else {
        message += ",\"mode\":\"manual\"";
    }
    message += "}";
    SendText(message);
}

void Protocol::SendStopListening() {
    std::string message =
        "{\"session_id\":\"" + session_id() + "\",\"type\":\"listen\",\"state\":\"stop\"}";
    SendText(message);
}

void Protocol::SendMcpMessage(const std::string& payload) {
    std::string message =
        "{\"session_id\":\"" + session_id() + "\",\"type\":\"mcp\",\"payload\":" + payload + "}";
    SendText(message);
}

bool Protocol::IsTimeout() const {
    const int kTimeoutSeconds = 120;
    auto now = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::seconds>(now - last_incoming_time_);
    bool timeout = duration.count() > kTimeoutSeconds;
    if (timeout) {
        ESP_LOGE(TAG, "Channel timeout %ld seconds", (long)duration.count());
    }
    return timeout;
}
