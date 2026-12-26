# Study M1 测试终端 dev / prod 双环境切换设计

> 状态：已实现，待目标构建与真机验收  
> 日期：2026-12-24  
> 适用终端：`study-ai/study-s3-epaper75-simplex`  
> 适用范围：单台实验终端在 `dev`、`prod` 两个环境间切换，用于开发验证  
> 上游约束：`xiaoan/docs/PRODUCT_DEVELOPMENT_GUIDE.md`、
> `xiaoan/docs/architecture/M1-lean-architecture.md` 与
> `xiaoan/docs/architecture/study-terminal-environment-switching.md`

本设计只解决开发测试阶段的效率问题：让同一块已接入家庭网络的 ESP32 在 `dev`
和 `prod` 间切换，每个环境各扫码绑定一次，之后无需重新配网或重新烧录。它不是
学生端功能，不进入语音、MCP 或通用模型能力，也不允许生产固件保留测试切换入口。

## 1. 目标与边界

### 1.1 目标

- 串口执行 `env status`、`env dev`、`env prod` 即可查看或切换环境；
- `dev` 与 `prod` 分别保存设备身份和凭据，切换后保留另一环境绑定；
- OTA、WebSocket、页面和音频全部跟随当前环境的 `xiaoan-agent`；
- 环境变化时强制清除旧环境的页面缓存、事件 outbox 和 `cache_epoch`；
- 电子墨水屏保留区显示 `DEV` 或 `PROD`，避免误把测试设备当生产设备；
- 不改变板身份、引脚、分区表、Wi-Fi 配网和现有语音/听写协议。

### 1.2 明确不做

- 不提供 `set_backend`、任意 URL 或 NVS 任意地址配置；
- 不允许语音、ASR、LLM、MCP、Web 页面远程修改环境；
- 不通过改板型或新增 OTA 身份实现环境切换；
- 不在正式生产固件中启用串口切换命令、`dev` 地址或 `DEV` 标识；
- 不把当前实验固件的明文局域网链路当作生产安全方案。

## 2. 系统拓扑

```text
                        ┌─ prod profile ─▶ xiaoan-agent :18000 ─▶ xiaoan-backend(prod)
同一台 ESP32-S3 终端 ────┤
                        └─ dev profile  ─▶ xiaoan-agent :18100 ─▶ xiaoan-backend(dev)
```

任一时刻只激活一个 profile。设备仍只连接当前环境的 `xiaoan-agent`，不直连学习
后端；WebSocket 地址由该 Agent 的 OTA 响应下发，页面和音频路径也使用同一源站。

| 环境 | Agent / OTA / WS / 页面 / 音频 | Agent 健康检查 | 编译期配置 |
|---|---|---|---|
| `prod` | `http://192.168.1.66:18000` | `http://192.168.1.66:18003` | `CONFIG_STUDY_M1_AGENT_ORIGIN` |
| `dev` | `http://192.168.1.66:18100` | `http://192.168.1.66:18103` | `CONFIG_STUDY_M1_DEV_AGENT_ORIGIN` |

OTA 地址运行时由当前 Agent origin 生成 `origin + "/xiaozhi/ota/"`，不再使用固定的
`CONFIG_OTA_URL`。`NormalizeAgentOrigin` 会移除末尾 `/` 并拒绝非法值。

## 3. 模块职责

| 模块 | 责任 |
|---|---|
| `main/study/m1_device_core.*` | `DeploymentEnvironment`、规范名称/标签、缓存环境匹配 |
| `main/study/m1_device_config.h` | 双 profile NVS、旧 key 迁移、凭据读写、环境切换 |
| `main/study/study_controller.*` | 启动时缓存隔离、当前环境扫码绑定、当前环境授权重置 |
| `main/ota.cc` | 从当前环境 origin 生成 OTA 地址 |
| `main/display/epd_display/epd_display_75.*` | 在状态条保留区绘制 `DEV` / `PROD` |
| 目标板源码 | 启动初始化 profile，注册串口命令，长按 BOOT 重置当前环境 |
| `scripts/switch_study_environment.ps1` | 从 Windows 串口发送 `env` 命令并等待确认 |

核心规则是：环境选择只在板级/配置层；协议、页面和音频层只读取已经解析出的当前
profile，不自行推断环境。

## 4. 启动顺序

1. `app_main` 初始化 NVS 并创建应用；目标板构造函数首先调用
   `InitializeDeviceProfiles()`，必须在显示和网络启动前完成。
2. profile 层校验 `env`、同步编译期 origin、迁移旧单环境 key，并把所选环境
   固定为本次启动的运行期 profile。
3. 墨水屏初始化，状态条写入当前环境标签；日志只打印 `M1 environment: PROD/DEV`。
4. `StudyController::Initialize()` 比较 `cache_env` 与当前环境。失配时先撤销
   `cache_epoch`、清事件 outbox 和页面缓存，全部成功后才写入新的 `cache_env`。
5. 应用联网并读取当前 profile。已绑定则进入当前环境的 OTA、认证 WebSocket、动态启动问候
   和首页看板；OTA 检查失败仍尝试 Agent，WebSocket 失败则播报离线欢迎语。未绑定则直接
   进入当前环境的扫码配对并播报扫码欢迎语，不展示旧环境内容。
6. 注册 `env` 串口命令。该步骤必须在缓存清理之后，避免命令与启动清理并发。

## 5. NVS profile 与迁移

命名空间仍为 `study_m1`。所有 key 不超过 NVS 的 15 字节上限，并在编译期用
`static_assert` 约束。

| Key | 值 | 说明 |
|---|---|---|
| `env` | `dev` / `prod` | 当前激活环境 |
| `dev_origin` | 规范化 URL | dev 编译期 origin 的持久副本 |
| `prod_origin` | 规范化 URL | prod 编译期 origin 的持久副本 |
| `dev_device_id` | 不透明设备 ID | dev 绑定身份 |
| `prod_device_id` | 不透明设备 ID | prod 绑定身份 |
| `dev_token` | 高熵令牌 | dev 凭据；永不打印 |
| `prod_token` | 高熵令牌 | prod 凭据；永不打印 |
| `cache_env` | `dev` / `prod` | `study_data` 中持久缓存所属环境 |

编译期 origin 非空时是权威值，每次启动同步到对应 `*_origin`；只有编译期值缺失时
才回退读取已保存值。此规则避免运行时被手工写入任意 Agent 地址。

### 5.1 从旧的单环境固件升级

旧固件使用三个固定 key：`agent_origin`、`device_id`、`device_token`。启用双环境
后，首次启动按以下规则迁移：

1. 若 `env` 缺失且 `cache_env` 也缺失，将新 profile 初始化为 `prod`，并把旧缓存
   标记为 `prod`，使当前已绑定 prod 的设备升级后可直接继续使用。
2. 旧的合法 `agent_origin` 和合法设备凭据迁入 `prod_*`，随后删除旧 key。
3. 若 `env` 非法，或只存在不完整的缓存标记，则删除/不信任 `cache_env`；控制器
   下一次启动必须 fail-closed 清理，不能猜测缓存环境。
4. `CONFIG_STUDY_M1_ENV_SWITCH=n` 时保持旧的单环境 key 逻辑，不做迁移。

迁移假设旧固定凭据属于 `prod`。当前 `study-s3-epaper75-simplex` 的历史构建和
已绑定设备符合这一前提；若历史上曾手工把旧固定 key 指向 dev，升级前应先在
prod 重新绑定，或将旧设备恢复出厂后分别绑定两个环境。

### 5.2 扫码绑定

- 当前环境已有合法凭据：启动后进入该环境的 OTA、认证 WebSocket 和首页。WebSocket
  成功后只发送一次 `startup` 请求并播报 Agent 生成的时间、日期和天气；连接失败则
  播放“你好呀，我是小安。当前没有连接到服务器，请检查网络情况”。
- 当前环境没有合法凭据：终端跳过需要设备身份的 OTA/WebSocket 激活，显示短时二维码
  并固定播放“你好，我是小安，请先扫码绑定设备”，不触发无凭据 401 的重复错误音；
  扫码批准后把
  `device_id`/`device_token` 写入**当前环境**的 key，随后自动重启。
- 绑定 `dev` 不覆盖 `prod`；绑定 `prod` 不覆盖 `dev`。
- 长按 BOOT 只清除当前环境凭据，保留 Wi-Fi、环境选择及另一环境凭据；重启时
  因当前环境缺少有效凭据，启动流程会先 fail-closed 清空本地 M1 状态，再进入
  扫码绑定。

## 6. 切换流程

串口命令在 115200 baud 的 UART console 上提供：

```text
xiaoan> env
xiaoan> env status
xiaoan> env dev
xiaoan> env prod
```

`status` 输出示例：

```text
environment=prod
origin=http://192.168.1.66:18000
paired=yes
```

输出只包含环境名、origin 和是否已配对，绝不包含 device token。

| 命令 | 行为 |
|---|---|
| `env` / `env status` | 打印当前环境、origin、是否已配对；不重启、不清缓存 |
| `env dev` / `env prod` | 目标与当前相同则只打印状态；不同则写 `env`、提示确认并重启 |

实际切换时序：

1. 命令层先验证目标环境有合法 origin，再把下一次启动的 `env` 写入 NVS；无效
   目标不写 NVS。
2. 当前这次启动始终继续使用内存中已经固定的旧 profile，直到重启；因此在
   200 ms 重启窗口内，后台请求不会拿新环境凭据访问旧缓存或旧 outbox。
3. 提示 `switching environment to <target>; rebooting` 后重启。
4. 下次启动读取新 `env` 并固定为目标 profile；发现 `cache_env` 与原缓存不
   一致，先清除旧缓存信任、`cache_epoch`、
   page cache 和 event outbox，再写入新的 `cache_env`。
5. 加载目标 profile：已绑定则进入首页；未绑定则显示二维码。

因此**每次真正改变环境都会丢弃旧环境未发送事件和缓存**。这是防止跨家庭、跨环境
数据污染的必要代价；切换前应结束当前学习并等待事件同步完成。

Windows 快速操作：

```powershell
.\scripts\switch_study_environment.ps1 -Port COM7 -Environment status
.\scripts\switch_study_environment.ps1 -Port COM7 -Environment dev
.\scripts\switch_study_environment.ps1 -Port COM7 -Environment prod
```

脚本以 115200 baud 打开串口，关闭 DTR/RTS 复位控制，等待 `xiaoan>` prompt 后发送
`env <target>`，最多等待 12 秒启动、4 秒确认。可通过 `-BootWaitSeconds` 和
`-ReadSeconds` 调整。使用前必须关闭 `idf.py monitor` 或其他占用串口的程序。

## 7. 缓存与数据隔离

`cache_env` 是持久缓存能否被信任的必要条件。判断顺序固定为：

1. 当前 `env` 与 `cache_env` 完全一致；
2. 原 `cache_epoch` 可验证且非零；
3. 页面仍通过哈希、CRC、布局、代次、过期时间和可信时钟校验。

任一条件不满足都不能读取离线页。环境失配时执行 fail-closed 清理：

- 先撤销持久 `cache_epoch`；
- 清空 `DeviceEventQueue` 持久 outbox；
- 清空 `DevicePageCache`；
- 三项全部成功后才把 `cache_env` 写成当前环境。

任一步失败都保留旧 `cache_env`，本次运行保持 `m1_cache_trusted_ = false`；重启后
继续发现失配并重试，绝不会因为清理中断而信任遗留页面。

页面 401 等鉴权失败沿用 M1 撤销流程，但
`ClearCurrentEnvironmentCredentials()` 只删除当前 profile 的凭据；另一环境的绑定
不受影响。环境选择本身不会被鉴权失败修改。

## 8. 墨水屏状态条

后端页面必须继续把 `x 620..792`、`y 440..476` 留白。测试固件在此区域叠加：

- 环境标签从 `x=620`、`y=444` 以 2 倍字库绘制：`DEV` 或 `PROD`；
- 有环境标签时，计时器从标签右侧开始，指示块高 14，计时文字改为 2 倍字号；
- `PROD` 占 4 个字符（每字符前进 12 px），计时区从 `x=670` 开始；
- 最右侧计时文字字形结束不超过 `x=741`，电池从 `x=742` 开始，不重叠；
- 无环境标签（`CONFIG_STUDY_M1_ENV_SWITCH=n`）时保持原 3 倍计时器布局。

环境标签和计时器在每次 `ComposeLocked()` 时重新叠加，因此整页刷新、局部刷新、
首页和题目页都能保持同一环境标识。局部刷新不会把旧环境文字留在屏幕上。

## 9. 配置开关与生产门禁

| 配置 | 测试固件 | 正式生产固件 |
|---|---|---|
| `CONFIG_STUDY_M1_ENV_SWITCH` | `y` | **必须 `n`** |
| `CONFIG_STUDY_M1_DEV_AGENT_ORIGIN` | `http://192.168.1.66:18100` | 不启用或移除 |
| `CONFIG_STUDY_M1_AGENT_ORIGIN` | prod origin | prod origin |
| 串口 `env` 命令 | 可用 | 不编译 |
| 屏幕 `DEV` / `PROD` | 显示 | 不显示 |
| NVS 身份 | `dev_*` / `prod_*` 双 profile | 旧固定单 profile |

`STUDY_M1_ENV_SWITCH` 的 Kconfig 默认值为 `n`。当前
`study-s3-epaper75-simplex/config.json` 为单台实验终端显式加入 `=y`，因此所有用
该配置直接构建的镜像都是**测试固件**。正式发布前必须在构建/发布检查中确认：

1. 目标镜像不带 `CONFIG_STUDY_M1_ENV_SWITCH=y`；
2. 不带 dev origin 或测试串口命令；
3. 发布产物标签/说明明确不是实验双环境镜像。

本功能不新增板型，因此 OTA 板身份不变；但测试构建与生产构建绝不能混发。

## 10. 安全限制

- 切换入口仅在本机 UART console，不暴露到 Wi-Fi、HTTP、WebSocket 或 MCP；
- 语音和通用模型不能触发切换，不能借切换读取另一环境页面或改变 Agent 地址；
- 日志、串口脚本和状态命令不输出 device token；
- 测试固件仍使用明文局域网 HTTP/WS，且设备 token 保存在未启用 Flash 加密的 NVS
  中，只能用于受控实验设备，不得放入真实学生数据；
- 进入 P4 前必须另行完成 HTTPS/WSS、凭据保护、签名 OTA、防降级和 Flash 加密评审。

## 11. 验证

### 11.1 自动化检查

```bash
python3 -m unittest scripts.tests.test_m1_device_core -v
python3 -m unittest discover -s scripts/tests -v
clang-format --dry-run --Werror <touched C/C++ files>
```

覆盖项：

- `dev`/`prod` 规范解析、标签和大小写拒绝；
- 缓存标记缺失、非法或跨环境时必须 fail-closed；
- 运行期 profile 在启动时固定，写 `env` 不立即替换当前运行环境；
- 8 个环境 NVS key 均不超过 15 字节；
- 目标板配置包含双环境开关和两个起源；
- 板级源码调用 profile 初始化、控制台初始化，并通过清除当前环境凭据触发
  fail-closed 重置，且不打印 token；
- PowerShell 脚本只接受 `status`、`dev`、`prod` 并发送 `env` 命令。

目标板还必须由 ESP-IDF `release/v6.1` 实际编译，确认
`CONFIG_STUDY_M1_ENV_SWITCH=y` 生效。宿主单测不能替代目标构建或真机验收。

### 11.2 真机验收清单

1. 烧录测试固件，启动日志包含 `M1 environment: PROD`，屏幕状态条显示 `PROD`。
2. `env status` 显示 `environment=prod`、`paired=yes`，不出现 token；已绑定 prod
   的设备可正常进入首页看板并完成一次听写。
3. 执行 `env dev`；确认串口确认行、自动重启、日志与屏幕变为 `DEV`。
4. 首次切到 dev 应显示扫码页，而不是加载 prod 页面；扫码绑定后自动重启，再检查
   `env status` 为 `environment=dev`、`paired=yes`。
5. 执行 `env prod`；确认不要求重新扫码，直接回到 prod 首页，且没有显示 dev 页面。
6. 再执行 `env dev`；确认 dev 绑定仍保留，直接进入 dev，不要求重新扫码。
7. 在切换后的首次启动日志中确认
   `M1 environment changed; persistent cache must be revoked` 与
   `M1 persistent cache reset for environment ...`；旧离线页和未发事件不得恢复。
8. 对当前环境已相同的 `env prod` / `env dev` 再执行一次，确认只打印
   `already using ...`，不重启、不清缓存。
9. 长按 BOOT 后确认只清除当前环境绑定；`env` 未变、另一环境凭据仍在，切到另一
   环境时不需要重新绑定。
10. 两环境各完成一次 OTA、WebSocket、首页、听写页面、重听音频和 BOOT 事件，
    检查没有跨环境 token、页面、事件或缓存串用。

真机通过前，本设计只能标记为“宿主与构建验证”，不得标记为硬件验收完成。

## 12. 故障排查

| 现象 | 可能原因 | 处理 |
|---|---|---|
| 脚本找不到 `xiaoan>` | 端口选错、串口被 monitor 占用、烧的不是测试固件 | 关闭其他串口程序，确认 UART 端口和 115200，再查启动日志是否有控制台 ready |
| `env dev` 无确认或重启后仍是 prod | 镜像未包含新配置、NVS 写入失败、串口断开 | 查构建参数是否 `CONFIG_STUDY_M1_ENV_SWITCH=y`，重连后执行 `env status` |
| 屏幕没有 `DEV`/`PROD` | 生产配置未启用开关，或烧录的是旧镜像 | 核对串口启动日志 `M1 environment:` 与固件版本 |
| 切到 dev 出现二维码 | 首次切到 dev 且尚未绑定，属于预期 | 用家长 Web 扫码完成 dev 绑定 |
| 切回 prod 仍显示二维码 | prod 凭据被长按清除或损坏 | 查看 `env status` 的 `paired`；重新绑定 prod，不手工打印 token |
| 切换后页面显示 `page unavailable` | 新环境缓存按设计被清空，当前网络或 Agent 不可用 | 检查目标环境 Agent `/readyz`、学习后端和网络后重新进入学习 |
| 启动日志出现 `storage error` | `study_data` 分区异常或清理写入失败 | 查分区表与 NVS 日志；保持设备不信任旧缓存，修复分区后重新刷写测试镜像 |
| 切换时正在听写或事件未确认 | 强制隔离会丢弃旧 outbox | 防止跨环境污染的设计行为；结束学习并等待同步后再切换 |

完整运维步骤见 `docs/study-m1-core-flash-zh.md` 与
`ProjectDocuments/design/modules/build-release-and-ops.md`。
