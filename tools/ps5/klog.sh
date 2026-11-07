#!/usr/bin/env bash
# Console log capture into logs/klog.txt: klog.sh start | stop | status
# The capture is a background nc on the klog service; it can die silently (seen after about an
# hour in the framegen project), so `start` restarts it if the file has gone quiet.
set -euo pipefail
. "$(dirname "$0")/env.sh"
log="$MKW_LOGS/klog.txt"
pat="nc $PS5_HOST $PS5_KLOG_PORT"
case "${1:-status}" in
start)
    pkill -f "$pat" 2>/dev/null || true
    (nohup nc "$PS5_HOST" "$PS5_KLOG_PORT" >> "$log" 2>/dev/null &)
    sleep 1
    pgrep -f "$pat" >/dev/null && echo "klog capture running -> $log" || { echo "klog capture failed"; exit 1; } ;;
stop) pkill -f "$pat" 2>/dev/null || true; echo "klog capture stopped" ;;
status) pgrep -f "$pat" >/dev/null && echo "klog capture running" || echo "klog capture not running" ;;
esac
