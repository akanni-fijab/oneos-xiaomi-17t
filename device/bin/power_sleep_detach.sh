#!/system/bin/sh
# OneOS-17T Power Sleep Detach — KEY_POWER / host display OFF.
# Releases physical touch (EVIOCGRAB) FIRST and waits for its release marker, then
# detaches persistent presenter (releases ASurfaceControl + restores brightness async)
# and stops camera; keeps the warm guest, background audio sink + media bridge alive in RAM,
# writes power_sleep.state, and lets the supervisor arm the wake-watcher that auto-reattaches.
set -u

BASE="/data/adb/oneos-mi"
RUN="$BASE/run"
IPC="$RUN/ipc"
STATE="$RUN/power_sleep.state"
. "$BASE/bin/touch_release.sh"

[ -f "$RUN/touch_router.pid" ] && HAD_PIDFILES=1 || HAD_PIDFILES=0

# 1. Physical touch back to HyperOS immediately (EVIOCGRAB 0 + kernel fd release).
release_touch_router

# 2. Cancel any stale wake-watcher and stop camera helper (audio sink + media bridge stay alive).
pid_from_file "$RUN/wake_watcher.pid"
[ -n "$PID_FROM_FILE" ] && kill -TERM "$PID_FROM_FILE" 2>/dev/null || true
rm -f "$RUN/wake_watcher.pid" 2>/dev/null || true
pid_from_file "$RUN/camera_bridge.pid"; CAM_PID="$PID_FROM_FILE"
pid_from_file "$RUN/presenter.pid"; PR_PID="$PID_FROM_FILE"

# 3. Persistent presenter: detach (destroy/release ASurfaceControl, restore brightness async).
PRESENTER_KEPT=0
if presenter_ctl detach 2 >/dev/null 2>&1; then
    PRESENTER_KEPT=1
    rm -f "$IPC/frame.sock.shown" 2>/dev/null || true
else
    rm -f "$RUN/presenter.pid" 2>/dev/null || true
    [ -n "$PR_PID" ] && kill -TERM "$PR_PID" 2>/dev/null || true
fi
rm -f "$RUN/camera_bridge.pid" 2>/dev/null || true
[ -n "$CAM_PID" ] && kill -TERM "$CAM_PID" 2>/dev/null || true
if [ "$HAD_PIDFILES" = "0" ]; then
    # Fallback for helpers launched without pidfiles
    pkill -TERM -f 'oneos-watchdog.*--wake-watcher' 2>/dev/null || true
    pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-camera-bridge' 2>/dev/null || true
    if [ "$PRESENTER_KEPT" != "1" ]; then
        pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-display-presenter' 2>/dev/null || true
    fi
fi
# Restore exact host brightness/mode only if no persistent presenter handles it.
if [ "$PRESENTER_KEPT" != "1" ]; then
    [ -x "$BASE/bin/host_brightness_restore.sh" ] && /system/bin/sh "$BASE/bin/host_brightness_restore.sh" >/dev/null 2>&1 || true
    [ -x "$BASE/bin/host_refresh_restore.sh" ] && /system/bin/sh "$BASE/bin/host_refresh_restore.sh" >/dev/null 2>&1 || true
fi
for _p in "$PR_PID" "$CAM_PID"; do
    if [ -n "$_p" ] && kill -0 "$_p" 2>/dev/null; then
        if [ "$PRESENTER_KEPT" = "1" ] && [ "$_p" = "$PR_PID" ]; then
            continue
        fi
        kill -KILL "$_p" 2>/dev/null || true
    fi
done
rm -f "$RUN/watchdog.confirm" "$RUN/touch.grabbed" "$IPC/camera.sock" 2>/dev/null || true
if [ "$PRESENTER_KEPT" != "1" ]; then
    rm -f "$IPC/frame.sock" "$IPC/frame.sock.ctl" "$IPC/frame.sock.shown" 2>/dev/null || true
fi

GUEST=""
[ -f "$RUN/guest.name" ] && IFS= read -r GUEST < "$RUN/guest.name" 2>/dev/null || true
if [ -z "$GUEST" ] && [ -f "$RUN/session.state" ]; then
    GUEST=$(sed -n 's/^GUEST=//p' "$RUN/session.state" 2>/dev/null | head -n 1)
fi
now=$(date +%s 2>/dev/null || echo 0)
tmp="$STATE.tmp.$$"
{
    printf 'SLEEPING=1\nGUEST=%s\nPID=%s\nUPDATED=%s\n' "$GUEST" "$$" "$now"
} > "$tmp" 2>/dev/null || true
mv -f "$tmp" "$STATE" 2>/dev/null || { rm -f "$tmp"; echo "SLEEPING=1" > "$STATE" 2>/dev/null || true; }
if [ -f "$RUN/host_doze.state" ]; then
    /system/bin/cmd deviceidle unforce >/dev/null 2>&1 || true
    rm -f "$RUN/host_doze.state" 2>/dev/null || true
fi
if [ -w /sys/fs/cgroup/oneos_guest/cgroup.freeze ] && ! grep -q '^1$' "$IPC/audio.active" 2>/dev/null; then
    echo 1 > /sys/fs/cgroup/oneos_guest/cgroup.freeze 2>/dev/null || true
fi
if [ -n "$GUEST" ] && [ -x "$BASE/bin/session_state.sh" ]; then
    /system/bin/sh "$BASE/bin/session_state.sh" fullscreen "$GUEST" standby "" >/dev/null 2>&1 || true
fi
echo "ONEOS_POWER_SLEEP_DETACHED=1 guest=${GUEST:-unknown} (warm guest kept; wake-watcher will arm)"
exit 0
