#!/system/bin/sh
# Isolated Container Boot Engine (Virtual / Headless mode)
# Ported for Xiaomi 17T (chagall / MT6899 / Mali-G720 MC8 / HyperOS 4 / Android 17 SDK 37)
# with locked bootloader + shark-en KernelSU temproot + SELinux Enforcing.
#
# - Strictly isolated under /data/adb/oneos-mi/ (mount-ns + pivot_root + separate binderfs).
# - Host HyperOS 4 UI, SurfaceFlinger, zygote, vold, gatekeeper, SELinux, and persist.* props
#   are 100% UNTOUCHED.
# - Never invokes reboot (preserves shark-en KernelSU temproot).

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
GUEST="${ONEOS_GUEST:-aosp17}"
TIMEOUT="${ONEOS_TIMEOUT:-30}"
IPC_DIR="${ONEOS_IPC_DIR:-}"
NATIVE_MODE="${ONEOS_NATIVE_MODE:-0}"
PREPARED="${ONEOS_PREPARED:-0}"
ONEOS_PREFLIGHT_OK="${ONEOS_PREFLIGHT_OK:-0}"
ONEOS_EXPECT_PRESENTER="${ONEOS_EXPECT_PRESENTER:-0}"
export ONEOS_PREFLIGHT_OK ONEOS_EXPECT_PRESENTER
case "$GUEST" in
    ''|*[!A-Za-z0-9_-]*) echo "ERROR: invalid guest id: $GUEST" >&2; exit 2 ;;
esac
[ "${#GUEST}" -le 32 ] || { echo "ERROR: guest id too long" >&2; exit 2; }
GDIR="$BASE/guests/$GUEST"
ROOTFS="$GDIR/rootfs"
GDATA="$GDIR/data"
BDIR="$BASE/run/binderfs"
LOG="$BASE/logs/virtual-${GUEST}.log"
: > "$LOG" 2>/dev/null || true

now_ms() { date +%s%3N 2>/dev/null || echo 0; }
stage() { echo "ONEOS_STAGE=$1 epoch_ms=$(now_ms)" >> "$LOG" 2>/dev/null || true; }

if [ "$ONEOS_PREFLIGHT_OK" != "1" ]; then
    /system/bin/sh "$BASE/bin/preflight.sh" >> "$LOG" 2>&1
fi
/system/bin/sh "$BASE/bin/binderfs_init.sh" "$BDIR" >> "$LOG" 2>&1
if [ "$PREPARED" != "1" ]; then
    ONEOS_PREFLIGHT_OK=1 /system/bin/sh "$BASE/bin/guest_prepare.sh" >> "$LOG" 2>&1
fi
stage prepare_done

# Auto-detect host SoC, SDK, animation scales, and physical display geometry (defaults match Xiaomi 17T chagall)
HOST_SDK=$(getprop ro.build.version.sdk 2>/dev/null | tr -d '\r' || echo 37)
[ -n "$HOST_SDK" ] || HOST_SDK=37
HOST_SOC=$(getprop ro.board.platform 2>/dev/null | tr -d '\r' || echo mt6899)
[ -n "$HOST_SOC" ] || HOST_SOC=mt6899
HOST_WIN_ANIM="${ONEOS_HOST_WIN_ANIM:-}"
HOST_TRANS_ANIM="${ONEOS_HOST_TRANS_ANIM:-}"
HOST_ANIM_DUR="${ONEOS_HOST_ANIM_DUR:-}"
if [ "$NATIVE_MODE" != "1" ]; then
    [ -n "$HOST_WIN_ANIM" ] || HOST_WIN_ANIM=$(settings get global window_animation_scale 2>/dev/null | tr -d '\r' || true)
    [ -n "$HOST_TRANS_ANIM" ] || HOST_TRANS_ANIM=$(settings get global transition_animation_scale 2>/dev/null | tr -d '\r' || true)
    [ -n "$HOST_ANIM_DUR" ] || HOST_ANIM_DUR=$(settings get global animator_duration_scale 2>/dev/null | tr -d '\r' || true)
fi

if [ "$NATIVE_MODE" != "1" ] && { [ -z "${ONEOS_WIDTH:-}" ] || [ -z "${ONEOS_HEIGHT:-}" ]; }; then
    _WMSZ=$(wm size 2>/dev/null | grep -m1 'Physical size:' | awk '{print $NF}' || true)
    case "$_WMSZ" in
        *x*)
            ONEOS_WIDTH="${ONEOS_WIDTH:-${_WMSZ%x*}}"
            ONEOS_HEIGHT="${ONEOS_HEIGHT:-${_WMSZ#*x}}"
            ;;
    esac
fi
ONEOS_WIDTH="${ONEOS_WIDTH:-1268}"
ONEOS_HEIGHT="${ONEOS_HEIGHT:-2756}"
ONEOS_DPI="${ONEOS_DPI:-460000}"
ONEOS_REFRESH_HZ="${ONEOS_REFRESH_HZ:-120}"

chmod 0666 "$BDIR/binder" "$BDIR/hwbinder" "$BDIR/vndbinder" 2>/dev/null || true
mkdir -p "$GDATA/oneos_bin" "$GDATA/system/environ" "$GDATA/local/tmp" "$BASE/logs" "$BASE/run"

# Isolated 512 KiB fake FRP block device (loop-backed in $GDIR, OUTSIDE $GDATA so
# guest /data SELinux relabeling never overwrites its ksu_file label!)
FRP_IMG="$GDIR/oneos_frp.img"
if [ ! -f "$FRP_IMG" ]; then
    "$BB" dd if=/dev/zero of="$FRP_IMG" bs=1024 count=512 2>/dev/null || true
fi
rm -f "$GDATA/oneos_frp.img" 2>/dev/null || true
chcon u:object_r:ksu_file:s0 "$FRP_IMG" 2>/dev/null || chcon u:object_r:system_file:s0 "$FRP_IMG" 2>/dev/null || true
FRP_LOOP=$("$BB" losetup -f 2>/dev/null || true)
if [ -n "$FRP_LOOP" ]; then
    if "$BB" losetup "$FRP_LOOP" "$FRP_IMG" 2>/dev/null; then
        echo "$FRP_LOOP" >> "$BASE/run/guest.loops"
    else
        FRP_LOOP=""
    fi
fi

HELPER_HOST_VER=""
[ -f "$BASE/bin/.version" ] && IFS= read -r HELPER_HOST_VER < "$BASE/bin/.version" 2>/dev/null || true
HELPER_GUEST_VER=""
[ -f "$GDATA/oneos_bin/.version" ] && IFS= read -r HELPER_GUEST_VER < "$GDATA/oneos_bin/.version" 2>/dev/null || true
COPY_HELPERS=0
if [ -z "$HELPER_HOST_VER" ] || [ "$HELPER_HOST_VER" != "$HELPER_GUEST_VER" ]; then
    COPY_HELPERS=1
else
    for helper in busybox oneos-headless-composer3 oneos-zygote-launcher oneos-prop-sink oneos-apex-stub oneos-bpf-clone oneos-fastfs oneos-input-injector oneos-camera-provider oneos-camera-bridge oneos-net-proxy oneos-net-agent.dex oneos-qs-tiles.apk oneos-audio-hal oneos-audio-policy.xml; do
        [ -f "$GDATA/oneos_bin/$helper" ] || { COPY_HELPERS=1; break; }
    done
fi
if [ "$COPY_HELPERS" = "1" ]; then
    cp -f "$BB" "$GDATA/oneos_bin/busybox"
    chmod 0755 "$GDATA/oneos_bin/busybox"
    for helper in oneos-headless-composer3 oneos-zygote-launcher oneos-prop-sink oneos-apex-stub oneos-bpf-clone oneos-fastfs oneos-input-injector oneos-camera-provider oneos-camera-bridge oneos-net-proxy oneos-net-agent.dex oneos-qs-tiles.apk oneos-audio-hal oneos-audio-policy.xml; do
        if [ -f "$BASE/bin/$helper" ]; then
            cp -f "$BASE/bin/$helper" "$GDATA/oneos_bin/$helper"
            case "$helper" in
                *.dex|*.apk|*.xml) chmod 0644 "$GDATA/oneos_bin/$helper" ;;
                *) chmod 0755 "$GDATA/oneos_bin/$helper" ;;
            esac
        fi
    done
    if [ -n "$HELPER_HOST_VER" ]; then
        printf '%s\n' "$HELPER_HOST_VER" > "$GDATA/oneos_bin/.version" 2>/dev/null || true
        chmod 0644 "$GDATA/oneos_bin/.version" 2>/dev/null || true
    fi
    echo "GUEST_HELPERS_COPIED=1 ver=${HELPER_HOST_VER:-none}" >> "$LOG"
else
    echo "GUEST_HELPERS_COPIED=0 cached=1 ver=$HELPER_GUEST_VER" >> "$LOG"
fi
stage helpers_ready

GUEST_IMG_KEY=$("$BB" stat -c '%s:%Y' "$GDIR/system.img" 2>/dev/null || echo unknown)
echo "[$(date '+%F %T')] Isolated pivot_root boot: guest=$GUEST host_sdk=$HOST_SDK soc=$HOST_SOC disp=${ONEOS_WIDTH}x${ONEOS_HEIGHT}@${ONEOS_REFRESH_HZ}Hz" >> "$LOG"

# Prevent 100s first-boot sleep in DexOptHelper.requestCopyPreoptedFiles (RAM-only, never touches persist.*)
if [ "$(getprop sys.cppreopt 2>/dev/null || true)" != "finished" ]; then
    /data/adb/ksu/bin/resetprop -n sys.cppreopt finished 2>/dev/null || true
fi

# Prepare isolated kernel cgroup2 strictly for guest processes (0% host risk on teardown).
# CRITICAL: Match host /sys/fs/cgroup ownership (system:system 0775) on cgroup.procs / cgroup.threads /
# cgroup.freeze too! Linux cgroupv2 delegation requires write access to the common ancestor's
# cgroup.procs when system_server (uid=1000) moves webview_zygote isolated processes (uid=99000+)
# from /system/uid_1053 -> /apps/uid_99000; otherwise createProcessGroup fails with -EACCES (-13)
# and crashes system_server whenever any WebView / Browser app opens!
CGDIR="/sys/fs/cgroup/oneos_guest"
mkdir -p "$CGDIR/system" "$CGDIR/apps" 2>/dev/null || true
for _cgd in "$CGDIR" "$CGDIR/system" "$CGDIR/apps"; do
    chown 1000:1000 "$_cgd" 2>/dev/null || true
    chmod 0775 "$_cgd" 2>/dev/null || true
    for _cgf in cgroup.procs cgroup.threads cgroup.freeze cgroup.subtree_control; do
        [ -e "$_cgd/$_cgf" ] || continue
        chown 1000:1000 "$_cgd/$_cgf" 2>/dev/null || true
        chmod 0775 "$_cgd/$_cgf" 2>/dev/null || true
    done
done
echo "$CGDIR" > "$BASE/run/guest.cgroup"

# Detect guest SDK & release level (supports SDK 36 Android 16 and SDK 37+ Android 17/18)
GUEST_SDK=$(grep -m1 '^ro\.build\.version\.sdk=' "$ROOTFS/system/build.prop" 2>/dev/null | cut -d= -f2 | tr -d '\r' || echo 37)
GUEST_REL=$(grep -m1 '^ro\.build\.version\.release=' "$ROOTFS/system/build.prop" 2>/dev/null | cut -d= -f2 | tr -d '\r' || echo 17)
[ -n "$GUEST_SDK" ] || GUEST_SDK=37
[ -n "$GUEST_REL" ] || GUEST_REL=17
HOST_FP=$(getprop ro.build.fingerprint 2>/dev/null || echo unknown)
[ -n "$HOST_FP" ] || HOST_FP=unknown

set +e
"$BB" unshare -m /system/bin/sh -c "
    set -eu
    BB='$BB'
    GDIR='$GDIR'
    ROOTFS='$ROOTFS'
    GDATA='$GDATA'
    BDIR='$BDIR'
    IPC_DIR='$IPC_DIR'
    FRP_LOOP='$FRP_LOOP'
    CGDIR='$CGDIR'
    HOST_SDK='$HOST_SDK'
    HOST_SOC='$HOST_SOC'
    HOST_WIN_ANIM='$HOST_WIN_ANIM'
    HOST_TRANS_ANIM='$HOST_TRANS_ANIM'
    HOST_ANIM_DUR='$HOST_ANIM_DUR'
    GUEST_SDK='$GUEST_SDK'
    GUEST_REL='$GUEST_REL'
    ONEOS_WIDTH='$ONEOS_WIDTH'
    ONEOS_HEIGHT='$ONEOS_HEIGHT'
    ONEOS_DPI='$ONEOS_DPI'
    ONEOS_REFRESH_HZ='$ONEOS_REFRESH_HZ'
    NATIVE_MODE='$NATIVE_MODE'
    BASE='$BASE'
    GUEST_IMG_KEY='$GUEST_IMG_KEY'
    HOST_FP='$HOST_FP'
    ONEOS_EXPECT_PRESENTER='$ONEOS_EXPECT_PRESENTER'
    HELPER_HOST_VER='$HELPER_HOST_VER'

    stage_ns() { echo \"ONEOS_STAGE=\$1 epoch_ms=\$(date +%s%3N 2>/dev/null || echo 0)\"; }
    pin_guest_perf() {
        _gp=\"\$1\"
        [ -n \"\$_gp\" ] || return 0
        kill -0 \"\$_gp\" 2>/dev/null || return 0
        echo \"\$_gp\" > /dev/cpuset/top-app/tasks 2>/dev/null || echo \"\$_gp\" > /dev/cpuset/top-app/cgroup.procs 2>/dev/null || true
        echo \"\$_gp\" > /dev/cpuctl/top-app/tasks 2>/dev/null || echo \"\$_gp\" > /dev/cpuctl/top-app/cgroup.procs 2>/dev/null || true
    }

    export ONEOS_WIDTH ONEOS_HEIGHT ONEOS_DPI ONEOS_REFRESH_HZ
    export ONEOS_GUEST_SDK=\"\$GUEST_SDK\"
    export ONEOS_GUEST_REL=\"\$GUEST_REL\"
    export ONEOS_EXPECT_PRESENTER
    stage_ns inner_start

    # Move ONLY this isolated container shell and all future guest descendants into oneos_guest cgroup
    # and escape host app memcg/cpuset/cpuctl (e.g. /mimd/uid_10429 or restricted CPU masks).
    if [ -w \"\$CGDIR/cgroup.procs\" ]; then
        echo \$\$ > \"\$CGDIR/cgroup.procs\" 2>/dev/null || true
    fi
    [ -w /dev/memcg/cgroup.procs ] && echo \$\$ > /dev/memcg/cgroup.procs 2>/dev/null || true
    [ -w /dev/cpuset/top-app/cgroup.procs ] && echo \$\$ > /dev/cpuset/top-app/cgroup.procs 2>/dev/null || true
    [ -w /dev/cpuctl/top-app/cgroup.procs ] && echo \$\$ > /dev/cpuctl/top-app/cgroup.procs 2>/dev/null || true

    \"\$BB\" mount --make-rprivate /

    # Bind host read-only hardware/linker layers into guest rootfs (private namespace only)
    _BS_ARGS=\"\"
    for d in vendor vendor_dlkm odm linkerconfig; do
        if [ -d \"/\$d\" ] && [ -d \"\$ROOTFS/\$d\" ]; then
            _BS_ARGS=\"\$_BS_ARGS /\$d \$ROOTFS/\$d\"
        fi
    done
    if [ -n \"\$_BS_ARGS\" ]; then
        \"\$BASE/bin/oneos-fastfs\" bind-slave \$_BS_ARGS
    fi
    # Mask Xiaomi/MTK UI RRO APKs in /vendor/overlay (including FrameworkResOverlay_chagall*)
    # strictly inside guest mount-ns so host HyperOS 4 never pollutes guest UI!
    if [ -d \"\$ROOTFS/vendor/overlay\" ]; then
        \"\$BB\" mount -t tmpfs -o size=1M,mode=0755,ro tmpfs \"\$ROOTFS/vendor/overlay\" 2>/dev/null || true
    fi

    # Build a private guest /apex tmpfs (never mutates host /apex!):
    # bind all host /apex/* entries, then overlay unpacked guest APEXes (batch syscalls).
    \"\$BB\" mount -t tmpfs -o mode=0755 tmpfs \"\$ROOTFS/apex\"
    \"\$BASE/bin/oneos-fastfs\" bind-children /apex \"\$ROOTFS/apex\"
    \"\$BASE/bin/oneos-fastfs\" bind-children \"\$GDIR/apex\" \"\$ROOTFS/apex\" --skip com.android.tethering
    _ax=\"\$GDIR/apex/com.android.tethering\"
    if [ -d \"\$_ax\" ]; then
        if [ \"\$HOST_SDK\" -le 36 ] && [ \"\$GUEST_SDK\" -le 36 ] && [ -d \"\$ROOTFS/apex/com.android.tethering/priv-app\" ] && [ -d \"\$_ax/priv-app\" ]; then
            \"\$BB\" mount -t tmpfs -o mode=0755 tmpfs \"\$ROOTFS/apex/com.android.tethering/priv-app\"
            \"\$BASE/bin/oneos-fastfs\" bind-children /apex/com.android.tethering/priv-app \"\$ROOTFS/apex/com.android.tethering/priv-app\"
            for _tname in Tethering InProcessTethering; do
                for gteth in \"\$_ax/priv-app/\$_tname\"*; do
                    [ -d \"\$gteth\" ] || continue
                    _gt=\"\${gteth##*/}\"
                    mkdir -p \"\$ROOTFS/apex/com.android.tethering/priv-app/\$_gt\"
                    \"\$BASE/bin/oneos-fastfs\" bind-pairs \"\$gteth\" \"\$ROOTFS/apex/com.android.tethering/priv-app/\$_gt\"
                done
            done
            if [ -d \"\$_ax/etc\" ] && [ -d \"\$ROOTFS/apex/com.android.tethering/etc\" ]; then
                \"\$BASE/bin/oneos-fastfs\" bind-pairs \"\$_ax/etc\" \"\$ROOTFS/apex/com.android.tethering/etc\"
            fi
        else
            mkdir -p \"\$ROOTFS/apex/com.android.tethering\"
            \"\$BASE/bin/oneos-fastfs\" bind-pairs \"\$_ax\" \"\$ROOTFS/apex/com.android.tethering\"
            [ -f \"\$_ax/bin/for-system/clatd\" ] && chcon u:object_r:clatd_exec:s0 \"\$_ax/bin/for-system/clatd\" 2>/dev/null || true
            [ -f \"\$_ax/bin/netbpfload\" ] && chcon u:object_r:bpfloader_exec:s0 \"\$_ax/bin/netbpfload\" 2>/dev/null || true
        fi
    fi
    # Mask vendorless NfcNciApex.apk strictly inside guest mount-ns so com.android.nfc never crash-loops RescueParty
    if [ -d \"\$ROOTFS/apex/com.android.nfcservices/priv-app\" ]; then
        \"\$BB\" mount -t tmpfs -o size=1M,mode=0755,ro tmpfs \"\$ROOTFS/apex/com.android.nfcservices/priv-app\" 2>/dev/null || true
    fi

    # Bind /sys and /dev, shadow /sys/fs/bpf with a PRIVATE bpffs (cloned map schemas, never locks host maps!),
    # shadow /dev/binderfs with ISOLATED binderfs,
    # and shadow /dev/socket with an ISOLATED tmpfs (only logdw/logdr/dnsproxyd/fwmarkd bridged)
    \"\$BB\" mount --rbind /sys \"\$ROOTFS/sys\"
    if [ -d \"\$CGDIR\" ] && [ -d \"\$ROOTFS/sys/fs/cgroup\" ]; then
        \"\$BB\" mount --bind \"\$CGDIR\" \"\$ROOTFS/sys/fs/cgroup\" 2>/dev/null || true
    fi
    if \"\$BB\" mount -t bpf bpffs \"\$ROOTFS/sys/fs/bpf\" 2>/dev/null; then
        if [ -x \"\$GDATA/oneos_bin/oneos-bpf-clone\" ]; then
            chcon u:object_r:bpfloader_exec:s0 \"\$GDATA/oneos_bin/oneos-bpf-clone\" 2>/dev/null || true
            _BPF_EXTRA=\"\"
            if [ \"\$GUEST_SDK\" -ge 37 ] 2>/dev/null; then
                # Always pass --a17 for Android 17+ guests: Xiaomi 17T HyperOS 4 (GKI 6.6)
                # exposes 4-byte map_netd_ingress_discard_map on host while AOSP 17 guests expect 8 bytes.
                _BPF_EXTRA=\"--a17\"
            elif [ \"\$GUEST_SDK\" -lt 37 ] 2>/dev/null && [ \"\$HOST_SDK\" -ge 37 ] 2>/dev/null; then
                _BPF_EXTRA=\"--a16\"
            fi
            # CRITICAL (SELinux Enforcing): stream via anonymous pipe (NOT a file under /data/adb)
            # because u:r:bpfloader:s0 can read pipe FDs but is denied adb_data_file!
            \"\$GDATA/oneos_bin/oneos-bpf-clone\" --dump /sys/fs/bpf | (cd \"\$ROOTFS/sys/fs/bpf\" && /system/bin/runcon u:r:bpfloader:s0 \"\$GDATA/oneos_bin/oneos-bpf-clone\" --apply /sys/fs/bpf \$_BPF_EXTRA) || true
            if [ ! -d \"\$ROOTFS/sys/fs/bpf/netd_shared\" ]; then
                \"\$GDATA/oneos_bin/oneos-bpf-clone\" --dump /sys/fs/bpf | (cd \"\$ROOTFS/sys/fs/bpf\" && \"\$GDATA/oneos_bin/oneos-bpf-clone\" --apply /sys/fs/bpf \$_BPF_EXTRA) || true
            fi
            \"\$GDATA/oneos_bin/oneos-bpf-clone\" --fixattrs /sys/fs/bpf \"\$ROOTFS/sys/fs/bpf\" || true
        fi
    fi
    stage_ns bpf_done
    \"\$BB\" mount --rbind /dev \"\$ROOTFS/dev\"

    # Private tmpfs inside guest mount-ns for patched Bionic property areas:
    # SELinux policy ONLY permits associate of property_type (build_prop/default_prop/debug_prop)
    # on tmpfs (DENIED on /data labeledfs!), and keeping it in $GDIR/oneos_props (outside $GDATA)
    # ensures guest /data relabeling never touches it and unmount is automatic on exit.
    _PROPS_TMP=\"\$GDIR/oneos_props\"
    mkdir -p \"\$_PROPS_TMP\" 2>/dev/null || true
    \"\$BB\" mount -t tmpfs -o size=24M,mode=0755 tmpfs \"\$_PROPS_TMP\" 2>/dev/null || true
    rm -rf \"\$GDATA/oneos_props\" 2>/dev/null || true
    _PROPS_CACHE=\"\$GDIR/oneos_props_cache_v1\"
    mkdir -p \"\$_PROPS_CACHE\" 2>/dev/null || true
    _qti_present=0
    if [ -f \"\$BASE/bin/libqti_performance.so\" ] && [ -f \"\$ROOTFS/system/system_ext/lib64/libqti_performance.so\" ]; then
        _qti_present=1
    fi
    _PROP_KEY=\"\$HOST_FP|\$GUEST_IMG_KEY|sdk=\$GUEST_SDK|rel=\$GUEST_REL|hz=\$ONEOS_REFRESH_HZ|qti=\$_qti_present|v4\"
    _props_cached=0
    if [ -f \"\$_PROPS_CACHE/.key\" ] && [ -d \"\$ROOTFS/dev/__properties__\" ]; then
        _pkey=\"\"
        IFS= read -r _pkey < \"\$_PROPS_CACHE/.key\" 2>/dev/null || _pkey=\"\"
        if [ \"\$_pkey\" = \"\$_PROP_KEY\" ]; then
            if \"\$BASE/bin/oneos-fastfs\" prop-cache-apply \"\$_PROPS_CACHE\" \"\$_PROPS_TMP\" \"\$ROOTFS/dev/__properties__\"; then
                _props_cached=1
                echo \"PRIVATE_GUEST_PROPS=OK cached=1\"
            fi
        fi
    fi

    # Mask absent vendor Codec2 / DRM / MiSys single-HAL VINTF fragments strictly inside guest mount-ns
    # (never mask displayfeature_aidl or citsensorservice since oneos-apex-stub serves them directly!).
    if [ -d \"\$ROOTFS/vendor/etc/vintf/manifest\" ]; then
        _EMPTY_VINTF=\"\$_PROPS_TMP/empty_vintf.xml\"
        printf '<manifest version=\"1.0\" type=\"device\"/>\n' > \"\$_EMPTY_VINTF\"
        chmod 0644 \"\$_EMPTY_VINTF\"
        chcon u:object_r:vendor_configs_file:s0 \"\$_EMPTY_VINTF\" 2>/dev/null || true
        _C2_MASKED=0
        _vf_list=\$(\"\$BB\" grep -lE 'android\.hardware\.media\.c2|android\.hardware\.drm|vendor\.xiaomi\.hardware\.misys\.common' \"\$ROOTFS\"/vendor/etc/vintf/manifest/*.xml \"\$ROOTFS\"/odm/etc/vintf/manifest/*.xml 2>/dev/null || true)
        _c2_pairs=\"\"
        for _vf in \$_vf_list; do
            _hcnt=\$(\"\$BB\" grep -c '<hal ' \"\$_vf\" 2>/dev/null || echo 0)
            if [ \"\$_hcnt\" = \"1\" ]; then
                _c2_pairs=\"\$_c2_pairs \$_EMPTY_VINTF \$_vf\"
                _C2_MASKED=\$((\$_C2_MASKED + 1))
            fi
        done
        if [ -n \"\$_c2_pairs\" ]; then
            \"\$BASE/bin/oneos-fastfs\" bind-pairs \$_c2_pairs 2>/dev/null || true
        fi
        [ \"\$_C2_MASKED\" -gt 0 ] && echo \"GUEST_VENDOR_C2_VINTF_MASKED=\$_C2_MASKED\"
    fi
    # Strip absent radio & mmagent HAL declarations from /vendor/etc/vintf/manifest*.xml strictly
    # inside guest mount-ns so RILJ (com.android.phone) and mtk_hal_mmlpq never ANR/wait-storm!
    for _vm in \"\$ROOTFS/vendor/etc/vintf\"/manifest*.xml; do
        [ -f \"\$_vm\" ] || continue
        _vm_out=\"\$_PROPS_TMP/vintf_\${_vm##*/}\"
        \"\$BB\" awk '
            /<hal[[:space:]>]/ { in_hal=1; buf=\$0 \"\\n\"; next }
            in_hal {
                buf = buf \$0 \"\\n\"
                if (/<\\/hal>/) {
                    in_hal=0
                    if (buf !~ /<name>(android\\.hardware\\.radio\\.|vendor\\.mediatek\\.hardware\\.mmagent|vendor\\.mediatek\\.hardware\\.mtkradioex\\.)/) printf \"%s\", buf
                    buf=\"\"
                }
                next
            }
            { print }
        ' \"\$_vm\" > \"\$_vm_out\" 2>/dev/null || true
        if [ -s \"\$_vm_out\" ]; then
            chmod 0644 \"\$_vm_out\" 2>/dev/null || true
            chcon u:object_r:vendor_configs_file:s0 \"\$_vm_out\" 2>/dev/null || true
            \"\$BB\" mount --bind \"\$_vm_out\" \"\$_vm\" 2>/dev/null || true
        fi
    done

    # ColorOS keeps Google/Oplus permission allowlists and default-grant XMLs in
    # /my_product/etc; SystemConfig does not scan that partition root on this host.
    # Merge them into the scanned /system/etc dirs inside the guest mount-ns.
    for _md in permissions sysconfig default-permissions; do
        if [ -d \"\$ROOTFS/my_product/etc/\$_md\" ]; then
            for _part in system system/product; do
                if [ -d \"\$ROOTFS/\$_part/etc/\$_md\" ]; then
                    _mtmp=\"\$_PROPS_TMP/merged_\${_part}_\$_md\"
                    mkdir -p \"\$_mtmp\"
                    cp -a \"\$ROOTFS/\$_part/etc/\$_md/.\" \"\$_mtmp/\" 2>/dev/null || true
                    cp -a \"\$ROOTFS/my_product/etc/\$_md/.\" \"\$_mtmp/\" 2>/dev/null || true
                    if [ \"\$_part\" = system/product ] && [ -d \"\$ROOTFS/my_product/product_overlay/etc/\$_md\" ]; then
                        cp -a \"\$ROOTFS/my_product/product_overlay/etc/\$_md/.\" \"\$_mtmp/\" 2>/dev/null || true
                    fi
                    chmod -R a+rX \"\$_mtmp\" 2>/dev/null || true
                    chcon -R u:object_r:system_file:s0 \"\$_mtmp\" 2>/dev/null || true
                    \"\$BB\" mount --bind \"\$_mtmp\" \"\$ROOTFS/\$_part/etc/\$_md\" 2>/dev/null || true
                fi
            done
        fi
    done
    if [ -d \"\$ROOTFS/my_product/product_overlay/framework\" ] && [ -d \"\$ROOTFS/system/product/framework\" ]; then
        _mtmp=\"\$_PROPS_TMP/merged_system_product_framework\"
        mkdir -p \"\$_mtmp\"
        cp -a \"\$ROOTFS/system/product/framework/.\" \"\$_mtmp/\" 2>/dev/null || true
        cp -a \"\$ROOTFS/my_product/product_overlay/framework/.\" \"\$_mtmp/\" 2>/dev/null || true
        chmod -R a+rX \"\$_mtmp\" 2>/dev/null || true
        chcon -R u:object_r:system_file:s0 \"\$_mtmp\" 2>/dev/null || true
        \"\$BB\" mount --bind \"\$_mtmp\" \"\$ROOTFS/system/product/framework\" 2>/dev/null || true
    fi
    if [ -d \"\$ROOTFS/my_product\" ]; then
        echo \"MY_PRODUCT_ETC_MERGED=OK\"
    fi

    # Private guest /dev/__properties__ overlay (100% isolated inside guest mount-ns; host UNTOUCHED!):
    # Keep ro.build.type=user (zero StrictMode / TransactionExecutor eng-build slowdown!)
    # and instead disable RescueParty cleanly via private device_config_configuration_prop
    # + disable StrictMode via private system_prop.
    if [ \"\$_props_cached\" != \"1\" ] && [ -x \"\$BASE/bin/oneos-prop-patch\" ] && [ -d \"\$ROOTFS/dev/__properties__\" ]; then
        for _pf in u:object_r:build_prop:s0 u:object_r:default_prop:s0; do
            if [ -f \"/dev/__properties__/\$_pf\" ]; then
                cp -f \"/dev/__properties__/\$_pf\" \"\$_PROPS_TMP/\$_pf\"
                chmod 0644 \"\$_PROPS_TMP/\$_pf\"
                \"\$BASE/bin/oneos-prop-patch\" \"\$_PROPS_TMP/\$_pf\" \
                    \"ro.build.version.sdk=\$GUEST_SDK\" \
                    \"ro.build.version.sdk_full=\${GUEST_SDK}.0\" \
                    \"ro.build.version.release=\$GUEST_REL\" \
                    \"ro.build.version.release_or_codename=\$GUEST_REL\" \
                    \"ro.build.version.release_or_preview_display=\$GUEST_REL\" \
                    \"ro.system.build.version.sdk=\$GUEST_SDK\" \
                    \"ro.system.build.version.sdk_full=\${GUEST_SDK}.0\" \
                    \"ro.system.build.version.release=\$GUEST_REL\" \
                    \"ro.system.build.version.release_or_codename=\$GUEST_REL\" \
                    \"ro.product.build.version.sdk=\$GUEST_SDK\" \
                    \"ro.product.build.version.sdk_full=\${GUEST_SDK}.0\" \
                    \"ro.product.build.version.release=\$GUEST_REL\" \
                    \"ro.product.build.version.release_or_codename=\$GUEST_REL\" \
                    \"ro.system_ext.build.version.sdk=\$GUEST_SDK\" \
                    \"ro.system_ext.build.version.sdk_full=\${GUEST_SDK}.0\" || true
                chmod 0444 \"\$_PROPS_TMP/\$_pf\"
                if chcon \"\$_pf\" \"\$_PROPS_TMP/\$_pf\" 2>/dev/null; then
                    \"\$BB\" mount --bind \"\$_PROPS_TMP/\$_pf\" \"\$ROOTFS/dev/__properties__/\$_pf\" 2>/dev/null || true
                fi
            fi
        done
        if [ -f \"/dev/__properties__/u:object_r:device_config_configuration_prop:s0\" ]; then
            cp -f \"/dev/__properties__/u:object_r:device_config_configuration_prop:s0\" \"\$_PROPS_TMP/u:object_r:device_config_configuration_prop:s0\"
            chmod 0644 \"\$_PROPS_TMP/u:object_r:device_config_configuration_prop:s0\"
            \"\$BASE/bin/oneos-prop-patch\" \"\$_PROPS_TMP/u:object_r:device_config_configuration_prop:s0\" --add \
                \"persist.device_config.configuration.disable_rescue_party=true\" || true
            chmod 0444 \"\$_PROPS_TMP/u:object_r:device_config_configuration_prop:s0\"
            if chcon u:object_r:device_config_configuration_prop:s0 \"\$_PROPS_TMP/u:object_r:device_config_configuration_prop:s0\" 2>/dev/null; then
                \"\$BB\" mount --bind \"\$_PROPS_TMP/u:object_r:device_config_configuration_prop:s0\" \"\$ROOTFS/dev/__properties__/u:object_r:device_config_configuration_prop:s0\" 2>/dev/null || true
                echo \"PRIVATE_RESCUE_DISABLED=OK\"
            fi
        fi
        if [ -f \"/dev/__properties__/u:object_r:system_prop:s0\" ]; then
            cp -f \"/dev/__properties__/u:object_r:system_prop:s0\" \"\$_PROPS_TMP/u:object_r:system_prop:s0\"
            chmod 0644 \"\$_PROPS_TMP/u:object_r:system_prop:s0\"
            \"\$BASE/bin/oneos-prop-patch\" \"\$_PROPS_TMP/u:object_r:system_prop:s0\" --add \
                \"persist.sys.strictmode.disable=true\" \
                \"persist.sys.disable_rescue=true\" || true
            chmod 0444 \"\$_PROPS_TMP/u:object_r:system_prop:s0\"
            if chcon u:object_r:system_prop:s0 \"\$_PROPS_TMP/u:object_r:system_prop:s0\" 2>/dev/null; then
                \"\$BB\" mount --bind \"\$_PROPS_TMP/u:object_r:system_prop:s0\" \"\$ROOTFS/dev/__properties__/u:object_r:system_prop:s0\" 2>/dev/null || true
                echo \"PRIVATE_SYSTEM_PROPS=OK\"
            fi
        fi
        if [ -f \"/dev/__properties__/u:object_r:system_audio_config_prop:s0\" ]; then
            cp -f \"/dev/__properties__/u:object_r:system_audio_config_prop:s0\" \"\$_PROPS_TMP/u:object_r:system_audio_config_prop:s0\"
            chmod 0644 \"\$_PROPS_TMP/u:object_r:system_audio_config_prop:s0\"
            \"\$BASE/bin/oneos-prop-patch\" \"\$_PROPS_TMP/u:object_r:system_audio_config_prop:s0\" \
                \"ro.audio.ihaladaptervendorextension_enabled=false\" || true
            chmod 0444 \"\$_PROPS_TMP/u:object_r:system_audio_config_prop:s0\"
            if chcon u:object_r:system_audio_config_prop:s0 \"\$_PROPS_TMP/u:object_r:system_audio_config_prop:s0\" 2>/dev/null; then
                \"\$BB\" mount --bind \"\$_PROPS_TMP/u:object_r:system_audio_config_prop:s0\" \"\$ROOTFS/dev/__properties__/u:object_r:system_audio_config_prop:s0\" 2>/dev/null || true
                echo \"PRIVATE_AUDIO_EXT_DISABLED=OK\"
            fi
        fi
        if [ -f \"/dev/__properties__/u:object_r:exported_system_prop:s0\" ]; then
            cp -f \"/dev/__properties__/u:object_r:exported_system_prop:s0\" \"\$_PROPS_TMP/u:object_r:exported_system_prop:s0\"
            chmod 0644 \"\$_PROPS_TMP/u:object_r:exported_system_prop:s0\"
            \"\$BASE/bin/oneos-prop-patch\" \"\$_PROPS_TMP/u:object_r:exported_system_prop:s0\" \
                \"ro.miui.ui.version.code=0\" \
                \"ro.miui.audio.policy.engine.odm=false\" \
                \"ro.miui.support_submix_multichannel=false\" || true
            chmod 0444 \"\$_PROPS_TMP/u:object_r:exported_system_prop:s0\"
            if chcon u:object_r:exported_system_prop:s0 \"\$_PROPS_TMP/u:object_r:exported_system_prop:s0\" 2>/dev/null; then
                \"\$BB\" mount --bind \"\$_PROPS_TMP/u:object_r:exported_system_prop:s0\" \"\$ROOTFS/dev/__properties__/u:object_r:exported_system_prop:s0\" 2>/dev/null || true
                echo \"PRIVATE_MIUI_VERSION_ZEROED=OK\"
            fi
        fi
        if [ -f \"/dev/__properties__/u:object_r:vendor_default_prop:s0\" ]; then
            cp -f \"/dev/__properties__/u:object_r:vendor_default_prop:s0\" \"\$_PROPS_TMP/u:object_r:vendor_default_prop:s0\"
            chmod 0644 \"\$_PROPS_TMP/u:object_r:vendor_default_prop:s0\"
            \"\$BASE/bin/oneos-prop-patch\" \"\$_PROPS_TMP/u:object_r:vendor_default_prop:s0\" \
                \"init.svc.vendor.displayfeatureaidl-hal=stopped\" \
                \"init.svc.vendor.displayfeature-hal-1-0=stopped\" || true
            chmod 0444 \"\$_PROPS_TMP/u:object_r:vendor_default_prop:s0\"
            if chcon u:object_r:vendor_default_prop:s0 \"\$_PROPS_TMP/u:object_r:vendor_default_prop:s0\" 2>/dev/null; then
                \"\$BB\" mount --bind \"\$_PROPS_TMP/u:object_r:vendor_default_prop:s0\" \"\$ROOTFS/dev/__properties__/u:object_r:vendor_default_prop:s0\" 2>/dev/null || true
                echo \"PRIVATE_VENDOR_DISPLAYFEATURE_STOPPED=OK\"
            fi
        fi
        if [ -f \"/dev/__properties__/u:object_r:dalvik_config_prop:s0\" ]; then
            cp -f \"/dev/__properties__/u:object_r:dalvik_config_prop:s0\" \"\$_PROPS_TMP/u:object_r:dalvik_config_prop:s0\"
            chmod 0644 \"\$_PROPS_TMP/u:object_r:dalvik_config_prop:s0\"
            \"\$BASE/bin/oneos-prop-patch\" \"\$_PROPS_TMP/u:object_r:dalvik_config_prop:s0\" \
                \"dalvik.vm.usap_pool_enabled=true\" \
                \"dalvik.vm.usap_pool_size_max=3\" \
                \"dalvik.vm.usap_pool_size_min=1\" || true
            chmod 0444 \"\$_PROPS_TMP/u:object_r:dalvik_config_prop:s0\"
            if chcon u:object_r:dalvik_config_prop:s0 \"\$_PROPS_TMP/u:object_r:dalvik_config_prop:s0\" 2>/dev/null; then
                \"\$BB\" mount --bind \"\$_PROPS_TMP/u:object_r:dalvik_config_prop:s0\" \"\$ROOTFS/dev/__properties__/u:object_r:dalvik_config_prop:s0\" 2>/dev/null || true
                echo \"PRIVATE_DALVIK_USAP=OK\"
            fi
        fi
        if [ -f \"/dev/__properties__/u:object_r:dalvik_dynamic_config_prop:s0\" ]; then
            cp -f \"/dev/__properties__/u:object_r:dalvik_dynamic_config_prop:s0\" \"\$_PROPS_TMP/u:object_r:dalvik_dynamic_config_prop:s0\"
            chmod 0644 \"\$_PROPS_TMP/u:object_r:dalvik_dynamic_config_prop:s0\"
            \"\$BASE/bin/oneos-prop-patch\" \"\$_PROPS_TMP/u:object_r:dalvik_dynamic_config_prop:s0\" \
                \"dalvik.vm.boot-dex2oat-cpu-set=0,1,2,3,4,5,6\" \
                \"dalvik.vm.background-dex2oat-cpu-set=0,1,2,3,4,5\" || true
            chmod 0444 \"\$_PROPS_TMP/u:object_r:dalvik_dynamic_config_prop:s0\"
            if chcon u:object_r:dalvik_dynamic_config_prop:s0 \"\$_PROPS_TMP/u:object_r:dalvik_dynamic_config_prop:s0\" 2>/dev/null; then
                \"\$BB\" mount --bind \"\$_PROPS_TMP/u:object_r:dalvik_dynamic_config_prop:s0\" \"\$ROOTFS/dev/__properties__/u:object_r:dalvik_dynamic_config_prop:s0\" 2>/dev/null || true
            fi
        fi
        echo \"PRIVATE_GUEST_PROPS=OK host_sdk=\$HOST_SDK guest_sdk=\$GUEST_SDK rel=\$GUEST_REL\"
    fi
    stage_ns props_done

    # Guest-private audio policy: ONLY in Guest/Zero-Stop Mode (oneos-audio-hal).
    # Native Mode runs the real MediaTek audio HAL and must use the real vendor policy!
    if [ \"\$NATIVE_MODE\" != \"1\" ] && [ -f \"\$GDATA/oneos_bin/oneos-audio-policy.xml\" ] && [ -f \"\$ROOTFS/vendor/etc/audio_policy_configuration.xml\" ]; then
        cp -f \"\$GDATA/oneos_bin/oneos-audio-policy.xml\" \"\$_PROPS_TMP/oneos_audio_policy_configuration.xml\"
        chmod 0644 \"\$_PROPS_TMP/oneos_audio_policy_configuration.xml\"
        chcon u:object_r:vendor_configs_file:s0 \"\$_PROPS_TMP/oneos_audio_policy_configuration.xml\" 2>/dev/null || true
        if \"\$BB\" mount --bind \"\$_PROPS_TMP/oneos_audio_policy_configuration.xml\" \"\$ROOTFS/vendor/etc/audio_policy_configuration.xml\" 2>/dev/null; then
            echo \"GUEST_AUDIO_POLICY_OVERRIDE=OK\"
        fi
    elif [ \"\$NATIVE_MODE\" = \"1\" ]; then
        _mihc_patched=0
        for _apf in bluetooth_offload_audio_policy_configuration.xml audio_policy_configuration_a2dp_offload_enable_cg_enable.xml; do
            if [ -f \"\$ROOTFS/vendor/etc/\$_apf\" ] && grep -q 'AUDIO_FORMAT_MIHC' \"\$ROOTFS/vendor/etc/\$_apf\" 2>/dev/null; then
                \"\$BB\" sed 's/[[:space:]]*AUDIO_FORMAT_MIHC//g' \"\$ROOTFS/vendor/etc/\$_apf\" > \"\$_PROPS_TMP/\$_apf\" 2>/dev/null || true
                if [ -s \"\$_PROPS_TMP/\$_apf\" ]; then
                    chmod 0644 \"\$_PROPS_TMP/\$_apf\"
                    chcon u:object_r:vendor_configs_file:s0 \"\$_PROPS_TMP/\$_apf\" 2>/dev/null || true
                    if \"\$BB\" mount --bind \"\$_PROPS_TMP/\$_apf\" \"\$ROOTFS/vendor/etc/\$_apf\" 2>/dev/null; then
                        _mihc_patched=\$((_mihc_patched + 1))
                    fi
                fi
            fi
        done
        [ \"\$_mihc_patched\" -gt 0 ] && echo \"NATIVE_AUDIO_POLICY_MIHC_STRIPPED=\$_mihc_patched\"
        if [ -f \"\$ROOTFS/odm/etc/audio_policy_engine_stream_volumes_mi.xml\" ]; then
            \"\$BB\" awk '
                /<name>AUDIO_STREAM_MUSIC<\\/name>/ { in_music = 1 }
                /<\\/volumeGroup>/ { in_music = 0 }
                skip_vol {
                    if (/<\\/volume>/) skip_vol = 0
                    next
                }
                /<volume[[:space:]]+deviceCategory=\"/ {
                    if (\$0 !~ /deviceCategory=\"DEVICE_CATEGORY_(SPEAKER|HEADSET|EARPIECE|EXT_MEDIA|HEARING_AID)\"/) {
                        if (\$0 !~ /\\/>[[:space:]]*\$/) skip_vol = 1
                        next
                    }
                }
                in_music && /<point>[0-9]+,[-0-9]+<\\/point>/ {
                    line = \$0
                    if (match(line, /<point>[0-9]+,[-0-9]+<\\/point>/)) {
                        tok = substr(line, RSTART + 7, RLENGTH - 15)
                        split(tok, parts, \",\")
                        idx = parts[1] + 0
                        db = parts[2]
                        new_idx = int((idx * 100) / 150)
                        if (idx > 0 && new_idx < 1) new_idx = 1
                        if (new_idx > 100) new_idx = 100
                        rep = \"<point>\" new_idx \",\" db \"</point>\"
                        print substr(line, 1, RSTART - 1) rep substr(line, RSTART + RLENGTH)
                        next
                    }
                }
                { print }
            ' \"\$ROOTFS/odm/etc/audio_policy_engine_stream_volumes_mi.xml\" > \"\$_PROPS_TMP/audio_policy_engine_stream_volumes_mi.xml\" 2>/dev/null || true
            if [ -s \"\$_PROPS_TMP/audio_policy_engine_stream_volumes_mi.xml\" ]; then
                chmod 0644 \"\$_PROPS_TMP/audio_policy_engine_stream_volumes_mi.xml\"
                chcon u:object_r:vendor_configs_file:s0 \"\$_PROPS_TMP/audio_policy_engine_stream_volumes_mi.xml\" 2>/dev/null || true
                if \"\$BB\" mount --bind \"\$_PROPS_TMP/audio_policy_engine_stream_volumes_mi.xml\" \"\$ROOTFS/odm/etc/audio_policy_engine_stream_volumes_mi.xml\" 2>/dev/null; then
                    echo \"NATIVE_AUDIO_VOLUMES_SANITIZED=OK\"
                fi
            fi
        fi
    fi

    # ColorOS camera reads device-specific configs from /odm/etc/camera/config; the host
    # Xiaomi /odm lacks them. Mount the bundled Oplus camera configs ONLY for Oplus/ColorOS guests.
    if [ -d \"\$ROOTFS/my_product\" ] && [ -f \"\$BASE/bin/oplus_camera_feature_config\" ] && [ -f \"\$BASE/bin/camera_unit_config\" ]; then
        mkdir -p \"\$_PROPS_TMP/camera_cfg\"
        for _cf in oplus_camera_feature_config camera_unit_config camera_unit_feature_config.protobuf camera_third_party_feature_config.protobuf oplus_camera_config oplus_camera_aps_config quick_visibility_white_list; do
            [ -f \"\$BASE/bin/\$_cf\" ] && cp -f \"\$BASE/bin/\$_cf\" \"\$_PROPS_TMP/camera_cfg/\$_cf\" 2>/dev/null || true
        done
        chmod 0644 \"\$_PROPS_TMP/camera_cfg/\"* 2>/dev/null || true
        chcon -R u:object_r:vendor_configs_file:s0 \"\$_PROPS_TMP/camera_cfg\" 2>/dev/null || true
        if \"\$BB\" mount -t tmpfs -o size=4M,mode=0755 tmpfs \"\$ROOTFS/odm/etc/camera\" 2>/dev/null; then
            mkdir -p \"\$ROOTFS/odm/etc/camera/config\"
            cp -a \"\$_PROPS_TMP/camera_cfg/.\" \"\$ROOTFS/odm/etc/camera/config/\" 2>/dev/null || true
            chmod 0644 \"\$ROOTFS/odm/etc/camera/config/\"* 2>/dev/null || true
            chcon -R u:object_r:vendor_configs_file:s0 \"\$ROOTFS/odm/etc/camera\" 2>/dev/null || true
            echo \"CAMERA_ODM_CONFIG=OK\"
        fi
    fi

    # Private guest 120Hz SurfaceFlinger work-duration override (0% host touch!):
    # Match HyperOS 4 MT6899 120Hz durations (12.3ms SF / 11.6ms app), threaded SkiaGL RenderEngine,
    # and ADPF CPU hint so full-screen Kawase blur swipe-out gestures stay butter-smooth at 120Hz!
    if [ \"\$_props_cached\" != \"1\" ] && [ \"\$ONEOS_REFRESH_HZ\" -ge 90 ] 2>/dev/null && [ -x \"\$BASE/bin/oneos-prop-patch\" ] && [ -f \"/dev/__properties__/u:object_r:debug_prop:s0\" ]; then
        cp -f \"/dev/__properties__/u:object_r:debug_prop:s0\" \"\$_PROPS_TMP/u:object_r:debug_prop:s0\"
        chmod 0644 \"\$_PROPS_TMP/u:object_r:debug_prop:s0\"
        \"\$BASE/bin/oneos-prop-patch\" \"\$_PROPS_TMP/u:object_r:debug_prop:s0\" --add \
            \"debug.sf.early.sf.duration=12300000\" \
            \"debug.sf.earlyGl.sf.duration=12300000\" \
            \"debug.sf.late.sf.duration=12300000\" \
            \"debug.sf.early.app.duration=11600000\" \
            \"debug.sf.earlyGl.app.duration=11600000\" \
            \"debug.sf.late.app.duration=11600000\" \
            \"debug.sf.high_fps.early.sf.duration=12300000\" \
            \"debug.sf.high_fps.earlyGl.sf.duration=12300000\" \
            \"debug.sf.high_fps.late.sf.duration=12300000\" \
            \"debug.sf.high_fps.early.app.duration=11600000\" \
            \"debug.sf.high_fps.earlyGl.app.duration=11600000\" \
            \"debug.sf.high_fps.late.app.duration=11600000\" \
            \"debug.renderengine.backend=skiaglthreaded\" \
            \"debug.sf.enable_adpf_cpu_hint=1\" \
            \"debug.sf.set_idle_timer_ms=0\" \
            \"debug.sf.default_idle_timer_ms=0\" || true
        chmod 0444 \"\$_PROPS_TMP/u:object_r:debug_prop:s0\"
        if chcon u:object_r:debug_prop:s0 \"\$_PROPS_TMP/u:object_r:debug_prop:s0\" 2>/dev/null; then
            \"\$BB\" mount --bind \"\$_PROPS_TMP/u:object_r:debug_prop:s0\" \"\$ROOTFS/dev/__properties__/u:object_r:debug_prop:s0\" 2>/dev/null || true
            echo \"PRIVATE_SF_120HZ_DURATIONS=OK\"
        fi
    fi

    # Move SFMainPolicy & SFRenderEnginePolicy from system-background (1.2GHz LITTLE cores 0-3)
    # to top-app (all cores 0-7 incl. 3.4GHz prime/big cores) strictly inside guest mount-ns!
    if [ -f \"\$ROOTFS/system/etc/task_profiles.json\" ]; then
        \"\$BB\" awk '
            /\"Name\"[[:space:]]*:[[:space:]]*\"(SFMainPolicy|SFRenderEnginePolicy)\"/ { in_sf = 1 }
            in_sf && /\"Path\"[[:space:]]*:[[:space:]]*\"system-background\"/ {
                sub(/system-background/, \"top-app\")
                in_sf = 0
            }
            { print }
        ' \"\$ROOTFS/system/etc/task_profiles.json\" > \"\$_PROPS_TMP/task_profiles.json\" 2>/dev/null || true
        if [ -s \"\$_PROPS_TMP/task_profiles.json\" ]; then
            chmod 0644 \"\$_PROPS_TMP/task_profiles.json\"
            chcon u:object_r:system_file:s0 \"\$_PROPS_TMP/task_profiles.json\" 2>/dev/null || true
            \"\$BB\" mount --bind \"\$_PROPS_TMP/task_profiles.json\" \"\$ROOTFS/system/etc/task_profiles.json\" 2>/dev/null || true
            echo \"PRIVATE_SF_TASK_PROFILES=OK\"
        fi
    fi

    # ColorOS/Oplus calls com.qualcomm.qti.Performance native methods (from QPerformance.jar)
    # even on this MediaTek host; without a registered JNI lib that crashes system_server (FATAL
    # EXCEPTION in system process) and com.oplus.exsystemservice/WLC. Zygote only preloads
    # libqti_performance when ro.boot.hardware starts with qcom, so override that in a private
    # bootloader_prop copy and swap in our harmless JNI stub ONLY for guests that ship libqti_performance.so!
    if [ -f \"\$BASE/bin/libqti_performance.so\" ] && [ -f \"\$ROOTFS/system/system_ext/lib64/libqti_performance.so\" ]; then
        if [ \"\$_props_cached\" != \"1\" ] && [ -x \"\$BASE/bin/oneos-prop-patch\" ] && [ -f \"/dev/__properties__/u:object_r:bootloader_prop:s0\" ]; then
            cp -f \"/dev/__properties__/u:object_r:bootloader_prop:s0\" \"\$_PROPS_TMP/u:object_r:bootloader_prop:s0\"
            chmod 0644 \"\$_PROPS_TMP/u:object_r:bootloader_prop:s0\"
            \"\$BASE/bin/oneos-prop-patch\" \"\$_PROPS_TMP/u:object_r:bootloader_prop:s0\" \"ro.boot.hardware=qcom\" || true
            chmod 0444 \"\$_PROPS_TMP/u:object_r:bootloader_prop:s0\"
            if chcon u:object_r:bootloader_prop:s0 \"\$_PROPS_TMP/u:object_r:bootloader_prop:s0\" 2>/dev/null; then
                \"\$BB\" mount --bind \"\$_PROPS_TMP/u:object_r:bootloader_prop:s0\" \"\$ROOTFS/dev/__properties__/u:object_r:bootloader_prop:s0\" 2>/dev/null || true
                echo \"PRIVATE_BOOT_HARDWARE_QCOM=OK\"
            fi
        fi
        cp -f \"\$BASE/bin/libqti_performance.so\" \"\$_PROPS_TMP/libqti_performance.so\"
        chmod 0644 \"\$_PROPS_TMP/libqti_performance.so\"
        if chcon u:object_r:system_lib_file:s0 \"\$_PROPS_TMP/libqti_performance.so\" 2>/dev/null; then
            \"\$BB\" mount --bind \"\$_PROPS_TMP/libqti_performance.so\" \"\$ROOTFS/system/system_ext/lib64/libqti_performance.so\" 2>/dev/null || true
            echo \"PRIVATE_QTI_PERF_STUB=OK\"
        fi
    fi

    if [ \"\$_props_cached\" != \"1\" ]; then
        if \"\$BASE/bin/oneos-fastfs\" prop-cache-save \"\$_PROPS_CACHE\" \"\$_PROPS_TMP\"; then
            printf '%s\n' \"\$_PROP_KEY\" > \"\$_PROPS_CACHE/.key.tmp.\$\$\" 2>/dev/null && mv -f \"\$_PROPS_CACHE/.key.tmp.\$\$\" \"\$_PROPS_CACHE/.key\" 2>/dev/null || true
        fi
        echo \"PROPS_CACHE_SAVED=1\"
    fi

    # Zero-brick block isolation: hide all host /dev/block/* and expose ONLY the isolated loop-backed fake FRP file
    if [ -d \"\$ROOTFS/dev/block\" ]; then
        \"\$BB\" mount -t tmpfs -o size=2M,mode=0755 tmpfs \"\$ROOTFS/dev/block\" 2>/dev/null || true
        if [ -n \"\$FRP_LOOP\" ] && [ -b \"\$FRP_LOOP\" ]; then
            mkdir -p \"\$ROOTFS/dev/block/by-name\"
            : > \"\$ROOTFS/dev/block/by-name/frp\"
            \"\$BB\" mount --bind \"\$FRP_LOOP\" \"\$ROOTFS/dev/block/by-name/frp\" 2>/dev/null || true
            chown 1000:1000 \"\$ROOTFS/dev/block/by-name/frp\" 2>/dev/null || true
            chmod 0660 \"\$ROOTFS/dev/block/by-name/frp\" 2>/dev/null || true
            chcon u:object_r:frp_block_device:s0 \"\$ROOTFS/dev/block/by-name/frp\" 2>/dev/null || true
        fi
    fi
    \"\$BB\" mount --bind \"\$BDIR\" \"\$ROOTFS/dev/binderfs\"
    \"\$BB\" mount -t tmpfs -o mode=0755 tmpfs \"\$ROOTFS/dev/socket\"
    _sb_args=\"\"
    for lsock in logdw logdr; do
        if [ -S \"/dev/socket/\$lsock\" ]; then
            : > \"\$ROOTFS/dev/socket/\$lsock\"
            _sb_args=\"\$_sb_args /dev/socket/\$lsock \$ROOTFS/dev/socket/\$lsock\"
        fi
    done
    if [ -x \"\$GDATA/oneos_bin/oneos-net-proxy\" ]; then
        for nsock in dnsproxyd fwmarkd; do
            if [ -S \"/dev/socket/\$nsock\" ]; then
                : > \"\$ROOTFS/dev/socket/.host_\$nsock\"
                _sb_args=\"\$_sb_args /dev/socket/\$nsock \$ROOTFS/dev/socket/.host_\$nsock\"
            fi
        done
        if [ -d /sys/fs/bpf/netd_shared ]; then
            mkdir -p \"\$ROOTFS/dev/socket/.host_bpf\"
            chmod 0700 \"\$ROOTFS/dev/socket/.host_bpf\"
            _sb_args=\"\$_sb_args /sys/fs/bpf/netd_shared \$ROOTFS/dev/socket/.host_bpf\"
        fi
    else
        for nsock in dnsproxyd fwmarkd; do
            if [ -S \"/dev/socket/\$nsock\" ]; then
                : > \"\$ROOTFS/dev/socket/\$nsock\"
                _sb_args=\"\$_sb_args /dev/socket/\$nsock \$ROOTFS/dev/socket/\$nsock\"
            fi
        done
    fi
    if [ -n \"\$_sb_args\" ]; then
        \"\$BASE/bin/oneos-fastfs\" bind-pairs --best-effort \$_sb_args 2>/dev/null || true
    fi

    # Bind isolated guest /data (never host /data!)
    \"\$BB\" mount --bind \"\$GDATA\" \"\$ROOTFS/data\"
    if [ -n \"\$IPC_DIR\" ] && [ -d \"\$IPC_DIR\" ]; then
        mkdir -p \"\$ROOTFS/data/oneos_ipc\"
        \"\$BB\" mount --bind \"\$IPC_DIR\" \"\$ROOTFS/data/oneos_ipc\"
    fi

    # Scrub system-server-only initializer classes from preloaded-classes (cached per guest image key)
    if [ -f \"\$ROOTFS/system/etc/preloaded-classes\" ]; then
        _pre_key=\"\"
        if [ -f \"\$GDIR/.preloaded_v1\" ]; then
            IFS= read -r _pre_key < \"\$GDIR/.preloaded_v1\" 2>/dev/null || _pre_key=\"\"
        fi
        if [ \"\$_pre_key\" != \"\$GUEST_IMG_KEY\" ] || [ ! -s \"\$GDATA/preloaded-classes.clean\" ]; then
            \"\$BB\" grep -vE \
                '^android\.app\.SystemServiceRegistry|^android\.telecom\.TelecomFrameworkInitializer|^android\.telephony\.TelephonyFrameworkInitializer|^android\.telephony\.TelephonyServicesInitializer|^android\.npumanager\.NpuManagerFrameworkInitializer|^android\.content\.pm\.webapp\.WebAppFrameworkInitializer|^android\.nfc\.NfcFrameworkInitializer' \
                \"\$ROOTFS/system/etc/preloaded-classes\" > \"\$GDATA/preloaded-classes.clean\" 2>/dev/null || true
            printf '%s\n' \"\$GUEST_IMG_KEY\" > \"\$GDIR/.preloaded_v1\" 2>/dev/null || true
        fi
        chmod 0644 \"\$GDATA/preloaded-classes.clean\" 2>/dev/null || true
        \"\$BB\" mount --bind \"\$GDATA/preloaded-classes.clean\" \"\$ROOTFS/system/etc/preloaded-classes\"
    fi

    # Universal guest SELinux service_contexts + seapp_contexts sanitizers (cached per ROM+host build)
    _SE_KEY=\"\$HOST_FP|\$GUEST_IMG_KEY|v3\"
    _se_cached=0
    if [ -f \"\$GDIR/oneos_se/.cache_v3\" ]; then
        _se_key=\"\"
        IFS= read -r _se_key < \"\$GDIR/oneos_se/.cache_v3\" 2>/dev/null || _se_key=\"\"
        if [ \"\$_se_key\" = \"\$_SE_KEY\" ]; then
            _se_cached=1
            _sb_args=\"\"
            for _rel in system/etc/selinux/plat_service_contexts system/system_ext/etc/selinux/system_ext_service_contexts system/product/etc/selinux/product_service_contexts system/etc/selinux/plat_seapp_contexts system/system_ext/etc/selinux/system_ext_seapp_contexts system/product/etc/selinux/product_seapp_contexts; do
                _gfile=\"\$ROOTFS/\$_rel\"
                [ -f \"\$_gfile\" ] || continue
                _out=\"\$GDIR/oneos_se/\${_rel##*/}\"
                if [ ! -f \"\$_out\" ]; then _se_cached=0; break; fi
                _sb_args=\"\$_sb_args \$_out \$_gfile\"
            done
            if [ \"\$_se_cached\" = \"1\" ] && [ -n \"\$_sb_args\" ]; then
                \"\$BASE/bin/oneos-fastfs\" bind-pairs --best-effort \$_sb_args
                echo \"GUEST_SE_CONTEXTS_CACHED=1\"
            fi
        fi
    fi
    if [ \"\$_se_cached\" != \"1\" ]; then
    # Universal guest SELinux service_contexts sanitizer (100% isolated inside guest mount-ns; host UNTOUCHED!)
    mkdir -p \"\$GDIR/oneos_se\"
    _HOST_CTX_FILE=\"\$GDIR/oneos_se/host_valid_ctx.txt\"
    cat /system/etc/selinux/plat_service_contexts \
        /system_ext/etc/selinux/system_ext_service_contexts \
        /product/etc/selinux/product_service_contexts \
        /vendor/etc/selinux/vendor_service_contexts 2>/dev/null | \
        \"\$BB\" awk 'NF >= 2 && \$1 !~ /^#/ { print \$2 }' | \"\$BB\" sort -u > \"\$_HOST_CTX_FILE\"
    _REMAP_CNT=0
    for _rel in system/etc/selinux/plat_service_contexts system/system_ext/etc/selinux/system_ext_service_contexts system/product/etc/selinux/product_service_contexts; do
        _gfile=\"\$ROOTFS/\$_rel\"
        [ -f \"\$_gfile\" ] || continue
        _out=\"\$GDIR/oneos_se/\${_rel##*/}\"
        \"\$BB\" awk -v goodix=\"app_compatibility anti_root_dialog oplus_mdlog olc olc_ocenter ocenter opluslinkkit ISubsysRadio stamp_service alipay mediaturbo color_screenshot oplusnetworkstack oplusnetworkengineer oplusnaspower oplusdatalimit networking_control secrecy factory engineer operator oplus_app_cache_service fan_scene_control\" '
            BEGIN {
                n = split(goodix, g, \" \")
                for (i = 1; i <= n; i++) good[g[i]] = 1
            }
            NR == FNR { valid[\$1] = 1; next }
            /^#/ || NF < 2 { print; next }
            {
                if (\$2 in valid) {
                    print
                } else if (\$1 in good) {
                    print \$1 \" u:object_r:goodix_fingerprint_service:s0\"
                } else {
                    print \$1 \" u:object_r:activity_service:s0\"
                }
            }
        ' \"\$_HOST_CTX_FILE\" \"\$_gfile\" > \"\$_out\"
        chmod 0644 \"\$_out\" 2>/dev/null || true
        chcon u:object_r:service_contexts_file:s0 \"\$_out\" 2>/dev/null || true
        \"\$BB\" mount --bind \"\$_out\" \"\$_gfile\" 2>/dev/null || true
        _REMAP_CNT=\$((_REMAP_CNT + 1))
    done
    echo \"GUEST_SE_SERVICE_CONTEXTS_SANITIZED files=\$_REMAP_CNT\"

    # Universal guest SELinux seapp_contexts sanitizer (100% isolated inside guest mount-ns; host UNTOUCHED!)
    _HOST_SEAPP_FILE=\"\$GDIR/oneos_se/host_valid_seapp.txt\"
    cat /system/etc/selinux/plat_seapp_contexts \
        /system_ext/etc/selinux/system_ext_seapp_contexts \
        /product/etc/selinux/product_seapp_contexts \
        /vendor/etc/selinux/vendor_seapp_contexts 2>/dev/null | \
        \"\$BB\" awk '{ for (i=1; i<=NF; i++) if (\$i ~ /^(domain|type)=/) print \$i }' | \"\$BB\" sort -u > \"\$_HOST_SEAPP_FILE\"
    _SEAPP_CNT=0
    for _rel in system/etc/selinux/plat_seapp_contexts system/system_ext/etc/selinux/system_ext_seapp_contexts system/product/etc/selinux/product_seapp_contexts; do
        _gfile=\"\$ROOTFS/\$_rel\"
        [ -f \"\$_gfile\" ] || continue
        _out=\"\$GDIR/oneos_se/\${_rel##*/}\"
        \"\$BB\" awk '
            NR == FNR { valid[\$1] = 1; next }
            /^#/ || NF == 0 { print; next }
            {
                is_priv = 0; is_sys = 0; is_radio = 0
                for (i=1; i<=NF; i++) {
                    if (\$i ~ /^isPrivApp=true/) is_priv = 1
                    if (\$i == \"user=system\" || \$i == \"type=system_app_data_file\") is_sys = 1
                    if (\$i == \"user=radio\" || \$i == \"type=radio_data_file\") is_radio = 1
                }
                out = \"\"
                for (i=1; i<=NF; i++) {
                    tok = \$i
                    if (tok ~ /^domain=/ && !(tok in valid)) {
                        tok = is_sys ? \"domain=system_app\" : (is_radio ? \"domain=radio\" : (is_priv ? \"domain=priv_app\" : \"domain=untrusted_app\"))
                    } else if (tok ~ /^type=/ && !(tok in valid)) {
                        tok = is_sys ? \"type=system_app_data_file\" : (is_radio ? \"type=radio_data_file\" : \"type=app_data_file\")
                    }
                    out = (i == 1) ? tok : (out \" \" tok)
                }
                print out
            }
        ' \"\$_HOST_SEAPP_FILE\" \"\$_gfile\" > \"\$_out\"
        chmod 0644 \"\$_out\" 2>/dev/null || true
        chcon u:object_r:seapp_contexts_file:s0 \"\$_out\" 2>/dev/null || true
        \"\$BB\" mount --bind \"\$_out\" \"\$_gfile\" 2>/dev/null || true
        _SEAPP_CNT=\$((_SEAPP_CNT + 1))
    done
    echo \"GUEST_SE_SEAPP_CONTEXTS_SANITIZED files=\$_SEAPP_CNT\"
        printf '%s\n' \"\$_SE_KEY\" > \"\$GDIR/oneos_se/.cache_v3\" 2>/dev/null || true
    fi
    stage_ns selinux_done

    # Pivot into guest rootfs and detach host root completely
    cd \"\$ROOTFS\"
    \"\$BB\" pivot_root . postinstall
    GBB=/data/oneos_bin/busybox
    \"\$GBB\" mount -t proc proc /proc
    \"\$GBB\" mount --bind /dev/null /proc/sysrq-trigger
    \"\$GBB\" umount -l /postinstall
    \"\$GBB\" mount -t tmpfs tmpfs /tmp 2>/dev/null || true

    # Prepare isolated guest /mnt, /data_mirror, /data/data, dalvik-cache, and /storage
    \"\$GBB\" mount -t tmpfs -o mode=0755 tmpfs /mnt 2>/dev/null || true
    mkdir -p /mnt/expand /mnt/asec /mnt/obb /mnt/runtime/default /mnt/runtime/read /mnt/runtime/write /mnt/runtime/full /mnt/user/0/emulated /mnt/installer/0/emulated /mnt/androidwritable/0/emulated /mnt/pass_through/0/emulated
    chmod 0755 /mnt/expand 2>/dev/null || true
    \"\$GBB\" mount --make-shared /mnt 2>/dev/null || true
    # BiometricScheduler retries FingerprintUpdateActiveUserClient in a tight loop if this dir is missing.
    mkdir -p /data/vendor_de/0/fpdata /data/vendor_ce/0/fpdata
    chown 1000:1000 /data/vendor_de /data/vendor_de/0 /data/vendor_de/0/fpdata /data/vendor_ce /data/vendor_ce/0 /data/vendor_ce/0/fpdata 2>/dev/null || true
    chmod 0771 /data/vendor_de /data/vendor_de/0 /data/vendor_de/0/fpdata /data/vendor_ce /data/vendor_ce/0 /data/vendor_ce/0/fpdata 2>/dev/null || true
    mkdir -p /data/data /data/user/0 /data/user_de/0 /data/dalvik-cache/arm64 /data/resource-cache /data/anr /data/system /data/system_ce/0 /data/system_de/0 /data/misc/installd /data/misc/adb /data/misc/keychain /data/misc/keystore /data/misc/wifi /data/misc/bluedroid /data/misc/bluetooth /data/misc/bluetooth/logs /data/misc/bluetooth/logcat /data/misc/bthci /data/vendor/bluedroid /data/misc/gatekeeper /data/misc/surfaceflinger /data/misc/user/0 /data/misc/profiles/cur/0 /data/misc/profiles/ref /data/misc/prereboot /data/misc_ce/0 /data/misc_de/0 /data/vendor_ce/0 /data/vendor_de/0 /data/app /data/app-private /data/app-ephemeral /data/app-asec /data/app-lib /data/app-staging /data/incremental /data/rollback /data/rollback-observer /data/media/0 /data/fonts/files /data/misc/apexdata/com.android.art/dalvik-cache /data/misc/apexdata/com.android.tethering/netstats /data/misc/apexdata/com.android.permission /data/misc/apexdata/com.android.wifi /data/misc/apexdata/com.android.bt /data/misc/apexdata/com.android.scheduling /data/misc/apexdata/com.android.statsd /data/misc_de/0/apexdata/com.android.permission /data/misc_ce/0/apexdata/com.android.permission
    chown 1000:2000 /data/misc/adb 2>/dev/null || true
    chmod 2750 /data/misc/adb 2>/dev/null || true
    chcon u:object_r:adb_keys_file:s0 /data/misc/adb 2>/dev/null || true
    chown 1000:1000 /data/misc/keychain /data/misc/gatekeeper /data/misc/surfaceflinger /data/anr 2>/dev/null || true
    chmod 0700 /data/misc/surfaceflinger 2>/dev/null || true
    chmod 0775 /data/anr 2>/dev/null || true
    chcon u:object_r:keychain_data_file:s0 /data/misc/keychain 2>/dev/null || true
    chcon u:object_r:gatekeeper_data_file:s0 /data/misc/gatekeeper 2>/dev/null || true
    chcon u:object_r:keystore_data_file:s0 /data/misc/keystore 2>/dev/null || true
    chcon u:object_r:wifi_data_file:s0 /data/misc/wifi 2>/dev/null || true
    chown -R 1002:1002 /data/misc/bluedroid /data/misc/bluetooth /data/vendor/bluedroid 2>/dev/null || true
    chmod 2770 /data/misc/bluedroid 2>/dev/null || true
    chmod 0770 /data/vendor/bluedroid 2>/dev/null || true
    chmod 0777 /data/misc/bluetooth /data/misc/bluetooth/logs /data/misc/bluetooth/logcat 2>/dev/null || true
    [ -f /data/misc/bluedroid/bt_config.conf ] && chmod 0660 /data/misc/bluedroid/bt_config.conf 2>/dev/null || true
    chcon -R u:object_r:bluetooth_data_file:s0 /data/misc/bluedroid /data/misc/bluetooth /data/vendor/bluedroid 2>/dev/null || true
    chown 1002:3002 /data/misc/bthci 2>/dev/null || true
    chmod 0770 /data/misc/bthci 2>/dev/null || true
    chcon u:object_r:bluetooth_data_file:s0 /data/misc/bthci 2>/dev/null || true
    chown 0:1000 /data/misc/apexdata/com.android.bt 2>/dev/null || true
    chmod 0771 /data/misc/apexdata/com.android.bt 2>/dev/null || true
    chcon u:object_r:apex_module_data_file:s0 /data/misc/apexdata/com.android.bt 2>/dev/null || true
    chcon -R u:object_r:surfaceflinger_data_file:s0 /data/misc/surfaceflinger 2>/dev/null || true
    chcon -R u:object_r:anr_data_file:s0 /data/anr 2>/dev/null || true
    chown 0:0 /data/dalvik-cache /data/dalvik-cache/arm64 2>/dev/null || true
    chmod 0771 /data/dalvik-cache 2>/dev/null || true
    chmod 0751 /data/dalvik-cache/arm64 2>/dev/null || true
    chcon u:object_r:dalvikcache_data_file:s0 /data/dalvik-cache /data/dalvik-cache/arm64 2>/dev/null || true
    chown 0:1000 /data/misc/apexdata/com.android.art /data/misc/apexdata/com.android.art/dalvik-cache 2>/dev/null || true
    chmod 0771 /data/misc/apexdata/com.android.art 2>/dev/null || true
    chmod 0755 /data/misc/apexdata/com.android.art/dalvik-cache 2>/dev/null || true
    chcon u:object_r:apex_art_data_file:s0 /data/misc/apexdata/com.android.art /data/misc/apexdata/com.android.art/dalvik-cache 2>/dev/null || true
    \"\$GBB\" mount --bind /data/user/0 /data/data 2>/dev/null || true
    \"\$GBB\" mount -t tmpfs tmpfs /data_mirror 2>/dev/null || true
    mkdir -p /data_mirror/data_ce/null/0 /data_mirror/data_de/null/0 /data_mirror/misc_ce/null/0 /data_mirror/misc_de/null/0 /data_mirror/misc_ce/0 /data_mirror/misc_de/0 /data_mirror/cur_profiles /data_mirror/ref_profiles
    /data/oneos_bin/oneos-fastfs bind-pairs --best-effort \
        /data/user/0 /data_mirror/data_ce/null/0 \
        /data/user_de/0 /data_mirror/data_de/null/0 \
        /data/misc_ce/0 /data_mirror/misc_ce/null/0 \
        /data/misc_de/0 /data_mirror/misc_de/null/0 \
        /data/misc_ce/0 /data_mirror/misc_ce/0 \
        /data/misc_de/0 /data_mirror/misc_de/0 \
        /data/misc/profiles/cur /data_mirror/cur_profiles \
        /data/misc/profiles/ref /data_mirror/ref_profiles
    \"\$GBB\" mount -t tmpfs tmpfs /storage 2>/dev/null || true
    mkdir -p /data/media/0/DCIM/Camera /data/media/0/Pictures /data/media/0/Download /data/media/0/Movies /data/media/0/Music /data/media/0/Documents
    _MLIST=\"\"
    for _md in /data/media /data/media/0 /data/media/0/DCIM /data/media/0/DCIM/Camera /data/media/0/Pictures /data/media/0/Download /data/media/0/Movies /data/media/0/Music /data/media/0/Documents; do
        [ -d \"\$_md\" ] && _MLIST=\"\$_MLIST \$_md\"
    done
    if [ -n \"\$_MLIST\" ]; then
        chown 1023:1023 \$_MLIST 2>/dev/null || true
        chmod 0777 \$_MLIST 2>/dev/null || true
        chcon u:object_r:media_rw_data_file:s0 \$_MLIST 2>/dev/null || true
    fi
    mkdir -p /storage/emulated /mnt/user/0/emulated/0 /mnt/pass_through/0/emulated/0 /mnt/installer/0/emulated/0 /mnt/androidwritable/0/emulated/0
    /data/oneos_bin/oneos-fastfs bind-pairs --best-effort \
        /data/media /storage/emulated \
        /data/media/0 /mnt/user/0/emulated/0 \
        /data/media/0 /mnt/pass_through/0/emulated/0 \
        /data/media/0 /mnt/installer/0/emulated/0 \
        /data/media/0 /mnt/androidwritable/0/emulated/0
    mkdir -p /storage/self
    \"\$GBB\" ln -sfn /storage/emulated/0 /storage/self/primary 2>/dev/null || true

    export PATH=/system/bin:/system/xbin
    export TMPDIR=/data/local/tmp
    stage_ns pivot_mounts_done

    # Initialize isolated guest /metadata/aconfig feature flags (0% host touch; critical for Android 17+ SDK 37!)
    if [ -d /metadata ] || mkdir -p /metadata 2>/dev/null; then
        \"\$GBB\" mount -t tmpfs -o size=16M,mode=0755 tmpfs /metadata 2>/dev/null || true
        mkdir -p /metadata/aconfig/flags /metadata/aconfig/maps /metadata/aconfig/boot
        chown -R 0:1000 /metadata/aconfig 2>/dev/null || true
        chmod 0775 /metadata/aconfig /metadata/aconfig/maps /metadata/aconfig/boot 2>/dev/null || true
        chmod 0770 /metadata/aconfig/flags 2>/dev/null || true
        (
            if [ -x /system/bin/aconfigd-system ]; then
                timeout 5 /system/bin/aconfigd-system platform-init > /data/local/tmp/aconfig.log 2>&1 || true
            fi
        ) &
        (
            if [ -x /apex/com.android.configinfrastructure/bin/aconfigd-mainline ]; then
                timeout 5 /apex/com.android.configinfrastructure/bin/aconfigd-mainline init > /data/local/tmp/aconfig_mainline.log 2>&1 || \
                timeout 5 /apex/com.android.configinfrastructure/bin/aconfigd-mainline bootstrap-init >> /data/local/tmp/aconfig_mainline.log 2>&1 || true
            fi
        ) &
        wait
        chmod -R a+rX /metadata/aconfig/maps /metadata/aconfig/boot 2>/dev/null || true
        chcon -R u:object_r:aconfig_storage_metadata_file:s0 /metadata/aconfig 2>/dev/null || true
        echo \"GUEST_ACONFIG_MAPS=\$(ls -1 /metadata/aconfig/maps 2>/dev/null | wc -l)\"
    fi

    stage_ns ns_mounts_ready
    echo '=== PIVOTED INSIDE ISOLATED GUEST CONTAINER ==='
    grep -E '^ro\.build\.(display\.id|version\.release|version\.sdk)=' /system/build.prop | head -n 6
    echo \"ROOT_SYSRQ_MASKED=\$(cat /proc/self/mountinfo | grep -c sysrq-trigger || true)\"

    # Label isolated binderfs nodes BEFORE launching servicemanager / HALs under SELinux Enforcing
    chcon u:object_r:binder_device:s0 /dev/binderfs/binder 2>/dev/null || true
    chcon u:object_r:hwbinder_device:s0 /dev/binderfs/hwbinder 2>/dev/null || true
    chcon u:object_r:vndbinder_device:s0 /dev/binderfs/vndbinder 2>/dev/null || true

    # 1. Start guest servicemanager on isolated binderfs (readiness poll, no fixed sleep)
    /system/bin/runcon u:r:servicemanager:s0 /system/bin/servicemanager > /data/local/tmp/sm.log 2>&1 &
    SM_PID=\$!
    _sm_ok=0
    _w=0
    while [ \$_w -lt 60 ]; do
        if ! kill -0 \$SM_PID 2>/dev/null; then
            /system/bin/servicemanager > /data/local/tmp/sm.log 2>&1 &
            SM_PID=\$!
            _w=0
        fi
        sleep 0.06
        if timeout 0.3 /system/bin/service check manager >/dev/null 2>&1; then
            _sm_ok=1
            break
        fi
        _w=\$((_w + 1))
    done
    if [ \"\$_sm_ok\" = \"1\" ] && kill -0 \$SM_PID 2>/dev/null; then
        echo \"GUEST_SERVICEMANAGER=OK pid=\$SM_PID\"
    else
        echo 'GUEST_SERVICEMANAGER=FAILED'
        cat /data/local/tmp/sm.log 2>&1 | head -n 20
    fi
    stage_ns servicemanager_ready

    # 2. Derive guest BOOTCLASSPATH & SYSTEMSERVERCLASSPATH (cached per system.img size/mtime)
    CP_CACHE=/data/system/environ/oneos_classpath.env
    _cp_ok=0
    if [ -n \"\$GUEST_IMG_KEY\" ] && [ \"\$GUEST_IMG_KEY\" != \"unknown\" ] && [ -s \"\$CP_CACHE\" ]; then
        _ckey=\$(head -n 1 \"\$CP_CACHE\" 2>/dev/null || true)
        if [ \"\$_ckey\" = \"# oneos_key_v2=\$GUEST_IMG_KEY\" ]; then
            while read -r kw name value; do
                [ \"\$kw\" = export ] && export \"\$name=\$value\"
            done < \"\$CP_CACHE\"
            _cp_ok=1
            echo \"GUEST_DERIVE_CLASSPATH=OK cached=1\"
        fi
    fi
    if [ \"\$_cp_ok\" != \"1\" ]; then
        if [ -x /apex/com.android.sdkext/bin/derive_classpath ]; then
            if /apex/com.android.sdkext/bin/derive_classpath /data/system/environ/classpath > /data/local/tmp/derive.log 2>&1; then
                echo \"GUEST_DERIVE_CLASSPATH=OK lines=\$(wc -l < /data/system/environ/classpath)\"
                while read -r kw name value; do
                    [ \"\$kw\" = export ] && export \"\$name=\$value\"
                done < /data/system/environ/classpath
            else
                echo 'GUEST_DERIVE_CLASSPATH=WARN'
                head -n 10 /data/local/tmp/derive.log 2>&1
            fi
        fi

        # 2b. SDK 37+ classpath completion (ensures zero missing jars if host/guest SDKs diverge)
        if [ \"\$GUEST_SDK\" -ge 37 ] 2>/dev/null && [ -n \"\${BOOTCLASSPATH:-}\" ]; then
            _BCP=\"\$BOOTCLASSPATH\"
            _DBCP=\"\${DEX2OATBOOTCLASSPATH:-}\"
            _SSCP=\"\${SYSTEMSERVERCLASSPATH:-}\"
            _STCP=\"\${STANDALONE_SYSTEMSERVER_JARS:-}\"
            _SYS_ADD=\"\"
            _APEX_ADD=\"\"
            _ADDED_BCP=0
            _ADDED_SSCP=0
            for _pb in /system/etc/classpaths/bootclasspath.pb /system_ext/etc/classpaths/bootclasspath.pb /product/etc/classpaths/bootclasspath.pb /apex/*/etc/classpaths/bootclasspath.pb; do
                [ -f \"\$_pb\" ] || continue
                for _jar in \$(\"\$GBB\" strings \"\$_pb\" 2>/dev/null | grep -E '/(system|system_ext|product|apex)/.*\.jar\$' | sed -E 's|^.*(/(system\|system_ext\|product\|apex)/)|\1|' | sort -u); do
                    [ -f \"\$_jar\" ] || continue
                    case \":\$_BCP:\$_SYS_ADD:\$_APEX_ADD:\" in
                        *\":\$_jar:\"*) ;;
                        *)
                            _ADDED_BCP=\$((_ADDED_BCP + 1))
                            case \"\$_jar\" in
                                /system/framework/*) _SYS_ADD=\"\$_SYS_ADD:\$_jar\" ;;
                                *) _APEX_ADD=\"\$_APEX_ADD:\$_jar\" ;;
                            esac ;;
                    esac
                done
            done
            if [ -n \"\$_SYS_ADD\" ]; then
                _BCP=\$(printf '%s' \"\$_BCP\" | \"\$GBB\" sed \"s|/system/framework/framework\.jar|/system/framework/framework.jar\$_SYS_ADD|\")
                _DBCP=\$(printf '%s' \"\$_DBCP\" | \"\$GBB\" sed \"s|/system/framework/framework\.jar|/system/framework/framework.jar\$_SYS_ADD|\")
            fi
            if [ -n \"\$_APEX_ADD\" ]; then
                _BCP=\"\$_BCP\$_APEX_ADD\"
            fi
            for _pb in /system/etc/classpaths/systemserverclasspath.pb /system_ext/etc/classpaths/systemserverclasspath.pb /apex/*/etc/classpaths/systemserverclasspath.pb /apex/*/etc/classpaths/standalone-systemserverclasspath.pb; do
                [ -f \"\$_pb\" ] || continue
                for _jar in \$(\"\$GBB\" strings \"\$_pb\" 2>/dev/null | grep -E '/(system|system_ext|product|apex)/.*\.jar\$' | sed -E 's|^.*(/(system\|system_ext\|product\|apex)/)|\1|' | sort -u); do
                    [ -f \"\$_jar\" ] || continue
                    case \":\$_SSCP:\$_STCP:\" in
                        *\":\$_jar:\"*) ;;
                        *)
                            _SSCP=\"\$_SSCP:\$_jar\"
                            _ADDED_SSCP=\$((_ADDED_SSCP + 1)) ;;
                    esac
                done
            done
            export BOOTCLASSPATH=\"\$_BCP\"
            export DEX2OATBOOTCLASSPATH=\"\$_DBCP\"
            export SYSTEMSERVERCLASSPATH=\"\$_SSCP\"
            echo \"SDK37_CLASSPATH_RECOVERED bcp_added=\$_ADDED_BCP sscp_added=\$_ADDED_SSCP\"
        fi

        # Persist final classpath exports for this exact ROM image (size:mtime key)
        if [ \"\$GUEST_IMG_KEY\" != \"unknown\" ] && [ -s /data/system/environ/classpath ]; then
            _cenv=/data/system/environ/.oneos_classpath.tmp
            {
                echo \"# oneos_key_v2=\$GUEST_IMG_KEY\"
                echo \"export BOOTCLASSPATH \${BOOTCLASSPATH:-}\"
                echo \"export DEX2OATBOOTCLASSPATH \${DEX2OATBOOTCLASSPATH:-}\"
                echo \"export SYSTEMSERVERCLASSPATH \${SYSTEMSERVERCLASSPATH:-}\"
                echo \"export STANDALONE_SYSTEMSERVER_JARS \${STANDALONE_SYSTEMSERVER_JARS:-}\"
            } > \"\$_cenv\" 2>/dev/null && mv -f \"\$_cenv\" \"\$CP_CACHE\" 2>/dev/null || rm -f \"\$_cenv\" 2>/dev/null || true
            chmod 0644 \"\$CP_CACHE\" 2>/dev/null || true
        fi
    fi
    stage_ns classpath_ready

    # 3. Verify guest ART / dalvikvm64 execution only when explicitly enabled for debugging
    if [ \"\${ONEOS_DEBUG_ART_PROBE:-0}\" = \"1\" ] && [ -x /apex/com.android.art/bin/dalvikvm64 ]; then
        echo '=== GUEST ART VM PROBE ==='
        timeout 5 /apex/com.android.art/bin/dalvikvm64 -showversion 2>&1 | head -n 4 || true
    fi

    # 4. Dynamic MediaTek/SoC Graphics Allocator-V2 (DMA-BUF only, zero display touch)
    #    Resolves /vendor/bin/hw/mt6899/android.hardware.graphics.allocator-V2-service-mediatek.mt6899 on Xiaomi 17T!
    ALLOC_PID=\"\"
    ALLOC_BIN=\"\"
    for _cand in \
        \"/vendor/bin/hw/\${HOST_SOC}/android.hardware.graphics.allocator-V2-service-mediatek.\${HOST_SOC}\" \
        /vendor/bin/hw/android.hardware.graphics.allocator-V2-service-mediatek \
        /vendor/bin/hw/*/android.hardware.graphics.allocator* \
        /vendor/bin/hw/android.hardware.graphics.allocator*; do
        if [ -x \"\$_cand\" ]; then
            _real=\$(\"\$GBB\" readlink -f \"\$_cand\" 2>/dev/null || echo \"\$_cand\")
            if [ -x \"\$_real\" ]; then
                ALLOC_BIN=\"\$_real\"
                break
            fi
        fi
    done
    HC3_PID=\"\"
    PQ_PID=\"\"
    MMLPQ_PID=\"\"
    SF_PID=\"\"
    PROP_PID=\"\"
    if [ \"\$NATIVE_MODE\" = \"1\" ]; then
    # Start oneos-prop-sink BEFORE pq_aidl/mmlpq/composer@3.3/surfaceflinger so vendor HAL
    # property writes (vendor.debug.sf.*, persist.vendor.sys.pq.*) never fail ENOENT!
    chcon u:object_r:socket_device:s0 /dev/socket 2>/dev/null || true
    if [ -x /data/oneos_bin/oneos-prop-sink ]; then
        /data/oneos_bin/oneos-prop-sink > /data/local/tmp/prop_sink.log 2>&1 &
        PROP_PID=\$!
    fi
    if [ -n \"\$ALLOC_BIN\" ]; then
        /system/bin/runcon u:r:hal_graphics_allocator_default:s0 \"\$ALLOC_BIN\" </dev/null >/dev/null 2>&1 &
        ALLOC_PID=\$!
    fi

    if [ -x /vendor/bin/hw/android.hardware.graphics.composer@3.3-service ]; then
        echo '=== GUEST NATIVE MEDIATEK PQ + COMPOSER3 + ALLOCATOR (DIRECT 120Hz HW) ==='
        if [ -x /vendor/bin/hw/vendor.mediatek.hardware.pq_aidl-service ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:mtk_hal_pq:s0 1000 1000 1000,1003 /vendor/bin/hw/vendor.mediatek.hardware.pq_aidl-service &
            PQ_PID=\$!
        fi
        if [ -x /vendor/bin/hw/vendor.mediatek.hardware.mmlpq@V1-service ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:mtk_hal_mmlpq:s0 1000 1000 1000,1003 /vendor/bin/hw/vendor.mediatek.hardware.mmlpq@V1-service &
            MMLPQ_PID=\$!
        fi
        sleep 0.25
        if [ -n \"\$ALLOC_PID\" ] && ! kill -0 \$ALLOC_PID 2>/dev/null; then
            \"\$ALLOC_BIN\" > /data/local/tmp/alloc.log 2>&1 &
            ALLOC_PID=\$!
        fi
        [ -n \"\$PQ_PID\" ] && { kill -0 \$PQ_PID 2>/dev/null && echo \"GUEST_NATIVE_PQ_ALIVE=1 pid=\$PQ_PID\" || PQ_PID=\"\"; }
        [ -n \"\$MMLPQ_PID\" ] && { kill -0 \$MMLPQ_PID 2>/dev/null && echo \"GUEST_NATIVE_MMLPQ_ALIVE=1 pid=\$MMLPQ_PID\" || MMLPQ_PID=\"\"; }
        /data/oneos_bin/oneos-zygote-launcher --run-as u:r:hal_graphics_composer_default:s0 1000 1003 1000,1003,1026 --cap-sys-nice /vendor/bin/hw/android.hardware.graphics.composer@3.3-service &
        HC3_PID=\$!
        _hwc_w=0
        while [ \$_hwc_w -lt 25 ]; do
            kill -0 \$HC3_PID 2>/dev/null || break
            _hso=\$(timeout 1 /system/bin/service check android.hardware.graphics.composer3.IComposer/default 2>/dev/null || true)
            case \"\$_hso\" in *\": found\"*) break ;; esac
            sleep 0.1
            _hwc_w=\$((_hwc_w + 1))
        done
        if ! kill -0 \$HC3_PID 2>/dev/null; then
            /vendor/bin/hw/android.hardware.graphics.composer@3.3-service </dev/null >/dev/null 2>&1 &
            HC3_PID=\$!
            sleep 1
        fi
        if kill -0 \$HC3_PID 2>/dev/null; then
            _HWC_CTX=\$(cat \"/proc/\$HC3_PID/attr/current\" 2>/dev/null | tr -d '\0' || echo unknown)
            echo \"GUEST_NATIVE_HWC3_ALIVE=1 pid=\$HC3_PID ctx=\$_HWC_CTX\"
        else
            echo 'GUEST_NATIVE_HWC3_ALIVE=0'
            [ -d /data/oneos_ipc ] && touch /data/oneos_ipc/guest.failed
            exit 10
        fi
        if [ -n \"\$ALLOC_PID\" ] && kill -0 \$ALLOC_PID 2>/dev/null; then
            ALLOC_CTX=\$(cat \"/proc/\$ALLOC_PID/attr/current\" 2>/dev/null | tr -d '\0' || echo unknown)
            echo \"GUEST_ALLOC_ALIVE=1 pid=\$ALLOC_PID bin=\$ALLOC_BIN ctx=\$ALLOC_CTX\"
        else
            echo \"GUEST_ALLOC_ALIVE=0 bin=\${ALLOC_BIN:-none}\"
        fi
    elif [ -x /data/oneos_bin/oneos-headless-composer3 ]; then
        echo '=== GUEST HEADLESS COMPOSER3 + ALLOCATOR ==='
        /data/oneos_bin/oneos-headless-composer3 --width \"\$ONEOS_WIDTH\" --height \"\$ONEOS_HEIGHT\" --dpi \"\$ONEOS_DPI\" --refresh-hz \"\$ONEOS_REFRESH_HZ\" > /data/local/tmp/hc3.log 2>&1 &
        HC3_PID=\$!
        sleep 1
        kill -0 \$HC3_PID 2>/dev/null && echo \"GUEST_HC3_ALIVE=1 pid=\$HC3_PID\" || echo 'GUEST_HC3_ALIVE=0'
        if [ -n \"\$ALLOC_PID\" ] && kill -0 \$ALLOC_PID 2>/dev/null; then
            ALLOC_CTX=\$(cat \"/proc/\$ALLOC_PID/attr/current\" 2>/dev/null | tr -d '\0' || echo unknown)
            echo \"GUEST_ALLOC_ALIVE=1 pid=\$ALLOC_PID bin=\$ALLOC_BIN ctx=\$ALLOC_CTX\"
        else
            echo \"GUEST_ALLOC_ALIVE=0 bin=\${ALLOC_BIN:-none}\"
        fi
    fi

    echo '=== GUEST ISOLATED SURFACEFLINGER ==='
    /data/oneos_bin/oneos-zygote-launcher --run-as u:r:surfaceflinger:s0 1000 1003 1000,1003,1004,1026,3009 --cap-sys-nice /system/bin/surfaceflinger &
    SF_PID=\$!
    _sf_ok=0
    _sfw=0
    while [ \$_sfw -lt 40 ]; do
        if ! kill -0 \$SF_PID 2>/dev/null; then
            /system/bin/surfaceflinger </dev/null >/dev/null 2>&1 &
            SF_PID=\$!
            sleep 1
            break
        fi
        _sso=\$(timeout 1 /system/bin/service check SurfaceFlinger 2>/dev/null || true)
        case \"\$_sso\" in *\": found\"*) _sf_ok=1; break ;; esac
        sleep 0.1
        _sfw=\$((_sfw + 1))
    done
    if kill -0 \$SF_PID 2>/dev/null; then
        _SF_CTX=\$(cat \"/proc/\$SF_PID/attr/current\" 2>/dev/null | tr -d '\0' || echo unknown)
        echo \"GUEST_SF_ALIVE=1 pid=\$SF_PID ctx=\$_SF_CTX\"
        if [ \"\$_sf_ok\" != \"1\" ]; then
            for _w in 1 2 3 4 5; do
                if timeout 2 /system/bin/service list 2>/dev/null | grep -q 'SurfaceFlinger:'; then
                    _sf_ok=1
                    break
                fi
                sleep 0.5
            done
        fi
        if [ \"\$_sf_ok\" = \"1\" ]; then
            echo 'GUEST_NATIVE_SF_REGISTERED=1'
            pin_guest_perf \"\$SF_PID\"
            pin_guest_perf \"\$HC3_PID\"
            pin_guest_perf \"\$PQ_PID\"
            pin_guest_perf \"\$MMLPQ_PID\"
            pin_guest_perf \"\$ALLOC_PID\"
            [ -n \"\$HC3_PID\" ] && [ -w /proc/sys/binder_prio/composer_pid ] && echo \"\$HC3_PID\" > /proc/sys/binder_prio/composer_pid 2>/dev/null || true
            [ -n \"\$HC3_PID\" ] && [ -w /sys/kernel/reserve_pool/pid ] && echo \"\$HC3_PID\" > /sys/kernel/reserve_pool/pid 2>/dev/null || true
            [ -n \"\$SF_PID\" ] && [ -w /proc/mi_mem_engine/sf_pid ] && echo \"\$SF_PID\" > /proc/mi_mem_engine/sf_pid 2>/dev/null || true
        else
            echo 'GUEST_NATIVE_SF_REGISTERED=0 (dumping HWC3 & SF diagnostics)'
            timeout 2 /system/bin/service list 2>&1 || true
            echo '--- HWC3 LOGCAT ---'
            timeout 3 /system/bin/logcat -d --pid=\"\$HC3_PID\" 2>&1 | tail -n 30 || true
            echo '--- SF LOGCAT ---'
            timeout 3 /system/bin/logcat -d --pid=\"\$SF_PID\" 2>&1 | tail -n 30 || true
            [ -d /data/oneos_ipc ] && touch /data/oneos_ipc/guest.failed
            exit 12
        fi
    else
        echo 'GUEST_SF_ALIVE=0'
        cat /data/local/tmp/sf.log 2>/dev/null | tail -n 20 || true
        [ -d /data/oneos_ipc ] && touch /data/oneos_ipc/guest.failed
        exit 11
    fi

    else
        # Guest Mode fast path: start allocator + HC3 + SurfaceFlinger early with tight readiness polls.
        if [ -n \"\$ALLOC_BIN\" ]; then
            /system/bin/runcon u:r:hal_graphics_allocator_default:s0 \"\$ALLOC_BIN\" </dev/null >/dev/null 2>&1 &
            ALLOC_PID=\$!
        fi
        if [ -x /data/oneos_bin/oneos-headless-composer3 ]; then
            echo '=== GUEST HEADLESS COMPOSER3 + ALLOCATOR ==='
            /data/oneos_bin/oneos-headless-composer3 --width \"\$ONEOS_WIDTH\" --height \"\$ONEOS_HEIGHT\" --dpi \"\$ONEOS_DPI\" --refresh-hz \"\$ONEOS_REFRESH_HZ\" > /data/local/tmp/hc3.log 2>&1 &
            HC3_PID=\$!
        fi
        _w=0
        while [ \$_w -lt 100 ]; do
            kill -0 \$HC3_PID 2>/dev/null || break
            _so=\$(timeout 1 /system/bin/service check android.hardware.graphics.composer3.IComposer/default 2>/dev/null || true)
            case \"\$_so\" in *\": found\"*) break ;; esac
            sleep 0.03
            _w=\$((_w + 1))
        done
        echo '=== GUEST ISOLATED SURFACEFLINGER ==='
        /system/bin/surfaceflinger > /data/local/tmp/sf.log 2>&1 &
        SF_PID=\$!
        _w=0
        _sf_ok=0
        while [ \$_w -lt 150 ]; do
            kill -0 \$SF_PID 2>/dev/null || break
            _so=\$(timeout 1 /system/bin/service check SurfaceFlinger 2>/dev/null || true)
            case \"\$_so\" in *\": found\"*) _sf_ok=1; break ;; esac
            sleep 0.03
            _w=\$((_w + 1))
        done
        if kill -0 \$SF_PID 2>/dev/null && [ \"\$_sf_ok\" = \"1\" ]; then
            _SF_CTX=\$(cat \"/proc/\$SF_PID/attr/current\" 2>/dev/null | tr -d '\0' || echo unknown)
            echo \"GUEST_SF_ALIVE=1 pid=\$SF_PID ctx=\$_SF_CTX\"
            stage_ns surfaceflinger_ready
        else
            echo 'GUEST_SF_ALIVE=0'
            cat /data/local/tmp/sf.log 2>/dev/null | tail -n 20 || true
        fi
        _w=0
        while [ \$_w -lt 50 ]; do
            if [ -n \"\$ALLOC_PID\" ] && ! kill -0 \$ALLOC_PID 2>/dev/null; then
                \"\$ALLOC_BIN\" > /data/local/tmp/alloc.log 2>&1 &
                ALLOC_PID=\$!
            fi
            _so=\$(timeout 1 /system/bin/service check android.hardware.graphics.allocator.IAllocator/default 2>/dev/null || true)
            case \"\$_so\" in *\": found\"*) break ;; esac
            sleep 0.03
            _w=\$((_w + 1))
        done
        if [ -n \"\$ALLOC_PID\" ] && kill -0 \$ALLOC_PID 2>/dev/null; then
            ALLOC_CTX=\$(cat \"/proc/\$ALLOC_PID/attr/current\" 2>/dev/null | tr -d '\0' || echo unknown)
            echo \"GUEST_ALLOC_ALIVE=1 pid=\$ALLOC_PID bin=\$ALLOC_BIN ctx=\$ALLOC_CTX\"
        else
            echo \"GUEST_ALLOC_ALIVE=0 bin=\${ALLOC_BIN:-none}\"
        fi
        stage_ns graphics_ready
    fi

    # Label isolated guest /data and /dev/socket for SELinux Enforcing (host untouched!)
    # CRITICAL: NEVER run blanket chcon -R system_data_file /data! That clobbers per-app MCS
    # labels and /data/app (apk_data_file). Recursive pass is one-time (versioned marker);
    # repeat boots only refresh lightweight top-level dir/socket/tmpfs labels.
    (
    chcon u:object_r:system_data_file:s0 /data /data/data /data/user /data/user/0 /data/user_de /data/user_de/0 2>/dev/null || true &
    chown 1000:1000 /data/app /data/app-staging /data/app-private /data/app-ephemeral /data/app-asec /data/app-lib 2>/dev/null || true &
    chmod 0771 /data/app 2>/dev/null || true &
    chmod 0751 /data/app-staging 2>/dev/null || true &
    chcon u:object_r:apk_data_file:s0 /data/app /data/app-private /data/app-ephemeral /data/app-asec /data/app-lib 2>/dev/null || true &
    chcon u:object_r:staging_data_file:s0 /data/app-staging 2>/dev/null || true &
    chown 1000:2000 /data/misc/adb 2>/dev/null || true &
    chmod 2750 /data/misc/adb 2>/dev/null || true &
    chcon u:object_r:adb_keys_file:s0 /data/misc/adb 2>/dev/null || true &
    chown 1000:1000 /data/misc/keychain /data/misc/gatekeeper 2>/dev/null || true &
    chcon u:object_r:keychain_data_file:s0 /data/misc/keychain 2>/dev/null || true &
    chcon u:object_r:gatekeeper_data_file:s0 /data/misc/gatekeeper 2>/dev/null || true &
    chcon u:object_r:keystore_data_file:s0 /data/misc/keystore 2>/dev/null || true &
    chcon u:object_r:wifi_data_file:s0 /data/misc/wifi 2>/dev/null || true &
    chcon u:object_r:bluetooth_data_file:s0 /data/misc/bluedroid 2>/dev/null || true &
    chown 1000:1000 /data/misc/surfaceflinger /data/anr 2>/dev/null || true &
    chmod 0700 /data/misc/surfaceflinger 2>/dev/null || true &
    chmod 0775 /data/anr 2>/dev/null || true &
    chcon u:object_r:surfaceflinger_data_file:s0 /data/misc/surfaceflinger 2>/dev/null || true &
    chcon u:object_r:anr_data_file:s0 /data/anr 2>/dev/null || true &
    chown 0:0 /data/dalvik-cache /data/dalvik-cache/arm64 2>/dev/null || true &
    chmod 0771 /data/dalvik-cache 2>/dev/null || true &
    chmod 0751 /data/dalvik-cache/arm64 2>/dev/null || true &
    chcon u:object_r:dalvikcache_data_file:s0 /data/dalvik-cache /data/dalvik-cache/arm64 2>/dev/null || true &
    chown 0:1000 /data/misc/apexdata/com.android.art /data/misc/apexdata/com.android.art/dalvik-cache 2>/dev/null || true &
    chmod 0771 /data/misc/apexdata/com.android.art 2>/dev/null || true &
    chmod 0755 /data/misc/apexdata/com.android.art/dalvik-cache 2>/dev/null || true &
    chcon u:object_r:apex_art_data_file:s0 /data/misc/apexdata/com.android.art /data/misc/apexdata/com.android.art/dalvik-cache 2>/dev/null || true &
    chmod 0771 /data/resource-cache 2>/dev/null || true &
    chmod 0644 /data/resource-cache/* 2>/dev/null || true &
    chcon u:object_r:resourcecache_data_file:s0 /data/resource-cache 2>/dev/null || true &
    chcon u:object_r:socket_device:s0 /dev/socket 2>/dev/null || true &
    chown 1000:1000 /data/system /data/system_ce /data/system_ce/0 /data/system_de /data/system_de/0 /data/misc /data/misc_ce /data/misc_ce/0 /data/misc_de /data/misc_de/0 /data/user /data/user/0 /data/user_de /data/user_de/0 /data/fonts /data/fonts/files /data/misc/apexdata /data/misc/apexdata/com.android.tethering /data/misc/apexdata/com.android.tethering/netstats /data/misc/apexdata/com.android.permission /data/misc/apexdata/com.android.wifi /data/misc/apexdata/com.android.scheduling /data/misc/apexdata/com.android.statsd /data/misc_de/0/apexdata /data/misc_de/0/apexdata/com.android.permission /data/misc_ce/0/apexdata /data/misc_ce/0/apexdata/com.android.permission 2>/dev/null || true &
    chmod 0775 /data/system /data/system_ce /data/system_ce/0 /data/system_de /data/system_de/0 /data/misc /data/misc_ce /data/misc_ce/0 /data/misc_de /data/misc_de/0 /data/user /data/user/0 /data/user_de /data/user_de/0 /data/fonts /data/fonts/files /data/misc/apexdata /data/misc/apexdata/com.android.tethering /data/misc/apexdata/com.android.tethering/netstats /data/misc/apexdata/com.android.permission /data/misc/apexdata/com.android.wifi /data/misc/apexdata/com.android.scheduling /data/misc/apexdata/com.android.statsd /data/misc_de/0/apexdata /data/misc_de/0/apexdata/com.android.permission /data/misc_ce/0/apexdata /data/misc_ce/0/apexdata/com.android.permission 2>/dev/null || true &
    wait
    )
    chown -R 1002:1002 /data/misc/bluedroid /data/misc/bluetooth /data/vendor/bluedroid 2>/dev/null || true
    chmod 2770 /data/misc/bluedroid 2>/dev/null || true
    chmod 0770 /data/vendor/bluedroid 2>/dev/null || true
    chmod 0777 /data/misc/bluetooth /data/misc/bluetooth/logs /data/misc/bluetooth/logcat 2>/dev/null || true
    [ -f /data/misc/bluedroid/bt_config.conf ] && chmod 0660 /data/misc/bluedroid/bt_config.conf 2>/dev/null || true
    chcon -R u:object_r:bluetooth_data_file:s0 /data/misc/bluedroid /data/misc/bluetooth /data/vendor/bluedroid 2>/dev/null || true
    chown 1002:3002 /data/misc/bthci 2>/dev/null || true
    chmod 0770 /data/misc/bthci 2>/dev/null || true
    chcon u:object_r:bluetooth_data_file:s0 /data/misc/bthci 2>/dev/null || true
    chown 0:1000 /data/misc/apexdata/com.android.bt 2>/dev/null || true
    chmod 0771 /data/misc/apexdata/com.android.bt 2>/dev/null || true
    chcon u:object_r:apex_module_data_file:s0 /data/misc/apexdata/com.android.bt 2>/dev/null || true
    _MLIST=\"\"
    for _md in /data/media /data/media/0 /data/media/0/DCIM /data/media/0/DCIM/Camera /data/media/0/Pictures /data/media/0/Download /data/media/0/Movies /data/media/0/Music /data/media/0/Documents; do
        [ -d \"\$_md\" ] && _MLIST=\"\$_MLIST \$_md\"
    done
    if [ -n \"\$_MLIST\" ]; then
        chown 1023:1023 \$_MLIST 2>/dev/null || true
        chmod 0777 \$_MLIST 2>/dev/null || true
        chcon u:object_r:media_rw_data_file:s0 \$_MLIST 2>/dev/null || true
    fi
    if [ ! -f /data/.oneos_relabel_v2 ]; then
        echo 'GUEST_RELABEL_FULL=1'
        for _sd in system system_ce system_de local misc misc_ce misc_de fonts oneos_bin vendor_ce vendor_de incremental rollback rollback-observer; do
            [ -e \"/data/\$_sd\" ] && chcon -R u:object_r:system_data_file:s0 \"/data/\$_sd\" 2>/dev/null || true
        done
        chcon -R u:object_r:apk_data_file:s0 /data/app /data/app-private /data/app-ephemeral /data/app-asec /data/app-lib 2>/dev/null || true
        chcon -R u:object_r:staging_data_file:s0 /data/app-staging 2>/dev/null || true
        chown -R 1000:1000 /data/resource-cache /data/misc/surfaceflinger /data/anr 2>/dev/null || true
        chmod 0700 /data/misc/surfaceflinger 2>/dev/null || true
        chmod 0775 /data/anr 2>/dev/null || true
        chcon -R u:object_r:resourcecache_data_file:s0 /data/resource-cache 2>/dev/null || true
        chcon -R u:object_r:surfaceflinger_data_file:s0 /data/misc/surfaceflinger 2>/dev/null || true
        chcon -R u:object_r:anr_data_file:s0 /data/anr 2>/dev/null || true
        chown -R 0:0 /data/dalvik-cache 2>/dev/null || true
        chmod 0771 /data/dalvik-cache 2>/dev/null || true
        chmod 0751 /data/dalvik-cache/arm64 2>/dev/null || true
        chcon -R u:object_r:dalvikcache_data_file:s0 /data/dalvik-cache 2>/dev/null || true
        chown -R 0:1000 /data/misc/apexdata/com.android.art 2>/dev/null || true
        chmod 0771 /data/misc/apexdata/com.android.art 2>/dev/null || true
        chmod 0755 /data/misc/apexdata/com.android.art/dalvik-cache 2>/dev/null || true
        chcon -R u:object_r:apex_art_data_file:s0 /data/misc/apexdata/com.android.art 2>/dev/null || true
        chown -R 1023:1023 /data/media 2>/dev/null || true
        chmod -R 0777 /data/media 2>/dev/null || true
        chcon -R u:object_r:media_rw_data_file:s0 /data/media 2>/dev/null || true
        touch /data/.oneos_relabel_v1 /data/.oneos_relabel_v2 2>/dev/null || true
        chmod 0644 /data/.oneos_relabel_v1 /data/.oneos_relabel_v2 2>/dev/null || true
        chcon u:object_r:system_data_file:s0 /data/.oneos_relabel_v1 /data/.oneos_relabel_v2 2>/dev/null || true
    else
        echo 'GUEST_RELABEL_FULL=0 marker_present=1'
    fi
    stage_ns relabel_done

    # Start network passthrough, property sink, media/audio/camera/artd/idmap/swcodec daemons.
    NETPROXY_PID=\"\"
    APEX_PID=\"\"
    CAMPROV_PID=\"\"
    CAMSRV_PID=\"\"
    CAMHAL_PID=\"\"
    AUDIO_HAL_PID=\"\"
    AUDIO_BRIDGE_PID=\"\"
    AUDIOSRV_PID=\"\"
    MEDIASRV_PID=\"\"
    MEDIAEXTRACTOR_PID=\"\"
    MEDIAMETRICS_PID=\"\"
    GPUSRV_PID=\"\"
    BT_HAL_PID=\"\"
    LIGHT_HAL_PID=\"\"
    VIB_HAL_PID=\"\"
    SENSORS_HAL_PID=\"\"
    POWER_APP_PID=\"\"
    POWER_HAL_PID=\"\"
    HEALTH_PID=\"\"
    INSTALLD_PID=\"\"
    ARTD_PID=\"\"
    IDMAP_PID=\"\"
    SWCODEC_PID=\"\"
    APEX_ARGS=\"\"
    if [ \"\$NATIVE_MODE\" = \"1\" ]; then
        # Wave 1 (parallel): net-proxy, audio/bt/lights/vibrator/sensors/power-applist HALs,
        # gpuservice, mediaextractor, health, installd, artd, idmap2d, mediaswcodec, camerahalserver.
        if [ -x /data/oneos_bin/oneos-net-proxy ] && [ -S /dev/socket/.host_dnsproxyd ] && [ -S /dev/socket/.host_fwmarkd ]; then
            cp -f /data/oneos_bin/oneos-net-proxy /dev/socket/.oneos-net-proxy
            chmod 0755 /dev/socket/.oneos-net-proxy
            chcon u:object_r:netd_exec:s0 /dev/socket/.oneos-net-proxy 2>/dev/null || true
            _NP_BPF_ARG=\"\"
            if [ -d /dev/socket/.host_bpf ]; then
                _NP_BPF_ARG=\"--host-bpf-dir /dev/socket/.host_bpf\"
            fi
            ONEOS_BPF_JOURNAL=/data/oneos_bpf.journal /dev/socket/.oneos-net-proxy --prebind \$_NP_BPF_ARG \
                --dns-listen /dev/socket/dnsproxyd --dns-upstream /dev/socket/.host_dnsproxyd \
                --fw-listen /dev/socket/fwmarkd --fw-upstream /dev/socket/.host_fwmarkd \
                --gate-file /data/oneos_ipc/net.gate \
                </dev/null >/dev/null 2>&1 &
            NETPROXY_PID=\$!
        fi
        if [ -z \"\$PROP_PID\" ] && [ -x /data/oneos_bin/oneos-prop-sink ]; then
            /data/oneos_bin/oneos-prop-sink > /data/local/tmp/prop_sink.log 2>&1 &
            PROP_PID=\$!
        fi
        if { [ -x /vendor/bin/hw/camerahalserver ] || [ -x /data/oneos_bin/oneos-camera-provider ]; } && [ -x /system/bin/cameraserver ]; then
            APEX_ARGS=\"--no-camera-stub\"
        fi
        if [ -x /vendor/bin/hw/android.hardware.audio.service-aidl.mediatek ] && [ -x /system/bin/audioserver ]; then
            mkdir -p /data/vendor/audiohal/audio_param /data/vendor/audio 2>/dev/null || true
            chown -R 1000:1005 /data/vendor/audiohal /data/vendor/audio 2>/dev/null || true
            chmod -R 0771 /data/vendor/audiohal /data/vendor/audio 2>/dev/null || true
            chcon -Rh u:object_r:mtk_audiohal_data_file:s0 /data/vendor/audiohal /data/vendor/audio 2>/dev/null || true
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:mtk_hal_audio:s0 1041 1005 1000,1005,1006,1013,1026,1031,1080,3001,3002,3003,3007,3010 --caps BLOCK_SUSPEND,SYS_NICE --sock audio_hw_socket:seqpacket --sock vibrator_audio_socket_0:seqpacket /vendor/bin/hw/android.hardware.audio.service-aidl.mediatek &
            AUDIO_HAL_PID=\$!
        fi
        if [ -x /vendor/bin/hw/android.hardware.bluetooth-service-mediatek ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:mtk_hal_bluetooth:s0 1002 1002 1002,3001,3002,3007 --caps BLOCK_SUSPEND,NET_ADMIN,SYS_NICE /vendor/bin/hw/android.hardware.bluetooth-service-mediatek &
            BT_HAL_PID=\$!
        fi
        if [ -x /odm/bin/hw/android.hardware.lights-service.mediatek ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:mtk_hal_light:s0 1000 1000 1000 /odm/bin/hw/android.hardware.lights-service.mediatek &
            LIGHT_HAL_PID=\$!
        fi
        if [ -x /odm/bin/hw/vendor.xiaomi.hardware.vibratorfeature.service ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:hal_vibrator_default:s0 1000 1000 1000,1004,1005 /odm/bin/hw/vendor.xiaomi.hardware.vibratorfeature.service &
            VIB_HAL_PID=\$!
        fi
        if [ -x /vendor/bin/hw/android.hardware.sensors-service.multihal ]; then
            mkdir -p /data/vendor/sensor 2>/dev/null || true
            chown 1000:1000 /data/vendor/sensor 2>/dev/null || true
            chmod 0774 /data/vendor/sensor 2>/dev/null || true
            chcon u:object_r:sensor_data_file:s0 /data/vendor/sensor 2>/dev/null || true
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:hal_sensors_default:s0 1000 1000 1000,1004,1080,3010,3011 /vendor/bin/hw/android.hardware.sensors-service.multihal &
            SENSORS_HAL_PID=\$!
        fi
        if [ -x /vendor/bin/hw/vendor.mediatek.hardware.mtkpower_applist-service.mediatek ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:mtkpower_applist:s0 1000 1000 1000 /vendor/bin/hw/vendor.mediatek.hardware.mtkpower_applist-service.mediatek &
            POWER_APP_PID=\$!
        fi
        if [ -x /vendor/bin/hw/vendor.mediatek.hardware.mtkpower-service.mediatek ]; then
            APEX_ARGS=\"\$APEX_ARGS --no-power-stub\"
        fi
        if [ -x /system/bin/gpuservice ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:gpuservice:s0 1072 1003 1003,3012 /system/bin/gpuservice &
            GPUSRV_PID=\$!
        fi
        if [ -x /system/bin/mediaextractor ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:mediaextractor:s0 1040 1040 1026,1031 /system/bin/mediaextractor &
            MEDIAEXTRACTOR_PID=\$!
        fi
        if [ -x /vendor/bin/hw/android.hardware.health-service.example ]; then
            /vendor/bin/hw/android.hardware.health-service.example > /data/local/tmp/health.log 2>&1 &
            HEALTH_PID=\$!
        fi
        if [ -x /system/bin/installd ]; then
            /system/bin/installd > /data/local/tmp/installd.log 2>&1 &
            INSTALLD_PID=\$!
        fi
        if [ -x /apex/com.android.art/bin/artd ]; then
            chcon u:object_r:artd_exec:s0 /apex/com.android.art/bin/artd 2>/dev/null || true
            (
                trap 'c=\$(cat /tmp/oneos_artd.pid 2>/dev/null || true); [ -n \"\$c\" ] && kill -TERM \"\$c\" 2>/dev/null || true; exit 0' TERM INT
                while [ ! -f /data/oneos_ipc/guest.stop ]; do
                    /system/bin/runcon u:r:artd:s0 /apex/com.android.art/bin/artd </dev/null >/dev/null 2>&1 &
                    _cpid=\$!
                    echo \"\$_cpid\" > /tmp/oneos_artd.pid
                    wait \"\$_cpid\" 2>/dev/null || true
                    [ -f /data/oneos_ipc/guest.stop ] && break
                    sleep 0.5
                done
            ) &
            ARTD_PID=\$!
        fi
        if [ -x /system/bin/idmap2d ]; then
            /system/bin/idmap2d > /data/local/tmp/idmap2d.log 2>&1 &
            IDMAP_PID=\$!
        fi
        if [ -x /apex/com.android.media.swcodec/bin/mediaswcodec ]; then
            /apex/com.android.media.swcodec/bin/mediaswcodec > /data/local/tmp/swcodec.log 2>&1 &
            SWCODEC_PID=\$!
        fi
        if [ -x /vendor/bin/hw/camerahalserver ] && [ -x /system/bin/cameraserver ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:mtk_hal_camera:s0 1047 1005 1000,1003,1004,1006,1013,1015,1026,3012 /vendor/bin/hw/camerahalserver &
            CAMHAL_PID=\$!
        fi

        # Wait briefly and poll Wave 1 readiness
        sleep 0.25
        if [ -n \"\$NETPROXY_PID\" ]; then
            _npw=0
            while [ \$_npw -lt 20 ]; do
                kill -0 \$NETPROXY_PID 2>/dev/null || break
                [ -S /dev/socket/dnsproxyd ] && [ -S /dev/socket/fwmarkd ] && break
                sleep 0.03
                _npw=\$((_npw + 1))
            done
            if kill -0 \$NETPROXY_PID 2>/dev/null && [ -S /dev/socket/dnsproxyd ] && [ -S /dev/socket/fwmarkd ]; then
                _NP_CTX=\$(cat \"/proc/\$NETPROXY_PID/attr/current\" 2>/dev/null | tr -d '\0' || echo unknown)
                echo \"GUEST_NETPROXY_ALIVE=1 pid=\$NETPROXY_PID ctx=\$_NP_CTX\"
            else
                echo 'GUEST_NETPROXY_ALIVE=0 (falling back to direct host netd sockets)'
                NETPROXY_PID=\"\"
                rm -f /dev/socket/dnsproxyd /dev/socket/fwmarkd 2>/dev/null || true
                touch /dev/socket/dnsproxyd /dev/socket/fwmarkd
                \"\$GBB\" mount --bind /dev/socket/.host_dnsproxyd /dev/socket/dnsproxyd 2>/dev/null || true
                \"\$GBB\" mount --bind /dev/socket/.host_fwmarkd /dev/socket/fwmarkd 2>/dev/null || true
            fi
        fi
        if [ -n \"\$AUDIO_HAL_PID\" ]; then
            _ah_ok=0
            _aw=0
            while [ \$_aw -lt 20 ]; do
                kill -0 \$AUDIO_HAL_PID 2>/dev/null || break
                _aso=\$(timeout 1 /system/bin/service check android.hardware.audio.core.IConfig/default 2>/dev/null || true)
                case \"\$_aso\" in *\": found\"*) _ah_ok=1; break ;; esac
                sleep 0.15
                _aw=\$((_aw + 1))
            done
            if [ \"\$_ah_ok\" = \"1\" ] && kill -0 \$AUDIO_HAL_PID 2>/dev/null; then
                APEX_ARGS=\"\$APEX_ARGS --no-audio-stub\"
                _AH_CTX=\$(cat \"/proc/\$AUDIO_HAL_PID/attr/current\" 2>/dev/null | tr -d '\0' || echo unknown)
                echo \"GUEST_NATIVE_AUDIO_HAL_ALIVE=1 pid=\$AUDIO_HAL_PID ctx=\$_AH_CTX\"
            else
                kill -TERM \$AUDIO_HAL_PID 2>/dev/null || true
                AUDIO_HAL_PID=\"\"
                echo 'GUEST_NATIVE_AUDIO_HAL_ALIVE=0 (fallback to audio stub)'
            fi
        fi
        if [ -n \"\$BT_HAL_PID\" ]; then
            _bth_ok=0
            _btw=0
            while [ \$_btw -lt 15 ]; do
                kill -0 \$BT_HAL_PID 2>/dev/null || break
                _bso=\$(timeout 1 /system/bin/service check android.hardware.bluetooth.IBluetoothHci/default 2>/dev/null || true)
                case \"\$_bso\" in *\": found\"*) _bth_ok=1; break ;; esac
                sleep 0.1
                _btw=\$((_btw + 1))
            done
            if kill -0 \$BT_HAL_PID 2>/dev/null; then
                APEX_ARGS=\"\$APEX_ARGS --no-bt-stub\"
                _bta=\$(timeout 1 /system/bin/service check android.hardware.bluetooth.audio.IBluetoothAudioProviderFactory/default 2>/dev/null | grep -c ': found' || true)
                echo \"GUEST_NATIVE_BT_ALIVE=1 pid=\$BT_HAL_PID hci=\$_bth_ok btaudio=\$_bta\"
            else
                BT_HAL_PID=\"\"
                echo 'GUEST_NATIVE_BT_ALIVE=0'
            fi
        fi
        if [ -n \"\$LIGHT_HAL_PID\" ]; then
            if kill -0 \$LIGHT_HAL_PID 2>/dev/null; then
                APEX_ARGS=\"\$APEX_ARGS --no-lights-stub\"
                echo \"GUEST_NATIVE_LIGHTS_ALIVE=1 pid=\$LIGHT_HAL_PID\"
            else
                LIGHT_HAL_PID=\"\"
            fi
        fi
        if [ -n \"\$VIB_HAL_PID\" ]; then
            if kill -0 \$VIB_HAL_PID 2>/dev/null; then
                APEX_ARGS=\"\$APEX_ARGS --no-vibrator-stub\"
                echo \"GUEST_NATIVE_VIBRATOR_ALIVE=1 pid=\$VIB_HAL_PID\"
            else
                VIB_HAL_PID=\"\"
            fi
        fi
        if [ -n \"\$SENSORS_HAL_PID\" ]; then
            if kill -0 \$SENSORS_HAL_PID 2>/dev/null; then
                APEX_ARGS=\"\$APEX_ARGS --no-sensors-stub\"
                echo \"GUEST_NATIVE_SENSORS_ALIVE=1 pid=\$SENSORS_HAL_PID\"
            else
                SENSORS_HAL_PID=\"\"
                echo 'GUEST_NATIVE_SENSORS_ALIVE=0'
            fi
        fi
        [ -n \"\$POWER_APP_PID\" ] && { kill -0 \$POWER_APP_PID 2>/dev/null || POWER_APP_PID=\"\"; }
        if [ -n \"\$GPUSRV_PID\" ]; then
            kill -0 \$GPUSRV_PID 2>/dev/null && echo \"GUEST_GPUSRV_ALIVE=1 pid=\$GPUSRV_PID\" || GPUSRV_PID=\"\"
        fi
        if [ -n \"\$MEDIAEXTRACTOR_PID\" ]; then
            if kill -0 \$MEDIAEXTRACTOR_PID 2>/dev/null; then
                APEX_ARGS=\"\$APEX_ARGS --no-extractor-stub\"
                echo \"GUEST_MEDIAEXTRACTOR_ALIVE=1 pid=\$MEDIAEXTRACTOR_PID\"
            else
                MEDIAEXTRACTOR_PID=\"\"
            fi
        fi

        # Wave 2: oneos-apex-stub (registers INetdagents, ISystemSuspend, IDisplayFeature, ICitSensorService, apexservice, etc.)
        if [ -x /data/oneos_bin/oneos-apex-stub ]; then
            /data/oneos_bin/oneos-apex-stub \$APEX_ARGS > /data/local/tmp/apex_stub.log 2>&1 &
            APEX_PID=\$!
            _apw=0
            while [ \$_apw -lt 25 ]; do
                kill -0 \$APEX_PID 2>/dev/null || break
                _apso=\$(timeout 1 /system/bin/service check apexservice 2>/dev/null || true)
                case \"\$_apso\" in *\": found\"*) break ;; esac
                sleep 0.05
                _apw=\$((_apw + 1))
            done
        fi

        # Wave 3 (parallel): mtkpower, audioserver (--cap-sys-nice), cameraserver
        if [ -x /vendor/bin/hw/vendor.mediatek.hardware.mtkpower-service.mediatek ]; then
            mkdir -p /data/vendor/powerhal 2>/dev/null || true
            chown 1000:1000 /data/vendor/powerhal 2>/dev/null || true
            chmod 0775 /data/vendor/powerhal 2>/dev/null || true
            chcon -Rh u:object_r:mtk_powerhal_data_file:s0 /data/vendor/powerhal 2>/dev/null || true
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:mtk_hal_power:s0 0 1000 1000,1005,1006,1010,1013,1023,3009 /vendor/bin/hw/vendor.mediatek.hardware.mtkpower-service.mediatek &
            POWER_HAL_PID=\$!
        fi
        if [ -n \"\$AUDIO_HAL_PID\" ] && [ -x /system/bin/audioserver ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:audioserver:s0 1041 1005 1000,1005,1006,1007,1013,1026,1031,3001,3002,3007,3010 --cap-sys-nice /system/bin/audioserver &
            AUDIOSRV_PID=\$!
        fi
        if [ -n \"\$CAMHAL_PID\" ] && [ -x /system/bin/cameraserver ]; then
            /data/oneos_bin/oneos-zygote-launcher --run-as u:r:cameraserver:s0 1047 1005 1005,1006,1004,1013 /system/bin/cameraserver &
            CAMSRV_PID=\$!
        fi
        if [ -n \"\$POWER_HAL_PID\" ]; then
            _pw_ok=0
            _pw=0
            while [ \$_pw -lt 25 ]; do
                kill -0 \$POWER_HAL_PID 2>/dev/null || break
                _pso=\$(timeout 1 /system/bin/service check android.hardware.power.IPower/default 2>/dev/null || true)
                case \"\$_pso\" in *\": found\"*) _pw_ok=1; break ;; esac
                sleep 0.12
                _pw=\$((_pw + 1))
            done
            if [ \"\$_pw_ok\" = \"1\" ] && kill -0 \$POWER_HAL_PID 2>/dev/null; then
                echo \"GUEST_NATIVE_POWER_ALIVE=1 pid=\$POWER_HAL_PID (IPower/default registered)\"
            else
                echo 'GUEST_NATIVE_POWER_ALIVE=0 (IPower/default not registered)'
            fi
        fi
        if [ -n \"\$AUDIOSRV_PID\" ]; then
            if kill -0 \$AUDIOSRV_PID 2>/dev/null; then
                _AS_CTX=\$(cat \"/proc/\$AUDIOSRV_PID/attr/current\" 2>/dev/null | tr -d '\0' || echo unknown)
                echo \"GUEST_NATIVE_AUDIO_ALIVE=1 hal=\$AUDIO_HAL_PID srv=\$AUDIOSRV_PID(\$_AS_CTX)\"
            else
                AUDIOSRV_PID=\"\"
                echo 'GUEST_NATIVE_AUDIO_ALIVE=0 (audioserver exited)'
            fi
        fi
        if [ -n \"\$CAMHAL_PID\" ]; then
            kill -0 \$CAMHAL_PID 2>/dev/null && echo \"GUEST_NATIVE_CAMHAL_ALIVE=1 pid=\$CAMHAL_PID\" || echo 'GUEST_NATIVE_CAMHAL_ALIVE=0'
        fi
        if [ -n \"\$CAMSRV_PID\" ]; then
            kill -0 \$CAMSRV_PID 2>/dev/null && echo \"GUEST_NATIVE_CAMSRV_ALIVE=1 pid=\$CAMSRV_PID\" || echo 'GUEST_NATIVE_CAMSRV_ALIVE=0'
        fi
        [ -n \"\$ARTD_PID\" ] && { kill -0 \$ARTD_PID 2>/dev/null && echo \"GUEST_ARTD_ALIVE=1 pid=\$ARTD_PID (auto-respawn)\" || echo 'GUEST_ARTD_ALIVE=0'; }
        stage_ns core_services_ready

    else
        # Guest Mode: launch auxiliary daemons in parallel (no serial fixed sleeps before zygote).
        if [ -x /data/oneos_bin/oneos-prop-sink ]; then
            /data/oneos_bin/oneos-prop-sink > /data/local/tmp/prop_sink.log 2>&1 &
            PROP_PID=\$!
        fi
        if [ -x /system/bin/mediaserver ]; then
            /system/bin/mediaserver > /data/local/tmp/mediaserver.log 2>&1 &
            MEDIASRV_PID=\$!
            APEX_ARGS=\"\$APEX_ARGS --no-media-stub\"
        fi
        if [ -x /system/bin/mediaextractor ]; then
            /system/bin/mediaextractor > /data/local/tmp/mediaextractor.log 2>&1 &
            MEDIAEXTRACTOR_PID=\$!
        fi
        if [ -x /system/bin/mediametrics ]; then
            /system/bin/mediametrics > /data/local/tmp/mediametrics.log 2>&1 &
            MEDIAMETRICS_PID=\$!
        fi
        if [ -x /data/oneos_bin/oneos-audio-hal ]; then
            /data/oneos_bin/oneos-audio-hal > /data/local/tmp/audio_hal_stdout.log 2>&1 &
            AUDIO_BRIDGE_PID=\$!
            APEX_ARGS=\"\$APEX_ARGS --no-audio-stub\"
        fi
        if [ -x /system/bin/idmap2d ]; then
            /system/bin/idmap2d > /data/local/tmp/idmap2d.log 2>&1 &
            IDMAP_PID=\$!
        fi
        if [ -x /apex/com.android.media.swcodec/bin/mediaswcodec ]; then
            /apex/com.android.media.swcodec/bin/mediaswcodec > /data/local/tmp/swcodec.log 2>&1 &
            SWCODEC_PID=\$!
        fi
        if [ -x /vendor/bin/hw/android.hardware.health-service.example ]; then
            /vendor/bin/hw/android.hardware.health-service.example > /data/local/tmp/health.log 2>&1 &
            HEALTH_PID=\$!
        fi
        if [ -x /system/bin/installd ]; then
            /system/bin/installd > /data/local/tmp/installd.log 2>&1 &
            INSTALLD_PID=\$!
        fi
        if [ -x /apex/com.android.art/bin/artd ]; then
            chcon u:object_r:artd_exec:s0 /apex/com.android.art/bin/artd 2>/dev/null || true
            (
                trap 'c=\$(cat /tmp/oneos_artd.pid 2>/dev/null || true); [ -n \"\$c\" ] && kill -TERM \"\$c\" 2>/dev/null || true; exit 0' TERM INT
                while [ ! -f /data/oneos_ipc/guest.stop ]; do
                    /system/bin/runcon u:r:artd:s0 /apex/com.android.art/bin/artd </dev/null >/dev/null 2>&1 &
                    _cpid=\$!
                    echo \"\$_cpid\" > /tmp/oneos_artd.pid
                    wait \"\$_cpid\" 2>/dev/null || true
                    [ -f /data/oneos_ipc/guest.stop ] && break
                    sleep 0.5
                done
            ) &
            ARTD_PID=\$!
        fi
        if [ -x /data/oneos_bin/oneos-camera-provider ] && [ -x /system/bin/cameraserver ]; then
            APEX_ARGS=\"\$APEX_ARGS --no-camera-stub\"
            /data/oneos_bin/oneos-camera-provider --sock /data/oneos_ipc/camera.sock > /data/local/tmp/camera_provider.log 2>&1 &
            CAMPROV_PID=\$!
            (
                _ci=0
                while [ \"\$_ci\" -lt 100 ]; do
                    [ -S /data/oneos_ipc/camera.sock ] && break
                    [ -f /data/oneos_ipc/guest.stop ] && exit 0
                    sleep 0.01
                    _ci=\$((_ci + 1))
                done
                exec /system/bin/cameraserver > /data/local/tmp/cameraserver.log 2>&1
            ) &
            CAMSRV_PID=\$!
        fi
        if [ -x /data/oneos_bin/oneos-net-proxy ] && [ -S /dev/socket/.host_dnsproxyd ] && [ -S /dev/socket/.host_fwmarkd ]; then
            cp -f /data/oneos_bin/oneos-net-proxy /dev/socket/.oneos-net-proxy
            chmod 0755 /dev/socket/.oneos-net-proxy
            chcon u:object_r:netd_exec:s0 /dev/socket/.oneos-net-proxy 2>/dev/null || true
            _NP_BPF_ARG=\"\"
            if [ -d /dev/socket/.host_bpf ]; then
                _NP_BPF_ARG=\"--host-bpf-dir /dev/socket/.host_bpf\"
            fi
            ONEOS_BPF_JOURNAL=/data/oneos_bpf.journal /dev/socket/.oneos-net-proxy --prebind \$_NP_BPF_ARG \\
                --dns-listen /dev/socket/dnsproxyd --dns-upstream /dev/socket/.host_dnsproxyd \\
                --fw-listen /dev/socket/fwmarkd --fw-upstream /dev/socket/.host_fwmarkd \\
                --gate-file /data/oneos_ipc/net.gate \\
                </dev/null >/dev/null 2>&1 &
            NETPROXY_PID=\$!
        fi
        _w=0
        while [ \"\$_w\" -lt 100 ]; do
            if [ -S /dev/socket/property_service ] && [ -S /dev/socket/lmkd ]; then break; fi
            sleep 0.01
            _w=\$((_w + 1))
        done
        if [ -n \"\$NETPROXY_PID\" ]; then
            _w=0
            while [ \"\$_w\" -lt 100 ]; do
                if ! kill -0 \"\$NETPROXY_PID\" 2>/dev/null; then break; fi
                if [ -S /dev/socket/dnsproxyd ] && [ -S /dev/socket/fwmarkd ]; then break; fi
                sleep 0.01
                _w=\$((_w + 1))
            done
            if kill -0 \"\$NETPROXY_PID\" 2>/dev/null && [ -S /dev/socket/dnsproxyd ] && [ -S /dev/socket/fwmarkd ]; then
                _NP_CTX=\$(cat \"/proc/\$NETPROXY_PID/attr/current\" 2>/dev/null | tr -d '\\0' || echo unknown)
                echo \"GUEST_NETPROXY_ALIVE=1 pid=\$NETPROXY_PID ctx=\$_NP_CTX\"
            else
                echo 'GUEST_NETPROXY_ALIVE=0 (falling back to direct host netd sockets)'
                kill -TERM \"\$NETPROXY_PID\" 2>/dev/null || true
                NETPROXY_PID=\"\"
                rm -f /dev/socket/dnsproxyd /dev/socket/fwmarkd 2>/dev/null || true
                touch /dev/socket/dnsproxyd /dev/socket/fwmarkd
                \"\$GBB\" mount --bind /dev/socket/.host_dnsproxyd /dev/socket/dnsproxyd 2>/dev/null || true
                \"\$GBB\" mount --bind /dev/socket/.host_fwmarkd /dev/socket/fwmarkd 2>/dev/null || true
            fi
        fi
        if [ -x /data/oneos_bin/oneos-apex-stub ]; then
            /data/oneos_bin/oneos-apex-stub \$APEX_ARGS > /data/local/tmp/apex_stub.log 2>&1 &
            APEX_PID=\$!
        fi
        if [ -n \"\$AUDIO_BRIDGE_PID\" ] && [ -x /system/bin/audioserver ]; then
            (
                _awi=0
                while [ \"\$_awi\" -lt 100 ]; do
                    _aso=\$(timeout 1 /system/bin/service check android.system.suspend.ISystemSuspend/default 2>/dev/null || true)
                    case \"\$_aso\" in *\": found\"*) break ;; esac
                    [ -f /data/oneos_ipc/guest.stop ] && exit 0
                    sleep 0.02
                    _awi=\$((_awi + 1))
                done
                exec /system/bin/audioserver > /data/local/tmp/audioserver.log 2>&1
            ) &
            AUDIOSRV_PID=\$!
        fi
        _w=0
        _core_ok=0
        while [ \"\$_w\" -lt 100 ]; do
            _all=1
            if [ -n \"\$APEX_PID\" ]; then
                _so=\$(timeout 1 /system/bin/service check apexservice 2>/dev/null || true)
                case \"\$_so\" in *\": found\"*) ;; *) _all=0 ;; esac
            fi
            if [ \"\$_all\" = \"1\" ] && [ -n \"\$INSTALLD_PID\" ]; then
                _so=\$(timeout 1 /system/bin/service check installd 2>/dev/null || true)
                case \"\$_so\" in *\": found\"*) ;; *) _all=0 ;; esac
            fi
            if [ \"\$_all\" = \"1\" ]; then _core_ok=1; break; fi
            sleep 0.04
            _w=\$((_w + 1))
        done
        _prop_ok=0
        [ -S /dev/socket/property_service ] && _prop_ok=1
        _apex_ok=0
        [ -n \"\$APEX_PID\" ] && kill -0 \"\$APEX_PID\" 2>/dev/null && _apex_ok=1
        _inst_ok=0
        [ -n \"\$INSTALLD_PID\" ] && kill -0 \"\$INSTALLD_PID\" 2>/dev/null && _inst_ok=1
        echo \"GUEST_CORE_SERVICES_READY=\$_core_ok prop=\$_prop_ok apex=\$_apex_ok installd=\$_inst_ok\"
        stage_ns core_services_ready
    fi

    # Clear stale PackageWatchdog/RescueParty counters inside isolated guest /data
    rm -f /data/system/package-watchdog.xml /data/system/rescue* 2>/dev/null || true

    # 5. Launch isolated guest zygote + system_server (fast 250ms ready polling)
    ZYG_PID=\"\"
    if [ -x /data/oneos_bin/oneos-zygote-launcher ]; then
        echo '=== GUEST ISOLATED ZYGOTE + SYSTEM_SERVER (max 210s) ==='
        /data/oneos_bin/oneos-zygote-launcher > /data/local/tmp/zygote.log 2>&1 &
        ZYG_PID=\$!
        stage_ns zygote_started
        _start_s=\$(date +%s 2>/dev/null || echo 0)
        _iter=0
        _launch_done=0
        _resumed=0
        _last_log_s=-10
        while :; do
            sleep 0.25
            _iter=\$((_iter + 1))
            _now_s=\$(date +%s 2>/dev/null || echo 0)
            _elapsed=\$((_now_s - _start_s))
            if ! kill -0 \$ZYG_PID 2>/dev/null; then
                echo \"zygote64 exited early (\${_elapsed}s)\"
                break
            fi
            if [ \$((_elapsed - _last_log_s)) -ge 3 ]; then
                _last_log_s=\$_elapsed
                _svcc=\$(timeout 1 /system/bin/service list 2>/dev/null | wc -l || echo 0)
                echo \"[\${_elapsed}s] zygote alive services=\$_svcc launch_done=\$_launch_done\"
            fi
            if [ \"\$_launch_done\" = \"0\" ]; then
                SS_LINE=\$(ps -o pid,ppid,args -A 2>/dev/null | awk -v z=\"\$ZYG_PID\" '\$2==z {print \$1\":\"\$3}' | tr '\\n' ' ')
                case \"\$SS_LINE\" in
                    *launcher*|*Launcher*|*trebuchet*|*Trebuchet*)
                        echo \"[\${_elapsed}s] Launcher process seen — bringing HOME to front...\"
                    if [ ! -f /data/system/.oneos_provisioned_v1 ]; then
                        timeout 3 /system/bin/settings put global device_provisioned 1 2>/dev/null || true
                        timeout 3 /system/bin/settings put secure user_setup_complete 1 2>/dev/null || true
                        timeout 3 /system/bin/settings put system screen_off_timeout 600000 2>/dev/null || true
                        timeout 2 /system/bin/settings put system peak_refresh_rate \"\${ONEOS_REFRESH_HZ}.0\" 2>/dev/null || true
                        timeout 2 /system/bin/settings put system min_refresh_rate \"\${ONEOS_REFRESH_HZ}.0\" 2>/dev/null || true
                        timeout 2 /system/bin/settings put system user_refresh_rate \"\$ONEOS_REFRESH_HZ\" 2>/dev/null || true
                        case \"\$HOST_WIN_ANIM\" in [0-9]*) timeout 2 /system/bin/settings put global window_animation_scale \"\$HOST_WIN_ANIM\" 2>/dev/null || true ;; esac
                        case \"\$HOST_TRANS_ANIM\" in [0-9]*) timeout 2 /system/bin/settings put global transition_animation_scale \"\$HOST_TRANS_ANIM\" 2>/dev/null || true ;; esac
                        case \"\$HOST_ANIM_DUR\" in [0-9]*) timeout 2 /system/bin/settings put global animator_duration_scale \"\$HOST_ANIM_DUR\" 2>/dev/null || true ;; esac
                        if [ \"\$NATIVE_MODE\" != \"1\" ]; then
                            timeout 3 /system/bin/settings put global bluetooth_on 0 >/dev/null 2>&1 || true
                            timeout 3 /system/bin/settings put global ble_scan_always_enabled 0 >/dev/null 2>&1 || true
                        fi
                        timeout 3 /system/bin/pm disable-user --user 0 com.google.android.setupwizard >/dev/null 2>&1 || true
                        timeout 3 /system/bin/pm disable-user --user 0 org.lineageos.setupwizard >/dev/null 2>&1 || true
                        timeout 3 /system/bin/pm disable-user --user 0 com.coloros.bootreg >/dev/null 2>&1 || true
                        timeout 3 /system/bin/pm disable-user --user 0 com.oplus.bootreg >/dev/null 2>&1 || true
                        timeout 3 /system/bin/pm disable-user --user 0 com.android.provision >/dev/null 2>&1 || true
                        timeout 3 /system/bin/pm disable-user --user 0 com.google.android.as >/dev/null 2>&1 || true
                        timeout 3 /system/bin/pm disable-user --user 0 com.google.android.euicc >/dev/null 2>&1 || true
                        timeout 3 /system/bin/pm disable --user 0 com.oplus.battery/com.oplus.storage.StorageMonitorDialogService >/dev/null 2>&1 || true
                    fi
                        timeout 3 /system/bin/svc power stayon true 2>/dev/null || true
                        timeout 3 /system/bin/locksettings set-disabled true 2>/dev/null || true
                        timeout 3 /system/bin/input keyevent 224 2>/dev/null || true
                        timeout 3 /system/bin/wm dismiss-keyguard 2>/dev/null || true
                        _am_out=\$(timeout 8 /system/bin/am start -W -a android.intent.action.MAIN -c android.intent.category.HOME 2>&1 || true)
                        printf '%s\\n' \"\$_am_out\"
                        _launch_done=1
                        _resumed=0
                        if [ \"\$NATIVE_MODE\" = \"1\" ]; then
                            case \"\$_am_out\" in
                                *\"Status: ok\"*)
                                    _resumed=1
                                    echo \"[\${_elapsed}s] Launcher resumed via am -W — signaling guest.ready\"
                                    break
                                    ;;
                            esac
                        fi
                        ;;
                esac
                if [ \"\$_launch_done\" = \"0\" ] && [ \"\$_elapsed\" -ge 150 ]; then
                    case \"\$SS_LINE\" in
                        *systemui*)
                            echo \"[\${_elapsed}s] Fallback trigger: launching HOME...\"
                            if [ ! -f /data/system/.oneos_provisioned_v1 ]; then
                                timeout 3 /system/bin/settings put global device_provisioned 1 2>/dev/null || true
                                timeout 3 /system/bin/settings put secure user_setup_complete 1 2>/dev/null || true
                            fi
                            timeout 3 /system/bin/svc power stayon true 2>/dev/null || true
                            timeout 3 /system/bin/locksettings set-disabled true 2>/dev/null || true
                            timeout 3 /system/bin/input keyevent 224 2>/dev/null || true
                            timeout 3 /system/bin/wm dismiss-keyguard 2>/dev/null || true
                            timeout 8 /system/bin/am start -W -a android.intent.action.MAIN -c android.intent.category.HOME 2>/dev/null || true
                            _launch_done=1
                            _resumed=0
                            ;;
                    esac
                fi
            else
                _ract=\$(timeout 1 /system/bin/dumpsys activity activities 2>/dev/null | grep -m1 -E 'ResumedActivity: .*(launcher|Launcher|trebuchet|Trebuchet)' || true)
                if [ -n \"\$_ract\" ]; then
                    _resumed=1
                fi
                if [ \"\$_resumed\" = \"1\" ]; then
                    if [ \"\$ONEOS_EXPECT_PRESENTER\" = \"1\" ]; then
                        _fi=0
                        while [ \"\$_fi\" -lt 100 ] && [ ! -f /data/oneos_ipc/frame.sock.shown ]; do
                            kill -0 \"\$ZYG_PID\" 2>/dev/null || break
                            sleep 0.02
                            _fi=\$((_fi + 1))
                        done
                    fi
                    _frame_ok=0
                    [ -f /data/oneos_ipc/frame.sock.shown ] && _frame_ok=1
                    echo \"[\${_elapsed}s] Launcher resumed frame=\$_frame_ok — signaling guest.ready\"
                    break
                fi
            fi
            if [ \"\$_elapsed\" -ge 210 ]; then
                echo \"timeout waiting for launcher (\${_elapsed}s)\"
                break
            fi
        done
        stage_ns guest_ui_ready
        if [ -n \"\$IPC_DIR\" ] && [ -d /data/oneos_ipc ]; then
            if ! kill -0 \$ZYG_PID 2>/dev/null; then
                echo 'GUEST_BOOT_FAILED=zygote_exited_early'
                touch /data/oneos_ipc/guest.failed
            else
                echo '=== ONEOS-17T v2 ZERO-COPY 120Hz DMA-BUF & MULTI-TOUCH BRIDGE ACTIVE ==='
                if [ ! -f /data/system/.oneos_provisioned_v2 ]; then
                    if [ \"\$NATIVE_MODE\" != \"1\" ]; then
                        timeout 3 /system/bin/settings put global bluetooth_on 0 >/dev/null 2>&1 || true
                        timeout 3 /system/bin/settings put global ble_scan_always_enabled 0 >/dev/null 2>&1 || true
                    fi
                    timeout 3 /system/bin/settings put global captive_portal_mode 0 >/dev/null 2>&1 || true
                    timeout 2 /system/bin/settings put global adb_enabled 0 >/dev/null 2>&1 || true
                    timeout 3 /system/bin/pm disable-user --user 0 com.android.nfc >/dev/null 2>&1 || true
                    timeout 4 /system/bin/pm uninstall --user 0 com.android.phone >/dev/null 2>&1 || true
                    timeout 3 /system/bin/pm disable-user --user 0 org.lineageos.audiofx >/dev/null 2>&1 || true
                    case \"\$HOST_SOC\" in
                        mt*)
                            timeout 3 /system/bin/pm disable-user --user 0 com.qti.qcc >/dev/null 2>&1 || true
                            timeout 3 /system/bin/pm disable-user --user 0 com.qualcomm.qti.poweroffalarm >/dev/null 2>&1 || true
                            ;;
                    esac
                    for cperm in android.permission.CAMERA android.permission.RECORD_AUDIO android.permission.READ_MEDIA_IMAGES android.permission.READ_MEDIA_VIDEO android.permission.WRITE_EXTERNAL_STORAGE android.permission.READ_EXTERNAL_STORAGE; do
                        timeout 2 /system/bin/pm grant com.android.camera2 \"\$cperm\" >/dev/null 2>&1 || true
                    done
                    timeout 2 /system/bin/appops set com.android.camera2 LEGACY_STORAGE allow >/dev/null 2>&1 || true
                    timeout 2 /system/bin/appops set com.android.camera2 MANAGE_EXTERNAL_STORAGE allow >/dev/null 2>&1 || true
                    touch /data/system/.oneos_provisioned_v1 /data/system/.oneos_provisioned_v2 2>/dev/null || true
                    chmod 0644 /data/system/.oneos_provisioned_v1 /data/system/.oneos_provisioned_v2 2>/dev/null || true
                    echo 'GUEST_PROVISIONED_ONCE=1 marker=/data/system/.oneos_provisioned_v2'
                else
                    echo 'GUEST_PROVISIONED_ONCE=0 marker_present=1'
                fi
                # Signal readiness immediately on Launcher resumed + frame available.
                touch /data/oneos_ipc/guest.ready
                stage_ns guest_ready_signaled
                # Deferred non-critical bring-up strictly after guest.ready:
                (
                    if [ -z \"\$BT_HAL_PID\" ]; then
                        timeout 3 /system/bin/svc bluetooth disable >/dev/null 2>&1 || true
                    fi
                    timeout 4 /system/bin/sm mount 'emulated;0' >/dev/null 2>&1 || true
                    if [ ! -f /data/.oneos_relabel_v2 ]; then
                        chmod -R 0777 /data/media /storage/emulated/0 2>/dev/null || true
                        chcon -R u:object_r:media_rw_data_file:s0 /data/media 2>/dev/null || true
                    fi
                    if [ ! -f /data/system/.oneos_launcher_opt_v1 ]; then
                        (
                            sleep 5
                            for _lpkg in com.google.android.apps.nexuslauncher com.android.launcher3 org.lineageos.trebuchet; do
                                if /system/bin/pm path \"\$_lpkg\" >/dev/null 2>&1; then
                                    timeout 45 /system/bin/cmd package compile -m speed-profile \"\$_lpkg\" >/dev/null 2>&1 || true
                                fi
                            done
                            touch /data/system/.oneos_launcher_opt_v1 2>/dev/null || true
                        ) &
                    fi
                    if [ -f /data/oneos_bin/oneos-qs-tiles.apk ]; then
                        timeout 2 /system/bin/settings put global restricted_networking_mode 0 >/dev/null 2>&1 || true
                        _qs_uid=\$(awk '/^com\\.oneos\\.qstiles /{print \$2; exit}' /data/system/packages.list 2>/dev/null || true)
                        if [ -n \"\$_qs_uid\" ] && timeout 3 /system/bin/dumpsys netpolicy 2>/dev/null | grep -q \"UID=\$_qs_uid policy=.*REJECT_ALL\"; then
                            timeout 5 /system/bin/pm uninstall com.oneos.qstiles >/dev/null 2>&1 || true
                            rm -f /data/system/.oneos_qstiles_v1 2>/dev/null || true
                            echo 'GUEST_QSTILES_RESET_NETPOLICY=1'
                        fi
                        _qs_want=\"\${HELPER_HOST_VER:-v1}\"
                        _qs_cur=\"\"
                        [ -f /data/system/.oneos_qstiles_v1 ] && IFS= read -r _qs_cur < /data/system/.oneos_qstiles_v1 2>/dev/null || _qs_cur=\"\"
                        if [ \"\$_qs_cur\" != \"\$_qs_want\" ] || ! timeout 3 /system/bin/pm path com.oneos.qstiles >/dev/null 2>&1; then
                            if timeout 20 /system/bin/pm install -r -g /data/oneos_bin/oneos-qs-tiles.apk >/dev/null 2>&1; then
                                timeout 3 /system/bin/pm grant com.oneos.qstiles android.permission.WRITE_SECURE_SETTINGS >/dev/null 2>&1 || true
                                printf '%s\\n' \"\$_qs_want\" > /data/system/.oneos_qstiles_v1 2>/dev/null || true
                                echo 'GUEST_QSTILES_INSTALLED=1'
                            else
                                echo 'GUEST_QSTILES_INSTALLED=0'
                            fi
                        fi
                        _qs_sb_w=0
                        while [ \"\$_qs_sb_w\" -lt 25 ]; do
                            _sbso=\$(timeout 1 /system/bin/service check statusbar 2>/dev/null || true)
                            case \"\$_sbso\" in *\": found\"*) break ;; esac
                            sleep 0.2
                            _qs_sb_w=\$((_qs_sb_w + 1))
                        done
                        _cur_tiles=\$(timeout 3 /system/bin/settings get secure sysui_qs_tiles 2>/dev/null || true)
                        case \"\$_cur_tiles\" in
                            *\"com.oneos.qstiles/.WifiTileService\"*) ;;
                            *)
                                timeout 3 /system/bin/cmd statusbar add-tile com.oneos.qstiles/.MobileDataTileService >/dev/null 2>&1 || true
                                timeout 3 /system/bin/cmd statusbar add-tile com.oneos.qstiles/.WifiTileService >/dev/null 2>&1 || true
                                timeout 3 /system/bin/cmd statusbar remove-tile cell >/dev/null 2>&1 || true
                                timeout 3 /system/bin/cmd statusbar remove-tile internet >/dev/null 2>&1 || true
                                sleep 0.3
                                echo 'GUEST_QS_TILES_UPDATED=1'
                                ;;
                        esac
                        _cur_tiles=\$(timeout 3 /system/bin/settings get secure sysui_qs_tiles 2>/dev/null || true)
                        case \"\$_cur_tiles\" in
                            cell|cell,*|*,cell|*,cell,*|internet|internet,*|*,internet|*,internet,*)
                                _cleaned=\$(printf '%s' \"\$_cur_tiles\" | \"\$GBB\" awk -F, '{
                                    out=\"\"
                                    for (i=1; i<=NF; i++) {
                                        t=\$i
                                        if (t==\"\" || t==\"null\" || t==\"cell\" || t==\"internet\") continue
                                        out = (out==\"\" ? t : out \",\" t)
                                    }
                                    print out
                                }')
                                if [ -n \"\$_cleaned\" ]; then
                                    timeout 3 /system/bin/cmd statusbar set-tiles \"\$_cleaned\" >/dev/null 2>&1 || true
                                    echo 'GUEST_QS_DEAD_CELL_REMOVED=1'
                                fi
                                ;;
                        esac
                    fi
                    if [ \"\$NATIVE_MODE\" = \"1\" ]; then
                        pin_guest_perf \"\$SF_PID\"
                        pin_guest_perf \"\$HC3_PID\"
                        pin_guest_perf \"\$PQ_PID\"
                        pin_guest_perf \"\$MMLPQ_PID\"
                        if [ \"\$ONEOS_REFRESH_HZ\" -ge 90 ] 2>/dev/null; then
                            timeout 2 /system/bin/settings put system min_refresh_rate 60.0 2>/dev/null || true
                            timeout 2 /system/bin/settings put system peak_refresh_rate 60.0 2>/dev/null || true
                            sleep 0.35
                            timeout 2 /system/bin/settings put system peak_refresh_rate \"\${ONEOS_REFRESH_HZ}.0\" 2>/dev/null || true
                            timeout 2 /system/bin/settings put system min_refresh_rate \"\${ONEOS_REFRESH_HZ}.0\" 2>/dev/null || true
                            timeout 2 /system/bin/settings put system user_refresh_rate \"\$ONEOS_REFRESH_HZ\" 2>/dev/null || true
                            sleep 0.2
                            echo \"GUEST_NATIVE_RR_SYNC=OK target=\${ONEOS_REFRESH_HZ}Hz\"
                        fi
                        _RR_INFO=\$(timeout 3 /system/bin/dumpsys display 2>/dev/null | grep -m1 'renderFrameRate' | sed -E 's/.*(mode [0-9]+, renderFrameRate [0-9.]+).*/\\1/' || true)
                        _SENS_CNT=\$(timeout 3 /system/bin/dumpsys sensorservice 2>/dev/null | grep -m1 'Total ' || true)
                        _AF_LINE=\$(timeout 3 /system/bin/dumpsys media.audio_flinger 2>/dev/null | grep -m1 -E 'Output thread|Hardware status' || true)
                        echo \"GUEST_NATIVE_TELEMETRY display=[\$_RR_INFO] sensors=[\$_SENS_CNT] audio=[\$_AF_LINE]\"
                    fi
                ) &
                NETAG_PID=\"\"
                if [ -f /data/oneos_bin/oneos-net-agent.dex ]; then
                    CLASSPATH=/data/oneos_bin/oneos-net-agent.dex /system/bin/app_process64 /system/bin OneosNetAgent > /data/local/tmp/net_agent.log 2>&1 &
                    NETAG_PID=\$!
                fi
                INJ_PID=\"\"
                if [ \"\$NATIVE_MODE\" != \"1\" ] && [ -x /data/oneos_bin/oneos-input-injector ]; then
                    /data/oneos_bin/oneos-input-injector --sock /data/oneos_ipc/touch.sock --media-sock /data/oneos_ipc/media.sock > /data/local/tmp/input_injector.log 2>&1 &
                    INJ_PID=\$!
                fi
                timeout 2 /system/bin/input keyevent 224 >/dev/null 2>&1 || true

                while [ ! -f /data/oneos_ipc/guest.stop ] && kill -0 \$ZYG_PID 2>/dev/null; do
                    if [ -f /data/oneos_ipc/guest.nudge ]; then
                        rm -f /data/oneos_ipc/guest.nudge 2>/dev/null || true
                        timeout 2 /system/bin/input keyevent 224 >/dev/null 2>&1 || true
                    fi
                    sleep 1
                done
                [ -n \"\$INJ_PID\" ] && kill -TERM \"\$INJ_PID\" 2>/dev/null || true
                [ -n \"\$NETAG_PID\" ] && kill -TERM \"\$NETAG_PID\" 2>/dev/null || true
                echo '=== ONEOS-17T v2 LIVE BRIDGE STOPPED CLEANLY ==='
            fi
        fi

        if [ -z \"\$IPC_DIR\" ]; then
            echo '=== GUEST SF DUMP + VIRTUAL SCREENCAP PROBE ==='
            timeout 4 /system/bin/dumpsys SurfaceFlinger > /data/local/tmp/sf_dump.txt 2>/dev/null || true
            if timeout 15 /system/bin/screencap -p /data/local/tmp/guest_virtual.png 2>/data/local/tmp/screencap.err; then
                ls -lh /data/local/tmp/guest_virtual.png
            else
                cat /data/local/tmp/screencap.err 2>/dev/null | head -n 5 || true
            fi
            PNG_BYTES=\$(wc -c < /data/local/tmp/guest_virtual.png 2>/dev/null || echo 0)
            echo \"VIRTUAL_PNG_BYTES=\$PNG_BYTES\"
            echo '=== GUEST USER & TOP ACTIVITY ==='
            timeout 3 /system/bin/dumpsys user 2>/dev/null | grep -E 'UserInfo|State:|mUnlocked' | head -n 10 || true
            timeout 3 /system/bin/dumpsys activity activities 2>/dev/null | grep -E 'ResumedActivity|mFocusedApp|FallbackHome|Launcher' | head -n 12 || true
            kill -0 \$ZYG_PID 2>/dev/null && echo \"GUEST_ZYGOTE_ALIVE=1 pid=\$ZYG_PID\" || echo 'GUEST_ZYGOTE_ALIVE=0'
            SS_PID=\$(ps -o pid,ppid -A 2>/dev/null | awk -v z=\"\$ZYG_PID\" '\$2==z {print \$1; exit}')
            if [ -n \"\$SS_PID\" ]; then
                echo \"=== ISOLATED CHILD (pid=\$SS_PID) LOGCAT (tail 30) ===\"
                timeout 4 /system/bin/logcat -d -t 300 --pid=\$SS_PID 2>&1 | tail -n 30 || true
            else
                echo '=== ISOLATED SYSTEM_SERVER CRASH LOGCAT (tail 50) ==='
                timeout 4 /system/bin/logcat -b all -d -t 600 2>&1 | grep -E 'FATAL|AndroidRuntime|SystemServer|E System|E Zygote|Caused by:|at com\.android\.server|at android\.' | tail -n 50 || true
            fi
        fi
    fi

    if [ -z \"\$IPC_DIR\" ]; then
        echo '=== ISOLATED SERVICE LIST (top 50) ==='
        timeout 3 /system/bin/service list 2>&1 | head -n 50 || true
        echo '=== ISOLATED SF DISPLAYS ==='
        timeout 3 /system/bin/dumpsys SurfaceFlinger --display-id 2>&1 | head -n 10 || true
    fi

    # Clean group kill of zygote + forked system_server, then SF/HC3/Alloc/SM
    if [ -n \"\$ZYG_PID\" ]; then
        kill -TERM -\"\$ZYG_PID\" 2>/dev/null || kill -TERM \"\$ZYG_PID\" 2>/dev/null || true
        sleep 0.5
        kill -KILL -\"\$ZYG_PID\" 2>/dev/null || kill -KILL \"\$ZYG_PID\" 2>/dev/null || true
        wait \"\$ZYG_PID\" 2>/dev/null || true
    fi
    kill -TERM \$SF_PID 2>/dev/null || true
    [ -n \"\$INSTALLD_PID\" ] && kill -TERM \$INSTALLD_PID 2>/dev/null || true
    [ -n \"\$ARTD_PID\" ] && kill -TERM \$ARTD_PID 2>/dev/null || true
    _ARTD_CHILD=\$(cat /tmp/oneos_artd.pid 2>/dev/null || true)
    [ -n \"\$_ARTD_CHILD\" ] && kill -TERM \"\$_ARTD_CHILD\" 2>/dev/null || true
    [ -n \"\$IDMAP_PID\" ] && kill -TERM \$IDMAP_PID 2>/dev/null || true
    [ -n \"\$SWCODEC_PID\" ] && kill -TERM \$SWCODEC_PID 2>/dev/null || true
    [ -n \"\$CAMSRV_PID\" ] && kill -TERM \$CAMSRV_PID 2>/dev/null || true
    [ -n \"\$CAMHAL_PID\" ] && kill -TERM \$CAMHAL_PID 2>/dev/null || true
    [ -n \"\$CAMPROV_PID\" ] && kill -TERM \$CAMPROV_PID 2>/dev/null || true
    [ -n \"\$PROP_PID\" ] && kill -TERM \$PROP_PID 2>/dev/null || true
    [ -n \"\$NETPROXY_PID\" ] && kill -TERM \$NETPROXY_PID 2>/dev/null || true
    [ -n \"\$APEX_PID\" ] && kill -TERM \$APEX_PID 2>/dev/null || true
    [ -n \"\$HEALTH_PID\" ] && kill -TERM \$HEALTH_PID 2>/dev/null || true
    [ -n \"\$AUDIOSRV_PID\" ] && kill -TERM \$AUDIOSRV_PID 2>/dev/null || true
    [ -n \"\$AUDIO_BRIDGE_PID\" ] && kill -TERM \$AUDIO_BRIDGE_PID 2>/dev/null || true
    [ -n \"\$MEDIASRV_PID\" ] && kill -TERM \$MEDIASRV_PID 2>/dev/null || true
    [ -n \"\$MEDIAEXTRACTOR_PID\" ] && kill -TERM \$MEDIAEXTRACTOR_PID 2>/dev/null || true
    [ -n \"\$MEDIAMETRICS_PID\" ] && kill -TERM \$MEDIAMETRICS_PID 2>/dev/null || true
    [ -n \"\$GPUSRV_PID\" ] && kill -TERM \$GPUSRV_PID 2>/dev/null || true
    [ -n \"\$AUDIO_HAL_PID\" ] && kill -TERM \$AUDIO_HAL_PID 2>/dev/null || true
    [ -n \"\$BT_HAL_PID\" ] && kill -TERM \$BT_HAL_PID 2>/dev/null || true
    [ -n \"\$LIGHT_HAL_PID\" ] && kill -TERM \$LIGHT_HAL_PID 2>/dev/null || true
    [ -n \"\$VIB_HAL_PID\" ] && kill -TERM \$VIB_HAL_PID 2>/dev/null || true
    [ -n \"\$SENSORS_HAL_PID\" ] && kill -TERM \$SENSORS_HAL_PID 2>/dev/null || true
    [ -n \"\$POWER_HAL_PID\" ] && kill -TERM \$POWER_HAL_PID 2>/dev/null || true
    [ -n \"\$POWER_APP_PID\" ] && kill -TERM \$POWER_APP_PID 2>/dev/null || true
    [ -n \"\$HC3_PID\" ] && kill -TERM \$HC3_PID 2>/dev/null || true
    [ -n \"\$PQ_PID\" ] && kill -TERM \$PQ_PID 2>/dev/null || true
    [ -n \"\$MMLPQ_PID\" ] && kill -TERM \$MMLPQ_PID 2>/dev/null || true
    [ -n \"\$ALLOC_PID\" ] && kill -TERM \$ALLOC_PID 2>/dev/null || true
    sleep 0.3
    kill -KILL \$SF_PID 2>/dev/null || true
    [ -n \"\$AUDIOSRV_PID\" ] && kill -KILL \$AUDIOSRV_PID 2>/dev/null || true
    [ -n \"\$AUDIO_BRIDGE_PID\" ] && kill -KILL \$AUDIO_BRIDGE_PID 2>/dev/null || true
    [ -n \"\$MEDIASRV_PID\" ] && kill -KILL \$MEDIASRV_PID 2>/dev/null || true
    [ -n \"\$MEDIAEXTRACTOR_PID\" ] && kill -KILL \$MEDIAEXTRACTOR_PID 2>/dev/null || true
    [ -n \"\$MEDIAMETRICS_PID\" ] && kill -KILL \$MEDIAMETRICS_PID 2>/dev/null || true
    [ -n \"\$GPUSRV_PID\" ] && kill -KILL \$GPUSRV_PID 2>/dev/null || true
    [ -n \"\$AUDIO_HAL_PID\" ] && kill -KILL \$AUDIO_HAL_PID 2>/dev/null || true
    [ -n \"\$BT_HAL_PID\" ] && kill -KILL \$BT_HAL_PID 2>/dev/null || true
    [ -n \"\$LIGHT_HAL_PID\" ] && kill -KILL \$LIGHT_HAL_PID 2>/dev/null || true
    [ -n \"\$VIB_HAL_PID\" ] && kill -KILL \$VIB_HAL_PID 2>/dev/null || true
    [ -n \"\$SENSORS_HAL_PID\" ] && kill -KILL \$SENSORS_HAL_PID 2>/dev/null || true
    [ -n \"\$POWER_HAL_PID\" ] && kill -KILL \$POWER_HAL_PID 2>/dev/null || true
    [ -n \"\$POWER_APP_PID\" ] && kill -KILL \$POWER_APP_PID 2>/dev/null || true
    [ -n \"\$PQ_PID\" ] && kill -KILL \$PQ_PID 2>/dev/null || true
    [ -n \"\$MMLPQ_PID\" ] && kill -KILL \$MMLPQ_PID 2>/dev/null || true
    [ -n \"\$INSTALLD_PID\" ] && kill -KILL \$INSTALLD_PID 2>/dev/null || true
    [ -n \"\$ARTD_PID\" ] && kill -KILL \$ARTD_PID 2>/dev/null || true
    [ -n \"\$_ARTD_CHILD\" ] && kill -KILL \"\$_ARTD_CHILD\" 2>/dev/null || true
    [ -n \"\$IDMAP_PID\" ] && kill -KILL \$IDMAP_PID 2>/dev/null || true
    [ -n \"\$SWCODEC_PID\" ] && kill -KILL \$SWCODEC_PID 2>/dev/null || true
    [ -n \"\$CAMSRV_PID\" ] && kill -KILL \$CAMSRV_PID 2>/dev/null || true
    [ -n \"\$CAMHAL_PID\" ] && kill -KILL \$CAMHAL_PID 2>/dev/null || true
    [ -n \"\$CAMPROV_PID\" ] && kill -KILL \$CAMPROV_PID 2>/dev/null || true
    [ -n \"\$PROP_PID\" ] && kill -KILL \$PROP_PID 2>/dev/null || true
    [ -n \"\$NETPROXY_PID\" ] && kill -KILL \$NETPROXY_PID 2>/dev/null || true
    [ -n \"\$APEX_PID\" ] && kill -KILL \$APEX_PID 2>/dev/null || true
    [ -n \"\$HEALTH_PID\" ] && kill -KILL \$HEALTH_PID 2>/dev/null || true
    [ -n \"\$HC3_PID\" ] && kill -KILL \$HC3_PID 2>/dev/null || true
    [ -n \"\$ALLOC_PID\" ] && kill -KILL \$ALLOC_PID 2>/dev/null || true
    wait \$SF_PID 2>/dev/null || true
    [ -n \"\$INSTALLD_PID\" ] && wait \$INSTALLD_PID 2>/dev/null || true
    [ -n \"\$ARTD_PID\" ] && wait \$ARTD_PID 2>/dev/null || true
    [ -n \"\$IDMAP_PID\" ] && wait \$IDMAP_PID 2>/dev/null || true
    [ -n \"\$SWCODEC_PID\" ] && wait \$SWCODEC_PID 2>/dev/null || true
    [ -n \"\$CAMSRV_PID\" ] && wait \$CAMSRV_PID 2>/dev/null || true
    [ -n \"\$CAMHAL_PID\" ] && wait \$CAMHAL_PID 2>/dev/null || true
    [ -n \"\$CAMPROV_PID\" ] && wait \$CAMPROV_PID 2>/dev/null || true
    [ -n \"\$PROP_PID\" ] && wait \$PROP_PID 2>/dev/null || true
    [ -n \"\$NETPROXY_PID\" ] && wait \$NETPROXY_PID 2>/dev/null || true
    [ -n \"\$APEX_PID\" ] && wait \$APEX_PID 2>/dev/null || true
    [ -n \"\$HEALTH_PID\" ] && wait \$HEALTH_PID 2>/dev/null || true
    [ -n \"\$HC3_PID\" ] && wait \$HC3_PID 2>/dev/null || true
    [ -n \"\$ALLOC_PID\" ] && wait \$ALLOC_PID 2>/dev/null || true
    [ -n \"\$AUDIOSRV_PID\" ] && wait \$AUDIOSRV_PID 2>/dev/null || true
    [ -n \"\$AUDIO_HAL_PID\" ] && wait \$AUDIO_HAL_PID 2>/dev/null || true
    [ -n \"\$BT_HAL_PID\" ] && wait \$BT_HAL_PID 2>/dev/null || true
    [ -n \"\$LIGHT_HAL_PID\" ] && wait \$LIGHT_HAL_PID 2>/dev/null || true
    [ -n \"\$VIB_HAL_PID\" ] && wait \$VIB_HAL_PID 2>/dev/null || true
    [ -n \"\$SENSORS_HAL_PID\" ] && wait \$SENSORS_HAL_PID 2>/dev/null || true
    [ -n \"\$POWER_HAL_PID\" ] && wait \$POWER_HAL_PID 2>/dev/null || true
    [ -n \"\$POWER_APP_PID\" ] && wait \$POWER_APP_PID 2>/dev/null || true
    [ -n \"\$PQ_PID\" ] && wait \$PQ_PID 2>/dev/null || true
    [ -n \"\$MMLPQ_PID\" ] && wait \$MMLPQ_PID 2>/dev/null || true
    [ -n \"\$GPUSRV_PID\" ] && wait \$GPUSRV_PID 2>/dev/null || true
    [ -n \"\$MEDIAEXTRACTOR_PID\" ] && wait \$MEDIAEXTRACTOR_PID 2>/dev/null || true

    kill -TERM \$SM_PID 2>/dev/null || true
    sleep 0.3
    kill -KILL \$SM_PID 2>/dev/null || true
    wait \$SM_PID 2>/dev/null || true
    echo '=== GUEST CONTAINER EXITED CLEANLY ==='
" 2>&1 | tee -a "$LOG"
RC=$?
set -e
exit $RC
