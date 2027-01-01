#!/system/bin/sh
# Safely stops any guest processes, unmounts all mounts under /data/adb/oneos-mi,
# and detaches all loop devices recorded in /data/adb/oneos-mi/run/guest.loops.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
LOSETUP="/system/bin/losetup"
[ -x "$LOSETUP" ] || LOSETUP="$BB losetup"
HAD_GUEST=0
if [ -f "$BASE/run/guest.pid" ] || [ -f "$BASE/run/guest.name" ]; then
    HAD_GUEST=1
fi
GUEST_NAME=$(cat "$BASE/run/guest.name" 2>/dev/null || true)
SESSION_MODE=""
if [ -f "$BASE/run/session.state" ]; then
    [ -n "$GUEST_NAME" ] || GUEST_NAME=$(sed -n 's/^GUEST=//p' "$BASE/run/session.state" 2>/dev/null | head -n 1)
    SESSION_MODE=$(sed -n 's/^MODE=//p' "$BASE/run/session.state" 2>/dev/null | head -n 1)
fi
[ -n "$SESSION_MODE" ] || SESSION_MODE="fullscreen"

# Mark an explicit stop before signalling the watchdog/supervisor so the
# fullscreen supervisor does not mistake this for a warm Standby detach.
touch "$BASE/run/ipc/guest.stop" 2>/dev/null || true

# Release physical touch FIRST (EVIOCGRAB 0) before any other teardown or overlay hide.
. "$BASE/bin/touch_release.sh"
release_touch_router
stop_media_bridge

# Explicit stop cancels any wake-watcher and clears the power-sleep state.
pid_from_file "$BASE/run/wake_watcher.pid"
[ -n "$PID_FROM_FILE" ] && kill -TERM "$PID_FROM_FILE" 2>/dev/null || true
rm -f "$BASE/run/power_sleep.state" "$BASE/run/wake_watcher.pid" 2>/dev/null || true
# Terminate the persistent hot-standby presenter cleanly (it releases ASurfaceControl,
# sockets and restores host brightness on SIGTERM).
pid_from_file "$BASE/run/presenter.pid"; STOP_PR_PID="$PID_FROM_FILE"
rm -f "$BASE/run/presenter.pid" "$BASE/run/camera_bridge.pid" "$BASE/run/audio_sink.pid" "$BASE/run/net_ctl.pid" 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-watchdog' 2>/dev/null || true
pkill -TERM -f 'OneosMediaSession' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-media-proxy' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-display-presenter --width' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-camera-bridge' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-audio-sink' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-net-ctl' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-touch-router' 2>/dev/null || true
if [ -n "$STOP_PR_PID" ]; then
    _wi=0
    while [ "$_wi" -lt 30 ] && kill -0 "$STOP_PR_PID" 2>/dev/null; do
        sleep 0.02
        _wi=$((_wi + 1))
    done
fi
touch "$BASE/run/ipc/guest.stop" 2>/dev/null || true
rm -f "$BASE/run/ipc/audio.sock" "$BASE/run/ipc/audio.active" "$BASE/run/ipc/net_ctl.sock" "$BASE/run/ipc/net.gate" 2>/dev/null || true
rm -f "$BASE/run/power_sleep.state" "$BASE/run/wake_watcher.pid" "$BASE/run/touch.grabbed" \
      "$BASE/run/media_session.pid" "$BASE/run/media_evdev.pid" \
      "$BASE/run/ipc/frame.sock" "$BASE/run/ipc/frame.sock.ctl" "$BASE/run/ipc/frame.sock.shown" "$BASE/run/ipc/media.sock" 2>/dev/null || true

if [ -f "$BASE/run/host_doze.state" ]; then
    /system/bin/cmd deviceidle unforce >/dev/null 2>&1 || true
    rm -f "$BASE/run/host_doze.state" 2>/dev/null || true
fi
if [ -w /sys/fs/cgroup/oneos_guest/cgroup.freeze ]; then
    echo 0 > /sys/fs/cgroup/oneos_guest/cgroup.freeze 2>/dev/null || true
fi

# 1. Stop tracked guest PIDs if any
if [ -f "$BASE/run/guest.pid" ]; then
    GPID=$(cat "$BASE/run/guest.pid" 2>/dev/null || true)
    if [ -n "$GPID" ] && kill -0 "$GPID" 2>/dev/null; then
        kill -TERM -"$GPID" 2>/dev/null || kill -TERM "$GPID" 2>/dev/null || true
        sleep 1
        kill -KILL -"$GPID" 2>/dev/null || kill -KILL "$GPID" 2>/dev/null || true
    fi
    rm -f "$BASE/run/guest.pid"
fi
sleep 0.2
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-watchdog' 2>/dev/null || true
rm -f "$BASE/run/power_sleep.state" "$BASE/run/wake_watcher.pid" "$BASE/run/media_session.pid" "$BASE/run/media_evdev.pid" 2>/dev/null || true
pkill -KILL -f 'OneosMediaSession' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-media-proxy' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-touch-router' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-display-presenter' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-camera-bridge' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-audio-sink' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-net-ctl' 2>/dev/null || true
[ -x "$BASE/bin/host_brightness_restore.sh" ] && /system/bin/sh "$BASE/bin/host_brightness_restore.sh" 2>/dev/null || true
[ -x "$BASE/bin/host_refresh_restore.sh" ] && /system/bin/sh "$BASE/bin/host_refresh_restore.sh" 2>/dev/null || true
# NEVER scan /proc/*/mountinfo to kill PIDs! Android host daemons (vold/zygote/system_server)
# run in private mount namespaces with shared propagation and inherit host mountinfo entries.
# Only terminate processes whose argv[0] is under /data/oneos_bin/ (anchored so
# shell -c scripts containing the path are not matched), plus the tracked guest cgroup.
"$BB" pkill -KILL -f '^/data/oneos_bin/' 2>/dev/null || true
if [ -f "$BASE/run/guest.cgroup" ]; then
    CGDIR=$(cat "$BASE/run/guest.cgroup" 2>/dev/null || true)
    if [ "$CGDIR" = "/sys/fs/cgroup/oneos_guest" ] && [ -d "$CGDIR" ]; then
        if [ -f "$CGDIR/cgroup.kill" ]; then
            echo 1 > "$CGDIR/cgroup.kill" 2>/dev/null || true
        elif [ -f "$CGDIR/cgroup.procs" ]; then
            while read -r cp; do
                [ -n "$cp" ] && kill -KILL "$cp" 2>/dev/null || true
            done < "$CGDIR/cgroup.procs"
        fi
        sleep 0.2
        "$BB" find "$CGDIR" -depth -type d 2>/dev/null | while read -r d; do
            rmdir "$d" 2>/dev/null || true
        done
    fi
    rm -f "$BASE/run/guest.cgroup"
fi
sleep 0.2
rm -f "$BASE/run/watchdog.confirm" 2>/dev/null || true

# 2. Unmount deepest-first every mount point strictly under /data/adb/oneos-mi
MOUNTS=$(awk -v p="$BASE" '$5 == p || index($5, p "/") == 1 {print $5}' /proc/self/mountinfo | "$BB" sort -r)
for m in $MOUNTS; do
    "$BB" umount "$m" 2>/dev/null || "$BB" umount -l "$m" 2>/dev/null || true
done

# 3. Detach tracked AND any leaked loop devices strictly backed by /data/adb/oneos-mi/
# Retry a few times since lazy-unmounted namespaces/processes can release loops slightly later.
detach_one_loop() {
    _ld="$1"
    [ -n "$_ld" ] || return 0
    # Safety: only detach loops whose backing file is under /data/adb/oneos-mi/
    _backing=$(cat "/sys/block/$(basename "$_ld")/loop/backing_file" 2>/dev/null || true)
    case "$_backing" in
        /data/adb/oneos-mi/*) ;;
        *) return 0 ;;
    esac
    $LOSETUP -d "$_ld" 2>/dev/null || true
}

for lf in "$BASE/run/guest.loop" "$BASE/run/guest.loops"; do
    if [ -f "$lf" ]; then
        while read -r loopdev; do
            detach_one_loop "$loopdev"
        done < "$lf"
        rm -f "$lf"
    fi
done
_try=0
while [ "$_try" -lt 4 ]; do
    _loops=$("$BB" losetup -a 2>/dev/null | grep '/data/adb/oneos-mi/' | cut -d: -f1 || true)
    [ -z "$_loops" ] && break
    for loopdev in $_loops; do
        detach_one_loop "$loopdev"
    done
    _try=$((_try + 1))
    sleep 0.25
done
LOOPS_LEFT=$("$BB" losetup -a 2>/dev/null | grep -c '/data/adb/oneos-mi/' || true)

LEFT=$(awk -v p="$BASE" '$5 == p || index($5, p "/") == 1 {print $5}' /proc/self/mountinfo | wc -l)
rm -f "$BASE/run/guest.name" "$BASE/run/watchdog.triggered" 2>/dev/null || true
echo "GUEST STOP COMPLETE: remaining_mounts=$LEFT remaining_loops=${LOOPS_LEFT:-0}"

# If we just tore down a Native Mode session, bring HyperOS 4 services back.
# Guard prevents recursion when emergency_restore_host.sh calls guest_stop.sh.
if [ -f "$BASE/run/native.active" ] && [ "${ONEOS_RESTORING_HOST:-0}" != "1" ]; then
    ONEOS_RESTORING_HOST=1 /system/bin/sh "$BASE/bin/emergency_restore_host.sh"
elif [ "$HAD_GUEST" = "1" ] && [ "${ONEOS_RESTORING_HOST:-0}" != "1" ] && [ "$SESSION_MODE" != "native" ]; then
    SELINUX=$(getenforce 2>/dev/null || echo unknown)
    MOUNTS_LEFT=${LEFT:-0}
    RESTORE_OK=1
    [ "$MOUNTS_LEFT" = "0" ] || RESTORE_OK=0
    [ "${LOOPS_LEFT:-0}" = "0" ] || RESTORE_OK=0
    [ "$SELINUX" = "Enforcing" ] || RESTORE_OK=0
    now=$(date +%s 2>/dev/null || echo 0)
    _safe_guest=$(printf '%s' "$GUEST_NAME" | tr -c 'A-Za-z0-9_-' '_')
    _tmp="$BASE/run/last_restore.state.tmp.$$"
    {
        printf 'MODE=%s\n' "$SESSION_MODE"
        printf 'GUEST=%s\n' "$_safe_guest"
        printf 'RESTORE_OK=%s\n' "$RESTORE_OK"
        printf 'MOUNTS=%s\n' "$MOUNTS_LEFT"
        printf 'SELINUX=%s\n' "$SELINUX"
        printf 'LOOPS=%s\n' "${LOOPS_LEFT:-0}"
        printf 'NETD_RESTARTED=0\n'
        printf 'FAILED_SERVICES=\n'
        printf 'RESTORED_SERVICES=\n'
        printf 'UPDATED=%s\n' "$now"
    } > "$_tmp" 2>/dev/null || true
    mv -f "$_tmp" "$BASE/run/last_restore.state" 2>/dev/null || rm -f "$_tmp"
    if [ -x "$BASE/bin/session_state.sh" ]; then
        /system/bin/sh "$BASE/bin/session_state.sh" "$SESSION_MODE" "$GUEST_NAME" "stopped" "" >/dev/null 2>&1 || true
    fi
fi
