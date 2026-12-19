"""Voice-controlled Chinese stories for the study device.

Stories are episodic, unlike music: the child asks for a series
("讲西游记"), a specific episode ("讲西游记第三十六集", "三打白骨精") or a
continuation ("接着讲"), and the server keeps a per-device bookmark so the
next request resumes where the last one stopped.

The library is scanned from ``plugins.play_story.story_dir`` (default
``/mnt/story``, the read-only mount of ``安子牛学习资料/中文故事``). Each
series is a top-level directory; file names carry the episode number in
several shapes:

    001石猴出世                          -> 1
    3 01黑水河底                         -> part 3, episode 1
    第五部01：狮驼岭上狮驼洞              -> part 5, episode 1
    凯叔·声律启蒙001·一东①                -> 1
    第86集：凯叔·声律启蒙·十四盐②          -> 86

Files are ordered by (part, episode) and renumbered into one continuous
sequence per series, which is what gets announced ("西游记第54集") and
what the bookmark stores. ``(1)``/``(2)`` download copies and episode-0
previews are skipped.

Configured from ``plugins.play_story`` in ``data/.config.yaml``::

    plugins:
      play_story:
        story_dir: "/mnt/story"
        refresh_time: 300

Progress is persisted to ``tmp/story-progress.json`` so a server restart
does not send the child back to episode one.
"""

import asyncio
import difflib
import json
import os
import re
import threading
import time
import traceback

from config.logger import setup_logging
from core.providers.tts.dto.dto import ContentType, SentenceType, TTSMessageDTO
from plugins_func.register import Action, ActionResponse, ToolType, register_function

TAG = __name__
logger = setup_logging()

DEFAULT_EXTS = (".mp3", ".m4a", ".aac", ".flac", ".wav", ".ogg")
# A title must beat this to be played on a bare title query ("三打白骨精").
MIN_TITLE_SCORE = 0.60
# Above this the query clearly names an episode, so it wins over the series
# name the title happens to contain ("西游记计捉黑熊怪").
STRONG_TITLE_SCORE = 0.85
MAX_QUERY_NUMBER = 999

PROGRESS_PATH = os.environ.get("STORY_PROGRESS_FILE", "tmp/story-progress.json")

_INDEX_LOCK = threading.Lock()
_INDEX = {"stamp": 0.0, "dir": "", "exts": (), "entries": []}
_PROGRESS_LOCK = threading.Lock()
_PROGRESS = None  # loaded lazily: {device_id: {"series": str, "seq": int}}

_PUNCT = re.compile(r"[\s_()（）·•,，。.!！?？'\"\-—:：、~～①-⑳]+")
_COPY_SUFFIX = re.compile(r"\s*(?:\(\d+\)|（\d+）|_decrypted| - 副本)\s*$")
_CN_DIGITS = {
    "零": 0, "一": 1, "二": 2, "两": 2, "三": 3, "四": 4, "五": 5,
    "六": 6, "七": 7, "八": 8, "九": 9, "十": 10,
}
_SERIES_SUFFIX = re.compile(r"[（(](?:中文|普通话|完整版)[）)]\s*$")

_EP_SUFFIX = re.compile(r"第\s*(\d+|[一二两三四五六七八九十]+)\s*集")
_PART_IN_NAME = re.compile(r"第\s*([一二两三四五六七八九十]+)\s*部")
_PART_LOCAL_EP = re.compile(r"第\s*([一二两三四五六七八九十]+)\s*部\s*(\d{1,3})")
_LEADING_PART_EP = re.compile(r"^(\d)\s+(\d{1,3})")
_LEADING_NUMBER = re.compile(r"^(\d{3,4})")
_SOUNDMARK = re.compile(r"声律启蒙[·•]?\s*(\d{1,3})")
_ANY_NUMBER = re.compile(r"(\d{1,3})")

# Leading verbs a child adds to the request ("讲西游记" / "我要听三打白骨精").
_LEAD_PHRASES = (
    "给我讲一个", "给我讲个", "给我讲", "给我们讲", "讲一个", "讲个", "讲",
    "我要听", "我想听", "我要", "我想", "播放", "放一下", "听听", "听",
    "来一个", "来个", "启动", "打开",
)
_CONTINUE_WORDS = ("继续", "接着", "下一个", "下一集", "然后呢", "后来呢")
_PREVIOUS_WORDS = ("上一个", "上一集", "前一个", "前一集")
_RESTART_WORDS = ("从头", "重新讲", "重新开始", "第一集开始", "再讲一遍")
_RANDOM_WORDS = ("随便", "随机", "任意", "哪个都行")


def _normalize(text):
    return _PUNCT.sub("", (text or "").lower())


def _cn_to_int(text):
    """'三' -> 3, '三十六' -> 36, '12' -> 12, '' -> 0."""
    text = (text or "").strip()
    if not text:
        return 0
    if text.isdigit():
        return int(text)
    if "十" in text:
        left, _, right = text.partition("十")
        tens = _CN_DIGITS.get(left, 1) if left else 1
        ones = _CN_DIGITS.get(right, 0) if right else 0
        return tens * 10 + ones
    return _CN_DIGITS.get(text, 0)


def _series_name(dirname):
    return _SERIES_SUFFIX.sub("", dirname).strip() or dirname


def _part_from_text(text):
    match = _PART_IN_NAME.search(text or "")
    return _cn_to_int(match.group(1)) if match else 0


def _parse_stem(stem):
    """(episode, part_hint) from one file name; (0, _) when not episodic."""
    match = _EP_SUFFIX.search(stem)
    if match:
        return _cn_to_int(match.group(1)), 0
    match = _PART_LOCAL_EP.search(stem)
    if match:
        return int(match.group(2)), _cn_to_int(match.group(1))
    match = _LEADING_PART_EP.match(stem)
    if match:
        return int(match.group(2)), int(match.group(1))
    match = _LEADING_NUMBER.match(stem)
    if match:
        return int(match.group(1)), 0
    match = _SOUNDMARK.search(stem)
    if match:
        return int(match.group(1)), 0
    match = _ANY_NUMBER.search(stem)
    if match:
        return int(match.group(1)), 0
    return 0, 0


def _clean_title(stem, series):
    title = _COPY_SUFFIX.sub("", stem)
    title = re.sub(r"^第\s*(?:\d+|[一二两三四五六七八九十]+)\s*集\s*[：:]?\s*", "", title)
    title = re.sub(r"^凯叔[·•]?\s*声律启蒙[·•]?\s*\d*\s*[·•]?\s*", "", title)
    title = re.sub(r"^凯叔西游记", "", title)
    if series:
        title = re.sub(r"^" + re.escape(series), "", title)
    title = re.sub(r"^第\s*[一二两三四五六七八九十]+\s*部\s*", "", title)
    title = re.sub(r"^\d{3,4}\s*", "", title)
    title = re.sub(r"^\d\s+\d{1,3}\s*", "", title)
    title = re.sub(r"^\d{1,3}\s*[·•：:]\s*", "", title)
    title = title.strip(" ·•：:-")
    return title or stem.strip()


def _scan(story_dir, exts):
    if not os.path.isdir(story_dir):
        return []
    entries = []
    for dirname in sorted(os.listdir(story_dir)):
        series_root = os.path.join(story_dir, dirname)
        if not os.path.isdir(series_root):
            continue
        series = _series_name(dirname)
        found = {}
        for root, _dirs, files in os.walk(series_root):
            rel = os.path.relpath(root, story_dir)
            part_from_dir = _part_from_text(rel)
            for name in sorted(files):
                if not name.lower().endswith(exts):
                    continue
                stem = os.path.splitext(name)[0]
                # "(1)"/"(2)" copies duplicate an episode that is already there.
                if _COPY_SUFFIX.search(stem):
                    continue
                episode, part_hint = _parse_stem(stem)
                # Episode 0 is the "精彩预告" trailer, not a story.
                if episode <= 0 or episode > MAX_QUERY_NUMBER:
                    continue
                part = part_from_dir or part_hint
                key = (part, episode)
                if key in found:  # same episode twice: keep the first name
                    continue
                found[key] = {
                    "path": os.path.join(root, name),
                    "series": series,
                    "part": part,
                    "episode": episode,
                    "title": _clean_title(stem, series),
                }
        entries.extend(found.values())

    # One continuous episode number per series, in story order.
    entries.sort(key=lambda e: (e["series"], e["part"], e["episode"]))
    counters = {}
    for entry in entries:
        counters[entry["series"]] = counters.get(entry["series"], 0) + 1
        entry["seq"] = counters[entry["series"]]
    return entries


def _get_index(conn):
    """Scan the story library, refreshed at most every `refresh_time` seconds."""
    config = conn.config.get("plugins", {}).get("play_story", {}) or {}
    story_dir = os.path.abspath(config.get("story_dir", "/mnt/story"))
    exts = tuple(e.lower() for e in config.get("story_ext", DEFAULT_EXTS))
    refresh = float(config.get("refresh_time", 300))

    with _INDEX_LOCK:
        stale = (
            _INDEX["dir"] != story_dir
            or not _INDEX["entries"]
            or time.time() - _INDEX["stamp"] > refresh
        )
        if stale:
            started = time.time()
            entries = _scan(story_dir, exts)
            _INDEX.update(entries=entries, dir=story_dir, exts=exts, stamp=time.time())
            series = {}
            for entry in entries:
                series[entry["series"]] = series.get(entry["series"], 0) + 1
            logger.bind(tag=TAG).info(
                f"story index: {len(entries)} episodes in "
                f"{round(time.time() - started, 2)}s ({story_dir}) {series}"
            )
        return list(_INDEX["entries"])


# ---------------------------------------------------------------------------
# Bookmark: survives reconnects and server restarts.
# ---------------------------------------------------------------------------
def _load_progress():
    global _PROGRESS
    if _PROGRESS is not None:
        return _PROGRESS
    data = {}
    try:
        with open(PROGRESS_PATH, "r", encoding="utf-8") as handle:
            loaded = json.load(handle)
            if isinstance(loaded, dict):
                data = loaded
    except (OSError, ValueError):
        data = {}
    _PROGRESS = data
    return _PROGRESS


def _save_progress():
    try:
        os.makedirs(os.path.dirname(PROGRESS_PATH) or ".", exist_ok=True)
        tmp_path = PROGRESS_PATH + ".tmp"
        with open(tmp_path, "w", encoding="utf-8") as handle:
            json.dump(_PROGRESS or {}, handle, ensure_ascii=False, indent=2)
        os.replace(tmp_path, PROGRESS_PATH)
    except OSError as error:
        logger.bind(tag=TAG).warning(f"故事进度保存失败: {error}")


def _device_key(conn):
    return (
        getattr(conn, "device_id", "")
        or getattr(conn, "client_id", "")
        or "default"
    )


def _get_bookmark(conn):
    with _PROGRESS_LOCK:
        item = _load_progress().get(_device_key(conn))
    if not isinstance(item, dict):
        return "", 0
    return str(item.get("series") or ""), int(item.get("seq") or 0)


def _set_bookmark(conn, series, seq):
    with _PROGRESS_LOCK:
        _load_progress()[_device_key(conn)] = {"series": series, "seq": seq}
        _save_progress()


# ---------------------------------------------------------------------------
# Query resolution
# ---------------------------------------------------------------------------
def _strip_lead(text):
    changed = True
    while changed:
        changed = False
        for phrase in _LEAD_PHRASES:
            if text.startswith(phrase):
                text = text[len(phrase):]
                changed = True
    return text


def _score_title(query, title):
    if not query or not title:
        return 0.0
    if query == title:
        return 1.0
    if query in title or title in query:
        short, long = sorted((len(query), len(title)))
        return 0.88 + 0.10 * short / long
    return difflib.SequenceMatcher(None, query, title).ratio()


def _best_title(query, entries):
    best, best_score = None, 0.0
    for entry in entries:
        score = _score_title(query, _normalize(entry["title"]))
        if score > best_score:
            best, best_score = entry, score
    return best, best_score


def _series_counts(entries):
    counts = {}
    for entry in entries:
        counts[entry["series"]] = counts.get(entry["series"], 0) + 1
    return counts


def _pick(entries, series, seq):
    for entry in entries:
        if entry["series"] == series and entry["seq"] == seq:
            return entry
    return None


def _resolve(entries, text, bookmark):
    """Pick the episode to play for a spoken request, or (None, reason)."""
    raw = _normalize(text)
    query = _strip_lead(raw)
    bookmark_series, bookmark_seq = bookmark
    counts = _series_counts(entries)
    series_names = sorted(counts)

    series = ""
    for name in series_names:
        normalized = _normalize(name)
        if normalized and normalized in query:
            series = name
            break

    # A title query wins outright; "西游记计捉黑熊怪" must not mean "continue
    # 西游记".  A bare series name ("西游记") must not match a title that merely
    # contains it ("西游记感言"), so exact series requests skip title matching.
    bare_series = bool(series) and query == _normalize(series)
    title_entry, title_score = None, 0.0
    if not bare_series:
        title_entry, title_score = _best_title(query, entries)
        if title_entry is not None and title_score >= STRONG_TITLE_SCORE:
            return title_entry

    restart = any(word in query for word in _RESTART_WORDS)
    forward = any(word in query for word in _CONTINUE_WORDS)
    backward = any(word in query for word in _PREVIOUS_WORDS)
    random_pick = any(word in query for word in _RANDOM_WORDS)

    part = _part_from_text(query) if series else 0
    episode = 0
    match = _EP_SUFFIX.search(query)
    if match:
        episode = _cn_to_int(match.group(1))
    elif series:
        match = re.search(r"(\d{1,3})", query)
        if match:
            episode = int(match.group(1))

    if series:
        if restart:
            return _pick(entries, series, 1) or (None, "empty")
        if part and episode:
            for entry in entries:
                if (
                    entry["series"] == series
                    and entry["part"] == part
                    and entry["episode"] == episode
                ):
                    return entry
        if part:
            for entry in entries:
                if entry["series"] == series and entry["part"] == part:
                    return entry
        if episode:
            picked = _pick(entries, series, episode)
            if picked is not None:
                return picked
        if bookmark_series == series and not restart:
            picked = _pick(entries, series, bookmark_seq + 1)
            if picked is not None:
                return picked
        return _pick(entries, series, 1) or (None, "empty")

    if title_entry is not None and title_score >= MIN_TITLE_SCORE:
        return title_entry

    if bookmark_series:
        step = -1 if backward else 1
        picked = _pick(entries, bookmark_series, bookmark_seq + step)
        if picked is not None:
            return picked
        if forward or backward or random_pick or not series:
            # End of the series: wrap to the first episode.
            return _pick(entries, bookmark_series, 1)

    # No series named and nothing to continue: start the biggest series.
    default_series = max(series_names, key=lambda name: counts[name])
    return _pick(entries, default_series, 1) or (None, "empty")


def _speak_and_play(conn, entry):
    """Queue the spoken intro plus the audio file.

    Same mechanics as the local music plugin: FILE frames must be MIDDLE or
    the FIRST branch of `tts_text_priority_thread` swallows them, and the
    intro text has to be stored so the device can show it as a subtitle.
    """
    verb = "听" if "声律" in entry["series"] or "古诗" in entry["series"] else "讲"
    text = f"好的，现在{verb}{entry['series']}第{entry['seq']}集，{entry['title']}"
    sid = conn.sentence_id
    conn.tts.store_tts_text(sid, text)
    if conn.intent_type == "intent_llm":
        conn.tts.tts_text_queue.put(
            TTSMessageDTO(sentence_id=sid, sentence_type=SentenceType.FIRST,
                          content_type=ContentType.ACTION)
        )
    conn.tts.tts_text_queue.put(
        TTSMessageDTO(sentence_id=sid, sentence_type=SentenceType.MIDDLE,
                      content_type=ContentType.TEXT, content_detail=text)
    )
    conn.tts.tts_text_queue.put(
        TTSMessageDTO(sentence_id=sid, sentence_type=SentenceType.MIDDLE,
                      content_type=ContentType.FILE, content_file=entry["path"])
    )
    if conn.intent_type == "intent_llm":
        conn.tts.tts_text_queue.put(
            TTSMessageDTO(sentence_id=sid, sentence_type=SentenceType.LAST,
                          content_type=ContentType.ACTION)
        )
    conn.logger.bind(tag=TAG).info(
        f"story: play {entry['series']} #{entry['seq']} {entry['title']} "
        f"({entry['path']}, sentence {sid})"
    )


PLAY_STORY_DESC = {
    "type": "function",
    "function": {
        "name": "play_story",
        "description": (
            "播放本机的中文故事（西游记、声律启蒙等）。"
            "用户说“讲个故事”“讲故事”“我要听西游记”“讲西游记第三十六集”"
            "“接着讲/继续讲”“上一个”时调用。"
            "story_name 填孩子说的原话（不要改写、不要自己编集数、不要加书名号）；"
            "孩子只说“讲个故事/随便讲一个”时填空字符串。"
            "如果返回“没有找到”，把可选的故事系列念给孩子听。"
        ),
        "parameters": {
            "type": "object",
            "properties": {
                "story_name": {
                    "type": "string",
                    "description": "孩子说的故事名或集数，未指定时为空字符串",
                }
            },
            "required": [],
        },
    },
}

STOP_STORY_DESC = {
    "type": "function",
    "function": {
        "name": "stop_story",
        "description": "停止正在播放的故事。用户说“别讲了”“不听了”“关掉故事”时调用。",
        "parameters": {"type": "object", "properties": {}, "required": []},
    },
}


@register_function("play_story", PLAY_STORY_DESC, ToolType.SYSTEM_CTL)
async def play_story(conn, story_name: str = ""):
    try:
        # os.walk over the drvfs share takes ~1 s for 240 files; keep it off the loop.
        entries = await asyncio.to_thread(_get_index, conn)
        if not entries:
            return ActionResponse(
                Action.RESPONSE, "故事目录是空的", "故事库里还没有故事，请先添加音频"
            )

        bookmark = _get_bookmark(conn)
        resolved = _resolve(entries, story_name, bookmark)
        if isinstance(resolved, tuple):
            counts = _series_counts(entries)
            names = "、".join(f"{name}（{count}集）" for name, count in counts.items())
            conn.logger.bind(tag=TAG).info(
                f"story: nothing to play for {story_name!r}"
            )
            return ActionResponse(
                Action.RESPONSE,
                f"没有找到《{story_name}》",
                f"现在还只有{names}，你想听哪一个？",
            )

        _set_bookmark(conn, resolved["series"], resolved["seq"])
        _speak_and_play(conn, resolved)
        return ActionResponse(
            Action.RECORD,
            f"{resolved['series']} 第{resolved['seq']}集 {resolved['title']}",
            None,
        )
    except Exception as error:  # noqa: BLE001 - never speak a traceback
        conn.logger.bind(tag=TAG).error(f"播放故事失败: {error}")
        conn.logger.bind(tag=TAG).error(traceback.format_exc())
        return ActionResponse(Action.RESPONSE, str(error), "讲故事时出错了")


@register_function("stop_story", STOP_STORY_DESC, ToolType.SYSTEM_CTL)
async def stop_story(conn):
    from core.handle.abortHandle import handleAbortMessage

    await handleAbortMessage(conn)
    return ActionResponse(Action.RESPONSE, "已停止播放", "好，不讲了")
