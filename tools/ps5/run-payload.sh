#!/usr/bin/env bash
# Send a payload to elfldr and stream its output back (elfldr connects the payload's stdout and
# stderr to the sending socket). Output is also saved to logs/<name>-<time>.log.
#   tools/ps5/run-payload.sh build/ps5/hello.elf [timeout-seconds]
set -euo pipefail
. "$(dirname "$0")/env.sh"
elf=${1:?usage: run-payload.sh <payload.elf> [timeout]}
timeout=${2:-120}
nc -z -G 3 "$PS5_HOST" "$PS5_ELFLDR_PORT" 2>/dev/null || { echo "no ELF loader at $PS5_HOST:$PS5_ELFLDR_PORT (run tools/ps5/up.sh)"; exit 1; }
name=$(basename "$elf" .elf)
out="$MKW_LOGS/$name-$(date +%Y%m%d-%H%M%S).log"
# -w: give up after `timeout` seconds without output; the loader closes the socket when the
# payload exits.
nc -w "$timeout" "$PS5_HOST" "$PS5_ELFLDR_PORT" < "$elf" | tee "$out"
echo "(saved to $out)"
