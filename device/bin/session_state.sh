#!/system/bin/sh
# Atomic session state writer read by the app/CLI boot-stage display.
# Usage: session_state.sh <mode> <guest> <phase> [error]
set -u

BASE="/data/adb/oneos-mi"
STATE="$BASE/run/session.state"
mode="${1:-}"
guest="${2:-}"
phase="${3:-}"
error="${4:-}"

[ -d "$BASE/run" ] || mkdir -p "$BASE/run" 2>/dev/null || true
now=$(date +%s 2>/dev/null || echo 0)
started="$now"
if [ -f "$STATE" ] && [ "$phase" != "starting" ]; then
    while IFS='=' read -r _k _v; do
        if [ "$_k" = "STARTED" ] && [ -n "$_v" ]; then started="$_v"; break; fi
    done < "$STATE" 2>/dev/null || true
fi
case "$error" in
    *'
'*|*'
'*) error=$(printf '%s' "$error" | tr '\n\r' '  ') ;;
esac
tmp="$STATE.tmp.$$"
{
    printf 'MODE=%s\nGUEST=%s\nPHASE=%s\nSTARTED=%s\nUPDATED=%s\nERROR=%s\n' \
        "$mode" "$guest" "$phase" "$started" "$now" "$error"
} > "$tmp" 2>/dev/null || exit 0
mv -f "$tmp" "$STATE" 2>/dev/null || rm -f "$tmp"
exit 0
