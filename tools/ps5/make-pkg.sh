#!/usr/bin/env bash
# Package the built title (tools/ps5/build-mkwr.sh) as one image file that ShadowMountPlus mounts and registers on the
# PS5 home screen, instead of FTPing the title folder file by file (docs/PS5_PKG.md). The image holds what game-derived
# data the chosen layout puts in it, so it is written only under $MKW_WORK_DIR, never in the repository.
#
#   tools/ps5/make-pkg.sh [--layout split|full] [--format exfat|ffpkg|pkg] [--title DIR] [--out DIR]
#                         [--exefs DIR] [--spirv DIR] [--romfs DIR | --romfs-img FILE]
#                         [--icon0 PNG] [--pic0 PNG] [--data-dir /data/...] [--cluster BYTES] [--dry-run]
#                         [--pipelines DIR | --no-pipelines] [--title-id PPSAnnnnn [--title-name NAME]]
#                         [--romfs-cache FILE] [--spirv-pak FILE] [--texbake FILE]
#
# One install (D-106): `--format pkg --layout full` is one fake package that holds everything the title reads; the
# console needs nothing else (no FTP, no folders made by hand): the title makes its writable folder itself.
# The pipeline cache seed (D-102, tools/ps5/harvest-pipelines.sh; default $MKW_WORK_DIR/mkwr/pipelines) goes in
# game/pipeline-cache.seed.* when tools/ps5/pipeline-seed.sh check finds it made by the RADV this title links; a stale
# one is left out (the title then compiles its pipelines at first use, as without a seed).
# Layouts (what goes in the image's game/ folder; the title's packaged mode, ps5_sys.c layout(), finds the rest in the
# data folder on the console, /data/mkw/game by default, where it also writes its profile, mkw.ini, logs and caches):
#   split (default)  eboot.bin, sce_sys, sce_module, game/exefs, game/packaged.txt: ~0.3 GB. romfs.img (23 GB) and
#                    spirv/ stay in the data folder on the console and are uploaded once.
#   full             also game/romfs.img (from the dump by build/tools/romfstest, or --romfs-img), game/spirv.pak
#                    (the prepared shaders in one file, tools/ps5/pack-spirv.py, cached in $MKW_WORK_DIR/mkwr/spirv.pak
#                    or --spirv-pak) and, with --texbake, game/texbake.pak: one ~23.5 GB file, everything read-only.
#                    A .pkg is built from a tree of symbolic links (no staged copy); its romfs.img must exist as a
#                    file once: --romfs-img, else written to --romfs-cache (default <out>/romfs.img, kept and reused
#                    while the dump's RomFS is unchanged). Put --out on a drive with ~50 GB free (the package and
#                    romfs.img), e.g. --out /Volumes/<drive>/mkw.
# --title-id PPSA99204 makes the package a second title beside the development folder title PPSA99203 (param.json's
# titleId, contentId and conceptId rewritten in the package, the name + " (pkg)" unless --title-name; its data folder
# /data/mkw/<TITLE_ID> unless --data-dir), so both can be installed at once.
# Formats:
#   exfat (default)  a raw exFAT image made with macOS's own tools (mkfile, hdiutil, newfs_exfat, diskutil):
#                    <out>/<TITLE_ID>.exfat
#   ffpkg            a UFS2 image (ShadowMountPlus's preferred format) made by UFS2Tool (tools/ps5/setup-pkgtool.sh
#                    ffpkg, or MKW_UFS2TOOL naming another runner). <out>/<TITLE_ID>.ffpkg
#   pkg              a fake PS5 package (fPKG: finalized debug image, license-free) for etaHEN / Debug Settings'
#                    package installer, made by ps5upload's fpkg crate (tools/ps5/setup-pkgtool.sh pkg, or
#                    MKW_FPKG_BIN naming the folder with fpkg_build, fpkg_verify and tree_extract), then verified
#                    and extracted again to check it (files over 16 MiB through named pipes, hashed on the way: no
#                    second copy on disk). <out>/<CONTENT_ID>.pkg
set -euo pipefail
. "$(dirname "$0")/env.sh"

layout=split format=exfat dry=0 cluster=""
title="$MKW_WORK_DIR/mkwr/ps5-title/PPSA99203"
out="$MKW_WORK_DIR/mkwr/pkg"
exefs="$MKW_DUMP_DIR/base/exefs"
spirv="$MKW_WORK_DIR/mkwr/spirv"
romfs="$MKW_DUMP_DIR/base/romfs"
romfs_img=""
icon0="${MKW_PKG_ICON0:-}" pic0="${MKW_PKG_PIC0:-}"
data_dir=""
pipes="$MKW_WORK_DIR/mkwr/pipelines"
new_id="" new_name="" romfs_cache="" spirv_pak="" texbake=""
while [ $# -gt 0 ]; do
    case "$1" in
    --layout) layout="$2"; shift ;;
    --format) format="$2"; shift ;;
    --title) title="$2"; shift ;;
    --out) out="$2"; shift ;;
    --exefs) exefs="$2"; shift ;;
    --spirv) spirv="$2"; shift ;;
    --romfs) romfs="$2"; shift ;;
    --romfs-img) romfs_img="$2"; shift ;;
    --icon0) icon0="$2"; shift ;;
    --pic0) pic0="$2"; shift ;;
    --data-dir) data_dir="$2"; shift ;;
    --cluster) cluster="$2"; shift ;;
    --pipelines) pipes="$2"; shift ;;
    --no-pipelines) pipes="" ;;
    --title-id) new_id="$2"; shift ;;
    --title-name) new_name="$2"; shift ;;
    --romfs-cache) romfs_cache="$2"; shift ;;
    --spirv-pak) spirv_pak="$2"; shift ;;
    --texbake) texbake="$2"; shift ;;
    --dry-run) dry=1 ;;
    -h|--help) sed -n '2,/^set -euo/p' "$0" | sed '$d'; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
die() { echo "make-pkg: $*" >&2; exit 1; }
case "$layout" in split|full) ;; *) die "--layout must be split or full" ;; esac
case "$format" in exfat|ffpkg|pkg) ;; *) die "--format must be exfat, ffpkg or pkg" ;; esac
[ -z "$new_id" ] || [[ "$new_id" =~ ^PPSA[0-9]{5}$ ]] || die "--title-id must be PPSAnnnnn"
[ -z "$texbake" ] || [ "$layout" = full ] || die "--texbake is for the full layout (split: copy texbake.pak to the data folder)"

# Never inside the repository: the image holds the eboot (the game's code, lifted) and, by layout, the game's files.
mkdir -p "$out"
out=$(cd "$out" && pwd -P)
case "$out/" in "$(cd "$MKW_ROOT" && pwd -P)/"*) die "output $out is inside the repository; use \$MKW_WORK_DIR" ;; esac

# ---- the title folder and its param.json
[ -f "$title/eboot.bin" ] || die "no $title/eboot.bin: run tools/ps5/build-mkwr.sh first"
[ -f "$title/sce_sys/param.json" ] || die "no $title/sce_sys/param.json"
[ -f "$title/sce_module/libc.prx" ] || die "no $title/sce_module/libc.prx"
read -r title_id content_id version < <(python3 -I - "$title/sce_sys/param.json" <<'PY'
import json, re, sys
p = json.load(open(sys.argv[1], encoding="utf-8"))
tid, cid, ver = p.get("titleId", ""), p.get("contentId", ""), p.get("contentVersion", "")
if not re.fullmatch(r"PPSA\d{5}", tid): sys.exit(f"param.json: titleId {tid!r} is not PPSAnnnnn")
if not re.fullmatch(r"[A-Z]{2}\d{4}-PPSA\d{5}_00-[A-Z0-9]{16}", cid): sys.exit(f"param.json: contentId {cid!r} malformed")
if cid[7:16] != tid: sys.exit(f"param.json: contentId {cid} does not carry titleId {tid}")
if not re.fullmatch(r"\d\d\.\d\d\d\.\d\d\d", ver): sys.exit(f"param.json: contentVersion {ver!r} is not NN.NNN.NNN")
if not p.get("localizedParameters", {}).get("en-US", {}).get("titleName"): sys.exit("param.json: no en-US titleName")
print(tid, cid, ver)
PY
) || die "param.json check failed"
param_rewrite=""   # --title-id: param.json as the package carries it, written into the tree (fill)
if [ -n "$new_id" ] && [ "$new_id" != "$title_id" ]; then
    content_id="${content_id:0:7}$new_id${content_id:16}"
    title_id=$new_id
fi
case "$data_dir" in
"") [ "$title_id" = PPSA99203 ] && data_dir=/data/mkw/game || data_dir=/data/mkw/$title_id ;;
/data/*) ;;
*) die "--data-dir must be under /data (the console's writable area)" ;;
esac

# ---- the package tools (docs/PS5_PKG.md, "A real .pkg")
if [ "$format" = pkg ]; then
    fpkg="${MKW_FPKG_BIN:-$MKW_WORK_DIR/tools/ps5upload-fpkg/bin}"
    for t in fpkg_build fpkg_verify tree_extract; do
        [ -x "$fpkg/$t" ] || die "no $fpkg/$t: run tools/ps5/setup-pkgtool.sh pkg (docs/PS5_PKG.md)"
    done
fi

# ---- what goes in
[ -f "$exefs/main" ] && [ -f "$exefs/main.npdm" ] || die "no game exefs at $exefs (MKW_DUMP_DIR/base/exefs)"
romfs_size=0
romfs_make=0   # 1: romfs.img written from the dump into $romfs_cache (pkg) or straight into the image (exfat, ffpkg)
if [ "$layout" = full ]; then
    if [ -z "$spirv_pak" ]; then   # the shaders in one file, made again when spirv/ changed (pack-spirv.py's .src)
        [ -d "$spirv" ] && [ -n "$(ls "$spirv" | head -1)" ] || die "no prepared shaders in $spirv"
        spirv_pak="$MKW_WORK_DIR/mkwr/spirv.pak"
        [ "$dry" = 1 ] || python3 -I "$MKW_ROOT/tools/ps5/pack-spirv.py" "$spirv" "$spirv_pak" | sed 's/^/make-pkg: /' \
            || die "pack-spirv.py failed"
    fi
    [ "$dry" = 1 ] || [ -f "$spirv_pak" ] || die "no shader pack $spirv_pak"
    [ -z "$texbake" ] || [ -f "$texbake" ] || die "no $texbake"
    if [ -n "$romfs_img" ]; then
        [ -f "$romfs_img" ] || die "no $romfs_img"
        romfs_size=$(stat -f %z "$romfs_img")
    else
        tool="$MKW_ROOT/build/tools/romfstest"
        [ -x "$tool" ] || die "no $tool (ninja -C build) and no --romfs-img"
        [ -d "$romfs" ] || die "no RomFS at $romfs"
        romfs_size=$("$tool" --size "$romfs" 2>/dev/null)
        romfs_make=1
        if [ "$format" = pkg ]; then   # a file the package's tree links to, kept for the next build
            [ -n "$romfs_cache" ] || romfs_cache="$out/romfs.img"
            if [ -f "$romfs_cache" ] && [ "$(stat -f %z "$romfs_cache")" = "$romfs_size" ] && [ -f "$romfs_cache.ok" ] &&
                [ "$(cat "$romfs_cache.ok")" = "$romfs $romfs_size" ] && [ -z "$(find "$romfs" -newer "$romfs_cache.ok" | head -1)" ]; then
                romfs_make=0
            fi
            romfs_img=$romfs_cache
        fi
    fi
fi

# Art: the other helper's files when titles/mkw/ names them (art.env: MKW_PKG_ICON0=..., MKW_PKG_PIC0=...), then
# the options/environment, then whatever the built title has.
if [ -f "$MKW_ROOT/titles/mkw/art.env" ]; then
    while IFS='=' read -r k v; do   # values may name $MKW_WORK_DIR, nothing else is expanded
        v=${v//\$MKW_WORK_DIR/$MKW_WORK_DIR}; v=${v//\$\{MKW_WORK_DIR\}/$MKW_WORK_DIR}; v=${v%\"}; v=${v#\"}
        case "$k" in
        MKW_PKG_ICON0) [ -n "$icon0" ] || icon0=$v ;;
        MKW_PKG_PIC0) [ -n "$pic0" ] || pic0=$v ;;
        esac
    done < "$MKW_ROOT/titles/mkw/art.env"
fi
[ -n "$icon0" ] || icon0="$title/sce_sys/icon0.png"
[ -n "$pic0" ] || pic0="$title/sce_sys/pic0.png"
art_check() {   # name, file, width, height: missing or off-size art is a warning, not an error
    [ -f "$2" ] || { echo "make-pkg: warning: no $1 ($2): the home screen shows none (icon0 = tile, pic0 = background)" >&2; return; }
    local w h
    w=$(sips -g pixelWidth "$2" 2>/dev/null | awk '/pixelWidth/ {print $2}')
    h=$(sips -g pixelHeight "$2" 2>/dev/null | awk '/pixelHeight/ {print $2}')
    [ "$w" = "$3" ] && [ "$h" = "$4" ] || echo "make-pkg: warning: $1 is ${w}x${h}, PS5 titles use $3x$4 (UNVERIFIED)" >&2
}
art_check icon0.png "$icon0" 512 512
art_check pic0.png "$pic0" 1920 1080

# The image's tree, as (source, destination) pairs; romfs.img is streamed separately.
items=("$title/eboot.bin|eboot.bin" "$title/sce_sys|sce_sys" "$title/sce_module|sce_module" "$exefs|game/exefs")
if [ "$layout" = full ]; then
    [ -f "$spirv_pak" ] && items+=("$spirv_pak|game/spirv.pak")
    [ -n "$texbake" ] && items+=("$texbake|game/texbake.pak")
fi
[ -d "$title/game/padart" ] && items+=("$title/game/padart|game/padart")   # DualSense guide pictures (pad_art.swift)
if [ -n "$pipes" ]; then   # the pipeline cache seed, only for this RADV
    if msg=$(MKW_PIPE_SEED_DIR="$pipes" "$MKW_ROOT/tools/ps5/pipeline-seed.sh" check "$pipes"); then
        for e in bin keys use vsouts txt; do
            [ -f "$pipes/pipeline-cache.seed.$e" ] && items+=("$pipes/pipeline-cache.seed.$e|game/pipeline-cache.seed.$e")
        done
        echo "make-pkg: pipeline cache seed: $msg"
    else
        echo "make-pkg: no pipeline cache seed in the image: $msg" >&2
    fi
fi

# ---- size: every file rounded up to the cluster, the exFAT tables, directory entries, headroom
sizes=$(for it in "${items[@]}"; do find -L "${it%%|*}" -type f -print0 | xargs -0 stat -f %z; done)
nfiles=$(printf '%s\n' "$sizes" | grep -c . || true)
raw=$(printf '%s\n' "$sizes" | awk '{s += $1} END {printf "%d", s}')
raw=$((raw + romfs_size))
nfiles=$((nfiles + (romfs_size > 0 ? 1 : 0) + 2))
if [ -z "$cluster" ]; then   # big files: 64 KiB (ShadowMountPlus's advice); many small ones (shaders): 32 KiB
    cluster=65536
    [ $((raw / nfiles)) -lt 1048576 ] && cluster=32768
fi
data=$(printf '%s\n%s\n' "$sizes" "$romfs_size" | awk -v c="$cluster" '{d += int(($1 + c - 1) / c) * c} END {printf "%d", d}')
ndirs=$(for it in "${items[@]}"; do [ -d "${it%%|*}" ] && find -L "${it%%|*}" -type d; done | grep -c . || true)
ndirs=$((ndirs + 3))
clusters=$((data / cluster))
meta=$((clusters * 4 + clusters / 8 + (nfiles + ndirs) * 512 + ndirs * cluster + 32 * 1048576))
total=$((data + meta))
spare=$((total / 100)); [ $spare -lt $((64 * 1048576)) ] && spare=$((64 * 1048576))
total=$((total + spare))
mib=$(((total + 1048575) / 1048576))

case "$format" in
exfat) image="$out/$title_id.exfat" ;;
ffpkg) image="$out/$title_id.ffpkg" ;;
pkg) image="$out/$content_id.pkg" ;;
esac
printf 'make-pkg: %s %s, %s (content %s, version %s)\n' "$layout" "$format" "$title_id" "$content_id" "$version"
printf 'make-pkg: %d files, %.2f GB raw, %d KiB clusters, image %d MiB -> %s\n' "$nfiles" \
    "$(echo "$raw / 1000000000" | bc -l)" $((cluster / 1024)) "$mib" "$image"
printf 'make-pkg: writable data folder on the console: %s\n' "$data_dir"
[ "$layout" = split ] && printf 'make-pkg: the console needs %s/romfs.img and %s/spirv (docs/PS5_PKG.md)\n' "$data_dir" "$data_dir"
[ "$layout" = full ] && printf 'make-pkg: the console needs nothing else (one install)\n'

# The Mac's free space: the image file is sparse, but its data is real (plus a staging copy for ffpkg; a .pkg is built
# from links, and romfs.img is written once to --romfs-cache when it is not there yet).
need=$((raw + 1073741824)); [ "$format" = ffpkg ] && need=$((need * 2))
free_at() { echo $(($(df -k "$1" | awk 'NR == 2 {print $4}') * 1024)); }
if [ "$format" = pkg ] && [ "$romfs_make" = 1 ]; then
    mkdir -p "$(dirname "$romfs_cache")"
    if [ "$(df -P "$(dirname "$romfs_cache")" | awk 'NR == 2 {print $1}')" = "$(df -P "$out" | awk 'NR == 2 {print $1}')" ]; then
        need=$((need + romfs_size))
    else
        avail=$(free_at "$(dirname "$romfs_cache")")
        [ "$avail" -gt $((romfs_size + 1073741824)) ] || die "romfs.img needs ~$((romfs_size / 1073741824 + 1)) GiB free at $(dirname "$romfs_cache"), $((avail / 1073741824)) GiB there"
    fi
fi
avail=$(free_at "$out")
[ "$avail" -gt "$need" ] || die "needs ~$((need / 1073741824)) GiB free at $out, $((avail / 1073741824)) GiB there (--out on another drive)"
[ "$dry" = 1 ] && { echo "make-pkg: dry run, nothing written"; exit 0; }

# ---- the image's tree: copied without macOS extended attributes (no ._ files on the console)
marker() { printf '%s\n' "$data_dir" > "$1/game/packaged.txt"; }
abspath() { python3 -I -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$1"; }
# param.json as the package carries it: with --title-id, the other id (contentId and conceptId follow) and name.
param_fix() {   # file
    [ "$title_id" = "$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1]))["titleId"])' "$1")" ] && [ -z "$new_name" ] && return
    python3 -I - "$1" "$title_id" "$content_id" "$new_name" <<'PY'
import json, sys
path, tid, cid, name = sys.argv[1:]
p = json.load(open(path, encoding="utf-8"))
loc = p["localizedParameters"]["en-US"]
if p["titleId"] != tid:
    p["titleId"], p["contentId"], p["conceptId"] = tid, cid, tid[4:]
    loc["titleName"] = name or loc["titleName"] + " (pkg)"
elif name:
    loc["titleName"] = name
json.dump(p, open(path, "w", encoding="utf-8"), indent=2, ensure_ascii=False)
PY
}
fill() {   # root [link]: link = a tree of symbolic links to the sources (fpkg_build follows them), not copies
    local root=$1 how=${2:-copy} it src dst
    for it in "${items[@]}"; do
        src=${it%%|*} dst="$root/${it#*|}"
        mkdir -p "$(dirname "$dst")"
        if [ "$how" = link ] && [ "${it#*|}" != sce_sys ]; then ln -s "$(abspath "$src")" "$dst"
        elif [ -d "$src" ]; then mkdir -p "$dst" && cp -RXL "$src"/. "$dst"/; else cp -XL "$src" "$dst"; fi
    done
    [ -f "$icon0" ] && cp -X "$icon0" "$root/sce_sys/icon0.png"
    [ -f "$pic0" ] && cp -X "$pic0" "$root/sce_sys/pic0.png"
    param_fix "$root/sce_sys/param.json"
    marker "$root"
    if [ "$how" = link ] && [ "$romfs_size" -gt 0 ]; then
        if [ "$romfs_make" = 1 ]; then   # once, beside the package (or --romfs-cache); later builds link it again
            echo "make-pkg: writing $romfs_img ($romfs_size bytes) from $romfs"
            rm -f "$romfs_img.ok"
            "$MKW_ROOT/build/tools/romfstest" --image "$romfs" 0 "$romfs_size" 2>/dev/null > "$romfs_img.part"
            [ "$(stat -f %z "$romfs_img.part")" = "$romfs_size" ] || { rm -f "$romfs_img.part"; die "romfs.img came out short"; }
            mv "$romfs_img.part" "$romfs_img"
            echo "$romfs $romfs_size" > "$romfs_img.ok"
        fi
        ln -s "$(abspath "$romfs_img")" "$root/game/romfs.img"
    elif [ "$romfs_size" -gt 0 ]; then
        echo "make-pkg: writing game/romfs.img ($romfs_size bytes)"
        if [ -n "$romfs_img" ]; then cp -X "$romfs_img" "$root/game/romfs.img"
        else "$MKW_ROOT/build/tools/romfstest" --image "$romfs" 0 "$romfs_size" 2>/dev/null > "$root/game/romfs.img"; fi
        [ "$(stat -f %z "$root/game/romfs.img")" = "$romfs_size" ] || die "romfs.img came out short"
    fi
}
# What the image must hold, checked against the source sizes.
verify() {   # root
    local root=$1 got
    [ -f "$root/eboot.bin" ] && [ -f "$root/sce_sys/param.json" ] && [ -f "$root/game/packaged.txt" ] \
        || die "image misses eboot.bin, sce_sys/param.json or game/packaged.txt"
    got=$(find -L "$root" -type f \( -path "$root/eboot.bin" -o -path "$root/sce_module/*" \
        -o -path "$root/game/exefs/*" -o -path "$root/game/spirv/*" -o -path "$root/game/romfs.img" \
        -o -path "$root/game/padart/*" -o -path "$root/game/pipeline-cache.seed.*" -o -path "$root/game/spirv.pak" \
        -o -path "$root/game/texbake.pak" \) -print0 \
        | xargs -0 stat -L -f %z | awk '{s += $1} END {printf "%d", s}')
    local want=$(( raw - $(for f in "$title/sce_sys"/*; do stat -f %z "$f"; done | awk '{s += $1} END {printf "%d", s}') ))
    [ "$got" = "$want" ] || die "image holds $got bytes of title and game files, expected $want"
    local litter
    litter=$(find -L "$root" -name '._*' -o -name '.DS_Store' | head -3)
    [ -z "$litter" ] || die "macOS litter in the image: $litter"
}

rm -f "$image" "$image.sha256"
if [ "$format" = exfat ]; then
    for t in mkfile hdiutil newfs_exfat diskutil; do command -v $t >/dev/null || die "missing $t (macOS)"; done
    mnt=$(mktemp -d "${TMPDIR:-/tmp}/mkw-pkg.XXXXXX")
    dev=""
    cleanup() {   # a failed run leaves no half-made image behind
        [ -n "$dev" ] && { diskutil unmount force "$dev" >/dev/null 2>&1 || true; hdiutil detach "$dev" >/dev/null 2>&1 || true
            rm -f "$image"; }
        rmdir "$mnt" 2>/dev/null || true
    }
    trap cleanup EXIT INT TERM
    mkfile -n "${mib}m" "$image"
    dev=$(hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount "$image" 2>/dev/null | awk 'NR == 1 {print $1}')
    [ -n "$dev" ] || die "hdiutil attach gave no device"
    # A whole-device exFAT, no partition table (what ShadowMountPlus's own image makers produce).
    newfs_exfat -b "$cluster" -v "$title_id" "$dev" >/dev/null
    diskutil mount -mountPoint "$mnt" "$dev" >/dev/null
    touch "$mnt/.metadata_never_index"   # keep Spotlight and fseventsd out of the image
    mkdir -p "$mnt/.fseventsd" && touch "$mnt/.fseventsd/no_log"
    fill "$mnt"
    find "$mnt" -name '._*' -delete
    rm -rf "$mnt/.fseventsd" "$mnt/.Spotlight-V100" "$mnt/.Trashes" "$mnt/.metadata_never_index" 2>/dev/null || true
    verify "$mnt"
    diskutil unmount "$dev" >/dev/null
    hdiutil detach "$dev" >/dev/null 2>&1
    dev=""
elif [ "$format" = ffpkg ]; then
    : "${MKW_UFS2TOOL:=$MKW_WORK_DIR/tools/UFS2Tool-bin/ufs2tool}"
    [ -x "$MKW_UFS2TOOL" ] || die "no UFS2Tool at $MKW_UFS2TOOL: run tools/ps5/setup-pkgtool.sh ffpkg"
    stage=$(mktemp -d "$out/.stage.XXXXXX")
    ext=""
    trap 'rm -rf "$stage" ${ext:+"$ext"}; [ -n "${done_ok:-}" ] || rm -f "$image"' EXIT INT TERM
    fill "$stage"
    verify "$stage"
    "$MKW_UFS2TOOL" makefs -S 4096 -b 20% -t ffs \
        -o version=2,bsize=32768,fsize=4096,minfree=0,softupdates=0,optimization=space "$image" "$stage"
    # UFS2 superblock magic 0x19540119 at offset 65536 + 1372
    magic=$(dd if="$image" bs=1 skip=$((65536 + 1372)) count=4 2>/dev/null | od -An -tx4 | tr -d ' ')
    [ "$magic" = 19540119 ] || die "no UFS2 superblock in $image"
    # Round trip: UFS2Tool's own check, then the image extracted again must be the staged tree.
    "$MKW_UFS2TOOL" fsck_ufs -nf "$image" > "$stage/.fsck.log" 2>&1 || { cat "$stage/.fsck.log" >&2; die "fsck_ufs found errors"; }
    rm -f "$stage/.fsck.log"
    ext=$(mktemp -d "$out/.extract.XXXXXX")
    "$MKW_UFS2TOOL" extract "$image" "$ext" >/dev/null || die "the image does not extract"
    diff -rq "$stage" "$ext" >/dev/null || die "the extracted image differs from the staged tree"
    echo "make-pkg: extracted image matches the staged tree ($(find "$ext" -type f | wc -l | tr -d ' ') files)"
    done_ok=1
else
    stage=$(mktemp -d "$out/.stage.XXXXXX")
    ext=""
    trap 'rm -rf "$stage" ${ext:+"$ext"}; [ -n "${done_ok:-}" ] || rm -f "$image"' EXIT INT TERM
    fill "$stage" link
    verify "$stage"
    # fpkg_build fake-signs raw ELFs and keeps modules that are already SELF (ours: PS5_Vulkan's 0x1D3D154F
    # magic, the one ps5upload's own fake-signer writes); it verifies the package it wrote before it keeps it.
    # Kraken's fast level for the full layout: the RomFS is mostly compressed already; balanced took 3.7x the CPU for
    # 2 % less on a stand-in (PS5UPLOAD_FPKG_LEVEL=balanced|smallest|stored overrides).
    [ "$layout" = full ] && export PS5UPLOAD_FPKG_LEVEL="${PS5UPLOAD_FPKG_LEVEL:-fast}"
    "$fpkg/fpkg_build" "$stage" "$out" --content-id "$content_id" --name "$content_id" 2>&1 | sed 's/^/make-pkg:   /' \
        || die "fpkg_build failed"
    [ -f "$image" ] || die "fpkg_build wrote no $image"
    # fpkg_build ran the same checks before keeping it (its "N checks, verified" line); the second, independent pass is
    # for packages under 4 GiB or MKW_PKG_VERIFY=1: on the full layout (22 GiB) it was killed for memory on an 8 GB Mac
    # after 17 min (D-137). The round trip below decodes every file either way.
    if [ "$(stat -f %z "$image")" -lt 4294967296 ] || [ "${MKW_PKG_VERIFY:-0}" = 1 ]; then
        echo "make-pkg: verifying $image"
        "$fpkg/fpkg_verify" "$image" | sed 's/^/make-pkg:   /' || die "the package does not verify"
    else
        echo "make-pkg: $image: fpkg_build's own checks stand (fpkg_verify again: MKW_PKG_VERIFY=1)"
    fi
    # Round trip: what the package mounts as /app0 must hold the staged tree, file for file (sce_sys art may be
    # converted or moved into the container, so only param.json is compared there).
    # game/ files over 16 MiB (romfs.img, spirv.pak, texbake.pak) come out through named pipes and are hashed on the
    # way, so the check needs no second copy of them on disk.
    ext=$(mktemp -d "$out/.extract.XXXXXX")
    big=()
    while IFS= read -r rel; do big+=("$rel"); done < <(cd "$stage" && find -L game -type f -size +32768 | LC_ALL=C sort)
    for rel in ${big[@]+"${big[@]}"}; do
        mkdir -p "$ext/$(dirname "$rel")"
        mkfifo "$ext/$rel"
        (shasum -a 256 < "$ext/$rel" | cut -d' ' -f1 > "$ext/$rel.sha") &
    done
    "$fpkg/tree_extract" "$image" "$ext" | sed 's/^/make-pkg:   extracted /' || die "the package does not extract"
    # A pipe tree_extract never opened still has its reader waiting: open it without blocking and close it (EOF).
    for rel in ${big[@]+"${big[@]}"}; do
        python3 -I -c 'import os, sys
try: os.close(os.open(sys.argv[1], os.O_WRONLY | os.O_NONBLOCK))
except OSError: pass' "$ext/$rel"
    done
    wait
    for rel in ${big[@]+"${big[@]}"}; do
        want=$(shasum -a 256 < "$stage/$rel" | cut -d' ' -f1)
        [ "$(cat "$ext/$rel.sha")" = "$want" ] || die "$rel in the package differs from $(abspath "$stage/$rel")"
        echo "make-pkg: $rel matches (sha256 $want)"
        rm -f "$ext/$rel" "$ext/$rel.sha"
    done
    # fpkg_build may repair a module's SELF header (older signature rewritten to the PS5 one, version records
    # realigned by a few bytes), so a SELF that differs is accepted when it is still a SELF of about the same size.
    for f in eboot.bin sce_module/libc.prx; do
        cmp -s "$stage/$f" "$ext/$f" && continue
        m=$(head -c 4 "$ext/$f" | xxd -p); [ "$m" = 4f153d1d ] || [ "$m" = 5414f5ee ] || die "$f in the package is not a SELF (magic $m)"
        d=$(( $(stat -f %z "$ext/$f") - $(stat -L -f %z "$stage/$f") ))
        [ "${d#-}" -le 64 ] || die "$f in the package differs from the staged one by $d bytes"
        echo "make-pkg: $f was repaired by fpkg_build (a SELF, $d bytes longer)"
    done
    [ -f "$ext/sce_sys/param.json" ] || die "the package has no sce_sys/param.json"
    python3 -I -c 'import json,sys; a,b=(json.load(open(f, encoding="utf-8")) for f in sys.argv[1:]); sys.exit(0 if (a["contentId"],a["titleId"])==(b["contentId"],b["titleId"]) else 1)' \
        "$stage/sce_sys/param.json" "$ext/sce_sys/param.json" || die "param.json in the package names another title"
    for rel in ${big[@]+"${big[@]}"}; do : > "$ext/$rel"; done   # hashed above; an empty stand-in for the count below
    small=0
    while IFS= read -r rel; do
        case " ${big[*]-} " in *" $rel "*) continue ;; esac
        cmp -s "$stage/$rel" "$ext/$rel" || die "$rel in the package differs from the staged tree"
        small=$((small + 1))
    done < <(cd "$stage" && find -L game -type f)
    [ "$(cd "$ext" && find game -type f | wc -l)" -eq $((small + ${#big[@]})) ] || die "game/ in the package has other files than the staged tree"
    echo "make-pkg: extracted package holds the staged eboot, sce_module, game/ ($(find "$ext" -type f | wc -l | tr -d ' ') files)"
    done_ok=1
fi
(cd "$out" && shasum -a 256 "$(basename "$image")" > "$(basename "$image").sha256")
printf 'make-pkg: done: %s (%s bytes on disk of %s)\n' "$image" "$(du -k "$image" | awk '{print $1 * 1024}')" "$(stat -f %z "$image")"
