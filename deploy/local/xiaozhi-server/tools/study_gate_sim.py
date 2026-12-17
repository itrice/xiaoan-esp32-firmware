"""把 study_mode.py 的闸门接到假的 conn/后端上跑一遍，验证状态机。

不依赖 xiaozhi-server 运行时：TTS 队列用列表代替，设备 MCP 工具用桩，
后端 HTTP 用本地起的学习后端（默认 PRD 192.168.1.66:3000）。

    python3 tools/study_gate_sim.py
"""

import asyncio
import os
import sys
import types

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


class FakeQueue:
    def __init__(self):
        self.items = []

    def put(self, item):
        self.items.append(item)


class FakeTTS:
    def __init__(self):
        self.tts_text_queue = FakeQueue()
        self.tts_audio_first_sentence = True


class FakeLogger:
    def bind(self, **kwargs):
        return self

    def info(self, msg):
        pass

    def warning(self, msg):
        print("WARN", msg)


class FakeConn:
    def __init__(self):
        self.tts = FakeTTS()
        self.logger = FakeLogger()
        self.sentence_id = None
        self.client_abort = False
        self.client_is_speaking = False


def install_stubs():
    """Provide the minimal modules study_mode imports from xiaozhi-server."""
    core = types.ModuleType("core")
    handle = types.ModuleType("core.handle")
    send_audio = types.ModuleType("core.handle.sendAudioHandle")

    async def send_tts_message(conn, state, text=None):
        conn.last_tts_state = state

    send_audio.send_tts_message = send_tts_message

    tts_pkg = types.ModuleType("core.providers")
    tts_dto = types.ModuleType("core.providers.tts")
    dto = types.ModuleType("core.providers.tts.dto")
    dto_mod = types.ModuleType("core.providers.tts.dto.dto")

    class SentenceType:
        FIRST = "FIRST"
        MIDDLE = "MIDDLE"
        LAST = "LAST"

    class ContentType:
        TEXT = "TEXT"
        FILE = "FILE"
        ACTION = "ACTION"

    class TTSMessageDTO:
        def __init__(self, sentence_id, sentence_type, content_type,
                     content_detail=None, content_file=None):
            self.sentence_id = sentence_id
            self.sentence_type = sentence_type
            self.content_type = content_type
            self.content_detail = content_detail
            self.content_file = content_file

    dto_mod.SentenceType = SentenceType
    dto_mod.ContentType = ContentType
    dto_mod.TTSMessageDTO = TTSMessageDTO

    sys.modules.update({
        "core": core,
        "core.handle": handle,
        "core.handle.sendAudioHandle": send_audio,
        "core.providers": tts_pkg,
        "core.providers.tts": tts_dto,
        "core.providers.tts.dto": dto,
        "core.providers.tts.dto.dto": dto_mod,
    })


async def main():
    install_stubs()
    import study_mode

    calls = []

    async def fake_call_device_tool(conn, name, args=None):
        calls.append((name, args))
        return "ok"

    study_mode._call_device_tool = fake_call_device_tool
    # _fire_device_tool 用 create_task 调 _call_device_tool；等它跑一轮再断言。
    await asyncio.sleep(0)

    conn = FakeConn()
    # 1. 入口不明确：问科目
    assert await study_mode.handle_study_command(conn, "开始学习")
    assert conn.study_state == "menu", conn.study_state
    print("menu ok")

    # 2. 菜单里说不支持的科目：继续问，不进 LLM
    assert await study_mode.handle_study_command(conn, "体育")
    assert conn.study_state == "menu"
    print("unsupported subject ok")

    # 3. 菜单里给出科目：进入听写
    assert await study_mode.handle_study_command(conn, "英语")
    assert conn.study_state == "dictation", conn.study_state
    assert conn.study_items, "dictation queue should not be empty"
    await asyncio.sleep(0.05)
    assert any(name == "self.study.set_mode" for name, _ in calls)
    print("dictation start ok, items:", len(conn.study_items))
    await asyncio.sleep(0.3)

    # 4. 非命令输入被拦截
    assert await study_mode.handle_study_command(conn, "今天天气怎么样")
    assert conn.study_state == "dictation"
    print("off-topic ignored ok")

    # 5. 下一个
    first_index = conn.study_index
    assert await study_mode.handle_study_command(conn, "下一个")
    assert conn.study_index == first_index + 1
    await asyncio.sleep(0.3)
    print("next ok")

    # 6. 结束
    calls.clear()
    assert await study_mode.handle_study_command(conn, "听写结束")
    assert conn.study_state == "chat"
    spoken = [
        item.content_detail
        for item in conn.tts.tts_text_queue.items
        if getattr(item, "content_detail", None)
    ]
    assert spoken[-1] in study_mode.EARLY_END_PHRASES, spoken[-1]
    await asyncio.sleep(0.05)
    assert (
        "self.study.show_page",
        {"url": "/api/eink/dashboard"},
    ) in calls
    print("early finish ok")

    # 6b. 到最后一题再结束才算完成，并使用随机完成语
    assert await study_mode.handle_study_command(conn, "开始英语听写")
    conn.study_index = len(conn.study_items) - 1
    assert await study_mode.handle_study_command(conn, "听写结束")
    spoken = [
        item.content_detail
        for item in conn.tts.tts_text_queue.items
        if getattr(item, "content_detail", None)
    ]
    assert spoken[-1] in study_mode.COMPLETION_PHRASES, spoken[-1]
    print("completed dictation ok")

    # 7. 聊天里普通话语不被消费
    assert not await study_mode.handle_study_command(conn, "你好呀")
    print("chat passthrough ok")

    # 8. 首页是全局命令，会退出当前会话并推送 dashboard
    assert await study_mode.handle_study_command(conn, "开始数学作业")
    assert conn.study_state == "math", conn.study_state
    calls.clear()
    assert await study_mode.handle_study_command(conn, "显示主页")
    assert conn.study_state == "chat"
    await asyncio.sleep(0.05)
    assert (
        "self.study.show_page",
        {"url": "/api/eink/dashboard"},
    ) in calls
    print("home command ok")

    # 9. 数学入口
    assert await study_mode.handle_study_command(conn, "开始数学作业")
    assert conn.study_state == "math", conn.study_state
    print("math start ok, items:", len(conn.study_items))
    if len(conn.study_items) > 1:
        assert await study_mode.handle_study_command(conn, "下一题")
        assert conn.study_index == 1
    assert await study_mode.handle_study_command(conn, "看答案")
    assert conn.study_showing_answer is True
    assert await study_mode.handle_study_command(conn, "完成作业")
    assert conn.study_state == "chat"
    spoken = [
        item.content_detail
        for item in conn.tts.tts_text_queue.items
        if getattr(item, "content_detail", None)
    ]
    assert spoken[-1] in study_mode.EARLY_END_PHRASES, spoken[-1]
    print("math flow ok")

    # 10. 数学最后一题完成
    assert await study_mode.handle_study_command(conn, "开始数学作业")
    conn.study_index = len(conn.study_items) - 1
    assert await study_mode.handle_study_command(conn, "完成作业")
    spoken = [
        item.content_detail
        for item in conn.tts.tts_text_queue.items
        if getattr(item, "content_detail", None)
    ]
    assert spoken[-1] in study_mode.COMPLETION_PHRASES, spoken[-1]
    print("completed math ok")

    # 11. Pomodoro/music commands are deterministic and silent (no TTS).
    calls.clear()
    tts_count = len(conn.tts.tts_text_queue.items)
    assert await study_mode.handle_study_command(conn, "开始35分钟番茄钟")
    await asyncio.sleep(0.05)
    first_track = study_mode.POMODORO_TRACKS[0]
    assert (
        "self.pomodoro.start",
        {
            "minutes": 35,
            "music_url": first_track["url"],
            "music_title": first_track["title"],
        },
    ) in calls, calls
    assert len(conn.tts.tts_text_queue.items) == tts_count

    calls.clear()
    assert await study_mode.handle_study_command(conn, "换一首")
    await asyncio.sleep(0.05)
    second_track = study_mode.POMODORO_TRACKS[1]
    assert (
        "self.music.next",
        {"url": second_track["url"], "title": second_track["title"]},
    ) in calls, calls

    for text, tool in (
        ("暂停音乐", "self.music.pause"),
        ("继续播放", "self.music.resume"),
        ("停止播放", "self.music.stop"),
        ("停止番茄钟", "self.pomodoro.stop"),
    ):
        calls.clear()
        assert await study_mode.handle_study_command(conn, text)
        await asyncio.sleep(0.05)
        assert (tool, {}) in calls, (text, calls)
    assert len(conn.tts.tts_text_queue.items) == tts_count
    print("pomodoro music commands ok")

    # 12. "小布，安静" is silent, resets any study session, and calls the
    # device-side sleep MCP tool.
    assert await study_mode.handle_study_command(conn, "开始英语听写")
    calls.clear()
    tts_count = len(conn.tts.tts_text_queue.items)
    assert await study_mode.handle_study_command(conn, "小布，安静")
    assert conn.study_state == "chat"
    assert len(conn.tts.tts_text_queue.items) == tts_count
    await asyncio.sleep(0.05)
    assert ("self.device.enter_sleep", {}) in calls, calls
    print("sleep command ok")

    await study_mode._end_session(conn)
    study_mode._cancel_tasks(conn)


if __name__ == "__main__":
    asyncio.run(main())
    print("ALL OK")
