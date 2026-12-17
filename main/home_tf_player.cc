#include "home_tf_player.h"

#if defined(CONFIG_WAVESHARE_1_85C_HOME_USB_MSC) && CONFIG_WAVESHARE_1_85C_HOME_USB_MSC

#include <cJSON.h>
#include <dirent.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "esp_ae_rate_cvt.h"
#include "esp_audio_simple_dec.h"
#include "esp_mp3_dec.h"
#include "mcp_server.h"
#if CONFIG_HOME_LOCAL_LOGS
#include "home_local_log.h"
#endif

namespace {

constexpr char kTag[] = "HomeTfPlayer";
constexpr char kNvsNamespace[] = "home_story";
constexpr char kNvsKeyLastPath[] = "last_path";
constexpr char kNvsKeyLastDone[] = "last_done";

constexpr size_t kReadChunkBytes = 4096;
constexpr size_t kInitialDecodeOutBytes = 9216;
constexpr size_t kMaxDecodeOutBytes = 16384;
constexpr uint32_t kPcmFrameDurationMs = 60;
constexpr int kMaxConsecutiveDecodeErrors = 16;
constexpr uint32_t kUnmountWaitTimeoutMs = 1000;

// Keep inner JSON <= 5800 bytes and double-escaped MCP string <= 7400 bytes
// so McpTool::Call + ReplyResult envelope stays strictly <= 8000 bytes.
constexpr size_t kMaxInnerListJsonBytes = 5800;
constexpr size_t kMaxEscapedListJsonBytes = 7400;

uint64_t PlayerNowMs() { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }

size_t EstimateEscapedJsonBytes(std::string_view raw) {
    size_t escaped = 0;
    for (unsigned char c : raw) {
        if (c == '"' || c == '\\') {
            escaped += 2;
        } else if (c < 0x20) {
            escaped += 6;
        } else {
            ++escaped;
        }
    }
    return escaped;
}

std::string TruncateUtf8Prefix(std::string_view text, size_t max_bytes) {
    if (text.size() <= max_bytes) {
        return std::string(text);
    }
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(text.substr(0, cut));
}

}  // namespace

HomeTfPlayer& HomeTfPlayer::GetInstance() {
    // Immortal singleton: WorkerLoop runs for the lifetime of the firmware and
    // stays parked on cv_, so static destruction must never run ~condition_variable().
    static HomeTfPlayer* instance = new HomeTfPlayer();
    return *instance;
}

const char* HomeTfPlayer::StopReasonName(HomeTfStopReason reason) {
    switch (reason) {
        case HomeTfStopReason::EofCap:
            return "eof_cap";
        case HomeTfStopReason::TrackTimeout:
            return "track_timeout";
        case HomeTfStopReason::Boot:
            return "boot";
        case HomeTfStopReason::Wake:
            return "wake";
        case HomeTfStopReason::Mcp:
            return "mcp";
        case HomeTfStopReason::Menu:
            return "menu";
        case HomeTfStopReason::Usb:
            return "usb";
        case HomeTfStopReason::Alert:
            return "alert";
        case HomeTfStopReason::Upgrade:
            return "upgrade";
        case HomeTfStopReason::Error:
            return "error";
    }
    return "unknown";
}

const char* HomeTfPlayer::StorageStateName(HomeTfStorageState state) {
    switch (state) {
        case HomeTfStorageState::Local:
            return "local";
        case HomeTfStorageState::UsbBusy:
            return "usb_busy";
        case HomeTfStorageState::Absent:
        default:
            return "absent";
    }
}

void HomeTfPlayer::RecordLogEvent(const char* event, const std::string& detail) {
#if CONFIG_HOME_LOCAL_LOGS
    if (HomeLocalLog::GetInstance().GetStats().ready) {
        HomeLocalLog::GetInstance().Record(event, "tf_player", 0, detail);
    }
#else
    (void)event;
    (void)detail;
#endif
}

void HomeTfPlayer::ScheduleUiRefresh(bool notify_unplayable) {
    Application::GetInstance().Schedule([notify_unplayable]() {
        Application::GetInstance().HomeRefreshStoryDisplay(notify_unplayable);
    });
}

void HomeTfPlayer::EnsureWorkerStartedLocked() {
    if (task_ != nullptr) {
        return;
    }
    if (xTaskCreate(TaskEntry, "home_tf_player", 8192, this, tskIDLE_PRIORITY + 2, &task_) !=
        pdPASS) {
        task_ = nullptr;
        ESP_LOGE(kTag, "Failed to create home_tf_player task");
    }
}

void HomeTfPlayer::EnsureNvsLoadedLocked() {
    if (nvs_loaded_) {
        return;
    }
    last_path_.clear();
    last_done_ = false;
    nvs_handle_t handle = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) == ESP_OK) {
        char buf[kHomeTfMaxRelativePathBytes + 1] = {};
        size_t len = sizeof(buf);
        if (nvs_get_str(handle, kNvsKeyLastPath, buf, &len) == ESP_OK && len > 0) {
            last_path_.assign(buf);
            if (last_path_.size() > kHomeTfMaxRelativePathBytes) {
                last_path_.clear();
            }
        }
        int32_t done = 0;
        if (nvs_get_i32(handle, kNvsKeyLastDone, &done) == ESP_OK) {
            last_done_ = (done != 0);
        }
        nvs_close(handle);
    }
    nvs_loaded_ = true;
}

void HomeTfPlayer::PersistTrackStart(const std::string& relative_path) {
    bool need_write_path = false;
    bool need_write_done = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EnsureNvsLoadedLocked();
        need_write_path = (last_path_ != relative_path);
        need_write_done = last_done_ || need_write_path;
        last_path_ = relative_path;
        last_done_ = false;
    }
    if (!need_write_path && !need_write_done) {
        return;
    }
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Failed to open NVS namespace %s: %d", kNvsNamespace, err);
        return;
    }
    if (need_write_path) {
        err = nvs_set_str(handle, kNvsKeyLastPath, relative_path.c_str());
    }
    if (err == ESP_OK && need_write_done) {
        err = nvs_set_i32(handle, kNvsKeyLastDone, 0);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Failed to persist story start state: %d", err);
    }
}

void HomeTfPlayer::PersistTrackFinished(const std::string& relative_path) {
    bool already_done = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EnsureNvsLoadedLocked();
        if (last_path_ == relative_path && last_done_) {
            already_done = true;
        }
        last_path_ = relative_path;
        last_done_ = true;
    }
    if (already_done) {
        return;
    }
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Failed to open NVS namespace %s: %d", kNvsNamespace, err);
        return;
    }
    err = nvs_set_i32(handle, kNvsKeyLastDone, 1);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Failed to persist story completion state: %d", err);
    }
}

void HomeTfPlayer::OnStorageMountedLocal(const char* mount_point) {
    const std::string target_mount = (mount_point != nullptr && mount_point[0] != '\0')
                                         ? std::string(mount_point)
                                         : std::string("/sdcard");
    std::lock_guard<std::mutex> lock(mutex_);
    if (storage_state_ == HomeTfStorageState::Local && !unmount_barrier_active_ &&
        mount_point_ == target_mount) {
        return;
    }
    mount_point_ = target_mount;
    unmount_barrier_active_ = false;
    storage_state_ = HomeTfStorageState::Local;
    scan_requested_ = true;
    EnsureWorkerStartedLocked();
    cv_.notify_all();
}

void HomeTfPlayer::OnBeforeStorageUnmount() {
    uint32_t audio_gen = 0;
    bool was_playing = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        unmount_barrier_active_ = true;
        scan_requested_ = false;
        storage_state_ = HomeTfStorageState::UsbBusy;
        pending_play_armed_ = false;
        pending_play_index_ = -1;
        was_playing = session_active_;
        if (session_active_) {
            session_active_ = false;
            paused_for_menu_ = false;
            ++session_id_;
            audio_gen = active_audio_gen_;
            active_audio_gen_ = 0;
            pending_stop_reason_ = HomeTfStopReason::Usb;
            stop_reason_logged_ = false;
        }
        cv_.notify_all();
    }

    if (audio_gen != 0) {
        Application::GetInstance().GetAudioService().CancelExternalPlayback(audio_gen);
    }

    {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool released = cv_.wait_for(lock, std::chrono::milliseconds(kUnmountWaitTimeoutMs),
                                           [this]() { return worker_vfs_idle_; });
        if (!released) {
            ESP_LOGE(kTag, "Timed out waiting for home_tf_player to release VFS handles");
        }
        tracks_.clear();
        current_index_ = -1;
        episodes_played_ = 0;
    }

    if (was_playing) {
        RecordLogEvent("story_stop", StopReasonName(HomeTfStopReason::Usb));
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_reason_logged_ = true;
        }
        ScheduleUiRefresh(false);
    }
}

void HomeTfPlayer::OnStorageUsbExposed() {
    uint32_t audio_gen = 0;
    bool was_playing = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        storage_state_ = HomeTfStorageState::UsbBusy;
        unmount_barrier_active_ = true;
        scan_requested_ = false;
        pending_play_armed_ = false;
        pending_play_index_ = -1;
        was_playing = session_active_;
        if (session_active_) {
            session_active_ = false;
            paused_for_menu_ = false;
            current_index_ = -1;
            episodes_played_ = 0;
            ++session_id_;
            audio_gen = active_audio_gen_;
            active_audio_gen_ = 0;
        }
        tracks_.clear();
        cv_.notify_all();
    }
    if (audio_gen != 0) {
        Application::GetInstance().GetAudioService().CancelExternalPlayback(audio_gen);
    }
    if (was_playing) {
        ScheduleUiRefresh(false);
    }
}

void HomeTfPlayer::OnStorageAbsent() {
    uint32_t audio_gen = 0;
    bool was_playing = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        storage_state_ = HomeTfStorageState::Absent;
        unmount_barrier_active_ = true;
        scan_requested_ = false;
        pending_play_armed_ = false;
        pending_play_index_ = -1;
        was_playing = session_active_;
        if (session_active_) {
            session_active_ = false;
            paused_for_menu_ = false;
            ++session_id_;
            audio_gen = active_audio_gen_;
            active_audio_gen_ = 0;
        }
        tracks_.clear();
        current_index_ = -1;
        episodes_played_ = 0;
        cv_.notify_all();
    }
    if (audio_gen != 0) {
        Application::GetInstance().GetAudioService().CancelExternalPlayback(audio_gen);
    }
    if (was_playing) {
        RecordLogEvent("story_stop", StopReasonName(HomeTfStopReason::Error));
        ScheduleUiRefresh(false);
    }
}

HomeTfStorageState HomeTfPlayer::storage_state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return storage_state_;
}

size_t HomeTfPlayer::TrackCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return storage_state_ == HomeTfStorageState::Local ? tracks_.size() : 0;
}

bool HomeTfPlayer::IsPlaying() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_active_;
}

bool HomeTfPlayer::IsMenuPaused() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_active_ && paused_for_menu_;
}

bool HomeTfPlayer::HasPendingPlay() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_play_armed_;
}

bool HomeTfPlayer::PendingPlayTimedOut(uint64_t now_ms) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_play_armed_ && now_ms >= pending_play_armed_at_ms_ + kPendingPlayTimeoutMs;
}

HomeTfPlaybackDisplayInfo HomeTfPlayer::GetDisplayInfo() const {
    std::lock_guard<std::mutex> lock(mutex_);
    HomeTfPlaybackDisplayInfo info;
    info.active = session_active_;
    info.paused_for_menu = session_active_ && paused_for_menu_;
    info.max_episodes = kHomeTfMaxEpisodesPerSession;
    if (session_active_ && current_index_ >= 0 &&
        static_cast<size_t>(current_index_) < tracks_.size()) {
        info.episode_in_session = std::min(episodes_played_ + 1, kHomeTfMaxEpisodesPerSession);
        info.title = tracks_[current_index_].title;
    }
    return info;
}

void HomeTfPlayer::StartSessionLocked(int track_index) {
    ++session_id_;
    session_active_ = true;
    paused_for_menu_ = false;
    current_index_ = track_index;
    episodes_played_ = 0;
    stop_reason_logged_ = false;
    EnsureWorkerStartedLocked();
    cv_.notify_all();
}

bool HomeTfPlayer::CommitPendingPlay() {
    uint32_t old_audio_gen = 0;
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!pending_play_armed_) {
            return false;
        }
        const int target = pending_play_index_;
        pending_play_armed_ = false;
        pending_play_index_ = -1;
        if (storage_state_ != HomeTfStorageState::Local || unmount_barrier_active_ || target < 0 ||
            static_cast<size_t>(target) >= tracks_.size()) {
            return false;
        }
        old_audio_gen = active_audio_gen_;
        active_audio_gen_ = 0;
        StartSessionLocked(target);
        started = true;
    }
    if (old_audio_gen != 0) {
        Application::GetInstance().GetAudioService().CancelExternalPlayback(old_audio_gen);
    }
    return started;
}

void HomeTfPlayer::ClearPendingPlay() {
    std::lock_guard<std::mutex> lock(mutex_);
    pending_play_armed_ = false;
    pending_play_index_ = -1;
}

bool HomeTfPlayer::StartMenuResume() {
    uint32_t old_audio_gen = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (storage_state_ != HomeTfStorageState::Local || unmount_barrier_active_ ||
            tracks_.empty()) {
            return false;
        }
        EnsureNvsLoadedLocked();
        const int target = HomeTfResolveResumeIndex(tracks_, last_path_, last_done_);
        if (target < 0) {
            return false;
        }
        pending_play_armed_ = false;
        pending_play_index_ = -1;
        old_audio_gen = active_audio_gen_;
        active_audio_gen_ = 0;
        StartSessionLocked(target);
    }
    if (old_audio_gen != 0) {
        Application::GetInstance().GetAudioService().CancelExternalPlayback(old_audio_gen);
    }
    return true;
}

bool HomeTfPlayer::PauseForMenu() {
    uint32_t audio_gen = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!session_active_ || paused_for_menu_) {
            return false;
        }
        paused_for_menu_ = true;
        audio_gen = active_audio_gen_;
        active_audio_gen_ = 0;
        cv_.notify_all();
    }
    if (audio_gen != 0) {
        Application::GetInstance().GetAudioService().CancelExternalPlayback(audio_gen);
    }
    return true;
}

bool HomeTfPlayer::ResumeFromMenu() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!session_active_ || !paused_for_menu_ ||
            storage_state_ != HomeTfStorageState::Local || unmount_barrier_active_) {
            return false;
        }
        paused_for_menu_ = false;
        cv_.notify_all();
    }
    ScheduleUiRefresh(false);
    return true;
}

bool HomeTfPlayer::NextFromMenu() {
    uint32_t old_audio_gen = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (storage_state_ != HomeTfStorageState::Local || unmount_barrier_active_ ||
            tracks_.empty()) {
            return false;
        }
        EnsureNvsLoadedLocked();
        const auto res = HomeTfResolvePlayRequest(storage_state_, tracks_, -1, "", "next",
                                                  current_index_, last_path_, last_done_);
        if (!res.ok) {
            return false;
        }
        pending_play_armed_ = false;
        pending_play_index_ = -1;
        old_audio_gen = active_audio_gen_;
        active_audio_gen_ = 0;
        StartSessionLocked(res.index);
    }
    if (old_audio_gen != 0) {
        Application::GetInstance().GetAudioService().CancelExternalPlayback(old_audio_gen);
    }
    return true;
}

void HomeTfPlayer::Stop(HomeTfStopReason reason) {
    uint32_t audio_gen = 0;
    bool was_active = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_play_armed_ = false;
        pending_play_index_ = -1;
        was_active = session_active_;
        if (session_active_) {
            session_active_ = false;
            paused_for_menu_ = false;
            ++session_id_;
            audio_gen = active_audio_gen_;
            active_audio_gen_ = 0;
            pending_stop_reason_ = reason;
            stop_reason_logged_ = true;
            cv_.notify_all();
        }
    }
    if (audio_gen != 0) {
        Application::GetInstance().GetAudioService().CancelExternalPlayback(audio_gen);
    }
    if (was_active) {
        RecordLogEvent("story_stop", StopReasonName(reason));
    }
}

void HomeTfPlayer::RegisterMcpTools(McpServer& server) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tools_registered_) {
            return;
        }
        tools_registered_ = true;
    }

    server.AddTool(
        "self.sdcard.list_tracks",
        "查询设备TF卡本地MP3故事目录。仅当用户明确询问“有哪些故事/卡里有什么”时调用；"
        "若用户想听故事、继续听或已说出故事名，请直接调用 self.sdcard.play 播放MP3，"
        "严禁在查到目录后自己口述复述故事情节！若曾返回 usb_busy，用户拔线后会立即恢复，"
        "再次询问时必须重新调用本工具实时查询，禁止复用旧结果。",
        PropertyList({Property("query", kPropertyTypeString, std::string("")).SetMaxLength(120),
                      Property("offset", kPropertyTypeInteger, 0, 0,
                               static_cast<int>(kHomeTfMaxTracks)),
                      Property("limit", kPropertyTypeInteger, 20, 1, 50)}),
        [this](const PropertyList& props) -> ToolResult {
            const std::string query = props["query"].value<std::string>();
            const int offset = props["offset"].value<int>();
            const int limit = props["limit"].value<int>();

            HomeTfStorageState state;
            std::vector<HomeTfTrackEntry> tracks_copy;
            bool playing = false;
            int current_idx = -1;
            std::string last_path;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                EnsureNvsLoadedLocked();
                state = storage_state_;
                if (state == HomeTfStorageState::Local) {
                    tracks_copy = tracks_;
                }
                playing = session_active_;
                current_idx = session_active_ ? current_index_ : -1;
                last_path = last_path_;
            }

            cJSON* root = cJSON_CreateObject();
            if (!root) {
                return std::unexpected("Out of memory");
            }
            cJSON_AddStringToObject(root, "storage_state", StorageStateName(state));

            const auto matched = (state == HomeTfStorageState::Local)
                                     ? HomeTfFilterTrackIndices(tracks_copy, query)
                                     : std::vector<int>{};
            cJSON_AddNumberToObject(root, "total_tracks", static_cast<double>(tracks_copy.size()));
            cJSON_AddNumberToObject(root, "matched_tracks", static_cast<double>(matched.size()));
            cJSON_AddNumberToObject(root, "offset", static_cast<double>(offset));
            cJSON* returned_item = cJSON_AddNumberToObject(root, "returned", 0);
            cJSON_AddBoolToObject(root, "playing", playing);
            cJSON_AddNumberToObject(root, "current_index", static_cast<double>(current_idx));
            cJSON_AddStringToObject(root, "last_path", last_path.c_str());
            if (state == HomeTfStorageState::UsbBusy) {
                cJSON_AddStringToObject(
                    root, "message",
                    "TF卡正连接电脑作U盘使用；用户拔线或弹出后会立即恢复，"
                    "下次询问时必须重新调用本工具实时查询，切勿复用旧状态");
            } else if (state == HomeTfStorageState::Absent) {
                cJSON_AddStringToObject(root, "message", "当前未检测到可用TF卡");
            }
            cJSON* arr = cJSON_AddArrayToObject(root, "tracks");
            if (!arr) {
                cJSON_Delete(root);
                return std::unexpected("Out of memory");
            }

            // Measure base overhead to keep raw <= 5800 B and escaped <= 7400 B.
            size_t raw_bytes = 0;
            size_t escaped_bytes = 0;
            {
                CJsonStringUniquePtr base_str(cJSON_PrintUnformatted(root));
                if (base_str) {
                    const std::string_view sv(base_str.get());
                    raw_bytes = sv.size();
                    escaped_bytes = EstimateEscapedJsonBytes(sv);
                }
            }

            int returned = 0;
            const size_t start = static_cast<size_t>(std::max(0, offset));
            for (size_t i = start; i < matched.size() && returned < limit; ++i) {
                const int idx = matched[i];
                const auto& t = tracks_copy[idx];
                cJSON* item = cJSON_CreateObject();
                if (!item) {
                    break;
                }
                cJSON_AddNumberToObject(item, "index", static_cast<double>(idx));
                cJSON_AddStringToObject(item, "category", t.category.c_str());
                cJSON_AddStringToObject(item, "title", t.title.c_str());
                CJsonStringUniquePtr item_str(cJSON_PrintUnformatted(item));
                if (!item_str) {
                    cJSON_Delete(item);
                    break;
                }
                const std::string_view sv(item_str.get());
                const size_t add_raw = sv.size() + (returned > 0 ? 1 : 0);
                const size_t add_esc = EstimateEscapedJsonBytes(sv) + (returned > 0 ? 1 : 0);
                if (raw_bytes + add_raw > kMaxInnerListJsonBytes ||
                    escaped_bytes + add_esc > kMaxEscapedListJsonBytes) {
                    cJSON_Delete(item);
                    break;
                }
                if (!cJSON_AddItemToArray(arr, item)) {
                    cJSON_Delete(item);
                    break;
                }
                raw_bytes += add_raw;
                escaped_bytes += add_esc;
                ++returned;
            }
            if (returned_item) {
                cJSON_SetNumberValue(returned_item, static_cast<double>(returned));
            }
            return ReturnValue(root);
        });

    server.AddTool(
        "self.sdcard.play",
        "【最高优先级：播放TF卡本地MP3故事/绘本】当用户说“讲故事”“听故事”“讲绘本”“继续讲故事”"
        "“讲XXX的故事”（如“讲冰淇淋的故事”）、“换下一个/上一个故事”时，必须第一时间直接调用本工具"
        "播放本地MP3（无需先调 list_tracks；未指定故事名时传空 query 和 action='resume' 自动续播；"
        "有故事名时 query 只填核心关键词如'冰淇淋'），严禁自行编造口述故事或改调 search_knowledge！"
        "仅当返回 ok=false 时才向用户说明原因。调用成功后请仅用简短一句话回应，说完即自动开播。",
        PropertyList({Property("query", kPropertyTypeString, std::string("")).SetMaxLength(120),
                      Property("index", kPropertyTypeInteger, -1),
                      Property("action", kPropertyTypeString, std::string("play")).SetMaxLength(16)}),
        [this](const PropertyList& props) -> ToolResult {
            const std::string query = props["query"].value<std::string>();
            const int explicit_index = props["index"].value<int>();
            const std::string action = props["action"].value<std::string>();

            HomeTfPlayResolution res;
            HomeTfTrackEntry chosen;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                EnsureNvsLoadedLocked();
                res = HomeTfResolvePlayRequest(storage_state_, tracks_, explicit_index, query,
                                               action, current_index_, last_path_, last_done_);
                if (res.ok) {
                    chosen = tracks_[res.index];
                    pending_play_armed_ = true;
                    pending_play_index_ = res.index;
                    pending_play_armed_at_ms_ = PlayerNowMs();
                }
            }

            cJSON* root = cJSON_CreateObject();
            if (!root) {
                return std::unexpected("Out of memory");
            }
            cJSON_AddBoolToObject(root, "ok", res.ok);
            if (!res.ok) {
                cJSON_AddStringToObject(root, "reason", res.reason);
                const char* msg = "无法播放本地故事";
                if (std::strcmp(res.reason, "usb_busy") == 0) {
                    msg =
                        "TF卡正连接电脑作U盘使用，请先弹出或拔掉数据线；拔线后下次请求必须重新调用本工具，切勿缓存此状态";
                } else if (std::strcmp(res.reason, "no_tracks") == 0) {
                    msg = "未在TF卡中找到可播放的MP3故事";
                } else if (std::strcmp(res.reason, "not_found") == 0) {
                    msg = "没有在TF卡里找到匹配的故事，可调用 self.sdcard.list_tracks 查看现有故事目录";
                } else if (std::strcmp(res.reason, "invalid_index") == 0) {
                    msg = "故事编号超出当前曲库范围";
                }
                cJSON_AddStringToObject(root, "message", msg);
                return ReturnValue(root);
            }

            cJSON_AddStringToObject(root, "status", "queued");
            cJSON_AddNumberToObject(root, "index", static_cast<double>(res.index));
            cJSON_AddStringToObject(root, "category", chosen.category.c_str());
            cJSON_AddStringToObject(root, "title", chosen.title.c_str());
            cJSON_AddStringToObject(root, "message", "已选好故事，说完后立即播放");
            return ReturnValue(root);
        });

    server.AddTool(
        "self.sdcard.stop",
        "Stop current local TF card story playback or cancel a queued story request.",
        PropertyList(),
        [this](const PropertyList&) -> ToolResult {
            const bool was_playing = IsPlaying();
            const bool had_work = was_playing || HasPendingPlay();
            Stop(HomeTfStopReason::Mcp);
            if (was_playing) {
                ScheduleUiRefresh(false);
            }
            cJSON* root = cJSON_CreateObject();
            if (!root) {
                return std::unexpected("Out of memory");
            }
            cJSON_AddBoolToObject(root, "ok", true);
            cJSON_AddBoolToObject(root, "stopped", had_work);
            return ReturnValue(root);
        });
}

void HomeTfPlayer::TaskEntry(void* arg) {
    static_cast<HomeTfPlayer*>(arg)->WorkerLoop();
    vTaskDelete(nullptr);
}

void HomeTfPlayer::WorkerLoop() {
    for (;;) {
        bool do_scan = false;
        bool do_play = false;
        std::string mount_point;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            worker_vfs_idle_ = true;
            cv_.notify_all();
            cv_.wait(lock, [this]() {
                if (unmount_barrier_active_) {
                    return false;
                }
                return scan_requested_ || session_active_;
            });
            if (unmount_barrier_active_) {
                continue;
            }
            worker_vfs_idle_ = false;
            if (scan_requested_) {
                scan_requested_ = false;
                do_scan = true;
                mount_point = mount_point_;
            } else if (session_active_) {
                do_play = true;
            }
        }

        if (do_scan) {
            ScanDirectoryTree(mount_point);
        } else if (do_play) {
            RunPlaybackSession();
        }
    }
}

void HomeTfPlayer::ScanDirectoryRecursive(const std::string& base_path, const std::string& rel_dir,
                                          size_t depth, std::vector<HomeTfTrackEntry>& out) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (unmount_barrier_active_) {
            return;
        }
    }
    const std::string full_dir = rel_dir.empty() ? base_path : (base_path + "/" + rel_dir);
    DIR* dir = opendir(full_dir.c_str());
    if (!dir) {
        return;
    }

    struct dirent* ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (unmount_barrier_active_) {
                closedir(dir);
                return;
            }
        }
        const std::string_view name(ent->d_name);
        if (HomeTfShouldSkipEntry(name)) {
            continue;
        }

        const std::string rel_path = rel_dir.empty() ? std::string(name) : (rel_dir + "/" + std::string(name));
        const std::string full_path = base_path + "/" + rel_path;

        bool is_dir = (ent->d_type == DT_DIR);
        bool is_reg = (ent->d_type == DT_REG);
        if (!is_dir && !is_reg) {
            struct stat st = {};
            if (stat(full_path.c_str(), &st) == 0) {
                is_dir = S_ISDIR(st.st_mode);
                is_reg = S_ISREG(st.st_mode);
            }
        }

        if (is_dir) {
            if (depth < kHomeTfMaxSubdirDepth) {
                ScanDirectoryRecursive(base_path, rel_path, depth + 1, out);
            }
        } else if (is_reg && HomeTfIsMp3Filename(name)) {
            HomeTfTrackEntry entry;
            if (HomeTfNormalizeTrack(rel_path, entry)) {
                out.push_back(std::move(entry));
                if (out.size() >= kHomeTfMaxTracks * 2) {
                    HomeTfSortAndCapTracks(out, kHomeTfMaxTracks);
                }
            }
        }
    }
    closedir(dir);
}

void HomeTfPlayer::ScanDirectoryTree(const std::string& mount_point) {
    std::vector<HomeTfTrackEntry> scanned;
    ScanDirectoryRecursive(mount_point, "", 0, scanned);
    HomeTfSortAndCapTracks(scanned, kHomeTfMaxTracks);

    bool committed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!unmount_barrier_active_ && storage_state_ == HomeTfStorageState::Local) {
            tracks_ = std::move(scanned);
            EnsureNvsLoadedLocked();
            committed = true;
        }
    }
    if (committed) {
        const size_t count = TrackCount();
        ESP_LOGI(kTag, "Indexed %u MP3 story tracks on %s", static_cast<unsigned>(count),
                 mount_point.c_str());
        RecordLogEvent("story_scan", "count=" + std::to_string(count));
    }
}

bool HomeTfPlayer::ShouldAbortTrack(uint32_t session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return unmount_barrier_active_ || !session_active_ || session_id_ != session_id;
}

bool HomeTfPlayer::WaitIfPaused(uint32_t session_id) {
    std::unique_lock<std::mutex> lock(mutex_);
    while (session_active_ && session_id_ == session_id && paused_for_menu_ &&
           !unmount_barrier_active_) {
        cv_.wait_for(lock, std::chrono::milliseconds(50));
    }
    return !unmount_barrier_active_ && session_active_ && session_id_ == session_id;
}

bool HomeTfPlayer::NeedsAudioResume(uint32_t session_id, uint32_t audio_gen) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !unmount_barrier_active_ && session_active_ && session_id_ == session_id &&
           (paused_for_menu_ || active_audio_gen_ != audio_gen);
}

bool HomeTfPlayer::ResumeAudioAfterPause(uint32_t session_id, uint32_t& audio_gen) {
    auto& audio = Application::GetInstance().GetAudioService();
    while (true) {
        if (!WaitIfPaused(session_id)) {
            return false;
        }
        const uint32_t new_gen = audio.BeginExternalPlayback();
        if (new_gen == 0) {
            return false;
        }
        bool aborted = false;
        bool paused_again = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (unmount_barrier_active_ || !session_active_ || session_id_ != session_id) {
                aborted = true;
            } else if (paused_for_menu_) {
                paused_again = true;
            } else {
                active_audio_gen_ = new_gen;
                audio_gen = new_gen;
            }
        }
        if (aborted) {
            audio.CancelExternalPlayback(new_gen);
            return false;
        }
        if (paused_again) {
            audio.CancelExternalPlayback(new_gen);
            continue;
        }
        return true;
    }
}

void HomeTfPlayer::RunPlaybackSession() {
    uint32_t session_id = 0;
    uint64_t session_elapsed_ms = 0;
    size_t consecutive_corrupt = 0;
    bool need_register = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        session_id = session_id_;
        need_register = !mp3_registered_;
    }
    if (need_register) {
        if (esp_mp3_dec_register() == ESP_AUDIO_ERR_OK) {
            std::lock_guard<std::mutex> lock(mutex_);
            mp3_registered_ = true;
        } else {
            ESP_LOGE(kTag, "Failed to register MP3 decoder");
            Stop(HomeTfStopReason::Error);
            ScheduleUiRefresh(true);
            return;
        }
    }

    while (!ShouldAbortTrack(session_id)) {
        HomeTfTrackEntry track;
        int track_index = -1;
        size_t total_tracks = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (unmount_barrier_active_ || !session_active_ || session_id_ != session_id ||
                tracks_.empty() || current_index_ < 0 ||
                static_cast<size_t>(current_index_) >= tracks_.size()) {
                break;
            }
            track_index = current_index_;
            track = tracks_[track_index];
            total_tracks = tracks_.size();
        }

        auto& audio = Application::GetInstance().GetAudioService();
        uint32_t audio_gen = audio.BeginExternalPlayback();
        if (audio_gen == 0) {
            ESP_LOGW(kTag, "AudioService rejected external playback start");
            Stop(HomeTfStopReason::Error);
            ScheduleUiRefresh(false);
            return;
        }
        bool aborted_before_install = false;
        bool paused_before_install = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (unmount_barrier_active_ || !session_active_ || session_id_ != session_id) {
                aborted_before_install = true;
            } else if (paused_for_menu_) {
                paused_before_install = true;
            } else {
                active_audio_gen_ = audio_gen;
            }
        }
        if (aborted_before_install) {
            audio.CancelExternalPlayback(audio_gen);
            return;
        }
        if (paused_before_install) {
            audio.CancelExternalPlayback(audio_gen);
            audio_gen = 0;
            if (!ResumeAudioAfterPause(session_id, audio_gen)) {
                return;
            }
        }

        PersistTrackStart(track.relative_path);
        RecordLogEvent("story_start",
                       std::to_string(track_index) + ":" + TruncateUtf8Prefix(track.title, 64));
        ScheduleUiRefresh(false);

        const TrackOutcome outcome = PlaySingleTrack(track, session_id, audio_gen, session_elapsed_ms);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (active_audio_gen_ == audio_gen) {
                active_audio_gen_ = 0;
            }
        }

        if (outcome == TrackOutcome::Interrupted) {
            if (audio_gen != 0) {
                audio.CancelExternalPlayback(audio_gen);
            }
            bool unexpected_stop = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!unmount_barrier_active_ && session_active_ && session_id_ == session_id) {
                    session_active_ = false;
                    paused_for_menu_ = false;
                    stop_reason_logged_ = true;
                    unexpected_stop = true;
                }
            }
            if (unexpected_stop) {
                RecordLogEvent("story_stop", StopReasonName(HomeTfStopReason::Error));
                ScheduleUiRefresh(false);
            }
            return;
        }

        if (outcome == TrackOutcome::TrackTimeout) {
            if (audio_gen != 0) {
                audio.CancelExternalPlayback(audio_gen);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (session_id_ == session_id) {
                    session_active_ = false;
                    paused_for_menu_ = false;
                    stop_reason_logged_ = true;
                }
            }
            RecordLogEvent("story_stop", StopReasonName(HomeTfStopReason::TrackTimeout));
            ScheduleUiRefresh(false);
            return;
        }

        if (outcome == TrackOutcome::CorruptOrUnreadable) {
            if (audio_gen != 0) {
                audio.CancelExternalPlayback(audio_gen);
            }
            ++consecutive_corrupt;
            ESP_LOGW(kTag, "Skipping unreadable/corrupt MP3: %s (%u/%u)",
                     track.relative_path.c_str(), static_cast<unsigned>(consecutive_corrupt),
                     static_cast<unsigned>(total_tracks));
            if (consecutive_corrupt >= total_tracks) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (session_id_ == session_id) {
                        session_active_ = false;
                        paused_for_menu_ = false;
                        stop_reason_logged_ = true;
                    }
                }
                RecordLogEvent("story_stop", StopReasonName(HomeTfStopReason::Error));
                ScheduleUiRefresh(true);
                return;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            if (session_id_ == session_id && !tracks_.empty()) {
                current_index_ = (current_index_ + 1) % static_cast<int>(tracks_.size());
            }
            continue;
        }

        // Normal EOF: let the final ~120ms queued PCM frames finish naturally before
        // advancing to the next episode or closing the session.
        for (int i = 0; i < 15 && !audio.IsPlaybackIdle() && !ShouldAbortTrack(session_id); ++i) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (!WaitIfPaused(session_id)) {
            if (audio_gen != 0) {
                audio.CancelExternalPlayback(audio_gen);
            }
            return;
        }
        consecutive_corrupt = 0;
        PersistTrackFinished(track.relative_path);

        bool cap_reached = false;
        bool aborted_at_eof = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (session_id_ != session_id || !session_active_ || unmount_barrier_active_) {
                aborted_at_eof = true;
            } else {
                ++episodes_played_;
                cap_reached = HomeTfShouldStopAtEpisodeEnd(episodes_played_, session_elapsed_ms);
                if (cap_reached) {
                    session_active_ = false;
                    paused_for_menu_ = false;
                    stop_reason_logged_ = true;
                } else if (!tracks_.empty()) {
                    current_index_ = (current_index_ + 1) % static_cast<int>(tracks_.size());
                }
            }
        }
        if (aborted_at_eof) {
            if (audio_gen != 0) {
                audio.CancelExternalPlayback(audio_gen);
            }
            return;
        }
        if (cap_reached) {
            if (audio_gen != 0) {
                audio.CancelExternalPlayback(audio_gen);
            }
            RecordLogEvent("story_stop", StopReasonName(HomeTfStopReason::EofCap));
            ScheduleUiRefresh(false);
            return;
        }
    }
}

HomeTfPlayer::TrackOutcome HomeTfPlayer::PlaySingleTrack(const HomeTfTrackEntry& track,
                                                         uint32_t session_id, uint32_t& audio_gen,
                                                         uint64_t& session_elapsed_ms) {
    std::string full_path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        full_path = mount_point_ + "/" + track.relative_path;
    }

    FILE* fp = std::fopen(full_path.c_str(), "rb");
    if (!fp) {
        ESP_LOGW(kTag, "Failed to open %s", full_path.c_str());
        return TrackOutcome::CorruptOrUnreadable;
    }

    // Determine file size and fast-skip leading ID3v2 tag (including embedded cover art).
    long file_size = -1;
    if (std::fseek(fp, 0, SEEK_END) == 0) {
        file_size = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
    }
    uint8_t hdr[10] = {};
    if (std::fread(hdr, 1, sizeof(hdr), fp) == sizeof(hdr)) {
        const size_t skip = HomeTfParseId3v2SkipBytes(hdr);
        if (skip > 0) {
            if (file_size > 0 && static_cast<long>(skip) >= file_size) {
                std::fclose(fp);
                return TrackOutcome::CorruptOrUnreadable;
            }
            if (std::fseek(fp, static_cast<long>(skip), SEEK_SET) != 0) {
                std::fclose(fp);
                return TrackOutcome::CorruptOrUnreadable;
            }
        } else {
            std::fseek(fp, 0, SEEK_SET);
        }
    } else {
        std::fclose(fp);
        return TrackOutcome::CorruptOrUnreadable;
    }

    esp_audio_simple_dec_cfg_t dec_cfg = {};
    dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    dec_cfg.use_frame_dec = false;
    esp_audio_simple_dec_handle_t decoder = nullptr;
    if (esp_audio_simple_dec_open(&dec_cfg, &decoder) != ESP_AUDIO_ERR_OK || !decoder) {
        std::fclose(fp);
        return TrackOutcome::CorruptOrUnreadable;
    }

    auto* codec = Board::GetInstance().GetAudioCodec();
    const uint32_t out_rate =
        (codec != nullptr && codec->output_sample_rate() > 0)
            ? static_cast<uint32_t>(codec->output_sample_rate())
            : 24000u;
    const size_t frame_samples = std::max<size_t>(1, (out_rate * kPcmFrameDurationMs) / 1000u);

    std::vector<uint8_t> read_buf(kReadChunkBytes);
    std::vector<uint8_t> decode_buf(kInitialDecodeOutBytes);
    std::vector<int16_t> mono_buf;
    std::vector<int16_t> resample_buf;
    std::vector<int16_t> pending_pcm;
    pending_pcm.reserve(frame_samples * 2);

    esp_ae_rate_cvt_handle_t resampler = nullptr;
    uint32_t resampler_src_rate = 0;
    uint64_t track_elapsed_ms = 0;
    bool produced_pcm = false;
    bool sent_eos = false;
    int consecutive_errors = 0;
    TrackOutcome outcome = TrackOutcome::Eof;

    auto cleanup = [&]() {
        if (resampler != nullptr) {
            esp_ae_rate_cvt_close(resampler);
            resampler = nullptr;
        }
        if (decoder != nullptr) {
            esp_audio_simple_dec_close(decoder);
            decoder = nullptr;
        }
        if (fp != nullptr) {
            std::fclose(fp);
            fp = nullptr;
        }
    };

    auto& audio = Application::GetInstance().GetAudioService();

    auto flush_pcm_chunk = [&](const int16_t* samples, size_t count, bool flush_tail) -> bool {
        if (samples != nullptr && count > 0) {
            pending_pcm.insert(pending_pcm.end(), samples, samples + count);
        }
        while (pending_pcm.size() >= frame_samples || (flush_tail && !pending_pcm.empty())) {
            if (ShouldAbortTrack(session_id)) {
                outcome = TrackOutcome::Interrupted;
                return false;
            }
            if (NeedsAudioResume(session_id, audio_gen)) {
                if (!ResumeAudioAfterPause(session_id, audio_gen)) {
                    outcome = TrackOutcome::Interrupted;
                    return false;
                }
            }

            const size_t take = std::min(frame_samples, pending_pcm.size());
            std::vector<int16_t> out_frame(pending_pcm.begin(), pending_pcm.begin() + take);
            pending_pcm.erase(pending_pcm.begin(), pending_pcm.begin() + take);

            while (!audio.PushExternalPlaybackPcm(audio_gen, std::move(out_frame), 100)) {
                if (ShouldAbortTrack(session_id)) {
                    outcome = TrackOutcome::Interrupted;
                    return false;
                }
                if (NeedsAudioResume(session_id, audio_gen)) {
                    if (!ResumeAudioAfterPause(session_id, audio_gen)) {
                        outcome = TrackOutcome::Interrupted;
                        return false;
                    }
                    if (!out_frame.empty()) {
                        continue;
                    }
                    break;
                }
                if (!audio.IsExternalPlaybackActive()) {
                    outcome = TrackOutcome::Interrupted;
                    return false;
                }
                if (out_frame.empty()) {
                    break;
                }
            }

            const uint64_t delta_ms = (static_cast<uint64_t>(take) * 1000ULL) / out_rate;
            track_elapsed_ms += delta_ms;
            session_elapsed_ms += delta_ms;
            if (HomeTfExceedsSingleTrackCeiling(track_elapsed_ms)) {
                outcome = TrackOutcome::TrackTimeout;
                return false;
            }
        }
        return true;
    };

    while (true) {
        if (ShouldAbortTrack(session_id)) {
            outcome = TrackOutcome::Interrupted;
            break;
        }
        if (NeedsAudioResume(session_id, audio_gen)) {
            if (!ResumeAudioAfterPause(session_id, audio_gen)) {
                outcome = TrackOutcome::Interrupted;
                break;
            }
        }

        const size_t bytes_read = std::fread(read_buf.data(), 1, read_buf.size(), fp);
        bool eos_flush_pass = false;
        if (bytes_read == 0) {
            if (std::ferror(fp)) {
                outcome = produced_pcm ? TrackOutcome::Eof : TrackOutcome::CorruptOrUnreadable;
                break;
            }
            if (sent_eos) {
                break;
            }
            eos_flush_pass = true;
            sent_eos = true;
        }

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = read_buf.data();
        raw.len = static_cast<uint32_t>(bytes_read);
        raw.eos = eos_flush_pass || (bytes_read < read_buf.size());
        if (raw.eos) {
            sent_eos = true;
        }

        bool eos_flushed = false;
        while (raw.len > 0 || (eos_flush_pass && !eos_flushed)) {
            if (ShouldAbortTrack(session_id)) {
                outcome = TrackOutcome::Interrupted;
                break;
            }
            esp_audio_simple_dec_out_t out_frame = {};
            out_frame.buffer = decode_buf.data();
            out_frame.len = static_cast<uint32_t>(decode_buf.size());

            raw.consumed = 0;
            const esp_audio_err_t ret = esp_audio_simple_dec_process(decoder, &raw, &out_frame);
            if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH && out_frame.needed_size > decode_buf.size() &&
                out_frame.needed_size <= kMaxDecodeOutBytes) {
                decode_buf.resize(out_frame.needed_size);
                continue;
            }
            if (eos_flush_pass) {
                eos_flushed = true;
            }
            if (ret != ESP_AUDIO_ERR_OK) {
                ++consecutive_errors;
                if (consecutive_errors >= kMaxConsecutiveDecodeErrors && !produced_pcm) {
                    outcome = TrackOutcome::CorruptOrUnreadable;
                    break;
                }
                if (raw.consumed == 0 || raw.len == 0) {
                    break;
                }
                const uint32_t step = std::min(raw.consumed, raw.len);
                raw.buffer += step;
                raw.len -= step;
                continue;
            }

            if (out_frame.decoded_size > 0) {
                consecutive_errors = 0;
                esp_audio_simple_dec_info_t info = {};
                if (esp_audio_simple_dec_get_info(decoder, &info) == ESP_AUDIO_ERR_OK &&
                    info.sample_rate > 0 && (info.channel == 1 || info.channel == 2)) {
                    const size_t total_samples = out_frame.decoded_size / sizeof(int16_t);
                    const int16_t* pcm_src = reinterpret_cast<const int16_t*>(out_frame.buffer);
                    const int16_t* mono_ptr = pcm_src;
                    size_t mono_count = total_samples;

                    if (info.channel == 2) {
                        mono_count = total_samples / 2;
                        mono_buf.resize(mono_count);
                        HomeTfDownmixStereoToMono(pcm_src, mono_count, mono_buf.data());
                        mono_ptr = mono_buf.data();
                    }

                    const int16_t* final_ptr = mono_ptr;
                    size_t final_count = mono_count;
                    if (info.sample_rate != out_rate) {
                        if (resampler == nullptr || resampler_src_rate != info.sample_rate) {
                            if (resampler != nullptr) {
                                esp_ae_rate_cvt_close(resampler);
                                resampler = nullptr;
                            }
                            esp_ae_rate_cvt_cfg_t cfg = {};
                            cfg.src_rate = info.sample_rate;
                            cfg.dest_rate = out_rate;
                            cfg.channel = 1;
                            cfg.bits_per_sample = 16;
                            cfg.complexity = 2;
                            cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_MEMORY;
                            if (esp_ae_rate_cvt_open(&cfg, &resampler) != ESP_AE_ERR_OK) {
                                resampler = nullptr;
                                outcome = TrackOutcome::CorruptOrUnreadable;
                                break;
                            }
                            resampler_src_rate = info.sample_rate;
                        }
                        uint32_t max_out = 0;
                        if (esp_ae_rate_cvt_get_max_out_sample_num(
                                resampler, static_cast<uint32_t>(mono_count), &max_out) ==
                                ESP_AE_ERR_OK &&
                            max_out > 0) {
                            resample_buf.resize(max_out);
                            uint32_t actual_out = max_out;
                            if (esp_ae_rate_cvt_process(
                                    resampler,
                                    reinterpret_cast<esp_ae_sample_t>(
                                        const_cast<int16_t*>(mono_ptr)),
                                    static_cast<uint32_t>(mono_count),
                                    reinterpret_cast<esp_ae_sample_t>(resample_buf.data()),
                                    &actual_out) == ESP_AE_ERR_OK) {
                                final_ptr = resample_buf.data();
                                final_count = actual_out;
                            } else {
                                final_count = 0;
                            }
                        } else {
                            final_count = 0;
                        }
                    }

                    if (final_count > 0) {
                        produced_pcm = true;
                        if (!flush_pcm_chunk(final_ptr, final_count, false)) {
                            break;
                        }
                    }
                }
            }

            if (raw.consumed == 0) {
                if (out_frame.decoded_size == 0 || eos_flush_pass) {
                    break;
                }
            } else {
                const uint32_t step = std::min(raw.consumed, raw.len);
                raw.buffer += step;
                raw.len -= step;
            }
        }

        if (outcome != TrackOutcome::Eof) {
            break;
        }
        if (raw.eos) {
            break;
        }
    }

    if (outcome == TrackOutcome::Eof) {
        if (!produced_pcm) {
            outcome = TrackOutcome::CorruptOrUnreadable;
        } else {
            flush_pcm_chunk(nullptr, 0, true);
        }
    }

    cleanup();
    return outcome;
}

#endif  // CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
