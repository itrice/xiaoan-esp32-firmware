# xiaozhi-esp32-server on k3s

学生学习助手使用的语音服务端（[xinnan-tech/xiaozhi-esp32-server](https://github.com/xinnan-tech/xiaozhi-esp32-server)）。
纯 CPU、无数据库，本地 FunASR 做识别、EdgeTTS 做合成、智谱 `glm-4-flash` 做大模型。

## 已部署的地址

| 用途 | 地址 |
|---|---|
| OTA（设备启动时查询配置） | `http://192.168.1.66:8003/xiaozhi/ota/` |
| WebSocket（语音通道） | `ws://192.168.1.66:8000/xiaozhi/v1/` |

设备端编译时把 OTA 地址指过去即可：

```powershell
python scripts/build.py study-ai/study-s3-tft18 --name study-tft-18 `
  --language zh-CN --wake-word wn9_nihaoxiaoan_tts2 `
  --ota-url http://192.168.1.66:8003/xiaozhi/ota/
```

## 目录内容

| 文件 | 作用 |
|---|---|
| `pvc.yaml` | 两个 local-path 卷：`xiaozhi-models`（ASR 权重 3Gi）、`xiaozhi-data`（配置/日志/临时音频 2Gi） |
| `deployment.yaml` | 服务本体；initContainer 负责下载 SenseVoiceSmall，主容器只挂 `model.pt` |
| `service.yaml` | LoadBalancer，由 k3s servicelb 发布到节点 IP 的 8000/8003 |
| `plugins/get_homework.py` | 作业查询插件，以 ConfigMap 挂进 `plugins_func/functions/`；本地 Docker（`deploy/local`）也用 subPath 挂同一份文件 |
| `config.default.yaml` | 从镜像里取出的官方默认配置（改配置的基线，1176 行） |
| `probe-dns.yaml` / `debug-pod.yaml` | 排障用临时 Pod，平时可删 |

## 作业查询插件 `get_homework`

设备上说「今天有什么作业」时，大模型调用它，它再访问学习服务：

```
设备 ─▶ xiaozhi-server(ASR/LLM) ─▶ get_homework ─HTTP─▶ 学习服务 /api/home/summary
```

- 数据源：`GET {base_url}/api/home/summary`，一次拿到三科的 `due` / `reviewedToday`。
- 返回：`Action.RESPONSE` 直接把中文句子送 TTS，**不经过大模型改写**，保证数字准确。
- 默认 `base_url` 是学习服务的集群内 ClusterIP `http://10.43.215.87`
  （`student-study-ai-agent-frontend-dev` 命名空间的 Service，端口 80）。
- 想换地址或超时，在 `data/.config.yaml` 里加：

  ```yaml
  plugins:
    get_homework:
      base_url: "http://10.43.215.87"
      timeout: 3
  ```

### 插件调用约定（踩过坑）

`ToolType.WAIT` 类型的插件函数**不会收到 `conn` 参数**（只有 `SYSTEM_CTL` /
`IOT_CTL` / `CHANGE_SYS_PROMPT` 这几类才传）。所以函数签名不要写 `def f(conn, ...)`。

更麻烦的是：执行器捕获到异常后会把 `str(e)` 当作回复直接送 TTS，也就是
**Python 异常文本会被念出来**。签名写错时，用户听到的就是
「get_homework() missing 1 required positional argument: 'conn'」。

因此插件内部必须：

1. 签名写成 `def get_homework(subject=None, *args, **kwargs)`，多余参数直接吞掉；
2. 自己 try/except 包住全部逻辑，任何失败都返回一句中文兜底。

`config_loader.load_config()` 是异步函数，同步插件里用不了；插件配置改从环境变量读
（本插件用 `HOMEWORK_API_BASE` / `HOMEWORK_API_TIMEOUT`）。

**新增插件函数要改两处**，缺一不可：

1. 把 `.py` 放进 `plugins_func/functions/`（本仓库放在 `plugins/` 下，通过 ConfigMap 挂载）；
2. 在 `Intent.function_call.functions` 列表里加上函数名，否则大模型看不到它。

更新流程：

```powershell
kubectl create configmap xiaozhi-plugin-homework -n xiaozhi `
  --from-file=get_homework.py=deploy/k3s/xiaozhi-server/plugins/get_homework.py `
  --dry-run=client -o yaml | kubectl apply -f -
kubectl rollout restart deployment/xiaozhi-server -n xiaozhi
```

验证插件能出句子（不用说话）：

```powershell
@'
import plugins_func.functions.get_homework as g
print(g.compose_sentence(g.fetch_summary("http://10.43.215.87")["tasks"]))
'@ | kubectl exec -i -n xiaozhi deploy/xiaozhi-server -c server -- sh -c 'cd /opt/xiaozhi-esp32-server && python -'
```

## 学习模式闸门（`patches/`）

`patches/study_mode.py` 与 `patches/receiveAudioHandle.py` 是设备学习会话的服务端
状态机：`开始学习` → 追问科目 → 听写/数学；学习期间只有白名单命令会执行，其余
输入不进大模型。它们通过 `xiaozhi-study-guard` ConfigMap 挂进容器（见
`deployment.yaml`），**只烧固件不会生效**。

更新流程：

```powershell
kubectl create configmap xiaozhi-study-guard -n xiaozhi `
  --from-file=study_mode.py=deploy/k3s/xiaozhi-server/patches/study_mode.py `
  --from-file=receiveAudioHandle.py=deploy/k3s/xiaozhi-server/patches/receiveAudioHandle.py `
  --dry-run=client -o yaml | kubectl apply -f -
kubectl rollout restart deployment/xiaozhi-server -n xiaozhi
```

部署前的两个关键约束：

- 镜像 `server_latest` 的 `handle_user_intent` / `conn.chat` 不接收 `speaker` 参数，
  补丁用 `inspect.signature` 判断后再传；照抄上游带 `speaker=` 会 `TypeError`
  并关闭连接（设备表现为"聆听中不说话也没反应"）。
- 自发的提示语必须先 `send_tts_message(conn, "start")`，否则设备不在 speaking
  状态，会把音频丢掉。

默认 `STUDY_API_BASE` 是节点 IP `http://192.168.1.66:3000`（集群 Pod 能直接到达），
`STUDY_REPEAT_TIMES` 默认 2（2026-12-12 起 `patches/study_mode.py` 与
`deploy/local/xiaozhi-server/study_mode.py` 内容相同，改一份要同步另一份）。
部署后可用假设备脚本验证：

```powershell
python deploy\local\xiaozhi-server\tools\fake_device_test.py ws://192.168.1.66:8000/xiaozhi/v1/
```

## 从零重建

```powershell
kubectl create namespace xiaozhi

# 1) 生成配置：以 config.default.yaml 为基线，改 websocket 地址与 API key
#    dist/ 已被 .gitignore 忽略，密钥不会进仓库
python - <<'PY'
...
PY

# 2) 配置进 Secret（不要在 git 里存明文）
kubectl create secret generic xiaozhi-config -n xiaozhi `
  --from-file=config.yaml=dist/xiaozhi-config.yaml `
  --dry-run=client -o yaml | kubectl apply -f -

# 3) 部署
kubectl apply -f deploy/k3s/xiaozhi-server/pvc.yaml
kubectl apply -f deploy/k3s/xiaozhi-server/deployment.yaml
kubectl apply -f deploy/k3s/xiaozhi-server/service.yaml
```

首次启动时 initContainer 会从 ModelScope 下载 936 MB 的 `model.pt` 到 PVC（约 1–3 分钟），
之后再启动直接复用。

## 改配置 / 换 key

```powershell
kubectl create secret generic xiaozhi-config -n xiaozhi `
  --from-file=config.yaml=dist/xiaozhi-config.yaml `
  --dry-run=client -o yaml | kubectl apply -f -
kubectl rollout restart deployment/xiaozhi-server -n xiaozhi
```

配置位于 `data/.config.yaml`，只需写要覆盖的字段，其余沿用镜像里的 `config.yaml`。

## 升级镜像

改 `deployment.yaml` 里的 `image:` 后：

```powershell
kubectl apply -f deploy/k3s/xiaozhi-server/deployment.yaml
```

镜像源用 `ghcr.m.daocloud.io`（南大的 `ghcr.nju.edu.cn` 当前返回 502，直连 `ghcr.io` 在这个
节点上拉得很慢）。

## 两个已经踩过的坑

**1. Pod 解析不了外部域名。**
节点上的 CoreDNS 把请求转发给 `/etc/resolv.conf`，而那里只有 IPv6 的
`2001:4860:4860::8888`，节点又没有 IPv6 路由，于是所有外部域名都 `SERVFAIL`。
本项目没有改集群级 Corefile，而是在 Deployment 上加了 pod 级 `dnsConfig`
（223.5.5.5 / 119.29.29.29 + 集群 DNS 10.43.0.10）。如果以后其它服务也报域名解析失败，
可以考虑统一修 CoreDNS。

**2. 挂载模型目录会把镜像自带的文件遮住。**
`models/` 下不只有 `SenseVoiceSmall/model.pt`，还有 Silero VAD 模型；
`SenseVoiceSmall/` 里除了权重还有 FunASR 必需的 `config.yaml`、`tokens.json`、`am.mvn`。
所以只能做**文件级 subPath 挂载**（`.../SenseVoiceSmall/model.pt`），
挂整个目录会让服务启动时报 `NoSuchFile: silero_vad.onnx` 或 FunASR `RuntimeError`。

## 未部署：智控台（manager-api + manager-web）

2026-12-08 决定**暂不部署**，继续用单服务模式（改模型/密钥走 `data/.config.yaml`）。
原因和以后要装的条件记录在这里，避免重复评估：

| 项 | 数值 |
|---|---|
| 节点现状 | 2 vCPU / 7.6 GiB，已用 5.7 GiB（73%），余量约 2 GiB |
| 本项目当前占用 | xiaozhi-server 约 3.1 GiB（FunASR 常驻）+ 模型 901 MB |
| 智控台增量 | MySQL 0.4~0.6 GB、Redis ~50 MB、manager-api(Java) 0.7~1 GB、manager-web ~40 MB |
| 加完预计 | 内存占用 90~95%，FunASR 高峰易被 OOM |
| 额外磁盘 | 约 2 GB（含 MySQL 数据） |
| 耗时 | 镜像拉取 5~10 min + 启动 1~2 min + 控制台手工配置约 10 min + 切模式重启 3 min，合计 25~35 min |

要装之前必须先满足：

1. **节点内存加到 16 GB**，或把 MySQL/Redis/manager 挪到另一台机器；
2. 接受 **OTA 端口从 8003 变成 8002**，三块板固件都要改 `--ota-url` 重烧；
3. 在控制台完成三件事：注册首个管理员（即超级管理员）、复制 `server.secret`
   写进 `data/.config.yaml` 的 `manager-api` 段、在「模型配置」里填智谱 key；
4. 在「参数管理」里设置 `server.websocket` 与 `server.ota`。

价值（单人自用有限）：网页改模型/密钥、多用户与多智能体、设备管理、插件开关。

## 排障

```powershell
kubectl get pods -n xiaozhi
kubectl logs -n xiaozhi deploy/xiaozhi-server -c server --tail=50
kubectl logs -n xiaozhi deploy/xiaozhi-server -c fetch-asr-model --tail=20
kubectl get svc -n xiaozhi
```

看到下面这两行说明服务真的起来了：

```
INFO-OTA接口是   http://<pod-ip>:8003/xiaozhi/ota/
[INFO] server listening on 0.0.0.0:8000
```

从局域网验证（应当返回 `websocket.url`）：

```powershell
curl.exe -s -X POST http://192.168.1.66:8003/xiaozhi/ota/ `
  -H "Device-Id: 02:00:00:00:00:01" -H "Client-Id: 11111111-2222-4333-8444-555555555555" `
  -H "Content-Type: application/json" -d '{\"version\":2}'
```
