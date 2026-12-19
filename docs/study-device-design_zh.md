# 学生学习助手固件设计（study-epaper-75）

> **2026-12-17 更新**：当前实现已增加通用 MCP 工具
> `self.device.enter_sleep`、静音待命标志和本地 MultiNet「你好小布」唤醒；
> 学习/番茄钟背景音乐等细节也已有变更。本文是早期总设计，当前模块契约以
> `ProjectDocuments/design/modules/device-firmware.md` 和
> `ProjectDocuments/design/wake-word-design.md` 为准。

本文记录基于 xiaozhi-esp32 开发“学生学习助手”设备的设计决策、模块划分与后端契约。
面向实现，不替代 `docs/custom-board_zh.md` 的板级教程。

## 1. 目标

一块放在书桌上的墨水屏学习终端：

- 屏幕显示数学题、语文生字词、英语单词（由学习后端排版成整页位图）。
- 语音控制翻题、切换学科、开始/结束听写、启动番茄钟。
- 听写时通过喇叭播放后端预生成的单词/词语音频。
- 能与设备进行语音对话（ASR/LLM/TTS 走自建 xiaozhi 服务端）。

## 2. 已确定的决策

| 决策点 | 结论 | 原因 |
|---|---|---|
| 硬件 | 通用 ESP32-S3 N16R8 开发板 + 屏直连 | 面包板引脚充裕，好接音频；XIAO+EE04 底板引脚基本被屏占满 |
| 供电 | 插电为主，电池应急 | 语音需要常驻麦克风与常连 Wi-Fi，纯电池不可行 |
| 排版 | 内容后端渲染整页，状态本地叠加 | 复用已验证的服务端渲染管线；设备零中文字库 |
| 语音 | 自建 xiaozhi-esp32-server | 数据不出内网，学习内容与语音都在自己手里 |
| 听写音频 | 后端预生成 OGG/Opus | 发音稳定、可离线缓存；仓库已有 OggDemuxer 可解码 |

## 3. 架构

```
                     ┌──────────────────────────────┐
   学习后端 :3000 ───▶│ StudyClient (HTTP)            │  队列/整页位图/音频 URL
   (题库·生字·单词)   │  ├─ GET /api/eink/queue       │
                     │  ├─ GET /api/eink/page        │
                     │  └─ GET /api/study/audio      │
                     └──────────────┬───────────────┘
                                    │ 1bpp 48000B / Opus
                     ┌──────────────▼───────────────┐
                     │ StudyController              │  当前学科/题目/模式/番茄钟
                     └───┬───────────────┬──────────┘
                         │               │
        ┌────────────────▼───┐   ┌───────▼────────────┐
        │ Epaper75Display    │   │ AudioService       │
        │  整页 + 状态条     │   │  预生成音频播放    │
        └────────────────────┘   └────────────────────┘

                     ┌──────────────────────────────┐
   语音 "下一题" ────▶│ Application/Protocol (既有)   │
                     │  ▼                            │
                     │ MCP tools: study.*           │──▶ StudyController
                     └──────────────────────────────┘
```

关键取舍：**语音不直接操作屏幕**。语音链路只触发 MCP 工具，由 `StudyController`
改状态，再决定是拉新页面还是只更新状态条。这样协议层、显示层互不耦合。

## 4. 模块与落点

| 模块 | 位置 | 状态 |
|---|---|---|
| 板级（引脚、按键、音频、屏） | `main/boards/study-ai/study-s3-epaper75/` | 已完成 |
| UC8179 驱动 + 状态条 | `main/display/epd_display/epd_display_75.*` | 已完成 |
| 内容客户端（HTTP/ETag 缓存） | `main/study/study_client.*` | 已完成 |
| 会话状态机（学科/题目/听写/番茄钟） | `main/study/study_controller.*` | 已完成 |
| MCP 工具（`self.study.*`） | 同上，`RegisterMcpTools()` | 已完成 |
| 预生成音频播放 | 复用 `NotifyPlayer` + `Application::PlayNotificationUrl()` | 已完成 |
| 番茄钟背景钢琴音乐 | `main/music/background_music_player.*` + 后端 `/music/pomodoro/` 曲库 | 已完成 |

原则（见 `AGENTS.md`）：不改核心语义，板级只做硬件；学习功能独立成目录，通过
`Display`、`AudioService`、`MCP` 三个既有接口接入。

### 4.1 MCP 工具

| 工具 | 作用 |
|---|---|
| `self.study.next` | 下一题 |
| `self.study.prev` | 上一题 |
| `self.study.toggle_answer` | 题目/答案页切换 |
| `self.study.play_audio` | 播放当前单词/词语的预生成音频 |
| `self.study.status` | 返回当前题号、学科、答案页状态、番茄钟剩余 |
| `self.study.reload` | 立即重新拉取队列 |
| `self.study.set_backend` | 改后端地址并写入 NVS（`study/base_url`） |
| `self.pomodoro.start` | 开始 1~120 分钟计时；可携带后端选择的 `music_url`/`music_title` |
| `self.pomodoro.stop` | 同时结束计时和背景音乐 |
| `self.music.next` | 换到后端指定的下一首 URL 并循环 |
| `self.music.stop` / `pause` / `resume` | 只控制背景音乐，`stop` 不结束计时 |
| `self.music.status` | 返回播放状态、标题、URL 与错误信息 |

语音链路只触发这些工具，由 `StudyController` 改状态并决定是否拉新页面。
所有工具只入队、不阻塞：网络与推屏都在 `study` 任务里完成。

### 4.2 后端地址

默认 `http://192.168.1.66:3000`，可在运行时改写并持久化到 NVS（命名空间
`study`，键 `base_url`）：`StudyClient::GetInstance().SetBaseUrl(url)`。
页面与列表请求都是明文 HTTP，局域网内够用；要上 HTTPS 需要另外配置证书。

### 4.3 两个板级变体

| 变体 | 目录 | 用途 |
|---|---|---|
| `study-epaper-75` | `main/boards/study-ai/study-s3-epaper75/` | 面包板自制：7.5 寸 UC8179 + INMP441 + MAX98357A |
| `study-tft-18` | `main/boards/study-ai/study-s3-tft18/` | 1.8 寸 128×160 ST7735 过渡验证 |
| `reterminal-e1001` | `main/boards/study-ai/reterminal-e1001/` | Seeed reTerminal E1001 成品机（32MB Flash、板载 PDM 麦克风、外接功放） |

三者共用 `study/` 全部逻辑，只替换 `StudyPageSink` 与引脚。TFT 版无法显示 800×480
整页，因此不画页面，只用一个 `3/17 Q` 的短提示反馈加载结果，页面仍照常下载以验证
HTTP/ETag 链路。

>`build/` 同一时间只保留最后一次构建的变体；切换变体需要重新构建。三个一起构建并
>分别存档用：
>
>```powershell
>.\scripts\build_study_firmware.ps1
>```
>
>产物落在 `dist/<board>.bin`（例如 `dist/reterminal-e1001.bin`）。

## 5. 后端契约

### 5.1 已上线的接口（2026-12-07 实测）

后端：`http://192.168.1.66:3000/api/eink`

`GET /api/eink/queue?limit=20` 实际返回（注意字段与早期文档样例不同）：

```json
{"count":17,"items":[{"id":32,"index":1,"hasPhoto":false,"partCount":1,
  "kp":"百分数的认识与应用（一）"}],"updatedAt":"2026-12-07T15:40:10.640Z"}
```

| 字段 | 设备用法 |
|---|---|
| `id`（数字） | 拼页面地址：`/api/eink/page?id=32&mode=question` |
| `index` | 题号顺序（旧字段 `seq` 也兼容） |
| `kp` | 知识点，作为 `title` 上报（旧字段 `title` 也兼容） |
| `hasPhoto` / `partCount` | 目前只记录，不参与逻辑；`partCount>1` 不需要 `part` 参数 |

`GET /api/eink/page?id=&mode=question|answer`：

- 响应体**正好 48000 字节**，`Content-Type: application/octet-stream`，实测通过。
- 响应头带 `ETag`（带引号的 64 位十六进制）。把该值原样回传
  `If-None-Match` 可得到 **304**，设备已据此做同页刷新免下载。
- `mode` 之外的参数（如 `part`）被忽略，同一题返回同一份内容。
- 设备状态条保留区：`x 620..792, y 440..476` 必须留白。

`GET /api/eink/preview?id=&mode=` 返回 800×480 PNG，可用于核对版面。

### 5.2 听写音频（已实现）

```
GET /api/eink/audio?id=<id>&subject=<subject>
→ 200 audio/ogg, 单声道 Opus, 24 kHz
```

2026-12-12 后端补齐音频后该接口可用（`/api/eink/audio?subject=chinese&id=1`
返回 `audio/ogg`）。设备不自己拉这个 URL：听写由服务端 `study_mode.py` 下载后
推进 TTS 管线；设备端的 `self.study.play_audio` 保留给"播放当前题面音频"。

### 5.3 新增（可选）：语音动作

若希望大模型知道“现在屏幕上是什么”，设备侧 MCP 工具会返回当前题目摘要，不需要
后端额外接口。

## 6. 实施顺序

1. **点亮屏幕**（当前）：板级 + 驱动，上电能刷白、能推一张测试图。
2. **接内容**：`StudyClient` 拉队列与整页，按键翻页，ETag 缓存。
3. **接语音**：部署 xiaozhi-esp32-server，改 `CONFIG_OTA_URL`，跑通对话。
4. **接 MCP**：`study.next` / `study.answer` / `study.dictation` / `pomodoro.*`。
5. **听写音频**：下载 + 播放 + 缓存。
6. **电源**：电池采样与低电提示，可选深睡策略。

## 7. 已知限制

- 全刷约 3 秒。`study-s3-epaper75-simplex` 已启用局刷：词汇页按脏矩形局刷，
  首页/数学页强制整刷，每 15 次局刷强制整刷；长期残影边界仍需观察。
- 设备端不排中文，任何需要中文的内容都必须由后端出图。
- 首次上电若屏幕全黑或全白不刷新，优先怀疑 BUSY 极性与面板供电。
- 听写音频不做本地缓存（服务端每词下载后推送）；网络抖动时需重说"再读一遍"。
- 番茄钟音乐由后端 URL 在线拉取，不在设备落盘缓存；网络不可达时播放器重试。
- 后端不可达时 30 秒自动重试拉队列，但没有离线页面缓存，断网期间屏幕保持上一页。

## 8. 验证

- 编译：`python scripts/build.py study-ai/study-s3-epaper75 --language zh-CN --wake-word nihaoxiaozhi`
  - 2026-12-07 用 ESP-IDF `release/v6.1`（v6.1.1-753）实测通过：
    `merged-binary.bin` 9.51 MB、`xiaozhi.bin` 2.02 MB、assets 1.51 MB。
  - 编译期只暴露过一个真实问题：状态条时间的 `snprintf` 目标缓冲太小，
    `-Werror=format-truncation` 报错；已改为 20 字节。
  - 本机 `export.ps1` 会回退到不存在的 IDF 5.3，改用 `scripts/activate_idf.ps1`。
- 构建链自检：`python scripts/build.py --list-boards` 应出现 `study-ai/study-s3-epaper75`。
- 后端联调：`python scripts/study_backend_mock.py --port 3000`，已验证
  队列 200、整页正好 48000 字节、`If-None-Match` 返回 304。
- 硬件冒烟见板级 `README.md`。**编译通过不等于硬件验证**：屏幕时序、BUSY 极性、
  局刷反色、麦克风增益都只能在真机上确认。
