use crate::adb::AdbClient;
use crate::redact::redact_pii;
use anyhow::{bail, Context, Result};
use sha2::{Digest, Sha256};
use std::fs;
use std::path::{Path, PathBuf};

pub const DEVICE_ROOT: &str = "/data/adb/oneos-mi";
pub const DEVICE_BIN: &str = "/data/adb/oneos-mi/bin";

const ESSENTIAL_RUNTIME_FILES: &[&str] = &[
    "guest_start_virtual.sh",
    "guest_start_fullscreen.sh",
    "guest_start_native.sh",
    "emergency_restore_host.sh",
    "guest_stop.sh",
    "cleanup.sh",
    "oneos-watchdog",
    "oneos-apex-stub",
    "oneos-zygote-launcher",
    "oneos-camera-provider",
    "oneos-camera-bridge",
    "oneos-net-proxy",
];

fn sha256_hex(bytes: &[u8]) -> String {
    let mut hasher = Sha256::new();
    hasher.update(bytes);
    format!("{:x}", hasher.finalize())
}

fn validate_runtime_filename(name: &str) -> Result<()> {
    if name.is_empty()
        || !name
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-'))
    {
        bail!("Refusing unsafe runtime filename `{name}` (allowed: [A-Za-z0-9._-])");
    }
    Ok(())
}

fn list_shell_scripts(dir: &Path) -> Result<Vec<(String, PathBuf)>> {
    let mut files = Vec::new();
    for entry in
        fs::read_dir(dir).with_context(|| format!("Failed to read directory {}", dir.display()))?
    {
        let entry = entry?;
        if !entry.file_type()?.is_file() {
            continue;
        }
        let name = entry.file_name().to_string_lossy().into_owned();
        if !name.ends_with(".sh") {
            continue;
        }
        validate_runtime_filename(&name)?;
        files.push((name, entry.path()));
    }
    files.sort_by(|a, b| a.0.cmp(&b.0));
    Ok(files)
}

fn list_native_files(dir: &Path) -> Result<Vec<(String, PathBuf)>> {
    let mut files = Vec::new();
    for entry in
        fs::read_dir(dir).with_context(|| format!("Failed to read directory {}", dir.display()))?
    {
        let entry = entry?;
        if !entry.file_type()?.is_file() {
            continue;
        }
        let name = entry.file_name().to_string_lossy().into_owned();
        validate_runtime_filename(&name)?;
        files.push((name, entry.path()));
    }
    files.sort_by(|a, b| a.0.cmp(&b.0));
    Ok(files)
}

fn device_file_exists(adb: &AdbClient, path: &str) -> Result<bool> {
    let out = adb.su_script(&format!("if [ -f {path} ]; then echo 1; else echo 0; fi"))?;
    Ok(out.trim() == "1")
}

/// Pushes a file to a staging path, verifies its remote SHA-256 before touching the
/// installed copy, then atomically moves it into `/data/adb/oneos-mi/bin/`.
fn install_staged(
    adb: &AdbClient,
    local_path: &Path,
    remote_name: &str,
    bytes: &[u8],
    mode: &str,
) -> Result<String> {
    let expected = sha256_hex(bytes);
    let stage_remote = format!("/data/local/tmp/.oneos_stage_{remote_name}");
    adb.push(local_path, &stage_remote)?;

    let actual = adb
        .su_script(&format!("sha256sum {stage_remote} | awk '{{print $1}}'"))?
        .trim()
        .to_string();
    if actual != expected {
        let _ = adb.su_script(&format!("rm -f {stage_remote}"));
        bail!(
            "SHA-256 mismatch for {remote_name}: expected {expected}, got {actual}; removed {stage_remote}, installed {DEVICE_BIN}/{remote_name} left untouched"
        );
    }

    adb.su_script(&format!(
        "mv -f {stage_remote} {DEVICE_BIN}/{remote_name}\nchmod {mode} {DEVICE_BIN}/{remote_name}\nchown 0:0 {DEVICE_BIN}/{remote_name}"
    ))?;
    Ok(expected)
}

/// Deploys all `device/bin/*.sh` scripts and `device/native/out/*` helpers into
/// `/data/adb/oneos-mi/bin/` with staged SHA-256 verification.
pub fn deploy_runtime(adb: &AdbClient, repo_dir: &Path) -> Result<()> {
    let local_bin = repo_dir.join("device").join("bin");
    let local_native_out = repo_dir.join("device").join("native").join("out");
    if !local_bin.is_dir() {
        bail!(
            "Local device runtime dir not found: {}",
            local_bin.display()
        );
    }
    if !local_native_out.is_dir() {
        bail!(
            "Local native out dir not found: {}",
            local_native_out.display()
        );
    }

    let missing: Vec<&str> = ESSENTIAL_RUNTIME_FILES
        .iter()
        .copied()
        .filter(|name| !local_bin.join(name).is_file() && !local_native_out.join(name).is_file())
        .collect();
    if !missing.is_empty() {
        bail!(
            "Missing essential runtime file(s) in device/bin or device/native/out:\n  - {}",
            missing.join("\n  - ")
        );
    }

    let scripts = list_shell_scripts(&local_bin)?;
    let natives = list_native_files(&local_native_out)?;

    adb.su_script(&format!(
        "mkdir -p {DEVICE_BIN} {DEVICE_ROOT}/guests {DEVICE_ROOT}/run {DEVICE_ROOT}/logs\nchmod 0700 {DEVICE_ROOT}"
    ))?;

    for (name, local_file) in scripts {
        let bytes = fs::read(&local_file)
            .with_context(|| format!("Failed to read {}", local_file.display()))?;
        // Normalize CRLF -> LF before hashing and deploying to Android
        let lf_bytes: Vec<u8> = bytes.into_iter().filter(|&b| b != b'\r').collect();
        let tmp_local = std::env::temp_dir().join(format!("oneos-mi-{name}"));
        fs::write(&tmp_local, &lf_bytes)
            .with_context(|| format!("Failed to write {}", tmp_local.display()))?;
        let result = install_staged(adb, &tmp_local, &name, &lf_bytes, "0755");
        let _ = fs::remove_file(&tmp_local);
        let expected = result?;
        println!(
            "[OK] deployed {DEVICE_BIN}/{name} (sha256: {}..)",
            &expected[..12]
        );
    }

    for (name, local_file) in natives {
        let bytes = fs::read(&local_file)
            .with_context(|| format!("Failed to read {}", local_file.display()))?;
        let expected = install_staged(adb, &local_file, &name, &bytes, "0755")?;
        println!(
            "[OK] deployed {DEVICE_BIN}/{name} (sha256: {}..)",
            &expected[..12]
        );
    }

    let version_file = repo_dir
        .join("app")
        .join("app")
        .join("src")
        .join("main")
        .join("assets")
        .join("runtime")
        .join("version.txt");
    if version_file.is_file() {
        let raw = fs::read_to_string(&version_file)
            .with_context(|| format!("Failed to read {}", version_file.display()))?;
        let version = raw.trim();
        if version.is_empty() {
            bail!("Runtime version file is empty: {}", version_file.display());
        }
        let version_bytes = format!("{version}\n").into_bytes();
        let tmp_local =
            std::env::temp_dir().join(format!("oneos-mi-version-{}", std::process::id()));
        fs::write(&tmp_local, &version_bytes)
            .with_context(|| format!("Failed to write {}", tmp_local.display()))?;
        let result = install_staged(adb, &tmp_local, ".version", &version_bytes, "0644");
        let _ = fs::remove_file(&tmp_local);
        result?;
        println!("[OK] installed runtime version {version} -> {DEVICE_BIN}/.version");
    } else {
        println!("[..] no bundled version.txt found; skipped {DEVICE_BIN}/.version");
    }

    // Keep the on-device asset manifest in sync so `sha256sum -c manifest.sha256` works.
    let manifest_file = repo_dir
        .join("app")
        .join("app")
        .join("src")
        .join("main")
        .join("assets")
        .join("runtime")
        .join("manifest.sha256");
    if manifest_file.is_file() {
        let bytes = fs::read(&manifest_file)
            .with_context(|| format!("Failed to read {}", manifest_file.display()))?;
        install_staged(adb, &manifest_file, "manifest.sha256", &bytes, "0644")?;
        println!("[OK] installed runtime manifest -> {DEVICE_BIN}/manifest.sha256");
    }
    Ok(())
}

/// Runs the non-destructive isolated binderfs + mount-ns smoke test on device.
pub fn run_smoke_test(adb: &AdbClient) -> Result<()> {
    let out = adb.su_script(&format!("/system/bin/sh {DEVICE_BIN}/smoke_test.sh"))?;
    println!("{}", redact_pii(&out));
    Ok(())
}

/// Runs the non-destructive isolated 2nd servicemanager IPC test on device.
pub fn run_ipc_test(adb: &AdbClient) -> Result<()> {
    let out = adb.su_script(&format!("/system/bin/sh {DEVICE_BIN}/binder_ipc_test.sh"))?;
    println!("{}", redact_pii(&out));
    Ok(())
}

/// Runs non-destructive dry-run verification of all Phase 2 native helpers on device.
pub fn run_probe_native(adb: &AdbClient) -> Result<()> {
    let out = adb.su_script(&format!(
        "ONEOS_DRY_RUN=1 /system/bin/sh {DEVICE_BIN}/guest_start_fullscreen.sh"
    ))?;
    println!("{}", redact_pii(&out));
    Ok(())
}

/// Validates and pushes a raw ext4/erofs guest system.img strictly into /data/adb/oneos-mi/guests/<guest>/.
pub fn import_guest_image(adb: &AdbClient, guest: &str, image_path: &Path) -> Result<()> {
    validate_guest_name(guest)?;
    if !image_path.is_file() {
        bail!("Guest image file not found: {}", image_path.display());
    }
    // Check first 4 bytes for Android sparse header (0xed26ff3a little-endian: 3a ff 26 ed)
    let mut header = [0u8; 4];
    {
        use std::io::Read;
        let mut f = fs::File::open(image_path)?;
        f.read_exact(&mut header)?;
    }
    if header == [0x3a, 0xff, 0x26, 0xed] {
        bail!(
            "{} is an Android sparse image (magic 0xed26ff3a). Convert it to a raw image first:\n  simg2img {} system.raw.img",
            image_path.display(),
            image_path.display()
        );
    }

    let remote_stage = format!("/data/local/tmp/.oneos_import_{guest}.img");
    let remote_dir = format!("{DEVICE_ROOT}/guests/{guest}");
    let remote_dst = format!("{remote_dir}/system.img");

    println!("[..] pushing {} -> {remote_stage}", image_path.display());
    adb.push(image_path, &remote_stage)?;
    let out = adb.su_script(&format!(
        "mkdir -p {remote_dir}\nmv -f {remote_stage} {remote_dst}\nchmod 0644 {remote_dst}\nchown 0:0 {remote_dst}\nls -lh {remote_dst}"
    ))?;
    println!(
        "[OK] guest `{guest}` installed:\n{}",
        redact_pii(&out).trim()
    );
    Ok(())
}

/// Runs the read-only Native Mode readiness and host-health check on device.
pub fn run_native_ready(adb: &AdbClient) -> Result<()> {
    let script = format!("{DEVICE_BIN}/native_ready.sh");
    if !device_file_exists(adb, &script)? {
        bail!(
            "Native readiness script not found on device: {script} (run `oneos-mi deploy --repo .` first)"
        );
    }
    let out = adb.su_script(&format!("/system/bin/sh {script}"))?;
    println!("{}", redact_pii(&out));
    Ok(())
}

/// Restores HyperOS 4 userspace/HALs without rebooting via the emergency restore script.
pub fn restore_host(adb: &AdbClient) -> Result<()> {
    let script = format!("{DEVICE_BIN}/emergency_restore_host.sh");
    if !device_file_exists(adb, &script)? {
        bail!(
            "Emergency host restore script not found on device: {script} (run `oneos-mi deploy --repo .` first)"
        );
    }
    let out = adb.su_script(&format!("/system/bin/sh {script}"))?;
    println!("{}", redact_pii(&out));
    Ok(())
}

pub fn start_guest(
    adb: &AdbClient,
    guest: &str,
    mode: &str,
    timeout_secs: u32,
    refresh_hz: u32,
    standby: bool,
    dry_run: bool,
    auto_confirm: bool,
) -> Result<()> {
    validate_guest_name(guest)?;
    let ac = if auto_confirm { 1 } else { 0 };
    match mode {
        "virtual" => {
            let cmd = format!(
                "ONEOS_GUEST={guest} ONEOS_TIMEOUT={timeout_secs} /system/bin/sh {DEVICE_BIN}/guest_start_virtual.sh"
            );
            let out = adb.su_script(&cmd)?;
            println!("{}", redact_pii(&out));
        }
        "fullscreen" => {
            let dry = if dry_run { 1 } else { 0 };
            let sb = if standby { 1 } else { 0 };
            let cmd = format!(
                "ONEOS_GUEST={guest} ONEOS_TIMEOUT={timeout_secs} ONEOS_REFRESH_HZ={refresh_hz} ONEOS_STANDBY={sb} ONEOS_DRY_RUN={dry} ONEOS_AUTO_CONFIRM={ac} /system/bin/sh {DEVICE_BIN}/guest_start_fullscreen.sh"
            );
            let out = adb.su_script(&cmd)?;
            println!("{}", redact_pii(&out));
        }
        "native" => {
            if dry_run {
                println!(
                    "[..] Native Mode dry-run: running read-only readiness check only (HyperOS 4 stays running; guest not launched)"
                );
                run_native_ready(adb)?;
            } else {
                let cmd = format!(
                    "ONEOS_GUEST={guest} ONEOS_TIMEOUT={timeout_secs} ONEOS_REFRESH_HZ={refresh_hz} ONEOS_AUTO_CONFIRM={ac} /system/bin/sh {DEVICE_BIN}/guest_start_native.sh"
                );
                let out = adb.su_script(&cmd)?;
                println!("{}", redact_pii(&out));
            }
        }
        other => bail!("Unsupported mode `{other}`. Use `virtual`, `fullscreen`, or `native`."),
    }
    Ok(())
}

pub fn confirm_session(adb: &AdbClient) -> Result<()> {
    adb.su_script(&format!(
        "mkdir -p {DEVICE_ROOT}/run && touch {DEVICE_ROOT}/run/watchdog.confirm && echo WATCHDOG_CONFIRM_WRITTEN=1"
    ))?;
    println!(
        "[OK] fullscreen session confirmed (60s timer disarmed; Vol+ & Vol- 3s remains active)"
    );
    Ok(())
}

pub fn stop_guest(adb: &AdbClient) -> Result<()> {
    let out = adb.su_script(&format!("/system/bin/sh {DEVICE_BIN}/guest_stop.sh"))?;
    println!("{}", redact_pii(&out));
    Ok(())
}

pub fn pull_logs(adb: &AdbClient, out_dir: &Path) -> Result<PathBuf> {
    fs::create_dir_all(out_dir)?;
    let script = format!(
        "echo '=== ONEOS RUNTIME LOGS ==='\nfor f in {DEVICE_ROOT}/logs/*.log; do [ -f \"$f\" ] && echo \"--- $f ---\" && tail -n 200 \"$f\"; done\necho '=== RECENT LOGCAT (ERROR/WARN) ==='\n/system/bin/logcat -d -t 150 *:W 2>/dev/null || true\necho '=== RECENT DMESG ==='\ndmesg | tail -n 80 2>/dev/null || true"
    );
    let raw = adb.su_script(&script)?;
    let redacted = redact_pii(&raw);
    let out_file = out_dir.join("oneos-mi-session.log");
    fs::write(&out_file, &redacted)?;
    println!("[OK] saved redacted logs -> {}", out_file.display());
    Ok(out_file)
}

pub fn capture_screenshot(adb: &AdbClient, out_path: &Path) -> Result<()> {
    if let Some(parent) = out_path.parent() {
        if !parent.as_os_str().is_empty() {
            fs::create_dir_all(parent)?;
        }
    }
    let png = adb.exec_out(&["screencap", "-p"])?;
    if png.len() < 8 || &png[0..8] != b"\x89PNG\r\n\x1a\n" {
        bail!(
            "Device did not return a valid PNG stream (got {} bytes)",
            png.len()
        );
    }
    fs::write(out_path, &png)?;
    println!(
        "[OK] screenshot saved -> {} ({} bytes)",
        out_path.display(),
        png.len()
    );
    Ok(())
}

pub fn cleanup_all(adb: &AdbClient, confirm: bool) -> Result<()> {
    if !confirm {
        bail!("Refusing to remove {DEVICE_ROOT} without `--yes`. Re-run with `oneos-mi cleanup --yes`.");
    }
    let script = format!(
        "if [ -x {DEVICE_BIN}/cleanup.sh ]; then /system/bin/sh {DEVICE_BIN}/cleanup.sh --yes; else rm -rf {DEVICE_ROOT}; fi"
    );
    let out = adb.su_script(&script)?;
    println!("{}", redact_pii(&out));
    Ok(())
}

pub fn validate_guest_name(name: &str) -> Result<()> {
    if name.is_empty()
        || name.len() > 32
        || !name
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '_')
    {
        bail!("Invalid guest name `{name}` (use only [a-zA-Z0-9_-], max 32 chars)");
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_path_traversal_guest_names() {
        assert!(validate_guest_name("aosp16").is_ok());
        assert!(validate_guest_name("pixel-16_beta").is_ok());
        assert!(validate_guest_name("../data").is_err());
        assert!(validate_guest_name("aosp/16").is_err());
        assert!(validate_guest_name("").is_err());
    }

    #[test]
    fn validates_runtime_filenames() {
        assert!(validate_runtime_filename("guest_start_native.sh").is_ok());
        assert!(validate_runtime_filename("oneos-net-agent.dex").is_ok());
        assert!(validate_runtime_filename("../evil.sh").is_err());
        assert!(validate_runtime_filename("bad name.sh").is_err());
        assert!(validate_runtime_filename("x;rm.sh").is_err());
        assert!(validate_runtime_filename("").is_err());
    }

    #[test]
    fn lists_scripts_and_native_files_sorted() {
        let dir = std::env::temp_dir().join(format!("oneos-mi-list-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        fs::write(dir.join("z.sh"), b"").unwrap();
        fs::write(dir.join("a.sh"), b"").unwrap();
        fs::write(dir.join("helper"), b"x").unwrap();
        fs::create_dir(dir.join("nested")).unwrap();

        let scripts = list_shell_scripts(&dir).unwrap();
        let script_names: Vec<&str> = scripts.iter().map(|(n, _)| n.as_str()).collect();
        assert_eq!(script_names, vec!["a.sh", "z.sh"]);

        let natives = list_native_files(&dir).unwrap();
        let native_names: Vec<&str> = natives.iter().map(|(n, _)| n.as_str()).collect();
        assert_eq!(native_names, vec!["a.sh", "helper", "z.sh"]);

        let _ = fs::remove_dir_all(&dir);
    }
}
