use crate::adb::AdbClient;
use crate::redact::redact_pii;
use anyhow::Result;
use serde::Serialize;

#[derive(Debug, Serialize)]
pub struct AuditReport {
    pub device: String,
    pub model: String,
    pub market_name: String,
    pub manufacturer: String,
    pub android_release: String,
    pub sdk_int: String,
    pub hyperos_version: String,
    pub kernel: String,
    pub selinux: String,
    pub root_context: String,
    pub bootloader_locked: bool,
    pub verified_boot_state: String,
    pub ksu_version: String,
    pub soc_platform: String,
    pub vendor_api_level: String,
    pub display_size: String,
    pub display_density: String,
    pub data_avail: String,
    pub touch_device: String,
    pub allocator_bin: String,
    pub libgui_abi: String,
    pub busybox_ok: bool,
    pub missing_applets: Vec<String>,
    pub resetprop_ok: bool,
    pub getevent_ok: bool,
    pub binderfs_ok: bool,
    pub mount_ns_ok: bool,
    pub uts_ns_ok: bool,
    pub net_ns_ok: bool,
    pub pid_ns_ok: bool,
    pub user_ns_ok: bool,
    pub composer_aidl_ok: bool,
    pub zygote_services: Vec<String>,
    pub ready_for_phase1: bool,
    pub ready_for_phase2: bool,
}

const AUDIT_SCRIPT: &str = r#"
echo "DEVICE=$(getprop ro.product.device)"
echo "MODEL=$(getprop ro.product.model)"
echo "MARKET=$(getprop ro.product.marketname)"
echo "MFR=$(getprop ro.product.manufacturer)"
echo "REL=$(getprop ro.build.version.release)"
echo "SDK=$(getprop ro.build.version.sdk)"
HOS_NAME=$(getprop ro.mi.os.version.name)
HOS_INC=$(getprop ro.mi.os.version.incremental)
[ -z "$HOS_INC" ] && HOS_INC=$(getprop ro.system.build.version.incremental)
if [ -n "$HOS_NAME" ]; then
  echo "HYPEROS=${HOS_NAME} (${HOS_INC})"
else
  echo "HYPEROS=${HOS_INC}"
fi
echo "KERNEL=$(uname -r)"
echo "SELINUX=$(getenforce)"
echo "ROOTCTX=$(cat /proc/self/attr/current 2>/dev/null | tr -d '\0' || id -Z 2>/dev/null || echo unknown)"
echo "LOCKED=$(getprop ro.boot.flash.locked)"
echo "VBOOT=$(getprop ro.boot.verifiedbootstate)"
echo "KSU=$(/data/adb/ksu/bin/ksud -V 2>/dev/null || ksud -V 2>/dev/null || echo none)"
echo "SOC=$(getprop ro.board.platform)"
echo "VAPI=$(getprop ro.vendor.api_level)"
echo "WMSIZE=$(wm size 2>/dev/null | grep -m1 'Physical size:' | awk '{print $NF}')"
echo "WMDENSITY=$(wm density 2>/dev/null | grep -m1 'Physical density:' | awk '{print $NF}')"
echo "DATAAVAIL=$(df -h /data 2>/dev/null | tail -n 1 | awk '{print $4}')"

BB=/data/adb/ksu/bin/busybox
MISSING=""
if [ -x "$BB" ]; then
  for a in sh mount umount losetup unshare nsenter pivot_root setsid awk grep sed unzip strings find sort dd; do
    "$BB" --list 2>/dev/null | grep -qx "$a" || MISSING="$MISSING $a"
  done
  echo "BB_OK=1"
else
  echo "BB_OK=0"
  MISSING="all"
fi
echo "MISSING_APPLETS=$MISSING"

[ -x /data/adb/ksu/bin/resetprop ] && echo "RP_OK=1" || echo "RP_OK=0"
command -v getevent >/dev/null 2>&1 && echo "GETEVENT_OK=1" || echo "GETEVENT_OK=0"
[ -c /dev/binderfs/binder-control ] && echo "BINDERFS_OK=1" || echo "BINDERFS_OK=0"

SOC_CUR=$(getprop ro.board.platform)
ALLOC_FOUND=""
for c in "/vendor/bin/hw/${SOC_CUR}/android.hardware.graphics.allocator-V2-service-mediatek.${SOC_CUR}" \
         /vendor/bin/hw/android.hardware.graphics.allocator-V2-service-mediatek \
         /vendor/bin/hw/*/android.hardware.graphics.allocator* \
         /vendor/bin/hw/android.hardware.graphics.allocator*; do
  if [ -x "$c" ]; then
    ALLOC_FOUND=$("$BB" readlink -f "$c" 2>/dev/null || echo "$c")
    break
  fi
done
echo "ALLOC_BIN=${ALLOC_FOUND:-none}"

TOUCH_NAME=$(getevent -lp 2>/dev/null | awk '
  /add device/ { dev=$4; name=""; has_mt=0 }
  /name:/ { sub(/^.*name:[ \t]*"/, ""); sub(/".*$/, ""); name=$0 }
  /ABS_MT_POSITION_X/ { has_mt=1 }
  has_mt && name != "" { print dev " (" name ")"; exit }
')
echo "TOUCH_DEV=${TOUCH_NAME:-unknown}"

if [ -x "$BB" ] && "$BB" strings /system/lib64/libgui.so 2>/dev/null | grep -q 'createSurfaceERKNS_7String8EjjiiRKNS_2spINS_7IBinderEEERKNS_3gui13LayerMetadataEPj'; then
  echo "LIBGUI_ABI=android17-const-ref"
elif [ -x "$BB" ] && "$BB" strings /system/lib64/libgui.so 2>/dev/null | grep -q 'createSurfaceERKNS_7String8EjjiiRKNS_2spINS_7IBinderEEENS_3gui13LayerMetadataEPj'; then
  echo "LIBGUI_ABI=android16-by-value"
else
  echo "LIBGUI_ABI=unknown"
fi

unshare --mount true 2>/dev/null && echo "MNT_NS=1" || echo "MNT_NS=0"
unshare --uts true 2>/dev/null && echo "UTS_NS=1" || echo "UTS_NS=0"
unshare --net true 2>/dev/null && echo "NET_NS=1" || echo "NET_NS=0"
if [ -f /proc/config.gz ]; then
  zcat /proc/config.gz | grep -qx 'CONFIG_PID_NS=y' && echo "PID_NS=1" || echo "PID_NS=0"
  zcat /proc/config.gz | grep -qx 'CONFIG_USER_NS=y' && echo "USER_NS=1" || echo "USER_NS=0"
else
  echo "PID_NS=0"
  echo "USER_NS=0"
fi

service list 2>/dev/null | grep -q 'android.hardware.graphics.composer3.IComposer/default' && echo "COMPOSER3=1" || echo "COMPOSER3=0"
ZYG=$(getprop | grep -E '\[init\.svc\.zygote' | sed 's/.*\[init\.svc\.\([^]]*\)\].*/\1/' | tr '\n' ',' | sed 's/,$//')
echo "ZYGOTE=$ZYG"
"#;

pub fn run_audit(adb: &AdbClient, json: bool) -> Result<AuditReport> {
    let raw = adb.su_script(AUDIT_SCRIPT)?;
    let clean = redact_pii(&raw);
    let report = parse_audit(&clean);

    if json {
        println!("{}", serde_json::to_string_pretty(&report)?);
    } else {
        print_human_report(&report);
    }
    Ok(report)
}

pub fn parse_audit(output: &str) -> AuditReport {
    let mut map = std::collections::HashMap::<String, String>::new();
    for line in output.lines() {
        if let Some((k, v)) = line.split_once('=') {
            map.insert(k.trim().to_string(), v.trim().to_string());
        }
    }
    let get = |k: &str| map.get(k).cloned().unwrap_or_default();
    let flag = |k: &str| get(k) == "1";

    let missing_applets: Vec<String> = get("MISSING_APPLETS")
        .split_whitespace()
        .map(String::from)
        .collect();
    let busybox_ok = flag("BB_OK") && missing_applets.is_empty();
    let resetprop_ok = flag("RP_OK");
    let getevent_ok = flag("GETEVENT_OK");
    let binderfs_ok = flag("BINDERFS_OK");
    let mount_ns_ok = flag("MNT_NS");
    let composer_aidl_ok = flag("COMPOSER3");
    let libgui_abi = get("LIBGUI_ABI");
    let allocator_bin = get("ALLOC_BIN");

    let zygote_services = get("ZYGOTE")
        .split(',')
        .filter(|s| !s.is_empty())
        .map(String::from)
        .collect();

    let ready_for_phase1 = busybox_ok && resetprop_ok && binderfs_ok && mount_ns_ok;
    let ready_for_phase2 = ready_for_phase1
        && composer_aidl_ok
        && (libgui_abi == "android17-const-ref" || libgui_abi == "android16-by-value")
        && !allocator_bin.is_empty()
        && allocator_bin != "none";

    AuditReport {
        device: get("DEVICE"),
        model: get("MODEL"),
        market_name: get("MARKET"),
        manufacturer: get("MFR"),
        android_release: get("REL"),
        sdk_int: get("SDK"),
        hyperos_version: get("HYPEROS"),
        kernel: get("KERNEL"),
        selinux: get("SELINUX"),
        root_context: get("ROOTCTX"),
        bootloader_locked: get("LOCKED") == "1",
        verified_boot_state: get("VBOOT"),
        ksu_version: get("KSU"),
        soc_platform: get("SOC"),
        vendor_api_level: get("VAPI"),
        display_size: get("WMSIZE"),
        display_density: get("WMDENSITY"),
        data_avail: get("DATAAVAIL"),
        touch_device: get("TOUCH_DEV"),
        allocator_bin,
        libgui_abi,
        busybox_ok,
        missing_applets,
        resetprop_ok,
        getevent_ok,
        binderfs_ok,
        mount_ns_ok,
        uts_ns_ok: flag("UTS_NS"),
        net_ns_ok: flag("NET_NS"),
        pid_ns_ok: flag("PID_NS"),
        user_ns_ok: flag("USER_NS"),
        composer_aidl_ok,
        zygote_services,
        ready_for_phase1,
        ready_for_phase2,
    }
}

fn print_human_report(r: &AuditReport) {
    let ok = |b: bool| if b { "OK" } else { "NO" };
    println!("=== oneos-mi Read-Only Device Audit (Xiaomi 17T / HyperOS 4) ===");
    println!(
        "Device      : {} {} [{}] ({})",
        r.manufacturer,
        if r.market_name.is_empty() { &r.model } else { &r.market_name },
        r.model,
        r.device
    );
    println!(
        "OS / SDK    : Android {} (SDK {}) / {}",
        r.android_release, r.sdk_int, r.hyperos_version
    );
    println!("Kernel      : {}", r.kernel);
    println!("SoC / VAPI  : {} (vendor API {})", r.soc_platform, r.vendor_api_level);
    println!(
        "Display     : {} @ {} dpi | /data avail: {}",
        r.display_size, r.display_density, r.data_avail
    );
    println!(
        "Boot / Root : locked={} (vboot={}) | {} | ctx={} | SELinux={}",
        r.bootloader_locked, r.verified_boot_state, r.ksu_version, r.root_context, r.selinux
    );
    println!("Touchscreen : {}", r.touch_device);
    println!("Graphics    : libgui={} | allocator={}", r.libgui_abi, r.allocator_bin);
    println!(
        "Tools       : busybox={} resetprop={} getevent={}",
        ok(r.busybox_ok),
        ok(r.resetprop_ok),
        ok(r.getevent_ok)
    );
    println!(
        "Namespaces  : mount={} uts={} net={} pid={} user={}",
        ok(r.mount_ns_ok),
        ok(r.uts_ns_ok),
        ok(r.net_ns_ok),
        ok(r.pid_ns_ok),
        ok(r.user_ns_ok)
    );
    println!(
        "IPC / HAL   : binderfs={} composer3={} zygote={:?}",
        ok(r.binderfs_ok),
        ok(r.composer_aidl_ok),
        r.zygote_services
    );
    println!(
        "Phase 1 Gate: {}",
        if r.ready_for_phase1 {
            "PASS (isolated binderfs + mount-ns ready)"
        } else {
            "FAIL (missing prerequisite)"
        }
    );
    println!(
        "Phase 2 Gate: {}",
        if r.ready_for_phase2 {
            "PASS (120Hz DMA-BUF Zero-Stop Fullscreen ready)"
        } else {
            "WARN (check libgui ABI / allocator / composer3)"
        }
    );
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_chagall_hyperos4_audit_pass() {
        let sample = "\
DEVICE=chagall
MODEL=2602DPT53G
MARKET=Xiaomi 17T
MFR=Xiaomi
REL=17
SDK=37
HYPEROS=OS4.0 (OS4.0.8.0.XPTMIXM)
KERNEL=6.6.118-android15-8-gc4127a25dcf3-ab15863337-4k
SELINUX=Enforcing
ROOTCTX=u:r:ksu:s0
LOCKED=1
VBOOT=green
KSU=ksud 3.3.2 (uapi: 7)
SOC=mt6899
VAPI=202404
WMSIZE=1268x2756
WMDENSITY=520
DATAAVAIL=333G
BB_OK=1
MISSING_APPLETS=
RP_OK=1
GETEVENT_OK=1
BINDERFS_OK=1
ALLOC_BIN=/vendor/bin/hw/mt6899/android.hardware.graphics.allocator-V2-service-mediatek.mt6899
TOUCH_DEV=/dev/input/event3 (NVTCapacitiveTouchScreen)
LIBGUI_ABI=android17-const-ref
MNT_NS=1
UTS_NS=1
NET_NS=1
PID_NS=0
USER_NS=0
COMPOSER3=1
ZYGOTE=zygote,zygote_next";
        let r = parse_audit(sample);
        assert!(r.ready_for_phase1);
        assert!(r.ready_for_phase2);
        assert!(r.bootloader_locked);
        assert_eq!(r.device, "chagall");
        assert_eq!(r.sdk_int, "37");
        assert_eq!(r.libgui_abi, "android17-const-ref");
        assert_eq!(r.zygote_services, vec!["zygote", "zygote_next"]);
    }

    #[test]
    fn parses_charoite_hyperos3_compat() {
        let sample = "\
DEVICE=charoite
MODEL=25100RA69G
MARKET=Redmi Note 15 Pro
MFR=Xiaomi
REL=16
SDK=36
HYPEROS=OS3.0.302.0.WPFTRXM
KERNEL=6.12.30-android16
SELINUX=Enforcing
ROOTCTX=u:r:ksu:s0
LOCKED=1
VBOOT=green
KSU=ksud 3.4.2
SOC=mt6789
VAPI=31
WMSIZE=1080x2392
WMDENSITY=440
DATAAVAIL=172G
BB_OK=1
MISSING_APPLETS=
RP_OK=1
GETEVENT_OK=1
BINDERFS_OK=1
ALLOC_BIN=/vendor/bin/hw/mt6789/android.hardware.graphics.allocator-V2-service-mediatek.mt6789
TOUCH_DEV=/dev/input/event3 (goodix_ts)
LIBGUI_ABI=android16-by-value
MNT_NS=1
UTS_NS=1
NET_NS=1
PID_NS=0
USER_NS=0
COMPOSER3=1
ZYGOTE=zygote,zygote_secondary";
        let r = parse_audit(sample);
        assert!(r.ready_for_phase1);
        assert!(r.ready_for_phase2);
        assert_eq!(r.libgui_abi, "android16-by-value");
    }
}
