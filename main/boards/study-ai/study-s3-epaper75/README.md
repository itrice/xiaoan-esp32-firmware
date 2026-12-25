# Student Study AI — 7.5 寸墨水屏（ESP32-S3 N16R8）

面向“学生学习助手”的自制板：ESP32-S3 开发板 + 7.5 寸 800×480 UC8179 墨水屏 +
INMP441 麦克风 + MAX98357A 功放。屏幕内容由学习后端渲染成 1bpp 整页位图，设备
只负责下载、叠加本地状态条并推屏；语音对话走 xiaozhi 协议。

- 板级标识（OTA/上报）：`type = study-epaper-75`，`manufacturer = study-ai`
- 目标芯片：`esp32s3`，16MB Flash + 8MB OPI PSRAM（N16R8）
- 构建：`python scripts/build.py study-ai/study-s3-epaper75`

## 接线

### 墨水屏（4 线 SPI，只写）

| 面板 | ESP32-S3 | 说明 |
|---|---|---|
| SCK / CLK | GPIO12 | SPI2 时钟 |
| DIN / MOSI | GPIO11 | 单向数据 |
| CS | GPIO10 | 片选，软件驱动 |
| DC | GPIO9 | 命令/数据选择 |
| RST | GPIO8 | 复位，低有效 |
| BUSY | GPIO7 | 刷新期间为**低电平** |
| GND / VCC | GND / 3V3 | 面板 3.3V 供电 |

> BUSY 极性按 7.5 寸 UC8179 官方时序：忙时输出低。若你的批次相反，把
> `config.h` 里的 `EPD_BUSY_ACTIVE_LOW` 改成 `0`。驱动有 20 秒超时保护，
> 极性接反不会死等，但会打印 `BUSY stayed asserted`。

### 音频（INMP441 + MAX98357A，共用 I2S 时钟）

| 外设 | 外设引脚 | ESP32-S3 | 说明 |
|---|---|---|---|
| INMP441 | SCK | GPIO18 | 与功放共用 BCLK |
| INMP441 | WS | GPIO17 | 与功放共用 LRC |
| INMP441 | SD | GPIO16 | 麦克风数据输入 |
| INMP441 | L/R | GND | 选择左声道 |
| INMP441 | VDD / GND | 3V3 / GND | 不要接 5V |
| MAX98357A | BCLK | GPIO18 | |
| MAX98357A | LRC | GPIO17 | |
| MAX98357A | DIN | GPIO15 | 功放数据输出 |
| MAX98357A | VIN / GND | 5V / GND | 喇叭接 + / − |
| MAX98357A | SD | 悬空 | 留空即常开 |

麦克风和功放只各自驱动自己的数据线，共用 BCLK/WS 是安全的；这也是本项目
`NoAudioCodecDuplex` 的标准接法（32bit slot、左声道单声道）。

### 按键与电池

| 功能 | GPIO | 说明 |
|---|---|---|
| BOOT（板载） | GPIO0 | 启动阶段进入配网，运行中切换对话 |
| 上一题 / 音量− | GPIO4 | 短按上一题，长按音量 −10 |
| 下一题 / 音量+ | GPIO5 | 短按下一题，长按音量 +10 |
| 答案 / 听写 | GPIO6 | 短按题目↔答案，长按播放当前词的预生成音频 |
| 电池采样（可选） | GPIO1 | 默认未启用，见 `config.h` |

按键一律另一端接 GND，使用内部上拉。

## 功能与语音控制

设备把学习动作注册成 MCP 工具，语音说“下一题”“看答案”“开始二十五分钟专注”
时由大模型调用：

> 当前受控 M1 目标板是 `study-ai/study-s3-epaper75-simplex`；本板保留为兼容/历史参考。
> 当启用 `CONFIG_STUDY_M1_CORE` 时，学习模式由 Agent 的 `self.study.set_mode` 与本地 NVS
> `study_m1/mode_locked` 共同维护：进入时立即停止音乐和番茄钟，完成/过期/中止/重连/重启
> 都不解锁，只有明确退出且后端确认后才解除；`self.study.status` 用于状态恢复。
> 共享音乐仅按不透明 `media_id` 播放，不接受任意 URL。

| 工具 | 作用 |
|---|---|
| `self.study.next` / `self.study.prev` | 翻题 |
| `self.study.toggle_answer` | 题目/答案页切换 |
| `self.study.play_audio` | 播放听写音频 |
| `self.study.status` | 查询当前题号与番茄钟 |
| `self.study.reload` / `self.study.set_backend` | 重新拉队列 / 改后端地址（存 NVS） |
| `self.pomodoro.start` / `self.pomodoro.stop` | 专注计时 |
| `self.pomodoro.pause` / `self.pomodoro.resume` | 番茄钟暂停与继续 |
| `self.study.set_mode` / `self.study.status` | M1 学习模式锁与状态恢复 |

学习后端地址默认 `http://192.168.1.66:3000`，持久化在 NVS（`study/base_url`）。
已按线上真实返回校准：队列字段是 `{id, index, hasPhoto, partCount, kp}`，页面接口
返回正好 48000 字节并带带引号的 `ETag`，回传 `If-None-Match` 可得 304。

## 接到自建的 xiaozhi 服务端

语音对话要求 OTA 地址指向你自己的服务端（默认是官方 tenclass）：

```powershell
idf.py menuconfig
# Xiaozhi Assistant -> Default OTA URL -> 例如 https://你的域名/xiaozhi/ota/
```

或在 `sdkconfig.defaults` 里提前写好 `CONFIG_OTA_URL="..."`，再执行构建。
设备侧若 NVS 已有 `wifi.ota_url`，会优先使用 NVS 里的地址。

## 构建与烧录（已验证）

本机 `export.ps1` 会把环境回退到不存在的 IDF 5.3（`idf-env.json` 里的键是
`esp-idf-v6.1`，但目录已改名成 `esp-idf`），所以项目里带了一个替代脚本：

```powershell
. .\scripts\activate_idf.ps1
python scripts/build.py study-ai/study-s3-epaper75 --language zh-CN --wake-word nihaoxiaozhi
```

2026-12-07 实测通过（ESP-IDF `release/v6.1`，v6.1.1-753）：

| 产物 | 大小 |
|---|---|
| `build/merged-binary.bin`（整包，烧到 0x0） | 9.51 MB |
| `build/xiaozhi.bin`（应用） | 2.02 MB |
| `build/generated_assets.bin`（字体/音效） | 1.51 MB |

烧录：

```powershell
python -m esptool --chip esp32s3 -p COM3 -b 460800 write-flash 0x0 build/merged-binary.bin
```

`--wake-word` 不传时默认是 `wn9_hiesp`（英文唤醒词），中文用
`--wake-word nihaoxiaozhi` 会自动选 `wn9_nihaoxiaozhi_tts`。

## 本地联调（不用等真后端）

固件按 `docs/study-device-design_zh.md` 的契约访问后端，仓库里带了一个可直接跑的
模拟服务器，返回 48000 字节的整页位图：

```powershell
python scripts/study_backend_mock.py --port 3000
```

它有 Pillow 时渲染中文题面，没有时退回几何测试图；`/api/eink/preview?id=1` 可以
在浏览器里直接看这一页长什么样。把设备的后端地址指到这台电脑即可：

- 语音/聊天：`self.study.set_backend` → `http://<你的电脑IP>:3000`
- 或改 `main/study/study_client.cc` 里的默认地址

## 已知限制（第一版）

- **整屏全刷**：一次刷新约 3 秒，期间面板闪烁。番茄钟默认每 **5 分钟**才重画一次
  倒计时，避免一分钟闪一次。
- **局刷默认关闭**：`config.h` 里的 `EPD_ENABLE_PARTIAL_REFRESH` 控制是否只重画状态条
  窗口（0x91/0x90 局部刷新）。官方时序已按 7.5 寸 UC8179 实现，但必须在真机上验证：
  打开后如果状态条**黑白反了**，先把 `PushPartialStrip()` 里那段极性比较反过来。
  每 15 次局刷会自动做一次全刷，消除残影。
- **设备不排中文**：题目、生字、单词全部由后端渲染成位图，设备端只画数字、
  冒号和电量图标。
- **状态条保留区**：后端必须把 `x 620..792, y 440..476` 留空，设备在那里画
  计时器与电量。
- 电量监测默认关闭，接线并打开 `ENABLE_BATTERY_MONITOR` 后才上报。
- 学习后端连不上时设备不会卡死：30 秒后自动重试拉队列（串口打印
  `study backend unreachable`），也可以用语音工具 `self.study.reload` 手动触发。

## 冒烟测试顺序

1. 只接屏幕，上电看是否整屏刷白（说明 SPI、复位、BUSY 都对）。
2. 再接音频，串口应出现 `board initialized` 与 Opus 编解码初始化日志。
3. 配网后连上自建 xiaozhi 服务端，按键能触发对话。
4. 后端页面接口联调后再验证整页显示。
5. 最后再打开局刷开关，观察状态条是否有反色或残影。
