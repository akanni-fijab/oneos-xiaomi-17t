#!/system/bin/sh
# Read-only Native Mode readiness and host-health check.
# Never stops services, mounts images, or mutates host state.
set -u

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
fails=0
warns=0

ok()   { echo "OK   $*"; }
warn() { warns=$((warns + 1)); echo "WARN $*"; }
fail() { fails=$((fails + 1)); echo "FAIL $*"; }

if [ "$(id -u 2>/dev/null || echo 1)" = "0" ]; then
    ok "root uid=0"
else
    fail "root required (shark-en KernelSU temproot)"
fi

se=$(getenforce 2>/dev/null || echo unknown)
if [ "$se" = "Enforcing" ]; then
    ok "SELinux Enforcing"
else
    fail "SELinux is $se (must stay Enforcing)"
fi

if [ -x "$BB" ]; then
    ok "KernelSU busybox present"
else
    fail "KernelSU busybox missing at $BB"
fi

left=$(awk -v p="$BASE" '$5 == p || index($5, p "/") == 1' /proc/self/mountinfo 2>/dev/null | wc -l)
if [ "${left:-0}" = "0" ]; then
    ok "no active OneOS mounts"
else
    warn "OneOS mounts still present: $left"
fi

req_scripts="preflight.sh guest_prepare.sh guest_start_virtual.sh guest_start_fullscreen.sh guest_start_native.sh guest_stop.sh emergency_restore_host.sh cleanup.sh session_state.sh native_ready.sh"
missing=""
for f in $req_scripts; do
    [ -x "$BASE/bin/$f" ] || missing="$missing $f"
done
if [ -z "$missing" ]; then
    ok "runtime scripts present"
else
    fail "missing runtime scripts:$missing"
fi

req_bins="oneos-watchdog oneos-apex-stub oneos-zygote-launcher oneos-camera-bridge oneos-camera-provider oneos-net-proxy oneos-prop-patch oneos-prop-sink oneos-bpf-clone oneos-display-presenter oneos-simg2img oneos-input-injector oneos-touch-router oneos-audio-sink"
missing=""
for b in $req_bins; do
    [ -x "$BASE/bin/$b" ] || missing="$missing $b"
done
if [ -z "$missing" ]; then
    ok "runtime native helpers present"
else
    fail "missing runtime helpers:$missing"
fi

for f in libqti_performance.so oneos-net-agent.dex; do
    if [ -f "$BASE/bin/$f" ]; then
        ok "asset $f present"
    else
        warn "asset $f missing"
    fi
done

for f in camera_unit_config oplus_camera_feature_config oplus_camera_config quick_visibility_white_list; do
    if [ -f "$BASE/bin/$f" ]; then
        ok "camera config $f present"
    else
        warn "camera config $f missing"
    fi
done

vhals="/vendor/bin/hw/android.hardware.graphics.composer@3.3-service /vendor/bin/hw/vendor.mediatek.hardware.pq_aidl-service /vendor/bin/hw/vendor.mediatek.hardware.mmlpq@V1-service /vendor/bin/hw/android.hardware.audio.service-aidl.mediatek /vendor/bin/hw/android.hardware.bluetooth-service-mediatek /odm/bin/hw/android.hardware.lights-service.mediatek /odm/bin/hw/vendor.xiaomi.hardware.vibratorfeature.service /vendor/bin/hw/android.hardware.sensors-service.multihal /vendor/bin/hw/vendor.mediatek.hardware.mtkpower-service.mediatek /vendor/bin/hw/vendor.mediatek.hardware.mtkpower_applist-service.mediatek"
missing=""
for v in $vhals; do
    [ -x "$v" ] || missing="$missing $(basename "$v")"
done
if [ -z "$missing" ]; then
    ok "MediaTek native HAL binaries present"
else
    warn "native HAL binaries missing (fallbacks may be used):$missing"
fi

if [ -x "$BASE/bin/oneos-watchdog" ]; then
    wd_out=$(timeout 2 "$BASE/bin/oneos-watchdog" --dry-run --timeout 1 --hold-ms 3000 2>&1 || true)
    wd_nfds=$(printf '%s\n' "$wd_out" | sed -n 's/.*WATCHDOG_READY nfds=\([0-9][0-9]*\).*/\1/p' | head -n 1)
    if [ -n "$wd_nfds" ] && [ "$wd_nfds" -gt 0 ] 2>/dev/null; then
        ok "watchdog key devices reachable (nfds=$wd_nfds)"
    else
        warn "watchdog key devices not detected"
    fi
fi

crit_services="zygote surfaceflinger audioserver cameraserver vendor.hwcomposer vender.mediatek.hardware.pq_aidl-default vendor.mmlpq-default vendor.audio-hal-aidl bluetooth_hal_service vendor.mtkpower-service.mediatek"
missing=""
for s in $crit_services; do
    st=$(getprop "init.svc.$s" 2>/dev/null || true)
    [ "$st" = "running" ] || missing="$missing $s=${st:-missing}"
done
if [ -z "$missing" ]; then
    ok "HyperOS critical services running"
else
    fail "HyperOS services not running:$missing"
fi

if [ -f "$BASE/run/native.active" ]; then
    warn "Native Mode appears active (run/active marker present)"
else
    ok "no active Native Mode marker"
fi

if [ -f "$BASE/run/last_restore.state" ]; then
    rline=$(tr '\n' ' ' < "$BASE/run/last_restore.state" 2>/dev/null)
    echo "INFO last_restore: $rline"
fi
if [ -f "$BASE/run/session.state" ]; then
    sline=$(tr '\n' ' ' < "$BASE/run/session.state" 2>/dev/null)
    echo "INFO session: $sline"
fi

if [ "$fails" -eq 0 ]; then
    echo "NATIVE_READY=1 warnings=$warns"
    exit 0
else
    echo "NATIVE_READY=0 failures=$fails warnings=$warns"
    exit 1
fi
