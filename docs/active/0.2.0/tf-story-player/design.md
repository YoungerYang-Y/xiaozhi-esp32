# TF 卡本地故事播放器技术设计（Design）

- **目标版本**：`0.2.0`
- **对应规格**：[spec.md](file:///mnt/e/Codes/xiaozhi/xiaozhi-esp32/docs/active/0.2.0/tf-story-player/spec.md)
- **适用硬件与构建变体**：微雪 `ESP32-S3-Touch-LCD-1.85C` Rev2.0 HOME（`esp32-s3-touch-lcd-1.85c-home-logs` 与 `esp32-s3-touch-lcd-1.85c-home`，中文，3.7V / 1000mAh 电池，`CONFIG_WAVESHARE_1_85C_HOME_USB_MSC=y`）

---

## Context

第一阶段已在微雪 1.85C Rev2.0 HOME 固件中完成 1 线 SDMMC TF 卡本地挂载（`/sdcard`，支持 UTF-8 / CP936 长文件名 `CONFIG_FATFS_MAX_LFN=255`）及 TinyUSB `MSC + CDC` 自动切换 U 盘能力，用户已实机拷入多级中文目录的绘本 MP3（单集 14.4~19.5 MB）。

但现有音频服务 `AudioService::TryPlayLocalSound` 仅面向 64 KiB / 10 秒以内的内存 Ogg-Opus 短提示音，缺乏流式读取 `/sdcard` 大体积 MP3 的解码与播放管线、在线自然语音点播入口、免刷语音资源包的圆屏快捷菜单入口、插电脑 U 盘及下载模式卸载前的同步关句柄保护，以及与低电临界提醒之间的抢占仲裁。需要在保持核心模块不依赖具体板卡实现、不改动 3.8 MB `assets` 语音资源分区、不阻塞实时音频编解码任务的前提下补齐上述完整链路。

---

## Goal

在微雪 1.85C Rev2.0 HOME 固件中落地本地 TF 卡 MP3 流式故事播放器，满足以下可衡量目标：
1. 支持递归扫描 `/sdcard` 4 层内最多 500 首 `.mp3`（相对路径 `<= 240` 字节），扫描与播放全程对 `/sdcard` 执行 `0` 次写入。
2. 流式读取、ID3v2 跳过、MP3 解码、双声道混单声道与 24 kHz 重采样的新增工作缓冲区总计 `< 32 KiB`，支持单集 14~20 MB 及以上音频连续稳定播放超过 15 秒至整集结束而不被省电定时器关断功放。
3. 在线通过 3 个 MCP 工具（`self.sdcard.list_tracks` / `self.sdcard.play` / `self.sdcard.stop`，完整 MCP 封装响应 `<= 8000` 字节）实现模糊/下标/步进点播并在确认语排空后（或 5 秒无确认语兜底）关闭在线通道回待机开播；在线/离线均支持长按 BOOT 圆屏菜单（最多 6 行适配 `360x360` 圆形可视区）一键续播/暂停/切集/停播。
4. 外部播放队列缓存 `<= 120 ms`（2 帧 × 60 ms），单击 BOOT 与语音唤醒词 `"你好小妹妹"` 打断停播响应 `<= 200 ms`；集末满足 `3` 集或累计 `30` 分钟温和封顶（暂停不计时），单文件 `45` 分钟硬上限；USB 卸载与下载模式切换前同步释放全部 `DIR*` 与 `FILE*` 句柄；低电临界提醒可立即抢占停播；每集 NVS `"home_story"` 写入 `<= 2` 次。

---

## Non-Goal

1. **不修改或重新烧录 3.8 MB `assets` 语音资源分区**：本轮不改动 `mn7_cn + fst` 离线语音词表，不新增离线 MultiNet 口令。
2. **不构建独立图形化儿童故事首页**：不新增独立的分类大图标主页、内嵌封面图渲染或可拖动进度条界面。
3. **不向 TF 卡写入任何文件**：不在 `/sdcard` 创建隐藏索引、日志或进度文件，不提供设备端录音写卡能力。
4. **首版仅支持 `.mp3` 与集级跨重启记忆**：暂不纳入 `.m4a` / `.flac` 容器解析，不跨重启持久化毫秒级文件字节偏移。

---

## Architecture

### 模块职责与分层边界

遵守 `AGENTS.md` “核心代码不依赖具体板卡类或板卡 `config.h`”的规则，采用单向事件通知解耦，同时对跨宏调用点使用双 Kconfig 守卫（`CONFIG_WAVESHARE_1_85C_HOME_USB_MSC && CONFIG_WAVESHARE_1_85C_HOME_OFFLINE`、`CONFIG_WAVESHARE_1_85C_HOME_USB_MSC && CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS`），确保单开 `USB_MSC` 而不开离线/提醒宏时亦可干净编译：

1. **`HomeTfStoryCatalog`（`main/home_tf_story_catalog.h`，纯 C++17 头文件，主机单测友好）**
   - 封装与硬件无关的核心纯逻辑：目录过滤/深度与上限规则、UTF-8 路径排序、展示名提取、大小写不敏感子串/分词匹配打分、`ResolveResumeIndex` 与 `ResolvePlayRequest` 确定性选曲、MP3 开头 `ID3v2` 跳过字节计算（synchsafe 28-bit + footer）、立体声转单声道混音、以及集末封顶判断（3 集 / 30 分钟 / 45 分钟单集硬上限）。
2. **`HomeTfUsbStorage`（`main/boards/waveshare/esp32-s3-touch-lcd-1.85c/home_tf_usb_storage.*`，板卡层）**
   - 保持对 SDMMC 与 TinyUSB MSC 的独占控制。
   - **已核实的 `esp_tinyusb`（`managed_components/espressif__esp_tinyusb/tinyusb_msc.c`）真实行为**：
     - `tinyusb_msc_new_storage_sdmmc()` 以 `mount_point = TINYUSB_MSC_STORAGE_MOUNT_APP` 调用时，内部已同步执行 `msc_storage_mount()`：若为有效 FAT32 卡，返回 `ESP_OK` 前已同步触发 `TINYUSB_MSC_EVENT_MOUNT_COMPLETE(MOUNT_APP)`；若为非 FAT32 卡（`do_not_format=true`），内部触发 `TINYUSB_MSC_EVENT_FORMAT_REQUIRED` 并卸载 VFS，但函数仍返回 `ESP_OK`。因此**不能**在 `Run()` 看到 `ESP_OK` 后再次无条件调用 `OnStorageMountedLocal()`，而应以 `TINYUSB_MSC_EVENT_MOUNT_COMPLETE(MOUNT_APP)` 作为本地挂载就绪的**唯一**事件源，`FORMAT_REQUIRED` / `MOUNT_FAILED` / 卡初始化失败一律调用 `OnStorageAbsent()`。
     - 当电脑接入准备卸载 `/sdcard` 切往 USB 时，`msc_storage_unmount()` 在执行 `storage->medium->unmount()` 与 `esp_vfs_fat_unregister_path()` **之前**同步触发 `TINYUSB_MSC_EVENT_MOUNT_START`，且此时 `event->mount_point` 仍为旧值 **`TINYUSB_MSC_STORAGE_MOUNT_APP`**（尚未切换为 `MOUNT_USB`）。
     - `EnterRomDownloadBoot()` 在调用 `tinyusb_msc_delete_storage(storage_hdl_)` 前，亦必须先调用 `HomeTfPlayer::GetInstance().OnBeforeStorageUnmount()` 释放全部读句柄。
3. **`AudioService` 外部流式 PCM 入口（`main/audio/audio_service.*`，公共音频层）**
   - 新增有界外部 PCM 投递与世代号取消接口（`BeginExternalPlayback` / `PushExternalPlaybackPcm` / `CancelExternalPlayback` / `IsExternalPlaybackActive`），复用 `audio_playback_queue_`（容量 `MAX_PLAYBACK_TASKS_IN_QUEUE = 2`，约 120 ms 背压）与 `AudioOutputTask`。
   - 外部 PCM 任务不设 `source_channel_token` / `log_interaction_id` / `local_sound_generation`，避免干扰云端对话诊断与低电提示音状态机；入队时置 `playback_drained_notified_ = false`，取消或排空时统一调用 `MarkPlaybackDrainedLocked()`；同时经 `AudioOutputTask` 统一开启功放、刷新 `last_output_time_`（防 15 秒省电定时器误关输出）、维持 `IsPlaybackIdle()` 与 `ES7210` 硬件 AEC 参考信号（`MR`）。
4. **`HomeTfPlayer`（`main/home_tf_player.*`，HOME 服务层，仅 `CONFIG_WAVESHARE_1_85C_HOME_USB_MSC` 编译）**
   - **单工作线程串行化**：目录扫描（`DIR*`）与流式播放（`FILE*`）在同一个后台任务 `home_tf_player` 中串行执行（扫描优先于开播，绝不同时持有 `DIR*` 与 `FILE*`），因此 `OnBeforeStorageUnmount()` 只需通过单一同步屏障等待 `home_tf_player` 退出当前扫描或播放循环，即可严格保证零活跃 `DIR*` / `FILE*` 句柄。
   - 维护存储态（`Absent | UsbBusy | Local`）、曲库索引、`esp_mp3_dec` + `esp_ae_rate_cvt` 流式解码、连播会话状态、待播票据 `pending_play_`、NVS `"home_story"` 读写与本地日志打点，并向 `McpServer` 注册 `self.sdcard.*` 3 个工具。
5. **`Application` + `ApplicationAlerts` + `HomeOfflinePolicy` + `LcdDisplay`（交互、抢占与显示协同）**
   - **在线点播收尾**：`Application::StartListeningAudio()` 在低电间隙检查后、调用 `protocol_->SendStartListening()` 前检查 `HomeTryLaunchPendingStory()`；同时在 `kDeviceStateIdle` 切回与 `TickHomeOffline()` 5 秒无确认语兜底触发，关闭在线上行通道恢复本地待机（保持 WakeNet + 硬件 AEC）后再启动 MP3 推流。
   - **真实语音唤醒入口**：在 `Application::HandleWakeWordDetectedEvent()`（主事件循环 `MAIN_EVENT_WAKE_WORD_DETECTED` 入口，早于 `HomeStartConversation()` / `HomeStartCommand()` 任何早退分支）及 `WakeWordInvoke()` 立即执行 `HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Wake)`。
   - **低电临界提醒抢占（解除 `IsPlaybackIdle()` 死锁）**：在 `main/application_alerts.cc` 的 `TryStartPendingLocalPrompt(bool before_listening)` 中，于 `!audio_service_.IsPlaybackIdle()` 门禁**之前**检查：若 `!before_listening`、处于允许的待机/离线态、存在待播的低电临界提醒（`low_battery_reminder_.PendingEpisode() != 0` 且功放音量 `> 0`）且 `HomeTfPlayer::GetInstance().IsPlaying()`，先同步调用 `HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Alert)` 停播并清空外部 PCM 队列，随后正常通过 `IsPlaybackIdle()` 门禁立即播报低电提示音（非关键网络提示音不抢占故事播放）。
   - **菜单同步与播中网络波动保护**：`HomeOfflinePolicy::OpenMenu(int extra_items = 0)` 与 `HomeOpenMenu()` 统一入口供 `NetworkMenuPressed()` 及 `HandleNetworkDisconnectedEvent()` 复用，杜绝断网重建菜单时 `extra_menu_items_` 归零导致的索引错位；播本地故事期间 Wi-Fi 瞬断或离线自动恢复联网不中断故事播放，且 `HomeRestoreStandby()` / `HandleStateChangedEvent()` 在活跃故事播放态下保留并恢复 `"正在讲故事 X/3"` 与曲目标题；`Application::CanEnterSleepMode()` 在 `IsPlaying() || HasPendingPlay()` 时返回 `false` 防止切集间隙误休眠。
   - **6 行圆屏菜单**：`LcdDisplay::ShowNetworkMenu` 最大行数扩至 `6`，`count <= 4` 保持 `44px/6px`，`count 5..6` 采用 `36px/5px`（总高 `241 px <= 268 px` 弦高上限，四角严格落在 `R = 180` 圆内），并补齐缺字库英文回退（`"Play story"` / `"Next story"` / `"Stop story"`）。

### 数据与控制流

```mermaid
flowchart LR
    USB["HomeTfUsbStorage (TinyUSB MSC)"] -->|"MOUNT_START(APP) / EnterRomDownloadBoot: 同步释放 DIR*/FILE*"| PLAYER["HomeTfPlayer (单后台任务 home_tf_player)"]
    USB -->|"MOUNT_COMPLETE(APP): 幂等触发扫描"| CATALOG["HomeTfStoryCatalog (索引/匹配/封顶纯逻辑)"]
    CATALOG --> PLAYER
    MCP["McpServer (self.sdcard.list_tracks/play/stop)"] -->|"查询 / 登记 pending_play_ / 停止"| PLAYER
    APP["Application + ApplicationAlerts + LcdDisplay (6行菜单/BOOT/唤醒/低电抢占)"] -->|"收尾开播 / 菜单暂停切集 / 抢占停播"| PLAYER
    PLAYER -->|"只读 rb + ID3v2跳过 + esp_mp3_dec + esp_ae_rate_cvt"| PCM["AudioService::PushExternalPlaybackPcm (<=120ms队列)"]
    PCM --> OUT["AudioOutputTask -> ES8311 扬声器 & ES7210 AEC参考"]
    PLAYER <-->|"开播/EOF 写入 <=2次/集"| NVS["NVS 命名空间 home_story"]
```

---

## Interface Contract

每个公开接口均显式标注所服务的 Spec `Behavior`，并声明完整签名、失败语义与并发/幂等性。

### 1. `HomeTfStoryCatalog` 纯逻辑契约（`main/home_tf_story_catalog.h`）

- **服务 Spec Behavior**：`本地故事曲库扫描与索引`、`在线语音查询曲目清单`、`在线语音点播与会话收尾衔接`、`顺序连播温和封顶与跨重启进度记忆`
- **并发与幂等**：纯函数/值类型，无全局可变状态，天然线程安全且幂等。

```cpp
struct HomeTfTrackEntry {
    std::string relative_path;  // 相对 /sdcard/ 的 UTF-8 路径，1..240 字节
    std::string category;       // 直接父目录名；根目录文件为 "根目录"
    std::string title;          // 去除 .mp3 后缀的展示标题
};

enum class HomeTfStorageState : uint8_t { Absent, UsbBusy, Local };

struct HomeTfPlayResolution {
    bool ok = false;
    int index = -1;
    const char* reason = "";  // "" | "usb_busy" | "no_tracks" | "not_found" | "invalid_index"
};

bool HomeTfShouldSkipEntry(std::string_view name);
bool HomeTfIsMp3Filename(std::string_view name);
bool HomeTfNormalizeTrack(std::string_view relative_path, HomeTfTrackEntry& out);
void HomeTfSortAndCapTracks(std::vector<HomeTfTrackEntry>& tracks, size_t max_tracks = 500);

std::vector<int> HomeTfFilterTrackIndices(const std::vector<HomeTfTrackEntry>& tracks,
                                          std::string_view query);
int HomeTfResolveResumeIndex(const std::vector<HomeTfTrackEntry>& tracks,
                             std::string_view last_path, bool last_done);
HomeTfPlayResolution HomeTfResolvePlayRequest(HomeTfStorageState storage_state,
                                              const std::vector<HomeTfTrackEntry>& tracks,
                                              int explicit_index, std::string_view query,
                                              std::string_view action, int current_index,
                                              std::string_view last_path, bool last_done);

size_t HomeTfParseId3v2SkipBytes(const uint8_t header[10]);  // 无 ID3 头或非法 synchsafe 返回 0
void HomeTfDownmixStereoToMono(const int16_t* stereo, size_t frame_count, int16_t* mono_out);
bool HomeTfShouldStopAtEpisodeEnd(int episodes_played, uint64_t session_elapsed_ms);
bool HomeTfExceedsSingleTrackCeiling(uint64_t track_elapsed_ms);
```

- **边界与错误语义**：
  - `HomeTfNormalizeTrack` 在 `relative_path.empty()`、`relative_path.size() > 240` 或非 `.mp3` 后缀时返回 `false`。
  - `HomeTfResolvePlayRequest` 在 `storage_state == UsbBusy` 返回 `{false, -1, "usb_busy"}`；`Absent` 或 `tracks.empty()` 返回 `{false, -1, "no_tracks"}`；`explicit_index >= static_cast<int>(tracks.size())` 或 `explicit_index < -1` 返回 `{false, -1, "invalid_index"}`；非空 `query` 无命中返回 `{false, -1, "not_found"}`。
  - `HomeTfParseId3v2SkipBytes` 校验前 3 字节 `"ID3"` 且字节 6..9 最高位均为 `0`，返回 `10 + synchsafe_size + ((flags & 0x10) ? 10 : 0)`；任意非法返回 `0`。
  - `HomeTfShouldStopAtEpisodeEnd` 在 `episodes_played >= 3 || session_elapsed_ms >= 30ULL * 60 * 1000` 返回 `true`；`HomeTfExceedsSingleTrackCeiling` 在 `track_elapsed_ms >= 45ULL * 60 * 1000` 返回 `true`。

### 2. `AudioService` 外部流式 PCM 入口（`main/audio/audio_service.h` / `.cc`）

- **服务 Spec Behavior**：`顺序连播温和封顶与跨重启进度记忆`、`播放途中的唤醒打断、按键停播与电脑连接让路`
- **并发与幂等**：由 `audio_queue_mutex_` 与原子 `external_playback_generation_` 保护；`CancelExternalPlayback` 重复调用幂等安全。

```cpp
// 开启新一轮外部流式播放，递增 external_playback_generation_（回绕跳过 0）并返回非 0 世代号。
// 若 service_stopped_.load() || asset_update_prepared_.load() 则拒绝并返回 0。
uint32_t BeginExternalPlayback();

// 将已转为板卡输出采样率(24kHz)单声道的短 PCM 帧送入 audio_playback_queue_。
// 成功入队时置 playback_drained_notified_ = false 并通知 audio_queue_cv_。
// 队列满时在 audio_queue_cv_ 上最多等待 timeout_ms；若 external_generation == 0、pcm.empty()、
// 世代号已失效、service_stopped_、asset_update_prepared_ 或等待超时，返回 false。
bool PushExternalPlaybackPcm(uint32_t external_generation, std::vector<int16_t>&& pcm,
                             uint32_t timeout_ms = 200);

// 当 external_generation == 0 或等于当前活跃世代号时：
// 递增失效 external_playback_generation_、从 audio_playback_queue_ 剔除所有未出队的外部 PCM 帧、
// 调用 MarkPlaybackDrainedLocked() 并在新进入 drained 态时解锁后触发 callbacks_.on_playback_drained()，
// 同时 notify_all 立即唤醒阻塞中的 PushExternalPlaybackPcm。
void CancelExternalPlayback(uint32_t external_generation = 0);

// 当存在活跃外部世代号且仍有外部帧在队列/输出中时返回 true。
bool IsExternalPlaybackActive() const;
```

- **内部约束**：
  - `AudioTask` 新增 `uint32_t external_playback_generation = 0;`。
  - `AudioOutputTask` 出队后若 `task.external_playback_generation != 0`：先复查世代号与 `service_stopped_`，有效才调用 `codec_->EnableOutput(true)` + `codec_->OutputData(task.pcm)` 并更新 `last_output_time_`、`debug_statistics_.playback_count`，绝不写入 `conversation_diagnostics_` 或 `local_sound` 状态机。
  - `ResetDecoder()` 与 `Stop()` 均调用 `CancelExternalPlayback(0)`。

### 3. `HomeTfUsbStorage` 存储生命周期桥接（`main/boards/waveshare/esp32-s3-touch-lcd-1.85c/home_tf_usb_storage.*`）

- **服务 Spec Behavior**：`本地故事曲库扫描与索引`、`播放途中的唤醒打断、按键停播与电脑连接让路`
- **并发与幂等**：全部事件回调均线程安全；`OnStorageMountedLocal` 幂等去重；`OnBeforeStorageUnmount` 有界等待最长 `1000 ms`，绝不死锁 `tusb_task`。

```cpp
// HomeTfUsbStorage::OnMscStorageEvent 事件路由：
// 1) TINYUSB_MSC_EVENT_MOUNT_START:
//    if (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP) {
//        HomeTfPlayer::GetInstance().OnBeforeStorageUnmount();
//    }
// 2) TINYUSB_MSC_EVENT_MOUNT_COMPLETE:
//    if (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP) {
//        HomeTfPlayer::GetInstance().OnStorageMountedLocal(HOME_TF_MOUNT_POINT);
//    } else {
//        HomeTfPlayer::GetInstance().OnStorageUsbExposed();
//    }
// 3) TINYUSB_MSC_EVENT_FORMAT_REQUIRED / TINYUSB_MSC_EVENT_MOUNT_FAILED:
//    HomeTfPlayer::GetInstance().OnStorageAbsent();
//
// HomeTfUsbStorage::Run():
// - 仅当卡初始化失败或 tinyusb_msc_new_storage_sdmmc() != ESP_OK 时调 OnStorageAbsent()；
//   成功挂载由 tinyusb_msc_new_storage_sdmmc() 内部触发的 MOUNT_COMPLETE(MOUNT_APP) 统一通知，不重复触发。
//
// HomeTfUsbStorage::EnterRomDownloadBoot():
// - 在 tinyusb_msc_delete_storage(storage_hdl_) 之前先调用 HomeTfPlayer::GetInstance().OnBeforeStorageUnmount()。
```

### 4. `HomeTfPlayer` 服务、UI 查询与 MCP 工具契约（`main/home_tf_player.*`、`main/mcp_tools.cc`）

- **服务 Spec Behavior**：`本地故事曲库扫描与索引`、`在线语音查询曲目清单`、`在线语音点播与会话收尾衔接`、`圆屏长按菜单快捷点播与切集`、`顺序连播温和封顶与跨重启进度记忆`、`播放途中的唤醒打断、按键停播与电脑连接让路`

```cpp
enum class HomeTfStopReason : uint8_t {
    EofCap, TrackTimeout, Boot, Wake, Mcp, Menu, Usb, Alert, Upgrade, Error,
};

struct HomeTfPlaybackDisplayInfo {
    bool active = false;
    bool paused_for_menu = false;
    int episode_in_session = 0;  // 1..3
    int max_episodes = 3;
    std::string title;
};

class HomeTfPlayer {
public:
    static HomeTfPlayer& GetInstance();
    void RegisterMcpTools(McpServer& server);  // 幂等，仅注册一次

    // 存储生命周期事件（线程安全，可重入/幂等）
    void OnStorageMountedLocal(const char* mount_point);  // 仅当状态切换或挂载世代递增时触发后台扫描
    void OnBeforeStorageUnmount();                        // 同步中止扫描(DIR*)与播放(FILE*)，有界等待 <= 1000 ms
    void OnStorageUsbExposed();
    void OnStorageAbsent();

    // 状态与显示查询（线程安全）
    HomeTfStorageState storage_state() const;
    size_t TrackCount() const;
    bool IsPlaying() const;          // 活跃播放或菜单暂停态均为 true
    bool IsMenuPaused() const;
    bool HasPendingPlay() const;
    bool PendingPlayTimedOut(uint64_t now_ms) const;  // 登记后 >= 5000 ms
    HomeTfPlaybackDisplayInfo GetDisplayInfo() const;

    // 播放控制（均在主任务调用；不满足前置条件时返回 false 且保持原状态不变）
    bool CommitPendingPlay();   // 无待播、存储非 Local 或目标下标失效时返回 false
    void ClearPendingPlay();    // 幂等
    bool StartMenuResume();     // 存储非 Local 或曲库为空时返回 false
    bool PauseForMenu();        // 当前未播放或已暂停时返回 false；成功时暂停推流且冻结时长累计
    bool ResumeFromMenu();      // 非菜单暂停态或存储已切离时返回 false；成功时恢复推流并刷新故事显示
    bool NextFromMenu();        // 存储非 Local 或曲库为空时返回 false；推进下一首并重置 1/3 会话计数
    void Stop(HomeTfStopReason reason);  // 幂等；清空外部 PCM、通知工作线程关闭句柄、记录日志
};
```

- **UI 刷新归属契约**：
  - `HomeTfPlayer` 后台线程切换每集开播、自然封顶结束或全部文件损坏停播时，**仅**通过 `Application::GetInstance().Schedule(...)` 在主任务回调 `Application::HomeRefreshStoryDisplay()`（活跃态设 `SetStatus("正在讲故事 X/3")` 与 `SetChatMessage("assistant", title)`；全损坏时发 `ShowNotification("故事文件无法播放")` 并调 `HomeRestoreStandby()`；正常封顶/停止时调 `HomeRestoreStandby()`）。
- **MCP 工具 JSON 契约**（在 `McpServer::AddCommonTools()` 以 `#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC` 注册，均用 `cJSON` 编码）：
  1. **`self.sdcard.list_tracks`**
     - 输入：`query`（string，默认 `""`，max 120）、`offset`（int，默认 `0`，min `0`）、`limit`（int，默认 `20`，范围 `1..50`）。
     - 字节上限保障：考虑 `McpTool::Call()` 将 JSON 结果再做一次字符串转义装入 `"text"` 及 JSON-RPC 封包（双引号转义与外壳膨胀约 20%~30%），内层 JSON 构建循环按 **`<= 5800` 字节**（同时校验转义后估算总长 `<= 7600` 字节）提前停止追加 `tracks` 项，严格保证完整 MCP 响应报文 `<= 8000` 字节。
     - 输出示例：`{"storage_state":"local","total_tracks":5,"matched_tracks":1,"offset":0,"returned":1,"playing":false,"current_index":-1,"last_path":"...","tracks":[{"index":2,"category":"格子酱姐姐","title":"小猪佩奇绘本故事《冰淇淋》"}]}`；`usb_busy` / `absent` 时返回正常工具 JSON（`tracks:[]`），不报错中断会话。
  2. **`self.sdcard.play`**
     - 输入：`query`（string，默认 `""`，max 120）、`index`（int，默认 `-1`，范围 `-1..499`）、`action`（string，默认 `"play"`，合法值 `"play" | "resume" | "next" | "previous"`）。
     - 成功输出：`{"ok":true,"status":"queued","index":2,"category":"格子酱姐姐","title":"小猪佩奇绘本故事《冰淇淋》","message":"已选好故事，说完后立即播放"}`（幂等覆盖先前未启动的 `pending_play_`）。
     - 失败输出：`{"ok":false,"reason":"usb_busy"|"no_tracks"|"not_found"|"invalid_index","message":"<中文提示>"}`（`usb_busy` 文案固定为 `"TF卡正连接电脑作U盘使用，请先弹出或拔掉数据线"`）。
  3. **`self.sdcard.stop`**
     - 输入：无。
     - 输出：`{"ok":true,"stopped":true|false}`（正在播放或存在 `pending_play_` 时返回 `stopped:true` 并以 `HomeTfStopReason::Mcp` 停止；空闲时幂等返回 `stopped:false`）。

### 5. `Application`、`ApplicationAlerts`、`HomeOfflinePolicy` 与 `LcdDisplay` 协同契约

- **服务 Spec Behavior**：`在线语音点播与会话收尾衔接`、`圆屏长按菜单快捷点播与切集`、`播放途中的唤醒打断、按键停播与电脑连接让路`
- **`HomeOfflinePolicy`（`main/home_offline_policy.h`）**：
  - `void OpenMenu(int extra_items = 0)`：记录 `extra_menu_items_ = std::max(0, extra_items)`，`menu_ = true`，默认 `selected_ = MenuSize() - 1`（高亮 `"返回"`）。
  - `int MenuSize() const`：返回 `(mode_ == Mode::AutomaticOffline ? 4 : 3) + extra_menu_items_`；`CloseMenu()` 时清零 `extra_menu_items_`。
- **`LcdDisplay::ShowNetworkMenu`（`main/display/lcd_display.cc`）**：
  - `const int count = std::min<int>(items.size(), 6);`
  - 两档行高：`count <= 4` 保持 `row_height = std::min(44, height_ / 6); row_gap = 6;`；`count >= 5` 采用 `row_height = std::min(36, height_ / 10); row_gap = 5;`（`360x360` 圆屏 6 行总高 `241 px <= 268 px` 弦高，顶/底角距圆心 `170.4 <= 180`；`row_height - 4 = 32 px`，满足当前 1.85C 外部中文字库行高要求不回退内置小字库）。
  - 字形检查字符串追加 `U"听故事下一集停止"`；缺失字库时映射 `"听故事" -> "Play story"`、`"下一集" -> "Next story"`、`"停止故事" -> "Stop story"`。
- **`Application` 与 `ApplicationAlerts`（`main/application.h` / `.cc` / `application_home.cc` / `application_alerts.cc`）**：
  - **统一菜单入口 `HomeOpenMenu()`**：根据 `HomeTfPlayer::IsPlaying()`（前置 2 项 `"下一集"`/`"停止故事"`）或 `storage_state() == Local && TrackCount() > 0`（前置 1 项 `"听故事"`）计算 `extra_items` 并调用 `home_policy_.OpenMenu(extra_items)` + `HomeShowMenu()`；`NetworkMenuPressed()` 与 `HandleNetworkDisconnectedEvent()`（菜单打开时刷新）均调用同一入口，彻底消除索引错位。
  - **按键优先级 `HandleHomePrimaryButton()`**：菜单未开时，在 `IsListeningPaused()` 检查**之前**优先判断 `if (HomeTfPlayer::GetInstance().IsPlaying())` -> `Stop(HomeTfStopReason::Boot)` + `HomeRestoreStandby()` + `return true`（确保无论是否监听暂停，播放中单击 BOOT 始终一键静音停播且不发起对话；回待机后再单击按原逻辑执行）。双击 BOOT 仍执行 `ToggleListeningPause()`，不中断正在播放的故事。
  - **语音唤醒入口**：在 `Application::HandleWakeWordDetectedEvent()`（主事件循环 `MAIN_EVENT_WAKE_WORD_DETECTED` 最前端，先于 `HomeStartConversation()` / `HomeStartCommand()`）及 `WakeWordInvoke()` 立即执行 `HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Wake)`。
  - **在线确认语收尾 `HomeTryLaunchPendingStory()`**：在 `StartListeningAudio()`（低电间隙之后、`SendStartListening()` 之前）、`HandleStateChangedEvent(kDeviceStateIdle)`（`IsPlaybackIdle()` 时）与 `TickHomeOffline()`（`PendingPlayTimedOut(HomeNow())` 且非 `Speaking` 时）调用；依次执行 `HomeCancelInteraction(/*cancel_story=*/false)` -> `RetireConversationHealth()` -> `SetDeviceState(kDeviceStateIdle)` -> `HomeRestoreStandby()` -> `HomeTfPlayer::GetInstance().CommitPendingPlay()`。
  - **网络波动与状态栏保护**：播本地故事期间 Wi-Fi 瞬断（`HandleNetworkDisconnectedEvent`）或自动恢复联网（`TickHomeOffline` 应用 `ApplyRecovery`）均不调用停止故事（网络侧仅 `HomeCancelInteraction(false)` 清理云端通道）；`HomeRestoreStandby()` 与 `HandleStateChangedEvent(Idle/Offline)` 检测到 `HomeTfPlayer::IsPlaying() && !IsMenuPaused()` 时调用 `HomeRefreshStoryDisplay()` 保持 `"正在讲故事 X/3"` 与曲目标题。
  - **低电临界提醒抢占（`main/application_alerts.cc`）**：在 `TryStartPendingLocalPrompt(bool before_listening)` 进入 `!audio_service_.IsPlaybackIdle()` 门禁**之前**，当 `!before_listening && idle_gap && low_battery_reminder_.PendingEpisode() != 0 && codec && codec->GetOutputVolumeStatus().volume > 0 && HomeTfPlayer::GetInstance().IsPlaying()` 时，立即调用 `HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Alert)`（内部同步 `CancelExternalPlayback()` 清空队列），随即畅通进入低电提示音播报与 `low_battery_input_barrier_`。
  - **休眠保护**：`Application::CanEnterSleepMode()` 在 `HomeTfPlayer::GetInstance().IsPlaying() || HomeTfPlayer::GetInstance().HasPendingPlay()` 时返回 `false`。

---

## Error Handling

| 外部依赖 / 故障场景 | 触发条件 | 处理策略与降级行为 |
| --- | --- | --- |
| **SDMMC / FATFS 扫描或读文件失败** | 卡未插、非 FAT32（`FORMAT_REQUIRED`）、`fopen`/`fread` 失败 | `FORMAT_REQUIRED` / 初始化失败调 `OnStorageAbsent()`；单曲打开或读取失败立刻关闭句柄并跳过试下一首，整轮 0 首可播则经 `Schedule()` 提示 `"故事文件无法播放"` 并回待机 |
| **USB 热插拔或下载模式并发卸载** | 扫描（持有 `DIR*`）或播放（持有 `FILE*`）中途触发 `MOUNT_START(APP)` 或 `EnterRomDownloadBoot()` | `OnBeforeStorageUnmount()` 置中止标志并调用 `CancelExternalPlayback()` 解除背压，等待单工作线程退出并关闭 `DIR*`/`FILE*`（最长 1000 ms）；若遇底层 SDMMC 卡死超过 1000 ms 仍未返回，记 `ESP_LOGE` 并保持中止锁存使线程返回后立即关句柄退出，防止死锁 `tusb_task` |
| **MP3 损坏、超大 ID3v2 封面或采样率切换** | ID3v2 含数百 KB 封面、`fseek` 越尾、连续非法帧、源采样率变更 | `fseek` 直接跳过 ID3v2 不占 RAM；`fseek` 越尾或连续 `>= 16` 次解码错误无有效 PCM 时跳过该曲；源采样率改变时安全销毁并重建 `esp_ae_rate_cvt` |
| **NVS `"home_story"` 读写失败** | 首次升级无命名空间或 Flash 写入报错 | 读失败/`ESP_ERR_NVS_NOT_FOUND` 按 `last_path=""`, `last_done=false` 从下标 `0` 开始；写失败记 `ESP_LOGW`，不中断播放 |
| **在线 MCP 点播后云端无确认语或断连** | 模型未发 TTS 或网络瞬断 | `pending_play_` 登记 `5000 ms` 超时；`TickHomeOffline()` 超时且非 `Speaking`（或通道提前回 `Idle/Offline`）自动关在线通道并开播 |
| **外部中文字库分区缺失** | `assets` 字体损坏或未加载 | `ShowNetworkMenu` 自动检测字形缺失并回退英文菜单（`"Play story"` / `"Next story"` / `"Stop story"`） |

---

## Data Model

### 内存数据结构
1. **`HomeTfTrackEntry`**（存放于 `std::vector<HomeTfTrackEntry>`，上限 500 条；500 首估算堆占用约 `100~160 KiB`，位于大容量 PSRAM/堆中，与 `< 32 KiB` 流式解码工作缓冲独立核算）：
   - `relative_path`：`std::string`，UTF-8，长度 `1..240` 字节，按字节序唯一升序排列。
   - `category`：`std::string`，直接父目录名（根目录为 `"根目录"`）。
   - `title`：`std::string`，去 `.mp3` 后缀的文件名。
2. **`StorySessionState`**：
   - `active`：`bool`（活跃播放或菜单暂停态）
   - `paused_for_menu`：`bool`（暂停期间冻结 `session_elapsed_ms` 与 `track_elapsed_ms` 计时）
   - `current_index`：`int`（`-1` 或 `0..tracks.size()-1`）
   - `episodes_played`：`int`（`0..3`）
   - `session_elapsed_ms`：`uint64_t`（本轮累计有效播放时长，毫秒）
   - `track_elapsed_ms`：`uint64_t`（当前单集有效播放时长，用于 45 分钟硬上限）
   - `audio_generation`：`uint32_t`（对应 `AudioService::BeginExternalPlayback()` 返回值）
3. **`PendingPlayRequest`**：
   - `armed`：`bool`
   - `target_index`：`int`
   - `armed_at_ms`：`uint64_t`

### NVS 持久化契约
- **命名空间**：`"home_story"`（独立命名空间，不改动既有 `"home"` / `"wifi"` / `"assets"` 键，向后兼容旧固件）。
- **键定义**：
  | 键名 | 类型 | 约束 | 写入时机 | 缺省兼容行为 |
  | --- | --- | --- | --- | --- |
  | `last_path` | `string` | 相对 `/sdcard/` UTF-8 路径，`<= 240` 字节 | 每集开播时（仅路径变化才写） | 缺省 `""` -> 下标 `0` |
  | `last_done` | `int32` | `0`（开播未完）或 `1`（自然 EOF 播完） | 每集开播写 `0`（值未变则跳过）、自然 EOF 写 `1` | 缺省 `0` |

---

## Non-Functional Requirements

| 维度 | 量化指标 | 实现保障 |
| --- | --- | --- |
| **流式内存占用** | 流式读/解/重采样工作缓冲 `< 32 KiB`（读 `4 KiB` + MP3 解码输入/输出 `<= 12 KiB` + 重采样 `<= 8 KiB`） | 固定复用缓冲，禁止整文件载入内存；曲库上限 500 首（约 `100~160 KiB` 元数据）单独受控 |
| **协议负载** | `self.sdcard.list_tracks` 经 `McpTool::Call` 二次转义封装后的完整响应报文 `<= 8000` 字节 | 内层 JSON 截断线 `<= 5800` 字节且累加估算转义后总长 `<= 7600` 字节，预留 `400` 字节协议外壳余量 |
| **延迟与响应** | 外部 PCM 队列缓冲 `<= 120 ms`（`2 × 60 ms`）；按键/唤醒停播响应 `<= 200 ms`；500 首后台扫描 `<= 3 s`（待实机确认）；首帧出声 `<= 500 ms`（待实机确认） | `CancelExternalPlayback` 原子失效世代号并瞬时清空队列；单工作线程异步扫描不阻塞主循环 |
| **存储安全与耐久性** | 对 `/sdcard` 写入 `= 0` 次；NVS `"home_story"` 写入 `<= 2` 次/集（单轮 3 集最多 `6` 次） | 全程 `"rb"` 只读；`MOUNT_START(APP)` 与下载模式前同步等待释放 `DIR*` 与 `FILE*` |
| **电池与续航保护** | 集末温和封顶 `3` 集或累计 `30` 分钟（暂停不计时）；单文件强制上限 `45` 分钟 | EOF 边界封顶保护儿童听感，单集硬上限保护 `1000mAh` 电池 |
| **可观测性** | 开启 `CONFIG_HOME_LOCAL_LOGS` 时记录 `story_scan` / `story_start` / `story_stop`（10 种原因枚举） | 经既有有界队列写入 1 MiB 日志区，支持虚拟串口无损导出 |

---

## Alternatives Considered

| 方案 | 优点 | 缺点 | 不选原因 |
| --- | --- | --- | --- |
| **方案 B：把 MP3 解码混入 `OpusCodecTask` / `LocalSoundTask`** | 少建 1 个后台任务 | SD 卡磁盘读取与 MP3 解码会阻塞实时语音上行编码与网络首包解码 | 违背 `AGENTS.md` “不阻塞音频实时任务”规则，打断与对话首包易卡顿 |
| **方案 C：绕开 `AudioService` 直接写 `AudioCodec`** | `AudioService` 零改动 | 与 `AudioOutputTask` 争抢功放，15 秒后被 `audio_power_timer_` 误关输出；`IsPlaybackIdle()` 失真导致声音冲突 | 无法满足长播超过 15 秒稳定性与系统声音仲裁要求 |
| **状态持久化方案：在 `/sdcard/.home_story_state.json` 存进度** | 换卡自动跟随，零 NVS 写入 | 播放期间需对 FAT32 写入，突然断电或热插电脑可能损坏文件分配表 | 不如独立 NVS `"home_story"` + 纯只读 TF 卡（零写卡）安全可靠 |

---

## Testing Strategy

| 测试对象（对应 Interface Contract） | 层级 | 验证方法 | 通过标准 |
| --- | --- | --- | --- |
| `HomeTfStoryCatalog`（扫描过滤/排序/模糊匹配/下标/步进/续播/ID3v2/混音/封顶） | 单元（主机 C++） | `python3 -m unittest discover -s scripts/tests -p 'test_home_tf_story_catalog.py' -v` | 覆盖 5 集中文绘本目录、500 首与 4 层截断、隐藏/系统目录过滤、`index`/`invalid_index`/`next`/`previous`/模糊匹配、已播完/未播完/已删文件续播、ID3v2 跳过、立体声混音、3 集/30 分钟/45 分钟封顶全部断言通过 |
| `AudioService` 外部流式 PCM 入口（含拒绝返回 `0` 与 drained 通知） | 单元（主机 C++） | `python3 -m unittest discover -s scripts/tests -p 'test_home_tf_audio_ingress.py' -v` 与 `test_local_sound_assets.py` / `test_audio_asset_lifecycle.py` | 验证停服/资产更新期 `BeginExternalPlayback()==0`、`PushExternalPlaybackPcm` 队列背压与 `playback_drained_notified_=false`、`last_output_time_` 更新、取消触发 `on_playback_drained` 且不污染对话诊断计数 |
| `HomeOfflinePolicy` + `LcdDisplay::ShowNetworkMenu` 6 行适配 | 单元（主机 C++） | `python3 -m unittest discover -s scripts/tests -p 'test_home_network_menu.py' -v` 与 `test_home_offline_policy.py` | 4 行既有断言不变；5/6 行菜单项四角满足 `(x-180)^2+(y-180)^2 <= 180^2`，命中测试准确，缺字库回退 `"Play story"`/`"Next story"`/`"Stop story"` 全部通过 |
| `HomeTfUsbStorage` 卸载屏障 + `HomeTfPlayer` MCP 工具全链路/损坏跳过/NVS 写次数 | 单元/集成（主机 C++） | `python3 -m unittest discover -s scripts/tests -p 'test_home_tf_usb_storage.py' -v` | 验证 `MOUNT_START(APP)` 与 `EnterRomDownloadBoot` 先释放 `DIR*`/`FILE*`、`FORMAT_REQUIRED` 置 `Absent`、`list_tracks` 经完整 `McpTool::Call` 二次转义后严格 `<= 8000` 字节、`play/stop` 全部错误码与幂等性、损坏跳过与全损坏提示、每集 NVS 提交 `<= 2` 次 |
| `Application` + `ApplicationAlerts` HOME 总装（收尾/唤醒/菜单/断网恢复/低电抢占） | 集成（主机 C++） | `python3 -m unittest discover -s scripts/tests -p 'test_home_offline_application.py' -v` 与 `test_application_alerts.py` | 验证确认语排空开播、5 秒兜底、`HandleWakeWordDetectedEvent` 即使 `home_async_busy_` 也立即以 `Wake` 停播、播放中单击（含监听暂停态）停播、双击监听暂停不停播、播中网络瞬断/自动恢复不中断且菜单索引不漂移、`IsPlaybackIdle()==false` 时低电临界提醒立即抢占停播 |
| HOME 目标固件编译与双宏编译隔离 | 集成构建 | `ESP-IDF v6.1.1` 构建 `esp32-s3-touch-lcd-1.85c-home-logs`（zh-CN）及验证宏隔离 | 退出码 0，镜像适配 `0x3f0000` 槽位，含 `self.sdcard.play` 与中文菜单文案，不改动 `assets` 分区 |
| 实机端到端验证（待用户授权烧录后执行） | E2E（实机） | 实机唤醒“你好小妹妹”点播《冰淇淋》、测试长按菜单、双击息屏、播满 15 秒以上、播放中插拔电脑 U 盘并导出 `HOMELOG` | 清晰流畅播完故事、唤醒/BOOT 瞬时停播、插电脑平滑弹出 `F:\` 且 0 错误日志、拔线回切本地继续可播 |
