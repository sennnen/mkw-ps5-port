#!/usr/bin/env bash
# The shipped pipeline cache seed (D-102): what tools/ps5/harvest-pipelines.sh pulled from a console, checked against
# the RADV this build links, and staged into a title's game/ folder (build-mkwr.sh, make-pkg.sh, build-ps5-pkg.sh).
# The seed is game-derived (compiled game shaders): it lives in $MKW_WORK_DIR/mkwr/pipelines, never in the repository.
#
#   tools/ps5/pipeline-seed.sh rev            the Mesa revision of the RADV the title links
#   tools/ps5/pipeline-seed.sh uuid [REV]     RADV's pipeline cache UUID for it (BLAKE3 of the revision's bytes:
#                                             -Dradv-build-id=<rev> in PS5_Vulkan's tools/build-radv.sh)
#   tools/ps5/pipeline-seed.sh check [DIR]    0 a seed for this RADV; 3 stale (another RADV made it); 4 none; 5 damaged
#   tools/ps5/pipeline-seed.sh vsouts FILE    the widest vertex output unions of a pipeline-vsouts.bin
#   tools/ps5/pipeline-seed.sh stage GAMEDIR  copies a good seed into GAMEDIR (a title's game/ folder) and removes a
#                                             stale one from it; says which. Never fails the build.
#
# MKW_RADV_REVISION overrides the revision (else the RADV archive's PROVENANCE.txt in the build volume, else
# $PS5_VULKAN_DIR/tools/build-radv.sh's pinned mesa_revision).
set -euo pipefail
. "$(dirname "$0")/env.sh"
SEED_DIR="${MKW_PIPE_SEED_DIR:-$MKW_WORK_DIR/mkwr/pipelines}"
FILES="bin keys use vsouts txt"
say() { printf 'pipeline-seed: %s\n' "$*" >&2; }

tool() {   # the C helper, built when missing or older than its source
    local t="$MKW_WORK_DIR/tools/pipeline-seed-tool" src="$MKW_ROOT/tools/ps5/pipeline-seed-tool.c" b3="${PS5_MESA_DIR:-}/src/util/blake3"
    if [ ! -x "$t" ] || [ "$src" -nt "$t" ]; then
        [ -f "$b3/blake3.c" ] || { say "no BLAKE3 sources at $b3 (PS5_MESA_DIR in config/local.env)"; return 1; }
        mkdir -p "$(dirname "$t")"
        PATH=/usr/bin:/bin cc -O2 -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 -DBLAKE3_USE_NEON=0 \
            -I"$b3" "$src" "$b3/blake3.c" "$b3/blake3_dispatch.c" "$b3/blake3_portable.c" -o "$t" || return 1
    fi
    echo "$t"
}

rev() {
    if [ -n "${MKW_RADV_REVISION:-}" ]; then echo "$MKW_RADV_REVISION"; return; fi
    local r=""
    if command -v docker >/dev/null && colima status >/dev/null 2>&1; then
        # the driver UUID comes from the build id (build-radv.sh's radv_build_id, else the revision)
        r=$(docker run --rm -v "$MKW_VOLUME:/work" "$MKW_IMAGE" cat /work/PS5_Vulkan/.deps/native/radv-release/PROVENANCE.txt \
            2>/dev/null | awk '/^build id:/ {b=$3} /^revision:/ {r=$2} END {print b ? b : r}') || true
    fi
    if [ -z "$r" ] && [ -f "${PS5_VULKAN_DIR:-}/tools/build-radv.sh" ]; then
        r=$(sed -n 's/^radv_build_id=\([0-9a-f]*\).*/\1/p' "$PS5_VULKAN_DIR/tools/build-radv.sh" | head -1)
        [ -n "$r" ] || r=$(sed -n 's/^mesa_revision=\([0-9a-f]*\).*/\1/p' "$PS5_VULKAN_DIR/tools/build-radv.sh" | head -1)
        [ -n "$r" ] && say "RADV revision from build-radv.sh ($r): the build volume was not read (Colima stopped?)"
    fi
    [ -n "$r" ] || { say "cannot tell the RADV revision (set MKW_RADV_REVISION)"; return 1; }
    echo "$r"
}

uuid() { local t; t=$(tool) && "$t" uuid "$1"; }

check() {   # DIR; prints one line
    local d=$1 t info r want have
    for e in bin keys; do [ -f "$d/pipeline-cache.seed.$e" ] || { echo "no seed in $d (tools/ps5/harvest-pipelines.sh)"; return 4; }; done
    t=$(tool) || { echo "cannot build the seed tool"; return 5; }
    info=$("$t" info "$d/pipeline-cache.seed.bin" 2>&1) || { echo "damaged: $info"; return 5; }
    have=$(echo "$info" | awk '{print $NF}')
    r=$(rev) || { echo "cannot tell the RADV revision"; return 5; }
    want=$("$t" uuid "$r")
    if [ "$have" != "$want" ]; then
        echo "stale: made by RADV $(awk '/^radv_revision:/ {print $2}' "$d/pipeline-cache.seed.txt" 2>/dev/null || echo '?') (cache UUID $have); this build links RADV ${r:0:12} (UUID $want): harvest again"
        return 3
    fi
    echo "ok: RADV ${r:0:12}, UUID $want, $info, $(( ($(stat -f %z "$d/pipeline-cache.seed.keys") - 16) )) bytes of keys"
    return 0
}

case "${1:-}" in
rev) rev ;;
uuid) r=${2:-$(rev)}; uuid "$r" ;;
vsouts)   # FILE: the widest vertex output unions of a pipeline-vsouts.bin (D-110: over 24, or at 30/31, is capped)
    python3 -I - "${2:?vsouts FILE}" <<'PY'
import struct, sys
d = open(sys.argv[1], "rb").read()
n = struct.unpack_from("<I", d, 12)[0]
w = sorted(bin(struct.unpack_from("<I", d, 16 + i * 132 + 32)[0]).count("1") for i in range(n))
r = sum(1 for i in range(n) if struct.unpack_from("<I", d, 16 + i * 132 + 32)[0] >> 30)
print(f"{n} vertex programs; widest unions {w[-5:]}; over 24 locations: {sum(x > 24 for x in w)}; at locations 30/31: {r}")
PY
    ;;
check) set +e; check "${2:-$SEED_DIR}"; exit $? ;;
stage)
    dest=${2:?stage GAMEDIR}
    set +e; msg=$(check "$SEED_DIR"); st=$?; set -e
    if [ $st = 0 ]; then
        mkdir -p "$dest"
        for e in $FILES; do
            if [ -f "$SEED_DIR/pipeline-cache.seed.$e" ]; then cp -X "$SEED_DIR/pipeline-cache.seed.$e" "$dest/"; else rm -f "$dest/pipeline-cache.seed.$e"; fi
        done
        say "staged into $dest: $msg"
    else
        for e in $FILES; do rm -f "$dest/pipeline-cache.seed.$e"; done
        say "not staged ($msg); the title compiles pipelines at first use"
    fi ;;
*) sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
