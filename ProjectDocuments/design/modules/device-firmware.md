# 模块设计：设备固件

> 对应代码：`main/application.*`、`main/device_state_machine.*`、
> `main/audio/`、`main/music/`、`main/notify/`、`main/study/`、
> `main/boards/study-ai/`。
> 实现对照：2026-12-17，固件 `0.1.0.202612172148`。
> 现行更新（2026-12-18）：目标板增加聊天/学习模式持久锁、共享音乐 `media_id` 鉴权与番茄钟暂停/继续；本文旧 URL/旧工具描述仅用于非 M1 兼容板型，现行边界见下方 5.2.1。

## 1. 分层

```
main/main.cc
  └─ Application        主事件循环、协议生命周期、状态机切换
       ├─ DeviceStateMachine   合法状态迁移（纯语音链路状态）
       ├─ AudioService         麦克风/喇叭、AFE、Opus、播放队列
       ├─ Protocol (WebSocket) hello / listen / stt / tts / mcp
       ├─ McpServer            设备工具注册与分发
       ├─ NotifyPlayer         URL 音频流式播放（OGG/Opus）
       ├─ BackgroundMusicPlayer 后端选曲的循环钢琴音乐（OGG/Opus）
       └─ Board                板级：引脚、codec、display、按键（单实例）

StudyController（main/study/）
  ├─ StudyClient        HTTP：队列 / 整页 / 听写队列 / 音频 URL
  ├─ StudyPageSink      面板抽象：ShowPage / SetTimer / ShowStatus
  └─ MCP 工具           self.study.* / self.pomodoro.* / self.music.*
```

规则：核心模块只依赖 `Board` 接口，不引用具体板类；学习功能独立在
`main/study/`，通过 Display、AudioService、MCP 三个既有接口接入。

## 2. 启动顺序

1. `app_main`：初始化 NVS，取 `Application::GetInstance()`。
2. `Application::Initialize()`：
   - 板构造函数在显示和网络启动前调用 `InitializeDeviceProfiles()`（测试固件
     双环境时），再建好 display/codec/按键，并调用
     `StudyController::Initialize(&sink)` + `RegisterMcpTools()`；
   - `SetupUI`、打印 `Firmware <board>/<version>`；
   - `AudioService::Initialize/Start`，打印
     `After board/audio init` 与堆统计；
   - 注册状态机监听、时钟定时器；
   - 注册通用 MCP 工具并打印工具清单（服务端接受工具有上限，超出会被静默丢弃）；
   - `board.StartNetwork()` 异步联网。
3. `Application::Run()`：主任务进入事件循环，处理事件位（网络、唤醒词、VAD、
   状态变化、schedule 队列、播放排空等）。
4. M1 启动进入 `idle` 时按三状态选择一次性问候：未绑定跳过需凭据的 OTA/WebSocket，
   显示二维码并播 `OGG_WELCOME_UNBOUND`；已绑定连接 Agent 失败播
   `OGG_WELCOME_OFFLINE`；连接成功后发送一次 `startup` 请求，由 Agent 生成含时段、
   时间、日期和天气的 TTS。认证连接成功但在 `tts/start` 前关闭，或 15 秒内未收到
   `tts/start` 时，用 `OGG_WELCOME` 做本地兼容兜底而不误报离线；重连不重复问候。
   非 M1 板型仍使用三段本地随机问候。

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
  `study_mode_active_` 标志用于按键路由、状态条与本地娱乐拦截；`CONFIG_STUDY_M1_CORE`
  下该锁持久化到 `study_m1/mode_locked`，Agent 与学习后端完成确认后才解除，
  完成、过期、中止、重连和设备重启都不解锁。
- **安静待命也不新增设备状态**。`Application::sleep_mode_` 是原子布尔标志；
  服务端调用 `self.device.enter_sleep` 后设备回 `idle`、关闭音频通道、停止/清空
  播放与队列，但仍保持本地唤醒引擎运行。待命期间 BOOT/程序化聊天切换被抑制，
  本地唤醒回调清除标志后才重新进入正常唤醒流程。
- `speaking` 状态是服务端推 TTS 音频能被播出的前提；服务端主动说话前必须先发
  `tts/start`（见服务端模块文档）。
- 任何状态变化都会 `clock_ticks_ = 0`、取消延迟聆听（`pending_listening_start_`）。

## 4. 音频链路

架构见 `main/audio/README.md`，要点：

| 环节 | 实现 |
|---|---|
| 输入引擎 | S3/P4/S31 用 `AfeAudioEngine`；小资源芯片用 `LiteAudioEngine` |
| 唤醒 | WakeNet 在 AFE 内；MultiNet 由 `CustomWakeWord` 消费 AFE 输出。`study-epaper-75-simplex` 当前临时使用 MultiNet「你好小布」 |
| 上行 | 16 kHz 单声道 PCM → Opus 编码队列 → 发送队列 |
| 下行 | 解码队列 → 播放队列 → codec |
| 唤醒词缓存 | 最近 2 秒 PCM 放 PSRAM 环形缓冲（64 KB），唤醒后编码上传 |
| URL 播放 | `Application::PlayNotificationUrl()` → `NotifyPlayer` → `OggDemuxer` → 解码 |
| 番茄钟背景乐 | `BackgroundMusicPlayer` HTTP GET 后端 OGG → `OggDemuxer` → 解码队列；单帧流控并循环 |

约束：

- `PlayNotificationUrl` 只在 `idle` 且通知播放器空闲时启动（`notifying` 状态）；
  学习模式中的 TTS 音频不走这条路径，由服务端推进 TTS 队列。
- 背景音乐不进入 `notifying`，也不关闭麦克风/唤醒词；它以高位置 `playback_id`
  标记，以 50% 增益进入同一解码队列。`SetDeviceState()` 在离开 `idle` 时先调用
  `SuspendForSystem()`，`AudioService::SetPlaybackSuppressed()` 丢弃该流已排队的
  解码/播放帧，但保留正在播出的 TTS 帧；回到 `idle` 后从确认播放的下一帧恢复。
- 背景播放器每次只放行一个 Opus 包，等到 `on_playback_progress` 确认后再读下一包，
  因而暂停时最多损失一个 60 ms 输出帧；HTTP 结束后重新 GET 同一 URL 循环。
  曲目 URL/标题只由后端 MCP 参数提供，设备不自行选歌。
- 背景流使用 `AudioStreamPacket.gain_percent` 做逐采样增益；前台 TTS、提示音保持
  100%，不需要在扬声器硬件上做混音。
- 服务端模式下，听写词音频由服务端推进 TTS 队列，设备当普通客户端。
- 唤醒词检测在聆听时默认关闭（`CONFIG_WAKE_WORD_DETECTION_IN_LISTENING` 未开）。
- 唤醒引擎选择是内存大头：MultiNet 比 WakeNet 多约 45 KB 内部 RAM，详见
  `design/wake-word-design.md`。
- 安静待命关闭的是服务端上行与语音通道，不是 AFE/本地唤醒器；这样服务端会话
  已释放，设备仍能离线检测「你好小布」并在命中后重新连接。

## 5. 学习控制器（StudyController）

单例，一个固定队列 + 一个 worker 任务（`study`，栈 6144）。

### 5.1 命令

| 命令 | 动作 |
|---|---|
| `kReloadQueue` | 拉 `/api/eink/queue?limit=20`，索引归零并显示第一页 |
| `kNext` / `kPrev` | 循环翻页（队列空时触发重载） |
| `kToggleAnswer` | 题目/答案页切换 |
| `kPlayAudio` | 播当前条目的预生成音频（旧设备端听写遗留） |
| `kStartPomodoro` / `kStopPomodoro` / `kPomodoroTick` | 番茄钟；开始时可带后端曲目 URL/标题，归零或停止时一并停乐；状态条每分钟（局刷）或 5 分钟（全刷）更新 |
| `kStudyShowPage` | 服务端给定 URL → 拉 48,000 字节 → 刷屏（带 ETag/304） |
| `kStudyStatusText` | 状态条短文本（`CN 3/25`、`M 2/5 A`），空串清除 |
| `kApplyTextScale` | 校验并持久化五档字号；切换时清除旧字号页面缓存并刷新当前学习页 |
| 听写本地命令（`kDictation*`） | 设备端听写会话；当前未注册为 MCP 工具 |

命令消息用固定大小结构体过队列，`text` 内联 257 字节——队列按字节拷贝，
不能放 `std::string`（会留下悬空指针）。

### 5.2 MCP 工具

#### 5.2.1 `CONFIG_STUDY_M1_CORE` 当前工具

| 工具 | 语义 | 约束 |
|---|---|---|
| `self.study.show_page` | 按 `page_id` 请求 Agent 页面并推屏 | 不接受 URL；`allow_partial` 仅用于允许局部刷新的听写提示 |
| `self.study.play_dictation_audio` | 按 `audio_id` 请求 Agent 听写音频 | 只接受不透明 ID 与 `rate=normal` |
| `self.study.status_text` | 状态条短文本 | 最长 32 |
| `self.study.set_mode` | 写入/解除学习模式锁 | `active=true` 立即停止音乐和番茄钟；只有 `false` 可解锁 |
| `self.study.status` | 返回“聊天模式/学习模式锁定中”与学习状态 | 非阻塞快照，供 Agent 重启/重连恢复模式 |
| `self.screen.set_text_scale` | 设置五档学习页字号并刷新当前页 | 持久化到 `display/text_scale`；切换前清除旧字号页面缓存 |
| `self.pomodoro.start/pause/resume/stop` | 番茄钟确定性控制 | 学习锁期间拒绝 start/resume；pause 不改变剩余时间 |
| `self.music.next` | 按不透明 `media_id` 播放共享音乐 | 只接受 `med_`+32 位小写十六进制；同源 `/device/v1/media/{id}` 且携带 `Device-Id`/`Authorization` |
| `self.music.pause/resume/stop` | 暂停/继续/停止共享音乐 | 学习锁期间拒绝 resume；stop 不结束番茄钟 |

设备启动默认聊天模式；NVS 中存在 `mode_locked=true` 时启动即保持学习锁。BOOT 在学习锁
期间消费为学习按键，不打开通用聊天。共享音乐收到 401/403/404 等不可恢复响应会停止播放
并清播放器凭据；临时网络错误、408/409/425/429 和 5xx 保留凭据并按 2 秒间隔重试。

#### 5.2.2 旧兼容板型工具

下表仅由非 `CONFIG_STUDY_M1_CORE` 兼容路径注册；目标 M1 板不再暴露任意 URL 工具。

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
| `self.pomodoro.start` | 专注计时 1–120 分钟；可选 `music_url`、`music_title` | 有 URL 时立即交给背景播放器 |
| `self.pomodoro.stop` | 停止计时和背景音乐 | 同时退出当前聆听回合 |
| `self.music.next` | 换成后端给定 URL 的曲目并循环 | URL 必填，设备不决定下一首 |
| `self.music.stop/pause/resume` | 停止/暂停/恢复背景音乐 | `stop` 不结束番茄钟 |
| `self.music.status` | 返回 `state/title/url/error` JSON | 重连后供后端核对 |
| `self.device.enter_sleep` | 进入静音待命：停通知/解码、清队列、关语音通道，保持本地唤醒 | 通用 MCP 工具；服务端静音闸门直接调用 |

服务端看到的完整清单还包含通用工具（`self.get_device_status`、
`self.audio_speaker.set_volume`、`self.device.enter_sleep` 等）；本板
`self.get_device_status` 的 `screen` 对象增加 `text_scale`，音量允许 0%～100%。
数量以启动时
`LogToolInventory` 和实际 `tools/list` 为准；音乐相关新增 5 个 `self.music.*`
工具。

字号控制与持久缓存：

- 合法值为 `xsmall / small / default / large / xlarge`，默认 `default`，保存在
  NVS `display/text_scale`，重启后继续使用；
- 字号变化时先清除 `study_data` 中的页面缓存，再保存新字号并重新请求当前页，
  避免断网或异常重启后把旧字号帧当作新字号显示；
- 页面请求通过 `?text_scale=` 交给 Agent/后端重渲染；后端缓存、ETag 均按字号隔离，
  放不下时回退到可读字号或明确拒绝，不截断内容。

### 5.3 静音待命控制

```text
服务端 ASR：「小安，安静」
  → MCP self.device.enter_sleep {}
  → Application::EnterSleepMode()（Schedule 到主任务）
  → sleep_mode_ = true；回 idle；停止通知/解码并清上下行队列
  → CloseAudioChannel()；LOW_POWER；EnableWakeWordDetection(true)

本地 MultiNet：「你好小安」
  → HandleWakeWordDetectedEvent()
  → sleep_mode_ = false → BeginWakeWordInvoke() → 重连并开始聆听
```

这里的“睡眠”是静音待命而非 CPU deep sleep：后者会停止 AFE/MultiNet，设备就
无法继续听本地唤醒词。睡眠入口只由后端工具调用，设备不维护学习/睡眠会话状态。

### 5.4 按键路由

只有 `study-tft-18` 有额外按键逻辑：学习模式中 BOOT 键等价于说「下一个」，
通过 `ReportStudyKey()` 发一条合成 `listen/detect` 文本：
`{"type":"listen","state":"detect","text":"下一个"}`。
它和服务端 ASR 文本走同一个闸门，因此学习模式未开启时会被同样拒绝。
墨水屏两块板只有 BOOT 键（配网/切对话），翻页靠语音。

### 5.5 测试固件 dev / prod 双环境

`study-s3-epaper75-simplex` 的当前测试配置启用
`CONFIG_STUDY_M1_ENV_SWITCH=y`，用于单台实验终端在 `prod`
（`192.168.1.66:18000`）和 `dev`（`192.168.1.66:18100`）间切换。该能力默认
关闭，只供开发验证，不是学生功能，也不允许语音、MCP 或模型修改环境。

- `m1_device_config.h` 在 `study_m1` NVS 分别保存 `env`、两个 origin、两个
  `device_id/token` 和 `cache_env`；旧固定 key 首次升级迁入 prod profile；
- `StudyController::Initialize()` 在加载缓存前比较 `env` 与 `cache_env`。失配时
  先撤销持久 `cache_epoch`、清事件 outbox 和页面缓存，全部成功后才写新标记；
  清理失败保持不可信，下次启动继续 fail-closed；
- 当前运行环境在启动时固定；串口切换只写下一启动环境的 `env` 并重启，重启前
  不切换凭据和业务源站，避免并发请求混用两个环境；
- 扫码批准只保存当前环境凭据；长按 BOOT 只清当前环境身份和本地 M1 状态，另一
  环境绑定、Wi-Fi 和 `env` 保持不变；本地状态由下次启动的 fail-closed 清理
  完成；
- OTA 地址由当前 Agent origin 生成；页面、音频和 WebSocket 跟随当前环境；
- 状态条在 `x620..792 / y440..476` 保留区显示 `DEV`/`PROD`，计时器缩为 2 倍
  字号并右移，电池仍从 `x742` 开始；
- 目标板注册 UART `env [status|dev|prod]`，状态输出不包含 token；
  `scripts/switch_study_environment.ps1` 是对应的 Windows 操作入口；
- 正式生产固件必须关闭 `CONFIG_STUDY_M1_ENV_SWITCH`，不携带 dev origin 或切换
  命令；测试镜像不得混入生产发布。

完整 NVS 表、切换时序、缓存隔离、生产门禁和真机清单见
[`docs/study-m1-environment-switching-zh.md`](../../../docs/study-m1-environment-switching-zh.md)。

## 6. 网络与协议

| 项 | 说明 |
|---|---|
| OTA | 启动时 POST 当前 Agent 的 `/xiaozhi/ota/`，拿固件版本与 WebSocket 地址；M1 origin 由环境 profile 决定，非 M1 旧路径才使用 `wifi.ota_url` |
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
| `study-s3-epaper75-simplex` | 同款面板 | INMP441 + MAX98357A，两路 I2S（MIC 移至 GPIO47/21/1） | 与上者只差 BUSY：GPIO7（功放 DIN 占用）→ GPIO14；当前用 MultiNet 唤醒「你好小布」 |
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
- 静音待命/“你好小布”构建 `0.1.0.202612172127` 实测加载
  `Model 0: fst`、`Model 1: mn7_cn`，唯一活动命令 `ni hao xiao bu`；
  `After AFE create` 为 `free=167887 min=7784 largest=98304`。`min=7784` 仍偏低，
  连续长时间听写、Wi-Fi 高负载和待命唤醒率必须继续真机观察。
- 构建默认开启 `CONFIG_ESP_TASK_WDT_PANIC`，让看门狗重启前打印任务栈。

## 9. 测试与验证

| 层 | 手段 |
|---|---|
| 构建链 | `python3 -m unittest discover -s scripts/tests -v` |
| Agent 网关 | `xiaoan-agent` 的 M1 网关、WebSocket 与假后端测试 |
| 协议链路 | `xiaoan-agent` 的假设备/协议回归测试 |
| 终端双环境 | C++ 环境/缓存失配宿主测试、Python 静态契约、ESP-IDF 目标构建；真机切换清单单独验收 |
| 真机 | 串口日志、`scripts/serial_capture.ps1`、共享盘日志 |

静音待命链路已通过服务端闸门/实时假设备测试与 COM7 启动验证；真机仍需完成
「小布，安静 → BOOT 无效 → 你好小布恢复」的完整语音闭环。

番茄钟/音乐相关已通过旧路径假设备参数验证；M1 模式锁、`media_id` 判定、
`ShouldKeepStudyModeLock` 和分区测试已补充自动化覆盖，但仍需 ESP-IDF 目标构建与真机
确认音乐听感、背景音量、麦克风回授、学习锁重启持久化、401/403/404 停播与 15 分钟以上
连续运行。
