#!/system/bin/sh
# Restores the exact HyperOS brightness/auto-mode snapshot saved by oneos-display-presenter.
# Uses the native Binder restore helper first (clears temporary brightness + restores mode),
# then falls back to settings CLI only if the helper could not consume the state file.
# Safe to call repeatedly; removes the state file after restoring.
set -u

BASE="/data/adb/oneos-mi"
SF="$BASE/run/host_brightness.state"
[ -f "$SF" ] || { echo "HOST_BRIGHTNESS_RESTORE=noop"; exit 0; }

BIN="$BASE/bin/oneos-display-presenter"
if [ -x "$BIN" ]; then
    OUT=$(timeout 5 "$BIN" --restore-brightness 2>/dev/null || true)
    if [ -n "$OUT" ]; then
        printf '%s\n' "$OUT"
    fi
    [ -f "$SF" ] || exit 0
fi

ORIG_B=$(sed -n 's/^BRIGHTNESS=//p' "$SF" 2>/dev/null | head -n 1)
ORIG_M=$(sed -n 's/^MODE=//p' "$SF" 2>/dev/null | head -n 1)
case "$ORIG_B" in ''|*[!0-9]*) ORIG_B="" ;; esac
case "$ORIG_M" in ''|*[!0-9]*) ORIG_M="" ;; esac
if [ -n "$ORIG_B" ] && [ "$ORIG_B" -le 255 ] 2>/dev/null; then
    timeout 3 /system/bin/settings put system screen_brightness "$ORIG_B" 2>/dev/null || true
fi
if [ -n "$ORIG_M" ] && [ "$ORIG_M" = "1" -o "$ORIG_M" = "0" ] 2>/dev/null; then
    timeout 3 /system/bin/settings put system screen_brightness_mode "$ORIG_M" 2>/dev/null || true
fi
rm -f "$SF" 2>/dev/null || true
echo "HOST_BRIGHTNESS_RESTORED brightness=${ORIG_B:-unknown} mode=${ORIG_M:-unknown}"
exit 0
