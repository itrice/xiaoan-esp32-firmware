"""Voice-controlled music for the study device (replaces the stock play_music).

The stock plugin in ``plugins_func/functions/play_music.py`` matches the spoken
name against the **relative path** inside ``music_dir``. With a library whose
files live in subfolders ("网易云音乐/乌兰托娅 - 卓玛.mp3") a plain "卓玛" scores
0.24 against the 0.4 threshold, so the device either plays a random song or
speaks the wrong title. It also announces the path verbatim.

This module registers the same tool name so it wins over the stock one (module
import order is alphabetical and ``register_function`` overwrites by name),
but matches on the parsed **title**, preferring:

    1. exact title (punctuation/case-insensitive)
    2. user text contains the title, or the title contains the text
    3. artist match ("乌兰托娅" -> a song by that artist)
    4. difflib ratio on title, then on the full "artist - title"

It also returns a speakable, folder-free title and adds ``stop_music``.

Configured from ``plugins.play_music`` in ``data/.config.yaml``::

    plugins:
      play_music:
        music_dir: "./music"
        english_dir: "/mnt/english"   # optional second library (RAZ etc.)
        music_ext: [".mp3", ".m4a", ".aac", ".flac", ".wav", ".ogg"]
        refresh_time: 300

Files may be symlinks (the flat library built by ``tools/build_music_library.py``
points into the Windows drive); the target must be mounted in the container.
"""

import asyncio
import difflib
import os
import random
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
# Below this score a match is treated as "not found" rather than playing a
# wrong song; 0.55 keeps "月亮" from matching an unrelated title.
MIN_SCORE = 0.55
MAX_SAMPLES = 5

_INDEX_LOCK = threading.Lock()
_INDEX = {"stamp": 0.0, "dirs": (), "entries": []}

_PUNCT = re.compile(r"[\s_()（）·,，。.!！?？'\"\-—]+")
# RAZ/绘本 style prefixes: F01-, E26-, h_ ...
_SERIES_PREFIX = re.compile(r"^(?:[a-z]{1,3}\d{2,3}[_-]|[a-z]{1,2}_|\d+\s+)", re.IGNORECASE)
_COPY_SUFFIX = re.compile(r"\s*(?:\(\d+\)|_decrypted| - 副本)\s*$", re.IGNORECASE)


def _normalize(text):
    return _PUNCT.sub("", (text or "").lower())


def _split_artist(stem):
    """'乌兰托娅 - 卓玛' -> ('乌兰托娅', '卓玛'); '童话镇' -> ('', '童话镇')."""
    if " - " in stem:
        artist, title = stem.rsplit(" - ", 1)
        return artist.strip(), title.strip()
    return "", stem.strip()


def _clean_title(name):
    """Human/speakable title from a file name (extension kept out)."""
    stem = os.path.splitext(name)[0]
    stem = _COPY_SUFFIX.sub("", stem)
    _, title = _split_artist(stem)
    title = _SERIES_PREFIX.sub("", title).strip()
    return title or stem.strip()


def _score(query, title, artist, full):
    """0..1 confidence that `query` names this track."""
    q = _normalize(query)
    if not q:
        return 0.0
    n_title = _normalize(title)
    n_full = _normalize(full)
    n_artist = _normalize(artist)
    if q == n_title or q == n_full:
        return 1.0
    if q in n_title or n_title in q:
        short, long = sorted((len(q), len(n_title)))
        return 0.90 + 0.09 * short / long
    if n_artist and (q in n_artist or n_artist in q):
        return 0.80
    return difflib.SequenceMatcher(None, q, n_full).ratio()


def _scan(dirs, exts):
    entries = []
    for base in dirs:
        if not base or not os.path.isdir(base):
            continue
        for root, _dirs, files in os.walk(base):
            for name in files:
                if not name.lower().endswith(exts):
                    continue
                path = os.path.join(root, name)
                # Skip the "duplicate copy" files that downloaders leave behind.
                if _COPY_SUFFIX.search(os.path.splitext(name)[0]):
                    continue
                artist, _ = _split_artist(os.path.splitext(name)[0])
                title = _clean_title(name)
                entries.append(
                    {
                        "path": path,
                        "title": title,
                        "artist": artist,
                        "full": os.path.splitext(name)[0],
                    }
                )
    return entries


def _get_index(conn):
    """Index both libraries, refreshed at most every `refresh_time` seconds."""
    config = conn.config.get("plugins", {}).get("play_music", {}) or {}
    music_dir = os.path.abspath(config.get("music_dir", "./music"))
    english_dir = config.get("english_dir") or ""
    if english_dir:
        english_dir = os.path.abspath(english_dir)
    dirs = (music_dir, english_dir)
    exts = tuple(e.lower() for e in config.get("music_ext", DEFAULT_EXTS))
    refresh = float(config.get("refresh_time", 300))

    with _INDEX_LOCK:
        stale = (
            _INDEX["dirs"] != dirs
            or not _INDEX["entries"]
            or time.time() - _INDEX["stamp"] > refresh
        )
        if stale:
            started = time.time()
            _INDEX["entries"] = _scan([d for d in dirs if d], exts)
            _INDEX["dirs"] = dirs
            _INDEX["stamp"] = time.time()
            logger.bind(tag=TAG).info(
                f"music index: {len(_INDEX['entries'])} files in "
                f"{round(time.time() - started, 2)}s ({music_dir}"
                + (f", {english_dir}" if english_dir else "")
                + ")"
            )
        return list(_INDEX["entries"])


def _best_match(query, entries):
    best, best_score = None, 0.0
    for entry in entries:
        score = _score(query, entry["title"], entry["artist"], entry["full"])
        if score > best_score:
            best, best_score = entry, score
    return best, best_score


def initialize_music_handler(conn):
    """Compatibility shim for intent_llm.

    ``core/providers/intent/intent_llm/intent_llm.py`` imports this at module
    level and uses ``music_file_names`` to tell the model which songs exist.
    Keep the same return shape (music_dir/music_files/music_file_names/...).
    """
    entries = _get_index(conn)
    config = conn.config.get("plugins", {}).get("play_music", {}) or {}
    return {
        "music_config": config,
        "music_dir": os.path.abspath(config.get("music_dir", "./music")),
        "music_ext": tuple(e.lower() for e in config.get("music_ext", DEFAULT_EXTS)),
        "refresh_time": float(config.get("refresh_time", 300)),
        "music_files": [os.path.relpath(e["path"], os.path.abspath(config.get("music_dir", "./music")))
                        for e in entries],
        "music_file_names": [e["title"] for e in entries],
        "scan_time": _INDEX["stamp"],
    }


def _speak_and_play(conn, entry, intro=None):
    """Queue one spoken intro plus the audio file.

    The stock plugin only sends FIRST/LAST under `intent_llm`; under
    `function_call` the surrounding `conn.chat()` already sent FIRST and will
    send LAST, and FILE frames must be MIDDLE or the FIRST branch of
    `tts_text_priority_thread` swallows them.
    """
    text = intro or f"正在播放《{entry['title']}》"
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
        f"music: play {entry['path']} (sentence {sid})"
    )


PLAY_MUSIC_DESC = {
    "type": "function",
    "function": {
        "name": "play_music",
        "description": (
            "播放音乐或英语绘本音频。用户说“播放某某”“来一首某某”“听某某”时调用。"
            "song_name 填用户说的歌名或书名原文（不要加书名号，不要自己翻译或改写）；"
            "用户只说“播放音乐/随便放一首”时填 random。"
            "如果返回“没有找到”，把备选曲目念给孩子听，让他挑一个。"
        ),
        "parameters": {
            "type": "object",
            "properties": {
                "song_name": {
                    "type": "string",
                    "description": "歌名/书名，未指定时为 random",
                }
            },
            "required": ["song_name"],
        },
    },
}

STOP_MUSIC_DESC = {
    "type": "function",
    "function": {
        "name": "stop_music",
        "description": "停止正在播放的音乐或绘本音频。用户说“别放了”“停止播放”“关掉音乐”时调用。",
        "parameters": {"type": "object", "properties": {}, "required": []},
    },
}


@register_function("play_music", PLAY_MUSIC_DESC, ToolType.SYSTEM_CTL)
async def play_music(conn, song_name: str = "random"):
    try:
        # os.walk over drvfs takes ~1.5 s for 400 files; keep it off the loop.
        entries = await asyncio.to_thread(_get_index, conn)
        if not entries:
            return ActionResponse(
                Action.RESPONSE, "音乐目录是空的", "音乐库里还没有歌，请先添加音乐文件"
            )

        query = (song_name or "").strip()
        if not query or query.lower() in ("random", "随便", "随机", "any"):
            entry = random.choice(entries)
            _speak_and_play(conn, entry, f"随机播放一首，《{entry['title']}》")
            return ActionResponse(Action.RECORD, "开始播放", None)

        entry, score = _best_match(query, entries)
        if entry is None or score < MIN_SCORE:
            samples = random.sample(entries, min(MAX_SAMPLES, len(entries)))
            names = "、".join(item["title"] for item in samples)
            conn.logger.bind(tag=TAG).info(
                f"music: no match for {query!r} (best {score:.2f})"
            )
            return ActionResponse(
                Action.RESPONSE,
                f"没有找到《{query}》",
                f"没有找到《{query}》，要不要听{names}？",
            )

        _speak_and_play(conn, entry)
        return ActionResponse(Action.RECORD, "开始播放", None)
    except Exception as error:  # noqa: BLE001 - never speak a traceback
        conn.logger.bind(tag=TAG).error(f"播放音乐失败: {error}")
        conn.logger.bind(tag=TAG).error(traceback.format_exc())
        return ActionResponse(Action.RESPONSE, str(error), "播放音乐时出错了")


@register_function("stop_music", STOP_MUSIC_DESC, ToolType.SYSTEM_CTL)
async def stop_music(conn):
    from core.handle.abortHandle import handleAbortMessage

    await handleAbortMessage(conn)
    return ActionResponse(Action.RESPONSE, "已停止播放", "好，不放了")
