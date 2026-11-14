#!/usr/bin/env bash
# Build mkw-recomp's port (mkwr/, D-054) as the PS5 title PPSA99203: the runtime and the generated game code compiled
# on the Mac by mkwr/tools/build/build.py --target ps5 (objects in mkwr/build/obj-ps5, outside git), then linked with
# RADV, the PS5 builds of zstd/xxHash/Opus/libvpx (tools/ps5/deps-mkwr.sh) and libc++, and signed, in the build
# container as build-mkw.sh does. The title keeps PPSA99203's id, so its folder on the console (the game's exefs/
# and romfs.img in game/) stays. Output (game-derived, outside the repository): $MKW_WORK_DIR/mkwr/ps5-title/PPSA99203.
#   tools/ps5/build-mkwr.sh [--link-only] [--jobs N]
# MKW_PARAM_120HZ (docs/OUTPUT_MODES.md, D-089, D-128: default vrr): 0 copies titles/mkw/param.json as it is (attribute3 0,
# the 59.94 Hz output); 1 sets attribute3 bit 0x40 in the title's copy (RADV then asks VideoOut for its 119.88 Hz mode);
# vrr sets 0x40040 (0x40 and 0x40000, the bits PS5_Mesa notes retail VRR titles carry: UNVERIFIED); a number sets that
# value. Never 0x80000 (PS5_Mesa 12d03913d06: a 120 Hz mode that requires VRR, which turned the system's VRR off).
set -euo pipefail
. "$(dirname "$0")/env.sh"
export PS5_PAYLOAD_SDK MKW_WORK_DIR
export PATH="$PS5_LLVM_BIN:/opt/homebrew/bin:$PATH"
M="$MKW_ROOT/mkwr"
OBJ="$M/build/obj-ps5"
DEPS="$MKW_WORK_DIR/ps5-deps/prefix/lib"
OUT="$MKW_WORK_DIR/mkwr/ps5-title"
link_only=0 jobs=2
while [ $# -gt 0 ]; do
    case "$1" in
    --link-only) link_only=1 ;;
    --jobs) jobs="$2"; shift ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
# Our RADV carries wsi_videoout_handle() (tools/ps5/patches/ps5_mesa-videoout-handle.patch, D-095): the display clock uses it.
export MKW_RT_DEFS="${MKW_RT_DEFS--DMKW_RADV_VIDEOOUT_HANDLE}"
if [ "$link_only" = 0 ]; then
    [ -f "$DEPS/libvpx.a" ] || "$MKW_ROOT/tools/ps5/deps-mkwr.sh"
    MKW_CCACHE=0 python3 "$M/tools/build/build.py" --target ps5 --gen "$MKW_WORK_DIR/mkwr/generated" \
        --exefs "$MKW_DUMP_DIR/base/exefs" --romfs /app0/game/romfs.img --jobs "$jobs"
fi
[ -f "$OBJ/link.txt" ] || { echo "no $OBJ/link.txt: the compile did not finish" >&2; exit 1; }
mkdir -p "$OUT"
colima status >/dev/null 2>&1 || colima start --memory 4
# Home-screen art (icon0, pic0, pic1, save_data) made from the user's own dump by tools/ps5/make-art.sh into
# $MKW_WORK_DIR/mkwr/art (game-derived: never in the repository, which holds no Nintendo art at all). Made here when it
# is missing (D-133); MKW_ART=0 skips it, `tools/ps5/make-art.sh` again remakes it. A failure leaves the title without
# art (the home screen shows its default tile), never stops the build.
if [ "${MKW_ART:-1}" != 0 ] && [ ! -f "$MKW_WORK_DIR/mkwr/art/icon0.png" ]; then
    "$MKW_ROOT/tools/ps5/make-art.sh" || echo "build-mkwr: warning: tools/ps5/make-art.sh failed: no home-screen art" >&2
fi
art=()
[ -f "$MKW_WORK_DIR/mkwr/art/icon0.png" ] && art=(-v "$MKW_WORK_DIR/mkwr/art:/art:ro")
# The home screen's name: MKW_TITLE_NAME, else the dump's control data, else param.json's neutral default (D-104)
title_name=$(python3 -I "$MKW_ROOT/tools/pkgbuilder/title_name.py" "${MKW_DUMP_DIR:-}")
docker run --rm -v "$MKW_VOLUME:/work" -v "$MKW_ROOT:/mkw:ro" -v "$OBJ:$OBJ:ro" -v "$DEPS:/deps:ro" -v "$OUT:/out" ${art[@]+"${art[@]}"} \
    -e OBJ="$OBJ" -e MKW_PARAM_120HZ="${MKW_PARAM_120HZ:-vrr}" -e MKW_MODULE_SDK="${MKW_MODULE_SDK:-0x02000009}" -e MKW_PARAM_HDR="${MKW_PARAM_HDR:-1}" -e MKW_TITLE_NAME="$title_name" -w /work/PS5_Vulkan "$MKW_IMAGE" bash -euo pipefail -c '
root=$PWD
sdk_root=$root/.deps/native/ps5-payload-sdk
native=$root/tooling/native
tool=$root/build/host/ps5-native-tool
archive=$root/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a
param=/mkw/titles/mkw/param.json
work=/work/mkw-build/mkwr
title_id=$(python3 -c "import json,sys; print(json.load(open(sys.argv[1]))[\"titleId\"])" "$param")
mkdir -p "$work/obj" "$work/stubs"
cc() { PS5_PAYLOAD_SDK="$sdk_root" sh "$root/tooling/prospero-clang18" "$@"; }
cc -std=c++20 -O2 -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections -c "$native/app_crt.cpp" -o "$work/obj/app_crt.o"
cc -std=c++20 -O2 -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections -c "$native/app_cpp_runtime.cpp" -o "$work/obj/app_cpp_runtime.o"
stub() {
    cc -std=c11 -O2 -fPIC -c "$root/$2" -o "$work/obj/$1_stub.o"
    "$sdk_root/bin/prospero-lld" --shared -soname "$1.prx" -o "$work/stubs/$1.so" "$work/obj/$1_stub.o"
}
stub libSceAgc vendor/ps5/sdk/stubs/agc_canary_link_stub.c
stub libSceAgcDriver vendor/ps5/sdk/stubs/agc_driver_canary_link_stub.c
source "$root/tools/radv-link.sh"
radv_link_recipe "$root" "$sdk_root" "$archive"
mapfile -t objs < "$OBJ/link.txt"
"$sdk_root/bin/prospero-lld" "${radv_linker_script[@]}" --eh-frame-hdr "${radv_link_flags[@]}" \
    --version-script "$native/app-symbols.map" --exclude-libs=ALL -e _start -o "$work/llvm-pie.elf" \
    "$work/obj/app_crt.o" "$work/obj/app_cpp_runtime.o" "${objs[@]}" \
    /deps/libopus.a /deps/libvpx.a /deps/libzstd.a /deps/libxxhash.a \
    "$sdk_root/target/lib/libc++.a" "$sdk_root/target/lib/libc++abi.a" \
    "$work/stubs/libSceAgc.so" "$work/stubs/libSceAgcDriver.so" "${radv_link_inputs[@]}" \
    --as-needed "$sdk_root"/target/lib/*.so
"$tool" link --in "$work/llvm-pie.elf" --out "$work/eboot.elf" --stub-dir "$sdk_root/target/lib" \
    --stub "$work/stubs/libSceAgc.so" --stub "$work/stubs/libSceAgcDriver.so" \
    --module-sdk "$MKW_MODULE_SDK" --companion-sdk 0x08050001 --file-name eboot.elf
app=/out/$title_id
rm -rf "$app"; mkdir -p "$app/sce_sys" "$app/sce_module"
"$tool" self --sign --in "$work/eboot.elf" --out "$app/eboot.bin" --magic 0x1D3D154F
cp "$param" "$app/sce_sys/param.json"
python3 -c "import json,sys; p=sys.argv[1]; d=json.load(open(p)); d[\"localizedParameters\"][\"en-US\"][\"titleName\"]=sys.argv[2]; json.dump(d,open(p,\"w\"),indent=2)" "$app/sce_sys/param.json" "$MKW_TITLE_NAME"
echo "param.json titleName = $MKW_TITLE_NAME"
case "$MKW_PARAM_120HZ" in 0|"") a3= ;; 1) a3=0x40 ;; vrr) a3=0x40040 ;; *) a3=$MKW_PARAM_120HZ ;; esac
if [ -n "$a3" ]; then
    python3 -c "import json,sys; p=sys.argv[1]; d=json.load(open(p)); d[\"attribute3\"]=int(sys.argv[2],0); json.dump(d,open(p,\"w\"),indent=2)" "$app/sce_sys/param.json" "$a3"
    echo "param.json attribute3 = $a3 (MKW_PARAM_120HZ=$MKW_PARAM_120HZ)"
fi
# D-130: attribute 0x62000000, the HDR-capable title flags (the Kodi PS5 port and ProsperoLight declare them; without them
# VideoOut refused every 10-bit scanout format, 0x80290003). MKW_PARAM_HDR=0 leaves them out.
if [ "$MKW_PARAM_HDR" != 0 ]; then
    python3 -c "import json,sys; p=sys.argv[1]; d=json.load(open(p)); d[\"attribute\"]=int(d.get(\"attribute\",0))|0x62000000; json.dump(d,open(p,\"w\"),indent=2)" "$app/sce_sys/param.json"
    echo "param.json attribute |= 0x62000000 (HDR-capable title, MKW_PARAM_HDR)"
fi
cp "$root/sce_sys/icon0.png" "$app/sce_sys/" 2>/dev/null || true
for f in icon0.png pic0.png pic1.png save_data.png; do [ ! -f "/art/$f" ] || cp "/art/$f" "$app/sce_sys/"; done
cp "$root/runtime/libc.prx" "$app/sce_module/libc.prx"
cp "$work/llvm-pie.elf" /out/llvm-pie.elf   # symbols for the stack report (MKW_PS5_STACKS)
"$tool" self --inspect --file "$app/eboot.bin" > /dev/null
echo "title $title_id: $(stat -c %s "$app/eboot.bin") bytes"
'
# The controller guide's DualSense pictures (ours, not game-derived: tools/ps5/pad_art.swift, D-068, D-073), drawn
# again when the drawing changed, into the title's game/padart/ (MKW_PS5_PAD_ART; the runtime reads them from
# <exe dir>/padart). Core Graphics does the drawing and ImageIO the ASTC: the Mac's own swiftc and sips.
pad="$MKW_WORK_DIR/mkwr/padart-out"
if [ ! -f "$pad/tilt_circle.astc" ] || [ "$MKW_ROOT/tools/ps5/pad_art.swift" -nt "$pad/tilt_circle.astc" ]; then
    mkdir -p "$pad"
    PATH=/usr/bin:/bin xcrun swiftc -O -swift-version 5 "$MKW_ROOT/tools/ps5/pad_art.swift" -o "$pad/pad_art"
    "$pad/pad_art" "$pad"
fi
title_id=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["titleId"])' "$MKW_ROOT/titles/mkw/param.json")
mkdir -p "$OUT/$title_id/game/padart"
cp "$pad"/*.astc "$OUT/$title_id/game/padart/"
# The pipeline cache seed (D-102: tools/ps5/harvest-pipelines.sh made it from a console), into game/ when it was made by
# the RADV linked here; a stale one is removed from the title folder.
"$MKW_ROOT/tools/ps5/pipeline-seed.sh" stage "$OUT/$title_id/game" || true
# The ASTC alpha cache's seed (D-117) from the texture bake's index, when a pack exists (MKW_TEXBAKE_PAK, else the bake's
# default place or the external drive's copy): every texture's BC1/BC7 answer, so no alpha is decoded on a fresh install.
for pak in "${MKW_TEXBAKE_PAK:-}" "$MKW_WORK_DIR/texbake/texbake.pak" /Volumes/SSD/MKW/texbake/texbake.pak; do
    [ -n "$pak" ] && [ -f "$pak" ] && [ -f "$pak.done" -o -n "${MKW_TEXBAKE_PAK:-}" ] || continue
    python3 "$MKW_ROOT/tools/ps5/alpha-seed.py" "$pak" "$OUT/$title_id/game/astc-alpha.seed.bin" \
        "$OUT/$title_id/game/tex-known.bin" || true
    break
done
