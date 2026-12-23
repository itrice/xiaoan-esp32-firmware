#!/usr/bin/env bash
# Watch the study logs from this machine (WSL), without leaving the terminal.
#
# Mirrors what the shared folder shows (\\192.168.1.66\Extend\WorkingExtend\esp32-logs):
#   - any serial or Agent-side capture dropped into the shared folder
#
#   ./scripts/study_logs.sh             # follow the newest log, filter to useful lines
#   ./scripts/study_logs.sh -a          # no filter, everything
#   ./scripts/study_logs.sh -f serial   # only files whose name contains "serial"
#
# Ctrl+C stops the follow; nothing is deleted.

set -euo pipefail

LOG_DIR="${STUDY_LOG_DIR:-/mnt/extend/WorkingExtend/esp32-logs}"
PATTERN=""
ALL=0

while getopts "af:" opt; do
    case "$opt" in
        a) ALL=1 ;;
        f) PATTERN="$OPTARG" ;;
        *) echo "usage: $0 [-a] [-f substring]" >&2; exit 2 ;;
    esac
done

if [ ! -d "$LOG_DIR" ]; then
    echo "log dir not found: $LOG_DIR" >&2
    exit 1
fi

pick_file() {
    if [ -n "$PATTERN" ]; then
        find "$LOG_DIR" -maxdepth 1 -type f -name "*${PATTERN}*" -printf '%T@ %p\n' \
            | sort -nr | head -1 | cut -d' ' -f2-
    else
        find "$LOG_DIR" -maxdepth 1 -type f -printf '%T@ %p\n' \
            | sort -nr | head -1 | cut -d' ' -f2-
    fi
}

FILE="$(pick_file)"
if [ -z "$FILE" ]; then
    echo "no log files in $LOG_DIR" >&2
    exit 1
fi

echo "== following $FILE (Ctrl+C to stop) =="
if [ "$ALL" -eq 1 ]; then
    exec tail -n 200 -F "$FILE"
fi

# Keep the lines that explain behaviour: device/protocol decisions, tool calls,
# errors and connections. Plain chatter stays out of the way.
exec tail -n 200 -F "$FILE" | grep --line-buffered -E \
    'study|学习|MCP|mcp|工具调用|listen消息|hello|连接|断开|ERROR|WARNING|Traceback|ota|OTA'
