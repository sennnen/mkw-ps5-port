#!/usr/bin/env bash
# PS5 home-screen art for the title (sce_sys/icon0.png, pic0.png, pic1.png, save_data.png), made from the user's own
# dump into $MKW_WORK_DIR/mkwr/art (game-derived: never in the repository). tools/ps5/build-mkwr.sh copies whatever
# is there into the title's sce_sys/, over the placeholder icon. Sources, best first:
#   1. the Switch title icon (control partition: icon_<Language>.dat, a JPEG) anywhere in $MKW_DUMP_DIR outside romfs
#   2. the game's UI textures in romfs Layout/: the title logo (TitleLogo_00 blarc, TitleLogoL_00) and a menu
#      background (GameMenu_02_00, 2560x1440), read by tools/ps5/make_art.py (ASTC decoded by macOS ImageIO)
#   3. a screenshot the port took of the user's game (logs/PPSA99203/**, or --shot)
# Sizes: icon0 512x512 and pic0/pic1 1920x1080 as the PS5 sce_sys convention has them. UNVERIFIED on PS5: which of
# pic0/pic1 the home screen shows (pic1 is the one usually seen behind the tile, so it is the darker one without the
# logo, for the system's text over it; pic0 carries the logo), and save_data.png's size (228x128 is the PS4's; the PS5 may want another or ignore it).
#   tools/ps5/make-art.sh [--shot IMAGE]     IMAGE: backgrounds from this picture instead of the romfs ones
set -euo pipefail
. "$(dirname "$0")/env.sh"
ART="$MKW_WORK_DIR/mkwr/art"
PY="$MKW_ROOT/tools/ps5/make_art.py"
shot=""
while [ $# -gt 0 ]; do
    case "$1" in
    --shot) shot="$2"; shift ;;
    -h|--help) sed -n '2,13p' "$0"; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
[ -z "$shot" ] || [ -f "$shot" ] || { echo "--shot $shot: no such file" >&2; exit 2; }
command -v magick >/dev/null || { echo "ImageMagick (magick) is needed" >&2; exit 1; }
mkdir -p "$ART"
tmp=$(mktemp -d "$MKW_WORK_DIR/mkwr/art-tmp.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

# 1. the Switch icon (a JPEG, 256 or 1024 square), English first
icon=""
while IFS= read -r f; do
    [ "$(head -c 3 "$f" | xxd -p)" = ffd8ff ] || continue
    icon="$f"; case "$f" in *AmericanEnglish*|*BritishEnglish*) break ;; esac
done < <(find "$MKW_DUMP_DIR" -maxdepth 5 -path '*/romfs' -prune -o -type f \( -iname 'icon_*.dat' -o -iname 'icon*.jpg' \) -print 2>/dev/null)

# 2. romfs textures (an update's romfs first, when there is one)
logo="" bg="" bgcrop="" sqcrop=""
for rf in "$MKW_DUMP_DIR/update/romfs" "$MKW_DUMP_DIR/base/romfs"; do
    L="$rf/Layout"
    if [ -z "$logo" ] && [ -f "$L/TitleLogo_00.Nin_Ounce_NVN2.blarc.zs" ] &&
        python3 -I "$PY" extract "$L/TitleLogo_00.Nin_Ounce_NVN2.blarc.zs" 'TitleLogoL_00^w' "$tmp/logo.png"; then
        logo="$tmp/logo.png"
    fi
    if [ -z "$bg" ] && [ -z "$shot" ] && [ -f "$L/GameMenu_02_00.Nin_Ounce_NVN2.bntx.zs" ] &&
        python3 -I "$PY" extract "$L/GameMenu_02_00.Nin_Ounce_NVN2.bntx.zs" GameMenu_02_00 "$tmp/bg.png"; then
        # the left of the menu art fades to black (the menu's buttons sit there): keep the top right 1600x900, and for
        # square crops the right 1440x1440
        bg="$tmp/bg.png" bgcrop="1600x900+960+0" sqcrop="1440x1440+1110+0"
    fi
done

# 3. a screenshot of the port (the 1920x1080 one if it is there, else the largest)
if [ -z "$bg" ]; then
    if [ -z "$shot" ]; then
        d="$MKW_ROOT/logs/PPSA99203"
        if [ -f "$d/shots/r66-4k-full.jpg" ]; then shot="$d/shots/r66-4k-full.jpg"
        else shot=$(find "$d" -type f \( -iname '*.png' -o -iname '*.jpg' \) ! -iname '*sheet*' -print0 2>/dev/null |
                    xargs -0 ls -S 2>/dev/null | head -n 1 || true); fi
    fi
    [ -n "$shot" ] && [ -f "$shot" ] || {
        echo "no art source: no icon_*.dat in $MKW_DUMP_DIR, no Layout/GameMenu_02_00 in its romfs, no screenshot in" \
             "logs/PPSA99203 (give one with --shot)" >&2; exit 1; }
    magick "$shot" -auto-orient -alpha off "$tmp/bg.png"
    bg="$tmp/bg.png" bgcrop="" sqcrop=""
fi
src_bg="${logo:+romfs title logo (TitleLogoL_00) over }$([ -n "$bgcrop" ] && echo "romfs GameMenu_02_00" || echo "screenshot $shot")"

# 16:9 and square cuts of the background
if [ -n "$bgcrop" ]; then
    magick "$bg" -alpha off -crop "$bgcrop" +repage "$tmp/wide.png"
    magick "$bg" -alpha off -crop "$sqcrop" +repage "$tmp/square.png"
else
    magick "$bg" -alpha off -gravity center -resize 1920x1080^ -extent 1920x1080 "$tmp/wide.png"
    side=$(magick identify -format '%[fx:min(w,h)]' "$bg")
    magick "$bg" -alpha off -gravity center -extent "${side}x${side}" +repage "$tmp/square.png"
fi
put() {   # put NAME LOGO_WIDTH GRAVITY GEOMETRY MAGICK_ARGS..: the image, the logo over it (when there is one), then
          # $ART/NAME as an 8-bit RGB PNG without metadata (written aside first, so a failure leaves the old one)
    local name="$1" lw="$2" grav="$3" geom="$4"; shift 4
    magick "$@" -alpha off "$tmp/$name"
    [ -z "$logo" ] || [ "$lw" = 0 ] ||
        magick "$tmp/$name" '(' "$logo" -resize "${lw}x" ')' -gravity "$grav" -geometry "$geom" -composite "$tmp/$name"
    magick "$tmp/$name" -alpha off -depth 8 -strip "PNG24:$tmp/$name.out"
    mv "$tmp/$name.out" "$ART/$name"
}

if [ -n "$icon" ]; then
    put icon0.png 0 center +0+0 "$icon" -resize '512x512!'
    src_icon="Switch title icon ($icon)"
else
    put icon0.png 488 center +0+0 "$tmp/square.png" -resize '512x512!' -brightness-contrast -6x0
    src_icon="$src_bg"
fi
put pic0.png 1100 center +0-20 "$tmp/wide.png" -resize '1920x1080!'
put pic1.png 0 center +0+0 "$tmp/wide.png" -resize '1920x1080!' -brightness-contrast -10x0 \
    '(' -size 1920x1080 'gradient:rgba(0,0,0,0)-rgba(0,0,0,0.5)' ')' -composite
put save_data.png 210 center +0+0 "$tmp/wide.png" -resize '228x128!'   # PS4 size; UNVERIFIED for the PS5

# check: exact sizes, 8-bit PNG
bad=0
for f in icon0.png:512x512 pic0.png:1920x1080 pic1.png:1920x1080 save_data.png:228x128; do
    got=$(magick identify -format '%m %wx%h %z' "$ART/${f%%:*}")
    [ "$got" = "PNG ${f#*:} 8" ] || { echo "$ART/${f%%:*}: $got, want PNG ${f#*:} 8-bit" >&2; bad=1; }
    echo "$ART/${f%%:*}: $got"
done
echo "icon0: $src_icon"
echo "pic0, pic1, save_data: $src_bg"
exit "$bad"
