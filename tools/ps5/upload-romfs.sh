#!/usr/bin/env bash
# Send the game's RomFS to the console as one image (/data/mkw/base/romfs.img), built on the fly
# from the extracted dump (no local copy), in appended chunks: after each chunk the size on the
# console is read back, so an interrupted transfer resumes where it stopped. Re-run to continue.
#   tools/ps5/upload-romfs.sh [chunk bytes]
set -euo pipefail
. "$(dirname "$0")/env.sh"
TOOL="$MKW_ROOT/build/tools/romfstest"
SRC="$MKW_DUMP_DIR/base/romfs"
URL="ftp://$PS5_HOST:$PS5_FTP_PORT/data/mkw/base/romfs.img"
chunk=${1:-1073741824}
total=$("$TOOL" --size "$SRC" 2>/dev/null)
remote_size() { curl -s --max-time 30 -I "$URL" | awk '/Content-Length/ {print $2}' | tr -d '\r'; }
while :; do
    have=$(remote_size); have=${have:-0}
    [ "$have" -ge "$total" ] && { echo "complete: $have of $total bytes"; break; }
    n=$(( total - have < chunk ? total - have : chunk ))
    echo "$(date +%T) sending $n bytes at $have of $total"
    "$TOOL" --image "$SRC" "$have" "$n" 2>/dev/null | curl -s --ftp-create-dirs --append -T - "$URL" || { echo "chunk failed; retrying in 10 s"; sleep 10; }
done
