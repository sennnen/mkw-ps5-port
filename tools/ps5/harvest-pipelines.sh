#!/usr/bin/env bash
# Pull the console's pipeline cache and pipeline keys and make the seed the title ships (D-102): every PS5 has the same
# GPU, so a cache made on one console with the same RADV build answers every pipeline on another, and the first
# session after a driver update or on a new console runs without compile stutter. Game-derived (compiled game
# shaders): written to $MKW_WORK_DIR/mkwr/pipelines, never to the repository.
#
#   tools/ps5/harvest-pipelines.sh [--from DIR] [--packaged] [--force] [--keep-incoming]
#
# --from DIR    the console folder holding the title's own files (default /data/homebrew/PPSA99203/game, the dev title
#               folder that is /app0/game; a run with MKW_PIPELINE_CACHE elsewhere: that folder)
# --packaged    the packaged title's data folder, /data/mkw/game (make-pkg.sh --data-dir)
# --force       take a seed even when its driver is not the RADV this build links (it would not be shipped)
#
# Pulled over FTP (curl), nothing else is done on the console: pipeline-cache.bin and its pieces
# (pipeline-cache.bin.delta, MKW_PIPE_DELTA), pipeline-keys.bin, pipeline-keys.use, pipeline-vsouts.bin. Made:
#   pipeline-cache.seed.bin     the cache as records (the main file, then the pieces), vk_pipe_delta.c's format
#   pipeline-cache.seed.keys    the pipeline keys (what to build), .use their use history, .vsouts the vertex output unions
#   pipeline-cache.seed.txt     RADV revision, cache UUID, sizes, where and when
# The keys, use history and unions are also kept in $MKW_WORK_DIR/mkwr/pipeline-keys, the input of the offline bake
# (tools/ps5/bake-pipelines.sh), which makes the seed for any RADV from then on. The previous seed is kept in
# pipelines.prev. Take it while the title is not running (a save may be half written;
# torn records are dropped anyway).
set -euo pipefail
. "$(dirname "$0")/env.sh"
from=/data/homebrew/PPSA99203/game force=0 keep=0
while [ $# -gt 0 ]; do
    case "$1" in
    --from) from="$2"; shift ;;
    --packaged) from=/data/mkw/game ;;
    --force) force=1 ;;
    --keep-incoming) keep=1 ;;
    -h|--help) sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
die() { echo "harvest-pipelines: $*" >&2; exit 1; }
out="$MKW_WORK_DIR/mkwr/pipelines"
case "$(cd "$MKW_WORK_DIR" && pwd -P)/" in "$(cd "$MKW_ROOT" && pwd -P)/"*) die "the work dir is inside the repository" ;; esac
ftp="${MKW_HARVEST_URL:-ftp://$PS5_HOST:$PS5_FTP_PORT}"   # file:// to test without a console
inc="$MKW_WORK_DIR/mkwr/pipelines.incoming"
rm -rf "$inc"; mkdir -p "$inc"
[ "$keep" = 1 ] || trap 'rm -rf "$inc"' EXIT

pull() {   # name required
    if curl -s -S --max-time 900 -o "$inc/$1" "$ftp$from/$1" 2>/dev/null && [ -s "$inc/$1" ]; then
        printf 'harvest-pipelines: pulled %s (%s bytes)\n' "$1" "$(stat -f %z "$inc/$1")"
    else
        rm -f "$inc/$1"
        [ "$2" = 1 ] && die "no $from/$1 on the console ($ftp): has the title run with this cache folder?"
        printf 'harvest-pipelines: no %s (optional)\n' "$1"
    fi
}
pull pipeline-cache.bin 1
pull pipeline-cache.bin.delta 0
pull pipeline-keys.bin 1
pull pipeline-keys.use 0
pull pipeline-vsouts.bin 0

rev=$("$MKW_ROOT/tools/ps5/pipeline-seed.sh" rev) || die "cannot tell the RADV revision this build links"
want=$("$MKW_ROOT/tools/ps5/pipeline-seed.sh" uuid "$rev") || die "cannot build the seed tool"   # builds it too
t="$MKW_WORK_DIR/tools/pipeline-seed-tool"
delta=(); [ -f "$inc/pipeline-cache.bin.delta" ] && delta=("$inc/pipeline-cache.bin.delta")
info=$("$t" pack "$inc/pipeline-cache.seed.bin" "$inc/pipeline-cache.bin" ${delta[@]+"${delta[@]}"}) || die "cannot make the seed"
have=$(echo "$info" | awk '{print $NF}')
mv "$inc/pipeline-keys.bin" "$inc/pipeline-cache.seed.keys"
[ -f "$inc/pipeline-keys.use" ] && mv "$inc/pipeline-keys.use" "$inc/pipeline-cache.seed.use"
[ -f "$inc/pipeline-vsouts.bin" ] && mv "$inc/pipeline-vsouts.bin" "$inc/pipeline-cache.seed.vsouts"
keys=$(( ($(stat -f %z "$inc/pipeline-cache.seed.keys") - 16) ))
{
    echo "radv_revision: $rev"
    echo "cache_uuid: $have"
    echo "expected_uuid: $want"
    echo "cache: $info"
    echo "keys_bytes: $keys"
    echo "from: $PS5_HOST:$from"
    echo "harvested: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
} > "$inc/pipeline-cache.seed.txt"
echo "harvest-pipelines: seed $info"
# The build input of the offline bake (tools/ps5/bake-pipelines.sh): the keys, their use history and unions do not
# depend on the driver and are kept whatever RADV made the cache; the console's cache goes beside them as records.
kin="$MKW_WORK_DIR/mkwr/pipeline-keys"
mkdir -p "$kin"
for e in keys use vsouts txt; do
    if [ -f "$inc/pipeline-cache.seed.$e" ]; then cp -X "$inc/pipeline-cache.seed.$e" "$kin/"; else rm -f "$kin/pipeline-cache.seed.$e"; fi
done
cp -X "$inc/pipeline-cache.seed.bin" "$kin/pipeline-cache.harvest.bin"
echo "harvest-pipelines: keys kept for the offline bake in $kin"
if [ "$have" != "$want" ]; then
    msg="the console's cache was made by another RADV (UUID $have) than the one this build links (${rev:0:12}, UUID $want)"
    [ "$force" = 1 ] || die "$msg: not taken (run the title built with this RADV, or --force; a stale seed is never shipped)"
    echo "harvest-pipelines: warning: $msg; taken (--force), it will not be shipped"
fi
rm -f "$inc/pipeline-cache.bin" "$inc/pipeline-cache.bin.delta"
rm -rf "$out.prev"
[ -d "$out" ] && mv "$out" "$out.prev"
mv "$inc" "$out"
trap - EXIT
echo "harvest-pipelines: $out ready; tools/ps5/pipeline-seed.sh check: $("$MKW_ROOT/tools/ps5/pipeline-seed.sh" check "$out" || true)"
echo "harvest-pipelines: the next tools/ps5/build-mkwr.sh (or build-ps5-pkg.sh) ships it in game/"
