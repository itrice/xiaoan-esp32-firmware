# 学习后端：局域网入口

设备（ESP32）需要直接访问学习后端，而：

- 后端只有集群内 ClusterIP 和 `.home.arpa` 域名入口；
- `.home.arpa` 靠 Windows hosts 文件解析，ESP32 的 DNS 解析不了；
- 设备播放音频的 HTTP 客户端加不了自定义 `Host` 头。

## 当前入口

把 prod 后端 Service 改成 LoadBalancer，由 k3s servicelb 发布到节点 IP 的 `3000`：

```powershell
# 命名空间与 Service 名以集群里的实际 prod 对象为准；patch 文件本身不带命名空间。
kubectl patch svc <prod-backend-service> -n <prod-backend-namespace> `
  --type=json --patch-file deploy/k3s/study-backend/backend-lb-3000-patch.json
```

结果：`http://192.168.1.66:3000` 直连 prod 后端，不经前端 nginx。设备固件的
`kDefaultBaseUrl`（`main/study/study_client.cc`）就指向这里。

验证：

```powershell
curl.exe -s "http://192.168.1.66:3000/api/home/summary"
curl.exe -s -o t.ogg "http://192.168.1.66:3000/api/eink/audio?subject=chinese&id=1"
```

音频应为 **OGG / Opus / 单声道 / 24000 Hz**（设备只支持单声道 Opus）。
`id` 必须是后端真实存在的词条，否则返回 `404 AUDIO_ITEM_NOT_FOUND`。

## 别名端口（排障用，不是设备入口）

| 地址 | 指向 |
|---|---|
| `http://192.168.1.66:3001` | dev 后端（**不同数据集**，语文听写队列为空） |
| `http://192.168.1.66:8080` | prod 前端 nginx，反代到 prod 后端（能取到音频，多一跳） |

设备只能用 `:3000`；`:3001` 仅用于对照，不要把设备指过去。

## 踩过的坑

1. **NodePort 方案已废弃**：曾把 dev 前端/后端 Service 改成 NodePort
   `30081`/`30082`。新建的 LoadBalancer(8081) 和 NodePort 在节点上都会被拒绝，
   而已有的 NodePort（32252/32275/31552）正常——最后改成给**已有** Service
   换类型才生效。现均已还原，端口关闭。
2. **dev 后端需要重启**才能加载新路由（`node src/server.js` 没有热重载）：
   `kubectl rollout restart deploy/student-study-ai-agent -n student-study-ai-agent-dev`
3. 用 Host 头（`Host: student-study-ai-agent-frontend-dev.home.arpa`）也能直达
   dev，但设备播放音频用的是固定 HTTP 客户端、加不了自定义头，所以必须有直连端口。
