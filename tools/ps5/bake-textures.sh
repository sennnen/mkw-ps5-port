#!/usr/bin/env bash
# The texture baker (D-103, docs/TEXTURE_BAKE.md): builds tools/ps5/bake-textures.c for this Mac (with the runtime's own
# layout, deswizzle and ASTC decoder and bc7enc) and runs it over the dump's RomFS.
#
#   tools/ps5/bake-textures.sh scan [--filter S]...          numbers only, nothing written
#   tools/ps5/bake-textures.sh verify [--out PAK]             the pack read back as the runtime reads it
#   tools/ps5/bake-textures.sh bake [--out PAK] [--filter S]... [--psnr TSV] [--uber N] [--zstd N] [--jobs N]
#
# Default PAK: $MKW_WORK_DIR/texbake/texbake.pak (game-derived: never inside the repository); a bake appends to it and
# skips the sources listed in PAK.done, so an interrupted bake goes on where it stopped. MKW_DUMP_DIR / MKW_WORK_DIR come
# from config/local.env (tools/ps5/env.sh); --romfs DIR overrides the dump's RomFS. Jobs: the cores (the encoder holds
# one texture level as RGBA8 at a time: 256 MiB for the largest, 8192x8192).
set -euo pipefail
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(cd -- "$HERE/../.." && pwd)
[ -f "$ROOT/config/local.env" ] && . "$HERE/env.sh" >/dev/null
W=${MKW_WORK_DIR:?MKW_WORK_DIR unset (config/local.env)}
case "$W/" in "$ROOT/"*) echo "bake-textures: the work dir is inside the repository" >&2; exit 1 ;; esac
mode=${1:?scan or bake}; shift
romfs="${MKW_DUMP_DIR:-}/base/romfs" out="$W/texbake/texbake.pak" args=()
while [ $# -gt 0 ]; do
    case "$1" in
    --romfs) romfs="$2"; shift ;;
    --out) out="$2"; shift ;;
    *) args+=("$1") ;;
    esac
    shift
done
[ "$mode" = verify ] || [ -d "$romfs" ] || { echo "bake-textures: no RomFS at $romfs" >&2; exit 1; }

# ---- the tool, rebuilt when a source changed
R="$ROOT/mkwr/runtime"
B="$W/texbake/bin"
srcs=("$HERE/bake-textures.c" "$HERE/bake-textures-bc.cpp" "$R/gfx/vk/tex/vk_texbake.h" "$R/gfx/nvn/tex/nvn_tex.c"
      "$R/gfx/nvn/tex/tex_deswizzle.c" "$R/gfx/nvn/tex/tex_astc.c" "$R/third_party/bc7enc/bc7enc.cpp" "$R/third_party/bc7enc/bc7enc.h")
key=$(cat "${srcs[@]}" "$0" | shasum -a 256 | cut -c1-16)
tool="$B/bake-textures-$key"
if [ ! -x "$tool" ]; then
    mkdir -p "$B"; rm -f "$B"/bake-textures-*
    xxh="$W/ps5-deps/prefix/include"   # xxHash 0.8.3, the runtime's (deps stage)
    [ -f "$xxh/xxhash.h" ] || { echo "bake-textures: no $xxh/xxhash.h (run the package builder's deps stage)" >&2; exit 1; }
    inc=(-I"$R" -I"$R/core/base" -I"$R/cpu" -I"$R/gfx/nvn/api" -I"$R/gfx/nvn/host" -I"$R/gfx/nvn/procs" -I"$R/gfx/nvn/tex"
         -I"$R/gfx/vk/device" -I"$R/gfx/vk/tex" -I"$R/platform" -I"$R/third_party/volk" -I"$W/vk-include" -I"$W/mkwr/vma"
         -I"$xxh" -I/opt/homebrew/include)
    o="$B/obj.$$"; mkdir -p "$o"; trap 'rm -rf "$o"' EXIT
    for f in "$R/gfx/nvn/tex/nvn_tex.c" "$R/gfx/nvn/tex/tex_deswizzle.c" "$R/gfx/nvn/tex/tex_astc.c" "$HERE/bake-textures.c"; do
        clang -O2 -std=gnu11 -w "${inc[@]}" -c "$f" -o "$o/$(basename "$f" .c).o"
    done
    clang++ -O2 -std=c++17 -w -I"$R/third_party/bc7enc" -c "$HERE/bake-textures-bc.cpp" -o "$o/bc.o"
    clang++ -O2 "$o"/*.o -L/opt/homebrew/lib -lzstd -o "$tool.tmp"
    mv "$tool.tmp" "$tool"; rm -rf "$o"
fi
mkdir -p "$(dirname "$out")"
case "$mode" in
scan) exec "$tool" scan --romfs "$romfs" ${args[@]+"${args[@]}"} ;;
bake) exec "$tool" bake --romfs "$romfs" --out "$out" ${args[@]+"${args[@]}"} ;;
verify) exec "$tool" verify "$out" ;;
*) echo "bake-textures: scan or bake" >&2; exit 1 ;;
esac
