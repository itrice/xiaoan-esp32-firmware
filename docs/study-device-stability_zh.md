# 学习助手固件稳定性记录（Cache error / 重启）

> **2026-12-17 更新**：下文“放弃 MultiNet、换回 WakeNet”记录了 12 月中旬为
> 稳定性的决定；随后目标板改为 GPIO47/21/1 并移除 RX 自动重启，用户又明确
> 要求「你好小布」唤醒，因此 `study-epaper-75-simplex` 临时重新使用 MultiNet。
> 实测启动可加载 `mn7_cn`，但 `After AFE create` 的 `minimal sram=7,784 B`，
> 内存/CPU 风险没有消失。此处仅记录历史排查；当前路线与验收门槛见
> `ProjectDocuments/design/wake-word-design.md`。

本文记录 `study-tft-18` 固件在连续对话时反复重启的完整排查过程、根因、已做的修改，
以及和官方 xiaozhi 固件的配置差异。结论性的东西放在最前面。

## 1. 现象

- 连续对话、尤其播报较长回复时，设备**无提示重启**
- 串口能抓到两种复位：
  - `rst:0x8 (TG1WDT_SYS_RST)`：任务看门狗（早期，播报长文本时）
  - `Guru Meditation Error: Core ? panic'ed (Cache error)` + `rst:0xc (RTC_SW_CPU_RST)`
- 稳态 `free sram` 约 150 KB，但 `minimal sram` 只有 **7,784 字节**

## 2. 根因

崩溃调用栈（`addr2line` 还原 `build/xiaozhi.elf`）：

```
ppTask                          ← Wi-Fi 驱动收包任务
 └ wDev_ProcessRxSucData
   └ wDev_IndicateFrame
     └ esf_buf_alloc → esf_buf_alloc_dynamic
       └ wifi_malloc
         └ malloc
           └ heap_caps_malloc_default
             └ heap_caps_malloc_base → tlsf_malloc → block_locate_free  ☠ Cache error
```

结合堆配置：

```
CONFIG_SPIRAM_USE_MALLOC=y
CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024    ← 只有 ≤1KB 的分配强制留在内部 RAM
CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=102400
```

链路是：

1. 内部 RAM 被榨到只剩 ~7.7 KB；
2. Wi-Fi 收包要分配约 1.7–2 KB 的 `esf_buf`，**超过 1024 字节的阈值**；
3. `malloc` 于是回退到 PSRAM；
4. Wi-Fi 驱动在某些缓存不可访问的上下文访问该缓冲 → **Cache error panic**。

**内部 RAM 为什么这么紧**：为支持「你好小布」，唤醒词从 WakeNet 换成了 MultiNet
（`CONFIG_USE_CUSTOM_WAKE_WORD=y` + `CONFIG_SR_MN_CN_MULTINET7_QUANT=y`），
MultiNet 比 WakeNet 多占约 45 KB 内部 RAM，把余量吃光。

## 3. 和官方固件的差异

官方烧录站可以选「你好小智 / 小爱同学 / Hi ESP」等多个唤醒词，但**它们全是 WakeNet
模型**，换的只是 `CONFIG_SR_WN_*`，引擎和内存占用不变。所以官方固件内存余量充足，
不会走到 PSRAM 回退那条路。

| | 官方（含自选唤醒词） | 本固件（你好小布） |
|---|---|---|
| 唤醒引擎 | WakeNet | **MultiNet** |
| 内部 RAM 额外占用 | — | 约 +45 KB |
| `minimal sram` | 约 54 KB | **7.8 KB** |
| 稳定性 | 正常 | Cache error 重启 |

## 4. 已做的修改

| 位置 | 修改 | 目的 |
|---|---|---|
| `main/boards/study-ai/study-s3-tft18/config.json` | `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=8192` | 让 Wi-Fi 收包缓冲强制留在内部 RAM |
| 同上 | `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=131072` | 给 DMA/内部专用分配多留余量 |
| 同上 | `CONFIG_ESP_TASK_WDT_PANIC=y` | 看门狗触发时打印任务栈而不是静默重启（调试用） |
| 服务端 `data/.config.yaml` | `VAD.SileroVAD.min_silence_duration_ms` 200 → 700 | 说话中途停顿不再被判定说完 |
| 服务端 `data/.config.yaml` | `close_connection_no_voice_time` 120 → 3600 | 通道保持常开，减少唤醒后约 1 秒的握手空窗 |

## 5. 唤醒词路线对比

| 方案 | 内部 RAM | 唤醒效果 | 成本 | 结论 |
|---|---|---|---|---|
| WakeNet 现成词（如"小爱同学"） | 低 | 最好（低延迟、低误唤醒） | 免费 | **最稳**，但词不是"小布" |
| MultiNet 自定义（当前） | 高（+45 KB） | 一般（慢、误唤醒多） | 免费 | 内存吃紧，会触发 Cache error |
| microWakeWord（自训） | 低 | 待实测 | 3–5 天开发 | 唯一能兼顾"自定义词 + 省内存" |
| 乐鑫 WakeNet 定制 | 低 | 最好 | 需商务询价（经验值数千元量级，非报价） | 效果最好但要钱要等 |

## 6. 「听不全」的两个原因

1. **唤醒后有约 1 秒空窗**：固件先编码上传唤醒前 2 秒缓存，再打开 WebSocket
   （`OpenAudioChannel()` 约 1 秒），这段时间说的话既不在缓存也没开始上传。
   → 通过服务端 `close_connection_no_voice_time` 保持通道常开缓解。
2. **VAD 静音判定过短**：`min_silence_duration_ms=200` 意味着停顿 0.2 秒就断句。
   → 调整为 700 ms。

## 7. 复现与取证方法（避免重复踩坑）

- 设备复位会**重新枚举 USB 串口**，一次性打开的串口读取会永久静默。
  用 `scripts/serial_capture.ps1`（自动重连并标记断点）。
- 把地址还原成函数：`xtensa-esp32s3-elf-addr2line -pfiaC -e build/xiaozhi.elf <addr...>`
  （必须用**与设备固件同一次构建**的 elf）。
- 判断复位类型看第一行：`rst:0x8 TG1WDT_SYS_RST` = 看门狗；`rst:0xc RTC_SW_CPU_RST`
  + `Guru Meditation` = 崩溃；`rst:0x9` / `Brownout` = 供电。

## 8. 最终处置（2026-12-08）

**结论：这块板子上放弃 MultiNet，换回 WakeNet。**

依据：

1. **唤醒引擎是唯一变量**：MultiNet 时 `minimal sram` = 7,784 字节；换回 WakeNet 后
   同一次启动序列 `minimal sram` = 58,880 字节。两者相差约 50 KB，正好对应 MultiNet
   的模型与运行开销；
2. 换回 WakeNet 后内部内存余量充足，且与官方固件（已验证稳定）的配置一致；
3. 设备稳定性优先于唤醒词的措辞——一个会重启的听写机没有使用价值。

> **更正**：早前记录过"SPIRAM 堆调优无效"（`ALWAYSINTERNAL` 提到 8192 后低水位仍是
> 7,784）。该结论**不成立**——当时只烧了 app 分区，assets 分区里仍是 MultiNet 模型包，
> AFE 找不到 WakeNet 模型便静默退回 MultiNet，所以测到的仍是 MultiNet 的占用。
> 堆调优并未被证伪，只是没有机会验证。

### 烧录注意：app 分区与 assets 分区要分清

| 内容 | 偏移 | 何时需要烧 |
|---|---|---|
| `build/xiaozhi.bin` | `0x20000`（ota_0）/ `0x410000`（ota_1） | 每次改代码 |
| `build/generated_assets.bin` | `0x800000` | **换唤醒词引擎/模型、换字体、换表情时** |

唤醒模型在 assets 里。只烧 app 会出现「应用是新的、模型是旧的、AFE 静默退回其他引擎」
的现象，表现为启动日志里 `Model 0` 与预期不符。切换 ota 槽位时还要注意：设备按
otadata 决定启动哪个槽，必要时两个槽都写。

处置方式：

| 项 | 处置 |
|---|---|
| 唤醒词 | 换回 WakeNet（`--wake-word nihaoxiaozhi`，即「你好小智」） |
| 助手人设 | 不变，仍自称「小布」（提示词里定义） |
| SPIRAM 堆调优 | **撤销**（无效且偏离官方已验证配置） |
| `CONFIG_ESP_TASK_WDT_PANIC` | 暂时保留，方便后续再出问题时取证 |
| 「你好小布」唤醒词 | 挂起，等 microWakeWord 方案（预计 3–5 天，见下方对比） |

如果以后一定要「你好小布」且保持稳定，只有两条路：microWakeWord 自训（低内存 +
自定义词，但中文效果需实测），或乐鑫 WakeNet 定制（效果最好，需商务询价）。
