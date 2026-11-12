#!/usr/bin/env bash
# Builds and runs the ps5_mem host test (ps5_mem_test.c, D-077) on the Mac.
#   tests/ps5_mem/run.sh [plain|asan|tsan] [seconds] [small]
# zstd from Homebrew (static), xxHash's header from the PS5 dependencies ($MKW_WORK_DIR/ps5-deps, tools/ps5/deps-mkwr.sh).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
mode="${1:-plain}" secs="${2:-20}" small="${3:-}"
[ -f "$root/config/local.env" ] && . "$root/config/local.env"
xxh="$(ls -d "${MKW_WORK_DIR:-/nonexistent}"/ps5-deps/src/xxHash-* 2>/dev/null | head -1)"
[ -n "$xxh" ] || { echo "no xxHash source in \$MKW_WORK_DIR/ps5-deps/src (tools/ps5/deps-mkwr.sh)" >&2; exit 2; }
zp="$(brew --prefix zstd)"
out="${TMPDIR:-/tmp}/ps5_mem_test.$mode"
case "$mode" in
plain) san=() ;;
asan) san=(-fsanitize=address,undefined -fno-sanitize=alignment -fno-omit-frame-pointer) ;;   # Darwin's signal frames are not 16-aligned
tsan) san=(-fsanitize=thread) ;;
*) echo "mode: plain, asan or tsan" >&2; exit 2 ;;
esac
cc -std=gnu11 -O1 -g -Wall -Wno-unused-function -Wno-unused-value -DMKW_PS5_HOSTTEST ${san[@]+"${san[@]}"} \
    -I"$here" -I"$root/mkwr/runtime/platform" -I"$xxh" -I"$zp/include" \
    "$here/ps5_mem_test.c" "$zp/lib/libzstd.a" -lpthread -o "$out"
export ASAN_OPTIONS="handle_segv=0:handle_sigbus=0:allow_user_segv_handler=1:detect_leaks=0"
export TSAN_OPTIONS="suppressions=$here/tsan.supp:handle_segv=0:handle_sigbus=0:allow_user_segv_handler=1:report_signal_unsafe=0:history_size=4"
export TMPDIR="${TMPDIR:-/tmp}"
"$out" "$mode" "$secs" $small
