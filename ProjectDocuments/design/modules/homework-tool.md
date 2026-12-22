# 模块设计：作业查询工具 `get_homework`（历史归档）

> **已废弃**：旧 `xiaozhi-server` 插件及部署已删除。当前学习摘要和语音入口由
> `xiaoan-agent` 网关实现。本文仅保留旧行为说明，不作为部署依据。

## 1. 用途

孩子问“今天还有哪些任务要完成 / 今天要学什么 / 作业做完没有”时，由大模型调用
这个工具，直接读学习后端的今日汇总并用一句话播报。

关键设计：**数字必须准确**。所以插件用 `Action.RESPONSE` 把中文句子直接送进
TTS，不经模型改写（模型改写容易漏科、改数字、加寒暄）。

## 2. 调用链

```
设备语音
  └─ ASR 文本 → 闸门（学习模式的普通输入会被拦；聊天状态直接放行）
       └─ LLM function_call：get_homework(subject?)
            └─ HTTP GET {HOMEWORK_API_BASE}/api/home/summary
                 └─ compose_sentence() → Action.RESPONSE → TTS
```

实测（2026-12-11 本地服务端日志）：

- `执行工具: get_homework，参数: {}`
- `homework: 今天的作业：英语还有20个单词要复习；数学还有1道错题要复习。`
- TTS 分句播报，没有进入模型自由回答。

## 3. 返回格式

后端 `GET /api/home/summary`：

```json
{"date":"2026-12-08",
 "tasks":{"chinese":{"due":34,"deferred":9,"reviewedToday":15},
          "english":{"due":26,"deferred":1,"reviewedToday":26},
          "math":{"due":19,"total":22,"mastered":14}}}
```

拼句规则（`compose_sentence()`）：

| 条件 | 输出 |
|---|---|
| 某科 `due > 0` 且 `reviewedToday > 0` | `语文还有34个字词要复习，今天已经完成15个字词` |
| 某科 `due > 0` 且今天没完成 | `英语还有26个单词要复习` |
| 某科 `due <= 0` 但今天完成过 | `语文已经完成15个字词` |
| 三科都没有 `due` | **`今天没有要做的学习任务了，都完成啦，休息一下吧。`** |
| 指定了 `subject` | `语文：…`；该科没任务时 `语文今天没有要做的任务了。` |

单位：语文「个字词」、英语「个单词」、数学「道错题」。

## 4. 必须遵守的插件约定（踩过的坑）

1. **`ToolType.WAIT` 不会收到 `conn` 参数。** 只有 `SYSTEM_CTL / IOT_CTL /
   CHANGE_SYS_PROMPT` 这类才传 `conn`。签名写 `def f(conn, ...)` 会被执行器
   捕获异常，并把 `str(e)` 当回复念出来（听到的是英文
   “missing 1 required positional argument: 'conn'”）。
2. **执行器会把 Python 异常文本送 TTS。** 因此函数内部必须自己 try/except
   包住全部逻辑，任何失败都返回一句中文兜底。
3. **签名用 `def get_homework(subject=None, *args, **kwargs)`**，吞掉多余参数。
4. **`config_loader.load_config()` 是异步函数**，同步插件里用不了；配置改从
   环境变量读：`HOMEWORK_API_BASE` / `HOMEWORK_API_TIMEOUT`。
5. **新增插件要改两处**：文件放进 `plugins_func/functions/`；函数名加入
   `Intent.function_call.functions`（该列表是**整体替换**，默认五个插件也要写上）。

## 5. 配置

| 变量 | 默认 | 说明 |
|---|---|---|
| `HOMEWORK_API_BASE` | `http://10.43.215.87` | k3s 集群内 ClusterIP；本地 Docker 必须覆盖为 `http://192.168.1.66:3000` |
| `HOMEWORK_API_TIMEOUT` | `3` 秒 | 超时后播“现在连不上学习服务，稍后再问我一次。” |

部署位置：

- k3s：`xiaozhi-plugin-homework` ConfigMap → `plugins_func/functions/get_homework.py`
- 本地 Docker：`docker-compose.yml` 里把仓库同一文件 subPath 挂进去，
  环境变量在 compose 的 `environment:` 中设置。

## 6. 失败兜底

| 场景 | 播报 |
|---|---|
| 请求失败/超时 | `现在连不上学习服务，稍后再问我一次。` |
| 返回结构异常 | `作业数据读不出来，让家长看一下后台。` |

不抛异常、不说英文、不把 HTTP 细节念给孩子。

## 7. 已知限制与后续

- 目前只播报数量，不播报具体知识点/词表。
- 汇总是“今日”数据，依赖后端时区与日期边界。
- 天气插件 `get_weather` 缺有效 key，日志里有 401，与本工具无关。
- 以后若增加“某一科还有多少”，`subject` 参数已经支持。
