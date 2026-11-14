#!/usr/bin/env bash
# Install a package on the console from the Mac (D-138): FTP it to /data/pkg/, then payloads/pkginst offers it to the
# system installer (sceAppInstUtilInstallByPackage) as /user/data/pkg/<name> with ShellCore's authid, the form firmware
# 9.00 takes. Waits until /user/app/<TITLEID>/app.pkg has the package's size.
#   tools/ps5/install-pkg.sh PKG [--no-copy] [--title TITLEID]
# --no-copy: the file is already in /data/pkg/ under PKG's base name. The title id comes from the file name, which
# make-pkg.sh makes the content id (UP9000-PPSA99204_00-...), else from --title. Nothing of the folder title is touched.
set -euo pipefail
. "$(dirname "$0")/env.sh"
pkg=${1:?usage: install-pkg.sh PKG [--no-copy] [--title TITLEID]}
shift
copy=1 title=""
while [ $# -gt 0 ]; do
    case $1 in --no-copy) copy=0 ;; --title) title=$2; shift ;; *) echo "install-pkg: unknown $1" >&2; exit 2 ;; esac
    shift
done
F="ftp://$PS5_HOST:$PS5_FTP_PORT"
name=$(basename "$pkg")
size=$(stat -f %z "$pkg")
[ -n "$title" ] || title=$(printf '%s' "$name" | sed -n 's/^[A-Z0-9]\{6\}-\([A-Z]\{4\}[0-9]\{5\}\)_00-.*/\1/p')
[ -n "$title" ] || { echo "install-pkg: no title id in the name $name: give --title" >&2; exit 2; }
echo "install-pkg: $name ($size bytes), title $title"
if [ $copy = 1 ]; then
    curl -s -m 7200 -T "$pkg" --ftp-create-dirs "$F/data/pkg/$name"
fi
have=$(curl -s "$F/data/pkg/" | awk -v n="$name" '$NF == n {print $5}')
[ "$have" = "$size" ] || { echo "install-pkg: /data/pkg/$name has ${have:-no} bytes, not $size" >&2; exit 1; }
make -s -C "$MKW_ROOT/payloads" ../build/ps5/pkginst.elf
tmp=$(mktemp); trap 'rm -f "$tmp"' EXIT
echo "/data/pkg/$name" > "$tmp"
curl -s -T "$tmp" "$F/data/pkg/pkginst.txt"
nc -w 5 "$PS5_HOST" "$PS5_ELFLDR_PORT" < "$MKW_ROOT/build/ps5/pkginst.elf" > /dev/null
# The system copies the package into /user/app/<title>/app.pkg in the background
for _ in $(seq 1 720); do
    got=$(curl -s "$F/user/app/$title/" | awk '$NF == "app.pkg" {print $5}')
    if [ "${got:-0}" -ge "$size" ] 2>/dev/null; then echo "install-pkg: installed: /user/app/$title/app.pkg ($got bytes)"; exit 0; fi
    sleep 5
done
echo "install-pkg: /user/app/$title/app.pkg did not reach $size bytes in an hour (the klog's [pkginst] lines say what the system answered)" >&2
exit 1
