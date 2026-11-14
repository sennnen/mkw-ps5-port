#!/usr/bin/env bash
# Short console A/B of settings: alternating race runs (A, B, A, B, ...) with fresh run names, each summarised by
# tools/ps5/race_stats.py. Runs are short by default (150 s: the menus, the intro and the first lap): more questions
# answered per hour beats long laps; give a longer time only when the question needs late laps.
#   tools/ps5/ab.sh [-n PAIRS] [-t SECONDS] [-r RACE_SCRIPT] PREFIX "A_SETTINGS" "B_SETTINGS" [COMMON_SETTINGS...]
# A_SETTINGS / B_SETTINGS: space-separated KEY=VALUE (an empty string for "as built"). COMMON_SETTINGS go to both; the
# usual play settings (MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1) and the perf trace are always added. Run names are
# PREFIX + a1/b1/a2/b2 + a time stamp (the harness refuses a name whose profile exists). The console gets the play
# settings back at the end (tools/ps5/env-play.txt).
#   tools/ps5/ab.sh cs "MKW_TEX_COMMIT_SEND=0" "MKW_TEX_COMMIT_SEND=1"
set -euo pipefail
. "$(dirname "$0")/env.sh"
pairs=2 secs=150 race="$MKW_ROOT/tools/ps5/race-vs-fresh.txt"
while getopts "n:t:r:h" o; do
    case $o in
    n) pairs=$OPTARG ;;
    t) secs=$OPTARG ;;
    r) race=$OPTARG ;;
    *) sed -n '2,12p' "$0"; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -ge 3 ] || { sed -n '2,12p' "$0"; exit 2; }
prefix=$1 a=$2 b=$3
shift 3
common=(MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1 MKW_TRACE=perf MKW_PERF_SLOW_MS=25 "$@")
stamp=$(date +%H%M)
cd "$MKW_ROOT"
logs=()
for i in $(seq 1 "$pairs"); do
    for side in a b; do
        name="$prefix$side$i-$stamp"
        set=$([ $side = a ] && echo "$a" || echo "$b")
        read -r -a extra <<< "$set"
        echo "== $name: ${set:-as built}"
        if ! timeout $((secs + 120)) tools/ps5/harness.sh "$name" "$race" "$secs" "${common[@]}" ${extra[@]+"${extra[@]}"} \
            > "logs/$name-summary.txt" 2>&1; then
            echo "   harness failed: $(tail -1 "logs/$name-summary.txt")"
            continue
        fi
        python3 tools/ps5/race_stats.py "logs/mkwr-$name.txt" | sed 's/^/   /'
        logs+=("logs/mkwr-$name.txt")
    done
done
curl -s -T tools/ps5/env-play.txt "ftp://$PS5_HOST:$PS5_FTP_PORT/data/homebrew/PPSA99203/game/env.txt" || true
echo "== logs: ${logs[*]}"
