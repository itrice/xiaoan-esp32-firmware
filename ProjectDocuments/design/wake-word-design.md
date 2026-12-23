# 唤醒词设计方案：从「你好小智」换成「你好小布」

> 状态（2026-12-17）：`study-s3-epaper75-simplex` 已按临时方案 A 使用
> MultiNet 自定义唤醒词「你好小布」，并由服务端识别「小布，安静」后调用
> `self.device.enter_sleep` 进入安静待命。WakeNet 定制与 microWakeWord 路线
> 仍是后续降低内存/CPU 占用并提升唤醒稳定性的正式方案。
> 本文把「改唤醒词」这件事的设计、取舍、落地步骤和验收标准固定下来。
> 相关背景：`docs/study-device-stability_zh.md`（MultiNet 崩溃排查）、
> `design/modules/device-firmware.md`（音频引擎）。

## 1. 需求

用户希望把设备唤醒词从「你好小智」改为「你好小布」，同时回答两个问题：

1. 怎么改？
2. 会不会多占内存和 CPU？

## 2. 为什么不能“改个字符串”

唤醒词是 ESP-SR 模型里的声学参数，不是文本配置。

- 固件里能改的只有：选哪个模型（`CONFIG_SR_WN_*`）、MultiNet 的拼音命令词
  （`CONFIG_CUSTOM_WAKE_WORD`）、以及上报给服务端的显示文本。
- ESP-SR 2.4.7 自带 75 个 WakeNet 模型目录，`scripts/build.py --list-wake-words`
  可列出 64 个可选模型；其余是旧版本模型（`wn7_*` / `wn8_*`）、占位目录和未开放
  Kconfig 的模型。**没有「小布」或 `xiaobu`**；最接近的是
  「小滨小滨/小冰小冰」「你好小鑫」「你好小安」。
- `model/wakenet_model/wn9_customword` 名字像“自定义词模型”，但它的
  `wn9_data` 与 `wn9_xiaoaitongxue`（小爱同学）的 sha256 **完全相同**
  （`437d0211…f11`），只是占位副本，不能换任意词。
- 仓库里现成的自定义路径是 `--wake-word custom`，它走的是 **MultiNet**
  （`main/audio/engines/afe_audio_engine.cc` 中 `WakeDetector::kMultiNet`
  → `CustomWakeWord`），不是 WakeNet。

## 3. 方案对比

| 方案 | Flash | 内部 RAM | CPU | 唤醒效果 | 周期/成本 |
|---|---|---|---|---|---|
| **A. MultiNet 自定义**（仓库已支持） | assets +2.6 MB（`mn7_cn`） | **+45 KB；`minimal sram` 58,880 → 7,784 B** | 明显更高（每帧声学 + 解码搜索） | 一般：慢、易误唤醒 | 一条命令，约 10 分钟 |
| **B. microWakeWord 自训** | 模型几十 KB + TFLite Micro 数百 KB | 与 WakeNet 同量级或更低 | 低 | 待实测（中文） | 3–5 天开发 |
| **C. 乐鑫 WakeNet 定制** | 与现成词相同（约 296 KB） | **零额外开销** | 与现成词相同 | 最好 | 商务询价 + 等待 |
| **D. WakeNet TTS 自训**（esp-sr #88 路线） | 同 WakeNet | 同 WakeNet | 同 WakeNet | 不保证 | 需要训练环境/数据，研究性 |
| **E. 现成词 + 人设叫小布**（当前状态） | 0 | 0 | 0 | 最好 | 0，但唤醒词不是“小布” |

内存数字来源：`docs/study-device-stability_zh.md` 对同一块 `study-tft-18`
的实测（MultiNet 时 `minimal sram` 7,784 B，WakeNet 时 58,880 B）。

## 4. 当前采用路线与正式演进

**当前实现（2026-12-17）：`study-s3-epaper75-simplex` 临时采用 A（MultiNet）**，
但只承担一个本地唤醒命令「你好小布」。学习命令和「小布，安静」都不放进
MultiNet：后者属于进行中的服务端 ASR 会话，由服务端闸门识别后调用设备
`self.device.enter_sleep`。这样避免维护两套命令识别，也减少 MultiNet 命令表复杂度。

当前路线用于满足明确的“你好小布”唤醒与静音待命需求；MultiNet 的内存/CPU 代价
没有消失。本机 `0.1.0.202612172127` 启动时 `After AFE create` 的
`minimal sram` 为 **7,784 B**，低于正式发布的 30 KB 目标，尚不能视为长期稳定
方案。

正式演进优先级不变：

1. **C（乐鑫官方定制 WakeNet）**：唯一“零额外 RAM/CPU、效果最好”的路线，需要
   商务询价与等待，报价与周期以乐鑫为准。
2. **B（microWakeWord 自训）**：免费替代路线。先训「你好小布」模型并做真机
   唤醒率/误唤醒验收，通过后再移植。
3. **E（现成 WakeNet「你好小智」）**：只作为没有 C/B 时的稳定兜底，和当前产品
   要求的「你好小布」不一致，因此当前目标板没有采用。

> 不做 D 作为主路线：自训 WakeNet 需要训练环境和数据，产出与库版本兼容性
> 无法保证，投入产出比低于 C/B。

## 5. 方案 A 的落地步骤（临时验证用）

```sh
python scripts/build.py study-ai/study-s3-epaper75-simplex \
  --name study-epaper-75-simplex \
  --language zh-CN --wake-word custom \
  --custom-wake-word "ni hao xiao bu" --custom-wake-word-display "你好小布"
```

- 当前 `scripts/build_study_firmware.ps1` 与 `scripts/publish_study_firmware.ps1`
  已为 `study-epaper-75-simplex` 默认附带上述 custom 参数；其他板仍按全局
  `-WakeWord` 参数构建。
- 拼音必须**小写、空格分隔**；`scripts/build.py` 的 `_wake_word_sdkconfig_options`
  会校验（`[a-z ]+`），并写入：
  - `CONFIG_USE_CUSTOM_WAKE_WORD=y`
  - `CONFIG_SR_MN_CN_MULTINET7_QUANT=y`
  - `CONFIG_CUSTOM_WAKE_WORD="ni hao xiao bu"`
  - `CONFIG_CUSTOM_WAKE_WORD_DISPLAY="你好小布"`
  - `CONFIG_CUSTOM_WAKE_WORD_THRESHOLD=20`
- **必须连 assets 分区一起烧**（模型在 assets，`partitions/v2/16m.csv` 里偏移
  `0x800000`）。只烧 app 会“应用是新的、模型是旧的”，AFE 静默退回其他引擎——
  这正是上次误判“堆调优无效”的原因。烧 `merged` 镜像最省事。
- 可尝试 `multinet_->switch_loader_mode(data, ESP_MN_LOAD_FROM_FLASH)`
  （mn7 支持，ESP-SR 头文件里有 `esp_mn_iface_op_switch_loader_mode_t`），
  把更多权重放 Flash，换 `config.h` 的堆参数：
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=8192` /
  `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=131072`，实测 `After AFE create` 那行。
  注意：堆调优此前**从未被真正验证**（旧结论已更正）。
- 服务端 `wakeup_words` 必须包含「你好小布」（可同时保留「你好小智」兼容其他
  板），否则上报的唤醒文本不会被识别为唤醒词（服务端按
  `filtered_text in conn.config["wakeup_words"]` 判断）。

### 5.1 与静音待命的协作

当前分工是“后端判断安静意图、设备执行、设备本地负责再唤醒”：

```text
已连接聆听：「小布，安静」
  → 服务端 ASR → 学习闸门 _enter_sleep()
  → 重置服务端学习会话
  → MCP self.device.enter_sleep {}
  → 设备关闭语音通道、停止播放、清队列，回 idle
  → 保持 MultiNet 运行，等待「你好小布」

安静待命：「你好小布」
  → 本地 MultiNet 命中
  → 清除 sleep_mode_ → BeginWakeWordInvoke()
  → 重连服务端并开始聆听
```

设备没有新增“睡眠”状态机状态，只使用 `Application::sleep_mode_` 标志。这里的
睡眠是静音待命，不是 ESP32 deep sleep；deep sleep 会停掉 AFE/MultiNet，无法
继续本地监听。由于安静指令依赖服务端 ASR，它必须在设备仍上行音频的聆听阶段
说；待命后则只能靠本地唤醒词恢复。

## 6. 方案 B 的落地步骤（microWakeWord）

1. 用 ESPHome microWakeWord 的训练 notebook 训「你好小布」：Piper 中文 TTS 生成
   样本 + 加噪增广；先在 PC 上用真机录音做离线验证（唤醒率/误唤醒率）。
2. 移植推理：`esp-tflite-micro` + 流式 40 ms 特征前端，做成 IDF 组件（主要工作量）。
3. 接进固件：新建 `main/audio/wake_words/micro_wake_word.{h,cc}` 实现 `WakeWord`
   接口，模仿 `CustomWakeWord` 的接法——`AfeAudioEngine::HandleWakeWordResult()`
   已把 AFE 输出喂给外部检测器，加一个 `WakeDetector::kMicroWakeWord` 分支。
4. 配置链：`main/Kconfig.projbuild` 的 `WAKE_WORD_TYPE` 加选项 →
   `scripts/build.py` 加别名/模型名 → `main/CMakeLists.txt` /
   `scripts/build_default_assets.py` 打包模型。
5. `GetWakeWords()` 返回「你好小布」，启动提示才会显示正确。

## 7. 方案 C 的落地步骤（定制 WakeNet）

1. 向乐鑫提交唤醒词定制需求，拿到模型目录（结构与现成 `wn9_*` 相同）。
2. 把模型放进 ESP-SR 的 model 目录。注意 `managed_components/` 是 vendor 目录，
   `AGENTS.md` 禁止手改；要么做成项目内组件，要么在构建时打补丁。
3. 在 ESP-SR 的 `Kconfig.projbuild` 里加 `config SR_WN_WN9_XXX`，才能用
   `--wake-word wn9_xxx`。
4. 固件代码无需改：`AfeAudioEngine` 走 `CONFIG_SR_WN_*` 选模型。
5. 同步改服务端 `wakeup_words`（见 §5）。

## 8. 验收标准

无论走哪条路线，都要在同一块 `study-tft-18` 上验证：

| 项 | 标准 |
|---|---|
| 启动日志 | `Model 0:` 是预期模型；`After AFE create: free=… min=… largest=…` 内部 RAM 留足余量 |
| 唤醒 | 正常语速、1 m 内连续 10 次唤醒 ≥ 9 次 |
| 误唤醒 | 1 小时家庭背景音（电视/说话）误唤醒 ≤ 1 次 |
| 稳定性 | 连续对话 30 分钟 + 完整一轮听写，无 `Cache error`、无看门狗重启 |
| 服务端 | `listen/detect` 上报的文本与 `wakeup_words` 一致；关闭唤醒开场白后无多余语音 |
| 安静待命 | 说「小布，安静」无 TTS；BOOT 不打开会话；仅「你好小布」可恢复监听并重连 |
| 内存 | `minimal sram` 不低于 30 KB（WakeNet 参考值约 58.8 KB） |
| CPU | 需要时开 `CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS`，比较多轮对话占用 |

CPU 无法只靠推理给出确切百分比；仓库里只测过 RAM。要下结论必须实测
`vTaskGetRunTimeStats` 的对比数据。
当前 MultiNet 临时构建的 `minimal sram=7,784 B` 尚未达到正式发布门槛；验收表
中的 30 KB 是 B/C 正式方案的上线门槛。

## 9. 风险与注意事项

| 风险 | 说明 | 缓解 |
|---|---|---|
| 只烧 app 不烧 assets | 模型与固件不匹配，AFE 静默退回 | 烧 merged；启动日志核对 `Model 0` |
| ota 槽位 | 设备按 otadata 启动，切槽后可能仍跑旧镜像 | 必要时两个 ota 槽都写；擦 NVS 或配网页重置 |
| MultiNet 内存 | +45 KB 内部 RAM，Wi-Fi 收包缓冲回退 PSRAM 会崩 | 先实测 `min sram`；不达标不发布 |
| MultiNet 稳定性 | 当前临时实现已能启动，但内部 RAM 余量低、CPU 占用高 | 连续对话/听写/待命时观察 Cache error；正式发布切 B/C |
| 服务端唤醒词表 | 设备上报文本不在 `wakeup_words` 里，会被当成普通对话交给 LLM | 改固件同时改服务端配置 |
| 显示文本 | `--custom-wake-word-display` 只影响上报/提示，不是声学模型 | 别把显示文本当成“换词成功” |
| WakeNet 定制周期 | 商务流程不可控 | 先用 E/B 兜底，不阻塞发布 |
| 安静指令链路 | 服务端只在设备上行音频时能识别「小布，安静」；静音后不连接服务端 | 静音待命期间只允许本地「你好小布」恢复，不设计服务端唤醒 |

## 10. 当前状态与下一步

- `study-s3-epaper75-simplex` 固件 `0.1.0.202612172127` 已烧录到 COM7：
  `Model 1: mn7_cn`，唯一活动命令 `ni hao xiao bu`（显示「你好小布」）；
  `.111` 服务端 `wakeup_words` 已包含「你好小布」，并部署了
  「小布，安静」→ `self.device.enter_sleep` 的静音闸门。
- 已验证：固件编译、模型资源写入、启动日志、工具注册、服务端模拟器与 `.111`
  实时假设备 MCP 调用。**待真机确认**：实际语音唤醒率、安静待命后 BOOT 被抑制、
  「你好小布」恢复连接，以及长时间待命/听写的内存稳定性。
- 正式路线下一步：
  - B：搭 microWakeWord 训练与离线验证环境，先验证中文「你好小布」；
  - C：发起定制 WakeNet 询价；
  - 在 B/C 落地前，当前 MultiNet 固件只作为目标板临时功能实现，不把
    `minimal sram=7,784 B` 宣称为最终稳定版本。
- 本文档随路线推进更新“当前采用路线”和“当前状态”两节，保留其余路线作为备选记录。
