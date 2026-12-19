# 模块设计：服务端学习模式闸门

> 对应代码：`deploy/local/xiaozhi-server/study_mode.py`、
> `receiveAudioHandle.py`、`http_server.py` 与 `pomodoro_music/`；k3s 等价闸门
> 文件在 `deploy/k3s/xiaozhi-server/patches/`。
> 两份逻辑相同，差异只在环境变量默认值（见 §7）。

## 1. 要解决的问题

学习期间不能让大模型参与：

- 模型会寒暄、会编词表、会把工具名念出来（曾出现 `self_study_stop{}`）；
- 任何话语都会触发一轮 ASR → LLM → TTS，输出不可控、也白花钱；
- 孩子说“今天天气怎么样”，设备不该回答。

因此闸门卡在 **ASR 文本 → 大模型** 之间：命中学习命令由闸门自己执行，
未命中的学习期间输入直接丢弃/限流提醒，**模型完全不运行**。

## 2. 接入点

`receiveAudioHandle.py` 是上游同名文件的补丁版。它在 `startToChat()` 里插入：

```python
from core.handle.study_mode import handle_study_command as _study_gate
if await _study_gate(conn, actual_text):
    return
```

- 返回 `True` 表示这句话已被学习模式消费，不再进入意图识别/聊天。
- 上游的 `handle_user_intent` / `conn.chat` 在不同镜像签名不同（旧镜像没有
  `speaker` 参数）。补丁用 `inspect.signature` 判断后再传，避免 `TypeError`
  导致整条 WebSocket 被关闭（设备表现为“显示聆听中，说话没反应”）。
- 设备按键上报的合成文本也走这里（`{"type":"listen","state":"detect","text":"下一个"}`），
  因此按键和语音受同一套规则约束。

## 3. 状态机

每个连接对象上有：

| 字段 | 含义 |
|---|---|
| `study_state` | `chat | menu | dictation | math` |
| `study_subject` | `chinese / english / math` |
| `study_items` | 当前队列（听写词或数学题） |
| `study_index` | 当前下标 |
| `study_showing_answer` | 数学是否在看答案 |
| `study_token` | 会话代号，切词/结束时自增，用于取消旧播放任务 |
| `study_last_active` | 最近一次命令时间，供看门狗 |
| `study_last_remind` | 最近一次“请专心”提醒时间，限流用 |
| `study_task` / `study_watchdog` | 播放任务与看门狗任务 |
| `pomodoro_music_index` | 当前后端曲目在 `POMODORO_TRACKS` 中的下标，切歌时递增取模 |

```
chat ──「开始学习/进入学习模式/我要学习/开始上课」──▶ menu（30 秒无响应自动回 chat）
chat ──「开始语文听写 / 开始英语听写 / 开始数学作业」──▶ dictation / math
menu ──「语文/英语/数学」──▶ dictation / math
menu ──「结束学习」──▶ chat（菜单可退出，不困住孩子）
dictation / math ──「听写结束/写完了/完成作业」或「结束学习」──▶ chat
dictation / math ── 180 秒无命令（看门狗）──▶ chat
```

进入学习模式时调用设备 `self.study.set_mode {active:true}`；退出时
`set_mode {active:false}`、清空状态条并把屏幕推回 `/api/eink/dashboard`。
「小布，安静」不推首页，而是走静默待命路径：重置服务端会话并调用
`self.device.enter_sleep`，由设备关闭语音通道、静音并保留本地唤醒检测。

## 4. 命令白名单

匹配前先归一化：去标点/空白、全角转半角、转小写；再用**子串包含匹配**
（“好的下一个”也算命中）。每类命令配 2–3 种说法。

| 状态 | 命令 | 动作 |
|---|---|---|
| menu | 语文/中文/生字/字词；英语/英文/english/单词；数学/算术/错题/做题 | 直接进入对应科目 |
| menu | 结束学习/退出学习/不学了 | 回 chat |
| menu | 其他 | 重复提示“现在只支持语文听写、英语听写和数学作业，你想做哪一个？” |
| dictation | 下一个 / 下一条 / 下一个词 | 下一词；已是最后一个则结束 |
| dictation | 上一个 / 上一条 | 上一词（下限 0） |
| dictation | 再播放一遍 / 再读一遍 / 再说一遍 / 重复 | 重播当前词 |
| dictation | 听写完成 / 听写结束 / 写完了 / 完成听写 / 不听了 | 在最后一题时随机播完成表扬；未到最后一题时随机播中性收尾语 |
| dictation | 退出学习 / 结束学习 / 退出 | 结束并随机播中性收尾语，不把未完成说成完成 |
| dictation | 其他 | 15 秒限流提醒“现在是学习时间，请专心听写”，**不进 LLM** |
| math | 下一题 / 下一张 / 下一道 | 下一题；最后一题则结束 |
| math | 上一题 / 上一张 | 上一题 |
| math | 看答案 / 显示答案 / 答案 | 推 answerUrl，状态 `A` |
| math | 看题目 / 回到题目 / 题目 | 推 questionUrl，状态 `Q` |
| math | 完成作业 / 作业完成 / 做完了 / 结束作业 | 在最后一题时随机播完成表扬；否则随机播中性收尾语 |
| math | 其他 | 15 秒限流提醒“现在是学习时间，请专心做作业” |

聊天状态下说「结束学习」也由闸门直接应答（“好的，休息一下吧”），
不交给模型——否则模型会把它当工具名念出来。

### 4.1 全局首页、番茄钟与音乐命令

这些命令在 `state == menu/dictation/math/chat` 之前判断，不进入大模型，也不发送
TTS；设备执行 MCP 工具后自行退出聆听并恢复空闲状态。

| 命令类别 | 识别示例 | 后端动作 |
|---|---|---|
| 回首页 | 显示主页 / 回到主页 / 显示首页 | 结束当前学习回合，`self.study.show_page {url:"/api/eink/dashboard"}` |
| 番茄钟开始 | 开始番茄钟 / 开始35分钟番茄钟 / 开始专注 | 选 `POMODORO_TRACKS[pomodoro_music_index]`，调 `self.pomodoro.start {minutes,music_url,music_title}` |
| 番茄钟停止 | 停止番茄钟 / 结束番茄钟 / 结束专注 | `self.pomodoro.stop`，设备同时停计时和音乐 |
| 换一首 | 下一首 / 换一首 / 切歌 | 后端下标 `+1 mod 3`，调 `self.music.next {url,title}` |
| 停止音乐 | 停止播放 / 停止音乐 / 关闭音乐 | `self.music.stop`；倒计时继续 |
| 暂停/继续 | 暂停音乐 / 暂停播放；继续播放 / 恢复音乐 | `self.music.pause` / `self.music.resume` |
| 安静待命 | 小布，安静 / 小布请安静 / 请小布安静 | 递增 `study_token`、取消播放/看门狗并重置会话；发 `set_mode:false`、清状态条并调 `self.device.enter_sleep`，不播报、不推首页 |

曲目表固定在后端常量中（当前为 3 首 Ogg Opus：晨光、微风、书页）；设备收到的
参数已经包含 URL 和标题，设备端没有“下一首”选择算法。固定命令不调用
`_speak_text`，避免回答语音与背景音乐争抢扬声器。

安静待命是完整的会话边界：服务端先 `_reset_state()`，所以下次连接不会沿用
旧听写/数学状态；设备收到睡眠工具后停止解码与播放、清空上下行队列并关闭
WebSocket 会话。待命期间只有设备本地 MultiNet 唤醒词「你好小布」能重新打开
通道，服务端不需要也不应该保存睡眠状态。

## 5. 听写播放时序（关键）

```
_download_word(subject, id)
  └─ GET {STUDY_API_BASE}/api/eink/audio?subject=&id=    → 临时 .ogg
_duration_seconds(path)  → pydub 估算时长，失败按 1.2 秒

_begin_speech(conn):
  新 sentence_id；client_abort=False；client_is_speaking=True
  tts_audio_first_sentence=True
  await send_tts_message(conn, "start")     ← 设备进入 speaking 的前提

FIRST(ACTION)  → 重置句子
MIDDLE(FILE) × REPEAT_TIMES，每遍之间 sleep(duration + GAP_SECONDS)
LAST(ACTION)   → sendAudioMessage 会发 tts/stop，设备回到聆听
```

必须遵守的顺序与原因：

1. **先 `tts/start` 再投音频**。设备只在 `speaking` 状态接收音频；不发 start，
   服务端推来的音频会被固件丢弃，屏幕停在“聆听中”。
2. **文本/文件必须走 MIDDLE**。`SentenceType.FIRST` 只重置状态；FIRST 携带的
   TEXT/FILE 会被 `tts_text_priority_thread` 的 FIRST 分支吞掉。
3. **设备工具调用必须 fire-and-forget**（`_fire_device_tool` →
   `asyncio.create_task`，保留任务引用）。闸门跑在连接收包协程里；如果在这里
   `await call_mcp_tool`，设备返回的 MCP 结果排在同一死锁链后面，永远处理不到，
   只能等 30 秒超时。
4. 设备工具名要 sanitize（`self.study.show_page` 在 MCPClient 内是
   `self_study_show_page`），调用前用 `sanitize_tool_name` 并检查
   `client.has_tool()`。

## 6. 数学模式

- 队列来自 `GET /api/eink/bundle`，取 `playlist[].subject == "math"` 的 items。
- 每题通过 `self.study.show_page {url}` 推整页（questionUrl / answerUrl），
  同时 `self.study.status_text {text:"M 3/5 Q"}`。
- 设备端 `StudyController` 带 ETag：同 URL 第二次请求用 `If-None-Match`，
  304 时不重刷；不同 URL 绝不复用 ETag。

## 7. 参数与环境变量

| 变量 | 本地 Docker | k3s 补丁默认 | 作用 |
|---|---|---|---|
| `STUDY_API_BASE` | `http://192.168.1.66:3000` | `http://192.168.1.66:3000` | 学习后端 |
| `STUDY_REPEAT_TIMES` | `2`（compose 覆盖） | `2`（补丁默认，2026-12-12 起与本地一致） | 每词朗读遍数 |
| `STUDY_GAP_SECONDS` | `2` | `2` | 两遍之间的静音间隔 |
| `STUDY_IDLE_SECONDS` | `180` | `180` | 无命令自动结束 |
| `STUDY_MAX_ITEMS` | `25` | `25` | 每轮词数上限 |
| `STUDY_MCP_TIMEOUT` | `8` | `8` | 调用设备工具的超时 |
| `STUDY_MEDIA_BASE_URL` | `http://192.168.1.111:8003` | 同默认 | 拼出后端曲目 URL；k3s 部署必须改成设备可达的服务地址 |
| `MENU_TIMEOUT_SECONDS` | `30`（常量） | `30` | 菜单等待科目 |

> 两份文件现已同步（内容一致）；部署时仍以环境变量为准，改文件后要
> 同步部署（本机重启容器 / k3s 更新 ConfigMap 并滚动重启）。

## 8. 部署与验证

本机 Docker：文件以 bind mount 覆盖进容器。只改 `study_mode.py` 时可
`docker restart xiaozhi-server-local`；改 `docker-compose.yml` 的挂载后必须
`docker compose -f deploy/local/xiaozhi-server/docker-compose.yml up -d --force-recreate`，
否则新增的 HTTP 路由和曲库不会进入容器。

曲库在独立目录 `deploy/local/xiaozhi-server/pomodoro_music/`，只读挂到
`/opt/xiaozhi-esp32-server/pomodoro_music`；`http_server.py` 以
`/music/pomodoro/` 前缀提供静态 GET。它不占用现有共享盘音乐库和故事库挂载。

k3s：文件通过 `xiaozhi-study-guard` ConfigMap 挂进容器：

```powershell
kubectl create configmap xiaozhi-study-guard -n xiaozhi `
  --from-file=study_mode.py=deploy/k3s/xiaozhi-server/patches/study_mode.py `
  --from-file=receiveAudioHandle.py=deploy/k3s/xiaozhi-server/patches/receiveAudioHandle.py `
  --dry-run=client -o yaml | kubectl apply -f -
kubectl rollout restart deployment/xiaozhi-server -n xiaozhi
```

只烧固件不会让 k3s 上的闸门生效。k3s 的 ConfigMap 只同步闸门代码；当前静态曲库
由 `.111:8003` 提供，若设备改连 `.66`，需把 `STUDY_MEDIA_BASE_URL` 指向设备
实际可达的曲库地址并同步静态文件。

验证：

```bash
# 纯逻辑 + 真后端（假 conn）
python3 deploy/local/xiaozhi-server/tools/study_gate_sim.py

# 静态曲库（应分别返回 200）
curl -I http://192.168.1.111:8003/music/pomodoro/morning-light.ogg

# 假设备走 WebSocket（验证 tts/start、音频帧、MCP 调用）
python deploy/local/xiaozhi-server/tools/fake_device_test.py ws://192.168.1.111:8000/xiaozhi/v1/
```

真机验收（日志关键字）：

- `学习模式：开始 english 听写，共 N 个词，每词 2 遍`
- `学习模式：第 x/N 个词，第 1/2 遍`
- 非命令：`学习模式：忽略非命令输入「…」`，且没有 `大模型收到用户消息`
- 结束：`学习模式：结束（原状态 dictation）`
- 番茄钟：`番茄钟：开始 25 分钟，背景音乐 晨光（…/morning-light.ogg）`
- 切歌/停止：`番茄钟：后端切歌到 …`、`番茄钟：停止背景音乐，计时继续`
- 安静待命：`学习模式：进入睡眠（原状态 …）`；假设备收到
  `self.device.enter_sleep {}`，没有 TTS 帧

## 9. 已知边界

- 不与大模型共享对话历史：学习期间的命令不会进入 LLM 上下文。
- 听写不判分、不回写 `POST /api/vocab/reviews`，词会停留在“到期”。
- 断网时 ASR 不可用 → 语音命令失效；看门狗会超时结束会话。
- 播放与命令并发时靠 `study_token` 取消旧任务；快速连续“下一个”以最后一次为准。
- 语言/方言说的是数字与单位（“25 个词”），由 TTS 读，不做逐字纠错。
- 完成表扬与提前结束收尾语都是固定短语池随机选择；不调 LLM 生成，避免不可控或
  超出小学生语气边界。
- 背景音乐只按后端 URL 在线拉取，服务端不接收每个 tick；自然结束的停止完全在
  固件本地完成，后端仅在重连后用 `self.music.status` 或日志推断状态。
- 「小布，安静」依赖服务端 ASR，必须在设备上行语音的聆听阶段说；进入安静
  待命后通道已关闭，恢复必须由设备本地唤醒词「你好小布」完成。
