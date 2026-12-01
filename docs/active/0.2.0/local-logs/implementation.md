# HOME 日志实现与设备迁移边界

0.2.0 使用独立变体 `esp32-s3-touch-lcd-1.85c-home-logs`，配置为板卡目录下
`config.home-logs.json`。硬件 `type` 保持 `esp32-s3-touch-lcd-1.85c`，
与 CMake 读取的硬件配置及固件上报一致；独立的 `build.name` 区分日志变体的 OTA 身份。
原 `config.home.json` 和公共分区表保持原布局。

新表为 `partitions/home/16m-logs.csv`：NVS、otadata、phy、两个应用槽地址及大小保留，
assets 从 `0x800000` 开始占 7MiB，logs 从 `0xf00000` 开始占 1MiB。
资源生成器从所选分区表读取容量，固件下载资源也按实际 assets 分区大小校验。
新固件遇到旧分区布局时禁用持久日志，不自行迁移或清空设备。

## 设备迁移

本次代码实施不包含烧录、擦除或分区迁移。实际迁移必须另行授权，并依次：

1. 读取设备真实分区、活动应用槽、固件与资源信息。
2. 备份分区表、NVS、OTA 元数据、共享资源和受影响的 Flash 区域，记录校验摘要。
3. 确认资源包小于 7MiB，并与新应用的语言、模型和资源索引兼容。
4. 明确两个 OTA 槽的兼容固件安排后，才能写新分区表及必要固件、资源。
5. 仅在原末尾资源内容已备份且确认不再引用后，才初始化专属 logs 区域。
6. 启动核对绑定、Wi-Fi、中文、小妹妹模型和资源，再验证日志重启与串口导出。

切回旧应用不会恢复共享分区表或资源。旧固件可能仍按旧容量更新资源；因此不能把
普通双 OTA 回退当作布局迁移的完整回退。完整恢复应使用事前备份，保留用户配置。
不得在新旧布局不匹配时使用旧的整片合并镜像覆盖设备。

## 记录语义

只从选定调用点记录事件，不接管全部 `ESP_LOG`，不保存原始麦克风音频、配网参数、
令牌或原始协议包。识别文字标记为 `recognition_text/server_stt`；AI 下发文字标记为
`assistant_text/server`。这些文字可能识别错误，也不能证明声音已经完整播出。

`tts_start_received`、`tts_stop_received` 仅代表收到服务端播放信号；
`playback_output_started` 代表首个 PCM 成功交给驱动，保留原交互、通道和播放代次；
`playback_queue_drained` 表示音频队列排空，没有绑定交互时使用交互号 0，
不能将取消造成的排空当作完整播出。取消和打断另记事件，结合上述事实判断截断。

离线记录使用启动编号和单调时长。当前 OTA 的时间包含本地偏移，未经 UTC 语义验证，
日志接入不将它标成可靠绝对时间，也不回填历史日期。

## 存储与导出契约

- 独立 raw data 分区，子类型 `0x40`，严格检查地址 `0xf00000`、大小 1MiB 及未加密属性。
- 16 个 64KiB 段；只淘汰完整最旧段，不按日期删除。CRC 校验及提交头保护完整记录，
  坏尾保留有效前缀并封段。未知非空介质或无法恢复时停记并报告，不自动格式化。
- 生产队列 32 条，文本上限 512 UTF-8 字节，超长截断并计数；写入由低优先级后台任务执行。
  断电可丢失尚在队列或写入中的尾部；写入失败不占用音频任务等待时间。
- 每条记录含 `boot`、`monotonic_us`、`unix_ms`（未知为 null）、`interaction`、`source`、`type`、`text`。
  启动编号为随机 64 位标识，不解释成递增启动次数。关联编号须与启动编号共同使用。
- 导出由后台复制一致的完整记录快照至 PSRAM，再用 USB Serial/JTAG 发送；发送不锁住存储轮转。
  内存不足、超时、损坏或传输校验失败会报错，导出不清空设备日志。
- 帧协议为 `@HOMELOG BEGIN/DATA/END`，带传输编号、偏移、长度及 CRC32。
  DATA 每帧最多 64 字节十六进制数据；宿主验证全部帧、整体 CRC 和 UTF-8 JSONL 后才替换输出文件。
  普通串口日志不属于导出数据；若帧被混写损坏，导出失败后可重试。
- 丢弃、截断、写入失败、坏尾、无效段、导出失败计数随导出头提供。
  统计为本次启动计数；成功写入的缺口与恢复事件可保留在历史日志。

构建（只生成文件，不写设备）：

```sh
source /home/yangyang/esp/activate-xiaozhi.sh
python3 scripts/build.py waveshare/esp32-s3-touch-lcd-1.85c \
  --config config.home-logs.json --name esp32-s3-touch-lcd-1.85c-home-logs \
  --language zh-CN --wake-word wn9_nihaoxiaozhi_tts
python3 scripts/build_home_girl_assets.py
```

设备完成获授权的迁移后，关闭串口 monitor，用持有 pyserial 的 IDF Python 环境运行：

```sh
python3 scripts/export_home_logs.py --port /dev/ttyACM0 --output home-logs.jsonl
# Windows 将端口改为实际的 COM 编号；需连接板上原生 USB Serial/JTAG 口。
```

导出文件含儿童对话文字，按个人资料保管；不应加入源码提交或公开发布包。
当前没有日志清空命令，导出与设备重启都不会清空已提交记录。
