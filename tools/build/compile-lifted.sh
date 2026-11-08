#!/usr/bin/env bash
# Compile a directory of lifted C (mkw-lift module output) for the PS5 into a new object directory.
#   tools/build/compile-lifted.sh <lifted-dir> <obj-dir> [jobs] [opt]
# Each file needs about 1 GB of memory at -O1 (2026-11-07), so jobs defaults to 4 on an 8 GB Mac.
# Errors go to <obj-dir>/errors.txt; the summary line reports files, failures and wall time.
set -euo pipefail
. "$(dirname "$0")/../ps5/env.sh"
src=${1:?usage: compile-lifted.sh <lifted-dir> <obj-dir> [jobs] [opt]}
obj=${2:?usage: compile-lifted.sh <lifted-dir> <obj-dir> [jobs] [opt]}
jobs=${3:-4}
opt=${4:--O1}
mkdir -p "$obj"
: > "$obj/errors.txt"
export PATH="$PS5_LLVM_BIN:/opt/homebrew/bin:$PATH"
CC="$PS5_PAYLOAD_SDK/bin/prospero-clang"
FLAGS="$opt -std=c11 -ffp-contract=off -mfma -mcx16 -w -I $MKW_ROOT/recomp/rt"
start=$(date +%s)
compile_one() {
    local f=$1 b
    b=$(basename "$f" .c)
    [ -f "$obj/$b.o" ] && [ "$obj/$b.o" -nt "$f" ] && return 0  # up to date
    if ! $CC $FLAGS -c "$f" -o "$obj/$b.o" 2>> "$obj/errors.txt"; then
        echo "FAILED $b" >> "$obj/errors.txt"
    fi
}
export -f compile_one
export CC FLAGS obj
find "$src" -name '*.c' -print0 | xargs -0 -P "$jobs" -I{} bash -c 'compile_one "$1"' _ {}
end=$(date +%s)
n=$(find "$obj" -name '*.o' | wc -l | tr -d ' ')
failed=$(grep -c '^FAILED' "$obj/errors.txt" || true)
echo "compiled $n objects ($failed failed) in $((end - start)) s; $(du -sh "$obj" | cut -f1) of objects"
