# ESP32 连接的服务清单

旧 `xiaozhi-server` 已下线且不再部署。当前 M1 终端只有一个业务入口类别：
当前环境选中的 `xiaoan-agent`。

## 总览

```text
                  ┌─ prod profile ─▶ xiaoan-agent :18000 ─▶ xiaoan-backend(prod)
ESP32-S3 终端 ────┤
                  └─ dev profile  ─▶ xiaoan-agent :18100 ─▶ xiaoan-backend(dev)
```

生产固件编译期固定一个环境。单台实验测试固件可启用默认关闭的
`CONFIG_STUDY_M1_ENV_SWITCH`，通过本机串口 `env [status|dev|prod]` 在两个
profile 间切换；任一时刻只连接一个 Agent。完整设计见
[`study-m1-environment-switching-zh.md`](study-m1-environment-switching-zh.md)。

## ① 设备入口：xiaoan-agent

| 用途 | prod | dev | 配置位置 |
|---|---|---|---|
| Agent 源站 | `http://192.168.1.66:18000` | `http://192.168.1.66:18100` | 编译期 `CONFIG_STUDY_M1_AGENT_ORIGIN` / `CONFIG_STUDY_M1_DEV_AGENT_ORIGIN` |
| OTA | `<当前 origin>/xiaozhi/ota/` | `<当前 origin>/xiaozhi/ota/` | M1 运行时由当前 Agent origin 生成 |
| WebSocket | 当前 Agent 响应 OTA 下发 | 当前 Agent 响应 OTA 下发 | 设备使用当前 profile 的 `device_id + device_token` 认证 |
| 健康检查 | `http://192.168.1.66:18003/healthz` | `http://192.168.1.66:18103/healthz` | 运维检查 |
| 就绪检查 | `http://192.168.1.66:18003/readyz` | `http://192.168.1.66:18103/readyz` | 运维检查 |

M1 不再使用 `CONFIG_OTA_URL` 决定 OTA 地址。`/xiaozhi/ota/` 和
`/xiaozhi/v1/` 是该 Agent 保留的小智兼容协议路径，不是旧服务端。

## ② Agent 代理的学习接口

M1 设备不直连学习后端。页面和听写音频均由当前环境 Agent 代理，并使用该环境
profile 的设备凭据：

| 用途 | 设备侧路径 |
|---|---|
| 不透明页面 | `/device/v1/pages/{page_id}` |
| 正常速度音频 | `/device/v1/audio/{audio_id}?rate=normal` |

`page_id` / `audio_id` 绑定当前家庭、孩子、设备和会话，不能替换为任意 URL，
也不能跨环境复用。

## ③ Agent 到学习后端

prod Agent 在集群内访问 prod 学习后端，dev Agent 访问
`http://xiaoan-backend.xiaoan-dev.svc.cluster.local:80`。学习会话、事件、页面、
听写和音频契约由 Agent 与后端维护，设备固件不负责。

## ④ 局域网发现、配网与设备身份

| 用途 | 说明 |
|---|---|
| Wi-Fi 配网 | 设备热点与 `192.168.4.1`；切换环境不更换 Wi-Fi |
| 单环境固件身份 | `study_m1.device_id`、`study_m1.device_token` |
| 双环境测试固件身份 | `study_m1.env` 选择 `dev_*` 或 `prod_*` 设备 ID/token |
| 缓存隔离标记 | `study_m1.cache_env`，由控制器在完整清理后维护 |

任何 token 都不得写入日志、截图、仓库或脚本输出。

## 排查顺序

1. 串口执行 `env status`，确认 `environment`、`origin` 与 `paired`；屏幕应显示
   当前 `DEV`/`PROD`（测试固件）。
2. 访问当前环境的 `18003/18103` 健康与就绪接口。
3. 检查对应 namespace 的 Agent 日志：
   - prod：`kubectl --kubeconfig "$HOME\.kube\xiaoan-config" -n xiaoan-prod logs deployment/xiaoan-agent --tail=200`
   - dev：`kubectl --kubeconfig "$HOME\.kube\xiaoan-config" -n xiaoan-dev logs deployment/xiaoan-agent --tail=200`
4. 检查串口是否出现当前环境 origin 的 OTA、`device connected`、
   `Wake word detected` 和 `Listen window elapsed`。
5. 检查是否误用旧端口 `8000/8003`；M1 只使用 `18000` 或 `18100`。
