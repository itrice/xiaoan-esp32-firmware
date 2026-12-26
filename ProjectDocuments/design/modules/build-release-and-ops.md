# 模块设计：构建、发布与运维

> 对应代码：`scripts/build.py`、`scripts/build_default_assets.py`、
> `scripts/publish_study_firmware.ps1`、`scripts/flash_study_firmware.ps1`、
> `deploy/k3s/study-backend/`、`scripts/study_logs.sh`、
> `scripts/study_log_server.py`。

## 1. 构建

环境：ESP-IDF `release/v6.1`（本机在
`/home/itrice/projects/SSAA/toolchain/esp-idf`，用 `source export.sh`）。

```sh
python3 scripts/build.py study-ai/study-s3-tft18 --name study-tft-18 \
  --language zh-CN --wake-word wn9_nihaoxiaoan_tts2 \
  --artifacts /mnt/extend/WorkingExtend/esp32-bin
```

`scripts/build.py` 负责：

- 从板级 `config.json` 读 `manufacturer/type/version/target/builds`，
  合并 `sdkconfig_append` 与命令行覆盖（语言、唤醒词、OTA URL、build options）；
- 校验所选符号在最终 `sdkconfig` 中生效（`_validate_configured_symbols`）；
- 重新生成 `sdkconfig`（每次构建从干净配置开始，模型默认全关）；
- 设置 `XIAOZHI_PROJECT_VER` → 进入 app descriptor；
- `idf.py build` → `merge-bin` → 可选复制版本化产物。

## 2. 版本与产物命名

- 板级 `config.json` 写 `"version": "0.1.0"`；
- 构建时追加 `yyyymmddHHMM`：`0.1.0.202612101515`；
- 版本是纯数字点分，OTA 比较可正确判断“更新”；
- 串口启动日志：`Firmware study-tft-18/0.1.0.202612101515`；
- `--artifacts DIR` 产出：
  - `study-ai-study-tft-18_v0.1.0.202612101515_app.bin`
  - `study-ai-study-tft-18_v0.1.0.202612101515_merged.bin`
- 没写 `version` 的板沿用仓库默认 `2.6.0`，不影响原有发布脚本。

共享盘发布：`scripts/publish_study_firmware.ps1` 依次构建四块 study 板
（`study-tft-18`、`study-epaper-75`、`study-epaper-75-simplex`、`reterminal-e1001`），
把版本化镜像写入 `\\192.168.1.66\Extend\WorkingExtend\esp32-bin` 并刷新
`SHA256SUMS.txt`。

## 3. 烧录

### 3.1 镜像、偏移与分区

| 镜像 | 偏移 | 何时用 |
|---|---|---|
| `merged.bin` | `0x0` | 首次/大版本；会覆盖 NVS，可能丢 Wi-Fi |
| `xiaozhi.bin`（app） | `0x20000`（16m 表 ota_0） | 只改代码，保留 Wi-Fi |
| `generated_assets.bin` | `0x800000`（16m 表） | **换唤醒引擎/模型、换字体** |

- 16MB 板（`study-tft-18`、`study-epaper-75`、`study-epaper-75-simplex`）：
  `partitions/v2/16m.csv`（ota_0 `0x20000`，assets `0x800000` 8MB）；
- E1001 32MB 板：`partitions/v2/32m.csv`（ota_0 `0x200000`，assets `0xA00000` 16MB），
  烧录要带 `--flash-size 32MB`。
- **E1001 的 app 偏移是 `0x200000`，不是 `0x20000`**；按 16m 表的偏移烧到 E1001
  会压掉 `nvsfactory`/`nvs`，Wi-Fi 配置全丢。
- **只烧 app 会让应用与 assets 里的模型不一致**，AFE 会静默退回其他引擎——
  换唤醒词时必须烧 merged 或单独烧 assets。

### 3.2 用脚本烧（推荐）

`scripts/flash_study_firmware.ps1` 是唯一入口，封装了 esptool 的单镜像写入、
端口自动识别和失败提示。**在插着板子的 Windows 上、仓库根目录运行**
（WSL 里看不到 COM 口，也没有 Windows 的 esptool）：

前置：Windows 的 `python` 能 `python -m esptool version`（`pip install esptool`，
或用 ESP-IDF 自带的 python 环境）。脚本会自己尝试 `. scripts\activate_idf.ps1`，
该文件不存在时跳过，所以有独立 esptool 也能烧。

> **默认镜像是最新版本化 merged，且跨板型选**（按文件名倒序，`study-tft-18`
> 会排在 `study-epaper-75-simplex` 前面）。烧之前先看脚本打印的文件名；不确定
> 是哪块板就用 `-Firmware` 显式指定——把另一块板的镜像烧进本板会让 OTA 身份
> 与硬件接线不匹配。

```powershell
# 先看有哪些串口（插拔一次对比更准）
.\scripts\flash_study_firmware.ps1 -List

# 默认烧共享盘上最新版本化的 merged 镜像（文件名自带版本号）
.\scripts\flash_study_firmware.ps1 -Port COM5

# 只更新应用、保留 Wi-Fi：写 build\xiaozhi.bin 到 0x20000
.\scripts\flash_study_firmware.ps1 -Port COM5 -AppOnly

# 指定镜像（例如试某一块板的旧版本）
.\scripts\flash_study_firmware.ps1 -Port COM5 `
  -Firmware \\192.168.1.66\Extend\WorkingExtend\esp32-bin\study-ai-study-tft-18_v0.1.0.202612121133_merged.bin

# 全擦再写 + 烧完直接开串口监视
.\scripts\flash_study_firmware.ps1 -Port COM5 -Erase -Monitor
```

脚本行为：

| 参数 | 作用 |
|---|---|
| （无） | 选共享盘 `<ArtifactDir>\*_v*_merged.bin` 按文件名倒序的第一个，写 `0x0` |
| `-AppOnly` | 选最新 `*_v*_app.bin` 或 `build\xiaozhi.bin`，写 `0x20000`（保留 NVS） |
| `-ArtifactDir DIR` | 换共享盘或本地目录（默认 `\\192.168.1.66\Extend\WorkingExtend\esp32-bin`） |
| `-Baud N` | esptool 波特率，默认 `460800` |
| `-Erase` | 先 `esptool erase-flash` 整片擦除 |
| `-Monitor` | 烧完 `idf.py -p <Port> monitor`（115200，Ctrl+] 退出） |

>`-AppOnly` 的偏移写死为 `0x20000`，**只能用于 16MB 的 study 板**。E1001
> 请用合并镜像（见 3.3）。

前置检查：`scripts/preflight_study.ps1 -Port COM5`，会验证串口、固件实际会调的
学习后端接口（`/api/home/summary`、两科听写队列、词音频的 OGG/单声道/24 kHz 格式）、
`build\xiaozhi.bin` 是否比源码新、以及主机单测是否通过。

### 3.3 不用脚本：直接 esptool / idf.py

Windows 上（`python -m esptool`，ESP-IDF v5+ 的命令名；v4 用下划线写法
`write_flash`，仍然兼容）：

```powershell
# 16MB study 板：整包（会覆盖 NVS，可能丢 Wi-Fi）
python -m esptool --chip esp32s3 -p COM5 -b 460800 --flash-size 16MB write-flash 0x0 build\merged-binary.bin

# 16MB study 板：只写 app，保留 Wi-Fi
python -m esptool --chip esp32s3 -p COM5 -b 460800 --flash-size 16MB write-flash 0x20000 build\xiaozhi.bin

# E1001（32MB）：整包，必须带 --flash-size 32MB
python -m esptool --chip esp32s3 -p COM3 -b 460800 --flash-size 32MB write-flash 0x0 build\merged-binary.bin

# 分区/应用分写（等价于 merged，但可只换 assets）
python -m esptool --chip esp32s3 -p COM5 -b 460800 --flash-size 16MB write-flash ^
  0x0 build\bootloader\bootloader.bin ^
  0x8000 build\partition_table\partition-table.bin ^
  0xd000 build\ota_data_initial.bin ^
  0x20000 build\xiaozhi.bin ^
  0x800000 build\generated_assets.bin
```

各处偏移以 `build\flasher_args.json` 为准（每次构建由分区表生成）；上面的
`write-flash` 分组就是它 `flash_files` 的展开。

或者用 IDF 自己的目标（会读同一份 `flasher_args.json`，无需记偏移）：

```powershell
. .\scripts\activate_idf.ps1
idf.py build flash monitor -p COM5
```

WSL 一侧（只有把 USB 串口透传进 WSL 后才有 `/dev/ttyACM*`）：

```bash
source /home/itrice/projects/SSAA/toolchain/esp-idf/export.sh
python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 write-flash 0x0 build/merged-binary.bin
```

### 3.4 烧录失败的常见原因

| 现象 | 处理 |
|---|---|
| 找不到串口 | 换数据线（不是充电线）；装 CH340/CP210x 驱动；按住 BOOT、点一下 RST、松开 BOOT 进下载模式 |
| `Failed to connect` / 校验错 | 降 `-Baud` 到 115200；检查板子是否被 `idf.py monitor` 占用 |
| 烧完还是旧版本 | 确认烧的是本次构建的文件（看串口 `Firmware <board>/<ver>`，见 3.5）；OTA 场景注意 NVS 里的 `wifi.ota_url` 优先 |
| 烧 app 后唤醒词失效 | 应用与 assets 不匹配：改烧 merged，或单独烧 `generated_assets.bin` |
| E1001 烧完连不上 Wi-Fi | 用了 `0x20000` 的 app 偏移：E1001 是 `0x200000`，重新烧 merged |

### 3.5 烧完怎么确认

串口 115200（`scripts/serial_capture.ps1 -Port COM5 -Minutes 10` 会把日志落共享盘）：

```
I (xxx) app_init: App version:      0.1.0.202612121133
I (xxx) Application: Firmware study-tft-18/0.1.0.202612121133
I (xxx) Study: study controller ready, backend http://192.168.1.66:3000, timer step 300s
I (xxx) StudyEpaper75Simplex: M1 environment: PROD
I (xxx) StudyEpaper75Simplex: board initialized
```

第一行是 app descriptor 的版本（每块 study 板都写了 `"version": "0.1.0"`，
构建时追加 `yyyymmddHHMM`）；第二行是 `BOARD_NAME/版本`，也是 OTA 与
`self.get_system_info` 上报的字符串。两者都对，才说明烧进去的是新镜像。

OTA：启动时 POST `/xiaozhi/ota/`，回包里的 `websocket.url` 决定连接地址；
M1 的 OTA origin 由当前环境 profile 决定（不再优先 `CONFIG_OTA_URL` 或
`wifi.ota_url`）；非 M1 旧路径仍保持原 NVS 优先级。

### 3.6 相关脚本一览

| 脚本 | 运行位置 | 作用 |
|---|---|---|
| `scripts/build.py` | WSL / Windows | 单板构建，可选 `--artifacts DIR` 写版本化镜像 |
| `scripts/build_study_firmware.ps1` | Windows | 批量构建四块 study 板到本地 `dist/` |
| `scripts/publish_study_firmware.ps1` | Windows | 批量构建并直接发布到共享盘 `esp32-bin`，刷新 `SHA256SUMS.txt` |
| `scripts/preflight_study.ps1` | Windows | 烧录前检查：串口、后端接口与音频格式、固件是否比源码新、单测 |
| `scripts/flash_study_firmware.ps1` | Windows | 烧录（merged / app-only / 全擦 / 烧完监视） |
| `scripts/switch_study_environment.ps1` | Windows | 测试固件串口查询/切换 `env status/dev/prod` |
| `scripts/serial_capture.ps1` | Windows | 串口抓日志到共享盘（掉线自动重连，适合抓 panic） |
| `scripts/study_logs.sh` | WSL | 跟看共享盘上的服务端/串口日志 |
| `scripts/study_log_server.py` | WSL | 局域网只读日志网页（8090） |

## 4. 服务端（xiaoan-agent）

旧 `xiaozhi-server` 的本机 Docker 与 K3s 部署已移除，不再部署或维护。
`/xiaozhi/ota/` 与 `/xiaozhi/v1/` 只是保留的小智兼容协议路径，由
`xiaoan-agent` 实现，不代表需要旧服务端。

| 用途 | prod | dev |
|---|---|---|
| Agent 源站 | `http://192.168.1.66:18000` | `http://192.168.1.66:18100` |
| OTA / WebSocket | 当前 Agent 的 `/xiaozhi/*` | 当前 Agent 的 `/xiaozhi/*` |
| 健康与就绪 | `http://192.168.1.66:18003/healthz`、`/readyz` | `http://192.168.1.66:18103/healthz`、`/readyz` |

M1 设备只连接 Agent。Agent 再通过集群内地址访问 `xiaoan-backend`；
设备不再直连学习后端，也不接受任意页面或音频 URL。

单台实验终端可在测试构建中启用 `CONFIG_STUDY_M1_ENV_SWITCH=y`，用
`scripts/switch_study_environment.ps1` 或 115200 UART 的
`env [status|dev|prod]` 在 prod/dev 间切换。每个环境首次扫码绑定一次，实际切换
会失败关闭地清理旧 `cache_epoch`、页面缓存和事件 outbox。**正式生产镜像必须
关闭该开关并移除 dev origin。**完整设计见
[`docs/study-m1-environment-switching-zh.md`](../../../docs/study-m1-environment-switching-zh.md)。

## 5. 旧固件兼容性

`study-ai/study-s3-epaper75-simplex` 的 M1 构建指向 Agent。仍在
`config.json` 中指向 `8003` 的旧板型或旧镜像未迁移，不能继续作为可部署目标；
需要时先迁移到 `CONFIG_STUDY_M1_CORE` 和设备凭据流程，再重新发布固件。

## 6. 日志与排障

串口抓取仍在共享盘 `/mnt/extend/WorkingExtend/esp32-logs/serial-capture.log`：

```bash
./scripts/study_logs.sh -f serial
python3 scripts/study_log_server.py
```

Agent 日志查看当前环境 namespace：

```powershell
kubectl --kubeconfig "$HOME\.kube\xiaoan-config" -n xiaoan-dev `
  logs deployment/xiaoan-agent -f --tail=200
kubectl --kubeconfig "$HOME\.kube\xiaoan-config" -n xiaoan-prod `
  logs deployment/xiaoan-agent -f --tail=200
```

## 7. 健康检查

```powershell
Invoke-RestMethod http://192.168.1.66:18003/healthz
Invoke-RestMethod http://192.168.1.66:18003/readyz
Invoke-RestMethod http://192.168.1.66:18103/healthz
Invoke-RestMethod http://192.168.1.66:18103/readyz
```

真机串口检查：

- 开机日志：`Firmware study-epaper-75-simplex/...`
- 环境日志：测试固件 `M1 environment: PROD` 或 `DEV`，屏幕状态条一致
- OTA 与 WebSocket：当前环境为 `http://192.168.1.66:18000/...` 或
  `http://192.168.1.66:18100/...`
- 唤醒：`Wake word detected: nihaoxiaoan`
- 可见域：`Model 0: wn9_nihaoxiaoan_tts2`
- Agent 就绪：`device connected`

## 8. 发布检查单

1. `python3 -m unittest discover -s scripts/tests -v` 通过；
2. 构建目标板，核对 `wake_word:`、`firmware_version:`、`sdkconfig_append`；
3. 若为正式镜像，确认没有 `CONFIG_STUDY_M1_ENV_SWITCH=y`、dev origin 或测试
   `env` 命令；测试双环境镜像单独标识，不得混入生产发布；
4. 产物复制到共享盘，`SHA256SUMS.txt` 已刷新；
5. 真机烧录后核对串口版本号、当前环境和 `Model 0`；
6. 验证启动问候、唤醒、对话、学习入口、听写一轮、最后一题完成语和中途结束收尾语；
7. 服务端日志确认闸门生效、无 `TypeError`、无超时；
8. 验证“开始番茄钟”→音乐循环，唤醒/播报时暂停、空闲恢复，“换一首/暂停/继续/
   停止播放/停止番茄钟”分别调用正确工具，倒计时归零后音乐停止；
9. 测试双环境构建还要完成固件仓库 `docs/study-m1-environment-switching-zh.md`
   的真机 10 项清单；
10. 记录到问题反馈的“处理记录”。
