#!/usr/bin/env bash
# Send mkw-recomp's prepared shaders (the .spv and .res.json of $MKW_WORK_DIR/mkwr/spirv, from
# mkwr/tools/shaders/translate.py; game-derived, never in the repository) to the port's title folder on the console,
# /data/homebrew/PPSA99203/game/spirv, a few hundred files per FTP connection. Files already there with the same
# size are skipped, so a re-run after a new translation sends only what changed.
#   tools/ps5/upload-spirv.sh
set -euo pipefail
. "$(dirname "$0")/env.sh"
SRC="$MKW_WORK_DIR/mkwr/spirv"
URL="ftp://$PS5_HOST:$PS5_FTP_PORT/data/homebrew/PPSA99203/game/spirv/"
LIST=$(mktemp)
trap 'rm -f "$LIST" "$LIST".*' EXIT
curl -s --ftp-create-dirs -Q "-MKD /data/homebrew/PPSA99203/game/spirv" "ftp://$PS5_HOST:$PS5_FTP_PORT/" >/dev/null 2>&1 || true
# What is there now: name and size (LIST output: ... size month day time name)
curl -s --max-time 300 "$URL" | awk '{print $NF" "$5}' | sort > "$LIST.remote" || true
(cd "$SRC" && find . -maxdepth 1 \( -name "*.spv" -o -name "*.res.json" \) -exec stat -f "%N %z" {} + | sed 's|^\./||' | sort) > "$LIST.local"
comm -23 "$LIST.local" "$LIST.remote" | cut -d' ' -f1 > "$LIST"
n=$(wc -l < "$LIST" | tr -d ' ')
echo "$n of $(wc -l < "$LIST.local" | tr -d ' ') files to send"
cd "$SRC"
sent=0
while [ "$sent" -lt "$n" ]; do
    batch=$(sed -n "$((sent + 1)),$((sent + 300))p" "$LIST" | paste -sd, -)
    curl -s -S --max-time 900 -T "{$batch}" "$URL" || { echo "batch at $sent failed; retrying in 5 s"; sleep 5; continue; }
    sent=$((sent + 300))
    [ $((sent % 3000)) -eq 0 ] && echo "$(date +%T) $sent of $n"
done
echo "done: $n files"
