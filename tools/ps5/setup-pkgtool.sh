#!/usr/bin/env bash
# Fetch and build the packaging tools tools/ps5/make-pkg.sh uses for --format pkg and --format ffpkg
# (docs/PS5_PKG.md, docs/DEPENDENCIES.md). Everything goes under $MKW_WORK_DIR/tools, never into the repository:
#
#   pkg:   $MKW_WORK_DIR/tools/ps5upload          phantomptr/ps5upload at a pinned commit, sparse: only its two
#                                                 package crates (engine/crates/ps5upload-{pkg,fpkg}, GPL-3.0+)
#          $MKW_WORK_DIR/tools/ps5upload-fpkg     a workspace of just those crates, built natively with the user's
#                                                 Rust (crates.io downloads in $MKW_WORK_DIR/tools/cargo-home):
#                                                 bin/fpkg_build, bin/fpkg_verify, bin/tree_extract (its examples)
#   ffpkg: $MKW_WORK_DIR/tools/dotnet             .NET 10 SDK, user-local (Microsoft's dotnet-install.sh)
#          $MKW_WORK_DIR/tools/UFS2Tool           SvenGDK/UFS2Tool at the commit PS5_Vulkan pins (BSD-2-Clause),
#                                                 built into $MKW_WORK_DIR/tools/UFS2Tool-bin: ufs2tool
#
#   tools/ps5/setup-pkgtool.sh [pkg|ffpkg|all]     (default all; re-running only rebuilds what changed)
set -euo pipefail
. "$(dirname "$0")/env.sh"

what=${1:-all}
case "$what" in pkg|ffpkg|all) ;; *) echo "usage: $0 [pkg|ffpkg|all]" >&2; exit 2 ;; esac
tools="$MKW_WORK_DIR/tools"
ps5upload_rev=51660dbe9ff44f20eac4ec3896aaa97225aaa7ab   # main after v12.4.8 (2026-11-11)
ufs_rev=b5307a60d5b4e3a68ba680e0e33cfadf05017c77         # as PS5_Vulkan tools/setup-packaging-dependencies.sh
dotnet_install_sha=082f7685e156738a1b2e2ed8381a621870d4ce8e8c59278034556f05c186eb2e   # fetched 2026-11-11
mkdir -p "$tools"

fetch() {   # dir, url, rev, [sparse patterns...]: a shallow checkout of one pinned commit, refused if changed
    local dir=$1 url=$2 rev=$3
    shift 3
    if [ ! -d "$dir/.git" ]; then
        mkdir -p "$dir"
        git -C "$dir" init -q
        git -C "$dir" remote add origin "$url"
        if [ $# -gt 0 ]; then
            git -C "$dir" sparse-checkout init --no-cone
            git -C "$dir" sparse-checkout set "$@"
            git -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$rev"
        else
            git -C "$dir" fetch -q --depth 1 origin "$rev"
        fi
        git -C "$dir" checkout -q --detach FETCH_HEAD
    fi
    [ "$(git -C "$dir" rev-parse HEAD)" = "$rev" ] || { echo "setup-pkgtool: $dir is not at $rev" >&2; exit 1; }
    git -C "$dir" diff --quiet || { echo "setup-pkgtool: $dir has local changes" >&2; exit 1; }
}
stamp_ok() { [ -f "$1" ] && [ "$(cat "$1")" = "$2" ]; }

if [ "$what" != ffpkg ]; then
    command -v cargo >/dev/null || { echo "setup-pkgtool: no cargo (Rust) on PATH" >&2; exit 1; }
    src="$tools/ps5upload"
    fetch "$src" https://github.com/phantomptr/ps5upload.git "$ps5upload_rev" \
        /LICENSE /LICENSES/ /README.md /engine/Cargo.toml /engine/Cargo.lock \
        /engine/crates/ps5upload-fpkg/ /engine/crates/ps5upload-pkg/
    ws="$tools/ps5upload-fpkg" bin="$tools/ps5upload-fpkg/bin"
    want="$ps5upload_rev $(shasum -a 256 "$0" | awk '{print $1}')"
    if ! stamp_ok "$bin/.stamp" "$want"; then
        rm -rf "$ws/crates" "$bin"
        mkdir -p "$ws/crates" "$bin"
        cp -R "$src/engine/crates/ps5upload-fpkg" "$src/engine/crates/ps5upload-pkg" "$ws/crates/"
        cp "$src/engine/Cargo.lock" "$ws/Cargo.lock"   # upstream's pins; cargo drops what these crates do not use
        # The upstream workspace (engine/Cargo.toml) has members and path dependencies outside the sparse
        # checkout, so the two crates get a workspace of their own with upstream's shared values.
        cat > "$ws/Cargo.toml" <<'EOF'
# Made by tools/ps5/setup-pkgtool.sh: ps5upload's two package crates in a workspace of their own. The
# [workspace.package] and [workspace.dependencies] values are upstream's (engine/Cargo.toml).
[workspace]
members = ["crates/ps5upload-pkg", "crates/ps5upload-fpkg"]
resolver = "2"

[workspace.package]
edition = "2021"
license = "GPL-3.0-or-later"
version = "12.4.7"

[workspace.dependencies]
blake3 = { version = "1", features = ["rayon"] }
serde = { version = "1.0", features = ["derive"] }
serde_json = "1.0"
thiserror = "2.0"

[profile.release]
debug = false
EOF
        # -j 2: the Mac has 8 GB and the console session may be building too.
        (cd "$ws" && CARGO_HOME="$tools/cargo-home" CARGO_TARGET_DIR="$ws/target" nice cargo build --release -j 2 \
            -p ps5upload-fpkg --example fpkg_build --example fpkg_verify --example tree_extract >&2)
        for t in fpkg_build fpkg_verify tree_extract; do cp "$ws/target/release/examples/$t" "$bin/$t"; done
        rm -rf "$ws/target"   # intermediate objects
        echo "$want" > "$bin/.stamp"
    fi
    echo "$bin"
fi

if [ "$what" != pkg ]; then
    export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 DOTNET_SKIP_FIRST_TIME_EXPERIENCE=1
    export DOTNET_ROOT="$tools/dotnet" NUGET_PACKAGES="$tools/nuget"
    dotnet="$tools/dotnet/dotnet"
    if [ ! -x "$dotnet" ]; then
        mkdir -p "$tools/dotnet-install"
        script="$tools/dotnet-install/dotnet-install.sh"
        [ -f "$script" ] || curl -sSL -o "$script" https://dot.net/v1/dotnet-install.sh
        got=$(shasum -a 256 "$script" | awk '{print $1}')
        [ "$got" = "$dotnet_install_sha" ] || {
            echo "setup-pkgtool: dotnet-install.sh sha256 $got, recorded $dotnet_install_sha: check it, then update the script" >&2
            exit 1; }
        bash "$script" --channel 10.0 --install-dir "$tools/dotnet" --no-path
    fi
    fetch "$tools/UFS2Tool" https://github.com/SvenGDK/UFS2Tool.git "$ufs_rev"
    bin="$tools/UFS2Tool-bin"
    if ! stamp_ok "$bin/.stamp" "$ufs_rev" || [ ! -f "$bin/UFS2Tool.dll" ]; then
        rm -rf "$bin" "$tools/UFS2Tool/bin" "$tools/UFS2Tool/obj"
        "$dotnet" build "$tools/UFS2Tool/UFS2Tool.csproj" -c Release -o "$bin" --nologo -v quiet >&2
        echo "$ufs_rev" > "$bin/.stamp"
    fi
    printf '#!/bin/sh\nDOTNET_ROOT="%s" DOTNET_ROLL_FORWARD=Major exec "%s" "%s" "$@"\n' \
        "$tools/dotnet" "$dotnet" "$bin/UFS2Tool.dll" > "$bin/ufs2tool"
    chmod +x "$bin/ufs2tool"
    echo "$bin/ufs2tool"
fi
