#!/usr/bin/env bash
# After each console restart and jailbreak (elfldr listening): send the service payloads (klog,
# FTP, title control), start capturing klog into logs/klog.txt, and print the console's status.
# Safe to re-run: services already listening are not sent again.
set -euo pipefail
. "$(dirname "$0")/env.sh"
H=$PS5_HOST
if ! nc -z -G 3 "$H" "$PS5_ELFLDR_PORT" 2>/dev/null; then
    if ping -c 1 -t 2 "$H" >/dev/null 2>&1; then
        echo "console answers at $H but no ELF loader on port $PS5_ELFLDR_PORT: run the jailbreak first"
    else
        echo "console not reachable at $H: is it on (not in rest mode) and on the network?"
    fi
    exit 1
fi
service_port() {
    case "$1" in
        klogsrv*) echo "$PS5_KLOG_PORT" ;;
        ftpsrv*) echo "$PS5_FTP_PORT" ;;
        ps5vkctl*) echo "$PS5_CTL_PORT" ;;
        *) echo 0 ;;
    esac
}
for p in $PS5_SERVICE_PAYLOADS; do
    port=$(service_port "$(basename "$p")")
    if [ "$port" != 0 ] && nc -z -G 2 "$H" "$port" 2>/dev/null; then
        echo "$(basename "$p"): already listening on $port"
    else
        nc -w 3 "$H" "$PS5_ELFLDR_PORT" < "$p" | tail -1 || true
        echo "$(basename "$p"): sent"
        sleep 1
    fi
done
"$MKW_ROOT/tools/ps5/klog.sh" start

# Homebrew title support: etaHEN (which loads kstuff, needed for fake-signed titles) and
# ShadowMountPlus (registers /data/homebrew/<TITLE> folders). Both are loaded from the console's
# own storage through elfldr, as in the framegen project, when the process list lacks them.
[ -f "$MKW_ROOT/build/ps5/ps.elf" ] || make -s -C "$MKW_ROOT/payloads" ../build/ps5/ps.elf
procs=$(nc -w 20 "$H" "$PS5_ELFLDR_PORT" < "$MKW_ROOT/build/ps5/ps.elf" | awk '{print $NF}')
# etaHEN's processes are named payload.elf; its own FTP server (port 1337, FTP=1 in
# /data/etaHEN/config.ini) shows it is running. Loading it twice restarts its services.
if ! nc -z -G 2 "$H" "${PS5_ETAHEN_FTP_PORT:-1337}" 2>/dev/null; then
    echo "etaHEN not running: loading ${PS5_ETAHEN:-file:/data/ps5_autoloader/etaHEN-2.5B.bin}"
    echo "${PS5_ETAHEN:-file:/data/ps5_autoloader/etaHEN-2.5B.bin}" | nc -w 5 "$H" "$PS5_ELFLDR_PORT" | tail -1 || true
    sleep 25
else
    echo "etaHEN: running"
fi
if ! grep -q -i shadowmount <<< "$procs"; then
    echo "ShadowMountPlus not running: loading ${PS5_SMP:-file:/data/ps5_autoloader/shadowmountplus.elf}"
    echo "${PS5_SMP:-file:/data/ps5_autoloader/shadowmountplus.elf}" | nc -w 5 "$H" "$PS5_ELFLDR_PORT" | tail -1 || true
    sleep 15
else
    echo "ShadowMountPlus: running"
fi
# kstuffctl (D-112): kstuff paused while our title runs, resumed when it is gone. Loaded with MKW_KSTUFF_PAUSE=1 or
# MKW_KSTUFF_AUTO=1.
KP=${PS5_KSTUFF_PORT:-9112}
if [ "${MKW_KSTUFF_PAUSE:-0}" = 1 ] || [ "${MKW_KSTUFF_AUTO:-0}" = 1 ]; then
    if nc -z -G 2 "$H" "$KP" 2>/dev/null; then
        echo "kstuffctl: already listening on $KP"
    else
        make -s -C "$MKW_ROOT/payloads" ../build/ps5/kstuffctl.elf || true   # rebuilt when its source changed
        nc -w 3 "$H" "$PS5_ELFLDR_PORT" < "$MKW_ROOT/build/ps5/kstuffctl.elf" | tail -1 || true
        echo "kstuffctl.elf: sent"
        sleep 2
    fi
fi
# Auto mode (D-113): kstuffctl pauses by itself once a listed title has run MKW_KSTUFF_AUTO_SECS (12) seconds, so
# home-screen launches get the pause too. MKW_KSTUFF_AUTO=1 on, =0 off, unset: left as it is (kstuffctl starts off).
case "${MKW_KSTUFF_AUTO:-}" in
    1) printf 'kstuff auto on %s %s\n' "${MKW_KSTUFF_AUTO_TITLES:-PPSA99203}" "${MKW_KSTUFF_AUTO_SECS:-12}" |
           nc -w 10 "$H" "$KP" | sed 's/^/kstuffctl: /' || true ;;
    0) printf 'kstuff auto off\n' | nc -w 10 "$H" "$KP" | sed 's/^/kstuffctl: /' || true ;;
esac
# A kstuff left paused with nothing running refuses every fake-signed launch (0x80020008): resume it.
if nc -z -G 2 "$H" "$KP" 2>/dev/null; then
    ks=$(printf 'kstuff status\n' | nc -w 10 "$H" "$KP" || true)
    echo "kstuffctl: $ks"
    case "$ks" in
        *"kstuff paused "*|*"kstuff partly-paused "*)
            if printf 'status\n' | nc -w 10 "$H" "$PS5_CTL_PORT" | grep -q '^ok idle'; then
                printf 'kstuff resume up.sh: paused with no application running\n' | nc -w 10 "$H" "$KP" || true
            fi ;;
    esac
fi
printf 'status\n' | nc -w 10 "$H" "$PS5_CTL_PORT" || echo "(control payload did not answer)"
