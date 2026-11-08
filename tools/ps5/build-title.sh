#!/usr/bin/env bash
# Build one of our homebrew titles (titles/<name>/: <name>.c + param.json) against the RADV release
# archive, in the Linux container. Output: build/ps5/titles/<TITLE_ID>/ (eboot.bin, sce_sys,
# sce_module). The link follows PS5_Vulkan's tools/build-radv-title.sh and tools/radv-link.sh,
# which are sourced from the driver repository at build time (GPL-3.0-or-later; not copied here).
#   tools/ps5/build-title.sh capdump
set -euo pipefail
. "$(dirname "$0")/env.sh"
name=${1:?usage: build-title.sh <name>}
[ -f "$MKW_ROOT/titles/$name/$name.c" ] || { echo "no titles/$name/$name.c" >&2; exit 2; }
mkdir -p "$MKW_ROOT/build/ps5/titles"
colima status >/dev/null 2>&1 || colima start --memory 4  # signing a ~300 MB title needs more than the 2 GiB default

docker run --rm -v "$MKW_VOLUME:/work" -v "$MKW_ROOT:/mkw:ro" -v "$MKW_ROOT/build/ps5/titles:/out" \
    -w /work/PS5_Vulkan -e NAME="$name" "$MKW_IMAGE" bash -euo pipefail -c '
root=$PWD
sdk_root=$root/.deps/native/ps5-payload-sdk
native=$root/tooling/native
tool=$root/build/host/ps5-native-tool
archive=$root/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a
param=/mkw/titles/$NAME/param.json
work=/work/mkw-build/$NAME
title_id=$(python3 -c "import json,sys; print(json.load(open(sys.argv[1]))[\"titleId\"])" "$param")
mkdir -p "$work/obj" "$work/stubs"
cc() { PS5_PAYLOAD_SDK="$sdk_root" sh "$root/tooling/prospero-clang18" "$@"; }

cc -std=c11 -O2 -Wall -Wextra -ffunction-sections -fdata-sections \
   -I "$root/.deps/native/radv-release/include" -c "/mkw/titles/$NAME/$NAME.c" -o "$work/obj/$NAME.o"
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
"$sdk_root/bin/prospero-lld" "${radv_linker_script[@]}" --eh-frame-hdr "${radv_link_flags[@]}" \
    --version-script "$native/app-symbols.map" --exclude-libs=ALL -e _start -o "$work/llvm-pie.elf" \
    "$work/obj/app_crt.o" "$work/obj/app_cpp_runtime.o" "$work/obj/$NAME.o" \
    "$work/stubs/libSceAgc.so" "$work/stubs/libSceAgcDriver.so" "${radv_link_inputs[@]}" \
    --as-needed "$sdk_root"/target/lib/*.so
"$tool" link --in "$work/llvm-pie.elf" --out "$work/eboot.elf" --stub-dir "$sdk_root/target/lib" \
    --stub "$work/stubs/libSceAgc.so" --stub "$work/stubs/libSceAgcDriver.so" \
    --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name eboot.elf
app=/out/$title_id
rm -rf "$app"; mkdir -p "$app/sce_sys" "$app/sce_module"
"$tool" self --sign --in "$work/eboot.elf" --out "$app/eboot.bin" --magic 0x1D3D154F
cp "$param" "$app/sce_sys/param.json"
cp "$root/sce_sys/icon0.png" "$app/sce_sys/" 2>/dev/null || true
cp "$root/runtime/libc.prx" "$app/sce_module/libc.prx"
"$tool" self --inspect --file "$app/eboot.bin" > /dev/null
echo "title $title_id: $(stat -c %s "$app/eboot.bin") bytes"
'
