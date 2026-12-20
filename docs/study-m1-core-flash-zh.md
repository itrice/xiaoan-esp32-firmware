# Study M1 Core 刷写与验证

## 构建目标

仅支持 `study-ai/study-s3-epaper75-simplex` 目标板，启用
`CONFIG_STUDY_M1_CORE=y`，默认 OTA 地址为：

```text
http://192.168.1.66:18100/xiaozhi/ota/
```

使用 ESP-IDF `release/v6.1` 或与仓库 CI 一致的环境，先激活 ESP-IDF：

```bash
source "$IDF_PATH/export.sh"
idf.py --version
python scripts/build.py study-ai/study-s3-epaper75-simplex \
  --name study-epaper-75-simplex \
  --language zh-CN \
  --wake-word wn9_nihaoxiaoan_tts2 \
  --artifacts /tmp/xiaoan-m1-artifacts
```

若机器已配置 `scripts/activate_idf.ps1`，可在 PowerShell 中激活后执行同一
`scripts/build.py` 命令。`--artifacts` 会生成带版本号的
`study-ai-study-epaper-75-simplex_v<version>_app.bin` 和
`study-ai-study-epaper-75-simplex_v<version>_merged.bin`。

`merged.bin` 用于整机 USB 烧录；它不包含设备凭据。不要提交 `build/`、
`managed_components/` 或任何生成镜像。

## 获取设备凭据

1. 用家长账号在现有配对流程中为设备生成 `publicId` 和一次性高熵
   `device_token`。
2. 记录后端设备页面显示的 `publicId`。它与 OTA、WebSocket、页面和音频请求
   中的 `Device-Id` 必须一致。
3. 令牌只保存在本机临时文件、运行设备的 NVS 或受控 Secret 中；不得写入源码、
   提交记录、命令历史、串口日志或截图。

## 写入 NVS 凭据

固件从 NVS namespace `study_m1` 读取三个字符串：

| Key | 示例 | 说明 |
|---|---|---|
| `agent_origin` | `http://192.168.1.66:18100` | 仅局域网 dev 使用；末尾斜杠会被忽略 |
| `device_id` | `dev_xxxxxxxx` | 后端配对返回的 `publicId` |
| `device_token` | 高熵令牌 | 后端配对返回；不要写入仓库 |

ESP-IDF 6.1 的设备 NVS 分区为 `0x9000`，大小 `0x4000`。先在仓库外创建临时
CSV，例如 Linux 下 `/tmp/study_m1.csv`：

```csv
key,type,encoding,value
study_m1,namespace,,
agent_origin,data,string,http://192.168.1.66:18100
device_id,data,string,dev_xxxxxxxx
device_token,data,string,REPLACE_WITH_PAIRED_TOKEN
```

用已激活的 ESP-IDF Python 环境生成 NVS 镜像：

```bash
python "$IDF_PATH/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py" \
  generate /tmp/study_m1.csv /tmp/study_m1.bin 0x4000
```

若当前环境使用 IDF 6.x 模块入口，也可执行：

```bash
python -m esp_idf_nvs_partition_gen generate \
  /tmp/study_m1.csv /tmp/study_m1.bin 0x4000
```

生成后立即限制文件权限，刷写完成即删除 CSV/NVS 临时文件。向 `0x9000` 写入该
镜像会重建整个 NVS 分区，因此原有的 Wi-Fi 配网信息会一并清除；首次启动后按板载
配网流程重新连接家庭 Wi-Fi。

## USB 编译并烧录

在 Windows PowerShell 中先确认串口和 ESP-IDF 环境：

```powershell
[System.IO.Ports.SerialPort]::GetPortNames()
. $env:IDF_PATH\export.ps1
idf.py --version
```

首次切换或需要干净整机烧录时，使用 `merged.bin`，随后单独写入 NVS：

```powershell
python -m esptool --chip esp32s3 -p COM5 -b 460800 `
  write_flash 0x0 study-ai-study-epaper-75-simplex_v<version>_merged.bin
python -m esptool --chip esp32s3 -p COM5 -b 460800 `
  write_flash 0x9000 study_m1.bin
```

如果已在本机完成规范构建，也可用 `idf.py -p COM5 flash` 烧录固件；它不会写入
`nvs` 分区。新设备仍需上述 `0x9000` 的 NVS 镜像。将 `COM5` 换成实际端口。

串口观察：

```powershell
idf.py -p COM5 monitor
```

## 局域网端口

终端只需要访问 Agent 的 TCP `18100`（OTA、WSS、页面、音频同一源站）。
`18103` 是健康检查端口，供运维或验证脚本访问，不是终端业务入口。

若 Windows 防火墙启用，可仅在局域网放行：

```powershell
New-NetFirewallRule -DisplayName "xiaoan-agent-dev-18100" `
  -Direction Inbound -Protocol TCP -LocalPort 18100 `
  -RemoteAddress LocalSubnet -Action Allow
```

新 Agent dev：

```text
Agent / WS / 页面 / 音频：192.168.1.66:18100
健康检查：192.168.1.66:18103
```

终端只访问配置的 Agent 源站，不访问学习后端或 OCR。`m1-core` 固定使用
WebSocket，不会在 OTA 失败后回退到 MQTT。

## 真机验证顺序

1. 上电后确认 `logs` 出现 OTA 成功和 WebSocket 连接；错误或撤销的令牌必须被
   拒绝。串口日志不得出现 `device_token`。
2. 唤醒“你好小安”，说“开始英语听写”或“开始语文听写”。
3. Agent 调用受控 MCP：
   - `self.study.status_text`；
   - `self.study.show_page(page_id)`，页面必须为 48,000 字节、无压缩、
     `application/octet-stream`、有效 ETag；
   - `self.study.play_dictation_audio(audio_id, "normal")`，请求必须携带
     `Authorization` 与 `Device-Id`。
4. 听写进行中按一次 BOOT 键：终端发出
   `device.event(name="request_audio_replay")`，页面音频重播。暂停状态下按键发出
   `resume_session`。活跃数学任务没有单键动作，按键被安全忽略，不会误开通用聊天。
5. 断网或弱网重连：已收到过 ACK 的后端会话会先自动发送 `resume_session`，随后
   重发未 ACK 的原始事件；同一事件在 ACK 前保持相同 `event_id` 和 `seq`。
6. 同一页面再次请求返回 304，不清除本地 ETag，也不重复刷屏；409/410 或鉴权失败
   时旧页面被清空，绝不把上一题或答案留在屏幕上。
7. 在家庭端撤销设备或改绑孩子后，页面、音频、OTA 与 WSS 都必须无法继续访问。
8. 用音频、页面和按键连续运行至少 15 分钟，检查无看门狗、堆耗尽、重复入账或
   屏幕残页。

当前 dev 链路使用明文 HTTP/WS，仅限受控局域网验证。生产环境必须切换为
HTTPS/WSS、受控凭据存储和签名 OTA；本任务不启用 Secure Boot、Flash 加密或任何
不可逆 eFuse。
