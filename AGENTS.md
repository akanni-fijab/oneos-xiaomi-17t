# AGENTS.md — Porting Guide for OneOS (`oneos-xiaomi-17t`)

This guide helps an AI coding agent (or human engineer) port **OneOS** from its reference target (**Xiaomi 17T `chagall`**, MediaTek MT6899 / Mali-G720 MC8, HyperOS 4 / Android 17 / SDK 37, locked bootloader with `shark-en` KernelSU temproot) to another Android device.

Read [README.md](README.md) and [SECURITY.md](SECURITY.md) first.

---

## 1. Non-Negotiable Safety & Privacy Invariants

Violating any of these can brick, lose temporary root, corrupt user data, or leak sensitive information:

1. **No reboots or partition writes.** Never run `reboot`, `svc power reboot`, `sys.powerctl`, `fastboot`, or `dd` to block devices. On locked-bootloader temproot devices, rebooting drops root.
2. **Keep host partitions read-only.** Never remount `/system`, `/vendor`, `/product`, `/system_ext`, or `/odm` read-write.
3. **No persistent boot hooks.** Never write `persist.*` props, `/data/adb/post-fs-data.d`, `/data/adb/service.d`, or modify KernelSU's allowlist.
4. **Contain all runtime state.** Keep every script, helper, guest image, IPC socket, and log strictly under `/data/adb/oneos-mi/` (or your port's single directory).
5. **Keep `SELinux=Enforcing`.** Fix missing labels and domains cleanly instead of calling `setenforce 0`.
6. **Never `EVIOCGRAB` Power or Volume keys.** Hardware escape (`Vol+ & Vol-` held 3 s) must always remain armed before pausing any host service or grabbing touchscreen input.
7. **Single-threaded ADB.** Do not run parallel ADB shells or `/swarm` jobs against the same device.
8. **Mandatory shell check before every deploy:**
   ```bash
   for f in device/bin/*.sh; do sh -n "$f"; done && ! grep -q '`' device/bin/guest_start_virtual.sh
   ```
   Never place a backtick inside the double-quoted `unshare -m sh -c "..."` block in `device/bin/guest_start_virtual.sh` — the outer shell evaluates it *on the host* before `unshare`.
9. **Privacy redaction.** Never print, commit, or log IMEIs, serial numbers, ICCIDs, IMSIs, phone numbers, MAC/BSSID addresses, IPs, Wi-Fi SSIDs, Wi-Fi passwords, keystores, or local absolute home paths.
10. **Clean teardown.** Every test run must end with `remaining_mounts=0`, `remaining_loops=0`, `SELinux=Enforcing`, `STRAY_PROCS=0`, and restored host brightness/refresh/Wi-Fi/data/SIM/Doze state.

---

## 2. Read-Only Target Device Audit

Before changing any code, run a single batched read-only audit on the new target device:

```bash
adb shell su -M << 'EOF'
echo "=== DEVICE / OS / KERNEL ==="
getprop ro.product.device
getprop ro.product.marketname
getprop ro.board.platform
getprop ro.hardware
getprop ro.build.version.release
getprop ro.build.version.sdk
getprop ro.build.fingerprint
getprop ro.boot.flash.locked
uname -a
getenforce

echo "=== DISPLAY / MODES ==="
wm size
wm density
dumpsys SurfaceFlinger 2>/dev/null | grep -E 'activeMode|renderRate|mPrimaryFrameRates' | head -n 12

echo "=== INPUT DEVICES (touch + keys) ==="
cat /proc/bus/input/devices | grep -E '^[INH]:|Name=|Handlers=' | head -n 60

echo "=== GRAPHICS ALLOCATOR / VENDOR HALS ==="
find /vendor/bin/hw /odm/bin/hw -maxdepth 3 -type f 2>/dev/null | sort | head -n 80
ls -la /sys/class/backlight/*/brightness /sys/class/leds/*backlight*/brightness 2>/dev/null || true

echo "=== CGROUP v2 / FREEZER / BPF ==="
cat /sys/fs/cgroup/cgroup.controllers 2>/dev/null || true
ls -la /sys/fs/cgroup/cgroup.freeze 2>/dev/null || true
mkdir -p /sys/fs/cgroup/oneos_probe_tmp && ls -la /sys/fs/cgroup/oneos_probe_tmp/cgroup.freeze && rmdir /sys/fs/cgroup/oneos_probe_tmp
ls -la /sys/fs/bpf/ /sys/fs/bpf/netd_shared/ /sys/fs/bpf/netd/ 2>/dev/null | head -n 40

echo "=== THERMAL / POWER / BATTERY ==="
dumpsys thermalservice 2>/dev/null | grep -E 'HAL Ready|ThermalHAL|Temperature\{' | head -n 12
ls /sys/class/thermal/thermal_zone*/type 2>/dev/null | head -n 20
for z in /sys/class/thermal/thermal_zone*; do echo "$(basename "$z"): $(cat "$z/type" 2>/dev/null) = $(cat "$z/temp" 2>/dev/null)"; done | head -n 30

echo "=== SIM & WI-FI CAPABILITIES (redacted) ==="
dumpsys isub 2>/dev/null | grep -E 'defaultDataSubId=' | head -n 3
dumpsys isub 2>/dev/null | grep -oE 'id=[0-9]+|simSlotIndex=[-0-9]+|isEmbedded=[01]' | head -n 20
cmd wifi status 2>/dev/null | head -n 2

echo "=== HOST SERVICES (for Native Mode planning) ==="
getprop | grep '^\[init\.svc\.' | grep -E 'zygote|surfaceflinger|composer|audio|bluetooth|camera|sensor|light|vibrat|power|pq|displayfeature' | sort
EOF
```

Also inspect `/system/bin/busybox` or KernelSU's `/data/adb/ksu/bin/busybox` (for `unshare`, `pivot_root`, `mount`, `losetup`, `setsid`, `nsenter`).

---

## 3. Android Version & Binder ABI Porting Table

Every Android release and OEM fork can shift Binder transaction IDs, `libgui.so` mangled C++ symbols, AIDL hashes, or BPF map schemas. **Never guess transaction codes** — pull the target device's framework/HAL binaries into a local scratch directory and inspect them directly.

| Interface / Symbol | File(s) to Update | How to Extract on Target Device |
|---|---|---|
| `SurfaceComposerClient::createSurface` & `LayerMetadata` ctor | `device/native/oneos_display_presenter.cpp` | `adb pull /system/lib64/libgui.so` then `nm -D libgui.so \| grep -E 'createSurface.*LayerMetadata\|LayerMetadataC1'` |
| `IVold::unlockCeStorage` | `device/native/oneos_apex_stub.c` | Pull `/system/framework/framework.jar`, decompile `IVold$Stub` with `jadx`, read `TRANSACTION_unlockCeStorage` (`tx 56` on Android 17 `chagall`; `tx 54` on Android 16) |
| `IDisplayManager::setTemporaryBrightness` / `setTemporaryBrightnessMode` | `device/native/oneos_display_presenter.cpp` | Decompile `IDisplayManager$Stub` from `framework.jar` (`tx 40` / `tx 41` on Android 17 `chagall`) |
| `IPowerManager::{userActivity,isInteractive}` | `device/native/oneos_touch_router.c`, `device/native/oneos_watchdog.c` | Decompile `IPowerManager$Stub` (`tx 15` / `tx 23` on Android 16 & 17 `chagall`) |
| `IWindowManager::isKeyguardLocked` | `device/native/oneos_watchdog.c` | Decompile `IWindowManager$Stub` (`tx 30` on Android 17 `chagall`) |
| `IInputManager::injectInputEvent` | `device/native/oneos_input_injector.c` | Decompile `IInputManager$Stub` (`tx 11` on `chagall`) |
| `ISub::setDefaultDataSubId` | `device/native/oneos_net_ctl.c`, `device/bin/guest_start_native.sh`, `device/bin/emergency_restore_host.sh` | Decompile `ISub$Stub` (`tx 31` on HyperOS 4 Android 17 `chagall`) |
| `IThermal` AIDL version, hash & tx layout | `device/native/oneos_apex_stub.c` | Pull `/system/lib64/android.hardware.thermal-V*-ndk.so`; inspect `strings` for hash and exported symbols for tx order (`V3` hash `4c4fc474c40b64963eb8d78b713b1095fecd72f0` on `chagall`) |
| `IComposer` / `IComposerClient` AIDL hash | `device/native/oneos_headless_composer3.c` | Verify against target guest/host `android.hardware.graphics.composer3-V*-ndk.so` |
| BPF map schema (`map_netd_ingress_discard_map`) | `device/native/oneos_bpf_clone.c`, `device/bin/guest_start_virtual.sh` | Check value size via `bpftool` or kernel/netd map info; use `--a16` (8→4 B) or `--a17` (4→8 B) whenever `GUEST_SDK != HOST_SDK` |
| `FWmark` `ON_CONNECT` payload size | `device/native/oneos_net_proxy.c` | Android 17 `FwmarkServer` requires 52 bytes (16 B `FwmarkCommand` + 36 B zeroed `FwmarkConnectInfo`); shorter payloads return `-74 EBADMSG` |
| `oneos-prop-patch` SDK props | `device/bin/guest_prepare.sh`, `device/bin/guest_start_virtual.sh` | Only patch private tmpfs copies of `/dev/__properties__` when `GUEST_SDK != HOST_SDK` or OEM props conflict |

### Checking `libgui.so` / `framework.jar` Example

```bash
mkdir -p /tmp/oneos-port-probe
adb pull /system/lib64/libgui.so /tmp/oneos-port-probe/
adb pull /system/framework/framework.jar /tmp/oneos-port-probe/
nm -D /tmp/oneos-port-probe/libgui.so | grep -E 'createSurface.*LayerMetadata|LayerMetadataC1Ev'
jadx -d /tmp/oneos-port-probe/fw --single-class android.os.IPowerManager\$Stub /tmp/oneos-port-probe/framework.jar
```

Delete pulled proprietary artifacts when finished; never commit them.

---

## 4. SoC & Vendor Hardware Adaptation

### 4.1 MediaTek vs Qualcomm Snapdragon vs Exynos / Tensor

| Subsystem | MediaTek (`chagall` MT6899 ref) | Qualcomm / Other SoC Guidance |
|---|---|---|
| **Graphics Allocator** | Dynamic lookup under `/vendor/bin/hw/<platform>/android.hardware.graphics.allocator-V*-service-mediatek.*` | Update discovery in `guest_start_virtual.sh` for `qti.hardware.display.allocator` / `arm.mali` / `exynos` allocator binary and required `--run-as` UID/groups/SELinux domain |
| **DMA-BUF Stride** | Cached in `/data/adb/oneos-mi/run/display.stride` | Clear stale `display.stride` when switching hardware; verify `AHardwareBuffer_createFromHandle` clone method |
| **Touchscreen evdev** | `NVTCapacitiveTouchScreen` (`/dev/input/event3`, 100× subpixel `0..126799` × `0..275599`) | Update scoring bonuses in `device/native/oneos_touch_router.c` (`eval_touchscreen()`) only if auto-detection misses the direct touch panel |
| **Power / Volume keypad** | `mtk-pmic-keys` (`/dev/input/event0`) | Verify `WATCHDOG_EVDEV` selects only the real physical keypad (never `uinput-*` or touchscreen) |
| **Host 120 Hz Idle Timer** | HyperOS `MiSurfaceFlingerImpl` drops to 60 Hz after 1100 ms; `notifyPowerBoost(0)` holds 120 Hz while active and drops back to 60 Hz after 2.5 s idle | Keep activity-gated `notifyPowerBoost(0)` in `oneos_display_presenter.cpp`; adjust `HOST_REFRESH_IDLE_TIMEOUT_NS` or OEM refresh setting keys in `g_refresh_keys[]` if needed |
| **Thermal Zones** | `/sys/class/thermal/thermal_zone*` + `/sys/class/power_supply/battery/temp` (filters `-274000`) | Remap zone type names (`CPU`, `GPU`, `SKIN`, `BATTERY`, `POWER_AMPLIFIER`, `SOC`) and thresholds in `thermal_onTransact()` inside `device/native/oneos_apex_stub.c` |
| **Native Mode Brightness Hang** | `libdfintf.so` polls `init.svc.vendor.displayfeatureaidl-hal` + `IDisplayFeature/default` | Stub any OEM display-feature / calibration service that blocks HWC3, and set private `init.svc.<hal>=stopped` in guest tmpfs props |
| **Audio Policy** | `oneos-audio-policy.xml` bind-mounted **only** in Guest Mode (`NATIVE_MODE != 1`) | Keep Native Mode on the vendor's real audio policy XML; tune sample rate/channels in `oneos_audio_sink.c` / `oneos_audio_hal.cpp` if host AAudio rejects 48 kHz stereo |
| **Bluetooth (Native Mode)** | `IBluetoothHci/default` + `IBluetoothAudioProviderFactory/default` inside `android.hardware.audio.service-aidl.mediatek` | Check whether BT Audio AIDL runs in its own binary or inside the audio HAL; pass `--caps BLOCK_SUSPEND,NET_ADMIN,SYS_NICE` via `oneos-zygote-launcher` and keep `bluetooth_on 0` gated to Guest Mode only |
| **Camera (Guest vs Native)** | Guest: `oneos-camera-bridge` → host `ICameraProvider/internal/0`. Native: guest-owned vendor `camerahalserver` + `cameraserver` (Option A) | Match vendor camera daemon name, UID/groups, SELinux domain, and `/data/vendor/camera*` dirs. Mask unavailable vendor Codec2 VINTF XMLs inside the guest so `MediaCodecList` doesn't stall |
| **Native `task_profiles.json`** | Remap `SFMainPolicy`/`SFRenderEnginePolicy` from `system-background` to `top-app` + `--caps SYS_NICE` | Check target `/system/etc/task_profiles.json` and `/vendor/etc/task_profiles.json` to keep SF/RenderEngine off efficiency-only cores |
| **Wi-Fi / Mobile Data / SIM** | Option B (`oneos-net-ctl` + `OneosNetAgent` + `com.oneos.qstiles`). Native Mode hands off Wi-Fi → cellular `ccmni*` | Replace `ccmni` prefix if Qualcomm uses `rmnet_data*` in `oneos_net_ctl.c` (`has_default_route_for_prefix` / `is_iface_up_prefix`) and `OneosNetAgent.java` (`detectActiveIface`) |
| **Host Device Identity** | `src/audit.rs`, `app/.../MainActivity.kt`, `app/.../RomCatalog.kt`, `app/.../build.gradle.kts` | Update device label, codename, default geometry, and tested ROM list |

### 4.2 Native Mode `HOST_STOP_SERVICES` Rules

In `device/bin/guest_start_native.sh` and `device/bin/emergency_restore_host.sh`:
- **Pause only** display, audio, Bluetooth, camera, lights, vibrator, sensors, PQ/color, power-HAL, and `zygote` services that actually exist on the target (`native.stopped` snapshots what was running so restore only restarts those).
- **NEVER stop:** `init`, `adbd`, `netd`, `vold`, `keystore2`, `gatekeeper`, `weaver`, fingerprint/biometrics daemon (e.g. `mfp-daemon`), `servicemanager`, `hwservicemanager`, or KernelSU/temproot services.

---

## 5. Build & Staged Bring-Up Checklist

Always bring up the target **in order** — never jump straight to Native Mode:

1. **Build native helpers & bundle runtime assets:**
   ```bash
   ./scripts/build_native.sh
   cargo build --release
   cargo test --release
   ```
2. **Validate scripts & deploy:**
   ```bash
   for f in device/bin/*.sh; do sh -n "$f"; done && ! grep -q '`' device/bin/guest_start_virtual.sh
   ./target/release/oneos-mi audit
   ./target/release/oneos-mi deploy --repo .
   ```
3. **Non-destructive host checks (zero screen takeover):**
   ```bash
   ./target/release/oneos-mi smoke-test
   ./target/release/oneos-mi ipc-test
   ./target/release/oneos-mi probe-native
   ./target/release/oneos-mi native-ready
   ```
4. **Headless guest boot:** Mount a temp IPC dir and run `guest_start_virtual.sh` without starting `oneos-display-presenter`. Confirm `guest.ready`, `service list`, `logcat` (no crash loops/ANRs), and clean `guest_stop.sh` (`remaining_mounts=0`, `remaining_loops=0`).
5. **Guest Mode (Zero-Stop fullscreen):**
   - Boot with `ONEOS_AUTO_CONFIRM=1` → verify cold boot time, 120 Hz scroll + idle 60 Hz drop (`HOST_REFRESH_IDLE=1`), touch grab/release (`Vol+ & Vol-` 3 s), brightness Binder apply + restore.
   - Verify camera preview + JPEG capture, AAudio output + idle suspend, BT AVRCP `OneosMediaSession`, `IThermal` live temps.
   - Verify `oneos-net-ctl` Wi-Fi/Data toggle, `com.oneos.qstiles` tiles (no dead `cell` tile), `NetworkPickerActivity`, and HTTPS under host Light Doze.
   - Verify Warm Standby `cgroup.freeze=1` (`usage_usec` delta = 0) → warm resume, Power sleep/wake auto-reattach, and **>75 s** watchdog survival with zero `WATCHDOG_TRIGGER=TIMEOUT`.
   - Finish with `guest_stop.sh` and confirm spotless host state.
6. **Native Mode (Direct Hardware):**
   - First confirm `Vol+ & Vol-` 3 s restore works immediately if triggered mid-boot.
   - Verify boot time, direct HWC3 120 Hz (`0` jank frames), brightness slider (no stalls), guest camera, real audio, Bluetooth ON (0 crashes), sensors, `IThermal` live readings + 3–5 min thermal soak.
   - Verify `ONEOS_DATA_SIM=physical|esim` pre-boot handoff and post-restore recovery (`RESTORE_OK=1`, `MOUNTS=0`, `LOOPS=0`, `SELINUX=Enforcing`, host Wi-Fi/Data/SIM/BT/camera/audio healthy).
7. **Companion App (build APK last):**
   ```bash
   cd app && ./gradlew :app:assembleDebug --no-daemon
   adb install -r app/build/outputs/apk/debug/app-debug.apk
   ```
   Verify wide-font wrapping (`FlowRow`), default `auto_confirm=true`, and runtime `.version` + `manifest.sha256` match.

---

## 6. Hard-Won Pitfalls (Quick Lookup)

- **Backtick host-data wipe:** Any `` ` `` inside the double-quoted `unshare -m sh -c "..."` string in `device/bin/guest_start_virtual.sh` executes on the host before `unshare`. Always keep the `! grep -q '`' ...` check in CI and pre-deploy commands.
- **Property labels require tmpfs:** SELinux rejects labeling files on `/data` as `debug_prop` / `build_prop`. Always patch props on a private tmpfs.
- **APEX symlinks need `chcon -Rh`:** Toybox `chcon -R` without `-h` leaves APEX symlinks mislabeled and breaks `linker64` / `audioserver`.
- **Upgraded guest APK stuck with `ECONNREFUSED` on `Socket.createImpl()`:** Android/LineageOS per-app firewall can persist `POLICY_REJECT_ALL (262144)` if an older APK version lacked `INTERNET`. Uninstall + reinstall with `-g` and set `restricted_networking_mode=0` (already automated in `guest_start_virtual.sh`).
- **Dead stock QS `cell` tile ignores `settings put`:** Android 17 SystemUI caches tile state in memory; use `cmd statusbar set-tiles "<filtered>"` instead of `settings put secure sysui_qs_tiles`.
- **HyperOS `IDnsResolver` crash on Native exit:** Run `setprop ctl.restart netd` and wait for a new `netd` PID *before* running `start zygote`.
- **Host SIM restore race on Native exit:** `cmd wifi status` becomes ready *before* `isub` (`SubscriptionManagerService`) registers. Poll `service check isub` and verify `dumpsys isub` `defaultDataSubId` matches the saved original before exiting the restore worker.
- **Double restore overwriting `last_restore.state`:** Keep the `EMERGENCY_RESTORE_HOST_NOOP` guard inside the serialized `restore.lock`.
- **Power-sleep/standby cgroup freeze:** Always write `0` to `/sys/fs/cgroup/oneos_guest/cgroup.freeze` *before* killing processes in `guest_stop.sh`, on warm resume, and before forwarding BT Play in `OneosMediaSession`.
- **Xiaomi/MTK Native Mode AIDL Audio HAL & 60→120 Hz panel desync:** If `dumpsys media.audio_policy` falls back to `AudioPolicyConfig::setDefault` (causing `STREAM_MUSIC Max: 0` / dead volume buttons), check `audioserver` startup logcat for OEM extensions returned by `IConfig/default`. On HyperOS 4 (`chagall`), patch a private guest `u:object_r:exported_system_prop:s0` (`ro.miui.ui.version.code=0` to skip `multiroute`, `ro.miui.audio.policy.engine.odm=false`, `ro.miui.support_submix_multichannel=false` to skip `r_submix` mask `0x63f`), strip unsupported codecs (e.g. `AUDIO_FORMAT_MIHC`), and sanitize ODM `stream_volumes` XML to the 5 AOSP `deviceCategory` values with curve indices `≤ 100`. For boot-time 60 Hz panel desync (`trackPendingFrame: Too many pending frames`, 16.6 ms `DisplayPresentTime`), bind guest HWC/SF PIDs to vendor priority proc nodes and bounce `min/peak_refresh_rate` `60 → <hz>` after `guest.ready`.
- **Guest `nsenter` PID:** Use `ps -ef | grep OneosNetAgent` (or `oneos-apex-stub`) and `nsenter -t <pid> -m` when probing guest services; `run/guest.pid` is the outer `setsid` shell.

---

## 7. Repository Map

```
AGENTS.md                      This porting guide
README.md                      Overview, verified metrics, CLI/app usage
SECURITY.md                    Zero-brick & locked-bootloader safety invariants
CREDITS.md                     Upstream attribution
src/                           Rust host CLI (`oneos-mi`)
scripts/build_native.sh        NDK + AIDL + Java/DEX + qstiles APK build & asset bundler
device/bin/                    POSIX shell runtime (container, fullscreen, native, restore)
device/native/                 ARM64 C/C++ helpers & AIDL sources
device/java/                   Guest `OneosNetAgent` & host `OneosMediaSession`
device/qstiles/                Guest Quick Settings tiles & `NetworkPickerActivity` APK
device/camera_cfg/             Optional Oplus camera config assets
app/                           Kotlin / Jetpack Compose Companion App (`com.ervinos.launcher`)
.github/workflows/ci.yml       Shell syntax, backtick guard, and Rust test CI
```
