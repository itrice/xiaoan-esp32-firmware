# 本机开发环境：xiaozhi-server（WSL Docker）

设备（ESP32）访问的语音服务端跑在 WSL 的 Docker 里；学习后端仍用 PRD
`http://192.168.1.66:3000`。学习模式的状态机在服务端（本目录 `study_mode.py`），
设备只执行：拉整页、显示状态、上报按键。

## 组件

| 文件 | 作用 |
|---|---|
| `docker-compose.yml` | 服务本体：官方镜像 + 本机配置 + 补丁挂载 |
| `data/.config.yaml` | 覆盖上游默认配置（模型/人设/唤醒词/端口）。`selected_module.Intent` 必须是 `function_call`：`nointent` 时上游不初始化 `func_handler`，设备的 MCP 工具（含 `self.audio_speaker.set_volume`）不会下发给大模型，语音调音量/亮度就会退化成"请按按键" |
| `study_mode.py` | 学习模式状态机（菜单 / 听写 / 数学），ASR 文本闸门 |
| `receiveAudioHandle.py` | 上游同名文件的补丁版，在 `startToChat` 里插入闸门 |
| `../../k3s/xiaozhi-server/plugins/get_homework.py` | 作业查询工具（与 k3s 共用同一份源码，只用 subPath 挂进 `plugins_func/functions/`）：问"今天还有哪些任务"时读学习后端 `/api/home/summary`，用 `Action.RESPONSE` 直接播报数字。`Intent.function_call.functions` 必须列出它，且该列表是**整体替换**上游默认值，所以默认五个插件也要一起写；`docker-compose.yml` 里的 `HOMEWORK_API_BASE` 必须指向 PRD（插件默认值 `10.43.215.87` 只在集群内可达） |
| `tools/study_gate_sim.py` | 不连设备的闸门回归测试（假 conn + 真后端） |
| `play_music_local.py` | 替代上游 `play_music`（同名挂载进 `plugins_func/functions/`）：按**歌名**而非相对路径匹配（子目录里的歌也能点名播到），新增 `stop_music`；`music_dir` 是扁平链接库，`english_dir` 是英语绘本音频 |
| `tools/build_music_library.py` | 扫描 `F:\音乐`，生成扁平符号链接库 `music/`（去重、修复 GBK 乱码、跳过加密/缓存/录音），见「本地音乐」 |
| `play_story_local.py` | 中文故事插件（挂成 `play_story.py`）：按系列+集数匹配，支持"接着讲/上一个"，进度存 `tmp/story-progress.json`，见「本地故事」 |
| `tools/story_lib_sim.py` | 故事库离线测试：真实目录扫描、分集顺序、标题/续播选集断言 |
| `systemd/mount-extend.sh` + `systemd/mnt-extend.service` | 开机把共享盘挂到 `/mnt/extend`（源码；安装到 `/usr/local/sbin` 与 `/etc/systemd/system`，见「共享盘挂载」） |
| `models/SenseVoiceSmall/` | FunASR 权重（在 `deploy/local/models/`，3 个文件单独挂载） |

## 启动 / 重启

```bash
# 首次（镜像已在本地）
wsl.exe -u root -- bash -c 'cd /home/itrice/projects/SSAA/Student-Study-AI-esp32 && \
  docker compose -f deploy/local/xiaozhi-server/docker-compose.yml up -d'

# 改了 study_mode.py / receiveAudioHandle.py / .config.yaml 后
wsl.exe -u root -- bash -c 'docker restart xiaozhi-server-local'
```

日志：

```bash
wsl.exe -u root -- bash -c 'docker logs xiaozhi-server-local --tail 60'
```

服务端日志同时也写到共享盘，见下面「日志」一节。

## 日志：在哪里看

所有日志统一落在共享盘 `\\192.168.1.66\Extend\WorkingExtend\esp32-logs`
（WSL 里是 `/mnt/extend/WorkingExtend/esp32-logs`）：

| 文件 | 来源 |
|---|---|
| `xiaozhi-server.log` | 学习模式/ASR/MCP 调用；loguru 10 MB 轮转、保留 30 天 |
| `serial-capture.log` | 设备串口（需在插着板子的 Windows 上运行 `scripts/serial_capture.ps1`） |

三种看法：

```bash
# 1) 终端里跟踪（有过滤，只看学习/工具/错误；-a 看全部）
./scripts/study_logs.sh
./scripts/study_logs.sh -a
```

```powershell
# 2) 网页：手机/任何电脑浏览器打开，自动刷新
python scripts\study_log_server.py
start http://192.168.1.111:8090/
```

3) 直接打开共享盘上的文件（记事本即可）。

网页服务只读、只列上面目录里的文件，不提供上传/删除/任意路径访问；它是排查用的
局域网工具，别暴露到公网。

### 共享盘挂载（`/mnt/extend`）

WSL2 不能直接 `mount -t cifs`：那需要账号密码，而机器上没有保存。可行路径是借用
Windows 已缓存的凭据——先 `net.exe use` 映射盘符，再用 drvfs 挂进 WSL。

这一步已经做成开机自启的服务 `mnt-extend.service`，源码在本目录 `systemd/` 下
（脚本 `/usr/local/sbin/mount-extend.sh`），并设置为 `Before=docker.service`。安装：

```bash
sudo install -m 0755 deploy/local/systemd/mount-extend.sh /usr/local/sbin/
sudo install -m 0644 deploy/local/systemd/mnt-extend.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now mnt-extend.service
```

> 如果 Docker 先启动，它会把不存在的 `/mnt/extend` 当成普通目录创建出来，
> 容器的 `logs-shared` 就指向这个空目录——共享盘上的日志看起来"停在某一天"，
> 而容器一直在往本地目录写。改完挂载后必须
> `docker compose ... up -d --force-recreate` 才能重新绑定（`docker restart` 不会）。

检查与排障：

```bash
systemctl status mnt-extend.service          # 是否挂上
journalctl -u mnt-extend.service -b          # 开机时的失败原因
mountpoint /mnt/extend && ls /mnt/extend/WorkingExtend
```

Windows 侧 `net use Z: \\192.168.1.66\Extend` 的映射在用户会话内有效；注销/重启后
由服务重建。共享盘内容（`esp32-bin`、`esp32-logs`、`ProjectDocuments`）只在挂载
存在时可读写，写不进去时先查这里。

## 网络：为什么需要 Windows 端口转发

WSL2 是 NAT 模式，局域网里的 ESP32 不能直接访问 WSL 的 `172.23.x.x`。
所以本机（`192.168.1.111`）跑 TCP 转发，把 `8000/8003` 转到 WSL。

转发由 Windows 计划任务 **`Xiaozhi Relay`**（At logon，当前用户，无需管理员）
自动维护，脚本在 `C:\Scripts\`：

| 文件 | 作用 |
|---|---|
| `Start-XiaozhiRelay.ps1` | 查当前 WSL IP → 停掉指向旧 IP 的 relay → 按新 IP 启动缺失的端口；幂等 |
| `Register-XiaozhiRelayTask.ps1` | 注册/更新计划任务 |
| `Start-XiaozhiRelay.cmd` | 手动双击启动 |

日志：`C:\Scripts\xiaozhi-relay.log`。转发本体是
`C:\Users\itrice\projects-ssaa\TcpRelay.exe`（源码同目录 `TcpRelay.cs`）。

> WSL 的 IP 在每次重启后会变（`ip -4 addr show eth0`），所以**不要**手动写死
> `TcpRelay.exe <port> <ip> <port>`；直接跑一次 `Start-XiaozhiRelay.cmd`，
> 脚本会自己取 IP 并替换旧进程。任务只在**用户登录后**触发。
> 不用 `netsh portproxy` 是因为它需要管理员权限，而这个普通权限的转发够用。
>
> 这两个脚本必须保持**纯 ASCII**：Windows PowerShell 5.1 把无 BOM 的 `.ps1`
> 按 ANSI 解码，中文注释会把字符串引号"吃坏"，报 `string is missing the terminator`。

OTA 响应里的 WebSocket 地址来自 `data/.config.yaml` 的 `server.websocket`，
已写成 `ws://192.168.1.111:8000/xiaozhi/v1/`。

验证：

```bash
curl -X POST http://192.168.1.111:8003/xiaozhi/ota/ \
  -H "Device-Id: 02:00:00:00:00:02" \
  -H "Client-Id: 11111111-2222-4333-8444-555555555555" \
  -H "Content-Type: application/json" -d '{"version":2}'
```

## 本地音乐与英语音频

设备上说"播放卓玛""听 Where Is Cub"即可。音频不进固件，全部由服务端读本地文件、
用 ffmpeg 转 Opus 推给设备。

**目录来源**

| 来源 | 用途 | 挂载 |
|---|---|---|
| `F:\音乐`（`/mnt/f/音乐`） | 孩子/家庭音乐库 | 只读挂到容器同路径 `/mnt/f/音乐`（符号链接必须能在容器里解析） |
| `/mnt/extend/安子牛/English` | 英语绘本/RAZ 音频 | 只读挂到 `/mnt/english` |
| `xiaozhi-server/music/` | **扁平链接库**，插件实际扫描的目录 | 覆盖容器 `./music` |

**为什么要扁平链接库**：上游 `play_music` 拿用户说的名字和**相对路径**比。歌在
`网易云音乐/乌兰托娅 - 卓玛.mp3` 时，"卓玛" 的相似度只有 0.24，低于 0.4 阈值，
结果就是随机播一首或念错名字。`tools/build_music_library.py` 把可播放的歌
做成一层的符号链接（`music/乌兰托娅 - 卓玛.mp3 -> /mnt/f/音乐/...`），
顺带：去重（同名优先网易云，其次 QQ 音乐，最后根目录）、修复 GBK 乱码文件名
（`°®¾Í°®ÁË` → `爱就爱了`）、跳过 QQ/网易缓存（hashed-name）、加密格式
（`.uc`/`.qmc3`/`.mgg`）、iTunes Voice Memos 和 ffprobe 解不出的文件。

```bash
# F: 盘在 WSL 里挂载后（/mnt/f），任何机器上执行：
python3 deploy/local/xiaozhi-server/tools/build_music_library.py
# 结果：132 首（去重后）+ 内置 3 首；清单见 music-library.json
```

新增歌曲后重跑该脚本即可，不用重启容器（索引 300 秒自动刷新）。

**插件**：`play_music_local.py` 以同名挂载覆盖上游 `play_music`，按标题/歌手匹配
（`卓玛` → 1.00，`乌兰托娅` → 0.80 歌手匹配，`播放一首童话镇` → 0.94），
低于 0.55 视为没找到，会念 5 个候选让孩子挑；另注册 `stop_music`。
上游 `intent_llm` 依赖的 `initialize_music_handler` 保留了兼容实现。

**注意**：

- `play_music_local.py` 是 bind mount 的单文件，`docker cp` 进去会报
  `device or resource busy`；改完文件 `docker restart` 或重新 `up -d --force-recreate`。
- 共享盘（`/mnt/extend`）没挂上时，英语音频目录会是空的，先查 `mnt-extend.service`。
- 播放依赖固件进入 speaking 状态；学习模式里不要用音乐，闸门会拦下非听写命令。

## 本地故事

孩子说“讲个故事”“我想听西游记”“讲西游记第三十六集”“三打白骨精”“接着讲”
“上一个”“别讲了”，服务端读本地音频、转 Opus 推给设备。

**目录**

| 来源 | 挂载 |
|---|---|
| `/mnt/extend/安子牛/安子牛学习资料/中文故事` | 只读挂到容器 `/mnt/story` |

当前库里有两个系列（2026-12-16）：

| 系列 | 集数 | 文件命名 |
|---|---|---|
| 西游记 | 134 | `001石猴出世.mp3`、`3 01黑水河底.mp3`、`第五部01：狮驼岭上狮驼洞.mp3` |
| 声律启蒙 | 89 | `凯叔·声律启蒙001·一东①.mp3`、`第86集：…十四盐②.mp3` |

**分集与续播**：每个一级目录是一个系列；文件名里的集数被解析成
`(部, 集)` 并重排成**连续序号**（西游记五部首尾相接 1–134），这也是播报里的
“第 N 集”。`(1)`/`(2)` 下载副本和 `00精彩预告` 会被跳过。进度按设备 ID
存 `tmp/story-progress.json`，所以断线、重启都接着上次往下走；
读到最后一集会回到第 1 集。

**插件**：`play_story_local.py` 挂成 `play_story.py`，注册 `play_story` /
`stop_story`。匹配顺序是「明确标题 > 系列名 > 集数 > 书签续播 > 最大系列第一集」，
所以“三打白骨精”不会因为含“西游记”而变成“继续西游记”。

**验证**：`python3 tools/story_lib_sim.py` 用真实故事目录跑扫描/选集断言
（不依赖服务端运行）。

## 学习模式行为（服务端）

- 入口：`开始学习` / `进入学习模式` / `我要学习` / `开始上课` → 追问科目
  （`想听写语文、听写英语，还是做数学作业？`）；`开始语文听写` / `开始英语听写` /
  `开始数学作业` 直接进入。菜单里回答不支持的科目（如"体育"）会再问一次，
  说 `结束学习` 则退出菜单，不会把孩子困在菜单里。
- 在孩子确认科目之前，**不会**默认进入任何一科；服务端自身也不预设科目，
  之前"一进门就是数学"是因为这个会话由别处的提示词/工具在驱动（见下）。
- 听写：取今日到期（`/api/vocab/review/today`），不足补今日新词（`scope=new`），
  上限 25；每词 2 遍、间隔 2 秒（`STUDY_REPEAT_TIMES` / `STUDY_GAP_SECONDS`）。
- 听写命令：下一个 / 上一个 / 再读一遍 / 写完了 / 听写结束；其余话语按 15 秒限流
  提醒"现在是学习时间，请专心听写"，**不进入大模型**。
- 完成最后一题后随机播放一条完成语；中途退出则随机播放简短、中性的收尾语，
  不会把未完成的练习说成已经完成。
- 番茄钟背景音乐由语音服务端指定：`POMODORO_TRACKS` 固定映射到
  `/music/pomodoro/*.ogg`，`self.pomodoro.start` 会把曲目 URL 和标题一并发给
  终端。曲库源码在 `deploy/local/xiaozhi-server/pomodoro_music/`，通过独立只读
  卷挂载，不占用现有共享音乐库。
- 固定命令由 `study_mode.py` 在 ASR 文本入口直接处理，不经过大模型也不发 TTS：
  `开始番茄钟` / `开始N分钟番茄钟` → `self.pomodoro.start`；
  `换一首` → `self.music.next`（由后端选下一首 URL）；
  `暂停音乐` / `继续播放` → `self.music.pause/resume`；
  `停止播放` → `self.music.stop`（计时继续）；
  `停止番茄钟` → `self.pomodoro.stop`（同时停止计时和音乐）。
- ESP32 在终端本地循环 OGG，不使用对话 TTS 音频流；进入唤醒、连接、聆听、
  说话、通知或睡眠状态时自动暂停并清掉已排队的背景帧，回到空闲后从原位置恢复。
  番茄钟倒计时归零或设备睡眠时直接停止音乐，不依赖服务端在线。
- 数学：`/api/eink/bundle` 的 math 队列，`self.study.show_page` 推题；
  下一题 / 上一题 / 看答案 / 看题目 / 完成作业。
- 3 分钟无命令自动结束（`STUDY_IDLE_SECONDS`）。
- 不在学习状态时说 `结束学习` 也由闸门直接应答（`好的，休息一下吧`），
  不进大模型；否则模型可能把不存在的工具名念出来（`self_study_stop{}`）。
- 全局说「小布，安静」时静默结束当前学习会话，并调用设备工具
  `self.device.enter_sleep` 关闭语音通道、进入安静待命；之后只有本地唤醒词
  「你好小布」能重新打开对话。该功能的 ESP32 固件使用 MultiNet 自定义唤醒词。
- 按键：学习模式下 BOOT 键等价于说"下一个"（`self.study.report_key` 语义通过
  `listen/detect` 文本上报）。

### 语音要先 `tts/start` 设备才会播

设备只在 `speaking` 状态接收音频。`study_mode` 自己往 TTS 队列投递文本时不会走
`send_stt_message`，所以每段语音必须先发 `tts/start`（`_begin_speech` 负责），
否则音频会被固件丢弃，屏幕停在"聆听中"，表现就是"说了话没反应"。

### 镜像签名差异（重要）

本地镜像是 2026-11 的官方 `server_latest`，它的 `handle_user_intent` / `conn.chat`
**没有** `speaker` 参数。补丁里照抄上游的 `speaker=` 会抛 `TypeError`，整条连接
被关闭——设备侧看到的现象正是"显示聆听中，说话没反应"。`receiveAudioHandle.py`
现在用 `inspect.signature` 判断目标函数是否接受该参数，两种镜像都能跑。

## 已知边界

- 服务端闸门只在 ASR 文本入口生效；设备直接发 `listen/detect` 的文本也会被同一
  规则处理（按键就是这样工作的）。
- 听写判分与 `POST /api/vocab/reviews` 本轮未做：听完的词仍会停留在"到期"，
  下一轮还是同一批。
- 影像/手势等其它 xiaozhi 插件没有裁剪，只是聊天模式下不会主动触发。

## 生产服务端（.66）与本地不一致

上一版固件按 `CONFIG_OTA_URL` 连的是 **k3s 上的 .66**，但那台 k3s 用的是另一套
提示词驱动的学习逻辑（没有闸门）。2026-12-10 起 `study-tft-18` 的构建配置改为连
本机 `http://192.168.1.111:8003/xiaozhi/ota/`，本机 Docker 带全部修复，设备行为可
直接对照下面的描述验证。

| 项 | 本地 Docker（本目录） | k3s .66（旧固件连的） |
|---|---|---|
| 学习状态机 | `study_mode.py`：菜单 → 听写/数学，闸门挡掉非命令 | 无闸门；学习由提示词 + 通用工具驱动，`开始学习` 后模型自己挑一科并调用 `self.study.next` / `self.study.set_backend` 等工具 |
| 结束学习 | 闸门直接答"已退出学习" | 模型回答；偶尔把工具名念出来（`self_study_stop{}`） |

如果以后要把设备切回 .66，需要先把 `deploy/k3s/xiaozhi-server/patches/` 下的
`study_mode.py` / `receiveAudioHandle.py` 做成 ConfigMap 并滚动重启
（见 `deploy/k3s/xiaozhi-server/README.md`），只烧固件不够。

## 固件版本与产物命名

- 版本基号写在板卡 `config.json` 的 `"version"`（现在是 `0.1.0`），
  `scripts/build.py` 每次构建追加 `yyyymmddHHMM`：例如
  `0.1.0.202612101503`。纯数字点分，OTA 的版本比较可以正确识别"更新"。
- 固件 app 描述里就是这个版本：串口启动日志、OTA hello、`self.get_system_info` 都能看到。
- 带 `--artifacts DIR` 构建会额外产出
  `DIR/study-ai-study-tft-18_v0.1.0.202612101503_app.bin` 和 `..._merged.bin`；
  共享盘 `esp32-bin` 就是靠 `scripts/publish_study_firmware.ps1` 这样发布的，
  并顺带刷新 `SHA256SUMS.txt`。
- 设备之前配网时若保存过 `ota_url`（NVS 命名空间 `wifi`，键 `ota_url`），它优先于
  编译默认值；换服务器时要么在配网页清空该项，要么擦 NVS。

