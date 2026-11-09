#!/usr/bin/env bash
# Build the whole game for the Mac (all four modules lifted, runtime, boot driver) and run it.
#   [MKW_BOOT_OUT=<binary>] tools/boot/build-mac.sh [--relift] [--run]
# Objects are cached per file (rebuilt when the lifted C is newer). Game-derived files stay in
# MKW_WORK_DIR, outside the repository.
set -euo pipefail
. "$(dirname "$0")/../ps5/env.sh"
EXEFS="$MKW_DUMP_DIR/base/exefs"
W="$MKW_WORK_DIR/base"
OUT="${MKW_BOOT_OUT:-$W/boot-mac}"  # another output path, e.g. for a session of its own
cd "$MKW_ROOT"
ninja -C build >/dev/null
relift=0; run=0
for a in "$@"; do case $a in --relift) relift=1 ;; --run) run=1 ;; esac; done
for m in rtld main subsdk0 sdk; do
    [ -f "$W/$m.img" ] || python3 -I tools/loader/nso.py "$EXEFS/$m" --out "$W/$m.img" >/dev/null
    [ -f "$W/$m.funcs" ] || python3 -I tools/loader/functions.py "$EXEFS/$m" --out "$W/$m.funcs"
    [ -f "$W/$m.stubs" ] || python3 -I tools/loader/importuse.py "$EXEFS" "$m" --stubs "$W/$m.stubs" >/dev/null
    if [ $relift = 1 ] || [ ! -f "$W/lifted/$m/${m}_functable.c" ]; then
        mkdir -p "$W/lifted/$m"
        trace_var="MKW_LIFT_TRACE_$m"
        build/mkw-lift module --name "$m" --image "$W/$m.img" --funcs "$W/$m.funcs" --stubs "$W/$m.stubs" --out "$W/lifted/$m" \
            ${!trace_var:+--trace ${!trace_var}}
    fi
done
FLAGS="-O1 -std=c11 -ffp-contract=off -w -DRT_STORE_WATCH -I $MKW_ROOT/recomp/rt"
export FLAGS W
mkdir -p "$W/mac-obj"
start=$(date +%s)
find "$W/lifted/rtld" "$W/lifted/main" "$W/lifted/subsdk0" "$W/lifted/sdk" -name '*.c' -print0 |
    xargs -0 -P 4 -I{} bash -c 'f="$1"; m=$(basename "$(dirname "$f")"); o="$W/mac-obj/$m-$(basename "$f" .c).o";
        if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then clang $FLAGS -c "$f" -o "$o" || echo "FAILED $f"; fi' _ {}
echo "lifted code compiled in $(( $(date +%s) - start )) s"
clang -O1 -g -std=c11 -ffp-contract=off -Wall -Wno-unused-function -DRT_STORE_WATCH -I recomp/rt -I runtime -I gfx/texture/include -I gfx/shader/include -I "$MKW_WORK_DIR/vk-include" \
    runtime/*.c gfx/texture/src/*.c platform/host_posix.c tools/boot/boot.c "$W"/mac-obj/*.o -o "$OUT"
echo "built $OUT"
if [ $run = 1 ]; then "$OUT" "$EXEFS"; fi
