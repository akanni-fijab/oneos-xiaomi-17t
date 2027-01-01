# Security & Zero-Brick Policy (Xiaomi 17T / HyperOS 4 / `shark-en` Temproot)

`oneos-xiaomi-17t` enforces strict zero-brick and temproot-preservation invariants:

1. **No Partition Writes:** Never invokes `fastboot`, `dd` to block devices, or writes to `/dev/block/by-name/*`.
2. **Read-Only Host Partitions:** `/system`, `/vendor`, `/product`, `/system_ext`, and `/odm` are never remounted read-write.
3. **Single-Directory Containment:** All runtime state lives exclusively under `/data/adb/oneos-mi/` (never touches `/data/adb/ksu`, `/data/adb/modules`, `/data/adb/service.d`, or `shark-en` state).
   - Emergency recovery: `adb shell su -M -c "rm -rf /data/adb/oneos-mi"` + reboot.
4. **No Persistent Boot Hooks:** Nothing is placed in `/data/adb/post-fs-data.d` or `/data/adb/service.d`.
5. **Symlink & Escape Guards:** Every path under `/data/adb/oneos-mi/` is verified not to be a symlink, host `/dev/block/*` is hidden inside guests (except an isolated 512 KiB fake FRP loop file), and `/proc/sysrq-trigger` is masked with `/dev/null`.
6. **PII Redaction:** `oneos-mi audit` and `oneos-mi logs` redact serial numbers, IPv4 addresses, MAC addresses, IMEIs, and Wi-Fi SSIDs.
7. **Locked Bootloader & `shark-en` KernelSU Temproot Invariants:**
   - **Never** write to `persist.*` properties or modify host `/data/property`.
   - **Never** expose host `gatekeeper`, `weaver`, `keystore2`, `vold`, or `/data/system*` to any guest container.
   - **Always** isolate guest Binder IPC via its own `binderfs` mount under `/data/adb/oneos-mi/run/binderfs`.
   - **Never** invoke `reboot`, `svc power reboot`, or `sys.powerctl` — host HyperOS 4 stays alive so `shark-en` temproot is preserved across guest sessions, and a manual reboot drops temproot back to untouched stock HyperOS 4.
