#!/system/bin/sh
# OneOS-17T Emergency / Clean Host HyperOS 4 Restorer (idempotent, zero-reboot)
# Safe to invoke from oneos-watchdog, guest_start_native.sh trap, guest_stop.sh or ADB.
# Preserves KernelSU (shark-en) temproot and SELinux Enforcing.

set -u

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
RUN_DIR="$BASE/run"
IPC_DIR="$RUN_DIR/ipc"
RESTORE_LOCK="$RUN_DIR/restore.lock"
STATE_OUT="$RUN_DIR/last_restore.state"

mkdir -p "$RUN_DIR" 2>/dev/null || true

# Serialize overlapping restores (watchdog + supervisor trap + manual stop).
_lock_wait=0
while ! mkdir "$RESTORE_LOCK" 2>/dev/null; do
    _lock_pid=$(cat "$RESTORE_LOCK/pid" 2>/dev/null || true)
    _now=$(date +%s 2>/dev/null || echo 0)
    _mtime=$(stat -c %Y "$RESTORE_LOCK" 2>/dev/null || echo 0)
    if [ -n "$_lock_pid" ] && ! kill -0 "$_lock_pid" 2>/dev/null; then
        rm -rf "$RESTORE_LOCK" 2>/dev/null || true
        continue
    fi
    if [ "$_mtime" -gt 0 ] && [ $((_now - _mtime)) -gt 25 ]; then
        rm -rf "$RESTORE_LOCK" 2>/dev/null || true
        continue
    fi
    _lock_wait=$((_lock_wait + 1))
    if [ "$_lock_wait" -gt 150 ]; then
        echo "EMERGENCY_RESTORE_BUSY: another restore is still running" >&2
        exit 4
    fi
    sleep 0.2
done
echo $$ > "$RESTORE_LOCK/pid" 2>/dev/null || true
trap 'rm -rf "$RESTORE_LOCK" 2>/dev/null || true' EXIT

WAS_NATIVE=0
[ -f "$RUN_DIR/native.active" ] && WAS_NATIVE=1
GUEST_NAME=$(cat "$RUN_DIR/guest.name" 2>/dev/null || true)
if [ -z "$GUEST_NAME" ] && [ -f "$RUN_DIR/session.state" ]; then
    GUEST_NAME=$(sed -n 's/^GUEST=//p' "$RUN_DIR/session.state" 2>/dev/null | head -n 1)
fi
HAS_IPC=0
[ -d "$IPC_DIR" ] && HAS_IPC=1

# Preserve a possible BPF allowlist journal before guest_stop unmounts the IPC tmpfs.
if [ -f "$IPC_DIR/bpf_uids.journal" ]; then
    cp -f "$IPC_DIR/bpf_uids.journal" "$RUN_DIR/bpf_uids.journal" 2>/dev/null || true
fi

# 1. Stop stray host helper processes and any running guest.
for _pat in "$BASE/bin/oneos-watchdog" "$BASE/bin/oneos-camera-bridge" "$BASE/bin/oneos-net-ctl"; do
    pkill -TERM -f "$_pat" 2>/dev/null || true
done
touch "$IPC_DIR/guest.stop" 2>/dev/null || true
if [ -f "$RUN_DIR/guest.pid" ]; then
    _GPID=$(cat "$RUN_DIR/guest.pid" 2>/dev/null || true)
    if [ -n "$_GPID" ] && kill -0 "$_GPID" 2>/dev/null; then
        kill -TERM -"$_GPID" 2>/dev/null || kill -TERM "$_GPID" 2>/dev/null || true
        sleep 0.5
        kill -KILL -"$_GPID" 2>/dev/null || kill -KILL "$_GPID" 2>/dev/null || true
    fi
fi

# Stop guest-side hardware HAL instances, cgroup processes, and all guest mounts.
ONEOS_RESTORING_HOST=1 /system/bin/sh "$BASE/bin/guest_stop.sh" >/dev/null 2>&1 || true
for _pat in "$BASE/bin/oneos-watchdog" "$BASE/bin/oneos-camera-bridge" "$BASE/bin/oneos-net-ctl"; do
    pkill -KILL -f "$_pat" 2>/dev/null || true
done
rm -f "$RUN_DIR/guest.pid" "$RUN_DIR/guest.name" "$RUN_DIR/watchdog.confirm" "$RUN_DIR/watchdog.boot_confirm" 2>/dev/null || true

# 2. Restart HyperOS 4 services in dependency order.
# Restore the snapshot captured before Native Mode; fall back to the full list if absent.
FULL_LIST="vender.mediatek.hardware.pq_aidl-default vendor.mmlpq-default vendor.hwcomposer vendor.audio-hal-aidl bluetooth_hal_service vendor.light-default vibratorfeature-hal-service vendor.sensors-hal-multihal vendor.mtkpower_applist-default vendor.mtkpower-service.mediatek surfaceflinger audioserver camerahalserver cameraserver"
SNAP=""
[ -s "$RUN_DIR/native.stopped" ] && SNAP=$(tr '\n' ' ' < "$RUN_DIR/native.stopped" 2>/dev/null || true)
RESTORE_ALL=0
for _arg in "$@"; do [ "$_arg" = "--all" ] && RESTORE_ALL=1; done

# Redundant invocation after a completed restore (supervisor trap racing guest_stop):
# keep the first restore's full record instead of overwriting it with an empty one.
_mchk=$(awk -v p="$BASE" '$5 == p || index($5, p "/") == 1' /proc/self/mountinfo 2>/dev/null | wc -l)
if [ "$WAS_NATIVE" = "0" ] && [ "$RESTORE_ALL" = "0" ] && [ ! -s "$RUN_DIR/native.stopped" ] \
   && [ ! -f "$RUN_DIR/native.wifi_disabled_for_mobile" ] \
   && [ ! -f "$RUN_DIR/native.orig_data_sub" ] \
   && [ ! -f "$RUN_DIR/native.data_enabled_for_native" ] \
   && [ "${_mchk:-1}" = "0" ] && [ "$(getenforce 2>/dev/null || echo unknown)" = "Enforcing" ] \
   && grep -q '^RESTORE_OK=1$' "$STATE_OUT" 2>/dev/null \
   && [ "$(getprop init.svc.zygote 2>/dev/null || true)" = "running" ] \
   && [ "$(getprop init.svc.surfaceflinger 2>/dev/null || true)" = "running" ] \
   && [ "$(getprop init.svc.audioserver 2>/dev/null || true)" = "running" ] \
   && [ "$(getprop init.svc.cameraserver 2>/dev/null || true)" = "running" ]; then
    echo "EMERGENCY_RESTORE_HOST_NOOP already restored"
    exit 0
fi

should_restore() {
    _svc="$1"
    if [ -n "$SNAP" ]; then
        case " $SNAP " in *" $_svc "*) return 0 ;; esac
        return 1
    fi
    if [ "$WAS_NATIVE" = "1" ] || [ "$RESTORE_ALL" = "1" ]; then
        return 0
    fi
    return 0
}

RESTORED=""
FAILED=""
for _svc in $FULL_LIST; do
    if ! should_restore "$_svc"; then
        continue
    fi
    if [ "$_svc" = "zygote_HBT" ]; then
        continue
    fi
    _cur=$(getprop "init.svc.$_svc" 2>/dev/null || true)
    if [ "$_cur" = "running" ]; then
        continue
    fi
    start "$_svc" 2>/dev/null || true
    _w=0
    while [ "$_w" -lt 25 ]; do
        _cur=$(getprop "init.svc.$_svc" 2>/dev/null || true)
        [ "$_cur" = "running" ] && break
        sleep 0.2
        _w=$((_w + 1))
    done
    if [ "$_cur" = "running" ]; then
        RESTORED="$RESTORED $_svc"
    else
        FAILED="$FAILED $_svc"
    fi
    [ "$_svc" = "camerahalserver" ] && sleep 1
done

# zygote_HBT is a test-only service normally stopped; restore it only if snapshot had it running.
case " $SNAP " in
    *" zygote_HBT "*)
        if [ "$(getprop init.svc.zygote_HBT 2>/dev/null || true)" != "running" ]; then
            start zygote_HBT 2>/dev/null || true
            _w=0
            while [ "$_w" -lt 15 ]; do
                [ "$(getprop init.svc.zygote_HBT 2>/dev/null || true)" = "running" ] && break
                sleep 0.2
                _w=$((_w + 1))
            done
        fi
        ;;
esac

# Reset netd once per Native session so ConnectivityService avoids stale DNS resolver state.
NETD_RESTARTED=0
if [ "$WAS_NATIVE" = "1" ]; then
    _old_netd_pid=$(getprop init.svc_debug_pid.netd 2>/dev/null || true)
    setprop ctl.restart netd 2>/dev/null || true
    _w=0
    while [ "$_w" -lt 40 ]; do
        _np=$(getprop init.svc_debug_pid.netd 2>/dev/null || true)
        if [ -n "$_np" ] && [ "$_np" != "$_old_netd_pid" ] && [ "$(getprop init.svc.netd 2>/dev/null || true)" = "running" ]; then
            break
        fi
        sleep 0.2
        _w=$((_w + 1))
    done
    sleep 0.5
    NETD_RESTARTED=1
fi

# If Native Mode left a host BPF UID journal, revert it now that guest is stopped.
for _j in "$RUN_DIR/bpf_uids.journal" "$BASE"/guests/*/data/oneos_bpf.journal; do
    [ -f "$_j" ] || continue
    [ -x "$BASE/bin/oneos-net-proxy" ] || break
    _bpf_dir=""
    for _bd in /sys/fs/bpf/netd_shared /sys/fs/bpf/netd /sys/fs/bpf; do
        [ -e "$_bd/map_netd_uid_owner_map" ] && { _bpf_dir="$_bd"; break; }
    done
    if [ -n "$_bpf_dir" ]; then
        "$BASE/bin/oneos-net-proxy" --cleanup-bpf-dir "$_bpf_dir" --journal "$_j" 2>/dev/null || true
    else
        rm -f "$_j" 2>/dev/null || true
    fi
done
rm -f "$RUN_DIR/bpf_uids.journal" 2>/dev/null || true

# Start zygote only after netd has been reset/ready so ConnectivityService does not hit
# IDnsResolver.getUnstableInterface "Already called by AID_SYSTEM" during restore.
if [ "$(getprop init.svc.zygote 2>/dev/null || true)" != "running" ]; then
    start zygote 2>/dev/null || true
    _w=0
    while [ "$_w" -lt 25 ]; do
        [ "$(getprop init.svc.zygote 2>/dev/null || true)" = "running" ] && break
        sleep 0.2
        _w=$((_w + 1))
    done
    if [ "$(getprop init.svc.zygote 2>/dev/null || true)" = "running" ]; then
        RESTORED="$RESTORED zygote"
    else
        FAILED="$FAILED zygote"
    fi
fi

# Restore host data SIM, mobile data toggle, and Wi-Fi after zygote restarts.
if [ -f "$RUN_DIR/native.orig_data_sub" ] || [ -f "$RUN_DIR/native.data_enabled_for_native" ] || [ -f "$RUN_DIR/native.wifi_disabled_for_mobile" ]; then
    _orig_sub=""
    if [ -f "$RUN_DIR/native.orig_data_sub" ]; then
        IFS= read -r _orig_sub < "$RUN_DIR/native.orig_data_sub" 2>/dev/null || _orig_sub=""
        rm -f "$RUN_DIR/native.orig_data_sub" 2>/dev/null || true
    fi
    _disable_data=0
    if [ -f "$RUN_DIR/native.data_enabled_for_native" ]; then
        _disable_data=1
        rm -f "$RUN_DIR/native.data_enabled_for_native" 2>/dev/null || true
    fi
    _enable_wifi=0
    if [ -f "$RUN_DIR/native.wifi_disabled_for_mobile" ]; then
        _enable_wifi=1
        rm -f "$RUN_DIR/native.wifi_disabled_for_mobile" 2>/dev/null || true
    fi
    (
        _wi=0
        while [ "$_wi" -lt 120 ]; do
            _ready_any=0
            if timeout 3 /system/bin/cmd wifi status 2>/dev/null | grep -q '^Wifi is '; then
                _ready_any=1
                break
            fi
            sleep 0.5
            _wi=$((_wi + 1))
        done
        if [ -n "$_orig_sub" ]; then
            _si=0
            while [ "$_si" -lt 60 ]; do
                if timeout 3 /system/bin/service check isub 2>/dev/null | grep -q ': found'; then
                    timeout 4 /system/bin/service call isub 31 i32 "$_orig_sub" >/dev/null 2>&1 || true
                    timeout 3 /system/bin/settings put global multi_sim_data_call "$_orig_sub" >/dev/null 2>&1 || true
                    _cur_s=$(timeout 2 /system/bin/dumpsys isub 2>/dev/null | sed -n 's/.*defaultDataSubId=\([0-9][0-9]*\).*/\1/p' | head -n 1)
                    [ "$_cur_s" = "$_orig_sub" ] && break
                fi
                sleep 0.5
                _si=$((_si + 1))
            done
        fi
        if [ "$_disable_data" = "1" ]; then
            timeout 4 /system/bin/svc data disable >/dev/null 2>&1 || true
        fi
        if [ "$_enable_wifi" = "1" ]; then
            timeout 5 /system/bin/cmd wifi set-wifi-enabled enabled >/dev/null 2>&1 || timeout 5 /system/bin/svc wifi enable >/dev/null 2>&1 || true
        fi
    ) >/dev/null 2>&1 &
fi

# 3. Verify invariants & write machine-readable restore summary.
MOUNTS=$(awk -v p="$BASE" '$5 == p || index($5, p "/") == 1' /proc/self/mountinfo 2>/dev/null | wc -l)
MOUNTS=${MOUNTS:-0}
LOOPS=$("$BB" losetup -a 2>/dev/null | grep -c '/data/adb/oneos-mi/' || true)
LOOPS=${LOOPS:-0}
SELINUX=$(getenforce 2>/dev/null || echo unknown)
CRIT_MISSING=""
for _svc in zygote surfaceflinger audioserver cameraserver camerahalserver; do
    [ "$(getprop "init.svc.$_svc" 2>/dev/null || true)" = "running" ] || CRIT_MISSING="$CRIT_MISSING $_svc"
done
if [ "$MOUNTS" = "0" ] && [ "$LOOPS" = "0" ] && [ "$SELINUX" = "Enforcing" ] && [ -z "$CRIT_MISSING" ]; then
    RESTORE_OK=1
else
    RESTORE_OK=0
fi
[ -n "$CRIT_MISSING" ] && FAILED="$FAILED $CRIT_MISSING"

now=$(date +%s 2>/dev/null || echo 0)
_safe_guest=$(printf '%s' "$GUEST_NAME" | tr -c 'A-Za-z0-9_-' '_')
_tmp="$STATE_OUT.tmp.$$"
{
    printf 'GUEST=%s\n' "$_safe_guest"
    printf 'RESTORE_OK=%s\n' "$RESTORE_OK"
    printf 'MOUNTS=%s\n' "$MOUNTS"
    printf 'LOOPS=%s\n' "$LOOPS"
    printf 'SELINUX=%s\n' "$SELINUX"
    printf 'NETD_RESTARTED=%s\n' "$NETD_RESTARTED"
    printf 'FAILED_SERVICES=%s\n' "$(printf '%s' "$FAILED" | tr -s ' ' | sed 's/^ //')"
    printf 'RESTORED_SERVICES=%s\n' "$(printf '%s' "$RESTORED" | tr -s ' ' | sed 's/^ //')"
    printf 'UPDATED=%s\n' "$now"
} > "$_tmp" 2>/dev/null || true
mv -f "$_tmp" "$STATE_OUT" 2>/dev/null || rm -f "$_tmp"

rm -f "$RUN_DIR/native.stopped" "$RUN_DIR/native.active" 2>/dev/null || true
if [ "$RESTORE_OK" = "1" ]; then
    echo "EMERGENCY_RESTORE_HOST_OK mounts=$MOUNTS selinux=$SELINUX"
    exit 0
fi
echo "EMERGENCY_RESTORE_HOST_FAILED mounts=$MOUNTS selinux=$SELINUX failed=$FAILED" >&2
exit 1
