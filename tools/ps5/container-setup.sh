#!/usr/bin/env bash
# One-time (and after a Colima reset): build the Linux image, copy the driver sources into a
# Docker volume (the Mac mount cannot create the symlinks Mesa needs), and build the pieces our
# titles link: the payload SDK fork, PS5_Vulkan's host packaging tool and the RADV release archive.
# Long: the RADV build takes about an hour on the default 2-CPU Colima VM.
set -euo pipefail
. "$(dirname "$0")/env.sh"

colima status >/dev/null 2>&1 || colima start --memory 4  # signing a ~300 MB title needs more than the 2 GiB default
docker build -t "$MKW_IMAGE" "$MKW_ROOT/platform/ps5/docker"
docker volume create "$MKW_VOLUME" >/dev/null

echo "==> copying driver sources into volume $MKW_VOLUME"
docker run --rm -v "$MKW_VOLUME:/work" \
    -v "$PS5_VULKAN_DIR:/src/PS5_Vulkan:ro" -v "$PS5_MESA_DIR:/src/PS5_Mesa:ro" \
    -v "$PS5_SDK_FORK_DIR:/src/PS5_PayloadSDK:ro" "$MKW_IMAGE" \
    bash -c 'rsync -a --exclude=/PS5_Vulkan/build/ --exclude=/PS5_Vulkan/.deps/work/ /src/ /work/; s=$?; [ $s = 0 ] || [ $s = 24 ]'

echo "==> payload SDK fork, host tool, RADV release archive"
docker run --rm -v "$MKW_VOLUME:/work" -w /work/PS5_Vulkan "$MKW_IMAGE" bash -euo pipefail -c '
    bash tools/setup-native-dependencies.sh
    native=tooling/native; zr=.deps/native/zlib/root
    mkdir -p build/host
    [ -x build/host/ps5-native-tool ] || c++ -std=c++20 -O2 -I "$zr/usr/include" \
        $native/native_app_builder.cpp $native/self_container.cpp $native/elf_object.cpp \
        $native/sce_module_writer.cpp "$(find $zr -name libz.a | head -1)" -o build/host/ps5-native-tool
    [ -f runtime/libc.prx ] || bash tools/rebuild-libc.sh
    bash tools/build-radv.sh release
    cat .deps/native/radv-release/PROVENANCE.txt'
echo "==> done"
