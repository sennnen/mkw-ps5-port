#!/usr/bin/env bash
# Builds and runs the ps5_sync host test (ps5_sync_test.c, D-086) on the Mac: mkwr/runtime/platform/ps5_sync.c over a
# model of the console's _umtx_op (Darwin's __ulock_wait / __ulock_wake).
#   tests/ps5_sync/run.sh [plain|asan|tsan] [seconds a phase]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
mode="${1:-plain}" secs="${2:-6}"
src="${PS5_SYNC_SRC:-$root/mkwr/runtime/platform}"   # another copy of the platform files (a work tree) to test
out="${TMPDIR:-/tmp}/ps5_sync_test.$mode"
case "$mode" in
plain) san=() ;;
asan) san=(-fsanitize=address,undefined -fno-sanitize=alignment -fno-omit-frame-pointer) ;;
tsan) san=(-fsanitize=thread) ;;
*) echo "mode: plain, asan or tsan" >&2; exit 2 ;;
esac
cc -std=gnu11 -O1 -g -Wall -Wno-unused-function -DMKW_PS5_HOSTTEST ${san[@]+"${san[@]}"} \
    -I"$src" "$here/ps5_sync_test.c" -lpthread -o "$out"
export TSAN_OPTIONS="suppressions=$here/tsan.supp:halt_on_error=1"
"$out" "$mode" "$secs"
