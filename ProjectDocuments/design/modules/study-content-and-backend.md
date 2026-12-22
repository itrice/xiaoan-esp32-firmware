# 模块设计：学习内容与学习后端契约（历史方案）

> **架构更新**：旧 `xiaozhi-server` 已下线。M1 设备只连接 `xiaoan-agent`，
> 页面与音频使用不透明 ID 由 Agent 代理；本文下面的设备直连后端与端口说明仅用于
> 记录旧版实现。

## 1. 角色

```
ESP32 StudyClient ──HTTP──▶ 学习后端 :3000 ──队列/整页/音频
xiaozhi-server 闸门 ─HTTP──▶ 学习后端 :3000 ──听写词/数学 bundle
xiaozhi-server get_homework ─▶ 学习后端 /api/home/summary
```

设备与服务端都直连后端，互不中转。后端地址在两处配置：

- 设备：`main/study/study_client.cc` 的 `kDefaultBaseUrl`，运行期可用 NVS
  `study/base_url` 覆盖（`self.study.set_backend`）；
- 服务端：环境变量 `STUDY_API_BASE`。

## 2. 接口清单

| 用途 | 路径 | 消费方 |
|---|---|---|
| 错题队列 | `GET /api/eink/queue?limit=20` | 设备 |
| 整页位图 | `GET /api/eink/page?id=&mode=question\|answer` | 设备 |
| 听写队列（新词） | `GET /api/vocab/dictation?subject=chinese\|english&scope=new` | 设备旧路径 / 服务端兜底补齐 |
| 今日到期复习 | `GET /api/vocab/review/today?subject=` | 服务端（优先） |
| 听写词音频 | `GET /api/eink/audio?subject=&id=` | 服务端（OGG/Opus 单声道 24 kHz） |
| 数学队列 | `GET /api/eink/bundle`（`playlist[]`，取 `subject=math`） | 服务端 |
| 作业汇总 | `GET /api/home/summary` | `get_homework` 插件 |
| 词音频清单（旧方案） | `GET /vocab-audio/manifest.json` | 未采用（见 §5） |

## 3. 队列与整页

`GET /api/eink/queue?limit=N` 实测返回：

```json
{"count":17,"items":[{"id":32,"index":1,"hasPhoto":false,"partCount":1,
  "kp":"百分数的认识与应用（一）"}],"updatedAt":"2026-12-07T15:40:10.640Z"}
```

设备字段映射（`StudyClient::FetchQueue`）：

| 后端字段 | 设备字段 | 说明 |
|---|---|---|
| `id`（数字或字符串） | `StudyItem.id` | 拼页面地址 |
| `index`（兼容旧 `seq`） | `seq` | 顺序 |
| `kp`（兼容旧 `title`） | `title` | 知识点 |
| `hasPhoto` / `partCount` | 只记录 | 不参与逻辑 |
| 可选 `questionUrl/answerUrl` | URL 覆盖 | 缺省用 `/api/eink/page?id=&mode=` |

`GET /api/eink/page`：

- 响应体**正好 48,000 字节**，`Content-Type: application/octet-stream`；
- 带引号的 `ETag`；原样回传 `If-None-Match` 得 **304**；
- 设备侧规则：只有“同一 URL 且本地帧仍是那一页”才允许 304 直接复用；
  换页时若收到 304 会无条件重拉一次。
- 状态条保留区 `x 620..792, y 440..476` 必须由后端留白。

## 4. 听写队列与音频

### 4.1 服务端取词顺序

1. `GET /api/vocab/review/today?subject=`（今日到期优先）；
2. 不足上限（默认 25）再补 `GET /api/vocab/dictation?subject=&scope=new`；
3. 按 `itemId` 去重；
4. 两路都失败且没有任何词 → 播“现在拿不到听写内容，请稍后再试”；
   队列为空 → 播“今天没有要听写的词”。

条目结构（实测）：

```json
// 语文：prompt 是拼音
{"itemId":1,"termId":1,"listType":"会写","prompt":"lè","answer":"勒","detail":"lè"}
// 英语：prompt 是中文释义
{"itemId":9,"listType":"单词","prompt":"限. 一个、一件","answer":"a/an"}
```

**`answer` 字段存在但不使用、不显示、不下发屏幕。** 服务端只取
`itemId / prompt / listType`。

### 4.2 音频

- 路径：`/api/eink/audio?subject=&id=`；
- 格式要求：**OGG 容器、Opus 编码、单声道、24 kHz**——设备与服务端
  `pydub` 都按此处理；后端实际文件是 48 kHz，服务端经
  `audio_to_opus_data_stream(..., sample_rate=conn.sample_rate)` 重采样后才下发；
- 覆盖：2026-12-12 后端补齐后，英语到期队列 25/25、新词队列 27/27 都有音频
  （`/vocab-audio/manifest.json` 英语词条 197 → 3197），语文 25/25、17/17；
- 缺失（404/超时）时当前实现是记日志并跳过播放，不阻断整个会话；
- 设备直接播放 URL 的通路是 `NotifyPlayer`（旧设备端听写），服务端模式下由服务端
  下载后推进 TTS 队列，设备不直接拉音频。

### 4.3 题面覆盖（已知缺口）

题面 URL 来自 `/api/eink/bundle` 的 chinese/english 列表，而那份列表**只含今日到期
词**；服务端队列还会补新词。到期数少于每日上限时，补进来的新词没有题面：
英语 `/api/eink/vocab/page` 返回 400 `EINK_VOCAB_INDEX_OUT_OF_RANGE`，语文返回
“今天没有到期字词”占位帧。`_push_word_page()` 在这种情况下不推页，只保留状态条。
2026-12-12 当天到期数恰好够，未触发；修法（后端扩展 page 覆盖整条听写队列，或
服务端只按 bundle 里的词做听写）见问题记录。

### 4.4 未采用的旧方案

`docs/dictation-voice-design_zh.md` 讨论过设备直接播 MP3 或按 manifest 拼音频。
最终结论是后端输出 OGG/Opus、服务端做会话，设备零解码工作；manifest 方案保留为
备选记录，不在当前代码路径里。

## 5. 数学 bundle

`GET /api/eink/bundle` 返回按学科的播放列表：

```json
{"playlist":[{"subject":"math","items":[{"questionUrl":"...","answerUrl":"..."}]}]}
```

服务端取 `subject == "math"` 的 items，逐题用 `self.study.show_page` 推到设备。
题干排版、分页全部由后端完成；设备只显示 800×480 位图。

## 6. 作业汇总与 `get_homework`

`GET /api/home/summary` 一次返回三科待办与今日完成：

```json
{"date":"2026-12-08",
 "tasks":{"chinese":{"due":34,"deferred":9,"reviewedToday":15},
          "english":{"due":26,"deferred":1,"reviewedToday":26},
          "math":{"due":19,"total":22,"mastered":14}}}
```

插件把数字拼成一句话，用 `Action.RESPONSE` **直接送 TTS**，不经模型改写，
保证数字准确。细节见 `design/modules/homework-tool.md`。

## 7. 错误与重试

| 场景 | 行为 |
|---|---|
| 设备拉队列失败 | 日志 `study backend unreachable`，30 秒后自动重试；也可语音 `self.study.reload` |
| 设备整页失败 | 状态条 `page error` / `net error`，保留上一页 |
| 设备整页 409 / 长度不是 48,000 | 视为失败，不刷屏 |
| 服务端取词失败 | 播中文兜底句，结束本次进入 |
| 服务端取音频失败 | 记日志、跳过该词，继续会话 |
| 后端地址迁移 | 设备 NVS 覆盖 + 服务端环境变量，两处都要改 |

## 8. 变更注意

- 后端返回字段是**兼容读取**（`seq|index`、`title|kp`、snake/camel URL）；
  新增字段不影响设备，删字段要同步 `study_client.cc`。
- 页面字节数是硬约束：改成别的分辨率必须同时改 `kPageBytes`、
  墨水屏驱动、状态条坐标与后端渲染。
- 听写条目去掉 `answer` 不影响设备；但服务端若以后做判分，需要它留在服务端。
- 所有接口目前是明文 HTTP、局域网访问；没有鉴权。上公网前要另外设计。
