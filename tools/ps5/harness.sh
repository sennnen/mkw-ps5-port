#!/usr/bin/env bash
# One scripted run of the port on the console from a fresh profile (D-061): a new profile directory and a new
# screenshot directory each time (FTP cannot overwrite or delete what the title wrote), the given input script and
# extra settings, then a summary: phases reached, crashes, speed, memory. The game saves its menu cursors, so a fresh
# profile is what makes a blind input script repeatable. Logs: logs/mkwr-<name>.txt; frames: logs/PPSA99203/<name>/.
#   tools/ps5/harness.sh NAME SCRIPT SECONDS [KEY=VALUE ...]
#   e.g. tools/ps5/harness.sh gp1 tools/ps5/race-gp.txt 900 MKW_SHOTS=1800-90000:1800
set -euo pipefail
. "$(dirname "$0")/env.sh"
name="$1" script="$2" secs="$3"
shift 3
ftp="ftp://$PS5_HOST:$PS5_FTP_PORT"
# The console's control service (run-title.py's) can drop during long sweeps: bring the services back first.
nc -z -G 3 "$PS5_HOST" 9111 2>/dev/null || "$MKW_ROOT/tools/ps5/up.sh" > /dev/null 2>&1 || true
game=/data/homebrew/PPSA99203/game
tmp=$(mktemp -d)
# With MKW_KSTUFF_PAUSE=1 run-title.py pauses kstuff while the title runs and resumes it on its way out; the trap asks
# again whatever happened to run-title.py (kstuffctl's watchdog is the last line, D-112).
trap 'rm -rf "$tmp"; [ "${MKW_KSTUFF_PAUSE:-0}" != 1 ] || printf "kstuff resume harness.sh: run over\n" | nc -w 10 "$PS5_HOST" "${PS5_KSTUFF_PORT:-9112}" >/dev/null 2>&1 || true' EXIT
# A name used before has a profile with the game's save in it (FTP cannot delete what the title wrote): the game then
# skips its first-boot sequence and the script picks another course (u0/u1, q0-q2, r1/r2 on 13/11/2026, D-119). Refused.
if curl -s "$ftp$game/" | awk '{print $NF}' | grep -qx "profile-$name"; then
    echo "harness: profile-$name already exists on the console (an earlier run's save): pick a new run name" >&2
    exit 2
fi
curl -s -Q "-MKD $game/profile-$name" "$ftp/" >/dev/null 2>&1 || true
curl -s -Q "-MKD $game/shots-$name" "$ftp/" >/dev/null 2>&1 || true
{
    echo "MKW_PROFILE_DIR=/app0/game/profile-$name"
    echo "MKW_SHOTS_DIR=/app0/game/shots-$name"
    echo "MKW_INPUT_SCRIPT=/app0/game/race.txt"
    echo "MKW_SEQ_WATCH=1"
    echo "MKW_SEQ_NODES=/app0/game/seq_nodes.tsv"
    echo "MKW_SKIP_MOVIES=1"
    echo "MKW_PS5_STATS=60"
    echo "MKW_LOG=verbose"   # the summaries below and the analyses read the periodic lines (D-100: play is quiet)
    # Quiet: no vibration in test runs (the console runs unattended, often at night); a KEY=VALUE argument overrides.
    echo "MKW_RUMBLE_STRENGTH=0"; echo "MKW_RUMBLE_TRIGGERS=0"; echo "MKW_PS5_TRIGGERS=0"
    for kv in "$@"; do echo "$kv"; done
} > "$tmp/env.txt"
grep -v '^#' "$script" > "$tmp/race.txt"
curl -s -T "$tmp/race.txt" "$ftp$game/race.txt"
curl -s -T "$tmp/env.txt" "$ftp$game/env.txt"
log="$MKW_ROOT/logs/mkwr-$name.txt"
pkill -f run-title.py 2>/dev/null || true
sleep 1
python3 -u "$MKW_ROOT/tools/ps5/run-title.py" "$MKW_WORK_DIR/mkwr/ps5-title/PPSA99203" --tag mkw --timeout "$secs" --no-upload \
    > "$log" 2>&1 || true
out="$MKW_ROOT/logs/PPSA99203/$name"
mkdir -p "$out"
for f in $(curl -s "$ftp$game/shots-$name/" | awk '{print $NF}' | grep '\.png$'); do
    curl -s -o "$out/$f" "$ftp$game/shots-$name/$f" && sips -s format jpeg -Z 960 "$out/$f" --out "$out/${f%.png}.jpg" >/dev/null && rm -f "$out/$f"
done
echo "== $name"
grep -E "FATAL" "$log" | head -3 || true
echo "phases: $(grep -oE 'seq: enter (ReadyRace|ChatUIReady|GrandprixListup|PartsSelectEx|RuleSetting|IntoRace2|SurvivalTimeSync)' "$log" | awk '{print $3}' | uniq -c | tr -s ' ' | tr '\n' ';')"
echo "speed: $(awk '/seq: enter (ReadyRace|IntoRace2)/{p=1} p && /game: speed/{print $5}' "$log" | tr -d x | awk '{s+=$1;n++} END{if(n) printf "%.3f over %d samples", s/n, n}')"
grep -E "title heap" "$log" | tail -1 || true
echo "frames: $(ls "$out" | wc -l | tr -d ' ') in $out"
