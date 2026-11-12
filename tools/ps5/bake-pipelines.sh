#!/usr/bin/env bash
# The pipeline cache seed without a console (D-107): the title's pipeline code (tools/ps5/pipebake) run in the build
# container against RADV's PS5 host model (tools/ps5/build-radv-host.sh) over the recorded pipeline keys and the
# prepared SPIR-V, packed as the seed the title ships ($MKW_WORK_DIR/mkwr/pipelines/pipeline-cache.seed.*).
#
#   tools/ps5/bake-pipelines.sh [--keys DIR] [--force] [--no-harvest] [--test N]
#
# --keys DIR    the build input: pipeline-cache.seed.keys (what to build), .use, .vsouts, as tools/ps5/harvest-pipelines.sh
#               keeps them (default $MKW_WORK_DIR/mkwr/pipeline-keys). Game-derived (hashes of the game's shaders and
#               their render state): never in the repository. The keys are found by playing: a first build needs one
#               harvest (a play session or tools/ps5/harvest-tour.sh) per game version; after that, every build (a new
#               RADV, a new translator) bakes its seed here, with no console.
# --no-harvest  leave out the console's own cache that harvest-pipelines.sh kept beside the keys (by default its
#               records, if made by this RADV, follow the baked ones: compute variants and anything the keys miss)
# --test N     N made-up pipelines (pipebake --test-keys) into $MKW_WORK_DIR/mkwr/pipelines.test: the tool chain
#               without a console's keys; never shipped
# Cached: the seed's .txt holds the bake key (RADV revision, shader set, keys, the pipeline code); --force bakes again.
set -euo pipefail
. "$(dirname "$0")/env.sh"
keys="$MKW_WORK_DIR/mkwr/pipeline-keys" force=0 harvest=1 test=0 status=0 out_opt="" envs=""
while [ $# -gt 0 ]; do
    case "$1" in
    --keys) keys="$2"; shift ;;
    --force) force=1 ;;
    --no-harvest) harvest=0 ;;
    --test) test="$2"; shift ;;
    --status) status=1 ;;
    --out) out_opt="$2"; shift ;;   # another seed folder (a check; not shipped unless it is the default)
    --env) envs="$2"; shift ;;      # KEY=VALUE[,KEY=VALUE...] for pipebake (MKW_PIPE_WARM_MAX, MKW_PIPE_BAKE_UNIONS)   # the builder: "ok <why>", "run <why>" or "none <why>", nothing made
    -h|--help) sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
die() { echo "bake-pipelines: $*" >&2; exit 1; }
T="$MKW_ROOT/tools/ps5"
out="$MKW_WORK_DIR/mkwr/pipelines" spirv="$MKW_WORK_DIR/mkwr/spirv"
work="$MKW_WORK_DIR/mkwr/pipelines.bake"
rm -rf "$work"; mkdir -p "$work/out"
[ -z "$out_opt" ] || { out="$out_opt"; force=1; }
if [ "$test" != 0 ]; then
    out="$MKW_WORK_DIR/mkwr/pipelines.test" keys="$work/testkeys" harvest=0 force=1
    mkdir -p "$keys"
fi
if [ "$status" = 1 ] && [ ! -f "$keys/pipeline-cache.seed.keys" ]; then echo "none no pipeline keys in $keys"; exit 0; fi
[ "$test" != 0 ] || [ -f "$keys/pipeline-cache.seed.keys" ] || die "no pipeline keys in $keys: one harvest (tools/ps5/harvest-pipelines.sh after a play session or tools/ps5/harvest-tour.sh) gives them; see docs/BUILD.md"
[ -d "$spirv" ] && [ -n "$(ls "$spirv" | head -1)" ] || die "no prepared shaders in $spirv (build-ps5-pkg.sh's shaders stage)"

rev=$("$T/pipeline-seed.sh" rev) || die "cannot tell the RADV revision"
want=$("$T/pipeline-seed.sh" uuid "$rev") || die "cannot build the seed tool"
tool="$MKW_WORK_DIR/tools/pipeline-seed-tool"
# The bake key: what the seed depends on
code=$(cd "$MKW_ROOT" && find mkwr/runtime/gfx/vk/pipe mkwr/runtime/gfx/vk/device mkwr/runtime/gfx/nvn/host/gfx_shader.c \
    mkwr/runtime/gfx/nvn/host/gfx_spirv_io.c mkwr/runtime/gfx/nvn/host/gfx_spirv_img.c mkwr/runtime/gfx/vk/tex/vk_formats.c \
    mkwr/runtime/core/base/cfg.c mkwr/runtime/platform/ps5_sys.c tools/ps5/pipebake tools/ps5/bake-pipelines.sh \
    tools/ps5/build-radv-host.sh -type f | LC_ALL=C sort | xargs shasum -a 256 | shasum -a 256 | cut -c1-16)
shaders=$( (cd "$spirv" && ls | LC_ALL=C sort) | shasum -a 256 | cut -c1-16)
inputs=$( { cat "$keys"/pipeline-cache.seed.keys "$keys"/pipeline-cache.seed.use "$keys"/pipeline-cache.seed.vsouts 2>/dev/null || true; } |
    shasum -a 256 | cut -c1-16)
hv=""; [ "$harvest" = 1 ] && [ -f "$keys/pipeline-cache.harvest.bin" ] && hv=$(shasum -a 256 "$keys/pipeline-cache.harvest.bin" | cut -c1-16)
bake_key="radv ${rev:0:12} shaders $shaders keys $inputs code $code harvest ${hv:-none}"
if [ "$force" = 0 ] && grep -qsx "bake_key: $bake_key" "$out/pipeline-cache.seed.txt" &&
    "$T/pipeline-seed.sh" check "$out" >/dev/null 2>&1; then
    [ "$status" = 1 ] && { echo "ok baked seed up to date ($bake_key)"; exit 0; }
    echo "bake-pipelines: the seed is up to date ($bake_key)"; exit 0
fi
[ "$status" = 1 ] && { echo "run bake for $bake_key"; exit 0; }

"$T/build-radv-host.sh"
plat=(); [ -n "${MKW_BAKE_PLATFORM:-}" ] && plat=(--platform "$MKW_BAKE_PLATFORM")
t0=$(date +%s)
echo "bake-pipelines: building pipebake and baking in the container"
eargs=(); IFS=, read -ra kv <<< "$envs"; for e in ${kv[@]+"${kv[@]}"}; do eargs+=(-e "$e"); done
docker run --rm ${plat[@]+"${plat[@]}"} ${eargs[@]+"${eargs[@]}"} -e TEST_N="$test" -v "$MKW_VOLUME:/work" -v "$MKW_ROOT:/mkw:ro" -v "$spirv:/spirv:ro" -v "$keys:/keys" -v "$MKW_WORK_DIR/mkwr/vma:/vma:ro" -v "$work/out:/out" "$MKW_IMAGE" bash -euo pipefail -c '
arch=$(uname -m)
radv=/work/mkw-build/radv-host-$arch
b=/work/mkw-build/pipebake-$arch
R=/mkw/mkwr/runtime
P=/mkw/tools/ps5/pipebake
[ -f /usr/include/libdrm/drm.h ] && [ -f /usr/include/zstd.h ] ||
    { apt-get update -qq && apt-get install -y -qq --no-install-recommends libdrm-dev libzstd-dev; } > /dev/null
rm -rf $b; mkdir -p $b/gen $b/obj $b/include/SDL3
# The console environment the bake needs: platform/ps5_sys.c ps5_defaults, read from the file itself
{ echo "static const char *const pipebake_ps5_defaults[][2] = {"
  awk "/ps5_defaults\\[\\]\\[2\\] = \\{/ {on = 1; next} on && /^};/ {exit} on" $R/platform/ps5_sys.c | grep -o "{\"MKW_[A-Z0-9_]*\", \"[^\"]*\"}" | sed "s/\$/,/"
  echo "};"; } > $b/gen/pipebake_ps5_defaults.h
# Functions of the runtime the bake needs from files it does not compile whole: taken from those files as they are
fn() { awk -v head="$2" "index(\$0, head) == 1 {on = 1} on {print} on && (/^}/ || (index(\$0, head) == 1 && /}\$/)) {exit}" "$R/$1"; }
{ echo "#include <stdio.h>"; echo "#include <string.h>"; echo "#include \"cfg.h\""; echo "#include \"host.h\""
  echo "#include \"gfx.h\""; echo "#include \"vk.h\""; echo "#include \"sha256.h\""
  fn gfx/vk/tex/vk_tex_image.c "int vk_format_numeric(VkFormat f) {"
  fn core/diag/perf.c "int rt_knob(const char *name, const char *def) {"
  fn core/boot/main.c "void rt_sha256(const void *p, size_t n, uint8_t out[32]) {"; } > $b/gen/pipebake_shared.c
grep -q vk_format_numeric $b/gen/pipebake_shared.c && grep -q "int rt_knob" $b/gen/pipebake_shared.c && grep -q rt_sha256 $b/gen/pipebake_shared.c ||
    { echo "pipebake: a shared function was not found in the runtime" >&2; cat $b/gen/pipebake_shared.c >&2; exit 1; }
printf "#pragma once\nstatic inline int SDL_SetClipboardText(const char *t) { (void)t; return 0; }\n" > $b/include/SDL3/SDL_clipboard.h
# Vulkan headers: the RADV source tree'"'"'s (the title'"'"'s come from $MKW_WORK_DIR/vk-include, links to the Mac'"'"'s own)
inc="-I$b/gen -I$b/include -I$R -I$R/platform/ps5 -I$R/third_party/volk -I/work/PS5_Vulkan/.deps/work/radv-src/include -I/vma $(find $R -name "*.h" -exec dirname {} \; | sort -u | sed "s/^/-I/" | tr "\n" " ")"
flags="-std=gnu11 -O2 -g -fno-strict-aliasing -D__PROSPERO__ -DVK_NO_PROTOTYPES -Dvk_sync_finish=mkw_vk_sync_finish -w"
srcs="gfx/vk/pipe/vk_pipeline.c gfx/vk/pipe/vk_pipe_keys.c gfx/vk/pipe/vk_pipe_gpl.c gfx/vk/pipe/vk_pipe_layout.c
      gfx/vk/pipe/vk_pipe_delta.c gfx/vk/pipe/vk_spirv_patch.c gfx/vk/pipe/vk_spec.c gfx/vk/device/vk_device.c
      gfx/vk/device/vk_caps.c gfx/nvn/host/gfx_shader.c gfx/nvn/host/gfx_spirv_io.c gfx/nvn/host/gfx_spirv_img.c
      gfx/vk/tex/vk_formats.c core/base/cfg.c core/base/sha256.c third_party/volk/volk.c platform/common.c
      platform/linux_fs.c platform/linux_sync.c platform/linux_sys.c"
[ -f $R/gfx/nvn/host/gfx_spirv_pack.c ] && srcs="$srcs gfx/nvn/host/gfx_spirv_pack.c"   # spirv.pak (gfx_shader.c reads it)
objs=""
for s in $srcs; do o=$b/obj/$(echo $s | tr / _).o; objs="$objs $o"; clang $flags $inc -c $R/$s -o $o & done
for s in $P/pipebake.c $P/pipebake_stubs.c $P/pipebake_platform.c $b/gen/pipebake_shared.c; do o=$b/obj/$(basename $s).o; objs="$objs $o"; clang $flags $inc -c $s -o $o & done
fail=0; for j in $(jobs -p); do wait $j || fail=1; done
[ $fail = 0 ] || { echo "pipebake: compile failed" >&2; exit 1; }
zlib=$(find $radv/build/subprojects -name "libz.a" | head -1)
clang++ -o $b/pipebake $objs -Wl,--whole-archive $radv/libvulkan_radeon.a -Wl,--no-whole-archive ${zlib:+$zlib} \
    -lelf -lSPIRV-Tools -ldrm -lzstd -lpthread -ldl -lm 2> $b/link.log || { grep -v "^/usr/bin/ld: warning" $b/link.log | head -60 >&2; exit 1; }
echo "pipebake built ($arch); baking"
[ "$TEST_N" = 0 ] || $b/pipebake --spirv /spirv --test-keys /keys --n $TEST_N
$b/pipebake --spirv /spirv --keys /keys --out /out 2> /out/pipebake.log; st=$?
grep -E "pipebake:|warm bake|warm done|vertex output unions|cache (saved|not saved)|driver pipeline cache UUID" /out/pipebake.log | tail -12
exit $st
' || die "the bake failed (log: $work/out/pipebake.log)"
[ -s "$work/out/pipeline-cache.bin" ] || die "no cache written (log: $work/out/pipebake.log)"

inc="$MKW_WORK_DIR/mkwr/pipelines.incoming"
rm -rf "$inc"; mkdir -p "$inc"
extra=()
if [ -n "$hv" ]; then
    if [ "$("$tool" info "$keys/pipeline-cache.harvest.bin" 2>/dev/null | awk '{print $NF}')" = "$want" ]; then
        extra=("$keys/pipeline-cache.harvest.bin")
    else
        echo "bake-pipelines: the harvested console cache is another RADV's: left out"
    fi
fi
info=$("$tool" pack "$inc/pipeline-cache.seed.bin" "$work/out/pipeline-cache.bin" ${extra[@]+"${extra[@]}"}) || die "cannot pack the seed"
have=$(echo "$info" | awk '{print $NF}')
[ "$have" = "$want" ] || die "the baked cache carries UUID $have, this RADV's is $want: the host build's id differs; not shipped"
cp "$keys/pipeline-cache.seed.keys" "$inc/"
[ -f "$keys/pipeline-cache.seed.use" ] && cp "$keys/pipeline-cache.seed.use" "$inc/"
cp "$work/out/pipeline-vsouts.bin" "$inc/pipeline-cache.seed.vsouts" 2>/dev/null ||
    { [ -f "$keys/pipeline-cache.seed.vsouts" ] && cp "$keys/pipeline-cache.seed.vsouts" "$inc/"; }
{
    echo "radv_revision: $rev"
    echo "cache_uuid: $have"
    echo "expected_uuid: $want"
    echo "cache: $info"
    echo "made: offline bake (tools/ps5/bake-pipelines.sh, RADV host model), $(date -u +%Y-%m-%dT%H:%M:%SZ), $(( $(date +%s) - t0 )) s"
    echo "bake: $(grep "^pipebake:" "$work/out/pipebake.log" | tail -1)"
    echo "bake_key: $bake_key"
} > "$inc/pipeline-cache.seed.txt"
rm -rf "$out.prev"; [ -d "$out" ] && mv "$out" "$out.prev"
mv "$inc" "$out"
cp "$work/out/pipebake.log" "$out/../pipelines.bake.log"
rm -rf "$work"
echo "bake-pipelines: $out: $info"
"$T/pipeline-seed.sh" check "$out"
