#!/usr/bin/env bash
# The PS5 package builder: the user's own Mario Kart World 1.0.0 dump in, a PS5 package out (docs/BUILD.md).
# Runs every stage of the port's pipeline in order, each skipped when it is up to date:
#
#   dump      find the dump (decrypted only: folder, RomFS image, ExeFS PFS0, archive; containers are refused),
#             check it is 1.0.0, normalise it to <root>/base/{exefs,romfs}           tools/pkgbuilder/dump.py
#   pydeps    mkw-recomp's Python environment (uv)                                     mkwr/.venv
#   generate  the game's code lifted to C                                              mkwr/recomp/gen.py
#   spec      NVIDIA's SM86 instruction spec, built in an x86-64 container            mkwr/sm86/spec/spec.py
#   shaders   the game's shaders extracted and translated to SPIR-V                    mkwr/tools/shaders/*.py
#   container the Linux build image and the RADV driver (Colima + Docker)             tools/ps5/container-setup.sh
#   deps      zstd, xxHash, Opus, libvpx for the PS5; VMA and Vulkan headers         tools/ps5/deps-mkwr.sh
#   art       home-screen art from the dump                                            tools/ps5/make-art.sh
#   title     compile on the Mac, link and sign in the container                      tools/ps5/build-mkwr.sh
#   pipelines the pipeline cache seed: baked offline from the recorded keys (no console) tools/ps5/bake-pipelines.sh
#             or harvested; shipped only when made by the RADV linked here (a stale one is left out, D-102)
#   pkgtools  the package tools (ps5upload's fpkg crates, or UFS2Tool)                tools/ps5/setup-pkgtool.sh
#   package   the .pkg (or .ffpkg / .exfat image)                                      tools/ps5/make-pkg.sh
#   data      (--with-data) romfs.img and spirv/ for the console's data folder
#   textures  (--with-textures) every ASTC texture baked for the GPU: texbake.pak     tools/ps5/bake-textures.sh
#             (~16 GiB, ~1-1.5 h; resumable; for the data folder beside romfs.img, MKW_TEX_BAKED=1; D-103)
#
#   build-ps5-pkg.sh [DUMP...] [--out DIR] [--layout split|full] [--format pkg|ffpkg|exfat] [--work DIR] [--title-id ID]
#                    [--with-data] [--with-textures] [--force STAGE[,STAGE]] [--skip STAGE[,STAGE]] [--jobs N] [--dry-run]
#   build-ps5-pkg.sh --doctor | --clean [all [--yes]]
#
# DUMP: one or more paths (a folder, files; e.g. an exefs/ folder and a romfs.img); default MKW_DUMP_DIR from
# config/local.env. Everything made goes under the work dir (MKW_WORK_DIR, or --work), never into the repository:
# logs in <work>/pkgbuilder/logs, stage keys in <work>/pkgbuilder/stamps, the package in <work>/pkgbuilder/out.
# --layout full --format pkg: one package with everything (romfs.img, spirv.pak, the seed, texbake.pak with
# --with-textures): installed, it needs nothing else on the console (D-106). ~23.5 GB: --out on a drive with ~50 GB free.
# --title-id PPSA99204: the package as a second title beside the development folder title (its own data folder).
# MKW_BUILD_LOCK=DIR: a lock directory shared with other builds on this machine, taken around every building stage.
set -euo pipefail
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(cd -- "$HERE/../.." && pwd)
M="$ROOT/mkwr"
STAGES="dump pydeps generate spec shaders container deps art title pipelines pkgtools textures package data"
NST=$(echo $STAGES | wc -w | tr -d ' ')

usage() { sed -n '2,/^# MKW_BUILD_LOCK/p' "$0" | sed 's/^# \{0,1\}//'; }
die() { printf 'build-ps5-pkg: %s\n' "$*" >&2; exit 1; }
say() { printf '%s\n' "$*"; }

# ---- options
pkg_id="" dumps=() out="" layout=split format=pkg force="" skip="" jobs="" dry=0 doctor=0 clean="" yes=0 with_data=0 work="" with_textures=0
while [ $# -gt 0 ]; do
    case "$1" in
    --out) out="$2"; shift ;;
    --layout) layout="$2"; shift ;;
    --format) format="$2"; shift ;;
    --work) work="$2"; shift ;;
    --title-id) pkg_id="$2"; shift ;;
    --force) force="$force,$2"; shift ;;
    --skip) skip="$skip,$2"; shift ;;
    --jobs) jobs="$2"; shift ;;
    --with-data) with_data=1 ;;
    --with-textures) with_textures=1 ;;
    --dry-run|-n) dry=1 ;;
    --doctor) doctor=1 ;;
    --clean) clean=state; [ "${2:-}" = all ] && { clean=all; shift; } ;;
    --yes|-y) yes=1 ;;
    -h|--help) usage; exit 0 ;;
    -*) die "unknown option $1 (--help)" ;;
    *) dumps+=("$1") ;;
    esac
    shift
done
case "$layout" in split|full) ;; *) die "--layout is split or full" ;; esac
case "$format" in pkg|ffpkg|exfat) ;; *) die "--format is pkg, ffpkg or exfat" ;; esac
for s in $(echo "$force,$skip" | tr ',' ' '); do
    case " $STAGES all " in *" $s "*) ;; *) die "no stage '$s' (stages: $STAGES)" ;; esac
done

# ---- configuration: config/local.env through tools/ps5/env.sh (the environment's MKW_WORK_DIR/MKW_DUMP_DIR win)
[ -z "$work" ] || export MKW_WORK_DIR="$work"
if [ -f "$ROOT/config/local.env" ]; then
    . "$ROOT/tools/ps5/env.sh"
elif [ "$doctor" = 0 ]; then
    die "config/local.env missing: copy config/local.env.example and fill in the PS5 SDK, driver and work paths (docs/BUILD.md)"
fi
[ -n "${MKW_WORK_DIR:-}" ] || [ "$doctor" = 1 ] || die "no work dir: set MKW_WORK_DIR in config/local.env or give --work DIR"
W=${MKW_WORK_DIR:-/nonexistent}
B="$W/pkgbuilder"
LOGS="$B/logs" STAMPS="$B/stamps"
[ -n "$out" ] || out="$B/out"
OBJ="$M/build/obj-ps5"
TITLE_DIR="$W/mkwr/ps5-title"
case "$W/" in "$ROOT/"*) die "the work dir $W is inside the repository: game-derived files never go there" ;; esac
export PATH="${PS5_LLVM_BIN:-/opt/homebrew/opt/llvm/bin}:/opt/homebrew/bin:$HOME/.local/bin:$HOME/.cargo/bin:$PATH"
mem_gib=$(( $(sysctl -n hw.memsize 2>/dev/null || echo 8589934592) / 1073741824 ))
[ -n "$jobs" ] || { jobs=2; [ "$mem_gib" -ge 16 ] && jobs=4; }
shader_jobs=$(( mem_gib >= 16 ? 8 : 4 ))   # ~0.75 GB per translation process (prepare.py)

# ---- helpers
has() { case ",$1," in *",$2,"*|*",all,"*) return 0 ;; esac; return 1; }
hash_tree() {   # relative to ROOT: a short content hash of every file under the given paths
    (cd "$ROOT" && find "$@" -type f ! -path '*/__pycache__/*' ! -name '*.pyc' ! -name '.DS_Store' -print0 2>/dev/null |
        LC_ALL=C sort -z | xargs -0 shasum -a 256 | shasum -a 256 | cut -c1-16)
}
stamp_get() { cat "$STAMPS/$1" 2>/dev/null || true; }
stamp_put() { mkdir -p "$STAMPS"; printf '%s\n' "$2" > "$STAMPS/$1"; }
fmt_time() { local s=$1; [ "$s" -ge 60 ] && printf '%dm%02ds' $((s / 60)) $((s % 60)) || printf '%ds' "$s"; }
newer_than() {   # newer_than REF PATH...: the first file under PATH newer than REF (none: empty)
    local ref=$1; shift
    find "$@" -type f -newer "$ref" ! -path '*/__pycache__/*' ! -name '*.pyc' 2>/dev/null | head -n 1
}
param() { python3 -I -c 'import json,sys; p=json.load(open(sys.argv[1])); print(p["titleId"], p["contentId"])' "$1"; }
colima_up() { colima status >/dev/null 2>&1; }

# Locks: our own (one builder per work dir) and, with MKW_BUILD_LOCK, the one other builds on this Mac share.
shared=0
take_shared() {
    [ -n "${MKW_BUILD_LOCK:-}" ] || return 0
    local n=0
    until mkdir "$MKW_BUILD_LOCK" 2>/dev/null; do
        [ $((n % 9)) = 0 ] && say "    waiting for the shared build lock $MKW_BUILD_LOCK"
        n=$((n + 1)); sleep 20
    done
    shared=1
}
drop_shared() { [ "$shared" = 0 ] || { rmdir "$MKW_BUILD_LOCK" 2>/dev/null || true; shared=0; }; }
own_lock() {
    mkdir -p "$B"
    if ! mkdir "$B/lock" 2>/dev/null; then
        local pid; pid=$(cat "$B/lock/pid" 2>/dev/null || true)
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then die "another build (pid $pid) holds $B/lock"; fi
        say "build-ps5-pkg: removing a stale lock ($B/lock, pid ${pid:-?})"
        rm -rf "$B/lock"; mkdir "$B/lock"
    fi
    echo $$ > "$B/lock/pid"
}
release() { drop_shared; [ ! -f "$B/lock/pid" ] || [ "$(cat "$B/lock/pid")" != $$ ] || rm -rf "$B/lock"; }

# ---- what each stage needs: disk (MiB, new data in the work dir), first-run time, tools
disk_of() {
    case "$1" in
    dump) echo 0 ;;           # a folder is used in place; an image/container is unpacked: see dump_extra
    pydeps) echo 400 ;; generate) echo 900 ;; spec) echo 150 ;; shaders) echo 1200 ;;
    container) echo 0 ;;      # inside the Colima VM's own disk: ~8 GiB (image 0.5, driver volume 4.5, python images)
    deps) echo 100 ;; art) echo 5 ;; title) echo 1400 ;; pipelines) echo 0 ;; pkgtools) echo 900 ;;
    package) if [ "$layout" = full ] && [ "$format" = pkg ]; then echo 48000   # the .pkg and its romfs.img, at --out
             elif [ "$layout" = full ]; then echo 26000; elif [ "$format" = exfat ]; then echo 400; else echo 800; fi ;;
    data) echo 24000 ;;
    textures) echo 16500 ;;   # measured on a 1 % sample and a course (D-103): ~11-16.5 GiB
    esac
}
time_of() {
    case "$1" in
    dump) echo "seconds (folder); ~10-30 min for an image or a container" ;;
    pydeps) echo "~1 min" ;; generate) echo "~3 min" ;; spec) echo "~7 min (x86-64 emulation, 116 MB download)" ;;
    shaders) echo "~1 h (4 processes)" ;; container) echo "~1-1.5 h (RADV build)" ;; deps) echo "~5 min" ;;
    art) echo "~10 s" ;; pipelines) echo "seconds" ;;
    title) if [ -f "$OBJ/link.txt" ]; then echo "incremental: minutes for runtime changes, ~75 min if the lifted code changed; + ~5 min link/sign"
           else echo "~75 min compile at 2 jobs + ~5 min link/sign"; fi ;;
    pkgtools) echo "~5-10 min" ;; package) echo "~1-2 min (full: ~30-40 min: romfs.img, Kraken, the check)" ;; data) echo "~10 min" ;;
    textures) echo "~1-1.5 h (all cores; resumes where it stopped)" ;;
    esac
}
tools_of() {
    case "$1" in
    dump) echo python3 ;; pydeps|generate) echo uv ;; spec|container) echo "colima docker" ;;
    shaders) echo "uv glslc" ;; deps) echo "curl tar make" ;; art) echo "magick python3" ;; pipelines) echo cc ;;
    title) echo "python3 ninja colima docker xcrun" ;;
    pkgtools) [ "$format" = pkg ] && echo "git cargo" || echo "git curl" ;;
    package) [ "$format" = exfat ] && echo "hdiutil newfs_exfat diskutil mkfile sips" || echo "sips" ;;
    data) echo "" ;;
    textures) echo "clang clang++" ;;
    esac
}
enabled() {
    case "$1" in
    data) [ "$with_data" = 1 ] && [ "$layout" = split ] ;;
    textures) [ "$with_textures" = 1 ] ;;
    pkgtools) [ "$format" != exfat ] ;;
    *) true ;;
    esac
}

# ---- status of each stage: prints "ok <why>" or "run <why>"; keyed stages adopt output made before the builder
dump_root="" dump_id="unknown" bid="" nrom=""
keyed() {   # keyed STAGE KEY OUTPUT_TEST...: compare with the stamp
    local s=$1 k=$2; shift 2
    local have; have=$(stamp_get "$s")
    if [ "$have" = "$k" ] && "$@"; then echo "ok key $k"; return; fi
    if [ -z "$have" ] && "$@"; then
        [ "$dry" = 1 ] || stamp_put "$s" "$k"
        echo "ok existing output adopted (no stamp yet; --force $s to redo)"; return
    fi
    if ! "$@"; then echo "run no output yet"; else echo "run inputs changed (key $have -> $k)"; fi
}
nonempty() { [ -d "$1" ] && [ -n "$(ls -A "$1" 2>/dev/null | head -n 1)" ]; }
key_generate() { echo "$dump_id-$(hash_tree mkwr/recomp)"; }
key_spec() { hash_tree mkwr/sm86/spec; }
key_shaders() {
    local spec=; [ -f "$W/mkwr/sm86/instructions.json" ] && spec=$(shasum -a 256 "$W/mkwr/sm86/instructions.json" | cut -c1-12)
    echo "$dump_id-$(hash_tree mkwr/sm86/translate mkwr/sm86/decode mkwr/tools/shaders/extract.py mkwr/tools/shaders/translate.py)-$spec"
}
key_art() { echo "$dump_id-$(hash_tree tools/ps5/make-art.sh tools/ps5/make_art.py)"; }
key_textures() {   # the baker and everything it decodes or encodes with (a change re-bakes from the start)
    echo "$dump_id-$(hash_tree tools/ps5/bake-textures.sh tools/ps5/bake-textures.c tools/ps5/bake-textures-bc.cpp \
        mkwr/runtime/gfx/vk/tex/vk_texbake.h mkwr/runtime/gfx/nvn/tex/nvn_tex.c mkwr/runtime/gfx/nvn/tex/tex_deswizzle.c \
        mkwr/runtime/gfx/nvn/tex/tex_astc.c mkwr/runtime/third_party/bc7enc)"
}
title_id="" content_id=""
read_param() { read -r title_id content_id < <(param "$ROOT/titles/mkw/param.json"); }
pkg_ids() {   # the package's title and content id: the built title's, or --title-id's (make-pkg.sh rewrites param.json)
    local t=${pkg_id:-$title_id}
    echo "$t ${content_id:0:7}$t${content_id:16}"
}
image_path() {
    local t c; read -r t c < <(pkg_ids)
    case "$format" in pkg) echo "$out/$c.pkg" ;; ffpkg) echo "$out/$t.ffpkg" ;; exfat) echo "$out/$t.exfat" ;; esac
}
seed_key() {   # the seed the package would ship (none when missing or stale)
    if "$ROOT/tools/ps5/pipeline-seed.sh" check "$W/mkwr/pipelines" >/dev/null 2>&1; then
        shasum -a 256 "$W/mkwr/pipelines/pipeline-cache.seed.txt" | cut -c1-8
    else
        echo none
    fi
}
pipelines_status() {   # the offline bake when there are keys (D-102), else what a harvested seed gives
    local msg st=0
    msg=$("$ROOT/tools/ps5/bake-pipelines.sh" --status 2>/dev/null) || msg="run bake status unknown"
    case "$msg" in ok*|run*) echo "$msg"; return ;; esac
    msg=$("$ROOT/tools/ps5/pipeline-seed.sh" check "$W/mkwr/pipelines" 2>&1) || st=$?
    case $st in
    0) echo "ok shipped: $msg" ;;
    3) echo "ok NOT shipped, $msg (tools/ps5/harvest-pipelines.sh on a console running this build)" ;;
    4) echo "ok none: pipelines compile at first use on the console (tools/ps5/harvest-pipelines.sh, docs/BUILD.md)" ;;
    *) echo "ok NOT shipped: $msg" ;;
    esac
}
texbake_file() {   # texbake.pak in the package: the full layout with --with-textures (the split layout's goes to data/)
    [ "$with_textures" = 1 ] && [ "$layout" = full ] && echo "$W/texbake/texbake.pak" || true
}
key_package() {
    local t="$TITLE_DIR/$title_id"
    echo "$dump_id-$format-$layout-$( (cd "$t" && find . -type f -exec stat -f '%N %z %m' {} + 2>/dev/null | LC_ALL=C sort) |
        shasum -a 256 | cut -c1-12)-$(hash_tree tools/ps5/make-pkg.sh)-$( [ "$layout" = full ] && stamp_get shaders | cut -c1-40)-seed$(seed_key)-$(hash_tree tools/ps5/pack-spirv.py)-${pkg_id:-same}-tex$( [ -n "$(texbake_file)" ] && stamp_get textures | cut -c1-12)"
}
deps_ok() {
    local f
    for f in "$W/ps5-deps/prefix/lib/libzstd.a" "$W/ps5-deps/prefix/lib/libxxhash.a" "$W/ps5-deps/prefix/lib/libopus.a" \
        "$W/ps5-deps/prefix/lib/libvpx.a" "$W/mkwr/vma/vk_mem_alloc.h" "$W/vk-include/vulkan/vulkan.h"; do
        [ -f "$f" ] || { echo "run missing $f"; return; }
    done
    echo "ok libraries and headers present"
}
container_status() {
    if ! colima_up; then
        [ "$dry" = 1 ] && { echo "ok not checked: Colima is stopped (started when a stage needs it)"; return; }
        colima start --memory 4 >/dev/null 2>&1 || { echo "run Colima does not start"; return; }
    fi
    docker image inspect "$MKW_IMAGE" >/dev/null 2>&1 || { echo "run no image $MKW_IMAGE"; return; }
    docker run --rm -v "$MKW_VOLUME:/work" "$MKW_IMAGE" test -f \
        /work/PS5_Vulkan/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a 2>/dev/null ||
        { echo "run no RADV archive in volume $MKW_VOLUME"; return; }
    echo "ok image $MKW_IMAGE and the RADV archive present"
}
title_status() {
    local eboot="$TITLE_DIR/$title_id/eboot.bin" n
    [ -f "$eboot" ] || { echo "run no $eboot"; return; }
    [ -f "$OBJ/build.ninja" ] || { echo "run no $OBJ/build.ninja (never compiled)"; return; }
    n=$(newer_than "$OBJ/build.ninja" "$M/runtime" "$M/tools/build"); [ -z "$n" ] || { echo "run $n changed"; return; }
    if ! ninja -f "$OBJ/build.ninja" -n 2>/dev/null | grep -q 'no work to do'; then
        echo "run objects out of date (ninja)"; return
    fi
    n=$(newer_than "$eboot" "$OBJ/link.txt" "$W/ps5-deps/prefix/lib" "$W/mkwr/art" "$ROOT/titles/mkw/param.json" \
        "$ROOT/tools/ps5/build-mkwr.sh" "$ROOT/tools/ps5/pad_art.swift")
    [ -z "$n" ] || { echo "run $n is newer than the eboot"; return; }
    n=$(find "$OBJ" -name '*.o' -newer "$eboot" 2>/dev/null | head -n 1)
    [ -z "$n" ] || { echo "run $n is newer than the eboot"; return; }
    echo "ok eboot newer than every object and input"
}
pkgtools_status() {
    if [ "$format" = pkg ]; then
        local d="${MKW_FPKG_BIN:-$W/tools/ps5upload-fpkg/bin}"
        [ -x "$d/fpkg_build" ] && [ -x "$d/fpkg_verify" ] && [ -x "$d/tree_extract" ] && { echo "ok $d"; return; }
        echo "run no fpkg tools in $d"
    else
        local t="${MKW_UFS2TOOL:-$W/tools/UFS2Tool-bin/ufs2tool}"
        [ -x "$t" ] && { echo "ok $t"; return; }
        echo "run no $t"
    fi
}
status() {
    case "$1" in
    dump) echo "run always (cached by dump.py)" ;;
    pydeps) if [ -d "$M/.venv" ] && [ -z "$(find "$M/uv.lock" "$M/pyproject.toml" -newer "$M/.venv" 2>/dev/null)" ]; then
                echo "ok $M/.venv"; else echo "run no environment or lock changed"; fi ;;
    generate) keyed generate "$(key_generate)" nonempty "$W/mkwr/generated" ;;
    spec) keyed spec "$(key_spec)" test -s "$W/mkwr/sm86/instructions.json" ;;
    shaders) keyed shaders "$(key_shaders)" nonempty "$W/mkwr/spirv" ;;
    container) container_status ;;
    deps) deps_ok ;;
    art) keyed art "$(key_art)" test -f "$W/mkwr/art/icon0.png" ;;
    title) title_status ;;
    pipelines) pipelines_status ;;
    pkgtools) pkgtools_status ;;
    package) keyed package "$(key_package)" test -f "$(image_path)" ;;
    data) keyed data "$dump_id-$(stamp_get shaders | cut -c1-40)" test -f "$out/data/romfs.img" ;;
    textures) keyed textures "$(key_textures)" test -f "$W/texbake/texbake.pak" ;;
    esac
}

# ---- running a stage
run_stage() {
    case "$1" in
    dump) ;;   # done before the plan (its result keys the others)
    pydeps) (cd "$M" && uv sync --frozen) ;;
    generate)
        (cd "$M" && uv run python recomp/gen.py --exefs "$dump_root/base/exefs" --out "$W/mkwr/generated" \
            --jobs "$jobs" --patches recomp/patches-mkw.txt) ;;
    spec)
        colima_up || colima start --memory 4
        mkdir -p "$W/mkwr/sm86" "$W/mkwr/nvidia"
        # CUDA 12.8's nvdisasm is x86-64 Linux only: spec.py runs it under emulation (D-054, D-055). NVIDIA's tools stay
        # in the work dir, never distributed.
        docker run --rm --platform linux/amd64 -v "$M:/src:ro" -v "$W/mkwr:/out" -w /src python:3.14-slim bash -euo pipefail -c '
            apt-get update -qq && apt-get install -y -qq --no-install-recommends gcc libc6-dev xz-utils >/dev/null
            python sm86/spec/spec.py --out /out/sm86 --cache /out/nvidia' ;;
    shaders)
        local val=(); command -v spirv-val >/dev/null || val=(--no-validate)
        (cd "$M" && uv run tools/shaders/extract.py --romfs "$dump_root/base/romfs" --exefs "$dump_root/base/exefs" \
            --out "$W/mkwr/shaders" &&
         uv run tools/shaders/translate.py --shaders "$W/mkwr/shaders" --out "$W/mkwr/spirv" \
            --spec "$W/mkwr/sm86/instructions.json" --jobs "$shader_jobs" --progress ${val[@]+"${val[@]}"}) ;;
    container) "$ROOT/tools/ps5/container-setup.sh" ;;
    deps)
        "$ROOT/tools/ps5/deps-mkwr.sh"
        if [ ! -f "$W/mkwr/vma/vk_mem_alloc.h" ]; then   # VMA 3.4.0 (MIT), as mkwr/tools/build/README.md fetches it
            mkdir -p "$W/mkwr/vma"
            curl -sSfL -o "$W/mkwr/vma/vk_mem_alloc.h" \
                https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/v3.4.0/include/vk_mem_alloc.h
        fi
        if [ ! -f "$W/vk-include/vulkan/vulkan.h" ]; then   # Vulkan-Headers 1.4.357 (Apache-2.0 OR MIT)
            local t; t=$(mktemp -d "$W/vkh.XXXXXX")
            curl -sSfL https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.357.tar.gz | tar -xz -C "$t"
            mkdir -p "$W/vk-include"; cp -R "$t"/Vulkan-Headers-1.4.357/include/. "$W/vk-include/"; rm -rf "$t"
        fi ;;
    art) "$ROOT/tools/ps5/make-art.sh" ;;
    title) "$ROOT/tools/ps5/build-mkwr.sh" --jobs "$jobs" ;;
    pipelines)   # a failed bake leaves the seed there was (shipped only if current): the package does not wait on it
        "$ROOT/tools/ps5/bake-pipelines.sh" || echo "build-ps5-pkg: pipeline bake failed; $("$ROOT/tools/ps5/pipeline-seed.sh" check "$W/mkwr/pipelines" || true)" ;;
    pkgtools) "$ROOT/tools/ps5/setup-pkgtool.sh" "$format" ;;
    package)
        local tex; tex=$(texbake_file)
        "$ROOT/tools/ps5/make-pkg.sh" --format "$format" --layout "$layout" --out "$out" \
            --exefs "$dump_root/base/exefs" --romfs "$dump_root/base/romfs" --spirv "$W/mkwr/spirv" \
            ${pkg_id:+--title-id "$pkg_id"} ${tex:+--texbake "$tex"} ;;
    data)
        local rt="$ROOT/build/tools/romfstest" d="$out/data"
        [ -x "$rt" ] || { cmake -S "$ROOT" -B "$ROOT/build" -G Ninja >/dev/null && ninja -C "$ROOT/build" romfstest; }
        mkdir -p "$d"; rm -rf "$d/spirv" "$d/romfs.img.part"
        "$rt" --image "$dump_root/base/romfs" > "$d/romfs.img.part"
        [ "$(stat -f %z "$d/romfs.img.part")" = "$("$rt" --size "$dump_root/base/romfs")" ] || die "romfs.img came out short"
        mv "$d/romfs.img.part" "$d/romfs.img"
        mkdir -p "$d/spirv"   # APFS clones: no new disk for the shaders
        (cd "$W/mkwr/spirv" && find . -maxdepth 1 \( -name '*.spv' -o -name '*.res.json' \) -print0 |
            xargs -0 -n 2000 sh -c 'cp -c "$@" "$0" 2>/dev/null || cp "$@" "$0"' "$d/spirv") ;;
    textures)
        # A pack started with other baker sources is made again from the start; one of the same sources goes on.
        local t="$W/texbake" k; k=$(key_textures)
        mkdir -p "$t"
        if [ "$(cat "$t/texbake.key" 2>/dev/null)" != "$k" ]; then rm -f "$t/texbake.pak" "$t/texbake.pak.done"; echo "$k" > "$t/texbake.key"; fi
        "$ROOT/tools/ps5/bake-textures.sh" bake --romfs "$dump_root/base/romfs" --out "$t/texbake.pak"
        "$ROOT/tools/ps5/bake-textures.sh" verify --out "$t/texbake.pak"
        if [ "$layout" = split ]; then   # an APFS clone beside romfs.img: no new disk
            mkdir -p "$out/data"; rm -f "$out/data/texbake.pak"
            cp -c "$t/texbake.pak" "$out/data/texbake.pak" 2>/dev/null || cp "$t/texbake.pak" "$out/data/texbake.pak"
        fi ;;
    esac
}
key_after() {   # the key a stage leaves behind once it ran
    case "$1" in
    generate) key_generate ;; spec) key_spec ;; shaders) key_shaders ;; art) key_art ;; package) key_package ;;
    data) echo "$dump_id-$(stamp_get shaders | cut -c1-40)" ;;
    textures) key_textures ;;
    esac
}
builds() { case "$1" in dump|pydeps) return 1 ;; esac; return 0; }   # stages that take MKW_BUILD_LOCK

# ---- --doctor
doctor() {
    local t v ok=1
    say "build-ps5-pkg doctor ($(sw_vers -productName 2>/dev/null) $(sw_vers -productVersion 2>/dev/null), $(uname -m), ${mem_gib} GiB RAM)"
    say "tools:"
    for t in python3 uv git curl make ninja glslc spirv-val magick xcrun colima docker cargo dotnet cmake 7zz \
             hdiutil newfs_exfat sips; do
        if command -v "$t" >/dev/null 2>&1; then
            v=$("$t" --version 2>/dev/null | head -n 1 | cut -c1-60 || true)
            printf '  %-12s ok       %s\n' "$t" "${v:-$(command -v "$t")}"
        else
            case "$t" in
            dotnet) printf '  %-12s missing  (only --format ffpkg; setup-pkgtool.sh installs a user-local one)\n' "$t" ;;
            cargo) printf '  %-12s missing  needed for --format pkg (rustup.rs)\n' "$t"; ok=0 ;;
            7zz|spirv-val|cmake) printf '  %-12s missing  (optional)\n' "$t" ;;
            *) printf '  %-12s missing\n' "$t"; ok=0 ;;
            esac
        fi
    done
    say "configuration (config/local.env):"
    for v in PS5_PAYLOAD_SDK PS5_LLVM_BIN PS5_VULKAN_DIR PS5_MESA_DIR PS5_SDK_FORK_DIR MKW_DUMP_DIR MKW_WORK_DIR; do
        eval "t=\${$v:-}"
        if [ -n "$t" ] && [ -e "$t" ]; then printf '  %-16s ok       %s\n' "$v" "$t"
        else printf '  %-16s MISSING  %s\n' "$v" "${t:-unset}"; ok=0; fi
    done
    [ -x "${PS5_LLVM_BIN:-/nonexistent}/clang" ] || { say "  PS5_LLVM_BIN has no clang"; ok=0; }
    if [ -d "$W" ]; then say "work dir: $W, $(df -h "$W" | awk 'NR == 2 {print $4}') free"; fi
    if colima_up; then say "colima: running"; else say "colima: stopped (started when needed)"; fi
    [ "$mem_gib" -ge 8 ] || say "warning: under 8 GiB of RAM: the compile and the shader translation may run out of memory"
    say "stages and their state: build-ps5-pkg.sh --dry-run"
    [ "$ok" = 1 ] && say "doctor: everything needed is there" || say "doctor: something is missing (above)"
}

# ---- --clean
do_clean() {
    [ -d "$B" ] || { say "nothing to clean in $B"; }
    if [ -d "$B/lock" ]; then local pid; pid=$(cat "$B/lock/pid" 2>/dev/null || true)
        [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null && die "a build (pid $pid) is running"; fi
    local p list="$B/logs $B/stamps $B/unpack $B/romfs-extracted $B/romfs-extracted.part $B/romfs-extracted.source $B/dump $B/dump.json $B/dump.env"
    if [ "$clean" = all ]; then
        list="$list $B/out $W/mkwr/generated $W/mkwr/shaders $W/mkwr/spirv $W/mkwr/sm86 $W/mkwr/nvidia $W/mkwr/art"
        list="$list $W/mkwr/ps5-title $W/mkwr/padart-out $OBJ $W/ps5-deps $W/tools"
        if [ "$yes" = 0 ]; then
            say "--clean all removes (hours of work to make again; add --yes):"
            for p in $list; do [ -e "$p" ] && say "  $p ($(du -sh "$p" 2>/dev/null | cut -f1))"; done
            say "  (the Colima image and volume stay: docker image rm $MKW_IMAGE; docker volume rm $MKW_VOLUME)"
            return
        fi
    fi
    for p in $list; do [ -e "$p" ] || [ -L "$p" ] || continue; say "removing $p"; rm -rf "$p"; done
}

[ "$doctor" = 1 ] && { doctor; exit 0; }
[ -n "$clean" ] && { do_clean; exit 0; }

# ---- the run
[ ${#dumps[@]} -gt 0 ] || { [ -n "${MKW_DUMP_DIR:-}" ] || die "no dump given and no MKW_DUMP_DIR"; dumps=("$MKW_DUMP_DIR"); }
mkdir -p "$LOGS"
[ "$dry" = 1 ] || { own_lock; trap release EXIT INT TERM; }
read_param
say "build-ps5-pkg: $format, $layout layout, work dir $W"

# Stage 1, the dump: always first, its identity keys the rest.
t0=$(date +%s)
log="$LOGS/01-dump.log"
say "[1/$NST] dump       checking ${dumps[*]}"
if ! python3 -I "$HERE/dump.py" prepare --work "$B" "${dumps[@]}" > "$B/dump.env" 2> "$log"; then
    sed 's/^/    /' "$log" >&2; die "the dump is not usable (log: $log)"
fi
while IFS='=' read -r k v; do
    case "$k" in DUMP_ROOT) dump_root=$v ;; DUMP_DUMP_ID) dump_id=$v ;; DUMP_MAIN_BUILD_ID) bid=$v ;; DUMP_ROMFS_FILES) nrom=$v ;; esac
done < "$B/dump.env"
export MKW_DUMP_DIR="$dump_root"
say "               ok  Mario Kart World 1.0.0 (build id ${bid:0:16}), $nrom RomFS files, id $dump_id, as $dump_root/base"

# The plan: every stage's state now (later stages are checked again just before they run).
i=1 plan_run="" need=0
for s in $STAGES; do
    [ "$s" = dump ] && continue
    i=$((i + 1))
    if ! enabled "$s"; then continue; fi
    if has "$skip" "$s"; then st="ok skipped (--skip)"
    elif has "$force" "$s"; then st="run forced (--force)"
    elif [ "$dry" = 0 ] && { [ "$s" = title ] || [ "$s" = package ]; }; then take_shared; st=$(status "$s"); drop_shared
    else st=$(status "$s"); fi
    if [ "${st%% *}" = run ]; then
        plan_run="$plan_run $s"
        # the package (and a full layout's romfs.img) is written to --out: counted there when --out is another drive
        # (make-pkg.sh checks that drive itself), not in the work dir
        if [ "$s" = package ] && [ -n "${out:-}" ] && [ "$(df -P "$(dirname "$out/x")" 2>/dev/null | awk 'NR == 2 {print $1}')" != \
             "$(df -P "$W" 2>/dev/null | awk 'NR == 2 {print $1}')" ]; then :
        else need=$((need + $(disk_of "$s"))); fi
    fi
    [ "$dry" = 1 ] && printf "[%d/$NST] %-10s %s: %s\n" "$i" "$s" "$( [ "${st%% *}" = ok ] && echo "up to date" || echo "would run, $(time_of "$s"), ~$(disk_of "$s") MiB")" "${st#* }"
done

# Preflight: tools for what will run, disk, memory.
missing=""
for s in $plan_run; do for t in $(tools_of "$s"); do command -v "$t" >/dev/null 2>&1 || missing="$missing $t($s)"; done; done
case " $plan_run " in *" title "*|*" deps "*)
    [ -d "${PS5_PAYLOAD_SDK:-/nonexistent}" ] || missing="$missing PS5_PAYLOAD_SDK(title)" ;; esac
case " $plan_run " in *" container "*)
    for v in PS5_VULKAN_DIR PS5_MESA_DIR PS5_SDK_FORK_DIR; do eval "t=\${$v:-}"; [ -d "$t" ] || missing="$missing $v(container)"; done ;; esac
mkdir -p "$W"
free=$(( $(df -k "$W" | awk 'NR == 2 {print $4}') / 1024 ))
[ "$dry" = 1 ] && {
    say "plan: ${plan_run:- nothing to run}; new disk ~$need MiB in $W ($free MiB free); RAM ${mem_gib} GiB, $jobs compile jobs"
    [ -z "$missing" ] || say "missing for this plan:$missing"
    say "package: $(image_path)"
    say "dry run: nothing changed"; exit 0; }
[ -z "$missing" ] || die "missing for the stages to run:$missing (build-ps5-pkg.sh --doctor)"
[ "$free" -gt $((need + 2048)) ] || die "needs ~$((need / 1024 + 2)) GiB free in $W for${plan_run}, has $((free / 1024)) GiB"
[ "$mem_gib" -ge 8 ] || say "warning: ${mem_gib} GiB of RAM: expect the compile and the shader translation to struggle"
say "               preflight ok: to run:${plan_run:- nothing}; ~$need MiB new, $free MiB free"

i=1
for s in $STAGES; do
    [ "$s" = dump ] && continue
    i=$((i + 1))
    enabled "$s" || continue
    log="$LOGS/$(printf '%02d' "$i")-$s.log"
    if has "$skip" "$s"; then printf "[%d/$NST] %-10s skipped (--skip)\n" "$i" "$s"; continue; fi
    builds "$s" && take_shared
    if has "$force" "$s"; then st="run forced"; else st=$(status "$s"); fi
    if [ "${st%% *}" = ok ]; then
        drop_shared
        printf "[%d/$NST] %-10s up to date (%s)\n" "$i" "$s" "${st#* }"; continue
    fi
    printf "[%d/$NST] %-10s running: %s; %s; log %s\n" "$i" "$s" "${st#* }" "$(time_of "$s")" "$log"
    t0=$(date +%s)
    # Not inside "if": bash ignores set -e in a condition, even in a subshell that sets it again.
    set +e
    ( set -e; run_stage "$s" ) 2>&1 | while IFS= read -r line; do printf '%s %s\n' "$(date +%H:%M:%S)" "$line"; done > "$log"
    rc=${PIPESTATUS[0]}
    set -e
    if [ "$rc" != 0 ]; then
        drop_shared
        say "    last lines of $log:"; tail -n 15 "$log" | sed 's/^/    /' >&2
        die "stage $s failed after $(fmt_time $(($(date +%s) - t0))) (log: $log)"
    fi
    k=$(key_after "$s"); [ -z "$k" ] || stamp_put "$s" "$k"
    drop_shared
    printf '               done in %s\n' "$(fmt_time $(($(date +%s) - t0)))"
done

# ---- summary
img=$(image_path)
[ -f "$img" ] || die "no package at $img"
sha=$(cut -d' ' -f1 "$img.sha256" 2>/dev/null || shasum -a 256 "$img" | cut -d' ' -f1)
size=$(stat -f %z "$img")
say ""
say "PS5 package ready"
say "  file    $img"
say "  size    $size bytes ($(( (size + 1048575) / 1048576 )) MiB)"
say "  sha256  $sha"
read -r pid pcid < <(pkg_ids)
pdata=/data/mkw/game; [ "$pid" = PPSA99203 ] || pdata=/data/mkw/$pid
say "  title   $pid ($pcid), $layout layout"
[ "$with_data" = 1 ] && [ "$layout" = split ] && say "  data    $out/data (romfs.img + spirv/ for /data/mkw/game)"
[ "$with_textures" = 1 ] && [ "$layout" = split ] && say "  textures $W/texbake/texbake.pak (to /data/mkw/game beside romfs.img; MKW_TEX_BAKED=1 in env.txt)"
[ "$layout" = full ] && say "  holds   everything the title reads: install it and start it, nothing to copy (one install)"
say ""
say "Install (docs/BUILD.md; the console steps are UNVERIFIED on a fresh console):"
if [ "$layout" = split ]; then
    say "  1. Console data folder /data/mkw/game must hold romfs.img and spirv/ (once per game version):"
    if [ "$with_data" = 1 ]; then say "     copy $out/data/* there (FTP or USB)."
    else say "     rerun with --with-data to make them here, or move an existing /data/homebrew/PPSA99203/game there."; fi
fi
case "$format" in
pkg) say "  2. Copy the .pkg to the console (/data/pkg/ or a USB drive), check its sha256, install it with etaHEN's"
     say "     package installer (or Debug Settings > Game > Package Installer); kstuff must be running." ;;
*)   say "  2. Copy $(basename "$img") to /data/homebrew/ (or a USB drive's homebrew/); ShadowMountPlus registers it." ;;
esac
tp="$TITLE_DIR/$title_id/sce_sys/param.json"; [ -f "$tp" ] || tp="$ROOT/titles/mkw/param.json"
say "  3. Start \"$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1]))["localizedParameters"]["en-US"]["titleName"])' "$tp")\" from the home screen."
say "  Saves and settings: $pdata/profile and $pdata/mkw.ini on the console (the title makes the folder; kept across"
say "  reinstalls and updates). A missing file is shown on the screen at start, not a crash."
