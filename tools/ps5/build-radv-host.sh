#!/usr/bin/env bash
# RADV with the PS5 winsys's host model, built for Linux in the build container (D-107, the offline pipeline bake).
# PS5_Mesa's winsys/ps5 has two platforms: the console's, and a host model (radv_ps5_platform.c, !__PROSPERO__) that
# describes the same GPU (radv_ps5_describe_gpu: no device read at run time; the memory pool is the console's 12 GiB),
# backs buffers with anonymous memory and executes nothing, but compiles every pipeline. PS5_Vulkan's host CTS runs on
# it. Built here from the same source tree, revision and options as the title's archive (PS5_Vulkan's
# tools/build-radv.sh release), with the same build id, so its pipeline cache UUID and its compiler key are the
# console's. Output, in the build volume: /work/mkw-build/radv-host-<arch>/libvulkan_radeon.a and PROVENANCE.txt.
#
#   tools/ps5/build-radv-host.sh [--force]
#
# Differences from the console's build that remain (UNVERIFIED until a seed is compared, D-107): the host compiler
# (Debian clang, aarch64, against prospero-clang, x86-64) for Mesa's own C: NIR's constant folding runs on the host's
# floating point (contraction, denormals). The cache's keys hash inputs only, so the console finds every entry either
# way; whether the code inside is bit for bit the console's is what tools/ps5/pipeline-seed-tool compare tells.
set -euo pipefail
. "$(dirname "$0")/env.sh"
force=0; [ "${1:-}" = --force ] && force=1
colima status >/dev/null 2>&1 || colima start --memory 4
# MKW_BAKE_PLATFORM=linux/amd64 builds an x86-64 one (emulated: slow; with Colima's Rosetta, less so): the console's
# CPU architecture for Mesa's own floating point. Default: the container's own (aarch64 on this Mac).
plat=(); [ -n "${MKW_BAKE_PLATFORM:-}" ] && plat=(--platform "$MKW_BAKE_PLATFORM")
docker run --rm ${plat[@]+"${plat[@]}"} -v "$MKW_VOLUME:/work" -v "$MKW_ROOT:/mkw:ro" -e FORCE=$force "$MKW_IMAGE" bash -euo pipefail -c '
v=/work/PS5_Vulkan
rev=$(awk "/^revision:/ {print \$2}" $v/.deps/native/radv-release/PROVENANCE.txt)
# the driver UUID the console archive carries (build-radv.sh radv_build_id, D-133; the revision when not recorded)
bid=$(awk "/^build id:/ {print \$3}" $v/.deps/native/radv-release/PROVENANCE.txt); bid=${bid:-$rev}
src=$v/.deps/work/radv-src
out=/work/mkw-build/radv-host-$(uname -m)
build=$out/build
[ -n "$rev" ] || { echo "no RADV release archive in the volume (tools/ps5/container-setup.sh)" >&2; exit 1; }
[ "$(cat $src/.revision)" = "$rev" ] || { echo "the RADV source tree is at $(cat $src/.revision), the archive at $rev" >&2; exit 1; }
# A copy of the console build'"'"'s tree, with tools/ps5/patches/ps5_mesa-host-model-portable.patch on a non-x86 host
# (x86 instructions in code the host model shares; the x86-64 code is untouched, so the build id stays the archive one).
hsrc=/work/mkw-build/radv-host-src
mkdir -p $hsrc
rsync -rlp --checksum --delete --exclude=/subprojects/packagecache/ $src/ $hsrc/
[ "$(uname -m)" = x86_64 ] || patch -s -p1 -d $hsrc < /mkw/tools/ps5/patches/ps5_mesa-host-model-portable.patch
src=$hsrc
if [ "$FORCE" = 0 ] && grep -qs "^revision: $rev$" $out/PROVENANCE.txt && grep -qs "^build id: $bid$" $out/PROVENANCE.txt &&
    grep -qs "^patch: $(sha256sum /mkw/tools/ps5/patches/ps5_mesa-host-model-portable.patch | cut -c1-16)$" $out/PROVENANCE.txt; then
    echo "==> host RADV at ${rev:0:12} already built"; cat $out/PROVENANCE.txt; exit 0
fi
# Meson asks for libdrm on Linux whenever a Vulkan driver is built (with_dri2); the image has none (its RADV is
# cross-built): the headers, installed into this throwaway container only.
[ -f /usr/include/libdrm/drm.h ] || { apt-get update -qq && apt-get install -y -qq --no-install-recommends libdrm-dev; } > /dev/null
export PATH="$v/.deps/work/radv-clc-bin:$PATH" CC=clang CXX=clang++
# The release options of tools/build-radv.sh, without its cross files; a static library as there.
options=(-Dvulkan-drivers=amd -Dgallium-drivers= -Dplatforms= -Dradv-winsys=ps5
    -Dllvm=disabled -Damd-use-llvm=false -Dvideo-codecs=
    -Dbuildtype=debugoptimized -Db_ndebug=true
    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled
    -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dzlib=enabled --force-fallback-for=zlib
    -Dexpat=disabled -Dxmlconfig=disabled -Dshader-cache=enabled -Dbuild-tests=false -Dvulkan-layers= -Dtools=
    -Dmesa-clc=system -Ddefault_library=static -Dradv-build-id=$bid)
mkdir -p $out
if [ ! -f $build/build.ninja ] || [ "$(cat $out/.options 2>/dev/null)" != "$src ${options[*]}" ]; then
    wipe=(); [ -f $build/build.ninja ] && wipe=(--wipe)
    meson setup "${wipe[@]}" $build $src "${options[@]}" > $out/setup.log 2>&1 || { tail -30 $out/setup.log >&2; exit 1; }
fi
printf "%s\n" "$src ${options[*]}" > $out/.options
ninja -C $build src/amd/vulkan/libvulkan_radeon.a > $out/build.log 2>&1 || { grep -E "error|FAILED" $out/build.log | head -20 >&2; exit 1; }
cp $build/src/amd/vulkan/libvulkan_radeon.a $out/libvulkan_radeon.a
cat > $out/PROVENANCE.txt <<PROV
RADV, PS5 winsys host model, for the offline pipeline bake (tools/ps5/build-radv-host.sh)
revision: $rev
build id: $bid
patch: $(sha256sum /mkw/tools/ps5/patches/ps5_mesa-host-model-portable.patch | cut -c1-16)
host: $(uname -m) $(clang --version | head -1)
archive sha256: $(sha256sum $out/libvulkan_radeon.a | cut -d" " -f1)
PROV
echo "==> host RADV at ${rev:0:12}: $out/libvulkan_radeon.a"
'
