# Student Study AI — 7.5 寸墨水屏 + 现有 TFT 音频接线（ESP32-S3 N16R8）

把 1.8 寸 TFT 换成 7.5 寸墨水屏的变体，并把 INMP441 麦克风改接到排针另一侧：
学习会话、后端客户端、MCP 工具、番茄钟全部与 `study-ai/study-s3-tft18`、
`study-ai/study-s3-epaper75` 共用 `main/study/` 代码。

- 板级标识：`type = study-epaper-75-simplex`，`manufacturer = study-ai`
- 目标芯片：`esp32s3`，16MB Flash + 8MB OPI PSRAM
- 构建：`python scripts/build.py study-ai/study-s3-epaper75-simplex --name study-epaper-75-simplex --language zh-CN --wake-word wn9_nihaoxiaoan_tts2`

> 为什么不直接复用 `study-epaper-75`：那块板的 BUSY 在 GPIO7，而本接线下 GPIO7 是
> I2S 功放的 DIN。引脚不同就是不同硬件，必须用新的板身份，否则 OTA 可能把另一套
> 接线的固件推过来。

## 音频接线

| 外设 | 外设引脚 | ESP32-S3 | 说明 |
|---|---|---|---|
| INMP441 | SCK | GPIO21 | 独立 I2S 总线 |
| INMP441 | WS | GPIO47 | |
| INMP441 | SD | GPIO1 | 麦克风数据输入 |
| INMP441 | L/R | GND | 选择左声道 |
| MAX98357A | BCLK | GPIO15 | 独立 I2S 总线 |
| MAX98357A | LRC | GPIO16 | |
| MAX98357A | DIN | GPIO7 | 功放数据输出 |
| MAX98357A | SD | 悬空 | 留空即常开 |

麦克风与功放使用两路独立 I2S。

## 墨水屏：8 pin（3V3 / GND / SDI / SCK / CS / D/C / RES / BUSY）

| 面板 | ESP32-S3 | 说明 |
|---|---|---|
| 3V3 | 3V3 | 面板 3.3V |
| GND | GND | |
| SDI | GPIO11 | SPI MOSI，单向写 |
| SCK | GPIO12 | SPI2 时钟 |
| CS | GPIO10 | 片选 |
| D/C | GPIO9 | 命令/数据 |
| RES | GPIO8 | 复位，低有效 |
| BUSY | **GPIO14** | 刷新期间为**低电平** |

**和 `study-s3-epaper75` 唯一的显示引脚差异是 BUSY：GPIO7 → GPIO14。** 其余六根线与
那块板一致。GPIO14 在这套面包板上是空着的（GPIO26–37 属于 Flash/PSRAM，GPIO19/20 是
USB Serial/JTAG，GPIO43/44 是串口）。

> BUSY 极性按 7.5 寸 UC8179 官方时序：忙时输出低。若你的批次相反，第一次刷新会卡到
> 20 秒超时并打印 `BUSY stayed asserted`，把 `config.h` 里的 `EPD_BUSY_ACTIVE_LOW`
> 改成 `0`。

## 按键

| 功能 | GPIO | 说明 |
|---|---|---|
| BOOT（板载） | GPIO0 | 启动阶段进入配网；运行中切换对话；学习模式中上报「下一个」 |

只有 BOOT 一个键。翻页、答案切换、番茄钟都走语音（MCP 工具）。

语音说「小安，安静」时，服务端通过 `self.device.enter_sleep` 让设备关闭当前
对话通道并静音；固件保持本地唤醒检测，只有再次说「你好小安」才恢复对话。
安静待命期间 BOOT 不会绕过唤醒词打开会话。

## 语音控制

- “音量大一点 / 小一点”：读取当前音量后按 10% 步进，限制在 0%～100%；
  “音量调到 80% / 减到 20%”“音量最大 / 最小”直接设置对应百分比，并持久化到 NVS；
- “字体大一点 / 小一点”：在 `xsmall`、`small`、`default`、`large`、`xlarge`
  五档间切换；“字体恢复默认”回到 `default`。字号写入 NVS 的
  `display/text_scale`，切换时清除旧字号页面缓存并让后端按新字号重排当前页；
  放不下时后端会回退到可读字号或明确拒绝，不截断内容；
- “小安安静”：立即停止当前语音交互、播报和背景音乐，不播放确认回复；终端进入
  无声待命并关闭服务端语音通道，直到本地检测到“你好小安”。待命不会解除学习模式锁。

以上语音控制由 Agent 确定性路由到 `self.audio_speaker.set_volume`、
`self.screen.set_text_scale` 和 `self.device.enter_sleep`，聊天模式与学习模式均可使用。

## 聊天模式与学习模式

- 启动默认是聊天模式，可普通聊天、播放共享音乐和使用番茄钟；
- Agent 发送 `self.study.set_mode {active:true}`，或本地从学习后端拿到活动会话状态后，终端进入学习模式并立即停止音乐与番茄钟；
- 学习模式下 BOOT、音乐恢复和番茄钟启动/继续都在固件本地拒绝，`self.study.status` 返回“学习模式锁定中”；
- `mode_locked` 写入默认 NVS 的 `study_m1` 命名空间，重连和设备重启后仍保持；会话完成、过期、中止都不清除；
- 只有 Agent 在学习后端确认结束后发送 `self.study.set_mode {active:false}`，才解除锁定并恢复聊天模式。

## M1 持久存储与首次刷写

本板独占使用 `partitions/v2/16m_study.csv`，其他板型仍使用各自的全局分区表。
该表把 `assets` 从 8 MB 收为 7 MB，并在 `0xF00000` 预留 1 MB 的
`study_data` NVS 分区，专门保存有限的待确认事件、安全题面缓存、布局/哈希校验和
`cache_epoch`。Wi-Fi 与设备凭据仍保存在原来的 `nvs` 分区，不进入
`study_data`。

- 从使用旧 `16m.csv` 的固件升级时，第一次必须用 USB 烧写本版本的分区表、
  固件和不超过 7 MB 的资源包；OTA 不会替换分区表。未更新分区表时固件会明确
  记录 `M1 persistent storage unavailable` 并降级为仅在线运行，不会破坏其他分区。
- `study_data` 初始化失败或记录损坏时会清理该分区的数据并重建，不能阻止联网启动。
  运行期只保存一份可缓存题面/提示页；`math_retry`、`dictation_complete` 等答案或
  结果页始终清空缓存，不进入离线包。
- 缓存必须通过 SHA-256、CRC、布局版本、过期时间、设备可信时钟和 `cache_epoch`
  校验。设备清空学习数据、改绑或吊销后，旧页面与未确认事件在下一次联网时清除；
  清理或持久写入未完成时，重启后仍保持不可信，不会恢复旧缓存。
- 回滚到旧分区表前先联网确认待发事件已 ACK，再烧回旧 `16m.csv` 与对应完整资源。
  旧固件的 8 MB `assets` 会覆盖并破坏 `study_data` 所在的 1 MB 尾部区域，因此回滚后
  应重新配网，或按完整资源包重建 `assets`；`study_data` 中的缓存和未发事件不可恢复。

`mode_locked` 属于普通 NVS 的学习锁状态，不在 `study_data` 分区；长按 BOOT 重新进入
配网/配对流程时会显式清除它，避免换绑后继承上一个孩子的学习锁。

## 测试固件双环境切换

当前板级 `config.json` 显式启用默认关闭的
`CONFIG_STUDY_M1_ENV_SWITCH=y`，供单台实验终端在 `prod`
（`192.168.1.66:18000`）和 `dev`（`192.168.1.66:18100`）间切换。完整设计、
NVS 迁移、缓存隔离和验收步骤见
[`docs/study-m1-environment-switching-zh.md`](../../../../docs/study-m1-environment-switching-zh.md)。

```powershell
.\scripts\switch_study_environment.ps1 -Port COM7 -Environment status
.\scripts\switch_study_environment.ps1 -Port COM7 -Environment dev
.\scripts\switch_study_environment.ps1 -Port COM7 -Environment prod
```

- 每个环境首次扫码绑定一次，之后切换无需重新配对；长按 BOOT 只清除当前环境
  凭据，并在重启时 fail-closed 清除当前环境本地 M1 状态；
- 每次实际切换会 fail-closed 清空旧 `cache_epoch`、页面缓存和事件 outbox，再重启
  进入目标环境；切回同一环境不重启、不清缓存；
- 屏幕状态条在保留区显示 `DEV`/`PROD`，串口 `env status` 不输出 token；
- 语音、MCP 和模型不能切换环境；
- **这是测试构建能力。正式生产固件必须把该开关改为 `n` 并移除 dev origin。**

## 屏幕内容

与墨水屏版一致：整页由学习后端渲染成 800×480 1bpp 位图（48000 字节），设备只下载、
叠加状态条（测试固件环境标识 + 番茄钟倒计时 + 电量）并推屏。

- 状态条占 `x 620..792, y 440..476`，后端渲染时必须留白。
- 整屏全刷约 3 秒；本板的 `EPD_ENABLE_PARTIAL_REFRESH` 已设为 `1`。词汇页
  允许整页局刷，首页和数学页仍强制全刷；每 15 次局刷强制一次整刷以清除残影。
- 启动联网、完成激活并进入空闲工作模式后，会从三段本地问候语中随机播放一段，
  每次开机可能不同。
- 聊天模式可播放 Agent 共享目录中的 OGG/Opus：`self.music.next` 只接受不透明
  `media_id`，设备向同源 `/device/v1/media/{media_id}` 发起带 `Device-Id` 与
  `Authorization` 的请求，不接收任意 URL；收到 401/403/404 等不可恢复响应会停止并清除播放器凭据。
- 番茄钟支持 `self.pomodoro.start/pause/resume/stop`；唤醒、聆听、语音播报和睡眠时背景音乐
  自动暂停，回到空闲状态后继续。进入学习模式会停止音乐和番茄钟，且解除学习锁前拒绝恢复。

## 冒烟测试顺序

1. 只接屏幕，上电应整屏刷白（说明 SPI、复位、BUSY 都对）。
2. 串口出现 `E-paper ready: 800x480, 48000 bytes per frame` 与 `board initialized`。
3. 配网、连服务端，按键能触发对话。
4. 默认聊天模式下验证共享音乐播放/暂停/继续/下一首/停止，以及番茄钟开始/暂停/继续/停止。
5. 说「开始语文听写」验证整页显示与翻页、进入学习后音乐/番茄钟立即停止，以及学习模式中普通聊天和娱乐命令被拒绝。
6. 验证“音量大一点/小一点”“音量调到 80%”“字体大一点/小一点/恢复默认”，确认数值与画面字号变化；重启后字号仍保持，旧字号离线缓存不会回显。
7. 说“小安安静”确认立即静音且无播报；再说普通话语不应唤醒，只有“你好小安”恢复；在学习模式中待命再唤醒后学习锁仍在。
8. 完成一次学习会话或重启设备，确认仍保持学习模式；明确说「结束学习」且后端确认后才恢复聊天模式。
9. 最后再打开局刷开关，看状态条有没有反色或残影。

## 已知限制

- 整屏全刷 3 秒左右，期间面板闪烁。
- 局刷默认关闭，需要在真机上验证极性。
- 设备不排中文，题目/生字/单词全部由后端渲染成位图。
