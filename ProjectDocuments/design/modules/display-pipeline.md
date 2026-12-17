# 模块设计：显示管线

> 对应代码：`main/display/epd_display/epd_display_75.*`、
> `main/study/study_page_sink.h`、`main/boards/study-ai/*/`。
> 本文只描述学习终端使用的显示路径；仓库其它 LVGL/OLED 显示不在范围内。

## 1. 抽象：StudyPageSink

学习会话只依赖一个很窄的接口，避免把“会话”和“显示驱动”耦合：

```cpp
class StudyPageSink {
    virtual bool ShowPage(const uint8_t* frame) = 0;      // 800x480 1bpp 整页
    virtual void SetTimer(int64_t seconds, bool running) = 0;  // 负数隐藏
    virtual bool SupportsPageDisplay() const;            // 小屏返回 false
    virtual bool SupportsPartialRefresh() const;         // 是否可局部刷新
    virtual void ShowStatus(const std::string& status);  // 短 ASCII 状态
};
```

规则：

- 整页格式固定：800×480、1bpp、行优先、MSB first、0=黑、1=白；
- 状态条是**设备本地合成**的（番茄钟、电量），不是后端页面内容；
- 面板能力用虚函数暴露，学习逻辑不做 `if (board == ...)` 分支。

## 2. 墨水屏（UC8179 7.5"）

### 2.1 刷新流程

```
ShowPage(frame)
  └─ 合并到本地 page_（电池/计时器随时可改）
       └─ RequestRefresh() → refresh 任务
            ├─ 50 ms 合并突发请求
            ├─ 全刷：PanelInit（必要时）+ PushFrame
            ├─ 词汇页局刷：FindDirtyRect → PushPartialRegion（8 像素对齐）
            └─ 状态条变化：仅推状态条脏区
```

- 三个 48 KB 帧缓冲（`page_ / frame_ / tx_frame_`）优先放 PSRAM，失败回退内部 RAM；
- 每次推送快照到 `tx_frame_`，避免刷新过程中被改写；
- 全刷约 3 秒并伴随闪烁；`BUSY` 低电平为忙，驱动有 20 秒超时；
- 只有状态条变化时，脏区通常落在 `x 620..792, y 440..476`；词汇页换页时
  脏矩形由整帧差异计算。每 15 次局刷强制一次全刷清除残影。
- 整页局刷只对 `StudyController::AllowsPartialRefresh()` 放行的词汇页 URL
  （`/api/eink/vocab/page*`）开放；首页 dashboard、数学题页和普通整页始终整刷，
  避免不同版式切换叠影。
- 驱动把当前页与上次已显示页逐字节比较，取最小脏矩形并按 8 像素对齐；经 PSRAM
  到内部 SRAM `scratch_` 后仍走与全刷一致的 4 KB DMA 批量发送。

### 2.2 状态条

- 计时器文本 `MM:SS`，运行中在左侧画一个实心方块；
- 电量图标画在右侧；
- 后端必须把保留区留白，否则本地状态条会叠在题目上；
- 状态条内容来自 `SetTimer()` / `SetBatteryLevel()`，与后端页面无关。

### 2.3 文本能力

面板**不排中文**：`SetStatus`、`ShowNotification`、`SetEmotion`、
`SetChatMessage` 只做日志，不渲染。任何需要中文的内容都必须由后端出图。

## 3. TFT 过渡屏（128×160）

`TftStudySink` 不画整页：

- `ShowPage()` 直接返回 `false`（帧被丢弃，但下载链路仍执行，用于验证 HTTP/ETag）；
- `ShowStatus()` 把 `3/17 Q` 这类短文本交给主任务，用 `ShowNotification`
  弹提示 1.5 秒；
- `SetTimer()` 忽略。

这是墨水屏到货前的验证手段：能验证配网、对话、MCP、拉页、缓存，
不能验证页面观感与局刷。

## 4. 局刷开关

`EPD_ENABLE_PARTIAL_REFRESH` 在 `study-s3-epaper75-simplex` 的 `config.h` 中为
`1`（其它板仍由各自板级宏控制）：

- 已完成全刷真机序列：白底标题、全黑、全白、棋盘格均正确；修复 SCK 飞线后，
  临时局刷自检约 370 ms 成功，正式词汇页与首页/数学页的跨版式切换仍需继续观察；
- 每 15 次局刷强制刷新一次面板；全刷/局刷切换前按 UC8179 时序重新初始化，
  窗口参数完整发送 9 字节；
- 打开后番茄钟每分钟更新一次状态条，关闭时每 5 分钟才重画；
- 局刷命令序列：`0x50`（VCOM）、`0x91`（进局刷）、`0x90`（窗口）、
  `0x13`（新帧）、`0x12`（刷新），窗口按 8 像素对齐。

## 5. 服务端推页路径

数学模式：

```
服务端 _show_math_page()
  └─ self.study.show_page {url}
       └─ StudyController 入队 → study worker
            └─ StudyClient::FetchPage(url, etag) → 48,000 B → sink->ShowPage
  └─ self.study.status_text {text:"M 3/5 Q"}
```

- 同一 URL 再请求带 `If-None-Match`；304 且本地就是该页 → 不刷屏；
- 换 URL 收到 304 → 无条件重拉；
- 失败时状态条显示 `page error`，保留上一页。

## 6. 换板/换屏时要改什么

| 项 | 位置 |
|---|---|
| 引脚与 SPI | 板级 `config.h` + 板构造函数 |
| 是否画整页 | `StudyPageSink::ShowPage` 实现与 `SupportsPageDisplay` |
| 状态条坐标 | `epd_display_75.cc` 的 `DrawStatusLocked` / `PushPartialStrip`，**必须与后端留白一致** |
| 局刷能力 | `SetPartialRefreshEnabled` 与板级宏 |
| 分区与字体 | `main/CMakeLists.txt` 的板级分支 |

注意：`SupportsPageDisplay()` 目前没有调用方——TFT 通过 `ShowPage` 返回 false
丢弃帧来绕过。若以后要让小屏真正跳过 48 KB 下载，需要改
`StudyController::kStudyShowPage` 先询问 sink 能力。

## 7. 已知限制

- 整屏全刷闪烁 3 秒，不能用于频繁动画；
- 局刷仅保证后端同版式的词汇页；跨版式切换仍应整刷，且长期残影边界需继续观察；
- 设备端没有中文点阵，状态文字只支持 ASCII 5×7；
- 状态条覆盖区域是硬编码坐标，换分辨率必须同步修改三处（驱动、后端、文档）。
