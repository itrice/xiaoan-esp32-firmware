# Study M1 Core 刷写与验证

## 构建目标

仅支持 `study-ai/study-s3-epaper75-simplex` 目标板，启用
`CONFIG_STUDY_M1_CORE=y`。当前板级配置是单台实验设备使用的测试构建，同时启用
`CONFIG_STUDY_M1_ENV_SWITCH=y`，编译期包含两个 Agent origin：

```text
prod  http://192.168.1.66:18000
dev   http://192.168.1.66:18100
```

M1 的 OTA 地址由当前环境的 Agent origin 动态生成
`origin + "/xiaozhi/ota/"`，不再使用固定的 `CONFIG_OTA_URL`。完整终端设计、NVS
迁移、缓存隔离和真机清单见
[`docs/study-m1-environment-switching-zh.md`](study-m1-environment-switching-zh.md)。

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

## 测试固件双环境切换

同一块 `study-s3-epaper75-simplex` 在测试构建中可分别绑定 `dev` 和 `prod`：

```powershell
.\scripts\switch_study_environment.ps1 -Port COM7 -Environment status
.\scripts\switch_study_environment.ps1 -Port COM7 -Environment dev
.\scripts\switch_study_environment.ps1 -Port COM7 -Environment prod
```

也可以直接连接 115200 baud UART console，在 `xiaoan>` prompt 下输入
`env status`、`env dev` 或 `env prod`。切换先把下一启动环境写入 NVS，当前这次
启动继续固定旧 profile，随后重启；新启动会先清理旧环境缓存再进入目标环境。每个
环境首次使用需扫码绑定一次，之后切换不再要求重新扫码。`status` 不输出 token。

- 现有已绑定 prod 的设备升级后，旧固定 key 迁入 prod profile，可直接执行
  `env prod` 或保持默认 prod。
- 首次执行 `env dev` 后屏幕应显示 `DEV` 与二维码；扫码绑定后自动重启，之后
  `env status` 应为 `environment=dev`、`paired=yes`。
- 每次实际切换都会清除旧 `cache_epoch`、事件 outbox 和页面缓存；应在学习结束并
  完成同步后再切换，离线缓存需在新环境重新下载。
- 长按 BOOT 只清除当前环境凭据，不改变环境，也不删除另一环境绑定；重启后的
  启动清理会撤销当前环境的本地 M1 状态，然后进入扫码绑定。
- 此开关只用于实验测试；**正式生产发布前必须把板级配置中的
  `CONFIG_STUDY_M1_ENV_SWITCH` 改为 `n`，并移除 dev origin。**

## 分区迁移与首次刷写

`study-s3-epaper75-simplex` 使用独立分区表 `partitions/v2/16m_study.csv`：

| 分区 | 偏移 | 大小 | 用途 |
|---|---:|---:|---|
| `assets` | `0x800000` | 7 MB | 语音模型和资源 |
| `study_data` | `0xF00000` | 1 MB | M1 安全页面缓存、事件 outbox、`cache_epoch` |

聊天/学习模式锁 `mode_locked` 保存在普通 NVS 的 `study_m1` 命名空间，不在
`study_data` 中；长按 BOOT 重置配对时会同时清除它。学习会话完成、过期、中止、
重连和重启不会清除该键，只有 Agent 在学习后端确认结束后发送
`self.study.set_mode {active:false}` 才解除。

不再使用的 1 MB `assets` 尾部空间被独立 NVS 分区替代，不修改全局
`partitions/v2/16m.csv`，也不会影响其他板型。

从旧的 8 MB `assets` 分区表升级时，**首次**必须通过 USB 写入新分区表、固件和
同一构建生成的不超过 7 MB 资源包。OTA 只升级应用，不会替换设备 Flash 中的分区表。
如果设备仍保留旧分区表，固件会记录 `M1 persistent storage unavailable`，继续以
在线模式运行，不修改旧 `assets` 分区。

首次写入前确认：

1. 设备已停止学习并完成联网同步，未确认事件不应无限期留在旧固件内存中；
2. 构建产物来自同一 commit/board，资源包大小不超过 7 MB；
3. 不覆盖 `0x9000` 的 `nvs` 分区，除非本来就要重置 Wi-Fi/设备凭据；
4. 不启用 Secure Boot、Flash 加密或任何不可逆 eFuse。

使用已激活 ESP-IDF 的 `idf.py flash`，或把同一构建的 bootloader、
`partition-table.bin`、OTA 应用和 `assets` 一起烧写到设备。烧写后首次启动会初始化
`study_data`；日志中不得出现设备令牌、题目正文或答案。

### 回滚旧分区表

`study_data` 与旧 8 MB `assets` 的最后 1 MB 重叠，回滚前必须按以下顺序执行：

1. 联网等待事件 outbox 清空并确认服务端 ACK，备份设备配网/凭据流程不变；
2. 停止设备并烧回旧 `partitions/v2/16m.csv`、对应旧固件和完整旧 `assets`；
3. 旧固件首次使用 8 MB `assets` 时覆盖 `study_data` 区域，因此不能回滚缓存或
   未发送事件；如果旧资源校验失败，重新刷入旧完整资源包；
4. 需要恢复本版本时，重新执行上面的首次刷写流程，设备重新保存新的 `cache_epoch`。

回滚只影响设备端缓存和待发事件，不涉及学习后端数据库。

## 获取设备凭据

### 推荐：终端扫码动态绑定

启用双环境的测试固件由 `InitializeDeviceProfiles()` 保证存在当前 profile；设备
先完成 Wi-Fi 配网，不要求手工写入长期 token。上电联网后，若当前环境没有凭据，
终端向该环境的 Agent 领取短时绑定申请并显示二维码；家长登录对应环境 Web 后扫描
二维码，在 `/pair?claim=...` 确认孩子。终端轮询到批准结果后领取
`device_id(publicId)` 与 `device_token`，写入当前环境专属 key 并自动重启。

- 二维码只含 claim 编号，不含长期设备令牌或轮询密钥；
- 默认 10 分钟有效，只能领取一次，过期后终端自动生成新二维码；
- `PUBLIC_WEB_URL` 决定二维码指向的 Web 地址，本地默认
  `http://192.168.1.66`，可由后端 ConfigMap 覆盖；
- 长按 BOOT 后保留 Wi-Fi、环境选择和另一环境凭据，只清除当前环境的设备 ID/token
  并重启；启动阶段因凭据缺失而 fail-closed 清理本地 M1 状态，再进入当前环境
  扫码绑定。

### 手工写入 NVS（调试/离线兜底）

1. 用家长账号在 `家长中心 → 设备管理` 生成一次性配对码，或先在受控环境完成扫码。
2. `device_id` 必须是后端设备 `publicId`。它与 OTA、WebSocket、页面和音频请求
   中的 `Device-Id` 一致。
3. 令牌只保存在本机临时文件、运行设备的 NVS 或受控 Secret 中；不得写入源码、
   提交记录、命令历史、串口日志或截图。

## 写入 NVS 凭据

### 启用双环境切换的测试固件

固件从 NVS namespace `study_m1` 读取以下 key；key 长度均不超过 15 字节：

| Key | 示例/值 | 说明 |
|---|---|---|
| `env` | `prod` / `dev` | 当前环境 |
| `dev_origin` | `http://192.168.1.66:18100` | 规范化 dev Agent origin |
| `prod_origin` | `http://192.168.1.66:18000` | 规范化 prod Agent origin |
| `dev_device_id` | dev 配对 `publicId` | dev 设备身份 |
| `prod_device_id` | prod 配对 `publicId` | prod 设备身份 |
| `dev_token` | 高熵令牌 | dev 凭据；不得写入仓库或日志 |
| `prod_token` | 高熵令牌 | prod 凭据；不得写入仓库或日志 |
| `cache_env` | `dev` / `prod` | 持久缓存所属环境，由固件在完整清理后维护，不要手工伪造 |

推荐通过扫码让固件保存凭据。确需调试兜底时，仓库外临时 CSV 可这样填写（只示范
prod 已绑定、dev 待扫码；有意不写 `cache_env`，启动清理成功后由固件写入）：

```csv
key,type,encoding,value
study_m1,namespace,,
env,data,string,prod
dev_origin,data,string,http://192.168.1.66:18100
prod_origin,data,string,http://192.168.1.66:18000
prod_device_id,data,string,prod_xxxxxxxx
prod_token,data,string,REPLACE_WITH_PAIRED_TOKEN
```

### 未启用环境切换的固件

`CONFIG_STUDY_M1_ENV_SWITCH=n` 时仍使用旧的单环境 key：

| Key | 示例 | 说明 |
|---|---|---|
| `agent_origin` | `http://192.168.1.66:18100` | 运行时 origin；末尾斜杠会被忽略 |
| `device_id` | `dev_xxxxxxxx` | 后端配对返回的 `publicId` |
| `device_token` | 高熵令牌 | 后端配对返回；不要写入仓库 |

ESP-IDF 6.1 的设备 NVS 分区为 `0x9000`，大小 `0x4000`。先在仓库外创建临时
CSV，例如 Linux 下 `/tmp/study_m1.csv`（以下为旧单环境格式）：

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

终端任一时刻只访问当前环境 Agent 的 TCP 端口（OTA、WSS、页面、音频同一源站）：

| 环境 | Agent 业务端口 | 健康检查端口 |
|---|---:|---:|
| `prod` | `18000` | `18003` |
| `dev` | `18100` | `18103` |

健康检查端口供运维使用，不是终端业务入口。

若 Windows 防火墙启用，可仅在局域网放行：

```powershell
New-NetFirewallRule -DisplayName "xiaoan-agents-18000-18100" `
  -Direction Inbound -Protocol TCP -LocalPort 18000,18100 `
  -RemoteAddress LocalSubnet -Action Allow
```

当前两个环境的局域网 Agent：

```text
prod Agent / WS / 页面 / 音频：192.168.1.66:18000
prod 健康检查：192.168.1.66:18003
dev Agent / WS / 页面 / 音频：192.168.1.66:18100
dev 健康检查：192.168.1.66:18103
```

终端只访问配置的 Agent 源站，不访问学习后端或 OCR。`m1-core` 固定使用
WebSocket，不会在 OTA 失败后回退到 MQTT。

## 真机验证顺序

1. 上电后先执行 `env status`，确认当前环境、origin 和 `paired`；测试固件状态条
   应显示 `PROD` 或 `DEV`，日志不得出现 `device_token`。
2. 对当前未绑定环境清空/长按重置后上电，确认屏幕出现二维码；家长扫码并确认
   孩子后，终端只保存当前环境凭据并重启。首次切到 dev 的绑定、切回 prod 无需
   重绑，以及重复切换到同一环境不重启/不清缓存，按
   [`study-m1-environment-switching-zh.md`](study-m1-environment-switching-zh.md)
   的 10 项清单逐条验收。
3. 上电后确认 `logs` 出现当前环境 origin 的 OTA 成功和 WebSocket 连接；错误或撤销的令牌必须被
   拒绝。家长中心设备页应在 90 秒内显示“在线”。
4. 唤醒“你好小安”，说“开始英语听写”或“开始语文听写”。
5. Agent 调用受控 MCP：
   - `self.study.status_text`；
   - `self.study.show_page(page_id)`，页面必须为 48,000 字节、无压缩、
     `application/octet-stream`、有效 ETag；
   - `self.study.play_dictation_audio(audio_id, "normal")`，请求必须携带
     `Authorization` 与 `Device-Id`。
    - `self.study.set_mode(active=true)`；终端必须立即停止正在播放的音乐和番茄钟。
5. 听写进行中按一次 BOOT 键：终端发出
   `device.event(name="request_audio_replay")`，页面音频重播。暂停状态下按键发出
   `resume_session`。活跃数学任务没有单键动作，按键被安全忽略，不会误开通用聊天。
6. 学习模式中尝试普通聊天、播放共享音乐、开始或继续番茄钟，Agent 应返回固定拒绝
   文本且不调用 LLM；设备本地也不得恢复播放或计时。完成、中止或自然过期后仍保持
   学习锁；明确说“结束学习”且后端确认终止后，才解除锁定并恢复聊天模式。
7. 聊天模式下验证共享音乐：Agent 只通过 `self.music.next` 下发不透明 `media_id`，
   终端请求同源 `/device/v1/media/{media_id}` 时必须携带 `Device-Id` 与
   `Authorization`。401/403/404 应停止播放并清除播放器凭据，409 模式未确认时可重试。
   旧公开 `/music/pomodoro/*` 必须不可用。
8. 番茄钟验证开始、暂停、继续、停止；暂停后剩余时间保持，继续后从剩余时间恢复，
   进入学习模式时立即清零并停乐。
9. 完成一次学习会话后重启终端，确认 `self.study.status` 仍返回“学习模式锁定中”；
   Agent 重启并重新完成 MCP 状态查询后才恢复同一模式。
10. 语音控制：
    - “音量大一点/小一点”每次变化 10%，边界不超过 0%～100%；
    - “音量调到 80%/减到 20%”设置到对应百分比，重启后仍保持；
    - “字体大一点/小一点/恢复默认”改变当前学习页字号，重启后保持；切换字号后
      断网不得显示旧字号的离线页面；
    - “小安安静”立即静音且不播放确认语，普通说话不能唤醒，只有本地
      “你好小安”恢复；学习模式下安静待命再唤醒后仍保持学习锁。
11. 断网或弱网重连：已收到过 ACK 的后端会话会先自动发送 `resume_session`，随后
   重发未 ACK 的原始事件；同一事件在 ACK 前保持相同 `event_id` 和 `seq`。
12. OTA 激活完成后，固件把响应中的 `cache_epoch` 交给学习工作线程；缺失、非法或
   为 0 时按撤销处理。代次变化或本机缓存不可信时，先撤销旧持久代次，再清空旧页面、
   离线缓存和未确认事件，全部成功后才保存新代次。清理或写入失败时保持不可信，
   重启后也不得复活旧缓存。页面 200 响应也会再次校验并建立代次。
13. 在线拉取安全题面后断网并重启：`study_data` 恢复未确认 outbox 和经 SHA-256/CRC
   校验的页面；页面未过期且设备时钟可信时可离线显示，过期、篡改或布局不符时拒绝。
14. 同一页面再次请求返回 304，且响应头中的布局、页面类型、到期时间和
   `cache_epoch` 必须与本地校验页一致；不一致或元数据非法时清页，不进入离线回退。
15. 409/410 或鉴权失败时旧页面被清空，绝不把上一题或答案留在屏幕上；改绑/吊销后
    `cache_epoch` 递增，设备先撤销旧持久代次，再清页面、离线缓存和未确认事件，
    全部成功后才保存新代次。
16. 在家庭端撤销设备或改绑孩子后，页面、音频、OTA 与 WSS 都必须无法继续访问；
   长按 BOOT 后终端应能重新进入扫码绑定。
17. 用音频、页面、共享音乐和模式切换连续运行至少 15 分钟，检查无看门狗、堆耗尽、重复入账或
   屏幕残页。

当前 dev 链路使用明文 HTTP/WS，仅限受控局域网验证。生产环境必须切换为
HTTPS/WSS、受控凭据存储和签名 OTA；本任务不启用 Secure Boot、Flash 加密或任何
不可逆 eFuse。
