#!/usr/bin/env bash
# Build gfx/texture (nvtex) for the PS5 with the payload SDK's prospero-clang:
# build/ps5/libnvtex.a, for linking into titles. No game data is involved.
#   tools/ps5/build-nvtex.sh
set -euo pipefail
. "$(dirname "$0")/env.sh"
export PATH="$PS5_LLVM_BIN:/opt/homebrew/bin:$PATH"
CC="$PS5_PAYLOAD_SDK/bin/prospero-clang"
AR="$PS5_PAYLOAD_SDK/bin/prospero-ar"
OUT="$MKW_ROOT/build/ps5/nvtex"
mkdir -p "$OUT"
for f in "$MKW_ROOT"/gfx/texture/src/*.c; do
    "$CC" -O2 -std=c11 -Wall -Wextra -Wpedantic -I "$MKW_ROOT/gfx/texture/include" -c "$f" -o "$OUT/$(basename "$f" .c).o"
done
rm -f "$MKW_ROOT/build/ps5/libnvtex.a"
"$AR" rcs "$MKW_ROOT/build/ps5/libnvtex.a" "$OUT"/*.o
echo "built $MKW_ROOT/build/ps5/libnvtex.a"
