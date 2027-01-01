#!/system/bin/sh
# OneOS Xiaomi 17T Phase 2 v2 — Zero-Stop 120 Hz DMA-BUF Fullscreen + Multi-Touch + <1s Standby Launcher
# Target: Xiaomi 17T (chagall / MT6899 / Mali-G720 MC8 / HyperOS 4 / Android 17 SDK 37)
#
# Safety guarantees (LOCKED BOOTLOADER + SHARK-EN KERNELSU TEMP-ROOT):
#   - NEVER stops host SurfaceFlinger, zygote, system_server, netd, or wificond.
#   - Wireless ADB & Wi-Fi stay 100% online throughout the entire session.
#   - Host HyperOS 4 stays completely untouched while guest OS boots in background.
#   - Dual safety watchdog is ALWAYS armed BEFORE fullscreen presentation & touch grab begin:
#       1) Vol+ & Vol- held 3 seconds (mtk-pmic-keys event0) -> immediate <16ms return to HyperOS 4
#       2) Automatic return timer (default 60s, disarmed by default auto_confirm=1) -> returns unless confirmed
#   - ONEOS_STANDBY=1 (default): returning to HyperOS 4 keeps guest warm in RAM for <1s instant resume.
#     Power button = warm sleep (detach + restore host brightness + wake-watcher auto-reattach on unlock).
#     Vol+ & Vol- 3s = explicit exit (never auto-reattach).
#     Use `oneos-mi stop` (or ONEOS_STANDBY=0) for Full Stop (frees 100% RAM & mounts).

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
GUEST="${ONEOS_GUEST:-aosp17}"
TIMEOUT="${ONEOS_TIMEOUT:-60}"
HOLD_MS="${ONEOS_HOLD_MS:-3000}"
REFRESH_HZ="${ONEOS_REFRESH_HZ:-120}"
STANDBY="${ONEOS_STANDBY:-1}"
AUTO_CONFIRM="${ONEOS_AUTO_CONFIRM:-1}"
BOOT_WAIT="${ONEOS_BOOT_WAIT:-220}"
DRY_RUN="${ONEOS_DRY_RUN:-0}"
RUN_DIR="$BASE/run"
IPC_DIR="$RUN_DIR/ipc"
LOG="$BASE/logs/fullscreen-${GUEST}.log"
STATE_SCRIPT="$BASE/bin/session_state.sh"
STATE_ERROR=""
LOCK_FILE="$RUN_DIR/fullscreen.lock"
LOCK_HELD=0
PRESENTER_CTL="$IPC_DIR/frame.sock.ctl"
. "$BASE/bin/touch_release.sh"

case "$GUEST" in
    ''|*[!A-Za-z0-9_-]*) echo "ERROR: invalid guest id: $GUEST" >&2; exit 2 ;;
esac
[ "${#GUEST}" -le 32 ] || { echo "ERROR: guest id too long" >&2; exit 2; }

BASE_EPOCH_MS=0
BASE_MONO_MS=0
read_uptime_ms() {
    UPTIME_MS=0
    if read -r _ut _ < /proc/uptime 2>/dev/null; then
        _us=${_ut%.*}
        _uf=${_ut#*.}
        _uf="${_uf}00"
        _uf="${_uf%"${_uf#??}"}"
        _uf="${_uf#0}"
        [ -n "$_uf" ] || _uf=0
        case "$_us" in ''|*[!0-9]*) _us=0;; esac
        case "$_uf" in ''|*[!0-9]*) _uf=0;; esac
        UPTIME_MS=$(( _us * 1000 + _uf * 10 ))
    fi
}

now_ms() {
    read_uptime_ms
    echo "$UPTIME_MS"
}

# Fork-free stage timing: monotonic ms from one builtin /proc/uptime read (no date fork).
stage_log() {
    read_uptime_ms
    echo "ONEOS_STAGE=$1 mono_ms=$UPTIME_MS" >> "$LOG" 2>/dev/null || true
}

# Busy-poll for a file or process death using only builtins (no sleep fork on hot path).
spin_until_file() {
    _suf_path="$1"; _suf_pid="$2"; _suf_ms="$3"
    read_uptime_ms; _suf_end=$(( UPTIME_MS + _suf_ms ))
    while [ ! -f "$_suf_path" ]; do
        [ -n "$_suf_pid" ] && ! kill -0 "$_suf_pid" 2>/dev/null && return 1
        read_uptime_ms
        [ "$UPTIME_MS" -ge "$_suf_end" ] && return 1
    done
    return 0
}

protect_pid() {
    if [ -n "${1:-}" ] && [ -w "/proc/$1/oom_score_adj" ]; then
        echo -900 > "/proc/$1/oom_score_adj" 2>/dev/null || true
    fi
}

write_state() {
    [ -x "$STATE_SCRIPT" ] || return 0
    /system/bin/sh "$STATE_SCRIPT" "fullscreen" "$GUEST" "$1" "${2:-}" >/dev/null 2>&1 || true
}

acquire_lock() {
    # Shell noclobber lock file (no mkdir fork on the hot wake-resume path).
    set -C
    if printf '%s\n' "$$" > "$LOCK_FILE" 2>/dev/null; then
        set +C
        return 0
    fi
    set +C
    if [ -d "$LOCK_FILE" ]; then
        OLD_LOCK_PID=""
        if [ -f "$LOCK_FILE/pid" ]; then
            IFS= read -r OLD_LOCK_PID < "$LOCK_FILE/pid" 2>/dev/null || OLD_LOCK_PID=""
        fi
        if [ -n "$OLD_LOCK_PID" ] && kill -0 "$OLD_LOCK_PID" 2>/dev/null; then
            return 1
        fi
        sleep 0.05
        rm -rf "$LOCK_FILE" 2>/dev/null || true
        set -C
        if printf '%s\n' "$$" > "$LOCK_FILE" 2>/dev/null; then
            set +C
            return 0
        fi
        set +C
        return 1
    fi
    OLD_LOCK_PID=""
    if [ -f "$LOCK_FILE" ]; then
        IFS= read -r OLD_LOCK_PID < "$LOCK_FILE" 2>/dev/null || OLD_LOCK_PID=""
    fi
    if [ -n "$OLD_LOCK_PID" ] && kill -0 "$OLD_LOCK_PID" 2>/dev/null; then
        return 1
    fi
    sleep 0.05
    OLD_LOCK_PID=""
    if [ -f "$LOCK_FILE" ]; then
        IFS= read -r OLD_LOCK_PID < "$LOCK_FILE" 2>/dev/null || OLD_LOCK_PID=""
    fi
    if [ -n "$OLD_LOCK_PID" ] && kill -0 "$OLD_LOCK_PID" 2>/dev/null; then
        return 1
    fi
    rm -f "$LOCK_FILE" 2>/dev/null || true
    set -C
    if printf '%s\n' "$$" > "$LOCK_FILE" 2>/dev/null; then
        set +C
        return 0
    fi
    set +C
    return 1
}

if [ ! -d "$RUN_DIR" ] || [ ! -d "$IPC_DIR" ] || [ ! -d "$BASE/logs" ]; then
    mkdir -p "$RUN_DIR" "$IPC_DIR" "$BASE/logs"
fi
if ! acquire_lock; then
    # Wake-resume can race the previous supervisor's lock release by a few ms;
    # retry briefly so an auto-reattach is never dropped.
    if [ "${ONEOS_WAKE_RESUME:-0}" = "1" ]; then
        for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
            sleep 0.05
            if acquire_lock; then break; fi
        done
    fi
fi
LOCK_OWNER=""
if [ -f "$LOCK_FILE" ]; then
    IFS= read -r LOCK_OWNER < "$LOCK_FILE" 2>/dev/null || LOCK_OWNER=""
fi
if [ "$LOCK_OWNER" != "$$" ]; then
    echo "ONEOS_FULLSCREEN_ALREADY_ACTIVE=1"
    exit 0
fi
LOCK_HELD=1
if [ "$DRY_RUN" != "1" ]; then
    # Pin supervisor + helpers away from HyperOS lmkd (adb root can write oom_score_adj).
    protect_pid "$$"
    # Wake-resume is spawned by the (exiting) wake-watcher itself; manual starts
    # cancel any stale wake-watcher so a second auto-reattach cannot race.
    if [ "${ONEOS_WAKE_RESUME:-0}" != "1" ]; then
        pid_from_file "$RUN_DIR/wake_watcher.pid"
        if [ -n "$PID_FROM_FILE" ]; then
            kill -TERM "$PID_FROM_FILE" 2>/dev/null || true
        elif [ -f "$RUN_DIR/power_sleep.state" ]; then
            pkill -TERM -f 'oneos-watchdog.*--wake-watcher' 2>/dev/null || true
        fi
    fi
    _stale_any=0
    if [ "${ONEOS_WAKE_RESUME:-0}" = "1" ]; then
        for _st in "$RUN_DIR/camera_bridge.pid" \
                   "$RUN_DIR/touch_router.pid" "$RUN_DIR/touch.released" "$RUN_DIR/touch.grabbed"; do
            [ -e "$_st" ] && { _stale_any=1; break; }
        done
    else
        for _st in "$RUN_DIR/power_sleep.state" "$RUN_DIR/wake_watcher.pid" \
                   "$RUN_DIR/camera_bridge.pid" \
                   "$RUN_DIR/touch_router.pid" "$RUN_DIR/touch.released" "$RUN_DIR/touch.grabbed"; do
            [ -e "$_st" ] && { _stale_any=1; break; }
        done
    fi
    if [ "$_stale_any" = "1" ]; then
        if [ "${ONEOS_WAKE_RESUME:-0}" = "1" ]; then
            rm -f "$RUN_DIR/camera_bridge.pid" \
                  "$RUN_DIR/touch_router.pid" "$RUN_DIR/touch.released" "$RUN_DIR/touch.grabbed" 2>/dev/null || true
        else
            rm -f "$RUN_DIR/power_sleep.state" "$RUN_DIR/wake_watcher.pid" \
                  "$RUN_DIR/camera_bridge.pid" \
                  "$RUN_DIR/touch_router.pid" "$RUN_DIR/touch.released" "$RUN_DIR/touch.grabbed" 2>/dev/null || true
        fi
    fi
fi

# Early warm-guest detection (before preflight/session-state writes for <150 ms resume).
WARM_RESUME=0
OLD_PID=""
OLD_GUEST=""
if [ -f "$RUN_DIR/guest.pid" ] && [ -f "$IPC_DIR/guest.ready" ]; then
    IFS= read -r OLD_PID < "$RUN_DIR/guest.pid" 2>/dev/null || OLD_PID=""
    if [ -f "$RUN_DIR/guest.name" ]; then
        IFS= read -r OLD_GUEST < "$RUN_DIR/guest.name" 2>/dev/null || OLD_GUEST=""
    fi
    if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null && [ "$OLD_GUEST" = "$GUEST" ]; then
        WARM_RESUME=1
    fi
fi

NOW="$(date '+%F %T %s%3N' 2>/dev/null || echo 'unknown 0')"
START_TXT="${NOW% *}"
START_MS="${NOW##* }"
BASE_EPOCH_MS="$START_MS"
read_uptime_ms
BASE_MONO_MS="$UPTIME_MS"
printf '\n=== [%s] oneos fullscreen supervisor start pid=%s wake_resume=%s epoch_ms=%s ===\n' \
    "$START_TXT" "$$" "${ONEOS_WAKE_RESUME:-0}" "$START_MS" >> "$LOG"
stage_log supervisor_start
if [ "$DRY_RUN" != "1" ] && [ "${ONEOS_WAKE_RESUME:-0}" != "1" ] && [ "$WARM_RESUME" != "1" ]; then
    write_state "starting"
fi

# Auto-detect physical screen geometry (defaults to Xiaomi 17T chagall 1268x2756 @ 460 PPI)
WIDTH="${ONEOS_WIDTH:-}"
HEIGHT="${ONEOS_HEIGHT:-}"
DPI="${ONEOS_DPI:-460000}"
GEOM_FILE="$RUN_DIR/display.geometry"
if [ -z "$WIDTH" ] || [ -z "$HEIGHT" ]; then
    if [ -f "$GEOM_FILE" ]; then
        IFS=' ' read -r _gw _gh < "$GEOM_FILE" 2>/dev/null || true
        case "${_gw:-}:${_gh:-}" in
            *[!0-9:]*|:*|*:) ;;
            *) WIDTH="${WIDTH:-$_gw}"; HEIGHT="${HEIGHT:-$_gh}" ;;
        esac
    fi
fi
if [ -z "$WIDTH" ] || [ -z "$HEIGHT" ]; then
    _WMSZ=$(wm size 2>/dev/null | grep -m1 'Physical size:' | awk '{print $NF}' || true)
    case "$_WMSZ" in
        *x*)
            WIDTH="${WIDTH:-${_WMSZ%x*}}"
            HEIGHT="${HEIGHT:-${_WMSZ#*x}}"
            ;;
    esac
fi
WIDTH="${WIDTH:-1268}"
HEIGHT="${HEIGHT:-2756}"
if [ "$DRY_RUN" != "1" ]; then
    _old_w=""
    _old_h=""
    if [ -f "$GEOM_FILE" ]; then
        IFS=' ' read -r _old_w _old_h < "$GEOM_FILE" 2>/dev/null || true
    fi
    if [ "$_old_w" != "$WIDTH" ] || [ "$_old_h" != "$HEIGHT" ]; then
        printf '%s %s\n' "$WIDTH" "$HEIGHT" > "$GEOM_FILE" 2>/dev/null || true
    fi
fi

for bin in oneos-watchdog oneos-touch-router oneos-display-presenter oneos-input-injector; do
    if [ ! -x "$BASE/bin/$bin" ]; then
        STATE_ERROR="MISSING_PHASE2_BIN=$BASE/bin/$bin"
        write_state "failed" "$STATE_ERROR"
        echo "$STATE_ERROR" >&2
        exit 1
    fi
done
if [ "$STANDBY" = "1" ] && [ ! -f "$BASE/bin/power_sleep_detach.sh" ]; then
    STATE_ERROR="MISSING_POWER_SLEEP_SCRIPT"
    write_state "failed" "$STATE_ERROR"
    echo "$STATE_ERROR" >&2
    exit 1
fi

if [ "$DRY_RUN" = "1" ] || [ "$WARM_RESUME" != "1" ]; then
    if ! /system/bin/sh "$BASE/bin/preflight.sh" >> "$LOG" 2>&1; then
        STATE_ERROR="Fullscreen preflight failed"
        write_state "failed" "$STATE_ERROR"
        echo "ERROR: $STATE_ERROR" >&2
        exit 1
    fi
    stage_log preflight_done
fi

if [ "$DRY_RUN" = "1" ]; then
    echo "=== ONEOS-17T v2 DRY-RUN VERIFICATION (ZERO HOST IMPACT, ${WIDTH}x${HEIGHT}) ==="
    "$BASE/bin/oneos-watchdog" --dry-run --timeout 2 --hold-ms "$HOLD_MS" || true
    "$BASE/bin/oneos-touch-router" --width "$WIDTH" --height "$HEIGHT" --dry-run
    "$BASE/bin/oneos-display-presenter" --width "$WIDTH" --height "$HEIGHT" --refresh-hz "$REFRESH_HZ" --dry-run
    [ -x "$BASE/bin/oneos-camera-bridge" ] && "$BASE/bin/oneos-camera-bridge" --dry-run || true
    [ -x "$BASE/bin/oneos-audio-sink" ] && "$BASE/bin/oneos-audio-sink" --dry-run || true
    echo "PHASE2_DRY_RUN=PASS"
    rm -f "$LOCK_FILE" 2>/dev/null || true
    exit 0
fi

WD_PID=""
TR_PID=""
PR_PID=""
CAM_PID=""
AUD_PID=""
NCTL_PID=""
MEDIA_PID=""
MEDIA_EVDEV_PID=""
GUEST_PID=""
POWER_SLEEP_EXIT=0
PRESENTER_PERSISTENT=0
TOUCH_GRABBED=0

stop_media_helpers() {
    pid_from_file "$RUN_DIR/media_session.pid"; _ms="$PID_FROM_FILE"
    pid_from_file "$RUN_DIR/media_evdev.pid"; _me="$PID_FROM_FILE"
    [ -n "$_ms" ] && kill -TERM "$_ms" 2>/dev/null || true
    [ -n "$_me" ] && kill -TERM "$_me" 2>/dev/null || true
    _mi=0
    while [ "$_mi" -lt 25 ]; do
        _malive=0
        [ -n "$_ms" ] && kill -0 "$_ms" 2>/dev/null && _malive=1
        [ -n "$_me" ] && kill -0 "$_me" 2>/dev/null && _malive=1
        [ "$_malive" = "0" ] && break
        sleep 0.02
        _mi=$((_mi + 1))
    done
    [ -n "$_ms" ] && kill -0 "$_ms" 2>/dev/null && kill -KILL "$_ms" 2>/dev/null || true
    [ -n "$_me" ] && kill -0 "$_me" 2>/dev/null && kill -KILL "$_me" 2>/dev/null || true
    rm -f "$RUN_DIR/media_session.pid" "$RUN_DIR/media_evdev.pid" 2>/dev/null || true
}

start_or_reuse_audio_media() {
    pid_from_file "$RUN_DIR/audio_sink.pid"; _old_aud="$PID_FROM_FILE"
    if [ -n "$_old_aud" ] && kill -0 "$_old_aud" 2>/dev/null; then
        AUD_PID="$_old_aud"
        protect_pid "$AUD_PID"
        printf '[%s] AUDIO_SINK_REUSED pid=%s (kept alive across Power sleep)\n' "$(date '+%F %T')" "$AUD_PID" >> "$LOG"
    elif [ -x "$BASE/bin/oneos-audio-sink" ]; then
        "$BASE/bin/oneos-audio-sink" --sock "$IPC_DIR/audio.sock" >> "$LOG" 2>&1 &
        AUD_PID=$!
        echo "$AUD_PID" > "$RUN_DIR/audio_sink.pid" 2>/dev/null || true
        protect_pid "$AUD_PID"
    fi
    MEDIA_EVDEV_PID=""
    pid_from_file "$RUN_DIR/media_evdev.pid"; _me="$PID_FROM_FILE"
    if [ -n "$_me" ] && kill -0 "$_me" 2>/dev/null; then
        MEDIA_EVDEV_PID="$_me"
        protect_pid "$MEDIA_EVDEV_PID"
    elif [ -x "$BASE/bin/oneos-media-proxy" ]; then
        "$BASE/bin/oneos-media-proxy" --sock "$IPC_DIR/media.sock" >> "$LOG" 2>&1 &
        MEDIA_EVDEV_PID=$!
        echo "$MEDIA_EVDEV_PID" > "$RUN_DIR/media_evdev.pid" 2>/dev/null || true
        protect_pid "$MEDIA_EVDEV_PID"
    fi
    MEDIA_PID=""
    pid_from_file "$RUN_DIR/media_session.pid"; _ms="$PID_FROM_FILE"
    if [ -n "$_ms" ] && kill -0 "$_ms" 2>/dev/null; then
        MEDIA_PID="$_ms"
        protect_pid "$MEDIA_PID"
    elif [ -f "$BASE/bin/oneos-media-session.dex" ]; then
        CLASSPATH="$BASE/bin/oneos-media-session.dex" /system/bin/app_process64 /system/bin OneosMediaSession --sock "$IPC_DIR/media.sock" >> "$LOG" 2>&1 &
        MEDIA_PID=$!
        echo "$MEDIA_PID" > "$RUN_DIR/media_session.pid" 2>/dev/null || true
        protect_pid "$MEDIA_PID"
    fi
    pid_from_file "$RUN_DIR/net_ctl.pid"; _nc="$PID_FROM_FILE"
    if [ -n "$_nc" ] && kill -0 "$_nc" 2>/dev/null; then
        NCTL_PID="$_nc"
        protect_pid "$NCTL_PID"
    elif [ -x "$BASE/bin/oneos-net-ctl" ]; then
        "$BASE/bin/oneos-net-ctl" --mode guest --sock "$IPC_DIR/net_ctl.sock" --gate "$IPC_DIR/net.gate" >> "$LOG" 2>&1 &
        NCTL_PID=$!
        echo "$NCTL_PID" > "$RUN_DIR/net_ctl.pid" 2>/dev/null || true
        protect_pid "$NCTL_PID"
    fi
}

stop_nonpersistent_helpers_for_standby() {
    if [ -f "$RUN_DIR/host_doze.state" ]; then
        /system/bin/cmd deviceidle unforce >/dev/null 2>&1 || true
        rm -f "$RUN_DIR/host_doze.state" 2>/dev/null || true
    fi
    # 1. Touch first: wait for EVIOCGRAB release marker before touching overlay/audio/camera.
    release_touch_router
    stop_media_helpers
    for _p in "$CAM_PID" "$AUD_PID" "$NCTL_PID" "$WD_PID"; do
        [ -n "$_p" ] && kill -TERM "$_p" 2>/dev/null || true
    done
    # 2. Hot-standby presenter: synchronously detach (release ASurfaceControl, restore
    #    brightness async) while keeping EGL/ring/slots/sockets hot in RAM.
    pid_from_file "$RUN_DIR/presenter.pid"; _pr="$PID_FROM_FILE"
    [ -n "${PR_PID:-}" ] || PR_PID="$_pr"
    if presenter_ctl detach 2 >> "$LOG" 2>&1; then
        PRESENTER_PERSISTENT=1
        rm -f "$IPC_DIR/frame.sock.shown" 2>/dev/null || true
    else
        PRESENTER_PERSISTENT=0
        [ -n "$_pr" ] && kill -TERM "$_pr" 2>/dev/null || true
        [ -n "${PR_PID:-}" ] && kill -TERM "$PR_PID" 2>/dev/null || true
        rm -f "$RUN_DIR/presenter.pid" 2>/dev/null || true
        if [ -x "$BASE/bin/host_brightness_restore.sh" ]; then
            /system/bin/sh "$BASE/bin/host_brightness_restore.sh" >/dev/null 2>&1 || true
        fi
        [ -x "$BASE/bin/host_refresh_restore.sh" ] && /system/bin/sh "$BASE/bin/host_refresh_restore.sh" >/dev/null 2>&1 || true
        rm -f "$IPC_DIR/frame.sock" "$IPC_DIR/frame.sock.ctl" "$IPC_DIR/frame.sock.shown" 2>/dev/null || true
    fi
    _i=0
    while [ "$_i" -lt 25 ]; do
        _alive=0
        for _p in "$CAM_PID" "$AUD_PID" "$WD_PID"; do
            [ -n "$_p" ] && kill -0 "$_p" 2>/dev/null && _alive=1
        done
        [ "$_alive" = "0" ] && break
        sleep 0.01
        _i=$((_i + 1))
    done
    for _p in "$CAM_PID" "$AUD_PID" "$WD_PID"; do
        if [ -n "$_p" ] && kill -0 "$_p" 2>/dev/null; then
            kill -KILL "$_p" 2>/dev/null || true
        fi
    done
    rm -f "$RUN_DIR/camera_bridge.pid" "$RUN_DIR/audio_sink.pid" "$RUN_DIR/net_ctl.pid" "$RUN_DIR/touch.grabbed" \
          "$IPC_DIR/camera.sock" "$IPC_DIR/audio.sock" "$IPC_DIR/audio.active" "$IPC_DIR/net_ctl.sock" "$IPC_DIR/net.gate" 2>/dev/null || true
}

stop_all_helpers_after_touch() {
    # Full stop / crash path: release touch, terminate persistent presenter + helpers.
    release_touch_router
    stop_media_helpers
    pid_from_file "$RUN_DIR/presenter.pid"
    [ -n "$PID_FROM_FILE" ] && PR_PID="${PR_PID:-$PID_FROM_FILE}"
    for _p in "$PR_PID" "$CAM_PID" "$AUD_PID" "$NCTL_PID" "$WD_PID"; do
        [ -n "$_p" ] && kill -TERM "$_p" 2>/dev/null || true
    done
    _i=0
    while [ "$_i" -lt 20 ]; do
        _alive=0
        for _p in "$PR_PID" "$CAM_PID" "$AUD_PID" "$NCTL_PID" "$WD_PID"; do
            [ -n "$_p" ] && kill -0 "$_p" 2>/dev/null && _alive=1
        done
        [ "$_alive" = "0" ] && break
        sleep 0.01
        _i=$((_i + 1))
    done
    for _p in "$PR_PID" "$CAM_PID" "$AUD_PID" "$NCTL_PID" "$WD_PID"; do
        if [ -n "$_p" ] && kill -0 "$_p" 2>/dev/null; then
            kill -KILL "$_p" 2>/dev/null || true
        fi
    done
    rm -f "$RUN_DIR/presenter.pid" "$RUN_DIR/camera_bridge.pid" "$RUN_DIR/audio_sink.pid" "$RUN_DIR/net_ctl.pid" 2>/dev/null || true
}

power_sleep_handoff() {
    if [ -f "$RUN_DIR/host_doze.state" ]; then
        /system/bin/cmd deviceidle unforce >/dev/null 2>&1 || true
        rm -f "$RUN_DIR/host_doze.state" 2>/dev/null || true
    fi
    # Runs after power_sleep_detach.sh (triggered by watchdog exit 12): keep persistent
    # presenter alive & detached, release lock, disarm EXIT trap, arm wake-watcher.
    POWER_SLEEP_EXIT=1
    release_touch_router
    [ -n "$CAM_PID" ] && kill -TERM "$CAM_PID" 2>/dev/null || true
    rm -f "$RUN_DIR/camera_bridge.pid" 2>/dev/null || true
    pid_from_file "$RUN_DIR/presenter.pid"; _pr="$PID_FROM_FILE"
    if presenter_ctl detach 2 >> "$LOG" 2>&1; then
        rm -f "$IPC_DIR/frame.sock.shown" 2>/dev/null || true
    else
        [ -n "$_pr" ] && kill -KILL "$_pr" 2>/dev/null || true
        rm -f "$RUN_DIR/presenter.pid" "$IPC_DIR/frame.sock" "$IPC_DIR/frame.sock.ctl" "$IPC_DIR/frame.sock.shown" 2>/dev/null || true
        if [ -f "$RUN_DIR/host_brightness.state" ] && [ -x "$BASE/bin/host_brightness_restore.sh" ]; then
            /system/bin/sh "$BASE/bin/host_brightness_restore.sh" >> "$LOG" 2>&1 || true
        fi
        [ -x "$BASE/bin/host_refresh_restore.sh" ] && /system/bin/sh "$BASE/bin/host_refresh_restore.sh" >> "$LOG" 2>&1 || true
    fi
    rm -f "$RUN_DIR/wake_watcher.pid" "$RUN_DIR/touch.grabbed" "$IPC_DIR/camera.sock" 2>/dev/null || true
    # Release the supervisor lock BEFORE arming the watcher and disarm the EXIT trap so
    # wake_resume can never race the old supervisor's cleanup (which must not kill the
    # wake-watcher or clear power_sleep.state).
    rm -f "$LOCK_FILE" 2>/dev/null || true
    LOCK_HELD=0
    trap - EXIT INT TERM
    ONEOS_GUEST="$GUEST" ONEOS_REFRESH_HZ="$REFRESH_HZ" ONEOS_TIMEOUT="$TIMEOUT" \
    ONEOS_AUTO_CONFIRM="$AUTO_CONFIRM" ONEOS_STANDBY="$STANDBY" ONEOS_HOLD_MS="$HOLD_MS" \
    ONEOS_WIDTH="$WIDTH" ONEOS_HEIGHT="$HEIGHT" ONEOS_DPI="$DPI" \
    "$BB" setsid "$BASE/bin/oneos-watchdog" --wake-watcher --hold-ms "$HOLD_MS" \
        --wake-state-file "$RUN_DIR/power_sleep.state" \
        --wake-pid-file "$RUN_DIR/wake_watcher.pid" \
        --on-wake "$BASE/bin/guest_start_fullscreen.sh" >> "$LOG" 2>&1 &
    WPID=$!
    protect_pid "$WPID"
    echo "$WPID" > "$RUN_DIR/wake_watcher.pid" 2>/dev/null || true
    echo "[$(date '+%F %T')] POWER_SLEEP_ARMED watcher=$WPID guest=$GUEST (auto-reattach on host wake+unlock)" | tee -a "$LOG"
    exit 0
}

cleanup_phase2() {
    trap - EXIT INT TERM
    if [ -f "$RUN_DIR/host_doze.state" ]; then
        /system/bin/cmd deviceidle unforce >/dev/null 2>&1 || true
        rm -f "$RUN_DIR/host_doze.state" 2>/dev/null || true
    fi
    if [ "$POWER_SLEEP_EXIT" = "1" ]; then
        rm -f "$RUN_DIR/watchdog.confirm" 2>/dev/null || true
        [ "$LOCK_HELD" = "1" ] && rm -f "$LOCK_FILE" 2>/dev/null || true
        return 0
    fi
    if [ ! -f "$IPC_DIR/guest.stop" ] && [ "$STANDBY" = "1" ] && \
       [ -n "$GUEST_PID" ] && kill -0 "$GUEST_PID" 2>/dev/null; then
        # Warm Standby: keep persistent presenter + guest alive in RAM.
        stop_nonpersistent_helpers_for_standby
        pid_from_file "$RUN_DIR/wake_watcher.pid"
        [ -n "$PID_FROM_FILE" ] && kill -TERM "$PID_FROM_FILE" 2>/dev/null || true
        pkill -TERM -f 'oneos-watchdog.*--wake-watcher' 2>/dev/null || true
        rm -f "$RUN_DIR/watchdog.confirm" "$RUN_DIR/power_sleep.state" "$RUN_DIR/wake_watcher.pid" \
              "$IPC_DIR/frame.sock.shown" 2>/dev/null || true
        write_state "standby"
        echo "[$(date '+%F %T')] OneOS-17T Standby: HyperOS 4 active; $GUEST warm in RAM (<1s resume)" | tee -a "$LOG"
        [ "$LOCK_HELD" = "1" ] && rm -f "$LOCK_FILE" 2>/dev/null || true
        return 0
    fi
    # Explicit stop (guest_stop.sh), crash, or diagnostic Full Stop: tear everything down.
    stop_all_helpers_after_touch
    pid_from_file "$RUN_DIR/wake_watcher.pid"
    [ -n "$PID_FROM_FILE" ] && kill -TERM "$PID_FROM_FILE" 2>/dev/null || true
    pkill -TERM -f 'oneos-watchdog.*--wake-watcher' 2>/dev/null || true
    [ -x "$BASE/bin/host_brightness_restore.sh" ] && /system/bin/sh "$BASE/bin/host_brightness_restore.sh" >/dev/null 2>&1 || true
    [ -x "$BASE/bin/host_refresh_restore.sh" ] && /system/bin/sh "$BASE/bin/host_refresh_restore.sh" >/dev/null 2>&1 || true
    rm -f "$RUN_DIR/watchdog.confirm" "$RUN_DIR/power_sleep.state" "$RUN_DIR/wake_watcher.pid" \
          "$RUN_DIR/touch.grabbed" "$IPC_DIR/frame.sock" "$IPC_DIR/frame.sock.ctl" \
          "$IPC_DIR/frame.sock.shown" "$IPC_DIR/camera.sock" "$IPC_DIR/audio.sock" "$IPC_DIR/audio.active"

    if [ -f "$IPC_DIR/guest.stop" ]; then
        # Explicit stop (guest_stop.sh / oneos-mi stop / app Stop) owns guest teardown
        # and session_state; just release our supervisor lock after detaching helpers.
        [ "$LOCK_HELD" = "1" ] && rm -f "$LOCK_FILE" 2>/dev/null || true
        return 0
    fi

    # Full Stop mode (ONEOS_STANDBY=0) or boot/crash failure
    touch "$IPC_DIR/guest.stop" 2>/dev/null || true
    /system/bin/sh "$BASE/bin/guest_stop.sh" >> "$LOG" 2>&1 || true
    if [ -n "$STATE_ERROR" ]; then
        write_state "failed" "$STATE_ERROR"
    else
        write_state "stopped"
    fi
    echo "[$(date '+%F %T')] OneOS-17T Full Stop complete; HyperOS 4 active" | tee -a "$LOG"
    [ "$LOCK_HELD" = "1" ] && rm -f "$LOCK_FILE" 2>/dev/null || true
}
trap cleanup_phase2 EXIT
trap 'exit 143' INT TERM

# Warm resume uses the already-verified guest container; skip re-preflight for <1s switch.
if [ "$WARM_RESUME" = "1" ]; then
    [ -w /sys/fs/cgroup/oneos_guest/cgroup.freeze ] && echo 0 > /sys/fs/cgroup/oneos_guest/cgroup.freeze 2>/dev/null || true
    GUEST_PID="$OLD_PID"
    printf '[%s] ONEOS_INSTANT_RESUME=1 guest=%s pid=%s (<1s switch!)\n' "$START_TXT" "$GUEST" "$GUEST_PID" >> "$LOG"
    stage_log warm_resume_detected
else
    # Switching from a different warm standby guest: stop old container cleanly.
    if [ -f "$RUN_DIR/guest.pid" ] && [ -f "$IPC_DIR/guest.ready" ]; then
        SW_PID=$(cat "$RUN_DIR/guest.pid" 2>/dev/null || true)
        SW_GUEST=$(cat "$RUN_DIR/guest.name" 2>/dev/null || true)
        if [ -n "$SW_PID" ] && kill -0 "$SW_PID" 2>/dev/null && [ "$SW_GUEST" != "$GUEST" ]; then
            echo "[$(date '+%F %T')] Switching warm Standby guest ($SW_GUEST -> $GUEST): stopping old container cleanly..." | tee -a "$LOG"
            /system/bin/sh "$BASE/bin/guest_stop.sh" >> "$LOG" 2>&1 || true
        fi
    fi
    # Kill any stale presenter left over from a dead/crashed prior session before cold boot.
    pid_from_file "$RUN_DIR/presenter.pid"; OLD_PR="$PID_FROM_FILE"
    if [ -n "$OLD_PR" ] && kill -0 "$OLD_PR" 2>/dev/null; then
        kill -TERM "$OLD_PR" 2>/dev/null || true
        _i=0
        while [ "$_i" -lt 25 ] && kill -0 "$OLD_PR" 2>/dev/null; do sleep 0.01; _i=$((_i + 1)); done
        kill -KILL "$OLD_PR" 2>/dev/null || true
    fi
    rm -f "$RUN_DIR/presenter.pid" "$IPC_DIR/frame.sock" "$IPC_DIR/frame.sock.ctl" "$IPC_DIR/frame.sock.shown" 2>/dev/null || true
    "$BB" umount "$IPC_DIR" 2>/dev/null || "$BB" umount -l "$IPC_DIR" 2>/dev/null || true
    "$BB" mount -t tmpfs -o size=32M,mode=0777 tmpfs "$IPC_DIR"
    rm -f "$RUN_DIR/watchdog.confirm" "$IPC_DIR/guest.ready" "$IPC_DIR/guest.failed" "$IPC_DIR/guest.stop" "$IPC_DIR/frame.sock" "$IPC_DIR/touch.sock"

    write_state "booting"
    echo "[$(date '+%F %T')] OneOS-17T v2: Booting isolated $GUEST @ ${WIDTH}x${HEIGHT} ${REFRESH_HZ}Hz (HyperOS 4 stays untouched)..." | tee -a "$LOG"
    echo "$GUEST" > "$RUN_DIR/guest.name"
    ONEOS_PREFLIGHT_OK=1 ONEOS_EXPECT_PRESENTER=1 \
        ONEOS_GUEST="$GUEST" ONEOS_IPC_DIR="$IPC_DIR" ONEOS_REFRESH_HZ="$REFRESH_HZ" \
        ONEOS_WIDTH="$WIDTH" ONEOS_HEIGHT="$HEIGHT" ONEOS_DPI="$DPI" \
        "$BB" setsid /system/bin/sh "$BASE/bin/guest_start_virtual.sh" </dev/null >> "$LOG" 2>&1 &
    GUEST_PID=$!
    echo "$GUEST_PID" > "$RUN_DIR/guest.pid"
    stage_log guest_launched
fi

# Arm dual safety watchdog BEFORE taking over display or touch (also before early presenter start).
TRIGGER_SCRIPT="$BASE/bin/guest_stop.sh"
POWER_TRIGGER_SCRIPT="$BASE/bin/guest_stop.sh"
if [ "$STANDBY" = "1" ]; then
    TRIGGER_SCRIPT="$BASE/bin/standby_detach.sh"
    POWER_TRIGGER_SCRIPT="$BASE/bin/power_sleep_detach.sh"
fi

LIVE_TIMEOUT="$TIMEOUT"
if [ "$AUTO_CONFIRM" = "1" ]; then
    LIVE_TIMEOUT=0
    : > "$RUN_DIR/watchdog.confirm" 2>/dev/null || true
else
    rm -f "$RUN_DIR/watchdog.confirm" 2>/dev/null || true
fi

printf '[%s] Arming dual watchdog (timeout=%ss, Vol+&Vol-=%sms, standby=%s, auto_confirm=%s)\n' \
    "$START_TXT" "$LIVE_TIMEOUT" "$HOLD_MS" "$STANDBY" "$AUTO_CONFIRM" >> "$LOG"
ONEOS_GUEST="$GUEST" ONEOS_REFRESH_HZ="$REFRESH_HZ" ONEOS_TIMEOUT="$TIMEOUT" \
ONEOS_AUTO_CONFIRM="$AUTO_CONFIRM" ONEOS_STANDBY="$STANDBY" ONEOS_HOLD_MS="$HOLD_MS" \
ONEOS_WIDTH="$WIDTH" ONEOS_HEIGHT="$HEIGHT" ONEOS_DPI="$DPI" \
"$BASE/bin/oneos-watchdog" --timeout "$LIVE_TIMEOUT" --hold-ms "$HOLD_MS" \
    --confirm-file "$RUN_DIR/watchdog.confirm" --power-key-standby \
    --on-trigger "$TRIGGER_SCRIPT" --on-power "$POWER_TRIGGER_SCRIPT" >> "$LOG" 2>&1 &
WD_PID=$!
protect_pid "$WD_PID"
stage_log watchdog_armed

# Presenter setup: reuse hot-standby persistent presenter on warm resume, otherwise cold-spawn.
REUSED_PRESENTER=0
if [ "$WARM_RESUME" = "1" ]; then
    pid_from_file "$RUN_DIR/presenter.pid"; OLD_PR="$PID_FROM_FILE"
    if [ -n "$OLD_PR" ] && kill -0 "$OLD_PR" 2>/dev/null && [ -S "$PRESENTER_CTL" ]; then
        if [ -x "$BASE/bin/oneos-fastfs" ]; then
            "$BASE/bin/oneos-fastfs" ctl "$PRESENTER_CTL" attach >> "$LOG" 2>&1 && REUSED_PRESENTER=1
        else
            timeout 3 "$BASE/bin/oneos-display-presenter" --ctl "$PRESENTER_CTL" attach >> "$LOG" 2>&1 && REUSED_PRESENTER=1
        fi
        if [ "$REUSED_PRESENTER" = "1" ]; then
            PR_PID="$OLD_PR"
            protect_pid "$PR_PID"
            stage_log presenter_reattached
        fi
    fi
    if [ "$REUSED_PRESENTER" != "1" ]; then
        # Crashed/missing/unresponsive presenter: fall back seamlessly to cold-spawning it.
        pid_from_file "$RUN_DIR/presenter.pid"; OLD_PR="$PID_FROM_FILE"
        if [ -n "$OLD_PR" ] && kill -0 "$OLD_PR" 2>/dev/null; then
            kill -TERM "$OLD_PR" 2>/dev/null || true
            _i=0
            while [ "$_i" -lt 20 ] && kill -0 "$OLD_PR" 2>/dev/null; do sleep 0.01; _i=$((_i + 1)); done
            kill -KILL "$OLD_PR" 2>/dev/null || true
        fi
        rm -f "$RUN_DIR/presenter.pid" "$IPC_DIR/frame.sock" "$IPC_DIR/frame.sock.ctl" "$IPC_DIR/frame.sock.shown" 2>/dev/null || true
    fi
fi

if [ "$REUSED_PRESENTER" != "1" ]; then
    # Recover any stale host brightness override left by a crashed presenter
    if [ -f "$RUN_DIR/host_brightness.state" ] && [ -x "$BASE/bin/host_brightness_restore.sh" ]; then
        /system/bin/sh "$BASE/bin/host_brightness_restore.sh" >> "$LOG" 2>&1 || true
    fi
    [ -x "$BASE/bin/host_refresh_restore.sh" ] && /system/bin/sh "$BASE/bin/host_refresh_restore.sh" >> "$LOG" 2>&1 || true
    "$BASE/bin/oneos-display-presenter" --width "$WIDTH" --height "$HEIGHT" --refresh-hz "$REFRESH_HZ" \
        --frame-sock "$IPC_DIR/frame.sock" --ctl-sock "$PRESENTER_CTL" >> "$LOG" 2>&1 &
    PR_PID=$!
    echo "$PR_PID" > "$RUN_DIR/presenter.pid" 2>/dev/null || true
    protect_pid "$PR_PID"
    stage_log presenter_spawned
fi
if [ "$WARM_RESUME" != "1" ]; then
    # Tight 50ms readiness poll for guest.ready (presenter + watchdog already running).
    BOOT_START_MS=$(now_ms)
    WAIT_RC=0
    while :; do
        if [ -f "$IPC_DIR/guest.failed" ]; then
            WAITED_MS=$(( $(now_ms) - BOOT_START_MS ))
            STATE_ERROR="Guest container reported boot failure (${WAITED_MS}ms)"
            echo "[$(date '+%F %T')] ERROR: $STATE_ERROR" | tee -a "$LOG"
            write_state "failed" "$STATE_ERROR"
            STANDBY=0
            exit 2
        fi
        if [ -f "$IPC_DIR/guest.ready" ]; then
            break
        fi
        if ! kill -0 "$GUEST_PID" 2>/dev/null; then
            WAITED_MS=$(( $(now_ms) - BOOT_START_MS ))
            STATE_ERROR="Guest container exited before becoming ready (${WAITED_MS}ms)"
            echo "[$(date '+%F %T')] ERROR: $STATE_ERROR" | tee -a "$LOG"
            write_state "failed" "$STATE_ERROR"
            STANDBY=0
            exit 2
        fi
        if ! kill -0 "$WD_PID" 2>/dev/null; then
            wait "$WD_PID" 2>/dev/null || WAIT_RC=$?
            if [ "$WAIT_RC" = "12" ] && [ "$STANDBY" = "1" ] && [ -f "$RUN_DIR/power_sleep.state" ] && \
               kill -0 "$GUEST_PID" 2>/dev/null; then
                power_sleep_handoff
            fi
            if [ "$WAIT_RC" = "10" ] || [ "$WAIT_RC" = "11" ]; then
                exit 0
            fi
            STATE_ERROR="Watchdog exited during boot (rc=$WAIT_RC)"
            echo "[$(date '+%F %T')] ERROR: $STATE_ERROR" | tee -a "$LOG"
            STANDBY=0
            exit 2
        fi
        WAITED_MS=$(( $(now_ms) - BOOT_START_MS ))
        if [ "$WAITED_MS" -ge $((BOOT_WAIT * 1000)) ]; then
            STATE_ERROR="Guest $GUEST did not signal ready within ${BOOT_WAIT}s"
            echo "[$(date '+%F %T')] ERROR: $STATE_ERROR" | tee -a "$LOG"
            write_state "failed" "$STATE_ERROR"
            STANDBY=0
            exit 3
        fi
        sleep 0.05
    done
    WAITED_MS=$(( $(now_ms) - BOOT_START_MS ))
    printf '[%s] Guest %s READY after %sms — activating %sHz Zero-Copy Fullscreen!\n' \
        "$(date '+%F %T')" "$GUEST" "$WAITED_MS" "$REFRESH_HZ" | tee -a "$LOG"
    stage_log guest_ready
fi

# Wait until the presenter has actually displayed a guest frame (replay on warm attach / first
# cold frame) before grabbing physical touch, so HyperOS is never untouchable while visible.
SHOWN_MARK="$IPC_DIR/frame.sock.shown"
if ! spin_until_file "$SHOWN_MARK" "$PR_PID" 150; then
    _i=0
    while [ "$_i" -lt 120 ]; do
        [ -f "$SHOWN_MARK" ] && break
        kill -0 "$PR_PID" 2>/dev/null || break
        if ! kill -0 "$WD_PID" 2>/dev/null; then break; fi
        sleep 0.02
        _i=$((_i + 1))
    done
fi
if [ -f "$SHOWN_MARK" ]; then
    stage_log frame_shown
    # Start v2 120 Hz 10-finger NVT touch router -> guest oneos-input-injector touch.sock
    "$BASE/bin/oneos-touch-router" --width "$WIDTH" --height "$HEIGHT" \
        --out-sock "$IPC_DIR/touch.sock" --release-marker "$RUN_DIR/touch.released" \
        --grabbed-marker "$RUN_DIR/touch.grabbed" >> "$LOG" 2>&1 &
    TR_PID=$!
    echo "$TR_PID" > "$RUN_DIR/touch_router.pid" 2>/dev/null || true
    protect_pid "$TR_PID"
    if spin_until_file "$RUN_DIR/touch.grabbed" "$TR_PID" 120; then
        TOUCH_GRABBED=1
    else
        _i=0
        while [ "$_i" -lt 25 ]; do
            if [ -f "$RUN_DIR/touch.grabbed" ]; then
                TOUCH_GRABBED=1
                break
            fi
            kill -0 "$TR_PID" 2>/dev/null || break
            sleep 0.02
            _i=$((_i + 1))
        done
    fi
    if [ "$TOUCH_GRABBED" = "1" ]; then
        stage_log touch_grabbed
        printf '[%s] TOUCH_GRABBED=1 guest=%s\n' "$START_TXT" "$GUEST" >> "$LOG"
    fi
else
    printf '[%s] TOUCH_DEFERRED_NO_FRAME=1 guest=%s (presenter showed no frame; touch stays with HyperOS)\n' \
        "$START_TXT" "$GUEST" >> "$LOG"
fi

if [ "${ONEOS_WAKE_RESUME:-0}" = "1" ]; then
    printf '[%s] POWER_WAKE_RESUME=1 guest=%s\n' "$START_TXT" "$GUEST" >> "$LOG"
fi
READY_MS=$(date +%s%3N 2>/dev/null || echo 0)
# session.state / camera / audio start strictly AFTER frame shown + touch grabbed.
write_state "ready"
printf 'ONEOS_FULLSCREEN_ACTIVE=1 guest=%s size=%sx%s hz=%s standby=%s warm_resume=%s timeout=%ss auto_confirm=%s reused_presenter=%s epoch_ms=%s\n' \
    "$GUEST" "$WIDTH" "$HEIGHT" "$REFRESH_HZ" "$STANDBY" "$WARM_RESUME" "$TIMEOUT" "$AUTO_CONFIRM" "$REUSED_PRESENTER" "$READY_MS" >> "$LOG"
stage_log active
: > "$IPC_DIR/guest.nudge" 2>/dev/null || true

# Start host-safe Camera2 NDK bridge; reuse running audio sink + media bridge across Power sleep.
if [ -x "$BASE/bin/oneos-camera-bridge" ]; then
    "$BASE/bin/oneos-camera-bridge" --sock "$IPC_DIR/camera.sock" >> "$LOG" 2>&1 &
    CAM_PID=$!
    echo "$CAM_PID" > "$RUN_DIR/camera_bridge.pid" 2>/dev/null || true
fi
start_or_reuse_audio_media
if /system/bin/cmd deviceidle force-idle light >/dev/null 2>&1; then
    echo 1 > "$RUN_DIR/host_doze.state" 2>/dev/null || true
fi

(
    sleep 5
    if kill -0 "${PR_PID:-0}" 2>/dev/null; then
        timeout 5 /system/bin/screencap -p "$BASE/logs/host_live_capture.png" 2>/dev/null || true
    fi
) &

# Wait for watchdog exit OR unexpected guest container death (if guest crashes, immediately
# detach display & touch in <16ms and return to HyperOS 4 instead of freezing on screen!)
while kill -0 "$WD_PID" 2>/dev/null; do
    if [ -n "$GUEST_PID" ] && ! kill -0 "$GUEST_PID" 2>/dev/null; then
        sleep 0.2
        if kill -0 "$WD_PID" 2>/dev/null; then
            STATE_ERROR="Guest container exited unexpectedly"
            echo "[$(date '+%F %T')] $STATE_ERROR — returning to HyperOS 4 immediately" | tee -a "$LOG"
            write_state "failed" "$STATE_ERROR"
            STANDBY=0
            kill -TERM "$WD_PID" 2>/dev/null || true
        fi
        break
    fi
    sleep 1
done
WD_RC=0
wait "$WD_PID" 2>/dev/null || WD_RC=$?

if [ "$WD_RC" = "12" ] && [ "$STANDBY" = "1" ] && [ -n "$GUEST_PID" ] && \
   kill -0 "$GUEST_PID" 2>/dev/null && [ -f "$RUN_DIR/power_sleep.state" ]; then
    power_sleep_handoff
fi
exit 0
