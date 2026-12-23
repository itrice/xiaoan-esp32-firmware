# ESP32 连接的服务清单

旧 `xiaozhi-server` 已下线且不再部署。当前 M1 终端只有一个业务入口：
`xiaoan-agent`。

## 总览

```text
ESP32-S3
   │ HTTP / WebSocket / Opus / MCP
   ▼
xiaoan-agent（dev: 192.168.1.66:18100）
   │ 集群内 HTTP
   ▼
xiaoan-backend
```

## ① 设备入口：xiaoan-agent

| 用途 | dev 地址 | 配置位置 |
|---|---|---|
| OTA | `http://192.168.1.66:18100/xiaozhi/ota/` | 编译期 `CONFIG_OTA_URL`；M1 运行期 NVS `study_m1.agent_origin` |
| WebSocket | `ws://192.168.1.66:18100/xiaozhi/v1/` | OTA 响应下发，设备使用 `device_id + device_token` 认证 |
| 健康检查 | `http://192.168.1.66:18103/healthz` | 运维检查 |
| 就绪与活动会话 | `http://192.168.1.66:18103/readyz` | 运维检查 |

`/xiaozhi/ota/` 和 `/xiaozhi/v1/` 是兼容协议路径，不是旧服务端。

## ② Agent 代理的学习接口

M1 设备不直连学习后端。页面和听写音频均由 Agent 代理，并使用设备凭据：

| 用途 | 设备侧路径 |
|---|---|
| 不透明页面 | `/device/v1/pages/{page_id}` |
| 正常速度音频 | `/device/v1/audio/{audio_id}?rate=normal` |

`page_id` / `audio_id` 绑定当前家庭、孩子、设备和会话，不能替换为任意 URL。

## ③ Agent 到学习后端

Agent 在集群内访问 `http://xiaoan-backend.xiaoan-dev.svc.cluster.local:80`。
学习会话、事件、页面、听写和音频契约由 Agent 与后端维护，设备固件不负责。

## ④ 局域网发现与配网

| 用途 | 说明 |
|---|---|
| Wi-Fi 配网 | 设备热点与 `192.168.4.1` |
| 设备身份 | `study_m1.device_id`、`study_m1.device_token`，不得写入日志或公开仓库 |

## 排查顺序

1. `Invoke-RestMethod http://192.168.1.66:18103/readyz`
2. 检查 Agent 日志：`kubectl --kubeconfig "$HOME\.kube\xiaoan-config" -n xiaoan-dev logs deployment/xiaoan-agent --tail=200`
3. 检查串口是否出现 `device connected`、`Wake word detected`、`Listen window elapsed`
4. 检查设备当前配置是否指向 `18100`，不要继续使用旧 `8000/8003`
