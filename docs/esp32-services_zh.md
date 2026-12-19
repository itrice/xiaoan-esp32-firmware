# ESP32 连接的服务清单

本文记录设备固件里**所有会发起网络连接的目标**，以及各自在哪里配置。换网络、
换服务器、排查"为什么连不上"时先看这里。

## 总览

```
                    ┌──────────────────────────────┐
   ① 语音链路 ─────▶│ xiaozhi-server               │
   OTA + WebSocket  │ 192.168.1.66:8003 / :8000    │
                    └──────────────────────────────┘
                                 ▲
                    ESP32-S3（study-tft-18）
                                 ▼
                    ┌──────────────────────────────┐
   ② 学习内容 ─────▶│ 学习后端 (student-study-ai-agent, prod) │
   队列/整页/听写/音频 │ 192.168.1.66:3000           │
                    └──────────────────────────────┘
```

## ① 语音链路：xiaozhi-server

| 用途 | 地址 | 配置位置 |
|---|---|---|
| OTA（启动时取服务端配置） | `http://192.168.1.66:8003/xiaozhi/ota/` | 编译期 `CONFIG_OTA_URL`（`--ota-url` 参数）；运行期 NVS `wifi.ota_url` 优先 |
| WebSocket（语音通道） | `ws://192.168.1.66:8000/xiaozhi/v1/` | **不是固件写死的**：由 OTA 响应下发，改服务端 `server.websocket` 即可 |

OTA 响应示例（2026-12-14 实测）：

```json
{"server_time":{"timestamp":1797253102895,"timezone_offset":480},
 "firmware":{"version":"0.1.0","url":""},
 "websocket":{"url":"ws://192.168.1.66:8000/xiaozhi/v1/","token":""}}
```

固件版本：学习板的 `config.json` 里写 `"version"`（当前 `0.1.0`），
`scripts/build.py` 每次构建追加 `yyyymmddHHMM`，例如 `0.1.0.202612101503`。
设备启动日志打印 `Firmware <BOARD_NAME>/<版本>`，OTA hello 的
`application.version` 也是这个值；旧固件的 `2.6.0` 不再出现于学习板。

## ② 学习内容：学习后端

| 用途 | 路径 | 说明 |
|---|---|---|
| 错题队列 | `/api/eink/queue?limit=20` | 数学错题 |
| 整页位图 | `/api/eink/page?id=&mode=question\|answer` | 800×480 1bpp，48000 字节 |
| 听写队列 | `/api/vocab/dictation?subject=chinese\|english&scope=new\|review` | 语文/英语共用 |
| 听写音频 | `/api/eink/audio?subject=&id=` | **OGG / Opus / 单声道 / 24 kHz**，设备只支持这个格式 |

基地址：`http://192.168.1.66:3000`

- 编译期默认值：`main/study/study_client.cc` 的 `kDefaultBaseUrl`
- 运行期覆盖：NVS 命名空间 `study`，键 `base_url`（语音说「把后端地址改成 …」→
  `self.study.set_backend` 工具）

### 为什么是 3000 这个地址

`:3000` 是 `student-study-ai-agent`（prod）后端 Service 的 LoadBalancer，
由 `deploy/k3s/study-backend/backend-lb-3000-patch.json` 把该 Service 的
端口暴露到节点 IP。集群重建后要重新应用这个 patch，否则设备内容链路会断。

| 候选 | 结果 |
|---|---|
| **`http://192.168.1.66:3000`（后端 LoadBalancer）** | ✅ 后端直连，少一跳，已验证队列、整页与音频 |
| `http://192.168.1.66:3001` | ❌ **dev 数据集**（不同数据、语文听写队列为空），只能用于对照排障，设备不能指这里 |
| `http://student-study-ai-agent-dev.home.arpa` | ❌ 该域名靠 **Windows hosts 文件**解析，ESP32 解析不了 |
| `http://192.168.1.66:8080`（prod 前端） | ⚠️ 能代理到 prod 后端（实测队列/音频均 200），但多一跳 nginx，没有额外收益 |

历史方案（已废弃）：曾把 dev 前端/后端 Service 改成 NodePort `30081`/`30082`，
现均已还原为 `ClusterIP`，端口关闭。

## ③ 服务端插件访问的学习后端（与设备无关）

`get_homework` 插件跑在集群里，走 **ClusterIP**，与设备用的入口是同一个后端：

| 用途 | 地址 | 配置位置 |
|---|---|---|
| 今日作业汇总 | `http://10.43.215.87/api/home/summary` | 插件环境变量 `HOMEWORK_API_BASE` |

> 设备用 `192.168.1.66:3000`，插件用 `10.43.215.87`，两者指向同一个后端，
> 只是网络位置不同（局域网 vs 集群内）。改后端端口时两处都要动。

## ④ 局域网发现与配网

| 用途 | 说明 |
|---|---|
| Wi-Fi 配网 | 设备开热点 `Xiaozhi-XXXX`，手机连上后访问 `192.168.4.1` |
| 不依赖互联网 | 全部为局域网地址，无外网依赖 |

## 排查顺序

1. `ping 192.168.1.66` → 通不通
2. 语音问题：看 OTA 是否 200（`curl -X POST :8003/xiaozhi/ota/`），再看 WS 8000
3. 内容问题：`curl http://192.168.1.66:3000/api/home/summary` 看是否 200
4. 音频问题：`curl -o t.ogg "http://192.168.1.66:3000/api/eink/audio?subject=chinese&id=1"`
   → 必须是 OGG 且 `OpusHead` 里 `channels=1`、`rate=24000`。`id` 取自
   `/api/vocab/dictation` 的 `itemId`，用不存在的 id 会得到
   `404 AUDIO_ITEM_NOT_FOUND`（属正常响应）。
5. 串口日志里搜 `Study: study controller ready, backend ...` 确认设备实际用的地址
