#include "application.h"

#if CONFIG_WAVESHARE_1_85C_HOME_OFFLINE
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_timer.h>
#include <iterator>

#include "assets.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display.h"
#include "settings.h"
#if CONFIG_HOME_LOCAL_LOGS
#include "home_local_log.h"
#endif
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
#include "home_tf_player.h"
#endif

namespace {
uint64_t HomeNow() { return esp_timer_get_time() / 1000; }
// libopus 以 16kHz 单声道的 960 个零采样编码；解码为 60ms 静音，无麦克风数据。
std::unique_ptr<AudioStreamPacket> HomeWakePrimingPacket() {
    static constexpr uint8_t kSilenceOpus[] = {
        0x58, 0x02, 0xf9, 0x30, 0x4d, 0xbb, 0x0d, 0xe5, 0xe3, 0x92,
        0x09, 0x89, 0x38, 0xeb, 0xca, 0xe1, 0xb1, 0xd1, 0xdd, 0x85,
    };
    auto packet = std::make_unique<AudioStreamPacket>();
    packet->sample_rate = 16000;
    packet->frame_duration = 60;
    packet->payload.assign(std::begin(kSilenceOpus), std::end(kSilenceOpus));
    return packet;
}
struct HomeWork {
    std::function<void()> run;
};
bool RunHomeWork(std::function<void()> run) {
    auto* work = new (std::nothrow) HomeWork{std::move(run)};
    if (!work)
        return false;
    if (xTaskCreate(
            [](void* arg) {
                std::unique_ptr<HomeWork> task(static_cast<HomeWork*>(arg));
                task->run();
                task.reset();
                vTaskDelete(nullptr);
            },
            "home_work", 8192, work, 2, nullptr) != pdPASS) {
        delete work;
        return false;
    }
    return true;
}
}  // namespace

bool Application::HomeAllowsConversation() const {
    return !home_assets_busy_ && !home_menu_open_ && !home_disconnect_pending_ && home_online_ &&
           !home_configuring_;
}

void Application::HomeProtocolFailure(uint32_t epoch, const Protocol::HealthEvent& event) {
    if (epoch != protocol_callback_epoch_.load() || !HomeAllowsConversation() || !protocol_)
        return;
    if (event.stage == Protocol::HealthStage::Handshake &&
        event.outcome == Protocol::HealthOutcome::Started) {
        home_health_channel_ = event.source_channel_token;
        return;
    }
    if (event.outcome != Protocol::HealthOutcome::Failed)
        return;
    // Close advances the transport token before publishing failure for the retired source.
    // Track the most recent handshake identity, not the transport's post-close token.
    if (event.stage != Protocol::HealthStage::Control &&
        (event.source_channel_token == 0 || event.source_channel_token != home_health_channel_))
        return;
    home_online_ = false;
    home_reason_ = "语音服务不可用";
    home_policy_.RecoveryFailed(HomeNow());
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    const bool keep_story =
        HomeTfPlayer::GetInstance().IsPlaying() || HomeTfPlayer::GetInstance().HasPendingPlay();
    home_preserve_story_on_cancel_ = keep_story;
    HomeCancelInteraction();
    home_preserve_story_on_cancel_ = false;
#else
    HomeCancelInteraction();
#endif
    SetDeviceState(kDeviceStateOffline);
    HomeRestoreStandby();
}

void Application::InitializeHomeOffline() {
    Settings settings("home", false);
    int32_t offline = 0;
    auto err = settings.TryGetInt("offline", offline);
    bool manual = offline == 1;
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        manual = true;
        home_reason_ = "离线设置读取失败";
    }
    home_policy_.Start(manual, HomeNow());
    home_front_deadline_ = HomeNow() + 15000;
    esp_ota_mark_app_valid_cancel_rollback();
    esp_timer_create_args_t timer = {};
    timer.callback = [](void* arg) {
        auto* app = static_cast<Application*>(arg);
        app->Schedule([app]() { app->TickHomeOffline(); });
    };
    timer.arg = this;
    timer.name = "home_command";
    esp_timer_create(&timer, &home_command_timer_);
    auto& board = Board::GetInstance();
    board.SetNetworkEnabled(!manual);
    if (!manual && !board.HasNetworkConfiguration()) {
        home_configuring_ = true;
        SetDeviceState(kDeviceStateWifiConfiguring);
        board.RequestWifiConfiguration();
    } else if (manual) {
        SetDeviceState(kDeviceStateOffline);
    }
    HomeRestoreStandby();
}

void Application::HomeRetireProtocol() {
    protocol_callback_epoch_.fetch_add(1);
    auto old = std::move(protocol_);
    if (!old)
        return;
    if (home_async_busy_)
        return;  // In-flight opener owns and closes its retired instance.
    home_async_busy_ = true;
    if (!RunHomeWork([this, old]() {
            old->CloseAudioChannel();
            Schedule([this]() { home_async_busy_ = false; });
        })) {
        protocol_ = std::move(old);
        home_async_busy_ = false;
    }
}

void Application::HomeCancelInteraction() {
#if CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS
    CancelLocalPrompt(false);
#endif
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    const bool preserving_active_story =
        home_preserve_story_on_cancel_ && HomeTfPlayer::GetInstance().IsPlaying();
    if (!home_preserve_story_on_cancel_ &&
        (HomeTfPlayer::GetInstance().IsPlaying() ||
         HomeTfPlayer::GetInstance().HasPendingPlay())) {
        HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Menu);
    }
#else
    constexpr bool preserving_active_story = false;
#endif
#if CONFIG_HOME_LOCAL_LOGS
    HomeLocalLog::GetInstance().Record("interaction_cancel", "home", ConversationIntentSequence());
#endif
    home_pending_conversation_ = false;
    conversation_intent_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(audio_receive_mutex_);
        conversation_events_enabled_ = false;
        accepted_channel_token_ = 0;
#if CONFIG_HOME_LOCAL_LOGS
        audio_service_.DiagnoseConversationCancel("cancel");
#endif
    }
    pending_listening_start_ = false;
    play_popup_on_listening_ = false;
    EndWaitingResponseTurn();
    home_policy_.CancelCommand();
    if (home_command_timer_)
        esp_timer_stop(home_command_timer_);
    if (!home_assets_busy_) {
        audio_service_.StopLocalCommands();
        audio_service_.SetInputPaused(true);
        if (!preserving_active_story) {
            audio_service_.ResetDecoder();
            StopNotification();
        } else if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
    }
    HomeRetireProtocol();
}

void Application::HomeRestoreStandby() {
#if CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS
    if (low_battery_input_barrier_) {
        audio_service_.SetInputPaused(true);
        return;
    }
#endif
    if (home_assets_busy_)
        return;
    auto* display = Board::GetInstance().GetDisplay();
    if (home_policy_.MenuOpen()) {
        audio_service_.SetInputPaused(true);
        HomeShowMenu();
        return;
    }
    if (home_configuring_) {
        audio_service_.SetInputPaused(true);
        display->SetStatus("配网中，单击 BOOT 离线使用");
        return;
    }
    if (home_policy_.CommandActive()) {
        display->SetStatus("请说指令");
        return;
    }
    const bool paused = IsListeningPaused();
    audio_service_.SetInputPaused(paused);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(!paused);
    if (paused)
        display->SetStatus(Lang::Strings::LISTENING_PAUSED);
    else if (home_policy_.mode() == HomeOfflinePolicy::Mode::ManualOffline)
        display->SetStatus("手动离线");
    else if (home_policy_.mode() == HomeOfflinePolicy::Mode::AutomaticOffline)
        display->SetStatus(home_reason_.empty() ? "离线待机" : home_reason_.c_str());
    else
        display->SetStatus(Lang::Strings::STANDBY);
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    if (HomeTfPlayer::GetInstance().IsPlaying() && !HomeTfPlayer::GetInstance().IsMenuPaused()) {
        HomeRefreshStoryDisplay(false);
    }
#endif
}

void Application::HomeSetManualOffline() {
    home_online_ = false;
    home_policy_.ManualOffline();
    home_configuring_ = false;
    home_network_.Invalidate(++home_network_epoch_);
    HomeCancelInteraction();
    Board::GetInstance().SetNetworkEnabled(false);
    Settings settings("home", true);
    if (settings.TrySetIntAndCommit("offline", 1) != ESP_OK) {
        Board::GetInstance().GetDisplay()->ShowNotification("本次已离线，设置保存失败");
    }
    SetDeviceState(kDeviceStateOffline);
    HomeRestoreStandby();
}

bool Application::HandleHomePrimaryButton() {
#if CONFIG_HOME_LOCAL_LOGS
    HomeLocalLog::GetInstance().Record("button", "home", ConversationIntentSequence());
#endif
#if CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS
    if (low_battery_input_barrier_) {
        HomeCancelInteraction();
        RetireConversationHealth();
        SetDeviceState(home_policy_.mode() == HomeOfflinePolicy::Mode::Online ? kDeviceStateIdle
                                                                           : kDeviceStateOffline);
        HomeRestoreStandby();
        return true;
    }
#endif
    if (home_assets_busy_ || GetDeviceState() == kDeviceStateUpgrading)
        return true;
    if (home_policy_.MenuOpen()) {
        home_policy_.NextMenuItem();
        HomeShowMenu();
        return true;
    }
    if (home_configuring_) {
        HomeSetManualOffline();
        return true;
    }
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    if (HomeTfPlayer::GetInstance().IsPlaying()) {
        HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Boot);
        HomeRestoreStandby();
        return true;
    }
#endif
    if (IsListeningPaused()) {
        HomeRestoreStandby();
        return true;
    }
    if (home_policy_.CommandActive()) {
        HomeCancelInteraction();
        SetDeviceState(kDeviceStateOffline);
        HomeRestoreStandby();
    } else if (GetDeviceState() == kDeviceStateListening ||
               GetDeviceState() == kDeviceStateConnecting) {
        HomeCancelInteraction();
        SetDeviceState(kDeviceStateIdle);
        HomeRestoreStandby();
    } else if (home_policy_.mode() == HomeOfflinePolicy::Mode::Online) {
        HomeStartConversation();
    } else {
        HomeStartCommand();
    }
    return true;
}

void Application::NetworkMenuPressed() {
#if CONFIG_HOME_LOCAL_LOGS
    HomeLocalLog::GetInstance().Record("network_menu", "home", ConversationIntentSequence());
#endif
    if (home_assets_busy_ || GetDeviceState() == kDeviceStateUpgrading || home_configuring_)
        return;
    if (home_policy_.MenuOpen()) {
        HomeExecuteMenu();
        return;
    }
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    if (HomeTfPlayer::GetInstance().IsPlaying()) {
        HomeTfPlayer::GetInstance().PauseForMenu();
        audio_service_.SetInputPaused(true);
    } else {
        HomeCancelInteraction();
    }
    HomeOpenMenu();
#else
    HomeCancelInteraction();
    home_policy_.OpenMenu();
#endif
    home_menu_open_ = true;
    if (auto* backlight = Board::GetInstance().GetBacklight())
        backlight->SetDisplayOff(false);
    SetDeviceState(home_policy_.mode() == HomeOfflinePolicy::Mode::Online ? kDeviceStateIdle
                                                                          : kDeviceStateOffline);
    HomeShowMenu();
}

#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
void Application::HomeOpenMenu() {
    auto& player = HomeTfPlayer::GetInstance();
    int extra = 0;
    if (player.IsPlaying()) {
        extra = 2;
    } else if (player.storage_state() == HomeTfStorageState::Local && player.TrackCount() > 0) {
        extra = 1;
    }
    home_menu_story_items_ = extra;
    home_policy_.OpenMenu(extra);
}
#endif

void Application::HomeShowMenu() {
    std::vector<std::string> items;
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    if (home_menu_story_items_ == 2) {
        items.push_back("下一集");
        items.push_back("停止故事");
    } else if (home_menu_story_items_ == 1) {
        items.push_back("听故事");
    }
#endif
    switch (home_policy_.mode()) {
        case HomeOfflinePolicy::Mode::Online:
            items.push_back("离线使用");
            items.push_back("进入配网");
            items.push_back("返回");
            break;
        case HomeOfflinePolicy::Mode::AutomaticOffline:
            items.push_back("立即重试");
            items.push_back("保持离线");
            items.push_back("进入配网");
            items.push_back("返回");
            break;
        case HomeOfflinePolicy::Mode::ManualOffline:
            items.push_back("恢复联网");
            items.push_back("进入配网");
            items.push_back("返回");
            break;
    }
    Board::GetInstance().GetDisplay()->ShowNetworkMenu(items, home_policy_.Selected());
}

bool Application::HandleHomeTouch(int x, int y) {
    if (!home_policy_.MenuOpen())
        return false;
    int item = Board::GetInstance().GetDisplay()->NetworkMenuHitTest(x, y);
    if (item >= 0 && item < home_policy_.MenuSize()) {
        home_policy_.Select(item);
        HomeExecuteMenu();
    }
    return true;
}

void Application::HomeExecuteMenu() {
    const auto mode = home_policy_.mode();
    int index = home_policy_.Selected();
#if CONFIG_HOME_LOCAL_LOGS
    HomeLocalLog::GetInstance().Record("network_menu_selection", "touch_or_boot", ConversationIntentSequence(), std::to_string(index));
#endif
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    const int story_items = home_menu_story_items_;
    home_menu_story_items_ = 0;
#else
    const int story_items = 0;
#endif
    const int total_size = home_policy_.MenuSize();
    const bool back = index == total_size - 1;
    const bool config = index == total_size - 2;
    const int net_index = index - story_items;
    const bool offline = (net_index >= 0) &&
                         ((mode == HomeOfflinePolicy::Mode::Online && net_index == 0) ||
                          (mode == HomeOfflinePolicy::Mode::AutomaticOffline && net_index == 1));
    home_policy_.CloseMenu();
    home_menu_open_ = false;
    Board::GetInstance().GetDisplay()->ShowNetworkMenu({}, 0);
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    if (story_items == 1 && index == 0) {
        HomeTfPlayer::GetInstance().StartMenuResume();
        HomeRestoreStandby();
        return;
    }
    if (story_items == 2 && index == 0) {
        HomeTfPlayer::GetInstance().NextFromMenu();
        HomeRestoreStandby();
        return;
    }
    if (story_items == 2 && index == 1) {
        HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Menu);
        HomeRestoreStandby();
        return;
    }
#endif
    if (back) {
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
        if (story_items == 2 && HomeTfPlayer::GetInstance().IsMenuPaused()) {
            HomeTfPlayer::GetInstance().ResumeFromMenu();
        }
#endif
        HomeRestoreStandby();
        TickHomeOffline();
        return;
    }
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    if (HomeTfPlayer::GetInstance().IsPlaying()) {
        HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Menu);
    }
#endif
    if (offline) {
        HomeSetManualOffline();
        return;
    }
    Settings settings("home", true);
    if (settings.TrySetIntAndCommit("offline", 0) != ESP_OK) {
        Board::GetInstance().GetDisplay()->ShowNotification("联网设置保存失败");
        HomeRestoreStandby();
        return;
    }
    home_network_.Invalidate(++home_network_epoch_);
    home_policy_.AllowNetwork(HomeNow());
    home_reason_ = "正在重试联网";
    if (config) {
        home_configuring_ = true;
        SetDeviceState(kDeviceStateWifiConfiguring);
        if (!Board::GetInstance().RequestWifiConfiguration()) {
            home_configuring_ = false;
            home_reason_ = "配网不可用";
            SetDeviceState(kDeviceStateOffline);
        }
    } else {
        home_configuring_ = false;
        Board::GetInstance().SetNetworkEnabled(true);
        SetDeviceState(kDeviceStateOffline);
    }
    HomeRestoreStandby();
    TickHomeOffline();
}

void Application::HomeStartCommand() {
#if CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS
    if (low_battery_input_barrier_)
        return;
#endif
#if CONFIG_HOME_LOCAL_LOGS
    HomeLocalLog::GetInstance().Record("local_command_requested", "home", ConversationIntentSequence());
#endif
    if (home_assets_busy_ || home_configuring_ || home_policy_.MenuOpen() || IsListeningPaused())
        return;
    if (!audio_service_.HasLocalCommands()) {
        Board::GetInstance().GetDisplay()->ShowNotification("本地语音不可用");
        HomeRestoreStandby();
        return;
    }
    HomeCancelInteraction();
    SetDeviceState(kDeviceStateOffline);
    const auto generation = home_policy_.BeginCommand(HomeNow());
    audio_service_.SetInputPaused(false);
    if (!audio_service_.StartLocalCommands(generation)) {
        home_policy_.CancelCommand();
        Board::GetInstance().GetDisplay()->ShowNotification("本地语音不可用");
        HomeRestoreStandby();
        return;
    }
#if CONFIG_HOME_LOCAL_LOGS
    HomeLocalLog::GetInstance().Record("local_command_opened", "home", ConversationIntentSequence(), std::to_string(generation));
#endif
    SetDeviceState(kDeviceStateLocalCommand);
    audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    if (home_command_timer_)
        esp_timer_start_once(home_command_timer_, 8000000);
    HomeRestoreStandby();
}

void Application::HomeHandleCommand(const std::string& action, uint64_t generation) {
    if (home_assets_busy_ || IsListeningPaused() || home_policy_.MenuOpen() ||
        !home_policy_.AcceptCommand(generation, HomeNow()))
        return;
#if CONFIG_HOME_LOCAL_LOGS
    HomeLocalLog::GetInstance().Record("local_command", "recognizer", ConversationIntentSequence(), action);
#endif
    home_policy_.CancelCommand();
    audio_service_.StopLocalCommands();
    if (home_command_timer_)
        esp_timer_stop(home_command_timer_);
    auto& board = Board::GetInstance();
    auto* display = board.GetDisplay();
    auto* codec = board.GetAudioCodec();
    auto* backlight = board.GetBacklight();
    std::string feedback = "操作失败";
    if (action == "cancel")
        feedback = "已取消";
    else if ((action == "screen_on" || action == "screen_off") && backlight) {
        if (backlight->SetDisplayOff(action == "screen_off") == ESP_OK)
            feedback = action == "screen_on" ? "已打开屏幕" : "已关闭屏幕";
    } else if ((action == "volume_up" || action == "volume_down") && codec) {
        const int value =
            std::clamp(codec->output_volume() + (action == "volume_up" ? 10 : -10), 0, 100);
        const auto status = value == codec->output_volume() ? codec->GetOutputVolumeStatus()
                                                            : codec->SetOutputVolumeChecked(value);
        if (status.persisted && status.error == ESP_OK)
            feedback = "音量 " + std::to_string(status.volume) +
                       (status.applied ? "" : "（已保存，尚未应用）");
    } else if ((action == "brightness_up" || action == "brightness_down") && backlight) {
        const int value = std::clamp(
            backlight->GetStatus().brightness + (action == "brightness_up" ? 10 : -10), 1, 100);
        const auto previous = backlight->GetStatus();
        const auto status =
            value == previous.brightness ? previous : backlight->SetBrightnessChecked(value);
        if (status.persisted && status.error == ESP_OK)
            feedback = "亮度 " + std::to_string(status.brightness) +
                       (status.display_off ? "（息屏）" : "");
    } else if (action == "device_status") {
        if (backlight)
            backlight->SetDisplayOff(false);
        const auto battery = board.GetBatteryStatus();
        const char* bars = BatteryBandName(battery.band);
        feedback = std::string("电池 ") + (bars ? bars : "未知") + "\n音量 " +
                   (codec ? std::to_string(codec->output_volume()) : "未知") + " 亮度 " +
                   (backlight ? std::to_string(backlight->GetStatus().brightness) : "未知") + "\n" +
                   (home_policy_.mode() == HomeOfflinePolicy::Mode::ManualOffline
                        ? "手动离线"
                        : (home_reason_.empty() ? "服务不可用" : home_reason_));
    }
    SetDeviceState(kDeviceStateOffline);
    display->SetChatMessage("assistant", feedback.c_str());
#if CONFIG_HOME_LOCAL_LOGS
    HomeLocalLog::GetInstance().Record("local_command_result", "home", ConversationIntentSequence(), feedback);
#endif
    if (feedback != "操作失败" && action != "cancel")
        audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
    HomeRestoreStandby();
}

void Application::HomeStartConversation(const std::string& wake_word) {
#if CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS
    if (low_battery_input_barrier_)
        return;
#endif
    if (!HomeAllowsConversation() || IsListeningPaused())
        return;
    if (home_async_busy_) {
        home_pending_conversation_ = true;
        home_pending_wake_ = wake_word;
        SetDeviceState(kDeviceStateIdle);
        SetDeviceState(kDeviceStateConnecting);
        return;
    }
    HomeCancelInteraction();
    if (home_async_busy_) {
        home_pending_conversation_ = true;
        home_pending_wake_ = wake_word;
        SetDeviceState(kDeviceStateIdle);
        SetDeviceState(kDeviceStateConnecting);
        return;
    }
    home_pending_conversation_ = false;
    InitializeProtocol();
    auto protocol = protocol_;
    auto intent = ConversationIntentSequence();
    const bool prime_mqtt_wake = home_use_mqtt_ && !wake_word.empty();
#if CONFIG_HOME_LOCAL_LOGS
    HomeLocalLog::GetInstance().Record("conversation_requested", wake_word.empty() ? "boot" : "wake", intent, wake_word);
#endif
    home_async_busy_ = true;
    SetDeviceState(kDeviceStateIdle);
    SetDeviceState(kDeviceStateConnecting);
    if (!RunHomeWork([this, protocol, intent, wake_word, prime_mqtt_wake]() {
            bool opened = protocol->Start() && protocol->OpenAudioChannel();
            if (opened && prime_mqtt_wake && intent == ConversationIntentSequence()) {
                // 先建立 UDP 上行，再允许 detect；只尝试一次，失败保留原会话入口。
                // 已有协议健康回调仍负责真实网络错误，不在此另行宣告全局离线。
                const bool sent = protocol->SendAudio(HomeWakePrimingPacket());
#if CONFIG_HOME_LOCAL_LOGS
                HomeLocalLog::GetInstance().Record("wake_audio_prime", "home", intent,
                                                   sent ? "sent" : "failed");
#else
                (void)sent;
#endif
            }
            if (intent != ConversationIntentSequence())
                protocol->CloseAudioChannel();
            Schedule([this, protocol, intent, opened, wake_word]() {
                home_async_busy_ = false;
                if (intent != ConversationIntentSequence() || protocol_ != protocol ||
                    !HomeAllowsConversation() || IsListeningPaused())
                    return;
#if CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS
                if (low_battery_input_barrier_)
                    return;
#endif
                if (!opened) {
                    home_online_ = false;
                    home_reason_ = "语音服务不可用";
                    home_policy_.RecoveryFailed(HomeNow());
                    HomeCancelInteraction();
                    SetDeviceState(kDeviceStateOffline);
                    HomeRestoreStandby();
                    return;
                }
                if (!AcceptConversationChannel())
                    return;
                audio_service_.SetInputPaused(false);
                if (!wake_word.empty())
                    protocol->SendWakeWordDetected(wake_word);
                SetListeningMode(GetDefaultListeningMode());
            });
        })) {
        home_async_busy_ = false;
        SetDeviceState(kDeviceStateIdle);
        HomeRestoreStandby();
    }
}

void Application::TickHomeOffline() {
    if (home_assets_busy_)
        return;
    auto& board = Board::GetInstance();
    if (home_policy_.Expired(HomeNow())) {
        HomeCancelInteraction();
        SetDeviceState(kDeviceStateOffline);
        HomeRestoreStandby();
    }
    HomeNetworkService::Result result;
    if (home_network_.TakeResult(result) && result.generation == home_network_epoch_) {
        has_server_time_ = has_server_time_ || result.has_server_time;
        if (result.ready && board.IsNetworkConnected() && !home_configuring_) {
            home_use_mqtt_ = result.use_mqtt;
            home_policy_.RecoverySucceeded();
        } else {
            home_policy_.RecoveryFailed(HomeNow());
            home_reason_ = result.activation_message.empty() ? "语音服务不可用" : "等待设备激活";
            if (!result.activation_message.empty())
                board.GetDisplay()->SetChatMessage("system", result.activation_message.c_str());
        }
    }
    if (home_policy_.mode() == HomeOfflinePolicy::Mode::AutomaticOffline &&
        GetDeviceState() == kDeviceStateStarting && HomeNow() >= home_front_deadline_) {
        SetDeviceState(kDeviceStateOffline);
        HomeRestoreStandby();
    }
    if (!home_configuring_ && audio_service_.IsPlaybackIdle() && home_policy_.ApplyRecovery()) {
        home_online_ = true;
        home_reason_.clear();
        SetDeviceState(kDeviceStateOffline);
        SetDeviceState(kDeviceStateIdle);
        HomeRestoreStandby();
    }
    if (!home_configuring_ && !home_async_busy_ && board.IsNetworkConnected() &&
        home_policy_.CanRecover(HomeNow()) && !home_network_.Busy()) {
        home_network_.StartRecovery(home_network_epoch_);
    }
    if (home_pending_conversation_ && !home_async_busy_ && HomeAllowsConversation() &&
        !IsListeningPaused()) {
        auto wake = home_pending_wake_;
        home_pending_conversation_ = false;
        HomeStartConversation(wake);
    }
    if (home_policy_.mode() == HomeOfflinePolicy::Mode::Online && !home_policy_.MenuOpen() &&
        GetDeviceState() == kDeviceStateIdle && !home_async_busy_ &&
        audio_service_.IsPlaybackIdle())
        HomeStartAssetUpdate();
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    if (HomeTfPlayer::GetInstance().PendingPlayTimedOut(HomeNow()) &&
        GetDeviceState() != kDeviceStateSpeaking && audio_service_.IsPlaybackIdle()) {
        HomeTryLaunchPendingStory();
    }
#endif
}

void Application::HomeStartAssetUpdate() {
    if (home_assets_attempted_ || home_assets_busy_)
        return;
    Settings settings("assets", false);
    const auto url = settings.GetString("download_url");
    if (url.empty())
        return;
    home_assets_attempted_ = true;
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    if (HomeTfPlayer::GetInstance().IsPlaying() || HomeTfPlayer::GetInstance().HasPendingPlay()) {
        HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Upgrade);
    }
#endif
    HomeCancelInteraction();
    if (home_async_busy_) {
        home_assets_attempted_ = false;
        return;
    }
    SetDeviceState(kDeviceStateUpgrading);
    home_assets_busy_ = true;
    if (!RunHomeWork([this, url]() {
            auto& assets = Assets::GetInstance();
            auto* display = Board::GetInstance().GetDisplay();
            bool prepared = audio_service_.PrepareForAssetUpdate();
            bool success = false;
            if (prepared && display->PrepareForAssetUpdate()) {
                success = assets.Download(url, [](int, size_t) {});
                const bool applied = assets.Apply();
                success = success && applied;
                if (success) {
                    Settings saved("assets", true);
                    if (saved.GetString("download_url") == url)
                        saved.EraseKey("download_url");
                }
            }
            audio_service_.ResumeAfterAssetUpdate();
            Schedule([this, success]() {
                home_assets_busy_ = false;
                SetDeviceState(home_online_ ? kDeviceStateIdle : kDeviceStateOffline);
                HomeRestoreStandby();
                Board::GetInstance().GetDisplay()->ShowNotification(success ? "资源更新完成"
                                                                            : "资源更新失败");
            });
        })) {
        home_assets_busy_ = false;
        SetDeviceState(kDeviceStateIdle);
        HomeRestoreStandby();
    }
}
#endif
