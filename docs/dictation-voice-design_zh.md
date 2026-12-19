# 语音控制听写：方案设计

目标：孩子用语音控制语文/英语听写——设备念词、孩子写、说"下一个"，结束时把结果回传后端。

## 1. 后端现状（已实测）

| 能力 | 接口 | 实测结果 |
|---|---|---|
| 词书/计划配置 | `GET /api/vocab/settings` | `{dailyLimit:25, englishMode:"zh_to_en", textbooks:{chinese:151, english:208}}` |
| 训练计划 | `GET /api/vocab/training-plan?subject=chinese&textbookId=151` | `dueReviewCount:34, todayNewCount:0, activeReviewCount:49` |
| 听写队列（新词） | `GET /api/vocab/dictation?subject=chinese&scope=new` | **items 为空**（今天没有新词） |
| 听写队列（复习） | `GET /api/vocab/dictation?subject=...&scope=review&status=active` | 语文 34 条、英语 26 条，字段见下 |
| 提交结果 | `POST /api/vocab/reviews` | `{"reviews":[{"itemId":123,"result":"correct"}]}` |
| 音频清单 | `GET /vocab-audio/manifest.json` | `{"version":1,"zh":{汉字:hash},"en":{单词:hash}}`，更新前 zh 395 / en 197；2026-12-12 后端补齐后 en 3197 |
| 音频文件 | `GET /vocab-audio/{zh,en}/{hash}.mp3` | MP3，需 GET（HEAD 返回 405） |

听写条目结构（两科共用）：

```json
// 语文，mode=pinyin_to_hanzi
{"itemId":1,"termId":1,"listType":"会写","prompt":"lè","answer":"勒","detail":"lè","meaning":""}
{"itemId":2,"listType":"词语","prompt":"róu měi","answer":"柔美","detail":"róu měi"}

// 英语，mode=zh_to_en
{"itemId":9,"listType":"单词","prompt":"限. 一个、一件","answer":"a/an","detail":"/ə/, /ən/","meaning":"限. 一个、一件"}
```

要点：
- **两科都带 `answer`**，判分和答案核对都靠它（不能显示给孩子）。
- 语文的 `prompt` 是拼音，英语的 `prompt` 是中文释义。
- 音频清单**按词条文本索引**（语文用汉字、英语用英文词），且**不是全量覆盖**。

## 2. 为什么不能直接照搬前端的做法

前端"没音频就用浏览器 SpeechSynthesis 本地朗读"——ESP32 上没有这个能力。所以设备侧必须二选一：自己解 MP3，或者让服务端念。

`esp_audio_codec` 里**确实自带 MP3 解码器**（`esp_mp3_dec.h`），但当前固件没有任何 MP3 播放通路：现有播放只支持 Opus（聊天 TTS）和 OGG/Opus（`NotifyPlayer` 播通知）。

## 3. 三种音频方案

| | 方案 | 固件改动 | 发音准确度 | 备注 |
|---|---|---|---|---|
| **C** | 后端把音频**转成 OGG/Opus** 同路径暴露 | **极小**：复用现有 `Application::PlayNotificationUrl()` | 高（原始录音转码，无异读） | 推荐：一次转码换 700 个文件，设备零解码工作 |
| A | 设备直接播 MP3 | 中：HTTP → `esp_mp3_dec` → 重采样 → 输出队列（约 1–2 天） | 高 | 后端不用改 |
| B | 全部走服务端 TTS（EdgeTTS） | **零** | 低：多音字（勒/了）、`a/an` 这类词会读错 | 今天就能跑，只适合先验证交互 |

**推荐 C**：后端加一步 `ffmpeg -i x.mp3 -c:a libopus x.ogg`（或请求时实时转码 + 缓存），设备沿用已验证的 OGG 播放通路。这样"发音准"和"改动小"可以同时拿到。

## 4. 会话放在哪：服务端插件

放服务端而不是设备，理由：

- 队列、答案、判分、提交都在服务端，设备不接触答案（防作弊）；
- 换设备（TFT / 墨水屏 / E1001）不用改逻辑；
- 服务端能直接调后端接口，不要设备中转。

设备只保留两个能力：**播一段 URL 音频**、**显示进度**。

## 5. 数据流

```
孩子："开始语文听写"
  └─▶ LLM 调 dictation_start(subject=chinese)
        ├─ GET /api/vocab/dictation?subject=chinese&scope=review&status=active
        ├─ 载入 manifest，给每条算好音频 URL（有则用，无则标记 tts）
        └─ 播报"开始语文听写，共 25 个词"
              └─▶ 通过 device MCP 调 self.study.play_audio(url)   ← 需扩展为接受任意 URL
                    └─ 设备拉取 OGG → 现有 NotifyPlayer 播放

孩子："下一个" / "再读一遍" / "这个错了" / "结束听写"
  └─▶ dictation_next / dictation_repeat / dictation_mark / dictation_finish
        └─ 结束时 POST /api/vocab/reviews
```

## 6. 工具清单（服务端插件，`get_homework` 同款机制）

| 工具 | 作用 |
|---|---|
| `dictation_start(subject, scope=review)` | 拉队列、初始化会话、播报总数、读第一个词 |
| `dictation_next()` | 下一个词（播音频） |
| `dictation_repeat()` | 重读当前词 |
| `dictation_skip()` | 跳过，记为跳过（不提交） |
| `dictation_mark(result)` | 标记当前词 correct/incorrect |
| `dictation_finish()` | 结束并 POST 结果，播报统计 |
| `dictation_status()` | 当前进度（"第 3/25 个"） |

## 7. 判分：三种可选（**2026-12-12 定：家长网页勾选，设备不做**）

当前不实现自动判分：家长在学习后端的网页上勾选结果，设备与服务端不接
`POST /api/vocab/reviews`。下表保留为首版方案时的取舍记录，后续若要做口述判分
再从这里接。

| 方式 | 语文 | 英语 | 自动化 | 体验 |
|---|---|---|---|---|
| **自评** | 孩子说"这个错了" | 同左 | 半自动 | 简单，依赖自觉 |
| **口述判分** | 不适用（听写要求写汉字） | 孩子说出/拼出单词，ASR 比对 `answer` | 全自动 | 适合英语；语文仍是自评 |
| **只记完成** | 全部记 correct | 全部记 correct | 全自动 | 数据失真，不建议 |

建议：**语文自评 + 英语口述判分**，两者都落到同一个 `dictation_mark` 接口。

## 8. 几个必须注意的实现细节

1. **答案不能上屏**：TFT 只显示"语文 3/25"和拼音/释义，绝不显示 `answer`。
2. **预取音频**：每读一个词才去拉文件会有 0.3–0.8 秒延迟，可以在播放当前词时预取下一个。
3. **多音字**：语文必须用后端预生成音频；TTS 念"勒"很可能读成 lēi。
4. **覆盖不全的回退**：manifest 里没有的词，回退到 TTS 念；并在日志里记下来，方便后端补音频。
5. **会话超时**：孩子中途走开，会话要能自动结束并丢弃，避免堆积。
6. **和现有 MCP 工具的分工**：`self.study.*`（设备端）保留翻页/番茄钟；听写全部走服务端 `dictation_*`，避免两套状态互相打架。

## 9. 已确认的方案（2026-12-08）

| 决策点 | 结论 |
|---|---|
| 音频 | **C：后端把 MP3 转成 OGG/Opus**，设备复用现有通知播放通路 |
| 判分 | **暂不做正确性判定**，只负责把词读出来、按顺序推进 |
| 范围 | 复习队列与今日新词**都支持，由语音指定** |
| 每轮词数 | **固定 25 个**（后端 settings 的 dailyLimit） |

因此本轮实现范围收窄为：

- 服务端插件 `dictation_*`：拉队列、维护索引、下发播放指令、播报进度
- 设备：`self.study.play_audio(url)` 支持任意 URL（复用 OGG 播放）
- **不调用** `POST /api/vocab/reviews`

> 副作用要明确：不提交结果 ⇒ 后端复习间隔不会推进，这些词会一直停在"到期"，
> 下次听写仍是同一批。等判分方案定了再补提交。

## 10. 最终落地（与本文计划的差异）

实际实现没有走 §10 原计划的 `/vocab-audio/ogg/...` 静态清单，而是：

1. 后端直接提供 `GET /api/eink/audio?subject=&id=`，按 `itemId` 返回现成的
   **OGG/Opus 单声道 24 kHz**（`main/study/study_client.cc` 的 `DictationAudioUrl`）；
2. 音频由**服务端** `study_mode.py` 下载，经 `pydub` 按设备采样率重采样后推进
   TTS 队列，设备不直接拉 URL；
3. `dictation_*` 这套工具名没有采用，逻辑合并进服务端闸门 `study_mode.py`
   （`_start_dictation` / `_play_word` / `handle_study_command` 内的
   `DICTATION_COMMANDS` 匹配）；
4. 未覆盖的词仍然只提示"这个词暂时没有读音，请先看屏幕上的题面"，没有做 TTS 兜底。

## 11. 备选与暂缓项

- 判分方式（自评 / 英语口述判分 / 结束集中批改）：暂缓。
- 音频方案 A（设备解 MP3）、B（纯 TTS）：作为备选保留。
