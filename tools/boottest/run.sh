#!/usr/bin/env bash
# Lift rtld, build the runtime and boottest for the Mac, and run it against the dump.
# All game-derived files (lifted C, the binary) go to MKW_WORK_DIR, outside the repository.
set -euo pipefail
. "$(dirname "$0")/../ps5/env.sh"
EXEFS="$MKW_DUMP_DIR/base/exefs"
W="$MKW_WORK_DIR/base"
cd "$MKW_ROOT"
ninja -C build >/dev/null
[ -f "$W/rtld.funcs" ] || python3 -I tools/loader/functions.py "$EXEFS/rtld" --out "$W/rtld.funcs"
[ -f "$W/rtld.img" ] || python3 -I tools/loader/nso.py "$EXEFS/rtld" --out "$W/rtld.img"
[ -f "$W/rtld.stubs" ] || python3 -I tools/loader/importuse.py "$EXEFS" rtld --stubs "$W/rtld.stubs" >/dev/null
mkdir -p "$W/lifted/rtld"
build/mkw-lift module --name rtld --image "$W/rtld.img" --funcs "$W/rtld.funcs" --stubs "$W/rtld.stubs" --out "$W/lifted/rtld"
clang -O1 -g -std=c11 -ffp-contract=off -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-label \
    -I recomp/rt -I runtime runtime/*.c platform/host_posix.c tools/boottest/boottest.c "$W"/lifted/rtld/*.c \
    -o "$W/boottest"
"$W/boottest" "$EXEFS"
