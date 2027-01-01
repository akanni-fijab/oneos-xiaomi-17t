#!/system/bin/sh
# oneos-xiaomi-17t preflight safety gate (strictly read-only).
# Refuses execution before any state change if any invariant is violated.
# Engineered for locked bootloader + shark-en KernelSU temproot + SELinux Enforcing.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
RP="/data/adb/ksu/bin/resetprop"

refuse() {
    echo "PREFLIGHT REFUSED: $*" >&2
    exit 2
}

[ "$(id -u 2>/dev/null || echo 1)" = "0" ] || refuse "root required (activate shark-en + KernelSU temproot first)"
[ -x "$BB" ] || refuse "KernelSU busybox missing at $BB"
[ -x "$RP" ] || refuse "KernelSU resetprop missing at $RP"
[ -c /dev/binderfs/binder-control ] || refuse "/dev/binderfs/binder-control unavailable"

# Verify required BusyBox applets
APPLETS=" $("$BB" --list 2>/dev/null | tr '\n' ' ') "
for a in sh mount umount losetup unshare nsenter pivot_root setsid awk grep sed unzip strings find sort dd; do
    case "$APPLETS" in
        *" $a "*) ;;
        *) refuse "busybox missing applet: $a" ;;
    esac
done

# Verify single-directory containment (no symlinks on base path)
if [ -L "$BASE" ]; then
    refuse "$BASE must not be a symlink"
fi
for sub in bin guests run logs; do
    if [ -L "$BASE/$sub" ]; then
        refuse "$BASE/$sub must not be a symlink"
    fi
done

# Verify mount namespace support
"$BB" unshare -m /system/bin/sh -c 'exit 0' 2>/dev/null || refuse "mount namespace (unshare -m) failed"

HOST_DEV=$(getprop ro.product.device 2>/dev/null | tr -d '\r' || echo unknown)
HOST_SDK=$(getprop ro.build.version.sdk 2>/dev/null | tr -d '\r' || echo unknown)
HOST_SOC=$(getprop ro.board.platform 2>/dev/null | tr -d '\r' || echo unknown)
LOCKED=$(getprop ro.boot.flash.locked 2>/dev/null | tr -d '\r' || echo unknown)
SEMODE=$(getenforce 2>/dev/null || echo unknown)

echo "PREFLIGHT OK: device=$HOST_DEV soc=$HOST_SOC sdk=$HOST_SDK locked=$LOCKED selinux=$SEMODE root=0 busybox=ok resetprop=ok binderfs=ok mount_ns=ok"
