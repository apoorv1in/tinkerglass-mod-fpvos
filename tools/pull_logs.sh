#!/bin/sh
# Copy the mod's logs off the goggles (ADB, read-only on their side), with IDs removed.
#   tools/pull_logs.sh [directory]    default: ../logs, outside the repository
set -eu
out=${1:-"$(dirname "$0")/../../logs"}/$(date +%Y%m%d-%H%M%S)
mkdir -p "$out"
adb=${ADB:-adb}
redact() { sed -E 's/[0-9A-Z]{14,}/<id>/g; s/(ground|peer=?|air unit|air) ?[0-9a-fA-F]{8}/\1 <redacted>/g'; }
export MSYS_NO_PATHCONV=1
# an old adb (1.0.32) lists no device and says nothing about it: point ADB at a newer one then
"$adb" -d get-state >/dev/null 2>&1 || { echo "no goggles seen by $adb (see docs/n3-debug.md)" >&2; rmdir "$out"; exit 1; }
for f in fpvos.log fpvos.log.1 fpvos.log.prev fpvos.log.prev.1 fpvos.log.strips; do
    "$adb" -d shell "cat /data/tinkerglass/run/fpvos/$f 2>/dev/null" | redact > "$out/$f"
    [ -s "$out/$f" ] || rm -f "$out/$f"
done
# the preload's lines (recording, guard, install): the goggles have no logcat, tinkerglass keeps its own
"$adb" -d shell "cat /data/tinkerglass/log/tinkerglass.log.1 /data/tinkerglass/log/tinkerglass.log 2>/dev/null" |
    grep -ai fpvos | redact > "$out/tinkerglass.log" || true
[ -s "$out/tinkerglass.log" ] || rm -f "$out/tinkerglass.log"
ls -l "$out"
