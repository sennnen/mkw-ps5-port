#!/usr/bin/env bash
# A video of a scripted run (MKW_VIDEO, D-078): listens on this Mac with nc, runs tools/ps5/harness.sh with the title
# streaming JPEG frames (and audio) to it, then makes logs/video/NAME.mp4 with tools/ps5/video_demux.py (ffmpeg).
#   tools/ps5/record-video.sh NAME SCRIPT SECONDS [KEY=VALUE ...]
#   e.g. tools/ps5/record-video.sh clip1 tools/ps5/race-vs.txt 240 MKW_VIDEO_FRAMES=ReadyRace+0-60
# Defaults (a KEY=VALUE argument replaces each): MKW_VIDEO=30:1280, MKW_VIDEO_AUDIO=1, MKW_VIDEO_Q=80, no range (the
# whole run). VIDEO_PORT (default 5600) is the Mac's listening port. Videos are game-derived: logs/ stays out of git.
set -euo pipefail
. "$(dirname "$0")/env.sh"
[ $# -ge 3 ] || { sed -n 2,7p "$0"; exit 2; }
name="$1" script="$2" secs="$3"
shift 3
port="${VIDEO_PORT:-5600}"
iface=$(route -n get "$PS5_HOST" 2>/dev/null | awk '/interface:/{print $2}')
ip=$(ipconfig getifaddr "$iface" 2>/dev/null || true)
[ -n "$ip" ] || { echo "no address of this Mac on the console's network (interface '$iface')" >&2; exit 1; }
dir="$MKW_ROOT/logs/video"
mkdir -p "$dir"
stream="$dir/$name.mkwv"
rm -f "$stream"
has() { for kv in "${extra[@]+"${extra[@]}"}"; do [ "${kv%%=*}" = "$1" ] && return 0; done; return 1; }
extra=("$@")
args=()
has MKW_VIDEO || args+=(MKW_VIDEO=30:1280)
has MKW_VIDEO_AUDIO || args+=(MKW_VIDEO_AUDIO=1)
has MKW_VIDEO_Q || args+=(MKW_VIDEO_Q=80)
args+=("MKW_VIDEO_OUT=tcp:$ip:$port" "$@")
nc -l "$port" > "$stream" &
ncpid=$!
trap 'kill $ncpid 2>/dev/null || true' EXIT
echo "listening on $ip:$port -> $stream"
"$MKW_ROOT/tools/ps5/harness.sh" "$name" "$script" "$secs" "${args[@]}"
grep -E "video: " "$MKW_ROOT/logs/mkwr-$name.txt" | tail -8 || true
for _ in 1 2 3 4 5 6 7 8 9 10; do kill -0 $ncpid 2>/dev/null || break; sleep 1; done
kill $ncpid 2>/dev/null || true
ls -l "$stream"
python3 "$MKW_ROOT/tools/ps5/video_demux.py" "$stream" "$dir/$name.mp4"
