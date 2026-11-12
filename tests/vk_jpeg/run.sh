#!/usr/bin/env bash
# vk_jpeg.c against ffmpeg: encodes test pictures (odd sizes too, RGBA and BGRA), decodes them with ffmpeg and
# checks the PSNR. Needs ffmpeg. tests/vk_jpeg/run.sh
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src="$here/../../mkwr/runtime/gfx/vk/diag"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cc -O2 -std=c11 -Wall -Wextra -I"$src" "$here/jpeg_test.c" "$src/vk_jpeg.c" -o "$tmp/jt"
fail=0
for size in 1280x720 960x540 334x78; do
    w=${size%x*} h=${size#*x}
    ffmpeg -v error -f lavfi -i "testsrc2=size=$size:duration=1" -frames:v 1 -pix_fmt rgba -f rawvideo -y "$tmp/in.rgba"
    for fmt in rgba bgra; do
        if [ $fmt = bgra ]; then
            ffmpeg -v error -f rawvideo -pix_fmt rgba -s $size -i "$tmp/in.rgba" -pix_fmt bgra -f rawvideo -y "$tmp/in.raw"
            "$tmp/jt" "$tmp/in.raw" $w $h 85 "$tmp/o.jpg" bgra
        else
            "$tmp/jt" "$tmp/in.rgba" $w $h 85 "$tmp/o.jpg"
        fi
        psnr=$(ffmpeg -v info -i "$tmp/o.jpg" -f rawvideo -pix_fmt rgba -s $size -i "$tmp/in.rgba" \
            -lavfi "[0:v]format=rgba[a];[a][1:v]psnr" -f null - 2>&1 | grep -oE 'average:[0-9.]+' | cut -d: -f2)
        echo "  $size $fmt PSNR $psnr dB"
        awk -v p="$psnr" 'BEGIN{exit !(p > 30)}' || { echo "FAIL: $size $fmt"; fail=1; }
    done
done
[ $fail = 0 ] && echo "vk_jpeg: ok"
exit $fail
