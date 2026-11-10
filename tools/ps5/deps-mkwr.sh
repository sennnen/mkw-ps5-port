#!/usr/bin/env bash
# The libraries mkw-recomp's runtime links (D-054), built for the PS5 with the payload SDK's compiler: zstd, xxHash,
# Opus and libvpx (VP9 decoder only, generic C: no nasm here). Sources are fetched at pinned versions into
# $MKW_WORK_DIR/ps5-deps/src; headers and static libraries land in $MKW_WORK_DIR/ps5-deps/prefix. Licences:
# docs/DEPENDENCIES.md (zstd BSD-3, xxHash BSD-2, Opus BSD-3, libvpx BSD-3). Two jobs at a time (8 GB Mac).
#   tools/ps5/deps-mkwr.sh [zstd|xxhash|opus|vpx ...]   (default: all)
set -euo pipefail
. "$(dirname "$0")/env.sh"
D="$MKW_WORK_DIR/ps5-deps"
SRC="$D/src" PFX="$D/prefix"
mkdir -p "$SRC" "$PFX/include" "$PFX/lib"
export PATH="$PS5_LLVM_BIN:/opt/homebrew/bin:$PATH"
CC="$PS5_PAYLOAD_SDK/bin/prospero-clang"
AR="$PS5_PAYLOAD_SDK/bin/prospero-ar"
CFLAGS="-O2 -march=x86-64-v3 -ffunction-sections -fdata-sections"
J=2

fetch() {   # name url dir
    [ -d "$SRC/$3" ] && return
    echo "== fetch $1"
    curl -sfL "$2" -o "$SRC/$1.tar.gz"
    tar -xzf "$SRC/$1.tar.gz" -C "$SRC"
    rm -f "$SRC/$1.tar.gz"
}

build_zstd() {
    fetch zstd https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz zstd-1.5.7
    local s="$SRC/zstd-1.5.7/lib" o="$D/obj/zstd"
    mkdir -p "$o"
    for f in "$s"/common/*.c "$s"/compress/*.c "$s"/decompress/*.c; do
        "$CC" $CFLAGS -DZSTD_DISABLE_ASM -DZSTD_MULTITHREAD=0 -DZSTD_TRACE=0 -I"$s" -I"$s/common" -c "$f" -o "$o/$(basename "$f" .c).o"
    done
    rm -f "$PFX/lib/libzstd.a"
    "$AR" rcs "$PFX/lib/libzstd.a" "$o"/*.o
    cp "$s/zstd.h" "$s/zstd_errors.h" "$s/zdict.h" "$PFX/include/"
}

build_xxhash() {
    fetch xxhash https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.3.tar.gz xxHash-0.8.3
    local s="$SRC/xxHash-0.8.3" o="$D/obj/xxhash"
    mkdir -p "$o"
    "$CC" $CFLAGS -c "$s/xxhash.c" -o "$o/xxhash.o"
    rm -f "$PFX/lib/libxxhash.a"
    "$AR" rcs "$PFX/lib/libxxhash.a" "$o/xxhash.o"
    cp "$s/xxhash.h" "$PFX/include/"
}

build_opus() {
    fetch opus https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz opus-1.5.2
    local b="$D/obj/opus"
    rm -rf "$b"
    "$PS5_PAYLOAD_SDK/bin/prospero-cmake" -S "$SRC/opus-1.5.2" -B "$b" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_FLAGS="$CFLAGS" -DOPUS_BUILD_SHARED_LIBRARY=OFF -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF \
        -DOPUS_INSTALL_PKG_CONFIG_MODULE=OFF -DOPUS_INSTALL_CMAKE_CONFIG_MODULE=OFF -DOPUS_STACK_PROTECTOR=OFF \
        -DOPUS_FORTIFY_SOURCE=OFF -DCMAKE_INSTALL_PREFIX="$PFX" >/dev/null
    cmake --build "$b" -j "$J" >/dev/null
    cmake --install "$b" >/dev/null
}

build_vpx() {
    fetch libvpx https://github.com/webmproject/libvpx/archive/refs/tags/v1.15.2.tar.gz libvpx-1.15.2
    local b="$D/obj/vpx"
    rm -rf "$b"
    mkdir -p "$b"
    (cd "$b" && CC="$CC" CXX="$PS5_PAYLOAD_SDK/bin/prospero-clang++" AR="$AR" LD="$CC" \
        STRIP="$PS5_PAYLOAD_SDK/bin/prospero-strip" CFLAGS="$CFLAGS" \
        "$SRC/libvpx-1.15.2/configure" --target=generic-gnu --prefix="$PFX" --disable-vp8 --disable-vp9-encoder \
        --enable-vp9-decoder --disable-examples --disable-tools --disable-docs --disable-unit-tests \
        --disable-install-bins --disable-install-srcs --enable-static --disable-shared --disable-libyuv \
        --disable-webm-io --enable-pic >/dev/null &&
        make -j "$J" >/dev/null && make install >/dev/null)
}

for what in ${@:-zstd xxhash opus vpx}; do
    echo "== $what"
    "build_$what"
done
ls -la "$PFX/lib"
