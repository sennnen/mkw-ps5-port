#!/usr/bin/env bash
# Fetch the PNG frames a run of the port saved on the console (MKW_SHOTS with MKW_SHOTS_DIR=/app0/game/shots,
# set in game/env.txt) into logs/PPSA99203/shots/ (game-derived pictures: logs/ is not committed).
#   tools/ps5/pull-shots.sh [--clear]   (--clear removes them from the console afterwards)
set -euo pipefail
. "$(dirname "$0")/env.sh"
URL="ftp://$PS5_HOST:$PS5_FTP_PORT/data/homebrew/PPSA99203/game/shots/"
OUT="$MKW_ROOT/logs/PPSA99203/shots"
mkdir -p "$OUT"
for f in $(curl -s --max-time 60 "$URL" | tr -d "\r" | awk "{print \$NF}" | grep "\.png$"); do
    curl -s --max-time 120 -o "$OUT/$f" "$URL$f"
    [ "${1:-}" = --clear ] && curl -s "$URL" -Q "DELE /data/homebrew/PPSA99203/game/shots/$f" -o /dev/null >/dev/null || true
done
ls -la "$OUT"
