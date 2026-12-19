# Study M1 Core 刷写与验证

## 构建目标

仅支持 `study-ai/study-s3-epaper75-simplex`，启用 `CONFIG_STUDY_M1_CORE=y`：

```powershell
. .\scripts\activate_idf.ps1
python .\scripts\build.py study-ai/study-s3-epaper75-simplex `
  --name study-epaper-75-simplex `
  --language zh-CN `
  --wake-word nihaoxiaozhi
```

首次切换建议通过 USB 刷写；验证 OTA 前后再切 OTA。

## 设备 NVS

固件从 NVS namespace `study_m1` 读取：

| Key | 示例 | 来源 |
|---|---|---|
| `agent_origin` | `http://192.168.1.66:18100` | 新 Agent dev 地址（仅局域网测试） |
| `device_id` | `dev_xxxxxxxx` | 后端设备配对返回的 `publicId` |
| `device_token` | 一次性高熵令牌 | 后端 `/api/devices/pair` 返回 |

令牌不能写入公开源码、镜像仓库或日志。生产环境必须使用 HTTPS/WSS 和受控 NVS/加密存储。

新 Agent dev：

```text
Agent / WS / 页面 / 音频：192.168.1.66:18100
健康检查：192.168.1.66:18103
```

旧 Agent `18000/18003` 不受影响。终端只访问 Agent，不访问学习后端或 OCR。

## 真机验证项

1. OTA 与 WSS `/xiaozhi/v1/` 能连接 Agent，错误令牌被拒绝。
2. `self.study.show_page(page_id)` 下载恰好 48,000 字节页面并显示。
3. 同一页面返回 304；409/410 后不继续显示旧屏。
4. `self.study.play_dictation_audio(audio_id,"normal")` 经认证播放，重听正常；不开放慢速或任意 URL。
5. 按键形成 `device.event`，收到 ACK 前保留同一 `event_id`，重复 ACK 不重复入账。
6. 断开网络后恢复会话，后端返回新页面；撤销设备令牌后访问被拒绝。

没有真机构建和上述验证前，不能宣称 M1 固件完成。
