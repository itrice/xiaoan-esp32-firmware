#!/usr/bin/env python3
"""Build a flat, playable music library from the Windows music folder.

The folder ``F:\\音乐`` (``/mnt/f/音乐`` in WSL) is not usable as-is by the
server's ``play_music`` plugin:

* most files sit in app caches (``Cache/``, ``QQ音乐/VipSongsDownload``) with
  encrypted or hashed names and no usable title;
* the plugin matches ``song_name`` against the **relative path**, so files in
  subfolders score far lower ("卓玛" vs "网易云音乐/乌兰托娅 - 卓玛" = 0.24,
  below the 0.4 threshold) and the wrong song (or a random one) is played;
* iTunes ``Voice Memos`` are personal recordings, not music;
* some names are GBK mojibake ("°®¾Í°®ÁË.mp3").

This script writes symlinks into ``deploy/local/xiaozhi-server/music`` — the
directory mounted as the container's ``./music`` — keeping only named,
decodable songs, de-duplicated by title (网易云音乐 > QQ音乐 > root), with
mojibake repaired. The originals are never modified; the Windows folder is
mounted read-only into the container so the symlinks resolve there too.

Usage (WSL, from the repo root)::

    python3 deploy/local/xiaozhi-server/tools/build_music_library.py
    python3 deploy/local/xiaozhi-server/tools/build_music_library.py --source /mnt/f/音乐

Re-run it after adding songs. Review ``music-library.json`` for what was kept
and why anything was skipped.
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys

AUDIO_EXTS = (".mp3", ".m4a", ".aac", ".flac", ".wav", ".ogg")
# Folders that only hold app caches, videos or personal recordings.
SKIP_DIRS = {
    "cache",
    "mv",
    "vipsongsdownload",
    "voice memos",
    "album artwork",
    "视频项目",
    "video",
    "recycler",  # $RECYCLE.BIN
}
# App source priority when the same title exists in several places.
SOURCE_PRIORITY = {"网易云音乐": 3, "QQ音乐": 2, "": 1}
# QQ/网易 cache and download names: 32-hex ids, URL-encoded ids, numeric ids.
HASHED_NAME = re.compile(
    r"^(?:[0-9a-f]{32}|\d+-\d+-[0-9a-f]{32}|.*%2f.*|[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12})",
    re.IGNORECASE,
)
# Encrypted containers that need a proprietary decoder.
ENCRYPTED_EXTS = (".uc", ".qmc3", ".qmc0", ".qmcflac", ".mgg", ".tkm", ".kgm")
CJK = re.compile(r"[\u4e00-\u9fff]")
USABLE_CHAR = re.compile(r"[0-9A-Za-z\u4e00-\u9fff]")


def repair_mojibake(stem):
    """Recover names that were GBK bytes decoded as latin-1 (e.g. °®¾Í°®ÁË)."""
    if CJK.search(stem):
        return stem
    try:
        fixed = stem.encode("latin-1").decode("gbk")
    except (UnicodeEncodeError, UnicodeDecodeError):
        return stem
    return fixed if CJK.search(fixed) else stem


def title_key(stem):
    """Normalized title for de-duplication, artist prefix removed."""
    stem = stem.rsplit(" - ", 1)[-1]
    return re.sub(r"[\s_()（）·,，。.!！?？'\"\-—]+", "", stem).lower()


def source_label(rel_dir):
    first = rel_dir.split(os.sep)[0]
    return first if first in SOURCE_PRIORITY else ""


def probe_duration(path):
    """Duration in seconds via ffprobe, 0 when the file cannot be decoded."""
    ffprobe = shutil.which("ffprobe")
    if not ffprobe:
        return 0.0
    try:
        out = subprocess.run(
            [ffprobe, "-v", "error", "-show_entries", "format=duration",
             "-of", "default=nw=1:nk=1", path],
            capture_output=True, text=True, timeout=20,
        )
        return float(out.stdout.strip() or 0)
    except (subprocess.SubprocessError, ValueError):
        return 0.0


def collect(source):
    """Return (entries, skipped) where entries are dicts with priority."""
    entries, skipped = [], []

    def add(path, rel_dir, name):
        stem, ext = os.path.splitext(name)
        lower = ext.lower()
        if lower in ENCRYPTED_EXTS:
            skipped.append({"path": path, "reason": "encrypted"})
            return
        if lower not in AUDIO_EXTS:
            return
        if HASHED_NAME.match(name):
            skipped.append({"path": path, "reason": "hashed-name"})
            return
        fixed = repair_mojibake(stem)
        if not USABLE_CHAR.search(fixed):
            skipped.append({"path": path, "reason": "unreadable-name"})
            return
        entries.append({
            "path": path,
            "dir": rel_dir,
            "stem": fixed,
            "ext": lower,
            "source": source_label(rel_dir),
            "priority": SOURCE_PRIORITY.get(source_label(rel_dir), 0),
        })

    for root, dirs, files in os.walk(source):
        rel = os.path.relpath(root, source)
        rel = "" if rel == "." else rel
        dirs[:] = [d for d in dirs if d.lower() not in SKIP_DIRS]
        if rel and rel.split(os.sep)[0].lower() in SKIP_DIRS:
            continue
        for name in sorted(files):
            add(os.path.join(root, name), rel, name)
    return entries, skipped


def choose(entries):
    """Keep one file per title, preferring 网易云音乐 then QQ音乐 then root."""
    by_key = {}
    for entry in sorted(entries, key=lambda e: (-e["priority"], len(e["path"]), e["path"])):
        key = title_key(entry["stem"])
        if key not in by_key:
            by_key[key] = entry
        else:
            entry["reason"] = f"duplicate of {by_key[key]['stem']}"
    return by_key


def build(source, library):
    entries, skipped = collect(source)
    chosen = choose(entries)

    os.makedirs(library, exist_ok=True)
    manifest = {"source": source, "library": library, "tracks": [], "skipped": skipped}
    for stale in os.listdir(library):
        path = os.path.join(library, stale)
        if os.path.islink(path) or stale.endswith(AUDIO_EXTS):
            os.remove(path)

    for entry in chosen.values():
        # Verify the file really decodes; an unreadable mp3 would make the
        # plugin fail silently mid-sentence.
        if probe_duration(entry["path"]) <= 0:
            skipped.append({"path": entry["path"], "reason": "undecodable"})
            continue
        name = entry["stem"].strip().replace("/", "_") + entry["ext"]
        link = os.path.join(library, name)
        target = os.path.abspath(entry["path"])
        if os.path.lexists(link):
            os.remove(link)
        os.symlink(target, link)
        manifest["tracks"].append(
            {"file": name, "title": entry["stem"], "artist": "",
             "source": entry["source"], "target": target}
        )

    manifest["skipped"] = skipped
    manifest_path = os.path.join(os.path.dirname(library.rstrip("/")), "music-library.json")
    with open(manifest_path, "w", encoding="utf-8") as handle:
        json.dump(manifest, handle, ensure_ascii=False, indent=2)

    by_reason = {}
    for item in skipped:
        by_reason[item["reason"].split(" ")[0]] = by_reason.get(item["reason"].split(" ")[0], 0) + 1
    print(f"library: {len(manifest['tracks'])} tracks -> {library}")
    print(f"manifest: {manifest_path}")
    if by_reason:
        print("skipped:", ", ".join(f"{k}={v}" for k, v in sorted(by_reason.items())))
    return len(manifest["tracks"])


def main():
    server_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    default_library = os.path.join(server_dir, "music")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", default="/mnt/f/音乐", help="Windows music folder (WSL path)")
    parser.add_argument("--library", default=default_library, help="Flat symlink library to rebuild")
    args = parser.parse_args()

    if not os.path.isdir(args.source):
        sys.exit(f"source not found: {args.source} (is the F: drive mounted?)")
    count = build(args.source, args.library)
    sys.exit(0 if count else "no playable tracks found")


if __name__ == "__main__":
    main()
