package com.ervinos.launcher

import android.content.Context
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.File

data class RuntimeInstallResult(
    val ok: Boolean,
    val message: String,
    val installedCount: Int = 0,
    val alreadyUpToDate: Boolean = false,
)

/**
 * Extracts and installs the bundled ARM64 native helpers + POSIX runtime scripts from
 * APK `assets/runtime/` strictly into `/data/adb/oneos-mi/bin/` with SHA-256 verification.
 * Makes the Android app 100% standalone (zero PC CLI required).
 */
object RuntimeInstaller {
    private const val BASE = "/data/adb/oneos-mi"
    private const val BIN = "$BASE/bin"
    private const val ASSET_DIR = "runtime"

    fun bundledVersion(context: Context): String {
        return try {
            context.assets.open("$ASSET_DIR/version.txt").bufferedReader().use { it.readText().trim() }
        } catch (_: Throwable) {
            "unknown"
        }
    }

    suspend fun ensureInstalled(context: Context, force: Boolean = false): RuntimeInstallResult =
        withContext(Dispatchers.IO) {
            val wantVersion = bundledVersion(context)
            if (wantVersion == "unknown") {
                return@withContext RuntimeInstallResult(
                    ok = false,
                    message = "APK is missing bundled runtime assets.",
                )
            }

            if (!force) {
                val (chkRc, chkOut) = RootShell.execSu(
                    """
                    if [ -f "$BIN/.version" ] && [ -x "$BIN/guest_start_virtual.sh" ] && [ -x "$BIN/guest_start_fullscreen.sh" ] && [ -x "$BIN/guest_start_native.sh" ] && [ -x "$BIN/emergency_restore_host.sh" ] && [ -x "$BIN/guest_prepare.sh" ] && [ -x "$BIN/guest_stop.sh" ] && [ -x "$BIN/cleanup.sh" ] && [ -x "$BIN/session_state.sh" ] && [ -x "$BIN/native_ready.sh" ] && [ -x "$BIN/oneos-display-presenter" ] && [ -x "$BIN/oneos-simg2img" ] && [ -x "$BIN/oneos-net-proxy" ] && [ -x "$BIN/oneos-watchdog" ] && [ -x "$BIN/oneos-apex-stub" ] && [ -x "$BIN/oneos-zygote-launcher" ] && [ -x "$BIN/oneos-camera-provider" ] && [ -x "$BIN/oneos-camera-bridge" ] && [ -f "$BIN/oneos-net-agent.dex" ] && [ -f "$BIN/libqti_performance.so" ] && [ -f "$BIN/oplus_camera_config" ]; then
                        cat "$BIN/.version"
                    fi
                    """.trimIndent(),
                    15_000L,
                )
                if (chkRc == 0 && chkOut.trim() == wantVersion) {
                    return@withContext RuntimeInstallResult(
                        ok = true,
                        message = "Runtime up to date (${wantVersion.take(10)})",
                        alreadyUpToDate = true,
                    )
                }
            }

            val assetList = try {
                context.assets.list(ASSET_DIR)?.toList().orEmpty()
            } catch (t: Throwable) {
                return@withContext RuntimeInstallResult(
                    ok = false,
                    message = "Failed listing APK runtime assets: ${t.message}",
                )
            }
            if (assetList.isEmpty()) {
                return@withContext RuntimeInstallResult(
                    ok = false,
                    message = "No bundled runtime files found in APK.",
                )
            }

            val stageDir = File(context.cacheDir, "oneos_runtime_stage_${System.nanoTime()}")
            stageDir.deleteRecursively()
            stageDir.mkdirs()

            var copied = 0
            try {
                for (name in assetList) {
                    if (name == "manifest.sha256" || name == "version.txt") continue
                    val outFile = File(stageDir, name)
                    context.assets.open("$ASSET_DIR/$name").use { inp ->
                        outFile.outputStream().use { out ->
                            inp.copyTo(out)
                        }
                    }
                    copied++
                }
                val manifestFile = File(stageDir, "manifest.sha256")
                context.assets.open("$ASSET_DIR/manifest.sha256").use { inp ->
                    manifestFile.outputStream().use { out -> inp.copyTo(out) }
                }

                val stagePath = stageDir.absolutePath
                val installCmd = """
                    set -e
                    mkdir -p "$BIN" "$BASE/guests" "$BASE/run" "$BASE/logs"
                    chmod 0700 "$BASE"
                    for f in "$stagePath"/*; do
                        bn=$(basename "${'$'}f")
                        [ "${'$'}bn" = "manifest.sha256" ] && continue
                        cp -f "${'$'}f" "$BIN/${'$'}bn"
                        chown 0:0 "$BIN/${'$'}bn"
                        case "${'$'}bn" in
                            *.dex|*.apk|*.protobuf|*_config|quick_visibility_white_list) chmod 0644 "$BIN/${'$'}bn" ;;
                            *)     chmod 0755 "$BIN/${'$'}bn" ;;
                        esac
                    done
                    cd "$BIN"
                    sha256sum -c "$stagePath/manifest.sha256" >/dev/null
                    cp -f "$stagePath/manifest.sha256" "$BIN/manifest.sha256"
                    chown 0:0 "$BIN/manifest.sha256"
                    chmod 0644 "$BIN/manifest.sha256"
                    printf '%s\n' "$wantVersion" > "$BIN/.version"
                    chmod 0644 "$BIN/.version"
                    echo "RUNTIME_INSTALL_OK count=$copied version=$wantVersion"
                """.trimIndent()

                val (rc, out) = RootShell.execSu(installCmd, 60_000L)
                if (rc != 0 || !out.contains("RUNTIME_INSTALL_OK")) {
                    return@withContext RuntimeInstallResult(
                        ok = false,
                        message = "Runtime install failed (rc=$rc): ${out.trim().takeLast(240)}",
                    )
                }
                RuntimeInstallResult(
                    ok = true,
                    message = "Installed $copied runtime files (SHA-256 verified)",
                    installedCount = copied,
                )
            } catch (t: Throwable) {
                RuntimeInstallResult(
                    ok = false,
                    message = "Runtime install error: ${t.message}",
                )
            } finally {
                stageDir.deleteRecursively()
            }
        }
}
