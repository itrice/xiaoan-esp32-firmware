"""离线检查 play_story_local.py 的分集解析与续播逻辑。

不依赖 xiaozhi-server：把上游的 config/tts/register 模块用桩替换掉，
然后拿真实的共享盘故事目录跑扫描与选集。

    python3 deploy/local/xiaozhi-server/tools/story_lib_sim.py
    python3 deploy/local/xiaozhi-server/tools/story_lib_sim.py --dir /mnt/story
"""

import argparse
import os
import sys
import types

SERVER_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, SERVER_DIR)


def install_stubs():
    """Provide the minimal modules play_story_local imports."""
    logger_mod = types.ModuleType("config.logger")

    class _Logger:
        def bind(self, **kwargs):
            return self

        def info(self, msg):
            print("[story]", msg)

        def warning(self, msg):
            print("[warn]", msg)

        def error(self, msg):
            print("[error]", msg)

    logger_mod.setup_logging = lambda: _Logger()
    config = types.ModuleType("config")
    config.logger = logger_mod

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

    register_mod = types.ModuleType("plugins_func.register")

    class Action:
        ERROR = "ERROR"
        NOTFOUND = "NOTFOUND"
        NONE = "NONE"
        RESPONSE = "RESPONSE"
        REQLLM = "REQLLM"
        RECORD = "RECORD"

    class ActionResponse:
        def __init__(self, action, result=None, response=None):
            self.action = action
            self.result = result
            self.response = response

    class ToolType:
        SYSTEM_CTL = "SYSTEM_CTL"

    def register_function(*_args, **_kwargs):
        return lambda func: func

    register_mod.Action = Action
    register_mod.ActionResponse = ActionResponse
    register_mod.ToolType = ToolType
    register_mod.register_function = register_function

    modules = {
        "config": config,
        "config.logger": logger_mod,
        "core": types.ModuleType("core"),
        "core.providers": types.ModuleType("core.providers"),
        "core.providers.tts": types.ModuleType("core.providers.tts"),
        "core.providers.tts.dto": types.ModuleType("core.providers.tts.dto"),
        "core.providers.tts.dto.dto": dto_mod,
        "plugins_func": types.ModuleType("plugins_func"),
        "plugins_func.register": register_mod,
    }
    sys.modules.update(modules)


class FakeConn:
    def __init__(self):
        self.config = {"plugins": {"play_story": {}}}
        self.device_id = "sim-device"
        self.logger = types.SimpleNamespace(
            bind=lambda **kwargs: self.logger,
            info=lambda msg: None,
            warning=lambda msg: None,
            error=lambda msg: None,
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--dir",
        default="/mnt/extend/安子牛/安子牛学习资料/中文故事",
        help="story library root (WSL path of the mounted share)",
    )
    parser.add_argument(
        "--progress",
        default="/tmp/story-progress-sim.json",
        help="bookmark file used during the run",
    )
    args = parser.parse_args()

    if not os.path.isdir(args.dir):
        sys.exit(f"story dir not found: {args.dir}")

    install_stubs()
    import play_story_local as story

    story.PROGRESS_PATH = args.progress
    if os.path.exists(args.progress):
        os.remove(args.progress)

    conn = FakeConn()
    conn.config["plugins"]["play_story"] = {"story_dir": args.dir}

    entries = story._get_index(conn)
    print(f"indexed {len(entries)} episodes")
    per_series = {}
    for entry in entries:
        per_series.setdefault(entry["series"], []).append(entry)
    for series, items in per_series.items():
        first, last = items[0], items[-1]
        print(
            f"  {series}: {len(items)} episodes, "
            f"#{first['seq']} {first['title']} ... #{last['seq']} {last['title']}"
        )

    # Ordering must be strictly increasing per series.
    for series, items in per_series.items():
        seqs = [item["seq"] for item in items]
        assert seqs == list(range(1, len(seqs) + 1)), f"{series} seq broken"
    print("ordering ok")

    # No duplicate titles within one series (copies were filtered out).
    for series, items in per_series.items():
        titles = [item["title"] for item in items]
        assert len(titles) == len(set(titles)), f"{series} has duplicate titles"
    print("no duplicate titles ok")

    def pick(text, bookmark=("", 0)):
        return story._resolve(entries, text, bookmark)

    # A bare series name starts at episode 1.
    entry = pick("讲西游记")
    assert entry["series"] == "西游记" and entry["seq"] == 1, entry
    print("series start ok:", entry["title"])

    # "接着讲" continues the bookmark.
    entry = pick("接着讲", ("西游记", 3))
    assert entry["series"] == "西游记" and entry["seq"] == 4, entry
    print("continue ok:", entry["title"])

    # "上一个" goes back.
    entry = pick("上一个", ("西游记", 3))
    assert entry["seq"] == 2, entry
    print("previous ok:", entry["title"])

    # Explicit episode number.
    entry = pick("讲西游记第36集")
    assert entry["seq"] == 36, entry
    print("explicit episode ok:", entry["title"])

    # A title beats "continue this series".
    entry = pick("三打白骨精", ("西游记", 60))
    assert "白骨精" in entry["title"], entry
    print("title query ok:", entry["title"])

    # 声律启蒙 uses 集 from the file name.
    entry = pick("听声律启蒙")
    assert entry["series"] == "声律启蒙" and entry["seq"] == 1, entry
    print("second series ok:", entry["title"])

    # Unknown series falls back to the bookmark / biggest series.
    entry = pick("讲三国演义", ("西游记", 10))
    assert entry["series"] == "西游记", entry
    print("fallback ok:", entry["series"], entry["seq"])

    # Empty library path returns nothing instead of raising.
    conn.config["plugins"]["play_story"] = {"story_dir": "/nonexistent"}
    story._INDEX.update(stamp=0.0, entries=[], dir="")
    assert story._get_index(conn) == []
    print("missing dir ok")

    print("ALL OK")


if __name__ == "__main__":
    main()
