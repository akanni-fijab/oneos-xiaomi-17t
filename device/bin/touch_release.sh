#!/system/bin/sh
# Shared touch-first teardown helpers (source after setting BASE / RUN_DIR).
# Releases oneos-touch-router's EVIOCGRAB (via touch.released marker) BEFORE
# any presenter/audio/camera/brightness teardown so HyperOS touch is never blocked.

BASE="${BASE:-/data/adb/oneos-mi}"
RUN_DIR="${RUN_DIR:-$BASE/run}"
PRESENTER_CTL="${PRESENTER_CTL:-$BASE/run/ipc/frame.sock.ctl}"

pid_from_file() {
    PID_FROM_FILE=""
    [ -n "${1:-}" ] && [ -f "$1" ] && IFS= read -r PID_FROM_FILE < "$1" 2>/dev/null || true
}

# Synchronous control command to the hot-standby presenter (DETACH/ATTACH/PING).
presenter_ctl() {
    _pc_base="${BASE:-/data/adb/oneos-mi}"
    [ -S "$PRESENTER_CTL" ] || return 1
    if [ -x "$_pc_base/bin/oneos-fastfs" ]; then
        timeout "${2:-2}" "$_pc_base/bin/oneos-fastfs" ctl "$PRESENTER_CTL" "$1" 2>/dev/null
    elif [ -x "$_pc_base/bin/oneos-display-presenter" ]; then
        timeout "${2:-2}" "$_pc_base/bin/oneos-display-presenter" --ctl "$PRESENTER_CTL" "$1" 2>/dev/null
    else
        return 1
    fi
}


stop_media_bridge() {
    _sms=""
    [ -f "$RUN_DIR/media_session.pid" ] && IFS= read -r _sms < "$RUN_DIR/media_session.pid" 2>/dev/null || true
    pid_from_file "$RUN_DIR/media_evdev.pid"; _sme="$PID_FROM_FILE"
    [ -n "$_sms" ] && kill -TERM "$_sms" 2>/dev/null || true
    [ -n "$_sme" ] && kill -TERM "$_sme" 2>/dev/null || true
    _smi=0
    while [ "$_smi" -lt 25 ]; do
        _sma=0
        [ -n "$_sms" ] && kill -0 "$_sms" 2>/dev/null && _sma=1
        [ -n "$_sme" ] && kill -0 "$_sme" 2>/dev/null && _sma=1
        [ "$_sma" = "0" ] && break
        sleep 0.02
        _smi=$((_smi + 1))
    done
    [ -n "$_sms" ] && kill -0 "$_sms" 2>/dev/null && kill -KILL "$_sms" 2>/dev/null || true
    [ -n "$_sme" ] && kill -0 "$_sme" 2>/dev/null && kill -KILL "$_sme" 2>/dev/null || true
    rm -f "$RUN_DIR/media_session.pid" "$RUN_DIR/media_evdev.pid" 2>/dev/null || true
}

release_touch_router() {
    _tr=""
    [ -f "$RUN_DIR/touch_router.pid" ] && IFS= read -r _tr < "$RUN_DIR/touch_router.pid" 2>/dev/null || true
    if [ -z "$_tr" ] && [ -n "${TR_PID:-}" ]; then _tr="${TR_PID:-}"; fi
    # Avoid fork when there is no stale marker (fast path on power/combo detach).
    [ -e "$RUN_DIR/touch.released" ] && rm -f "$RUN_DIR/touch.released" 2>/dev/null || true
    if [ -n "$_tr" ] && kill -0 "$_tr" 2>/dev/null; then
        kill -TERM "$_tr" 2>/dev/null || true
        # Busy-poll marker (no sleep fork) so EVIOCGRAB release is observed in ~10-20 ms.
        read -r _ut _ < /proc/uptime 2>/dev/null || _ut=0.00
        _us=${_ut%.*}; _uf=${_ut#*.}; _uf="${_uf}00"; _uf="${_uf%"${_uf#??}"}"; _uf="${_uf#0}"
        case "$_us" in ''|*[!0-9]*) _us=0;; esac
        case "$_uf" in ''|*[!0-9]*) _uf=0;; esac
        _end=$(( _us * 1000 + _uf * 10 + 60 ))
        while [ ! -f "$RUN_DIR/touch.released" ] && kill -0 "$_tr" 2>/dev/null; do
            read -r _ut _ < /proc/uptime 2>/dev/null || break
            _us=${_ut%.*}; _uf=${_ut#*.}; _uf="${_uf}00"; _uf="${_uf%"${_uf#??}"}"; _uf="${_uf#0}"
            case "$_us" in ''|*[!0-9]*) _us=0;; esac
            case "$_uf" in ''|*[!0-9]*) _uf=0;; esac
            [ $(( _us * 1000 + _uf * 10 )) -ge "$_end" ] && break
        done
        if [ ! -f "$RUN_DIR/touch.released" ] && kill -0 "$_tr" 2>/dev/null; then
            kill -KILL "$_tr" 2>/dev/null || true
        fi
    fi
    if [ -e "$RUN_DIR/touch_router.pid" ] || [ -e "$RUN_DIR/touch.released" ]; then
        rm -f "$RUN_DIR/touch_router.pid" "$RUN_DIR/touch.released" 2>/dev/null || true
    fi
}
