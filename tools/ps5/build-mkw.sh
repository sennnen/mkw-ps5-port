#!/usr/bin/env bash
# Build the port as a PS5 title (titles/mkw, PPSA99203): the four lifted modules compiled for the
# console (cached per file in $MKW_WORK_DIR/base/ps5-obj, outside the repository), the runtime with
# the PS5 host layer, and the boot code; linked and signed in the build container like
# build-title.sh. Output (game-derived, so outside the repository): $MKW_WORK_DIR/base/ps5-title/PPSA99203/.
#   tools/ps5/build-mkw.sh
set -euo pipefail
. "$(dirname "$0")/env.sh"
W="$MKW_WORK_DIR/base"
OBJ="$W/ps5-obj"
mkdir -p "$OBJ/runtime"
export PATH="$PS5_LLVM_BIN:/opt/homebrew/bin:$PATH"
CC="$PS5_PAYLOAD_SDK/bin/prospero-clang"
for m in rtld main subsdk0 sdk; do
    echo "== $m"
    "$MKW_ROOT/tools/build/compile-lifted.sh" "$W/lifted/$m" "$OBJ/$m" 4 -O1
done
# Runtime, texture library (gfx/texture), PS5 host layer, boot code and the title's main.
RFLAGS="-O2 -fno-omit-frame-pointer -std=c11 -ffp-contract=off -mfma -mcx16 -Wall -Wno-unused-function -I $MKW_ROOT/recomp/rt -I $MKW_ROOT/runtime -I $MKW_ROOT/gfx/texture/include -I $MKW_ROOT/gfx/shader/include -I $MKW_WORK_DIR/vk-include"
for f in "$MKW_ROOT"/runtime/*.c "$MKW_ROOT"/gfx/texture/src/*.c "$MKW_ROOT/platform/ps5/host_ps5.c" "$MKW_ROOT/titles/mkw/mkw.c"; do
    $CC $RFLAGS -c "$f" -o "$OBJ/runtime/$(basename "$f" .c).o"
done
$CC $RFLAGS -DMKW_BOOT_NO_MAIN -c "$MKW_ROOT/tools/boot/boot.c" -o "$OBJ/runtime/boot.o"
echo "objects: $(du -sh "$OBJ" | cut -f1)"

mkdir -p "$W/ps5-title"
colima status >/dev/null 2>&1 || colima start --memory 4  # signing a ~300 MB title needs more than the 2 GiB default
docker run --rm -v "$MKW_VOLUME:/work" -v "$MKW_ROOT:/mkw:ro" -v "$OBJ:/obj:ro" -v "$W/ps5-title:/out" \
    -w /work/PS5_Vulkan "$MKW_IMAGE" bash -euo pipefail -c '
root=$PWD
sdk_root=$root/.deps/native/ps5-payload-sdk
native=$root/tooling/native
tool=$root/build/host/ps5-native-tool
archive=$root/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a
param=/mkw/titles/mkw/param.json
work=/work/mkw-build/mkw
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
"$sdk_root/bin/prospero-lld" "${radv_linker_script[@]}" --eh-frame-hdr "${radv_link_flags[@]}" \
    --version-script "$native/app-symbols.map" --exclude-libs=ALL -e _start -o "$work/llvm-pie.elf" \
    "$work/obj/app_crt.o" "$work/obj/app_cpp_runtime.o" /obj/runtime/*.o /obj/rtld/*.o /obj/main/*.o /obj/subsdk0/*.o /obj/sdk/*.o \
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
