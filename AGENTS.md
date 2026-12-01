# AGENTS.md

## 项目与家用范围

小智是基于 ESP-IDF 的 C/C++ 语音助手固件，每次构建只选择一个板卡实现。
优先使用 ESP-IDF `release/v6.1`，最低支持 v6.0.1，不支持 IDF 5.x。
本分支面向学龄前儿童的陪伴伙伴“果果的小妹妹”，唤醒词为“你好小妹妹”。
默认设备：微雪 ESP32-S3-Touch-LCD-1.85C Rev2.0 HOME，中文，原装 3.7V／1000mAh 电池。
当前基线：[0.1.0](docs/baselines/0.1.0.md)。下次开发事项：[0.2.0](docs/active/0.2.0/release.md)。

## 代码结构

- `main/application.*` 与 `application_home.cc`：主事件循环、协议生命周期及 HOME 行为。
- `main/device_state_machine.*`：运行状态的合法转换。
- `main/boards/common/`：Board 接口及可复用的硬件、网络辅助代码。
- `main/boards/**/`：板卡专属引脚、初始化及变体。
- `main/audio/`：编解码器、任务、引擎、唤醒词和队列，详见 `main/audio/README.md`。
- `main/protocols/` 与 `home_network_service.*`：传输协议及有界的 HOME 网络恢复任务。
- `main/display/` 与 `main/led/`：可复用的界面实现；`main/mcp_server.*`：设备工具及分发。
- `main/Kconfig.projbuild`、`main/CMakeLists.txt`、`scripts/build.py`：功能与构建选择。

修改前先阅读最接近的现有实现。改动放在职责所属的最小层级，板卡专属代码不进入核心模块。

## 必须遵守的规则

- 保留无关工作区改动，不默认提交或清理仅换行符变化的文件。
- 每次构建必须且只能通过 `DECLARE_BOARD(...)` 导出一个板卡工厂。
- 不为适配其他硬件修改现有板卡引脚；应新增唯一命名的板卡或变体，并使用正确的 OTA 身份。
- 核心代码依赖 Board 接口，不依赖具体板卡类或板卡 `config.h`。
- 摄像头、背光、显示屏、LED、电池等能力均视为可选。
- 通过 `Application::SetDeviceState()` 和状态机修改运行状态。
- 回调可能运行在主任务之外；应用状态修改应通过 `Application::Schedule()` 或事件位调度。
- 不阻塞主事件循环或音频任务；使用有界队列，避免在音频路径中反复分配大块内存。
- 共享消息语义放在 Protocol 中；修改共享契约时验证 WebSocket 和 MQTT/UDP 两条路径。
- 校验网络输入，保持 cJSON 所有权正确，拒绝过期会话或操作的回调。
- NVS 键和分区布局是持久化契约，变更时必须设计兼容与迁移方式。
- 通过 Kconfig 或组件规则保护芯片专属功能，不假定所有目标都有 PSRAM 或 S3/P4 资源。
- 不手改生成文件或第三方输出：`build/`、`releases/`、`managed_components/`、`components/`、
  `sdkconfig*`、`main/assets/lang_config.h`、生成的语言内容或 mmap 头文件。
- 按构建目录隔离生成内容，不让一种板卡或语言的构建覆盖另一种构建的输入。
- 只用仓库 `.clang-format` 格式化本次修改的 C/C++ 文件，避免无关的批量格式化。
- 如实报告未知的电池、时间或模型状态；粗略电压档位不能证明电量百分比或充电状态。
- 不记录密码、API 密钥或令牌；未经明确要求，不新增儿童原始录音功能。

## HOME 注意事项

- 个人标签使用 `guoguo-vX.Y.Z`，与上游 PROJECT_VER 分开记录，不移动已有标签。
- 烧录或迁移分区前，备份受影响的数据并核对固件、资源兼容性。
  OTA 槽不备份共享资源、NVS 或日志；保留设备绑定和 Wi-Fi 配置。

## 板卡与配置

选择链路：`config.json` → `scripts/build.py` → Kconfig → CMake → 板卡源码与 `config.h`。
新增板卡或变体时，更新链路中所有相关环节，确保身份唯一，芯片、Flash、分区及板卡文档正确。
只能有一个 DECLARE_BOARD，具体遵循 `docs/custom-board.md`。

## 常用命令

先加载目标 IDF 环境；项目通过 mise 固定 Python 3.12，并检查 `idf.py --version`。
构建脚本会修改本地 sdkconfig 和构建状态，不要假定仍选择着上一次的目标。

```sh
source /path/to/esp-idf/export.sh
python3 scripts/build.py --list-boards
python3 scripts/build.py waveshare/esp32-s3-touch-lcd-1.85c --config config.home.json --name esp32-s3-touch-lcd-1.85c-home --language zh-CN --wake-word wn9_nihaoxiaozhi_tts
python3 -m unittest discover -s scripts/tests -p '<affected-test-file>.py' -v
clang-format -i <touched-files>
clang-format --dry-run -Werror <touched-files>
```

## 验证要求

- 优先运行受影响的主机测试，并构建用户实际使用的 HOME 变体。完整主机测试命令为
  `python3 -m unittest discover -s scripts/tests -v`，但不在每次修改时自动全量运行。
- 不默认运行全板卡、全语言矩阵。公共模块改动先说明实际影响，再补充代表性板卡构建；
  适合用针对性主机测试覆盖的边界，优先通过主机测试验证。
- 仅涉及板卡的改动，需要构建对应目标，并实测受影响的硬件。
- 修改共享协议行为时，验证两种传输路径。
- 音频改动验证采集、播放、唤醒／VAD、打断、重连及适用的 AEC 模式。
- 界面或资源改动按实际影响检查无屏、OLED、LVGL 路径及分区容量。
- HOME 构建需核对所选语言、实际镜像字符串、资源包及对应模型列表。
- 分别报告主机测试、构建、串口启动、设备／端到端测试和用户验收，不混为一谈，也不把本地结果说成 CI 通过。

## 权威文档

- 概览与 SDK：`README.md`；板卡指南：`docs/custom-board.md`；音频：`main/audio/README.md`。
- 代码风格：`docs/code_style.md`；协议：`docs/websocket.md`、`docs/mqtt-udp.md`、`docs/mcp-protocol.md`。
- CI 参考矩阵：`.github/workflows/build.yml`；HOME 版本记录见上方链接。
详细或经常变化的内容放在对应文档中；只有子系统确实需要专门规则时，才新增嵌套 AGENTS。
