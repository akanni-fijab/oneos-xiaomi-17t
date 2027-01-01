mod adb;
mod audit;
mod redact;
mod runtime;

use adb::AdbClient;
use anyhow::Result;
use clap::{Parser, Subcommand};
use std::path::PathBuf;

#[derive(Parser)]
#[command(
    name = "oneos-mi",
    version,
    about = "OneOS Xiaomi 17T — Zero-brick containerized multi-OS controller for HyperOS 4 (chagall) + shark-en KernelSU temproot"
)]
struct Cli {
    /// Optional ADB device serial/transport
    #[arg(short, long, global = true)]
    serial: Option<String>,

    #[command(subcommand)]
    command: Commands,
}

#[derive(Subcommand)]
enum Commands {
    /// Read-only hardware, kernel, namespace, binderfs, ABI, and HAL audit
    Audit {
        /// Output machine-readable JSON instead of human summary
        #[arg(long)]
        json: bool,
    },
    /// Deploy POSIX runtime scripts + ARM64 native helpers into /data/adb/oneos-mi/bin/ (SHA-256 verified)
    Deploy {
        /// Path to oneos-xiaomi-17t repository root (default: current directory)
        #[arg(long, default_value = ".")]
        repo: PathBuf,
    },
    /// Run non-destructive isolated binderfs + mount-ns smoke test on device
    SmokeTest,
    /// Run non-destructive isolated 2nd servicemanager Binder IPC test on device
    IpcTest,
    /// Run non-destructive Phase 2 native helper probe (display ABI, Mali DMA-BUF clone, EGL blit, NVT touch, watchdog, camera, audio)
    ProbeNative,
    /// Import a raw ext4/erofs guest system.img into /data/adb/oneos-mi/guests/<guest>/system.img
    ImportGuest {
        /// Guest profile name (e.g. aosp17, lineageos24, pixelos17, coloros17)
        guest: String,
        /// Path to local raw (unsparsed) system.img file
        image: PathBuf,
    },
    /// Start a guest container (`fullscreen` Guest Mode / Zero-Stop and `native` Direct Hardware Mode are verified on LineageOS 24; `virtual` is headless)
    Start {
        /// Guest profile name under /data/adb/oneos-mi/guests/<name>
        guest: String,
        /// Launch mode: `fullscreen` (Guest Mode / Zero-Stop), `native` (Direct Hardware; pauses HyperOS 4 and restores it on exit), or `virtual` (headless)
        #[arg(long, default_value = "virtual")]
        mode: String,
        /// Auto-return watchdog timeout in seconds
        #[arg(long, default_value_t = 60)]
        timeout: u32,
        /// Target refresh rate in Hz for fullscreen/native mode (30, 60, 90, or 120)
        #[arg(long, default_value_t = 120)]
        hz: u32,
        /// Perform Full Stop on return to HyperOS 4 instead of keeping guest warm in <1s Standby
        #[arg(long)]
        cold_stop: bool,
        /// Verify components without taking over screen or grabbing touch (native: runs native-ready only)
        #[arg(long)]
        dry_run: bool,
        /// Auto-confirm the session (default true; disarms unconfirmed auto-return timer; Vol+&Vol- 3s stays active)
        #[arg(long, default_value_t = true, num_args = 0..=1, default_missing_value = "true", action = clap::ArgAction::Set)]
        auto_confirm: bool,
    },
    /// Run read-only Native Mode readiness and host-health check
    NativeReady,
    /// Restore HyperOS 4 userspace/HALs without reboot (emergency restore script)
    RestoreHost,
    /// Confirm active fullscreen session (disarms 60s auto-return; Vol+&Vol- 3s stays active)
    Confirm,
    /// Safely stop active guest container and release mounts/loops
    Stop,
    /// Pull redacted guest runtime logs, recent logcat, and dmesg to host
    Logs {
        #[arg(long, default_value = "logs")]
        out_dir: PathBuf,
    },
    /// Capture device/guest screenshot directly to host as PNG
    Screenshot {
        #[arg(long, default_value = "captures/screen.png")]
        out: PathBuf,
    },
    /// Stop all guest processes/mounts and remove /data/adb/oneos-mi completely
    Cleanup {
        /// Required confirmation flag
        #[arg(long)]
        yes: bool,
    },
}

fn main() -> Result<()> {
    let cli = Cli::parse();
    let adb = AdbClient::new(cli.serial);

    match cli.command {
        Commands::Audit { json } => {
            audit::run_audit(&adb, json)?;
        }
        Commands::Deploy { repo } => {
            runtime::deploy_runtime(&adb, &repo)?;
        }
        Commands::SmokeTest => {
            runtime::run_smoke_test(&adb)?;
        }
        Commands::IpcTest => {
            runtime::run_ipc_test(&adb)?;
        }
        Commands::ProbeNative => {
            runtime::run_probe_native(&adb)?;
        }
        Commands::ImportGuest { guest, image } => {
            runtime::import_guest_image(&adb, &guest, &image)?;
        }
        Commands::Start {
            guest,
            mode,
            timeout,
            hz,
            cold_stop,
            dry_run,
            auto_confirm,
        } => {
            runtime::start_guest(
                &adb,
                &guest,
                &mode,
                timeout,
                hz,
                !cold_stop,
                dry_run,
                auto_confirm,
            )?;
        }
        Commands::NativeReady => {
            runtime::run_native_ready(&adb)?;
        }
        Commands::RestoreHost => {
            runtime::restore_host(&adb)?;
        }
        Commands::Confirm => {
            runtime::confirm_session(&adb)?;
        }
        Commands::Stop => {
            runtime::stop_guest(&adb)?;
        }
        Commands::Logs { out_dir } => {
            runtime::pull_logs(&adb, &out_dir)?;
        }
        Commands::Screenshot { out } => {
            runtime::capture_screenshot(&adb, &out)?;
        }
        Commands::Cleanup { yes } => {
            runtime::cleanup_all(&adb, yes)?;
        }
    }
    Ok(())
}
