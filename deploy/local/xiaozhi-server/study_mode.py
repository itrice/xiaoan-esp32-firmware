"""学习模式：由服务端驱动的语文/英语听写与数学作业。

设计原则（见 docs/study-mode-design_zh.md）：判断权在服务端，设备只是执行器。
闸门位于 ASR 文本 -> 大模型之前（receiveAudioHandle.startToChat 调用
handle_study_command），命中学习命令时模型根本不运行；学习期间其余输入
一律拦截并限流提醒，不进 LLM。

听写与数学都会把题面推到设备：数学读 /api/eink/bundle 的 math 列表，
听写读同一份 bundle 的 chinese/english 列表（每题带 questionUrl/answerUrl）。
页面地址来自 bundle 而不是自己拼 index，因为 bundle 的索引属于后端自己的
听写队列；后端尚无该词音频时仍然推页，孩子至少能看到题面。

三个状态：
    chat      普通聊天
    menu      "开始学习"后询问科目，等待孩子回答
    dictation 听写（每词朗读 REPEAT_TIMES 遍，遍间 GAP_SECONDS 秒）
    math      数学作业（通过设备 MCP 工具推题/翻页）

可调项（环境变量）：
    STUDY_API_BASE       学习后端地址，默认 http://192.168.1.66:3000
    STUDY_REPEAT_TIMES   每个词朗读遍数，默认 2
    STUDY_GAP_SECONDS    遍间隔秒数，默认 2
    STUDY_IDLE_SECONDS   多久没有命令自动结束，默认 180
    STUDY_MAX_ITEMS      每轮最多词数，默认 25（后端 dailyLimit）
"""

import asyncio
import json
import os
import random
import re
import time
import tempfile
import urllib.parse
import urllib.request
import uuid

from core.handle.sendAudioHandle import send_tts_message
from core.providers.tts.dto.dto import ContentType, SentenceType, TTSMessageDTO

TAG = "study_mode"

STUDY_API_BASE = os.environ.get("STUDY_API_BASE", "http://192.168.1.66:3000").rstrip("/")
REPEAT_TIMES = max(1, int(os.environ.get("STUDY_REPEAT_TIMES", "2")))
GAP_SECONDS = max(0.0, float(os.environ.get("STUDY_GAP_SECONDS", "2")))
IDLE_SECONDS = max(30, int(os.environ.get("STUDY_IDLE_SECONDS", "180")))
MAX_ITEMS = max(1, int(os.environ.get("STUDY_MAX_ITEMS", "25")))
MENU_TIMEOUT_SECONDS = 30
STUDY_MEDIA_BASE_URL = os.environ.get(
    "STUDY_MEDIA_BASE_URL", "http://192.168.1.111:8003"
).rstrip("/")

REMIND_DICTATION = "现在是学习时间，请专心听写"
REMIND_MATH = "现在是学习时间，请专心做作业"
REMIND_COOLDOWN = 15.0
COMPLETION_PHRASES = (
    "太棒了，今天又完成了一项小挑战！",
    "做得真不错，给你点个赞！",
    "真厉害，我们下次继续加油！",
    "完成得很好，辛苦啦！",
)
EARLY_END_PHRASES = (
    "好的，今天先到这里，休息一下吧。",
    "知道了，先停在这里，下次再继续。",
    "好的，先休息一下吧。",
    "今天先到这里吧。",
)

_SUBJECT_WORDS = (
    (("语文", "中文", "生字", "字词", "听写语文"), "chinese"),
    (("英语", "英文", "english", "单词"), "english"),
    (("数学", "算术", "错题", "做题"), "math"),
)
_UNSUPPORTED_HINT = "现在只支持语文听写、英语听写和数学作业，你想做哪一个？"

START_WORDS = ("开始学习", "开始听写", "开始作业", "开始上课")
HOME_COMMANDS = (
    "显示首页", "回到首页", "返回首页", "打开首页", "看首页", "首页",
    "显示主页", "回到主页", "返回主页", "打开主页", "看主页", "主页",
)
SLEEP_COMMANDS = (
    "小布安静",
    "小布请安静",
    "请小布安静",
)
POMODORO_DEFAULT_MINUTES = 25
POMODORO_TRACKS = (
    {
        "title": "晨光",
        "url": f"{STUDY_MEDIA_BASE_URL}/music/pomodoro/morning-light.ogg",
    },
    {
        "title": "微风",
        "url": f"{STUDY_MEDIA_BASE_URL}/music/pomodoro/gentle-breeze.ogg",
    },
    {
        "title": "书页",
        "url": f"{STUDY_MEDIA_BASE_URL}/music/pomodoro/quiet-page.ogg",
    },
)
POMODORO_START_COMMANDS = (
    "开始番茄钟",
    "开始番茄时钟",
    "启动番茄钟",
    "启动番茄时钟",
    "开始专注",
    "来个番茄钟",
    "来一个番茄钟",
)
POMODORO_STOP_COMMANDS = (
    "停止番茄钟",
    "结束番茄钟",
    "取消番茄钟",
    "停止专注",
    "结束专注",
)
MUSIC_NEXT_COMMANDS = ("下一首", "换一首", "切歌", "换首音乐")
MUSIC_STOP_COMMANDS = (
    "停止播放",
    "停止音乐",
    "结束播放",
    "关闭音乐",
    "别放音乐",
)
MUSIC_PAUSE_COMMANDS = ("暂停音乐", "暂停播放")
MUSIC_RESUME_COMMANDS = ("继续播放", "恢复音乐", "继续音乐", "继续放音乐")

DICTATION_COMMANDS = (
    (("听写完成", "听写结束", "结束听写", "写完了", "完成听写", "不听了"), "finish"),
    (("再播放一遍", "再读一遍", "再念一遍", "再放一遍", "再说一遍", "重复一遍", "重复"), "repeat"),
    (("下一个", "下一条", "下一个词"), "next"),
    (("上一个", "上一条", "上一个词"), "prev"),
    (("退出学习", "结束学习", "退出"), "exit"),
)

MATH_COMMANDS = (
    (("完成作业", "作业完成", "做完了", "写完了", "结束作业", "不做了"), "finish"),
    (("看答案", "显示答案", "答案", "翻到答案"), "answer"),
    (("看题目", "回到题目", "题目"), "question"),
    (("下一题", "下一张", "下一个", "下一道"), "next"),
    (("上一题", "上一张", "上一个", "上一道"), "prev"),
    (("退出学习", "结束学习", "退出"), "exit"),
)

_PUNCT = re.compile(r"[\s。，、！？,.!?\"'“”‘’：:；;（）()\[\]【】]")
_POMODORO_MINUTES = re.compile(r"(\d{1,3})\s*分钟")


# --------------------------------------------------------------------------
# 小工具
# --------------------------------------------------------------------------
def _normalize(text):
    return _PUNCT.sub("", text or "").lower()


def _http_get(url, timeout=8):
    with urllib.request.urlopen(url, timeout=timeout) as response:
        return response.read()


_MCP_TIMEOUT_SECONDS = float(os.environ.get("STUDY_MCP_TIMEOUT", "8"))


def _safe_unlink(path):
    try:
        if path and os.path.exists(path):
            os.unlink(path)
    except OSError:
        pass


def _duration_seconds(path):
    try:
        from pydub import AudioSegment

        return AudioSegment.from_file(path).duration_seconds
    except Exception:  # noqa: BLE001 - 估不准就按 1.2 秒处理
        return 1.2


_FIRE_TASKS = set()


def _fire_device_tool(conn, name, args=None):
    """异步触发设备端 MCP 工具，不等结果。

    闸门运行在连接收包协程里（textMessageProcessor 串行 await 处理器），
    如果在这里 await call_mcp_tool，设备返回的 MCP 结果就排在这条死锁链后面，
    永远处理不到，直到 30 秒超时。所以必须丢到独立任务里。

    任务引用要留到结束，否则 create_task 的返回值被回收后任务可能被取消。
    """
    task = asyncio.create_task(_call_device_tool(conn, name, args))
    _FIRE_TASKS.add(task)
    task.add_done_callback(_FIRE_TASKS.discard)


async def _call_device_tool(conn, name, args=None):
    """直接调用设备端 MCP 工具，不经过大模型。

    设备上报的工具名是 "self.study.show_page"，MCPClient 内部按净化名
    （非字母数字转下划线）存放，所以调用前必须 sanitize。
    """
    client = getattr(conn, "mcp_client", None)
    if not client:
        conn.logger.bind(tag=TAG).warning(f"学习模式：设备 MCP 客户端不可用，跳过 {name}")
        return None
    try:
        from core.providers.tools.device_mcp.mcp_handler import call_mcp_tool
        from core.utils.util import sanitize_tool_name

        sanitized = sanitize_tool_name(name)
        if not client.has_tool(sanitized):
            conn.logger.bind(tag=TAG).warning(
                f"学习模式：设备未提供工具 {name}（净化名 {sanitized}）"
            )
            return None
        return await call_mcp_tool(
            conn,
            client,
            sanitized,
            json.dumps(args, ensure_ascii=False) if args is not None else "{}",
            timeout=_MCP_TIMEOUT_SECONDS,
        )
    except Exception as exc:  # noqa: BLE001 - 学习模式不能因为一次调用失败就中断
        conn.logger.bind(tag=TAG).warning(f"学习模式：调用 {name} 失败: {exc}")
        return None


# --------------------------------------------------------------------------
# 语音输出：直接向 TTS 管线投递文本/文件
# --------------------------------------------------------------------------
async def _begin_speech(conn):
    """为一段语音生成新的 sentence_id，并让设备真正进入 speaking 状态。

    设备只在 speaking 状态接收 TTS 音频；不先发 tts/start，服务器推过来的音频
    会被固件直接丢弃（屏幕还停在“聆听中”），表现为“问了科目却没有声音”。
    """
    conn.sentence_id = uuid.uuid4().hex
    conn.client_abort = False
    conn.client_is_speaking = True
    conn.tts.tts_audio_first_sentence = True
    await send_tts_message(conn, "start")
    return conn.sentence_id


async def _speak_text(conn, text):
    """让 TTS 念一句话（提示与结束语）。

    顺序必须与 conn.chat 一致：FIRST 只用来重置句子状态，文本走 MIDDLE 才会被
    送进 TTS；FIRST 携带的 TEXT/FILE 会被 tts_text_priority_thread 的 FIRST 分支
    吞掉。sendAudioMessage 在 LAST 时会发 tts/stop，设备随即可回到聆听。
    """
    if not text:
        return
    sid = await _begin_speech(conn)
    conn.tts.tts_text_queue.put(
        TTSMessageDTO(
            sentence_id=sid,
            sentence_type=SentenceType.FIRST,
            content_type=ContentType.ACTION,
        )
    )
    conn.tts.tts_text_queue.put(
        TTSMessageDTO(
            sentence_id=sid,
            sentence_type=SentenceType.MIDDLE,
            content_type=ContentType.TEXT,
            content_detail=text,
        )
    )
    conn.tts.tts_text_queue.put(
        TTSMessageDTO(
            sentence_id=sid,
            sentence_type=SentenceType.LAST,
            content_type=ContentType.ACTION,
        )
    )


def _enqueue_file(conn, path, sentence_type, sid):
    conn.tts.tts_text_queue.put(
        TTSMessageDTO(
            sentence_id=sid,
            sentence_type=sentence_type,
            content_type=ContentType.FILE,
            content_file=path,
        )
    )


def _enqueue_last(conn, sid):
    conn.tts.tts_text_queue.put(
        TTSMessageDTO(
            sentence_id=sid,
            sentence_type=SentenceType.LAST,
            content_type=ContentType.ACTION,
        )
    )


# --------------------------------------------------------------------------
# 学习后端
# --------------------------------------------------------------------------
async def _fetch_dictation_queue(subject):
    """今日到期优先，不足补今日新词，按 itemId 去重，上限 MAX_ITEMS。"""
    items, seen = [], set()

    def add(entries):
        for entry in entries:
            item_id = entry.get("itemId")
            if not item_id or item_id in seen:
                continue
            seen.add(item_id)
            items.append(
                {
                    "itemId": item_id,
                    "prompt": entry.get("prompt", ""),
                    "listType": entry.get("listType", ""),
                }
            )
            if len(items) >= MAX_ITEMS:
                return

    try:
        raw = await asyncio.to_thread(
            _http_get, f"{STUDY_API_BASE}/api/vocab/review/today?subject={subject}"
        )
        add(json.loads(raw.decode("utf-8")).get("items", []))
    except Exception as exc:  # noqa: BLE001 - 复习队列拿不到就只读新词
        pass
    if len(items) < MAX_ITEMS:
        try:
            raw = await asyncio.to_thread(
                _http_get, f"{STUDY_API_BASE}/api/vocab/dictation?subject={subject}&scope=new"
            )
            add(json.loads(raw.decode("utf-8")).get("items", []))
        except Exception as exc:  # noqa: BLE001
            if not items:
                raise
    return items


async def _fetch_math_queue():
    raw = await asyncio.to_thread(_http_get, f"{STUDY_API_BASE}/api/eink/bundle")
    data = json.loads(raw.decode("utf-8"))
    for playlist in data.get("playlist", []):
        if playlist.get("subject") == "math":
            return playlist.get("items", [])
    return []


# 题面地址缓存：科目 -> [{question, answer}, ...]，与后端的听写队列同序。
# 听写开始前取一次即可；30 秒内重复开始不重复请求。
_PAGES_CACHE_TTL = 30.0
_pages_cache = {"at": 0.0, "pages": {}}


async def _fetch_dictation_pages():
    """从 /api/eink/bundle 取每科每题的题面/答案地址。

    页面索引属于后端自己的听写队列（今日到期优先）；我们另拼的队列是
    review/today + scope=new，两者在有新词时长度不同，所以直接用 bundle
    排好的 URL，避免索引错位。拿不到时返回空表：听写照常，只是不推页。
    """
    now = time.time()
    if now - _pages_cache["at"] < _PAGES_CACHE_TTL:
        return _pages_cache["pages"]

    def load():
        raw = _http_get(f"{STUDY_API_BASE}/api/eink/bundle")
        return json.loads(raw.decode("utf-8"))

    pages = {}
    try:
        bundle = await asyncio.to_thread(load)
        for playlist in bundle.get("playlist", []):
            subject = playlist.get("subject")
            if subject not in ("chinese", "english"):
                continue
            pages[subject] = [
                {
                    "question": item.get("questionUrl", ""),
                    "answer": item.get("answerUrl", ""),
                }
                for item in playlist.get("items", [])
            ]
    except Exception as exc:  # noqa: BLE001 - 页面是增强，失败不阻断听写
        _pages_cache["at"] = 0.0
        _pages_cache["pages"] = {}
        return {}
    _pages_cache["at"] = now
    _pages_cache["pages"] = pages
    return pages


def _push_word_page(conn, index=None):
    """把当前词的题面推到屏上；没有对应页面时返回 False（只保留状态条）。"""
    pages = getattr(conn, "study_pages", None) or []
    if index is None:
        index = getattr(conn, "study_index", 0)
    if index >= len(pages):
        return False
    url = pages[index].get("question") or ""
    if not url:
        return False
    _fire_device_tool(conn, "self.study.show_page", {"url": url})
    conn.study_pushed_index = index
    return True


async def _download_word(subject, item_id):
    url = f"{STUDY_API_BASE}/api/eink/audio?subject={subject}&id={item_id}"
    raw = await asyncio.to_thread(_http_get, url)
    handle, path = tempfile.mkstemp(suffix=".ogg")
    with os.fdopen(handle, "wb") as file:
        file.write(raw)
    return path


# --------------------------------------------------------------------------
# 状态清理
# --------------------------------------------------------------------------
def _cancel_tasks(conn):
    for attr in ("study_task", "study_watchdog"):
        task = getattr(conn, attr, None)
        if task and not task.done():
            task.cancel()
        setattr(conn, attr, None)


def _reset_state(conn, keep_menu=False):
    conn.study_state = "menu" if keep_menu else "chat"
    if not keep_menu:
        conn.study_subject = None
        conn.study_items = []
        conn.study_index = 0
        conn.study_showing_answer = False
        conn.study_pages = []
        conn.study_pushed_index = None
        conn.study_audio_warned = False
    conn.study_last_active = time.time()


# --------------------------------------------------------------------------
# 播放
# --------------------------------------------------------------------------
async def _play_word(conn, token):
    """先推当前词的题面，再按 REPEAT_TIMES 遍朗读；播放完让设备回到 listen。

    推页放在取音频之前：后端缺音频时（例如某本词书还没生成 OGG），
    至少屏幕上还能看到这一题，而不是整段听写毫无反应。
    """
    items = getattr(conn, "study_items", [])
    index = getattr(conn, "study_index", 0)
    if not items or index >= len(items):
        return

    if getattr(conn, "study_pushed_index", None) != index:
        _push_word_page(conn, index)

    item = items[index]
    try:
        path = await _download_word(conn.study_subject, item["itemId"])
    except Exception as exc:  # noqa: BLE001
        conn.logger.bind(tag=TAG).warning(f"学习模式：取音频失败 {exc}（{item.get('prompt', '')}）")
        # 后端还没有这个词的音频时整轮都会失败；只提醒一次，别每词都打断。
        if not getattr(conn, "study_audio_warned", False):
            conn.study_audio_warned = True
            await _begin_speech(conn)
            await _speak_text(conn, "这个词暂时没有读音，请先看屏幕上的题面")
        return

    duration = _duration_seconds(path)
    sid = await _begin_speech(conn)
    # FIRST/ACTION resets the sentence; FILE frames must be MIDDLE, otherwise the
    # FIRST branch of the TTS thread consumes them and nothing is played.
    conn.tts.tts_text_queue.put(
        TTSMessageDTO(
            sentence_id=sid,
            sentence_type=SentenceType.FIRST,
            content_type=ContentType.ACTION,
        )
    )

    for round_index in range(REPEAT_TIMES):
        if getattr(conn, "study_token", None) != token or getattr(conn, "study_state", None) != "dictation":
            _safe_unlink(path)
            return
        _enqueue_file(conn, path, SentenceType.MIDDLE, sid)
        conn.logger.bind(tag=TAG).info(
            f"学习模式：第 {index + 1}/{len(items)} 个词，第 {round_index + 1}/{REPEAT_TIMES} 遍"
        )
        if round_index + 1 < REPEAT_TIMES:
            await asyncio.sleep(duration + GAP_SECONDS)

    _enqueue_last(conn, sid)
    asyncio.get_running_loop().call_later(60, _safe_unlink, path)


def _launch_word(conn):
    _cancel_tasks(conn)
    conn.study_token = getattr(conn, "study_token", 0) + 1
    task = asyncio.create_task(_play_word(conn, conn.study_token))
    conn.study_task = task
    if getattr(conn, "study_watchdog", None) is None or conn.study_watchdog.done():
        conn.study_watchdog = asyncio.create_task(_watchdog(conn, conn.study_token))


async def _show_math_page(conn):
    items = getattr(conn, "study_items", [])
    index = getattr(conn, "study_index", 0)
    if not items or index >= len(items):
        return
    item = items[index]
    showing = getattr(conn, "study_showing_answer", False)
    url = item.get("answerUrl") if showing else item.get("questionUrl")
    if not url:
        return
    _fire_device_tool(conn, "self.study.show_page", {"url": url})
    status = f"M {index + 1}/{len(items)} {'A' if showing else 'Q'}"
    _fire_device_tool(conn, "self.study.status_text", {"text": status})


# --------------------------------------------------------------------------
# 会话控制
# --------------------------------------------------------------------------
async def _start_dictation(conn, subject, speak_intro=True):
    try:
        items = await _fetch_dictation_queue(subject)
    except Exception as exc:  # noqa: BLE001
        conn.logger.bind(tag=TAG).warning(f"学习模式：拉取听写队列失败 {exc}")
        await _speak_text(conn, "现在拿不到听写内容，请稍后再试")
        return

    if not items:
        conn.logger.bind(tag=TAG).warning("学习模式：听写队列为空")
        await _speak_text(conn, "今天没有要听写的词")
        return

    _cancel_tasks(conn)
    conn.study_state = "dictation"
    conn.study_subject = subject
    conn.study_items = items
    conn.study_index = 0
    conn.study_last_active = time.time()
    conn.study_audio_warned = False
    # 题面 URL 由后端 bundle 提供；拿不到就退化成只播声音、不推页。
    all_pages = await _fetch_dictation_pages()
    conn.study_pages = all_pages.get(subject, [])
    conn.study_pushed_index = None
    _fire_device_tool(conn, "self.study.set_mode", {"active": True})

    conn.logger.bind(tag=TAG).info(
        f"学习模式：开始 {subject} 听写，共 {len(items)} 个词，每词 {REPEAT_TIMES} 遍，"
        f"可推页 {len(conn.study_pages)} 个"
    )
    if speak_intro:
        await _speak_text(conn, f"开始{'语文' if subject == 'chinese' else '英语'}听写，共 {len(items)} 个词")
        await asyncio.sleep(1.2)
    _fire_device_tool(
        conn,
        "self.study.status_text",
        {"text": f"{'CN' if subject == 'chinese' else 'EN'} 1/{len(items)}"},
    )
    _launch_word(conn)


async def _start_math(conn, speak_intro=True):
    try:
        items = await _fetch_math_queue()
    except Exception as exc:  # noqa: BLE001
        conn.logger.bind(tag=TAG).warning(f"学习模式：拉取数学作业失败 {exc}")
        await _speak_text(conn, "现在拿不到数学作业，请稍后再试")
        return

    if not items:
        conn.logger.bind(tag=TAG).warning("学习模式：数学队列为空")
        await _speak_text(conn, "今天没有要做的数学题")
        return

    _cancel_tasks(conn)
    conn.study_state = "math"
    conn.study_subject = "math"
    conn.study_items = items
    conn.study_index = 0
    conn.study_showing_answer = False
    conn.study_last_active = time.time()
    _fire_device_tool(conn, "self.study.set_mode", {"active": True})

    conn.logger.bind(tag=TAG).info(f"学习模式：开始数学作业，共 {len(items)} 题")
    if speak_intro:
        await _speak_text(conn, f"开始数学作业，共 {len(items)} 题，题目已经显示在屏幕上")
        await asyncio.sleep(1.2)
    await _show_math_page(conn)
    if getattr(conn, "study_watchdog", None) is None or conn.study_watchdog.done():
        conn.study_watchdog = asyncio.create_task(_watchdog(conn, getattr(conn, "study_token", 0)))


async def _end_session(conn, speech=None):
    state = getattr(conn, "study_state", "chat")
    conn.study_token = getattr(conn, "study_token", 0) + 1
    _cancel_tasks(conn)
    _reset_state(conn)
    _fire_device_tool(conn, "self.study.set_mode", {"active": False})
    _fire_device_tool(conn, "self.study.status_text", {"text": ""})
    _fire_device_tool(conn, "self.study.show_page", {"url": "/api/eink/dashboard"})
    conn.logger.bind(tag=TAG).info(f"学习模式：结束（原状态 {state}）")
    if speech:
        await _speak_text(conn, speech)


async def _show_home(conn, speech="好的，已显示首页"):
    """Leave any active session and render the backend dashboard on the panel."""
    state = getattr(conn, "study_state", "chat")
    conn.study_token = getattr(conn, "study_token", 0) + 1
    _cancel_tasks(conn)
    _reset_state(conn)
    _fire_device_tool(conn, "self.study.set_mode", {"active": False})
    _fire_device_tool(conn, "self.study.status_text", {"text": ""})
    _fire_device_tool(conn, "self.study.show_page", {"url": "/api/eink/dashboard"})
    conn.logger.bind(tag=TAG).info(f"学习模式：显示首页（原状态 {state}）")
    if speech:
        await _speak_text(conn, speech)


async def _enter_sleep(conn):
    """Reset the server session and ask the device to enter quiet sleep mode."""
    state = getattr(conn, "study_state", "chat")
    conn.study_token = getattr(conn, "study_token", 0) + 1
    _cancel_tasks(conn)
    _reset_state(conn)
    _fire_device_tool(conn, "self.study.set_mode", {"active": False})
    _fire_device_tool(conn, "self.study.status_text", {"text": ""})
    _fire_device_tool(conn, "self.device.enter_sleep", {})
    conn.logger.bind(tag=TAG).info(f"学习模式：进入睡眠（原状态 {state}）")


async def _ask_subject(conn):
    _cancel_tasks(conn)
    conn.study_state = "menu"
    conn.study_last_active = time.time()
    await _speak_text(conn, "想听写语文、听写英语，还是做数学作业？")
    conn.study_watchdog = asyncio.create_task(
        _watchdog(conn, getattr(conn, "study_token", 0))
    )


async def _watchdog(conn, token):
    """长时间没有命令就自动结束，避免孩子走开后设备一直处于学习模式。"""
    while getattr(conn, "study_state", "chat") in ("dictation", "math", "menu"):
        if getattr(conn, "study_token", None) != token and getattr(conn, "study_state", "") != "menu":
            return
        await asyncio.sleep(5)
        limit = MENU_TIMEOUT_SECONDS if conn.study_state == "menu" else IDLE_SECONDS
        if time.time() - getattr(conn, "study_last_active", 0) > limit:
            conn.logger.bind(tag=TAG).info("学习模式：超时，自动结束")
            if conn.study_state == "menu":
                _reset_state(conn)
            else:
                await _end_session(conn, "听写结束" if conn.study_state == "dictation" else "数学作业结束")
            return


def _detect_subject(normalized):
    for words, subject in _SUBJECT_WORDS:
        if any(word in normalized for word in words):
            return subject
    return None


def _is_finish_phrase(normalized):
    return any(
        word in normalized
        for word in ("听写完成", "听写结束", "结束听写", "写完了", "完成作业", "作业完成")
    )


def _match_command(table, normalized):
    for words, action in table:
        if any(word in normalized for word in words):
            return action
    return None


def _completion_phrase():
    return random.choice(COMPLETION_PHRASES)


def _early_end_phrase():
    return random.choice(EARLY_END_PHRASES)


def _on_last_item(conn):
    items = getattr(conn, "study_items", ())
    index = getattr(conn, "study_index", 0)
    return bool(items) and index + 1 >= len(items)


def _pomodoro_minutes(text):
    match = _POMODORO_MINUTES.search(text or "")
    if not match:
        return POMODORO_DEFAULT_MINUTES
    return max(1, min(120, int(match.group(1))))


def _is_pomodoro_start(text):
    if any(word in text for word in POMODORO_START_COMMANDS):
        return True
    has_timer = "番茄钟" in text or "番茄时钟" in text
    has_start = any(word in text for word in ("开始", "启动", "来个", "来一个"))
    return has_timer and (has_start or _POMODORO_MINUTES.search(text) is not None)


def _music_track(conn, advance=False):
    index = getattr(conn, "pomodoro_music_index", 0)
    if not isinstance(index, int) or not 0 <= index < len(POMODORO_TRACKS):
        index = 0
    if advance:
        index = (index + 1) % len(POMODORO_TRACKS)
    conn.pomodoro_music_index = index
    return POMODORO_TRACKS[index]


def _handle_pomodoro_command(conn, normalized):
    """Handle timer and music commands without involving the language model."""
    if any(word in normalized for word in POMODORO_STOP_COMMANDS):
        _fire_device_tool(conn, "self.pomodoro.stop", {})
        conn.logger.bind(tag=TAG).info("番茄钟：停止计时和背景音乐")
        return True

    if _is_pomodoro_start(normalized):
        minutes = _pomodoro_minutes(normalized)
        track = _music_track(conn)
        _fire_device_tool(
            conn,
            "self.pomodoro.start",
            {
                "minutes": minutes,
                "music_url": track["url"],
                "music_title": track["title"],
            },
        )
        conn.logger.bind(tag=TAG).info(
            f"番茄钟：开始 {minutes} 分钟，背景音乐 {track['title']}（{track['url']}）"
        )
        return True

    if any(word in normalized for word in MUSIC_NEXT_COMMANDS):
        track = _music_track(conn, advance=True)
        _fire_device_tool(
            conn,
            "self.music.next",
            {"url": track["url"], "title": track["title"]},
        )
        conn.logger.bind(tag=TAG).info(
            f"番茄钟：后端切歌到 {track['title']}（{track['url']}）"
        )
        return True

    if any(word in normalized for word in MUSIC_STOP_COMMANDS):
        _fire_device_tool(conn, "self.music.stop", {})
        conn.logger.bind(tag=TAG).info("番茄钟：停止背景音乐，计时继续")
        return True

    if any(word in normalized for word in MUSIC_PAUSE_COMMANDS):
        _fire_device_tool(conn, "self.music.pause", {})
        conn.logger.bind(tag=TAG).info("番茄钟：暂停背景音乐")
        return True

    if any(word in normalized for word in MUSIC_RESUME_COMMANDS):
        _fire_device_tool(conn, "self.music.resume", {})
        conn.logger.bind(tag=TAG).info("番茄钟：恢复背景音乐")
        return True

    return False


# --------------------------------------------------------------------------
# 入口
# --------------------------------------------------------------------------
async def handle_study_command(conn, text):
    """True 表示这句话已被学习模式消费，不能再进入大模型。"""
    normalized = _normalize(text)
    if not normalized:
        return False

    state = getattr(conn, "study_state", "chat")

    # Sleeping is intentionally silent. The device closes the audio channel in
    # response to the MCP call above and re-arms its local wake word.
    if any(word in normalized for word in SLEEP_COMMANDS):
        await _enter_sleep(conn)
        return True

    # Home is a global command: it works from chat, menu, dictation and math.
    if any(word in normalized for word in HOME_COMMANDS):
        await _show_home(conn)
        return True

    if _handle_pomodoro_command(conn, normalized):
        return True

    # 菜单状态：只认科目，未识别就重复提示（不返回聊天）
    if state == "menu":
        conn.study_last_active = time.time()
        # 菜单里也必须能退出：此前这里把「结束学习」当成没听懂，孩子会被
        # 反复追问困在菜单里（只能等 30 秒超时）。
        if _match_command(DICTATION_COMMANDS, normalized) in ("exit", "finish") or any(
            word in normalized for word in ("结束学习", "退出学习", "不学了")
        ):
            await _end_session(conn, "已退出学习")
            return True
        subject = _detect_subject(normalized)
        if subject == "math":
            await _start_math(conn)
        elif subject in ("chinese", "english"):
            await _start_dictation(conn, subject)
        else:
            await _speak_text(conn, _UNSUPPORTED_HINT)
        return True

    if state == "dictation":
        action = _match_command(DICTATION_COMMANDS, normalized)
        if action is None:
            now = time.time()
            if now - getattr(conn, "study_last_remind", 0) > REMIND_COOLDOWN:
                conn.study_last_remind = now
                await _speak_text(conn, REMIND_DICTATION)
            conn.logger.bind(tag=TAG).info(f"学习模式：忽略非命令输入「{text}」")
            return True

        conn.study_last_active = time.time()
        if action == "exit":
            await _end_session(conn, _early_end_phrase())
        elif action == "finish":
            await _end_session(
                conn,
                _completion_phrase() if _on_last_item(conn) else _early_end_phrase(),
            )
        elif action == "repeat":
            _launch_word(conn)
        elif action == "next":
            if conn.study_index + 1 >= len(conn.study_items):
                await _end_session(conn, _completion_phrase())
                return True
            conn.study_index += 1
            _fire_device_tool(
                conn,
                "self.study.status_text",
                {
                    "text": f"{'CN' if conn.study_subject == 'chinese' else 'EN'} "
                    f"{conn.study_index + 1}/{len(conn.study_items)}"
                },
            )
            _launch_word(conn)
        elif action == "prev":
            conn.study_index = max(0, conn.study_index - 1)
            _launch_word(conn)
        return True

    if state == "math":
        action = _match_command(MATH_COMMANDS, normalized)
        if action is None:
            now = time.time()
            if now - getattr(conn, "study_last_remind", 0) > REMIND_COOLDOWN:
                conn.study_last_remind = now
                await _speak_text(conn, REMIND_MATH)
            conn.logger.bind(tag=TAG).info(f"学习模式：忽略非命令输入「{text}」")
            return True

        conn.study_last_active = time.time()
        if action == "exit":
            await _end_session(conn, _early_end_phrase())
        elif action == "finish":
            await _end_session(
                conn,
                _completion_phrase() if _on_last_item(conn) else _early_end_phrase(),
            )
        elif action == "answer":
            conn.study_showing_answer = True
            await _show_math_page(conn)
        elif action == "question":
            conn.study_showing_answer = False
            await _show_math_page(conn)
        elif action == "next":
            if conn.study_index + 1 >= len(conn.study_items):
                await _end_session(conn, _completion_phrase())
                return True
            conn.study_index += 1
            conn.study_showing_answer = False
            await _show_math_page(conn)
        elif action == "prev":
            conn.study_index = max(0, conn.study_index - 1)
            conn.study_showing_answer = False
            await _show_math_page(conn)
        return True

    # 聊天状态：入口识别。孩子不一定说“开始学习”，“进入学习模式 / 我要学习”
    # 之类的说法也必须进入问科目，否则这句话会落进大模型，由模型自作主张
    # （此前就是这样默认进了数学）。
    if any(
        word in normalized
        for word in ("开始学习", "进入学习", "学习模式", "我要学习", "要学习", "开始上课")
    ):
        await _ask_subject(conn)
        return True

    # 不在学习状态时说“结束学习”：这是一句明确的意图，不该交给大模型
    # （模型曾把它当工具名念出来，孩子听到的就是“self_study_stop{}”）。
    if any(word in normalized for word in ("结束学习", "退出学习", "不学了", "不想学了")):
        await _show_home(conn, "好的，休息一下吧")
        return True

    subject = None
    wants = any(word in normalized for word in ("听写", "作业", "做题"))
    if wants and not _is_finish_phrase(normalized):
        subject = _detect_subject(normalized)

    if subject == "math" and "作业" in normalized:
        await _start_math(conn)
        return True
    if subject in ("chinese", "english") and "听写" in normalized:
        await _start_dictation(conn, subject)
        return True
    if subject == "chinese" and ("听写" in normalized or "字词" in normalized or "生字" in normalized):
        await _start_dictation(conn, subject)
        return True
    if subject == "english" and ("听写" in normalized or "单词" in normalized):
        await _start_dictation(conn, subject)
        return True
    if "听写" in normalized or "开始作业" in normalized:
        # 提到听写/作业但没说科目：先问
        if _detect_subject(normalized) is None:
            await _ask_subject(conn)
            return True

    return False
