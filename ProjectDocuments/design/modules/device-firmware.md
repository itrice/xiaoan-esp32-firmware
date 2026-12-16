# 模块设计：设备固件

> 对应代码：`main/application.*`、`main/device_state_machine.*`、
> `main/audio/`、`main/study/`、`main/boards/study-ai/`。
> 实现对照：2026-12-11，仓库提交 `b2a856f`。

## 1. 分层

```
main/main.cc
  └─ Application        主事件循环、协议生命周期、状态机切换
       ├─ DeviceStateMachine   合法状态迁移（纯语音链路状态）
       ├─ AudioService         麦克风/喇叭、AFE、Opus、播放队列
       ├─ Protocol (WebSocket) hello / listen / stt / tts / mcp
       ├─ McpServer            设备工具注册与分发
       ├─ NotifyPlayer         URL 音频流式播放（OGG/Opus）
       └─ Board                板级：引脚、codec、display、按键（单实例）

StudyController（main/study/）
  ├─ StudyClient        HTTP：队列 / 整页 / 听写队列 / 音频 URL
  ├─ StudyPageSink      面板抽象：ShowPage / SetTimer / ShowStatus
  └─ MCP 工具           self.study.* 与 self.pomodoro.*
```

规则：核心模块只依赖 `Board` 接口，不引用具体板类；学习功能独立在
`main/study/`，通过 Display、AudioService、MCP 三个既有接口接入。

## 2. 启动顺序

1. `app_main`：初始化 NVS，取 `Application::GetInstance()`。
2. `Application::Initialize()`：
   - 板构造函数已建好 display/codec/按键，并调用
     `StudyController::Initialize(&sink)` + `RegisterMcpTools()`；
   - `SetupUI`、打印 `Firmware <board>/<version>`；
   - `AudioService::Initialize/Start`，打印
     `After board/audio init` 与堆统计；
   - 注册状态机监听、时钟定时器；
   - 注册通用 MCP 工具并打印工具清单（服务端接受工具有上限，超出会被静默丢弃）；
   - `board.StartNetwork()` 异步联网。
3. `Application::Run()`：主任务进入事件循环，处理事件位（网络、唤醒词、VAD、
   状态变化、schedule 队列、播放排空等）。

**线程约定**（`AGENTS.md` 硬规则）：

- 主循环/音频任务不能被阻塞；耗时工作在专用任务或 `Schedule()` 回调里。
- 回调和 MCP 工具可能在别的任务执行；修改应用状态要 `Application::Schedule()`
  或事件位。
- `StudyController` 的公开方法都只入队，真正的 HTTP/刷屏在 `study` worker 任务。

## 3. 设备状态机

`main/device_state.h` 的状态：`unknown / starting / wifi_configuring / idle /
connecting / listening / speaking / notifying / upgrading / activating /
audio_testing / fatal_error`。

迁移集中在 `DeviceStateMachine::IsValidTransition()`，非法迁移只打
`Invalid state transition` 日志。典型路径：

```
starting → activating → idle
idle → connecting → listening → speaking → listening/idle
idle → notifying → idle          （URL 音频播放）
idle → upgrading → idle/activating
```

注意：

- **学习模式不新增设备状态**。服务端会话状态在 `study_mode.py`，设备只有
  `study_mode_active_` 标志用于按键路由与状态条。
- `speaking` 状态是服务端推 TTS 音频能被播出的前提；服务端主动说话前必须先发
  `tts/start`（见服务端模块文档）。
- 任何状态变化都会 `clock_ticks_ = 0`、取消延迟聆听（`pending_listening_start_`）。

## 4. 音频链路

架构见 `main/audio/README.md`，要点：

| 环节 | 实现 |
|---|---|
| 输入引擎 | S3/P4/S31 用 `AfeAudioEngine`；小资源芯片用 `LiteAudioEngine` |
| 唤醒 | WakeNet 在 AFE 内；MultiNet 由 `CustomWakeWord` 消费 AFE 输出 |
| 上行 | 16 kHz 单声道 PCM → Opus 编码队列 → 发送队列 |
| 下行 | 解码队列 → 播放队列 → codec |
| 唤醒词缓存 | 最近 2 秒 PCM 放 PSRAM 环形缓冲（64 KB），唤醒后编码上传 |
| URL 播放 | `Application::PlayNotificationUrl()` → `NotifyPlayer` → `OggDemuxer` → 解码 |

约束：

- `PlayNotificationUrl` 只在 `idle` 且通知播放器空闲时启动（`notifying` 状态）；
  学习模式中的 TTS 音频不走这条路径，由服务端推进 TTS 队列。
- 服务端模式下，听写词音频由服务端推进 TTS 队列，设备当普通客户端。
- 唤醒词检测在聆听时默认关闭（`CONFIG_WAKE_WORD_DETECTION_IN_LISTENING` 未开）。
- 唤醒引擎选择是内存大头：MultiNet 比 WakeNet 多约 45 KB 内部 RAM，详见
  `design/wake-word-design.md`。

## 5. 学习控制器（StudyController）

单例，一个固定队列 + 一个 worker 任务（`study`，栈 6144）。

### 5.1 命令

| 命令 | 动作 |
|---|---|
| `kReloadQueue` | 拉 `/api/eink/queue?limit=20`，索引归零并显示第一页 |
| `kNext` / `kPrev` | 循环翻页（队列空时触发重载） |
| `kToggleAnswer` | 题目/答案页切换 |
| `kPlayAudio` | 播当前条目的预生成音频（旧设备端听写遗留） |
| `kStartPomodoro` / `kStopPomodoro` / `kPomodoroTick` | 番茄钟；无局刷时每 5 分钟重画，局刷时每分钟 |
| `kStudyShowPage` | 服务端给定 URL → 拉 48,000 字节 → 刷屏（带 ETag/304） |
| `kStudyStatusText` | 状态条短文本（`CN 3/25`、`M 2/5 A`），空串清除 |
| 听写本地命令（`kDictation*`） | 设备端听写会话；当前未注册为 MCP 工具 |

命令消息用固定大小结构体过队列，`text` 内联 257 字节——队列按字节拷贝，
不能放 `std::string`（会留下悬空指针）。

### 5.2 MCP 工具

| 工具 | 语义 | 备注 |
|---|---|---|
| `self.study.next/prev/toggle_answer` | 翻页/看答案 | 聊天模式也能用 |
| `self.study.play_audio` | 播当前词音频 | 旧设备端听写遗留 |
| `self.study.reload` | 重拉队列 | |
| `self.study.set_backend` | 改后端地址写 NVS（`study/base_url`） | 只接受 http(s) |
| `self.study.status` | 返回当前题号/学科/答案页/番茄钟 | 非阻塞快照 |
| `self.study.show_page` | 服务端推整页 | 仅接受 http(s) 或 `/api/` |
| `self.study.status_text` | 状态条文本 | 最长 32 |
| `self.study.set_mode` | 学习模式开关 | 影响 TFT 按键路由 |
| `self.study.stop` | 退出学习模式并清状态条 | 让模型有真实工具可调，避免念工具名 |
| `self.pomodoro.start/stop` | 专注计时 1–120 分钟 | |

服务端看到的完整清单还包含通用工具（`self.get_device_status`、
`self.audio_speaker.set_volume`、`self.screen.set_brightness/theme`），共 17 个。

### 5.3 按键路由

只有 `study-tft-18` 有额外按键逻辑：学习模式中 BOOT 键等价于说「下一个」，
通过 `ReportStudyKey()` 发一条合成 `listen/detect` 文本：
`{"type":"listen","state":"detect","text":"下一个"}`。
它和服务端 ASR 文本走同一个闸门，因此学习模式未开启时会被同样拒绝。
墨水屏两块板只有 BOOT 键（配网/切对话），翻页靠语音。

## 6. 网络与协议

| 项 | 说明 |
|---|---|
| OTA | 启动时 POST `/xiaozhi/ota/`，拿固件版本与 WebSocket 地址；NVS `wifi.ota_url` 优先 |
| WebSocket | `/xiaozhi/v1/`；hello 上报板型、版本、能力（mcp、aec、glyph_push 等） |
| 上行 | 音频帧、`listen/start|stop`、`abort`、`mcp` 结果、学习按键文本 |
| 下行 | 音频帧、`stt`、`tts`（start/sentence_start/stop）、`mcp` 请求、`alert`、`system` |

`stt` 文本只用于屏幕显示和日志（学习命令匹配已在服务端完成）；设备不解析
语音命令。改协议语义要同时验证 WebSocket 与 MQTT/UDP（本项目的部署只用
WebSocket）。

## 7. 板级变体

| 板 | 显示 | 音频 | 特殊点 |
|---|---|---|---|
| `study-s3-epaper75` | UC8179 7.5" 800×480，四线 SPI | INMP441 + MAX98357A 共用 I2S 时钟 | 状态条画在 x620..792 / y440..476，后端必须留白 |
| `study-s3-epaper75-simplex` | 同款面板 | INMP441 + MAX98357A，两路 I2S（MIC 移至 GPIO47/21/1） | 与上者只差 BUSY：GPIO7（功放 DIN 占用）→ GPIO14 |
| `reterminal-e1001` | 同款面板，Seeed 固定引脚 | 板载 PDM 麦（需 GPIO38 拉高）+ 外接 I2S 功放 | 32MB Flash，分区 `partitions/v2/32m.csv`；烧录带 `--flash-size 32MB` |
| `study-s3-tft18` | ST7735 128×160 | 两路 I2S（simplex） | 不画整页，只弹 `3/17 Q` 状态提示 |

新增板级要同时改 `config.json`、`main/Kconfig.projbuild`、`main/CMakeLists.txt`、
板目录与 README（见 `docs/custom-board_zh.md`）。板身份影响 OTA，不能改已有板的
`type`/引脚。

## 8. 内存与稳定性要点

- 整页缓冲 48,000 字节优先放 PSRAM；墨水屏驱动另有 3 个 48 KB 帧缓冲（PSRAM）。
- 内部 RAM 是稀缺资源：唤醒引擎、AFE、Wi-Fi 收包都在抢。
  一旦 `minimal sram` 低于约 8 KB，Wi-Fi `esf_buf` 会回退 PSRAM 并在不可缓存
  上下文访问，触发 `Cache error`。
- 启动日志里要核对：
  - `After board/audio init` 后的 `free sram / minimal sram`；
  - `Before AFE create / After AFE create` 的 `free / min / largest`；
  - `Model 0: …` 是否是要用的唤醒模型。
- 构建默认开启 `CONFIG_ESP_TASK_WDT_PANIC`，让看门狗重启前打印任务栈。

## 9. 测试与验证

| 层 | 手段 |
|---|---|
| 构建链 | `python3 -m unittest discover -s scripts/tests -v` |
| 服务端闸门 | `deploy/local/xiaozhi-server/tools/study_gate_sim.py`（假 conn + 真后端） |
| 协议链路 | `deploy/local/xiaozhi-server/tools/fake_device_test.py`（假设备 WS） |
| 真机 | 串口日志、`scripts/serial_capture.ps1`、共享盘日志 |

编译通过不等于硬件验证；屏幕时序、局刷、麦克风增益、功放供电必须真机确认。
