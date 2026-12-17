# Student Study AI — 7.5 寸墨水屏 + 现有 TFT 音频接线（ESP32-S3 N16R8）

把 1.8 寸 TFT 换成 7.5 寸墨水屏的变体，并把 INMP441 麦克风改接到排针另一侧：
学习会话、后端客户端、MCP 工具、番茄钟全部与 `study-ai/study-s3-tft18`、
`study-ai/study-s3-epaper75` 共用 `main/study/` 代码。

- 板级标识：`type = study-epaper-75-simplex`，`manufacturer = study-ai`
- 目标芯片：`esp32s3`，16MB Flash + 8MB OPI PSRAM
- 构建：`python scripts/build.py study-ai/study-s3-epaper75-simplex --name study-epaper-75-simplex --language zh-CN --wake-word custom --custom-wake-word "ni hao xiao bu" --custom-wake-word-display "你好小布"`

> 为什么不直接复用 `study-epaper-75`：那块板的 BUSY 在 GPIO7，而本接线下 GPIO7 是
> I2S 功放的 DIN。引脚不同就是不同硬件，必须用新的板身份，否则 OTA 可能把另一套
> 接线的固件推过来。

## 音频接线

| 外设 | 外设引脚 | ESP32-S3 | 说明 |
|---|---|---|---|
| INMP441 | WS | GPIO47 | 独立 I2S 总线（simplex） |
| INMP441 | SCK | GPIO21 | |
| INMP441 | SD | GPIO1 | 麦克风数据输入（GPIO19/20 被 USB Serial/JTAG 占用） |
| INMP441 | L/R | GND | 选择左声道 |
| MAX98357A | BCLK | GPIO15 | 独立 I2S 总线 |
| MAX98357A | LRC | GPIO16 | |
| MAX98357A | DIN | GPIO7 | 功放数据输出 |
| MAX98357A | SD | 悬空 | 留空即常开 |

功放仍用原 TFT 版引脚；麦克风已移到 GPIO47/21/1。`NoAudioCodecSimplex` 两路 I2S。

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

语音说「小布，安静」时，服务端通过 `self.device.enter_sleep` 让设备关闭当前
对话通道并静音；固件保持本地唤醒检测，只有再次说「你好小布」才恢复对话。
安静待命期间 BOOT 不会绕过唤醒词打开会话。

## 屏幕内容

与墨水屏版一致：整页由学习后端渲染成 800×480 1bpp 位图（48000 字节），设备只下载、
叠加状态条（番茄钟倒计时 + 电量）并推屏。

- 状态条占 `x 620..792, y 440..476`，后端渲染时必须留白。
- 整屏全刷约 3 秒；本板的 `EPD_ENABLE_PARTIAL_REFRESH` 已设为 `1`。词汇页
  允许整页局刷，首页和数学页仍强制全刷；每 15 次局刷强制一次整刷以清除残影。
- 启动联网、完成激活并进入空闲工作模式后，会从三段本地问候语中随机播放一段，
  每次开机可能不同。
- 番茄钟开始后按语音服务端下发的 OGG URL 循环播放钢琴背景音乐；唤醒、聆听、
  语音播报和睡眠时自动暂停，回到空闲状态后继续。支持语音“换一首”“暂停音乐”
  “继续播放”“停止播放”和“停止番茄钟”，其中停止播放不结束计时。

## 冒烟测试顺序

1. 只接屏幕，上电应整屏刷白（说明 SPI、复位、BUSY 都对）。
2. 串口出现 `E-paper ready: 800x480, 48000 bytes per frame` 与 `board initialized`。
3. 配网、连服务端，按键能触发对话。
4. 说「开始语文听写」验证整页显示与翻页。
5. 最后再打开局刷开关，看状态条有没有反色或残影。

## 已知限制

- 整屏全刷 3 秒左右，期间面板闪烁。
- 局刷默认关闭，需要在真机上验证极性。
- 设备不排中文，题目/生字/单词全部由后端渲染成位图。
