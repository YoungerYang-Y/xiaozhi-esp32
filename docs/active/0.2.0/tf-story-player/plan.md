# TF 卡本地故事播放器实现计划（Implementation Plan）

## Goal

在 `0.2.0` 的微雪 `ESP32-S3-Touch-LCD-1.85C` Rev2.0 HOME 固件（`CONFIG_WAVESHARE_1_85C_HOME_USB_MSC=y`）中实现本地 TF 卡 MP3 流式故事播放器，支持：
- 异步递归扫描 `/sdcard`（最多 4 层、500 首 `.mp3`，全程零写卡）；
- 在线通过 MCP 工具（`self.sdcard.list_tracks` / `self.sdcard.play` / `self.sdcard.stop`，完整封装响应 `<= 8000` 字节）自然语音点播，并在助手确认语播完排空后关闭在线通道退回待机开播；
- 在线/离线复用长按 BOOT 6 行自适应圆屏触控菜单一键续播、暂停、切集与停播（不改动 3.8 MB `assets` 语音资源分区）；
- 集末 3 集或 30 分钟温和封顶（暂停不计时）、单集 45 分钟安全硬上限、独立 NVS `"home_story"` 跨重启记忆、唤醒/BOOT 瞬时停播（`<= 200 ms`）、低电临界提醒无死锁抢占以及电脑 USB/下载模式卸载前同步释放 `DIR*`/`FILE*` 句柄。

## Context

- 规格与详细接口契约见 [spec.md](file:///mnt/e/Codes/xiaozhi/xiaozhi-esp32/docs/active/0.2.0/tf-story-player/spec.md) 与 [design.md](file:///mnt/e/Codes/xiaozhi/xiaozhi-esp32/docs/active/0.2.0/tf-story-player/design.md)。
- 核心代码必须遵守 `AGENTS.md` 分层约定：不依赖具体板卡类或板卡 `config.h`；`HomeTfUsbStorage` 主动向 `HomeTfPlayer::GetInstance()` 通知挂载路径与生命周期事件；跨可选功能调用点采用双 Kconfig 宏守卫（`CONFIG_WAVESHARE_1_85C_HOME_USB_MSC && CONFIG_WAVESHARE_1_85C_HOME_OFFLINE` 与 `... && CONFIG_WAVESHARE_1_85C_HOME_LOCAL_ALERTS`）。
- 已核实外部组件与既有源码关键事实：
  1. `espressif/esp_audio_codec ~2.5.0` 与 `espressif/esp_audio_effects ~1.3.0` 已在 `main/idf_component.yml` 引入，内置 `esp_mp3_dec` 与 `esp_ae_rate_cvt`。
  2. `managed_components/espressif__esp_tinyusb/tinyusb_msc.c`：`tinyusb_msc_new_storage_sdmmc(MOUNT_APP)` 内部已同步触发 `MOUNT_COMPLETE(MOUNT_APP)`（有效 FAT32）或 `FORMAT_REQUIRED`（非 FAT32 但仍返回 `ESP_OK`）；`msc_storage_unmount()` 在卸载 `/sdcard` 前同步触发 `TINYUSB_MSC_EVENT_MOUNT_START` 且 `event->mount_point` 仍为旧值 `TINYUSB_MSC_STORAGE_MOUNT_APP`。
  3. `AudioOutputTask` 独占 `AudioCodec` 输出与 15 秒空闲省电计时器（`last_output_time_`）；板卡 Rev2.0 开启 `AUDIO_INPUT_REFERENCE = true`（`ES7210` `MR` 硬件回采参考）。
  4. `main/application_alerts.cc` 的 `TryStartPendingLocalPrompt()` 入口先判 `!audio_service_.IsPlaybackIdle()` 直接返回，因此低电临界提醒抢占必须在 `main/application_alerts.cc` 的该门禁之前先停播故事。
  5. 1.85C HOME 的语音唤醒词 `"你好小妹妹"` 实际进入 `Application::HandleWakeWordDetectedEvent()`，而非仅走 `WakeWordInvoke()`。
  6. `LcdDisplay::ShowNetworkMenu` 当前以 `std::min<int>(items.size(), 4)` 截断行数，且 `scripts/tests/test_home_network_menu.py` 强制校验全部菜单行四角落在 `360x360` 圆形屏幕内（`(x - 180)^2 + (y - 180)^2 <= 180^2`）。

## Key Decisions

1. **单后台流式线程汇入 `AudioService` 输出队列（方案 A）**：`home_tf_player` 单线程串行执行目录扫描（`DIR*`）与只读 MP3 解码/混音/24 kHz 重采样（流式缓冲 `< 32 KiB`），经 `AudioService` 轻量外部 PCM 入口（队列深度 `<= 2` 帧 ≈ `120 ms`）汇入 `AudioOutputTask`。
2. **确认语排空后关在线通道开播**：`self.sdcard.play` 仅登记 `pending_play_`；在 `Application::StartListeningAudio()`、`kDeviceStateIdle` 切回或 5 秒无确认语兜底时关闭在线音频通道回到待机态再开播，避免故事声上传云端。
3. **纯只读 TF 卡 + NVS `"home_story"` 记忆**：全程以 `"rb"` 访问 `/sdcard`（0 次写入）；仅在开播（`last_path`, `last_done=0`）与自然 EOF（`last_done=1`）时写入独立 NVS 命名空间 `"home_story"`（每集 `<= 2` 次提交）。
4. **免刷 `assets` 分区的 6 行圆屏菜单与统一构建入口**：扩展 `HomeOfflinePolicy` 与 `LcdDisplay::ShowNetworkMenu` 至最多 6 行（`count <= 4` 保持 `44px/6px`；`count 5..6` 切换 `36px/5px`，总高 `241px <= 268px`），并统一 `NetworkMenuPressed()` 与 `HandleNetworkDisconnectedEvent()` 的菜单打开逻辑防止索引错位。
5. **低电临界提醒优先抢占与网络波动不断播**：在 `main/application_alerts.cc` 解除 `IsPlaybackIdle()` 对低电临界提醒的阻塞；播本地故事期间无线网络瞬断或自动恢复联网不中断播放且保持故事状态栏文案。

## Behavior Contract

- **本地挂载 / 拔线回切** -> 以 `TINYUSB_MSC_EVENT_MOUNT_COMPLETE(MOUNT_APP)` 为单一触发源，幂等触发后台扫描 `/sdcard` 4 层内最多 500 首 `.mp3`（忽略 `.` 开头、`System Volume Information` 及非 `.mp3`），按相对路径 UTF-8 字节序编号 `0..N-1`；`FORMAT_REQUIRED` 或无卡置 `Absent`。
- **`self.sdcard.list_tracks(query, offset, limit)`** -> 返回 `storage_state`、总集数、匹配数与分页曲目，经 `McpTool::Call` 二次转义后的完整报文 `<= 8000` 字节；U 盘占用时返回 `storage_state="usb_busy"` 与空列表不中断会话。
- **`self.sdcard.play(query, index, action)` / `self.sdcard.stop()`** -> 支持 `index`、`query`、`resume`/`next`/`previous`，命中后登记待播并在确认语排空（或 5 秒兜底）后退回待机开播；错误返回 `usb_busy`/`no_tracks`/`not_found`/`invalid_index`；`stop` 支持播放中停播、确认语期间取消待播及空闲幂等返回 `stopped=false`。
- **长按 BOOT 圆屏菜单** -> 待机且曲库非空时置顶 `"听故事"`；播放中打开菜单暂停出声（冻结计时）并置顶 `"下一集"`、`"停止故事"`，选 `"返回"` 续播并恢复故事状态栏，选 `"下一集"` 切集并重置 `1/3` 会话，选网络项先停播再切换；无卡/U 盘占用/空库时不显示故事项。
- **连播封顶与容错** -> 集末自然播完时满足 `episodes_played >= 3` 或 `session_elapsed_ms >= 30 分钟` 自动停播回待机（不在集内截断），末集回绕第 0 集；单文件满 `45 分钟` 强制停播；损坏 `.mp3` 自动跳过，全不可播提示 `"故事文件无法播放"` 回待机；已删上次文件按字典序下一首或第 0 首回退。
- **按键、唤醒、网络与高优抢占** -> 播放中单击 BOOT（无论是否处于监听暂停态）均优先在 `<= 200 ms` 内停播回待机且不启新对话；双击 BOOT 仅切换监听暂停不中断故事；双击圆屏仅切背光不中断故事；语音唤醒 `HandleWakeWordDetectedEvent()` 在 `<= 200 ms` 内以 `Wake` 停播进入聆听；Wi-Fi 瞬断或离线自动恢复联网不中断故事且不抹除状态栏；USB `MOUNT_START(APP)`、`EnterRomDownloadBoot()`、低电临界提醒、配网与资源升级均立即停播并释放句柄。

## Task Dependencies

| Task | Depends on | Ownership（互不重叠） |
| --- | --- | --- |
| T1: 曲库索引、选曲匹配与播放策略纯逻辑 | none | `main/home_tf_story_catalog.h`, `scripts/tests/test_home_tf_story_catalog.py` |
| T2: `AudioService` 外部流式 PCM 入口与世代号取消 | none | `main/audio/audio_service.h`, `main/audio/audio_service.cc`, `scripts/tests/test_home_tf_audio_ingress.py` |
| T3: 6 行圆屏菜单几何适配与 `HomeOfflinePolicy` 动态前置项 | none | `main/home_offline_policy.h`, `main/display/lcd_display.cc`, `scripts/tests/test_home_network_menu.py`, `scripts/tests/test_home_offline_policy.py` |
| T4: `HomeTfPlayer` 流式解码、MCP 工具与 USB 卸载前屏障 | T1, T2 | `main/home_tf_player.h`, `main/home_tf_player.cc`, `main/CMakeLists.txt`, `main/mcp_tools.cc`, `main/boards/waveshare/esp32-s3-touch-lcd-1.85c/home_tf_usb_storage.h`, `main/boards/waveshare/esp32-s3-touch-lcd-1.85c/home_tf_usb_storage.cc`, `scripts/tests/test_home_tf_usb_storage.py` |
| T5: `Application` 与 `ApplicationAlerts` HOME 联动、抢占与目标构建 | T3, T4 | `main/application.h`, `main/application.cc`, `main/application_home.cc`, `main/application_alerts.cc`, `scripts/tests/test_home_offline_application.py`, `scripts/tests/test_application_alerts.py` |

（T1、T2、T3 彼此文件归属完全独立，可并行或顺序实施；T4 依赖 T1 与 T2 的接口；T5 依赖 T3 与 T4 完成后做应用层总装、低电抢占与目标构建。）

## Tasks

### T1: 曲库索引、选曲匹配与播放策略纯逻辑

Purpose: 提供无 ESP-IDF 硬件依赖的纯 C++17 曲库索引、模糊匹配、续播决议、ID3v2 跳过计算、立体声混音与连播封顶逻辑，并用主机单测全覆盖边界。

Files:
- Create: `main/home_tf_story_catalog.h` — 实现 [design.md](file:///mnt/e/Codes/xiaozhi/xiaozhi-esp32/docs/active/0.2.0/tf-story-player/design.md) 接口 1 声明的全部数据结构与纯函数。
- Create: `scripts/tests/test_home_tf_story_catalog.py` — 使用宿主机 `c++ -std=c++17 -fsanitize=undefined` 编译运行针对所有正常、边界与异常分支的回归测试。

Behavior and constraints:
- 严格遵守 4 层深度、500 首上限、相对路径 `<= 240` 字节、UTF-8 字节序排序、跳过 `.` 开头及 `System Volume Information`（大小写不敏感）。
- 续播与选曲优先级严格按 `explicit_index > query > action` 实现（含 `invalid_index`、`not_found`、`no_tracks`、`usb_busy` 及 `next`/`previous` 循环回绕）；`last_done == 0` 重播当前集、`last_done == 1` 进下一集回绕、已删路径按字典序大于 `last_path` 的首项或 `0` 回退。
- `HomeTfParseId3v2SkipBytes` 校验 synchsafe 28-bit 各位最高位为 0 并计入可选 10 字节 footer；立体声混音使用 `int32_t` 防 16-bit 溢出。

Acceptance:
- `python3 -m unittest discover -s scripts/tests -p 'test_home_tf_story_catalog.py' -v` 全部通过（退出码 0），覆盖 5 集中文绘本目录、500 首截断、`index`/`invalid_index`/`next`/`previous`/模糊匹配、已播完/未播完/已删文件续播、ID3v2 合法/非法头、立体声混音及 3 集/30 分钟/45 分钟封顶判定。

### T2: `AudioService` 外部流式 PCM 入口与世代号取消

Purpose: 在公共音频服务中增加有界外部 PCM 投递与瞬时世代号取消能力，复用 `AudioOutputTask` 维持长播功放电源与硬件 AEC 参考且不干扰对话诊断与低电提示音。

Files:
- Modify: `main/audio/audio_service.h` — 为 `AudioTask` 增加 `external_playback_generation` 字段，声明 `BeginExternalPlayback`、`PushExternalPlaybackPcm`、`CancelExternalPlayback`、`IsExternalPlaybackActive` 与原子世代号成员。
- Modify: `main/audio/audio_service.cc` — 实现拒绝返回 `0`（`service_stopped_ || asset_update_prepared_`）、入队背压与置 `playback_drained_notified_ = false`、`AudioOutputTask` 世代号失效丢弃与统一输出、`CancelExternalPlayback` 清空队列并触发 `MarkPlaybackDrainedLocked()` / `on_playback_drained`、`ResetDecoder()` 与 `Stop()` 自动取消外部播放，且不污染 `ConversationAudioDiagnostics` 与 `local_sound_generation_`。
- Create: `scripts/tests/test_home_tf_audio_ingress.py` — 宿主编译验证外部 PCM 拒绝返回 `0`、投递背压、世代号取消清空与 drained 通知、`last_output_time_` / `IsPlaybackIdle()` 一致性及诊断隔离。

Behavior and constraints:
- 不得阻塞 `AudioInputTask` 与 `OpusCodecTask`；队列满时仅阻塞外部调用方并响应 `CancelExternalPlayback` 立即唤醒返回 `false`。
- 保持既有 `PlaySound`、`TryPlayLocalSound` 与云端对话音频路径行为零回归。

Acceptance:
- `python3 -m unittest discover -s scripts/tests -p 'test_home_tf_audio_ingress.py' -v` 以及 `test_local_sound_assets.py`、`test_audio_asset_lifecycle.py` 全部通过（退出码 0）。

### T3: 6 行圆屏菜单几何适配与 `HomeOfflinePolicy` 动态前置项

Purpose: 让现有长按 BOOT 圆屏触控菜单支持动态前置 1~2 个故事操作项，同时保证最多 6 行菜单四角完整落在 360×360 圆形可视区内并保留字库缺失英文恢复文案。

Files:
- Modify: `main/home_offline_policy.h` — `OpenMenu(int extra_items = 0)` 记录 `extra_menu_items_`，`MenuSize()` 返回基础项数加 `extra_menu_items_`，`CloseMenu()` 归零；保持无参 `OpenMenu()` 默认向后兼容。
- Modify: `main/display/lcd_display.cc` — `ShowNetworkMenu` 最大行数从 `4` 调整为 `6`，按 `count <= 4`（`44px / 6px`）与 `count >= 5`（`36px / 5px`）两档自适应布局，字形检测追加 `U"听故事下一集停止"` 并补充 `"Play story"` / `"Next story"` / `"Stop story"` 英文回退。
- Modify: `scripts/tests/test_home_network_menu.py` — 保留原有 4 行断言，新增 5 行与 6 行菜单的圆屏四角约束 `(x - 180)^2 + (y - 180)^2 <= 180^2`、命中测试及英文回退断言。
- Modify: `scripts/tests/test_home_offline_policy.py` — 补充 `OpenMenu(1)`、`OpenMenu(2)`、选中回绕及 `CloseMenu()` 重置单测。

Behavior and constraints:
- `count <= 4` 时的坐标、行高、间距、默认选中与 `network_menu_generation_` 语义不得改变。

Acceptance:
- `python3 -m unittest discover -s scripts/tests -p 'test_home_network_menu.py' -v` 与 `test_home_offline_policy.py` 全部通过（退出码 0）。

### T4: `HomeTfPlayer` 流式解码、MCP 工具与 USB 卸载前屏障

Purpose: 实现 TF 卡单后台线程串行扫描与纯只读流式 MP3 解码/重采样播放、NVS `"home_story"` 记忆、3 个 `self.sdcard.*` MCP 工具注册，以及 `HomeTfUsbStorage` 切 U 盘与进下载模式前的同步关句柄屏障。

Files:
- Create: `main/home_tf_player.h` — 声明 `HomeTfPlayer` 单例、`HomeTfPlaybackDisplayInfo` 及 [design.md](file:///mnt/e/Codes/xiaozhi/xiaozhi-esp32/docs/active/0.2.0/tf-story-player/design.md) 接口 4 的全部公开方法与 `HomeTfStopReason`。
- Create: `main/home_tf_player.cc` — 实现单工作线程 `home_tf_player` 串行目录扫描（每项检查中止标志释放 `DIR*`）与只读 `"rb"` 流式播放（ID3v2 `fseek` 跳过 + `4 KiB` 读块 + `esp_mp3_dec` + 立体声混单声道 + `esp_ae_rate_cvt` 至 `codec->output_sample_rate()` + 60 ms 分帧投递 `AudioService`）、暂停冻结计时、温和 3 集/30 分钟封顶与 45 分钟单集硬上限、损坏文件跳过（连续 16 次解码失败跳过，全不可播发通知回待机）、NVS `"home_story"` 读写（每集最多 2 次提交）、`CONFIG_HOME_LOCAL_LOGS` 事件打点与 `self.sdcard.list_tracks` / `play` / `stop` 工具回调。
- Modify: `main/CMakeLists.txt` — 在 `if(CONFIG_WAVESHARE_1_85C_HOME_USB_MSC)` 分支追加 `"home_tf_player.cc"`。
- Modify: `main/mcp_tools.cc` — 在 `McpServer::AddCommonTools()` 中用 `#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC` 调用 `HomeTfPlayer::GetInstance().RegisterMcpTools(*this)`。
- Modify: `main/boards/waveshare/esp32-s3-touch-lcd-1.85c/home_tf_usb_storage.h` 与 `home_tf_usb_storage.cc` — 以 `TINYUSB_MSC_EVENT_MOUNT_COMPLETE(MOUNT_APP)` 为单一本地挂载触发源、`FORMAT_REQUIRED`/`MOUNT_FAILED`/卡初始化失败通知 `OnStorageAbsent()`，在 `TINYUSB_MSC_EVENT_MOUNT_START(MOUNT_APP)` 与 `EnterRomDownloadBoot()` 卸载前调用 `OnBeforeStorageUnmount()`。
- Modify: `scripts/tests/test_home_tf_usb_storage.py` — 新增 `MOUNT_START(APP)` / `EnterRomDownloadBoot` 同步释放 `DIR*`/`FILE*`、`FORMAT_REQUIRED` 置 `Absent`、MCP `list_tracks` 经完整 `McpTool::Call` 二次转义后严格 `<= 8000` 字节、`play/stop` 全错误码与幂等性、损坏跳过状态机与 NVS 写入次数 `<= 2` 次/集的主机回归测试。

Behavior and constraints:
- 流式解码与重采样缓冲总占用 `< 32 KiB`，全程对 `/sdcard` 执行 0 次写入。
- 所有从 `home_tf_player` 后台任务触发的 UI 刷新与待机恢复必须经 `Application::Schedule()` 投递至主任务执行，并使用双宏守卫保护离线接口。
- `list_tracks` 内层 JSON 截断保护线 `<= 5800` 字节（估算转义后总长 `<= 7600` 字节），确保经 `McpTool::Call` 封装后严格 `<= 8000` 字节。

Implementation notes:
- `HomeTfUsbStorage::OnMscStorageEvent` 事件路由关键逻辑：
  ```cpp
  case TINYUSB_MSC_EVENT_MOUNT_START:
      // tinyusb_msc.c 在 msc_storage_unmount() 更新 mount_point 前触发本事件，
      // 此时 mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP 表示即将从本地卸载切往 USB。
      if (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP) {
          HomeTfPlayer::GetInstance().OnBeforeStorageUnmount();
      }
      break;
  case TINYUSB_MSC_EVENT_MOUNT_COMPLETE:
      if (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP) {
          HomeTfPlayer::GetInstance().OnStorageMountedLocal(HOME_TF_MOUNT_POINT);
      } else {
          HomeTfPlayer::GetInstance().OnStorageUsbExposed();
      }
      break;
  case TINYUSB_MSC_EVENT_FORMAT_REQUIRED:
  case TINYUSB_MSC_EVENT_MOUNT_FAILED:
      HomeTfPlayer::GetInstance().OnStorageAbsent();
      break;
  ```
- `OnBeforeStorageUnmount()` 先置中止标志并调用 `AudioService::CancelExternalPlayback()` 解除背压，再在条件变量上等待单工作线程退出目录扫描或文件播放并关闭 `DIR*`/`FILE*`（最长等待 1000 ms，超时记 `ESP_LOGE` 并保持中止锁存，防止死锁 `tusb_task`）。

Acceptance:
- `python3 -m unittest discover -s scripts/tests -p 'test_home_tf_usb_storage.py' -v` 全部通过（退出码 0），且核心模块无任何板卡 `config.h` 依赖。

### T5: `Application` 与 `ApplicationAlerts` HOME 联动、抢占与目标构建

Purpose: 将 `HomeTfPlayer` 完整接入 HOME 应用与低电提醒生命周期（确认语收尾开播、5 秒兜底、统一菜单刷新、播放中单击 BOOT 优先停播、真实唤醒入口 `HandleWakeWordDetectedEvent` 抢占、播中网络波动保护、低电临界提醒无死锁抢占、休眠保护），完成主机集成测试与目标固件构建。

Files:
- Modify: `main/application.h` — 声明 `HomeTryLaunchPendingStory()`、`HomeOpenMenu()`、`HomeRefreshStoryDisplay()`，调整 `HomeCancelInteraction(bool cancel_story = true)` 签名。
- Modify: `main/application.cc` — 在 `StartListeningAudio()`、`HandleStateChangedEvent()`（切回 `Idle`/`Offline` 时保护故事显示并处理待播）、`HandleWakeWordDetectedEvent()`（主语音唤醒入口最前端以 `Wake` 停播）、`WakeWordInvoke()`、`HandleNetworkDisconnectedEvent()`（复用 `HomeOpenMenu()` 同步菜单项且不中断本地故事）与 `CanEnterSleepMode()`（播故事或待播时返回 `false`）接入联动。
- Modify: `main/application_home.cc` — 更新 `HandleHomePrimaryButton()`（菜单未开且 `IsPlaying()` 时优先于 `IsListeningPaused()` 停播回待机不启对话）、`NetworkMenuPressed()` / `HomeOpenMenu()` / `HomeShowMenu()` / `HomeExecuteMenu()`（动态前置 `"听故事"` 或 `"下一集"` + `"停止故事"`、菜单暂停/返回续播恢复状态栏）、`HomeRestoreStandby()`（活跃故事态下保持故事状态栏）、`TickHomeOffline()`（5 秒无确认语兜底启动且自动恢复联网不打断本地故事）、`HomeCancelInteraction(bool cancel_story)` 与 `HomeStartAssetUpdate()` 抢占停播。
- Modify: `main/application_alerts.cc` — 在 `TryStartPendingLocalPrompt(bool before_listening)` 的 `!audio_service_.IsPlaybackIdle()` 门禁之前，当存在可发声的低电临界提醒且 `HomeTfPlayer::GetInstance().IsPlaying()` 时（以双宏守卫保护），先同步调用 `HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Alert)` 解除阻塞。
- Modify: `scripts/tests/test_home_offline_application.py` — 新增会话收尾开播、5 秒兜底、`HandleWakeWordDetectedEvent`（含 `home_async_busy_`）唤醒停播、播放中单击（含监听暂停态）停播、双击监听暂停不停播、播中网络瞬断/自动恢复菜单索引与状态栏保护回归用例。
- Modify: `scripts/tests/test_application_alerts.py` — 新增故事播放中（`IsPlaybackIdle() == false`）低电临界提醒立即抢占停播故事并进入低电播报的回归用例。

Behavior and constraints:
- 不得破坏现有离线模式、网络恢复、按键双击监听暂停、低电提醒去重屏障及本地日志导出契约。
- `HomeTryLaunchPendingStory()` 启动本地故事前必须先关闭在线音频通道、恢复本地待机态（确保关闭上行语音发送且开启 WakeNet + 硬件 AEC），再调用 `CommitPendingPlay()`。

Implementation notes:
- 在线点播会话收尾切入顺序：
  1. `Application::StartListeningAudio()` 在低电提示间隙检查之后、`protocol_->SendStartListening(listening_mode_)` 之前调用 `HomeTryLaunchPendingStory()`；命中待播时直接返回。
  2. `HomeTryLaunchPendingStory()` 内部依次执行：`HomeCancelInteraction(/*cancel_story=*/false)` -> `RetireConversationHealth()` -> `SetDeviceState(kDeviceStateIdle)` -> `HomeRestoreStandby()` -> `HomeTfPlayer::GetInstance().CommitPendingPlay()`。
  3. 手动停听模式回 `Idle` 或 5 秒无确认语时，分别在 `HandleStateChangedEvent(kDeviceStateIdle)` 与 `TickHomeOffline()` 复用 `HomeTryLaunchPendingStory()`。
- 低电临界提醒抢占顺序（`main/application_alerts.cc`）：
  ```cpp
  #if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
  if (!before_listening && idle_gap && low_battery_reminder_.PendingEpisode() != 0 &&
      HomeTfPlayer::GetInstance().IsPlaying()) {
      auto* codec = Board::GetInstance().GetAudioCodec();
      if (codec != nullptr && codec->GetOutputVolumeStatus().volume > 0) {
          HomeTfPlayer::GetInstance().Stop(HomeTfStopReason::Alert);
      }
  }
  #endif
  // 紧接着既有 !audio_service_.IsPlaybackIdle() 门禁检查
  ```

Acceptance:
- `python3 -m unittest discover -s scripts/tests -p 'test_home_offline_application.py' -v`、`test_application_alerts.py` 及 T1~T4 全部主机回归测试通过（退出码 0）。
- 在加载 ESP-IDF `release/v6.1` 环境后于干净构建目录编译 `waveshare/esp32-s3-touch-lcd-1.85c` 的 `config.home-logs.json`（zh-CN）变体通过（退出码 0），镜像适配 `0x3f0000` 槽位、含 `self.sdcard.play` 与中文菜单文案，且未改动 `assets` 分区配置。

## Integration Acceptance

1. **受影响主机测试全绿**：运行 `test_home_tf_story_catalog.py`、`test_home_tf_audio_ingress.py`、`test_local_sound_assets.py`、`test_audio_asset_lifecycle.py`、`test_home_network_menu.py`、`test_home_offline_policy.py`、`test_home_tf_usb_storage.py`、`test_home_offline_application.py`、`test_application_alerts.py`、`test_home_local_log*.py` 与 `test_build.py`，全部退出码为 `0`。
2. **目标变体干净构建与宏隔离核验**：在独立构建目录成功构建 `esp32-s3-touch-lcd-1.85c-home-logs`（zh-CN）并核对镜像字符串、符号与槽位余量；同时核对关闭 `CONFIG_WAVESHARE_1_85C_HOME_USB_MSC` 的常规路径及单开 `USB_MSC` 关闭离线宏路径的编译隔离无回归。
3. **验证边界区分**：上述步骤仅证明主机回归与固件构建通过，不等同于 CI 通过或实机验收；实际烧录（带回滚保护备份）与实机故事播放/热插拔 U 盘验证须在用户明确授权烧录后独立执行并单独报告。

## Decision Boundary

- **契约内可由实现者自行决定**：
  - `home_tf_player` 内部任务栈大小、读缓冲分块大小（在 `4~8 KiB` 区间内且流式解码总工作缓冲 `< 32 KiB`）与模糊匹配分词打分细则（须满足 `title` 精确 > `title` 子串 > `relative_path` 子串 > 分词重叠）。
  - NVS 写入防抖细节与内部辅助函数命名。
- **必须暂停并重新对齐的变化**：
  - 修改任何用户可见交互（如更改播放中单击 BOOT 优先级、更改 3 集/30 分钟集末封顶或 45 分钟单集硬上限、更改 MCP 工具名或 JSON 关键字段）。
  - 改动 3.8 MB `assets` 语音资源分区、修改分区表布局或向 `/sdcard` 写入任何文件。
  - 在核心模块引入对具体板卡类或板卡 `config.h` 的直接依赖，或改动超出本计划声明文件范围的其他公共子系统。
