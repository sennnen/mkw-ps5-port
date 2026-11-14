#!/usr/bin/env bash
# Overnight pipeline harvest (D-102): the scripted tours through tools/ps5/harness.sh, one after the other, so the
# console's own pipeline cache (/app0/game/pipeline-cache.bin and its pieces) and pipeline keys see every cup, mode
# and menu; then a bake run builds every recorded pipeline once more with the final vertex output unions; then
# tools/ps5/harvest-pipelines.sh pulls it all as the seed the title ships. The console must run a title built with
# the RADV the seed is for (the one the next build links). Unattended: no vibration (harness.sh), fresh profiles.
#
#   tools/ps5/harvest-tour.sh [--cups "0 1 2 3 4 5 6 7"] [--only gp,ko,free,vs,mp2,pause,bake] [--prefix hv]
#                             [--no-harvest] [--dry-run] [--set KEY=VALUE]... [--harvest-from DIR]
# --set: a setting every run gets (e.g. MKW_SPIRV=/app0/game/spirv-new.pak MKW_PIPE_SEED=... MKW_PIPELINE_CACHE=... for a
# shader set on trial, D-139); --harvest-from: the console folder harvest-pipelines.sh pulls from (that cache's folder)
#
# Runs (name, script, seconds): <prefix>gp<k> race-gp.txt with cup k (2100 s each; MKW_UNLOCK_ALL=1), <prefix>ko
# race-ko-fresh.txt (1500), <prefix>fr race-free.txt (1620), <prefix>vs race-vs-fresh.txt (900), <prefix>mp
# race-mp2.txt with MKW_PAD_FAKE=1 (900), <prefix>pa race-pause.txt (600), <prefix>bk the title screen with
# MKW_PIPE_WARM=bake (1800). All 8 cups and the rest: about 7 h. Every run has MKW_PIPE_WARM=1 (what earlier runs
# recorded is built in the background, as players get it). Summary: logs/<prefix>-tour.txt.
set -euo pipefail
. "$(dirname "$0")/env.sh"
cups="0 1 2 3 4 5 6 7" only="gp,ko,free,vs,mp2,pause,bake" prefix=hv harvest=1 dry=0 sets=() from=()
while [ $# -gt 0 ]; do
    case "$1" in
    --cups) cups="$2"; shift ;;
    --only) only="$2"; shift ;;
    --prefix) prefix="$2"; shift ;;
    --no-harvest) harvest=0 ;;
    --set) sets+=("$2"); shift ;;
    --harvest-from) from=(--from "$2"); shift ;;
    --dry-run) dry=1 ;;
    -h|--help) sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
T="$MKW_ROOT/tools/ps5"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sum="$MKW_LOGS/$prefix-tour.txt"
has() { case ",$only," in *",$1,"*) return 0 ;; esac; return 1; }
common=(MKW_PIPE_WARM=1 MKW_RUMBLE_STRENGTH=0 ${sets[@]+"${sets[@]}"})

# race-gp.txt with cup k: k RIGHT presses on the cup list (every 45 ticks from +90), the list's later presses 45*k
# ticks later; the "#CUP" line marks where (gp-cup<k> scripts of the GP sweeps, D-077's runs, did the same).
gp_script() {   # k out
    awk -v k="$1" '
        /^#CUP/ { for (i = 0; i < k; i++) printf "GrandprixListup+%d RIGHT 6\n", 90 + 45 * i; after = 1; next }
        after && /^GrandprixListup\+[0-9]+ / { split($1, a, "+"); $1 = "GrandprixListup+" (a[2] + 45 * k); print; next }
        { print }' "$T/race-gp.txt" > "$2"
}

run() {   # name script seconds [KEY=VALUE...]
    local name=$1 script=$2 secs=$3
    shift 3
    echo "$(date +%H:%M) $name: $(basename "$script") ${secs}s $*" | tee -a "$sum"
    [ "$dry" = 1 ] && return 0
    "$T/harness.sh" "$name" "$script" "$secs" "${common[@]}" "$@" > "$MKW_LOGS/$name-summary.txt" 2>&1 || true
    local log="$MKW_LOGS/mkwr-$name.txt"
    {
        echo "    races $(grep -c 'seq: enter ReadyRace' "$log" 2>/dev/null || echo 0), fatal $(grep -c FATAL "$log" 2>/dev/null || echo 0)"
        echo "    $(grep 'vk_pipeline: warm \(done\|stopped\|progress\)' "$log" 2>/dev/null | tail -1 | sed 's/.*vk_pipeline: //')"
        echo "    $(grep 'vk_pipeline: cache piece' "$log" 2>/dev/null | tail -1 | grep -o '[0-9]* creations from the cache, [0-9]* compiled so far' || true)"
    } | tee -a "$sum"
}

echo "== $(date) harvest tour ($prefix): cups $cups; $only" | tee -a "$sum"
if has gp; then
    for k in $cups; do
        gp_script "$k" "$tmp/gp$k.txt"
        run "${prefix}gp$k" "$tmp/gp$k.txt" 2100 MKW_UNLOCK_ALL=1
    done
fi
has ko && run "${prefix}ko" "$T/race-ko-fresh.txt" 1500
has free && run "${prefix}fr" "$T/race-free.txt" 1620
has vs && run "${prefix}vs" "$T/race-vs-fresh.txt" 900
has mp2 && run "${prefix}mp" "$T/race-mp2.txt" 900 MKW_PAD_FAKE=1
has pause && run "${prefix}pa" "$T/race-pause.txt" 600
if has bake; then   # the title screen, untouched, while every record is built (and dropped): the cache gets them all
    echo "# nothing pressed: the title screen while MKW_PIPE_WARM=bake builds" > "$tmp/idle.txt"
    run "${prefix}bk" "$tmp/idle.txt" 1800 MKW_PIPE_WARM=bake MKW_PIPE_WARM_MS=16.7
fi
if [ "$harvest" = 1 ] && [ "$dry" = 0 ]; then
    "$T/harvest-pipelines.sh" ${from[@]+"${from[@]}"} 2>&1 | tee -a "$sum"
fi
echo "== $(date) done" | tee -a "$sum"
