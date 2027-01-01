#!/system/bin/sh
# OneOS Xiaomi 17T — Guarded Native Mode (Full Userspace Swap)
# Target: Xiaomi 17T (chagall / MT6899 / Mali-G720 MC8 / HyperOS 4 / Android 17 SDK 37)
#
# Safety layers (zero-reboot, temproot preserved):
#   - Host HyperOS userspace/HALs are paused with RAM-only ctl.stop; adbd, netd,
#     vold, keystore2, mfp-daemon and KernelSU stay alive.
#   - Boot watchdog armed before display handoff; live watchdog always-on after boot.
#   - Serialized, verified restore of only the host services that were running.
#   - Vol+ & Vol- held 3s restores immediately; any guest/supervisor failure restores.

set -eu
trap '' HUP

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
GUEST="${ONEOS_GUEST:-pixelos17}"
TIMEOUT="${ONEOS_TIMEOUT:-60}"
HOLD_MS="${ONEOS_HOLD_MS:-3000}"
REFRESH_HZ="${ONEOS_REFRESH_HZ:-120}"
AUTO_CONFIRM="${ONEOS_AUTO_CONFIRM:-1}"
BOOT_WAIT="${ONEOS_BOOT_WAIT:-240}"
DATA_SIM="${ONEOS_DATA_SIM:-auto}"
RUN_DIR="$BASE/run"
IPC_DIR="$RUN_DIR/ipc"
LOG="$BASE/logs/native-${GUEST}.log"
LOCK_DIR="$RUN_DIR/native.lock"
TRIGGER_FILE="$RUN_DIR/watchdog.triggered"
STATE_SCRIPT="$BASE/bin/session_state.sh"
HOST_STOP_SERVICES="zygote_HBT zygote audioserver surfaceflinger vendor.hwcomposer vender.mediatek.hardware.pq_aidl-default vendor.mmlpq-default vendor.audio-hal-aidl bluetooth_hal_service vendor.light-default vibratorfeature-hal-service vendor.sensors-hal-multihal vendor.mtkpower-service.mediatek vendor.mtkpower_applist-default camerahalserver cameraserver"

MODE="native"
STATE_ERROR=""
WD_PID=""
CAM_PID=""
NCTL_PID=""
GUEST_PID=""
RESTORED=0
WD_TRIGGERED=0

case "$GUEST" in
    ''|*[!A-Za-z0-9_-]*) echo "ERROR: Native invalid guest id: $GUEST" ; exit 2 ;;
esac
[ "${#GUEST}" -le 32 ] || { echo "ERROR: Native guest id too long"; exit 2; }
case "$TIMEOUT$HOLD_MS$REFRESH_HZ$BOOT_WAIT" in
    *[!0-9]*) echo "ERROR: Native invalid numeric setting"; exit 2 ;;
esac
[ "$REFRESH_HZ" -ne 0 ] 2>/dev/null || REFRESH_HZ=120
[ "$HOLD_MS" -ge 500 ] 2>/dev/null || HOLD_MS=3000
[ "$TIMEOUT" -ge 0 ] 2>/dev/null || TIMEOUT=60
[ "$BOOT_WAIT" -ge 30 ] 2>/dev/null || BOOT_WAIT=240

write_state() {
    [ -x "$STATE_SCRIPT" ] || return 0
    /system/bin/sh "$STATE_SCRIPT" "$MODE" "$GUEST" "$1" "${2:-}" >/dev/null 2>&1 || true
}
nstage() { echo "ONEOS_NATIVE_STAGE=$1 epoch_ms=$(date +%s%3N 2>/dev/null || echo 0)" >> "$LOG" 2>/dev/null || true; }

mkdir -p "$BASE/logs" "$RUN_DIR" "$IPC_DIR"

# One Native session at a time (stale lock from a dead PID is reclaimed).
if ! mkdir "$LOCK_DIR" 2>/dev/null; then
    old_lock_pid=$(cat "$LOCK_DIR/pid" 2>/dev/null || true)
    if [ -n "$old_lock_pid" ] && kill -0 "$old_lock_pid" 2>/dev/null; then
        echo "ERROR: Native Mode session already active (pid=$old_lock_pid)" >&2
        exit 1
    fi
    rm -rf "$LOCK_DIR"
    mkdir "$LOCK_DIR" || { echo "ERROR: Cannot acquire Native lock" >&2; exit 1; }
fi
echo $$ > "$LOCK_DIR/pid"
: > "$LOG"

write_state "starting"
nstage start

restore_all() {
    [ "$RESTORED" = "1" ] && return 0
    RESTORED=1
    echo "[$(date '+%F %T')] Restoring HyperOS 4 (Native Mode exit)..." >> "$LOG"
    [ -n "$CAM_PID" ] && kill -TERM "$CAM_PID" 2>/dev/null || true
    [ -n "$NCTL_PID" ] && kill -TERM "$NCTL_PID" 2>/dev/null || true
    [ -n "$WD_PID" ] && kill -TERM "$WD_PID" 2>/dev/null || true
    if [ -f "$RUN_DIR/native.active" ] || [ -n "$GUEST_PID" ] || [ -n "$CAM_PID" ] || [ -n "$WD_PID" ]; then
        touch "$IPC_DIR/guest.stop" 2>/dev/null || true
    fi
    if [ -n "$GUEST_PID" ] && kill -0 "$GUEST_PID" 2>/dev/null; then
        kill -TERM -"$GUEST_PID" 2>/dev/null || kill -TERM "$GUEST_PID" 2>/dev/null || true
        _gw=0
        while [ "$_gw" -lt 6 ] && kill -0 "$GUEST_PID" 2>/dev/null; do
            sleep 0.1
            _gw=$((_gw + 1))
        done
        kill -KILL -"$GUEST_PID" 2>/dev/null || kill -KILL "$GUEST_PID" 2>/dev/null || true
    fi
    [ -n "$CAM_PID" ] && kill -KILL "$CAM_PID" 2>/dev/null || true
    [ -n "$NCTL_PID" ] && kill -KILL "$NCTL_PID" 2>/dev/null || true
    [ -n "$WD_PID" ] && kill -KILL "$WD_PID" 2>/dev/null || true
    if [ -f "$RUN_DIR/native.active" ] || [ -n "$GUEST_PID" ] || [ -n "$CAM_PID" ] || [ -n "$WD_PID" ] || [ -f "$RUN_DIR/native.wifi_disabled_for_mobile" ] || [ -f "$RUN_DIR/native.orig_data_sub" ] || [ -f "$RUN_DIR/native.data_enabled_for_native" ]; then
        _already_restored=0
        if [ -f "$TRIGGER_FILE" ]; then
            _tw=0
            while [ -f "$RUN_DIR/native.active" ] && [ "$_tw" -lt 100 ]; do
                sleep 0.2
                _tw=$((_tw + 1))
            done
        fi
        if [ ! -f "$RUN_DIR/native.active" ] && [ ! -f "$RUN_DIR/native.wifi_disabled_for_mobile" ] && [ ! -f "$RUN_DIR/native.orig_data_sub" ] && [ ! -f "$RUN_DIR/native.data_enabled_for_native" ] && grep -q '^RESTORE_OK=1$' "$RUN_DIR/last_restore.state" 2>/dev/null; then
            _already_restored=1
        fi
        if [ "$_already_restored" = "1" ]; then
            echo "[$(date '+%F %T')] Host already restored" >> "$LOG"
        else
            /system/bin/sh "$BASE/bin/emergency_restore_host.sh" >> "$LOG" 2>&1 || true
        fi
    fi
    rm -f "$TRIGGER_FILE" 2>/dev/null || true
    if [ -n "$STATE_ERROR" ]; then
        write_state "failed" "$STATE_ERROR"
    else
        write_state "restored"
    fi
    rm -rf "$LOCK_DIR" 2>/dev/null || true
    echo "[$(date '+%F %T')] ONEOS_NATIVE_RESTORED=1 HyperOS 4 active" | tee -a "$LOG"
}

on_signal() {
    STATE_ERROR="${STATE_ERROR:-Native interrupt signal}"
    restore_all
    exit 143
}
trap restore_all EXIT
trap on_signal INT TERM

echo "[$(date '+%F %T')] OneOS-17T Native Mode: Preparing $GUEST before switching display..." | tee -a "$LOG"
if ! /system/bin/sh "$BASE/bin/preflight.sh" >> "$LOG" 2>&1; then
    STATE_ERROR="Native preflight failed"
    write_state "failed" "$STATE_ERROR"
    echo "ERROR: Native preflight failed" | tee -a "$LOG"
    exit 1
fi
nstage preflight_done

# Optional pre-boot Data SIM selection (auto | physical | esim | <subId>)
rm -f "$RUN_DIR/native.orig_data_sub" "$RUN_DIR/native.data_enabled_for_native" 2>/dev/null || true
if [ "$DATA_SIM" != "auto" ] && [ -n "$DATA_SIM" ]; then
    _isub_dump=$(timeout 3 /system/bin/dumpsys isub 2>/dev/null || true)
    _orig_sub=$(printf '%s\n' "$_isub_dump" | sed -n 's/.*defaultDataSubId=\([0-9][0-9]*\).*/\1/p' | head -n 1)
    _target_sub=""
    case "$DATA_SIM" in
        physical)
            _target_sub=$(printf '%s\n' "$_isub_dump" | awk '/\[SubscriptionInfoInternal:/ && /simSlotIndex=[0-9]/ && /isEmbedded=0/ { if (match($0, / id=[0-9]+/)) { print substr($0, RSTART+4, RLENGTH-4); exit } }')
            ;;
        esim)
            _target_sub=$(printf '%s\n' "$_isub_dump" | awk '/\[SubscriptionInfoInternal:/ && /simSlotIndex=[0-9]/ && /isEmbedded=1/ { if (match($0, / id=[0-9]+/)) { print substr($0, RSTART+4, RLENGTH-4); exit } }')
            ;;
        *[!0-9]*)
            _target_sub=""
            ;;
        *)
            _target_sub="$DATA_SIM"
            ;;
    esac
    if [ -n "$_target_sub" ]; then
        if [ -n "$_orig_sub" ] && [ "$_orig_sub" != "$_target_sub" ]; then
            echo "$_orig_sub" > "$RUN_DIR/native.orig_data_sub" 2>/dev/null || true
            /system/bin/service call isub 31 i32 "$_target_sub" >/dev/null 2>&1 || true
            /system/bin/settings put global multi_sim_data_call "$_target_sub" >/dev/null 2>&1 || true
            _sw=0
            while [ "$_sw" -lt 10 ]; do
                sleep 0.2
                _cur_sub=$(timeout 2 /system/bin/dumpsys isub 2>/dev/null | sed -n 's/.*defaultDataSubId=\([0-9][0-9]*\).*/\1/p' | head -n 1)
                [ "$_cur_sub" = "$_target_sub" ] && break
                _sw=$((_sw + 1))
            done
        fi
        echo "NATIVE_DATA_SIM_SET req=$DATA_SIM orig=${_orig_sub:-unknown} target=$_target_sub" >> "$LOG"
        _cur_md=$(settings get global mobile_data 2>/dev/null | tr -d '\r' || echo 0)
        if [ "$_cur_md" != "1" ]; then
            /system/bin/svc data enable >/dev/null 2>&1 || true
            echo "1" > "$RUN_DIR/native.data_enabled_for_native" 2>/dev/null || true
            sleep 0.5
        fi
        nstage data_sim_selected
    else
        echo "NATIVE_DATA_SIM_SKIP req=$DATA_SIM (no matching active SIM)" >> "$LOG"
    fi
fi

# Native Mode internet: host Wi-Fi dies with host system_server (wpa_supplicant exits).
# When mobile data is enabled, hand the default network to cellular before pausing HyperOS.
_WIFI_HANDOFF=0
rm -f "$RUN_DIR/native.wifi_disabled_for_mobile" 2>/dev/null || true
_host_mobile_data=$(settings get global mobile_data 2>/dev/null | tr -d '\r' || echo 0)
if [ "$_host_mobile_data" = "1" ] && cmd wifi status 2>/dev/null | grep -q '^Wifi is enabled'; then
    svc wifi disable 2>/dev/null || true
    echo "1" > "$RUN_DIR/native.wifi_disabled_for_mobile" 2>/dev/null || true
    _WIFI_HANDOFF=1
    nstage wifi_handoff
fi

# Stop any warm Zero-Stop guest cleanly BEFORE capturing display props or stopping HyperOS
if [ -f "$RUN_DIR/guest.pid" ] || grep -q oneos-mi /proc/mounts 2>/dev/null; then
    /system/bin/sh "$BASE/bin/guest_stop.sh" >> "$LOG" 2>&1 || true
fi

# Kill stale oneos helper instances from an interrupted session before arming anything.
_stale_helpers=0
for _pat in "$BASE/bin/oneos-watchdog" "$BASE/bin/oneos-camera-bridge"; do
    if "$BB" pgrep -f "$_pat" >/dev/null 2>&1; then
        pkill -TERM -f "$_pat" 2>/dev/null || true
        _stale_helpers=1
    fi
done
if [ "$_stale_helpers" = "1" ]; then
    sleep 0.2
    for _pat in "$BASE/bin/oneos-watchdog" "$BASE/bin/oneos-camera-bridge"; do
        pkill -KILL -f "$_pat" 2>/dev/null || true
    done
fi

# Capture host geometry & animation scales while HyperOS is still alive
WIDTH="${ONEOS_WIDTH:-}"
HEIGHT="${ONEOS_HEIGHT:-}"
DPI="${ONEOS_DPI:-460000}"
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
HOST_WIN_ANIM=$(settings get global window_animation_scale 2>/dev/null | tr -d '\r' || echo "0.5")
HOST_TRANS_ANIM=$(settings get global transition_animation_scale 2>/dev/null | tr -d '\r' || echo "0.5")
HOST_ANIM_DUR=$(settings get global animator_duration_scale 2>/dev/null | tr -d '\r' || echo "0.5")

# Pre-prepare guest rootfs & APEXes while HyperOS screen is still visible (minimizes black screen!)
if ! ONEOS_PREFLIGHT_OK=1 ONEOS_GUEST="$GUEST" /system/bin/sh "$BASE/bin/guest_prepare.sh" >> "$LOG" 2>&1; then
    STATE_ERROR="Native guest prepare failed"
    write_state "failed" "$STATE_ERROR"
    echo "ERROR: Native guest prepare failed" | tee -a "$LOG"
    exit 1
fi
nstage prepare_done
write_state "booting"

# Snapshot which host services are currently running so restore only brings those back.
: > "$RUN_DIR/native.stopped"
for _svc in $HOST_STOP_SERVICES; do
    _st=$(getprop "init.svc.$_svc" 2>/dev/null || true)
    if [ "$_st" = "running" ] || [ "$_svc" = "zygote" ] || [ "$_svc" = "surfaceflinger" ] || [ "$_svc" = "audioserver" ]; then
        echo "$_svc" >> "$RUN_DIR/native.stopped"
    fi
done

# Fresh IPC tmpfs and hardware watchdog BEFORE stopping HyperOS
"$BB" umount "$IPC_DIR" 2>/dev/null || "$BB" umount -l "$IPC_DIR" 2>/dev/null || true
"$BB" mount -t tmpfs -o size=32M,mode=0777 tmpfs "$IPC_DIR"
rm -f "$RUN_DIR/watchdog.confirm" "$RUN_DIR/watchdog.boot_confirm" "$IPC_DIR/guest.ready" "$IPC_DIR/guest.failed" "$IPC_DIR/guest.stop" "$IPC_DIR/touch.sock" "$IPC_DIR/frame.sock" "$IPC_DIR/net_ctl.sock" "$IPC_DIR/net.gate"

echo "[$(date '+%F %T')] Arming Native Mode boot watchdog (boot_timeout=${BOOT_WAIT}s, Vol+&Vol-=${HOLD_MS}ms)" | tee -a "$LOG"
rm -f "$TRIGGER_FILE" "$RUN_DIR/watchdog.triggered" 2>/dev/null || true
"$BASE/bin/oneos-watchdog" --timeout "$BOOT_WAIT" --hold-ms "$HOLD_MS" \
    --confirm-file "$RUN_DIR/watchdog.boot_confirm" --trigger-file "$TRIGGER_FILE" \
    --on-trigger "$BASE/bin/emergency_restore_host.sh" >> "$LOG" 2>&1 &
WD_PID=$!
_ww=0
while [ "$_ww" -lt 50 ]; do
    kill -0 "$WD_PID" 2>/dev/null || break
    grep -q 'WATCHDOG_READY' "$LOG" 2>/dev/null && break
    sleep 0.02
    _ww=$((_ww + 1))
done
if ! kill -0 "$WD_PID" 2>/dev/null || [ "$RESTORED" = "1" ]; then
    STATE_ERROR="Native boot watchdog failed to arm"
    exit 2
fi

# Cleanly stop HyperOS 4 userspace & hardware HALs (RAM-only ctl.stop; keeps adbd/netd/KernelSU!)
if [ "$_WIFI_HANDOFF" = "1" ]; then
    _mw=0
    while [ "$_mw" -lt 40 ]; do
        kill -0 "$WD_PID" 2>/dev/null || break
        if dumpsys connectivity 2>/dev/null | awk '
            /^Active default network: / { nid=$NF }
            index($0, "NetworkAgentInfo{network{" nid "} ") > 0 && /ni\{MOBILE/ { found=1 }
            END { exit(found ? 0 : 1) }
        '; then
            break
        fi
        sleep 0.15
        _mw=$((_mw + 1))
    done
    echo "NATIVE_WIFI_HANDOFF=1 mobile_default_wait=$_mw" >> "$LOG"
    nstage mobile_ready
    if ! kill -0 "$WD_PID" 2>/dev/null || [ -f "$TRIGGER_FILE" ] || [ "$RESTORED" = "1" ]; then
        echo "[$(date '+%F %T')] Native abort before host stop: watchdog fired" | tee -a "$LOG"
        STATE_ERROR=""
        exit 0
    fi
fi
if [ -x "$BASE/bin/oneos-net-ctl" ]; then
    "$BASE/bin/oneos-net-ctl" --mode native --sock "$IPC_DIR/net_ctl.sock" --gate "$IPC_DIR/net.gate" \
        --wifi-handoff-file "$RUN_DIR/native.wifi_disabled_for_mobile" >> "$LOG" 2>&1 &
    NCTL_PID=$!
    echo "$NCTL_PID" > "$RUN_DIR/net_ctl.pid" 2>/dev/null || true
fi
echo "1" > "$RUN_DIR/native.active"
echo "$GUEST" > "$RUN_DIR/guest.name"
echo "[$(date '+%F %T')] Pausing HyperOS 4 userspace (ctl.stop) for direct 120Hz HW + Audio + BT handoff..." | tee -a "$LOG"
for _svc in $HOST_STOP_SERVICES; do
    stop "$_svc" 2>/dev/null || true
done
# Poll for critical display/audio/camera/zygote services to stop instead of blind 1s sleep.
_waited=0
while [ "$_waited" -lt 16 ]; do
    _busy=0
    for _svc in zygote surfaceflinger vendor.hwcomposer audioserver camerahalserver; do
        [ "$(getprop "init.svc.$_svc" 2>/dev/null || true)" = "running" ] && _busy=1
    done
    [ "$_busy" = "0" ] && break
    sleep 0.15
    _waited=$((_waited + 1))
done
nstage host_stopped

# Abort if the watchdog or restore already fired during host teardown.
if [ "$RESTORED" = "1" ] || ! kill -0 "$WD_PID" 2>/dev/null || [ ! -f "$RUN_DIR/native.active" ]; then
    echo "[$(date '+%F %T')] Native abort: watchdog/restore fired during host stop — restoring HyperOS 4" | tee -a "$LOG"
    STATE_ERROR=""
    restore_all
    exit 2
fi

# Launch isolated guest container in Native Mode (direct real HWC3 + Audio + BT + Lights + Vibrator + Touch!)
ONEOS_NATIVE_MODE=1 ONEOS_GUEST="$GUEST" ONEOS_IPC_DIR="$IPC_DIR" ONEOS_REFRESH_HZ="$REFRESH_HZ" \
    ONEOS_WIDTH="$WIDTH" ONEOS_HEIGHT="$HEIGHT" ONEOS_DPI="$DPI" ONEOS_PREPARED=1 ONEOS_PREFLIGHT_OK=1 \
    ONEOS_HOST_WIN_ANIM="$HOST_WIN_ANIM" ONEOS_HOST_TRANS_ANIM="$HOST_TRANS_ANIM" ONEOS_HOST_ANIM_DUR="$HOST_ANIM_DUR" \
    "$BB" setsid /system/bin/sh "$BASE/bin/guest_start_virtual.sh" </dev/null >> "$LOG" 2>&1 &
GUEST_PID=$!
echo "$GUEST_PID" > "$RUN_DIR/guest.pid"
nstage virtual_launched

waited=0
while [ "$waited" -lt "$((BOOT_WAIT * 5))" ]; do
    waited_s=$((waited / 5))
    if ! kill -0 "$WD_PID" 2>/dev/null; then
        echo "[$(date '+%F %T')] Watchdog triggered during boot (${waited_s}s)" | tee -a "$LOG"
        STATE_ERROR=""
        exit 0
    fi
    if [ -f "$TRIGGER_FILE" ]; then
        _tw=0
        while [ "$_tw" -lt 150 ] && kill -0 "$WD_PID" 2>/dev/null; do
            sleep 0.2
            _tw=$((_tw + 1))
        done
        [ -f "$RUN_DIR/native.active" ] || WD_TRIGGERED=1
        echo "[$(date '+%F %T')] Watchdog triggered during boot (${waited_s}s)" | tee -a "$LOG"
        STATE_ERROR=""
        exit 0
    fi
    if [ -f "$IPC_DIR/guest.failed" ]; then
        STATE_ERROR="Native guest reported boot failure (${waited_s}s)"
        echo "[$(date '+%F %T')] ERROR: $STATE_ERROR — restoring HyperOS 4" | tee -a "$LOG"
        write_state "failed" "$STATE_ERROR"
        exit 2
    fi
    if [ -f "$IPC_DIR/guest.ready" ]; then
        echo "[$(date '+%F %T')] ONEOS_NATIVE_ACTIVE=1 guest=$GUEST ready=${waited_s}s (Vol+&Vol- 3s to return to HyperOS 4)" | tee -a "$LOG"
        nstage guest_ready_seen
        break
    fi
    if ! kill -0 "$GUEST_PID" 2>/dev/null; then
        sleep 0.5
        if ! kill -0 "$WD_PID" 2>/dev/null; then
            echo "[$(date '+%F %T')] Watchdog triggered during boot (${waited_s}s)" | tee -a "$LOG"
            STATE_ERROR=""
            exit 0
        fi
        STATE_ERROR="Native guest exited early (${waited_s}s)"
        echo "[$(date '+%F %T')] ERROR: $STATE_ERROR — restoring HyperOS 4" | tee -a "$LOG"
        write_state "failed" "$STATE_ERROR"
        exit 2
    fi
    sleep 0.2
    waited=$((waited + 1))
done

if [ ! -f "$IPC_DIR/guest.ready" ]; then
    STATE_ERROR="Native guest timed out after ${BOOT_WAIT}s"
    echo "[$(date '+%F %T')] ERROR: $STATE_ERROR — restoring HyperOS 4" | tee -a "$LOG"
    write_state "failed" "$STATE_ERROR"
    exit 3
fi

if [ "$RESTORED" = "1" ] || ! kill -0 "$WD_PID" 2>/dev/null || ! kill -0 "$GUEST_PID" 2>/dev/null; then
    STATE_ERROR="Native guest/watchdog exited during transition"
    exit 2
fi

# Transition from boot watchdog to live session watchdog (Vol+&Vol- 3s ALWAYS armed!)
if [ -n "$WD_PID" ] && kill -0 "$WD_PID" 2>/dev/null; then
    kill -TERM "$WD_PID" 2>/dev/null || true
    _wdead=0
    while [ "$_wdead" -lt 20 ] && kill -0 "$WD_PID" 2>/dev/null; do
        sleep 0.1
        _wdead=$((_wdead + 1))
    done
    if kill -0 "$WD_PID" 2>/dev/null; then
        kill -KILL "$WD_PID" 2>/dev/null || true
    fi
    wait "$WD_PID" 2>/dev/null || true
fi
# Make sure no stale watchdog remains before arming the live one.
pkill -TERM -f "$BASE/bin/oneos-watchdog" 2>/dev/null || true
sleep 0.2
pkill -KILL -f "$BASE/bin/oneos-watchdog" 2>/dev/null || true

rm -f "$TRIGGER_FILE" 2>/dev/null || true
LIVE_TIMEOUT="$TIMEOUT"
if [ "$AUTO_CONFIRM" = "1" ]; then
    LIVE_TIMEOUT=0
    touch "$RUN_DIR/watchdog.confirm" 2>/dev/null || true
else
    rm -f "$RUN_DIR/watchdog.confirm" 2>/dev/null || true
fi
write_state "ready"
echo "[$(date '+%F %T')] Arming live Native Mode watchdog (timeout=${LIVE_TIMEOUT}s, Vol+&Vol-=${HOLD_MS}ms, auto_confirm=${AUTO_CONFIRM})" | tee -a "$LOG"
"$BASE/bin/oneos-watchdog" --timeout "$LIVE_TIMEOUT" --hold-ms "$HOLD_MS" \
    --confirm-file "$RUN_DIR/watchdog.confirm" --trigger-file "$TRIGGER_FILE" --target-pid "$GUEST_PID" \
    --on-trigger "$BASE/bin/emergency_restore_host.sh" >> "$LOG" 2>&1 &
WD_PID=$!
sleep 0.2
if ! kill -0 "$WD_PID" 2>/dev/null; then
    STATE_ERROR="Native live watchdog failed to arm"
    write_state "failed" "$STATE_ERROR"
    exit 2
fi

# Monitor watchdog & guest liveness — if guest dies at any time, restore HyperOS 4 immediately!
while kill -0 "$WD_PID" 2>/dev/null; do
    if [ -f "$TRIGGER_FILE" ]; then
        break
    fi
    if ! kill -0 "$GUEST_PID" 2>/dev/null; then
        sleep 0.5
        if [ -f "$TRIGGER_FILE" ] || ! kill -0 "$WD_PID" 2>/dev/null; then
            break
        fi
        STATE_ERROR="Native guest exited unexpectedly"
        echo "[$(date '+%F %T')] $STATE_ERROR — restoring HyperOS 4 immediately" | tee -a "$LOG"
        write_state "failed" "$STATE_ERROR"
        kill -TERM "$WD_PID" 2>/dev/null || true
        break
    fi
    sleep 1
done
wait "$WD_PID" 2>/dev/null || true
if [ -f "$TRIGGER_FILE" ] && [ ! -f "$RUN_DIR/native.active" ]; then
    WD_TRIGGERED=1
fi
