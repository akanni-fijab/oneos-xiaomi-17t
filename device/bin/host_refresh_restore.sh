#!/system/bin/sh
# Restores the exact HyperOS refresh-rate settings snapshot saved by
# oneos-display-presenter and clears the runtime touch-boost lock.
# Safe to call repeatedly; removes the state file after restoring.
set -u

BASE="/data/adb/oneos-mi"
SF="$BASE/run/host_refresh.state"
[ -f "$SF" ] || { echo "HOST_REFRESH_RESTORE=noop"; exit 0; }

BIN="$BASE/bin/oneos-display-presenter"
if [ -x "$BIN" ]; then
    OUT=$(timeout 5 "$BIN" --restore-refresh 2>/dev/null || true)
    if [ -n "$OUT" ]; then
        printf '%s\n' "$OUT"
    fi
    [ -f "$SF" ] || exit 0
fi

# Fallback when the presenter helper is unavailable.
restore_key() {
    _scope="$1"; _key="$2"
    _val=$(sed -n "s/^${_key}=//p" "$SF" 2>/dev/null | head -n 1)
    if [ -n "$_val" ]; then
        timeout 3 /system/bin/settings put "$_scope" "$_key" "$_val" 2>/dev/null || true
    fi
}
restore_key system peak_refresh_rate
restore_key system min_refresh_rate
restore_key system is_smart_fps
restore_key system plugin_refresh_rate
restore_key system thermal_limit_refresh_rate
restore_key secure user_refresh_rate
restore_key secure miui_refresh_rate
restore_key secure miui_refresh_rate_convert
restore_key secure mimotion_pwm_enable
rm -f "$SF" 2>/dev/null || true
echo "HOST_REFRESH_RESTORED fallback=1 lock=0"
exit 0
