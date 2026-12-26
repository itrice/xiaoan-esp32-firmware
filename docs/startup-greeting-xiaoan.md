# zh-CN 启动问候：小安

M1 学习终端按本次启动的绑定与连接状态只选择一次欢迎语，不会在重连时重复播报。

| 状态 | 行为 | 播报内容 |
|---|---|---|
| 已绑定，且认证 WebSocket 与 Agent 握手成功 | 发送一次 `startup` 请求，由 Agent 生成并 TTS 播报 | “早上好/中午好/下午好/晚上好，我是小安。现在是 + 时间 + 日期 + 天气” |
| 已绑定，但 Agent WebSocket 连接失败 | 自动进入可唤醒的 idle 状态，播放内嵌离线音频 | “你好呀，我是小安。当前没有连接到服务器，请检查网络情况” |
| 未绑定 | 跳过需要设备凭据的 OTA/WebSocket 激活，直接显示二维码并播放内嵌扫码音频 | “你好，我是小安，请先扫码绑定设备” |

已绑定状态在 OTA 检查失败时仍会尝试 Agent WebSocket；启动期的协议错误不会播放通用报警音，
而由上面的离线欢迎语统一反馈。未绑定状态不会请求需要设备令牌的接口，也不触发 401 错误音。

## WebSocket 启动问候

固件完成鉴权、客户端 `hello` 与服务端 `hello` 协商后发送一次：

```json
{"type":"startup","state":"request"}
```

Agent 使用确定性模板生成时段、时间、日期与天气，不调用 LLM。天气未配置或查询失败时仍播报
时间日期，并追加“天气信息暂时没有获取到”。音频沿用标准下行顺序：
`tts/start` → `sentence_start` → Opus 帧 → `tts/stop`，之后终端进入默认自动监听。

如果认证 WebSocket 已建立，但连接在问候前关闭，或 15 秒内没有收到 Agent 的 `tts/start`
（例如旧 Agent 未支持 `startup`，或服务端 TTS 失败），固件结束这个尚未使用的通道并播放
内嵌通用欢迎语 `welcome.ogg`，随后恢复本地唤醒。该情况不会误报为“没有连接到服务器”；
启动后续仍可通过“你好小安”重新建立连接。

## 内嵌离线音频

M1 的内嵌 OGG/Opus 音频均在本地，不依赖服务端或网络：

- `main/assets/locales/zh-CN/welcome_unbound.ogg`：你好，我是小安，请先扫码绑定设备
- `main/assets/locales/zh-CN/welcome_offline.ogg`：你好呀，我是小安。当前没有连接到服务器，请检查网络情况
- `main/assets/locales/zh-CN/welcome.ogg`：认证连接成功但 Agent 未在 15 秒内返回启动问候时的兼容兜底

音频为 Ogg Opus、48 kHz、单声道、60 ms 帧，构建时由 `gen_lang.py` 打包进语言资源。
未启用 M1 的其它板型和迁移兼容路径继续使用 `welcome / welcome_2 / welcome_3` 的本地随机问候；
它们不受 M1 三状态流程影响。
