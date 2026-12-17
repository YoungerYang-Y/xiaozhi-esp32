#ifndef HOME_TF_PLAYER_H_
#define HOME_TF_PLAYER_H_

#include "sdkconfig.h"

#if defined(CONFIG_WAVESHARE_1_85C_HOME_USB_MSC) && CONFIG_WAVESHARE_1_85C_HOME_USB_MSC

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "home_tf_story_catalog.h"

class McpServer;

enum class HomeTfStopReason : uint8_t {
    EofCap = 0,
    TrackTimeout = 1,
    Boot = 2,
    Wake = 3,
    Mcp = 4,
    Menu = 5,
    Usb = 6,
    Alert = 7,
    Upgrade = 8,
    Error = 9,
};

struct HomeTfPlaybackDisplayInfo {
    bool active = false;
    bool paused_for_menu = false;
    int episode_in_session = 0;  // 1..3 when active
    int max_episodes = kHomeTfMaxEpisodesPerSession;
    std::string title;
};

class HomeTfPlayer {
public:
    static constexpr uint64_t kPendingPlayTimeoutMs = 5000;

    static HomeTfPlayer& GetInstance();

    void RegisterMcpTools(McpServer& server);

    // Storage lifecycle events (thread-safe, idempotent).
    void OnStorageMountedLocal(const char* mount_point);
    void OnBeforeStorageUnmount();
    void OnStorageUsbExposed();
    void OnStorageAbsent();

    // Thread-safe status queries.
    HomeTfStorageState storage_state() const;
    size_t TrackCount() const;
    bool IsPlaying() const;
    bool IsMenuPaused() const;
    bool HasPendingPlay() const;
    bool PendingPlayTimedOut(uint64_t now_ms) const;
    HomeTfPlaybackDisplayInfo GetDisplayInfo() const;

    // Main-task playback controls.
    bool CommitPendingPlay();
    void ClearPendingPlay();
    bool StartMenuResume();
    bool PauseForMenu();
    bool ResumeFromMenu();
    bool NextFromMenu();
    void Stop(HomeTfStopReason reason);

    static const char* StopReasonName(HomeTfStopReason reason);
    static const char* StorageStateName(HomeTfStorageState state);

private:
    enum class TrackOutcome : uint8_t {
        Eof = 0,
        Interrupted = 1,
        TrackTimeout = 2,
        CorruptOrUnreadable = 3,
    };

    HomeTfPlayer() = default;
    ~HomeTfPlayer() = default;
    HomeTfPlayer(const HomeTfPlayer&) = delete;
    HomeTfPlayer& operator=(const HomeTfPlayer&) = delete;

    static void TaskEntry(void* arg);
    void WorkerLoop();
    void EnsureWorkerStartedLocked();
    void EnsureNvsLoadedLocked();
    void PersistTrackStart(const std::string& relative_path);
    void PersistTrackFinished(const std::string& relative_path);
    void ScanDirectoryTree(const std::string& mount_point);
    void ScanDirectoryRecursive(const std::string& base_path, const std::string& rel_dir,
                                size_t depth, std::vector<HomeTfTrackEntry>& out);
    void RunPlaybackSession();
    TrackOutcome PlaySingleTrack(const HomeTfTrackEntry& track, uint32_t session_id,
                                 uint32_t& audio_gen, uint64_t& session_elapsed_ms);
    bool WaitIfPaused(uint32_t session_id);
    bool NeedsAudioResume(uint32_t session_id, uint32_t audio_gen) const;
    bool ResumeAudioAfterPause(uint32_t session_id, uint32_t& audio_gen);
    bool ShouldAbortTrack(uint32_t session_id) const;
    void StartSessionLocked(int track_index);
    void ScheduleUiRefresh(bool notify_unplayable);
    void RecordLogEvent(const char* event, const std::string& detail);

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    TaskHandle_t task_ = nullptr;
    bool tools_registered_ = false;
    bool nvs_loaded_ = false;
    bool mp3_registered_ = false;

    HomeTfStorageState storage_state_ = HomeTfStorageState::Absent;
    std::string mount_point_ = "/sdcard";
    std::vector<HomeTfTrackEntry> tracks_;
    bool scan_requested_ = false;
    bool unmount_barrier_active_ = false;
    bool worker_vfs_idle_ = true;

    // NVS mirror ("home_story": last_path, last_done).
    std::string last_path_;
    bool last_done_ = false;

    // Pending MCP play request waiting for confirmation TTS to drain.
    bool pending_play_armed_ = false;
    int pending_play_index_ = -1;
    uint64_t pending_play_armed_at_ms_ = 0;

    // Active playback session state.
    bool session_active_ = false;
    bool paused_for_menu_ = false;
    int current_index_ = -1;
    int episodes_played_ = 0;
    uint32_t session_id_ = 0;
    uint32_t active_audio_gen_ = 0;
    HomeTfStopReason pending_stop_reason_ = HomeTfStopReason::Boot;
    bool stop_reason_logged_ = true;
};

#endif  // CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
#endif  // HOME_TF_PLAYER_H_
