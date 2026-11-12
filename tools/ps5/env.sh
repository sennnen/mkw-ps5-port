# Sourced by every tool: loads config/local.env and sets defaults.
MKW_ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]:-$0}")/../.." && pwd)
# MKW_DUMP_DIR and MKW_WORK_DIR already in the environment win over local.env (tools/pkgbuilder passes a normalised dump)
_mkw_env_dump=${MKW_DUMP_DIR-} _mkw_env_work=${MKW_WORK_DIR-}
if [ -f "$MKW_ROOT/config/local.env" ]; then
    set -a; . "$MKW_ROOT/config/local.env"; set +a
    [ -z "$_mkw_env_dump" ] || MKW_DUMP_DIR=$_mkw_env_dump
    [ -z "$_mkw_env_work" ] || MKW_WORK_DIR=$_mkw_env_work
else
    echo "config/local.env missing: copy config/local.env.example and fill it in" >&2
    return 2 2>/dev/null || exit 2
fi
: "${PS5_ELFLDR_PORT:=9021}" "${PS5_KLOG_PORT:=3232}" "${PS5_FTP_PORT:=2121}" "${PS5_CTL_PORT:=9111}"
MKW_LOGS="$MKW_ROOT/logs"
MKW_IMAGE=mkw-ps5-build
MKW_VOLUME=mkw-ps5work
mkdir -p "$MKW_LOGS"
export MKW_ROOT MKW_LOGS MKW_IMAGE MKW_VOLUME
