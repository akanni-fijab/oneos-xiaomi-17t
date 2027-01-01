#!/system/bin/sh
# Prepares a read-only loop-mounted guest system image, isolated guest /data,
# and guest-specific APEX payload overlays strictly inside
# /data/adb/oneos-mi/guests/<guest>/.
# Supports Android 16 (SDK 36) AND Android 17+ (SDK 37/38) guests on HyperOS 4 (SDK 37) host.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
GUEST="${ONEOS_GUEST:-aosp17}"
case "$GUEST" in
    ''|*[!A-Za-z0-9_-]*) echo "ERROR: invalid guest id: $GUEST" >&2; exit 2 ;;
esac
[ "${#GUEST}" -le 32 ] || { echo "ERROR: guest id too long" >&2; exit 2; }
GDIR="$BASE/guests/$GUEST"
IMG="$GDIR/system.img"
ROOTFS="$GDIR/rootfs"
GDATA="$GDIR/data"
GAPEX="$GDIR/apex"
LOOPS_FILE="$BASE/run/guest.loops"

if [ "${ONEOS_PREFLIGHT_OK:-0}" != "1" ]; then
    /system/bin/sh "$BASE/bin/preflight.sh"
fi

no_symlink() {
    _p="$1"
    [ ! -L "$_p" ] || { echo "ERROR: symlink forbidden at $_p" >&2; exit 3; }
}

check_not_sparse() {
    _img="$1"
    # Android sparse image magic is 3a ff 26 ed (little-endian 0xed26ff3a)
    _magic=$("$BB" od -An -tx1 -N4 "$_img" 2>/dev/null | tr -d ' \n')
    if [ "$_magic" = "3aff26ed" ]; then
        echo "ERROR: $_img is an Android sparse image (magic 0xed26ff3a)." >&2
        echo "       Convert to raw ext4/erofs first using: simg2img system.img system.raw.img" >&2
        exit 11
    fi
}

mount_ro_img() {
    _img="$1"
    _mnt="$2"
    if awk -v p="$_mnt" '$5 == p' /proc/self/mountinfo | grep -q .; then
        return 0
    fi
    check_not_sparse "$_img"
    # CRITICAL (SELinux Enforcing): kernel loop kworker (u:r:kernel:s0) is denied read on adb_data_file;
    # label loop-backed image as ksu_file (fallback: system_file) before losetup!
    chcon u:object_r:ksu_file:s0 "$_img" 2>/dev/null || chcon u:object_r:system_file:s0 "$_img" 2>/dev/null || true
    _loop=$("$BB" losetup -f)
    "$BB" losetup -r "$_loop" "$_img"
    echo "$_loop" >> "$LOOPS_FILE"
    if ! "$BB" mount -t ext4 -o ro "$_loop" "$_mnt" 2>/dev/null; then
        if ! "$BB" mount -t erofs -o ro "$_loop" "$_mnt" 2>/dev/null; then
            "$BB" losetup -d "$_loop" 2>/dev/null || true
            echo "ERROR: failed to mount $_img as ro ext4 or erofs" >&2
            return 1
        fi
    fi
    return 0
}

no_symlink "$GDIR"
no_symlink "$ROOTFS"
no_symlink "$GDATA"
no_symlink "$GAPEX"

if [ ! -f "$IMG" ]; then
    echo "ERROR: guest image not found at $IMG" >&2
    exit 10
fi

mkdir -p "$ROOTFS" "$GDATA" "$GAPEX" "$BASE/run" "$BASE/logs"
chmod 0771 "$GDATA"
touch "$LOOPS_FILE"

if ! awk -v p="$ROOTFS" '$5 == p' /proc/self/mountinfo | grep -q .; then
    chmod 0755 "$ROOTFS"
    mount_ro_img "$IMG" "$ROOTFS"
fi

# Fast path: all APEX overlays already unpacked for this exact system.img (size:mtime).
PREP_MARK="$GDIR/.oneos_prepare_v5"
IMG_ID=$("$BB" stat -c '%s:%Y' "$IMG" 2>/dev/null || stat -c '%s:%Y' "$IMG" 2>/dev/null || echo unknown)
if [ "$IMG_ID" != "unknown" ] && [ -f "$PREP_MARK" ]; then
    _pm=""
    IFS= read -r _pm < "$PREP_MARK" 2>/dev/null || _pm=""
    if [ "$_pm" = "$IMG_ID" ]; then
        _fast=1
        for _ad in "$GAPEX"/*; do
            [ -d "$_ad" ] || continue
            [ -f "$_ad/.unpacked_v4" ] || { _fast=0; break; }
        done
        if [ "$_fast" = "1" ]; then
            for d in local local/tmp system system/environ misc user user/0 user_de user_de/0 app media media/0 anr; do
                no_symlink "$GDATA/$d"
                mkdir -p "$GDATA/$d"
            done
            HOST_SDK=$(getprop ro.build.version.sdk 2>/dev/null | tr -d '\r' || echo 37)
            [ -n "$HOST_SDK" ] || HOST_SDK=37
            echo "GUEST_PREPARE_FASTPATH=1 img=$IMG_ID"
            echo "GUEST PREPARED: guest=$GUEST rootfs=$ROOTFS (ro) host_sdk=$HOST_SDK guest_sdk=cached"
            exit 0
        fi
    fi
fi

HOST_SDK=$(getprop ro.build.version.sdk 2>/dev/null | tr -d '\r' || echo 37)
[ -n "$HOST_SDK" ] || HOST_SDK=37
GUEST_SDK=$(grep -m1 '^ro\.build\.version\.sdk=' "$ROOTFS/system/build.prop" 2>/dev/null | cut -d= -f2 | tr -d '\r' || echo 37)
[ -n "$GUEST_SDK" ] || GUEST_SDK=37
echo "HOST_SDK=${HOST_SDK} GUEST_SDK=${GUEST_SDK}"

_TMP_MNT="$GAPEX/.tmp_mnt"
mkdir -p "$_TMP_MNT"

relabel_apex_dir() {
    _rdir="$1"
    _rname="$2"
    # CRITICAL: use -Rh so symlink inodes (e.g. libbase.so -> /system/lib64/libbase.so in
    # com.android.i18n) are relabeled instead of keeping u:object_r:adb_data_file:s0, which
    # otherwise blocks strict SELinux domains like u:r:audioserver:s0 from linking!
    chcon -Rh u:object_r:system_file:s0 "$_rdir" 2>/dev/null || chcon -R u:object_r:system_file:s0 "$_rdir" 2>/dev/null || true
    [ -d "$_rdir/lib" ] && { chcon -Rh u:object_r:system_lib_file:s0 "$_rdir/lib" 2>/dev/null || chcon -R u:object_r:system_lib_file:s0 "$_rdir/lib" 2>/dev/null || true; }
    [ -d "$_rdir/lib64" ] && { chcon -Rh u:object_r:system_lib_file:s0 "$_rdir/lib64" 2>/dev/null || chcon -R u:object_r:system_lib_file:s0 "$_rdir/lib64" 2>/dev/null || true; }
    case "$_rname" in
        com.android.runtime)
            for _b in linker linker64; do
                [ -e "$_rdir/bin/$_b" ] && chcon -h u:object_r:system_linker_exec:s0 "$_rdir/bin/$_b" 2>/dev/null || true
            done
            for _b in crash_dump32 crash_dump64; do
                [ -e "$_rdir/bin/$_b" ] && chcon -h u:object_r:crash_dump_exec:s0 "$_rdir/bin/$_b" 2>/dev/null || true
            done
            [ -e "$_rdir/bin/linkerconfig" ] && chcon -h u:object_r:linkerconfig_exec:s0 "$_rdir/bin/linkerconfig" 2>/dev/null || true
            ;;
        com.android.art)
            [ -e "$_rdir/bin/artd" ] && chcon -h u:object_r:artd_exec:s0 "$_rdir/bin/artd" 2>/dev/null || true
            [ -e "$_rdir/bin/art_exec" ] && chcon -h u:object_r:art_exec_exec:s0 "$_rdir/bin/art_exec" 2>/dev/null || true
            [ -e "$_rdir/bin/art_boot" ] && chcon -h u:object_r:art_boot_exec:s0 "$_rdir/bin/art_boot" 2>/dev/null || true
            for _b in dex2oat dex2oat64; do
                [ -e "$_rdir/bin/$_b" ] && chcon -h u:object_r:dex2oat_exec:s0 "$_rdir/bin/$_b" 2>/dev/null || true
            done
            [ -e "$_rdir/bin/dexoptanalyzer" ] && chcon -h u:object_r:dexoptanalyzer_exec:s0 "$_rdir/bin/dexoptanalyzer" 2>/dev/null || true
            [ -e "$_rdir/bin/odrefresh" ] && chcon -h u:object_r:odrefresh_exec:s0 "$_rdir/bin/odrefresh" 2>/dev/null || true
            [ -e "$_rdir/bin/profman" ] && chcon -h u:object_r:profman_exec:s0 "$_rdir/bin/profman" 2>/dev/null || true
            ;;
        com.android.conscrypt)
            [ -d "$_rdir/cacerts" ] && chcon -Rh u:object_r:system_security_cacerts_file:s0 "$_rdir/cacerts" 2>/dev/null || true
            ;;
        com.android.tethering)
            [ -e "$_rdir/bin/for-system/clatd" ] && chcon -h u:object_r:clatd_exec:s0 "$_rdir/bin/for-system/clatd" 2>/dev/null || true
            [ -e "$_rdir/bin/netbpfload" ] && chcon -h u:object_r:bpfloader_exec:s0 "$_rdir/bin/netbpfload" 2>/dev/null || true
            ;;
        com.android.configinfrastructure)
            [ -e "$_rdir/bin/aconfigd-mainline" ] && chcon -h u:object_r:aconfigd_mainline_exec:s0 "$_rdir/bin/aconfigd-mainline" 2>/dev/null || true
            ;;
    esac
}

unpack_one_apex() {
    _src="$1"
    _apex_name="$2"
    _is_capex="$3"
    _payload="$GAPEX/${_apex_name}.payload.img"
    _dir="$GAPEX/${_apex_name}"
    if [ -f "$_dir/.unpacked_v4" ]; then
        echo "APEX OVERLAY READY: $_apex_name -> $_dir (cached)"
        return 0
    fi
    if [ -f "$_dir/.unpacked" ] || [ -f "$_dir/.unpacked_v2" ] || [ -f "$_dir/.unpacked_v3" ]; then
        relabel_apex_dir "$_dir" "$_apex_name"
        touch "$_dir/.unpacked_v2" "$_dir/.unpacked_v3" "$_dir/.unpacked_v4"
        echo "APEX OVERLAY READY: $_apex_name -> $_dir (relabeled v4)"
        return 0
    fi
    if awk -v p="$_dir" '$5 == p' /proc/self/mountinfo | grep -q .; then
        "$BB" umount "$_dir" 2>/dev/null || "$BB" umount -l "$_dir" 2>/dev/null || true
    fi
    rm -rf "$_dir" "$_payload.tmp" "$_payload.orig.apex"
    mkdir -p "$_dir"
    if [ ! -s "$_payload" ]; then
        echo "Extracting APEX payload: $_apex_name (from $(basename "$_src"))"
        if [ "$_is_capex" = "0" ]; then
            "$BB" unzip -p "$_src" apex_payload.img > "$_payload.tmp" 2>/dev/null || true
        fi
        if [ ! -s "$_payload.tmp" ]; then
            "$BB" unzip -p "$_src" original_apex > "$_payload.orig.apex" 2>/dev/null || true
            if [ -s "$_payload.orig.apex" ]; then
                "$BB" unzip -p "$_payload.orig.apex" apex_payload.img > "$_payload.tmp" 2>/dev/null || true
            fi
            rm -f "$_payload.orig.apex"
        fi
        if [ -s "$_payload.tmp" ]; then
            mv -f "$_payload.tmp" "$_payload"
        else
            rm -f "$_payload.tmp"
            rmdir "$_dir" 2>/dev/null || true
            echo "APEX SKIP (no payload): $_apex_name"
            return 0
        fi
    fi
    chcon u:object_r:ksu_file:s0 "$_payload" 2>/dev/null || chcon u:object_r:system_file:s0 "$_payload" 2>/dev/null || true
    _tloop=$("$BB" losetup -f)
    "$BB" losetup -r "$_tloop" "$_payload"
    if "$BB" mount -t ext4 -o ro "$_tloop" "$_TMP_MNT" 2>/dev/null || "$BB" mount -t erofs -o ro "$_tloop" "$_TMP_MNT" 2>/dev/null; then
        "$BB" cp -a "$_TMP_MNT/." "$_dir/"
        relabel_apex_dir "$_dir" "$_apex_name"
        touch "$_dir/.unpacked" "$_dir/.unpacked_v2" "$_dir/.unpacked_v3" "$_dir/.unpacked_v4"
        "$BB" umount "$_TMP_MNT" 2>/dev/null || "$BB" umount -l "$_TMP_MNT" 2>/dev/null || true
    else
        echo "APEX WARN: failed to mount payload for $_apex_name"
        rm -rf "$_dir"
    fi
    "$BB" losetup -d "$_tloop" 2>/dev/null || true
    rm -f "$_payload"
    [ -f "$_dir/.unpacked_v4" ] && echo "APEX OVERLAY READY: $_apex_name -> $_dir (unpacked dir)"
}

# On HyperOS 4 (HOST_SDK=37) or whenever GUEST_SDK != HOST_SDK or GUEST_SDK >= 37,
# auto-discover ALL non-VNDK guest system APEXes so BOOTCLASSPATH, ART, and
# SystemServiceRegistry match the guest ROM cleanly instead of Xiaomi HyperOS 4 APEXes.
if [ "$GUEST_SDK" -ge 37 ] 2>/dev/null || [ "$GUEST_SDK" != "$HOST_SDK" ]; then
    for _src in "$ROOTFS/system/apex"/*.apex "$ROOTFS/system/apex"/*.capex \
                "$ROOTFS/system/product/apex"/*.apex "$ROOTFS/system/product/apex"/*.capex \
                "$ROOTFS/system/system_ext/apex"/*.apex "$ROOTFS/system/system_ext/apex"/*.capex; do
        [ -f "$_src" ] || continue
        _bn="${_src##*/}"
        case "$_bn" in
            *.capex) _base="${_bn%.capex}"; _cap=1 ;;
            *_tplus_compressed.apex) _base="${_bn%_tplus_compressed.apex}"; _cap=1 ;;
            *_compressed.apex) _base="${_bn%_compressed.apex}"; _cap=1 ;;
            *.apex)  _base="${_bn%.apex}";  _cap=0 ;;
            *) continue ;;
        esac
        _base="${_base%_tplus}"
        _base="${_base%.prodvic}"
        case "$_base" in
            *vndk*|*compos*|*microdroid*|*testing*|*tzdata*) continue ;;
        esac
        _mount_name="$_base"
        case "$_base" in
            com.google.android.gmssystem) ;;
            com.google.android.*)
                _mount_name="com.android.${_base#com.google.android.}"
                ;;
        esac
        unpack_one_apex "$_src" "$_mount_name" "$_cap"
    done
else
    for short_name in i18n nfcservices tethering permission cellbroadcast mediaprovider extservices wifi bt; do
        apex_name="com.android.${short_name}"
        _src=""
        _is_capex=0
        for prefix in "com.android.${short_name}" "com.google.android.${short_name}"; do
            if [ -f "$ROOTFS/system/apex/${prefix}.apex" ]; then
                _src="$ROOTFS/system/apex/${prefix}.apex"
                _is_capex=0
                break
            elif [ -f "$ROOTFS/system/apex/${prefix}.capex" ]; then
                _src="$ROOTFS/system/apex/${prefix}.capex"
                _is_capex=1
                break
            elif [ -f "$ROOTFS/system/apex/${prefix}_compressed.apex" ]; then
                _src="$ROOTFS/system/apex/${prefix}_compressed.apex"
                _is_capex=1
                break
            elif [ -f "$ROOTFS/system/apex/${prefix}_tplus_compressed.apex" ]; then
                _src="$ROOTFS/system/apex/${prefix}_tplus_compressed.apex"
                _is_capex=1
                break
            fi
        done
        [ -n "$_src" ] && unpack_one_apex "$_src" "$apex_name" "$_is_capex"
    done
fi
rmdir "$_TMP_MNT" 2>/dev/null || true

# Minimal isolated guest /data hierarchy
for d in local local/tmp system system/environ misc user user/0 user_de user_de/0 app media media/0 anr; do
    no_symlink "$GDATA/$d"
    mkdir -p "$GDATA/$d"
done

if [ "$IMG_ID" != "unknown" ]; then
    printf '%s\n' "$IMG_ID" > "$PREP_MARK" 2>/dev/null || true
fi
echo "GUEST PREPARED: guest=$GUEST rootfs=$ROOTFS (ro) host_sdk=$HOST_SDK guest_sdk=$GUEST_SDK"
