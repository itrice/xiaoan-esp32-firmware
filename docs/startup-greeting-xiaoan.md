# zh-CN 启动问候：小安

固件启动完成并进入 idle 后，会从三段内嵌本地 OGG/Opus 音频中随机播放一段，不依赖服务端或网络：

- `main/assets/locales/zh-CN/welcome.ogg`：你好呀，我是小安。我们一起学习吧。
- `welcome_2.ogg`：欢迎回来，我是小安。今天也一起进步一点点。
- `welcome_3.ogg`：你好，我是小安。准备好了吗？我们慢慢来。

音频规格：Ogg Opus、48 kHz 输入、单声道、16 kbps、60 ms 帧，保留原资源文件名，构建时由 `gen_lang.py` 打包进语言资源。
