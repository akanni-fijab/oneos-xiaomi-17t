package com.ervinos.launcher

import android.content.Context
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.BufferedReader
import java.io.File
import java.io.InputStreamReader
import java.util.concurrent.TimeUnit

data class InstalledGuest(
    val id: String,
    val title: String,
    val subtitle: String,
    val sizeLabel: String,
    val sdkLabel: String,
)

data class ErvinStatus(
    val hasRoot: Boolean = false,
    val runtimeInstalled: Boolean = false,
    val runtimeVersion: String = "",
    val isWarmStandby: Boolean = false,
    val activeGuest: String = "",
    val guestRamMb: Long = 0L,
    val dataFreeLabel: String = "",
    val hasCameraBridge: Boolean = false,
    val hasNetAgent: Boolean = false,
    val hasAudioSink: Boolean = false,
    val deviceLabel: String = "Xiaomi 17T (chagall)",
    val hyperOsLabel: String = "HyperOS 4 • Android 17",
    val rootLabel: String = "KernelSU (shark-en)",
    val displayLabel: String = "1268×2756",
    val installedGuests: List<InstalledGuest> = emptyList(),
    val downloadedArchives: Set<String> = emptySet(),
    val nativeActive: Boolean = false,
    val lastRestoreInfo: String = "",
)

object RootShell {
    private const val BASE = "/data/adb/oneos-mi"

    private fun runProcess(args: List<String>, timeoutMs: Long): Pair<Int, String> {
        return try {
            val pb = ProcessBuilder(args)
            pb.redirectErrorStream(true)
            val proc = pb.start()
            val out = StringBuilder()
            val reader = Thread {
                try {
                    BufferedReader(InputStreamReader(proc.inputStream)).use { br ->
                        var line: String?
                        while (br.readLine().also { line = it } != null) {
                            out.append(line).append('\n')
                        }
                    }
                } catch (_: Throwable) {
                }
            }
            reader.isDaemon = true
            reader.start()
            val finished = proc.waitFor(timeoutMs, TimeUnit.MILLISECONDS)
            if (!finished) {
                proc.destroyForcibly()
                reader.join(500)
                return -2 to "Timed out after ${timeoutMs}ms"
            }
            reader.join(500)
            proc.exitValue() to out.toString()
        } catch (t: Throwable) {
            -1 to (t.message ?: "process failed")
        }
    }

    suspend fun execSu(script: String, timeoutMs: Long = 25_000L): Pair<Int, String> =
        withContext(Dispatchers.IO) {
            val primary = runProcess(listOf("su", "-M", "-c", script), timeoutMs)
            if (primary.first != 0 &&
                (primary.second.contains("unknown option") || primary.second.contains("Usage: su"))
            ) {
                runProcess(listOf("su", "-c", script), timeoutMs)
            } else {
                primary
            }
        }

    private fun parsePipeState(raw: String): Map<String, String> {
        if (raw.isBlank()) return emptyMap()
        return raw.split('|').mapNotNull { item ->
            val i = item.indexOf('=')
            if (i > 0) item.substring(0, i).trim() to item.substring(i + 1).trim() else null
        }.toMap()
    }

    private fun parseLineState(raw: String): Map<String, String> {
        if (raw.isBlank()) return emptyMap()
        return raw.lines().mapNotNull { line ->
            val i = line.indexOf('=')
            if (i > 0) line.substring(0, i).trim() to line.substring(i + 1).trim() else null
        }.toMap()
    }

    suspend fun probeStatus(context: Context): ErvinStatus {
        val probeScript = """
            echo "ROOT_UID=$(id -u)"
            echo "DEV=$(getprop ro.product.device)"
            echo "MARKET=$(getprop ro.product.marketname)"
            echo "HOS=$(getprop ro.mi.os.version.name)"
            echo "REL=$(getprop ro.build.version.release)"
            echo "SDK=$(getprop ro.build.version.sdk)"
            echo "LOCKED=$(getprop ro.boot.flash.locked)"
            echo "SE=$(getenforce)"
            echo "WMSZ=$(wm size 2>/dev/null | grep -m1 'Physical size:' | awk '{print ${'$'}NF}')"
            echo "DATAFREE=$(df -h /data 2>/dev/null | tail -n 1 | awk '{print ${'$'}4}')"
            echo "RUNTIME=$([ -x $BASE/bin/guest_start_fullscreen.sh ] && [ -x $BASE/bin/guest_start_native.sh ] && [ -x $BASE/bin/oneos-display-presenter ] && [ -x $BASE/bin/emergency_restore_host.sh ] && [ -x $BASE/bin/guest_stop.sh ] && [ -x $BASE/bin/oneos-watchdog ] && echo 1 || echo 0)"
            echo "RTVER=$(cat $BASE/bin/.version 2>/dev/null || echo '')"
            echo "CAM=$([ -x $BASE/bin/oneos-camera-bridge ] && echo 1 || echo 0)"
            echo "NET=$([ -f $BASE/bin/oneos-net-agent.dex ] && echo 1 || echo 0)"
            echo "AUD=$([ -x $BASE/bin/oneos-audio-sink ] && echo 1 || echo 0)"
            echo "NATIVE_ACTIVE=$([ -f $BASE/run/native.active ] && echo 1 || echo 0)"
            WARM=0
            ACTIVE_GUEST=""
            if [ ! -f $BASE/run/native.active ] && [ -f $BASE/run/guest.pid ] && [ -f $BASE/run/ipc/guest.ready ]; then
                GPID=$(cat $BASE/run/guest.pid 2>/dev/null)
                if [ -n "${'$'}GPID" ] && kill -0 "${'$'}GPID" 2>/dev/null; then
                    WARM=1
                    ACTIVE_GUEST=$(cat $BASE/run/guest.name 2>/dev/null || echo "")
                fi
            fi
            echo "WARM=${'$'}WARM"
            echo "ACTIVE_GUEST=${'$'}ACTIVE_GUEST"
            echo "SESSION_STATE=$(grep -E '^(MODE|GUEST|PHASE|STARTED|UPDATED|ERROR)=' $BASE/run/session.state 2>/dev/null | tr '\n' '|')"
            echo "RESTORE_STATE=$(grep -E '^(MODE|GUEST|RESTORE_OK|MOUNTS|SELINUX|LOOPS|FAILED_SERVICES|UPDATED)=' $BASE/run/last_restore.state 2>/dev/null | tr '\n' '|')"
            RAM_BYTES=0
            if [ -r /sys/fs/cgroup/oneos_guest/memory.current ]; then
                RAM_BYTES=$(cat /sys/fs/cgroup/oneos_guest/memory.current 2>/dev/null || echo 0)
            fi
            echo "RAM_BYTES=${'$'}RAM_BYTES"
            for d in $BASE/guests/*; do
                if [ -f "${'$'}d/system.img" ]; then
                    gid=$(basename "${'$'}d")
                    sz=$(du -sh "${'$'}d" 2>/dev/null | awk '{print ${'$'}1}')
                    echo "GUEST_ITEM=${'$'}gid|${'$'}{sz:-?}"
                fi
            done
        """.trimIndent()

        val dlDir = SetupService.downloadsDir(context)
        val downloaded = dlDir.listFiles()
            ?.filter { it.isFile && !it.name.endsWith(".part") && it.length() > 32L * 1024L * 1024L }
            ?.map { it.name }
            ?.toSet()
            ?: emptySet()

        val (rc, output) = execSu(probeScript, 20_000L)
        if (rc != 0) {
            return ErvinStatus(hasRoot = false, downloadedArchives = downloaded)
        }
        val kv = mutableMapOf<String, String>()
        val installed = mutableListOf<InstalledGuest>()
        output.lines().forEach { line ->
            if (line.startsWith("GUEST_ITEM=")) {
                val parts = line.removePrefix("GUEST_ITEM=").split('|')
                val gid = parts.getOrNull(0)?.trim().orEmpty()
                val sz = parts.getOrNull(1)?.trim().orEmpty().ifEmpty { "?" }
                if (gid.isNotEmpty()) {
                    val cat = RomCatalog.findById(gid)
                    installed += InstalledGuest(
                        id = gid,
                        title = cat?.title ?: gid,
                        subtitle = cat?.subtitle ?: "Imported local custom ROM image",
                        sizeLabel = sz,
                        sdkLabel = cat?.androidVersion ?: "GSI",
                    )
                }
            } else {
                val idx = line.indexOf('=')
                if (idx > 0) kv[line.substring(0, idx).trim()] = line.substring(idx + 1).trim()
            }
        }

        val market = kv["MARKET"].orEmpty().ifEmpty { "Xiaomi 17T" }
        val dev = kv["DEV"].orEmpty().ifEmpty { "chagall" }
        val hos = kv["HOS"].orEmpty().ifEmpty { "HyperOS 4" }
        val rel = kv["REL"].orEmpty().ifEmpty { "17" }
        val sdk = kv["SDK"].orEmpty().ifEmpty { "37" }
        val locked = kv["LOCKED"] == "1"
        val se = kv["SE"].orEmpty().ifEmpty { "Enforcing" }
        val wmsz = kv["WMSZ"].orEmpty().ifEmpty { "1268x2756" }.replace("x", "×")
        val ramBytes = kv["RAM_BYTES"]?.toLongOrNull() ?: 0L

        val restore = parsePipeState(kv["RESTORE_STATE"].orEmpty())
        val session = parsePipeState(kv["SESSION_STATE"].orEmpty())
        var lastRestoreInfo = ""
        if (restore.isNotEmpty()) {
            val gid = restore["GUEST"].orEmpty()
            val title = RomCatalog.findById(gid)?.title ?: gid.ifEmpty { "guest" }
            val ok = restore["RESTORE_OK"] == "1"
            val mounts = restore["MOUNTS"].orEmpty().ifEmpty { "?" }
            val sel = restore["SELINUX"].orEmpty().ifEmpty { "?" }
            val failed = restore["FAILED_SERVICES"].orEmpty()
            val rmMODE = restore["MODE"].orEmpty()
            val what = if (rmMODE == "native") "Last native restore" else "Last session cleanup"
            var info = if (ok) {
                "$what OK: $title (mounts=$mounts, SELinux=$sel)"
            } else {
                "$what issue: $title failed=${failed.ifEmpty { "unknown" }} (mounts=$mounts, SELinux=$sel)"
            }
            if (session["PHASE"] == "failed" && session["ERROR"].orEmpty().isNotEmpty()) {
                info += " • session: ${session["ERROR"].orEmpty()}"
            }
            lastRestoreInfo = info
        } else if (session["PHASE"] == "failed" && session["ERROR"].orEmpty().isNotEmpty()) {
            val gid = session["GUEST"].orEmpty()
            val title = RomCatalog.findById(gid)?.title ?: gid.ifEmpty { "guest" }
            val modeTag = if (session["MODE"] == "native") "native" else "Guest Mode"
            lastRestoreInfo = "Last $modeTag session failed: $title — ${session["ERROR"].orEmpty()}"
        }

        return ErvinStatus(
            hasRoot = kv["ROOT_UID"] == "0",
            runtimeInstalled = kv["RUNTIME"] == "1",
            runtimeVersion = kv["RTVER"].orEmpty(),
            isWarmStandby = kv["WARM"] == "1",
            activeGuest = kv["ACTIVE_GUEST"].orEmpty(),
            guestRamMb = ramBytes / (1024L * 1024L),
            dataFreeLabel = kv["DATAFREE"].orEmpty(),
            hasCameraBridge = kv["CAM"] == "1",
            hasNetAgent = kv["NET"] == "1",
            hasAudioSink = kv["AUD"] == "1",
            deviceLabel = "$market ($dev)",
            hyperOsLabel = "$hos • Android $rel (SDK $sdk)",
            rootLabel = if (locked) "KernelSU Temproot (shark-en) • $se" else "KernelSU • $se",
            displayLabel = wmsz,
            installedGuests = installed,
            downloadedArchives = downloaded,
            nativeActive = kv["NATIVE_ACTIVE"] == "1",
            lastRestoreInfo = lastRestoreInfo,
        )
    }

    suspend fun launchFullscreen(
        guest: String,
        refreshHz: Int,
        standby: Boolean,
        timeoutSec: Int,
        autoConfirm: Boolean,
        nativeMode: Boolean = false,
        nativeDataSim: String = "auto",
    ): Pair<Int, String> {
        val safeGuest = guest.replace(Regex("[^a-zA-Z0-9_-]"), "")
        if (safeGuest.isEmpty()) return -1 to "Invalid guest id"
        val sb = if (standby) 1 else 0
        val ac = if (autoConfirm) 1 else 0
        val safeSim = when (nativeDataSim) {
            "physical", "esim" -> nativeDataSim
            else -> "auto"
        }
        val script = if (nativeMode) "$BASE/bin/guest_start_native.sh" else "$BASE/bin/guest_start_fullscreen.sh"
        val simEnv = if (nativeMode) "ONEOS_DATA_SIM=$safeSim " else ""
        val cmd = """
            ${simEnv}ONEOS_GUEST=$safeGuest ONEOS_REFRESH_HZ=$refreshHz ONEOS_STANDBY=$sb ONEOS_TIMEOUT=$timeoutSec ONEOS_AUTO_CONFIRM=$ac \
                /data/adb/ksu/bin/busybox setsid /system/bin/sh $script \
                </dev/null >/dev/null 2>&1 &
            echo LAUNCHED=1
        """.trimIndent()
        val res = execSu(cmd, 15_000L)
        return if (res.first == 0 && res.second.contains("LAUNCHED=1")) res else (res.first to (res.second.ifBlank { "Launch command failed" }))
    }

    suspend fun readBootStage(guest: String, nativeMode: Boolean = false): String {
        val safeGuest = guest.replace(Regex("[^a-zA-Z0-9_-]"), "")
        val mode = if (nativeMode) "native" else "fullscreen"
        val (_, stateOut) = execSu("cat $BASE/run/session.state 2>/dev/null || true", 8_000L)
        val st = parseLineState(stateOut)
        if (st["GUEST"] == safeGuest && st["MODE"] == mode) {
            when (st["PHASE"].orEmpty()) {
                "starting" -> return "Preparing OneOS Container..."
                "booting" -> return if (nativeMode) "Handing off Display/Audio/BT to Guest..." else "Booting Guest..."
                "ready" -> return if (nativeMode) "Native 120 Hz Hardware Mode Active" else "120 Hz Zero-Copy Display Active"
                "standby" -> return "Warm Standby (<1s Resume)"
                "stopped" -> return "Error: Session stopped before ready"
                "failed" -> return "Error: ${st["ERROR"].orEmpty().ifEmpty { "Guest container failed to boot" }}"
                "restored" -> return "Error: Session ended before ready; HyperOS 4 restored"
            }
        }
        val logPath = if (nativeMode) "$BASE/logs/native-$safeGuest.log" else "$BASE/logs/fullscreen-$safeGuest.log"
        val (_, out) = execSu("tail -n 120 $logPath 2>/dev/null || true", 8_000L)
        return when {
            out.contains("GUEST_BOOT_FAILED=") || out.contains("ERROR: Guest") || out.contains("ERROR: Native") ||
                out.contains("MISSING_PHASE2_BIN") || out.contains("PREFLIGHT REFUSED") ||
                out.contains("Watchdog triggered during boot") ->
                "Error: Guest container failed to boot (check Logs tab)"
            out.contains("ONEOS_NATIVE_ACTIVE=1") -> "Native 120 Hz Hardware Mode Active"
            out.contains("PRESENTER_LIVE=1") || out.contains("ONEOS_FULLSCREEN_ACTIVE=1") || out.contains("ERVINOS_FULLSCREEN_ACTIVE=1") -> "120 Hz Zero-Copy Display Active"
            out.contains("ONEOS_INSTANT_RESUME=1") || out.contains("ERVINOS_INSTANT_RESUME=1") -> "Resuming from Standby (<1s)..."
            out.contains("READY after") -> "Attaching Fullscreen Surface..."
            out.contains("UNLOCKED") || out.contains("Launcher") -> "Bringing Guest Home to Front..."
            out.contains("system_server") -> "Booting Guest system_server..."
            out.contains("SURFACEFLINGER") -> "Starting Isolated SurfaceFlinger & HALs..."
            out.contains("Pausing HyperOS 4") -> "Handing off Display/Audio/BT to Guest..."
            out.contains("PIVOTED") -> "Mounted Isolated Guest Rootfs..."
            out.contains("Switching warm Standby") -> "Stopping Previous Standby Guest..."
            else -> "Preparing OneOS Container..."
        }
    }

    suspend fun confirmSession(): Pair<Int, String> =
        execSu("mkdir -p $BASE/run && touch $BASE/run/watchdog.confirm && echo OK", 10_000L)

    suspend fun stopGuest(): Pair<Int, String> =
        execSu("rm -f $BASE/run/guest.name; /system/bin/sh $BASE/bin/guest_stop.sh", 60_000L)

    suspend fun restoreHostServices(): Pair<Int, String> =
        execSu("/system/bin/sh $BASE/bin/emergency_restore_host.sh --all", 60_000L)

    suspend fun deleteGuest(guestId: String): Pair<Int, String> {
        val safe = guestId.replace(Regex("[^a-zA-Z0-9_-]"), "")
        if (safe.isEmpty()) return -1 to "Invalid guest ID"
        return execSu(
            """
            set -e
            if [ -f $BASE/run/guest.name ] && [ "$(cat $BASE/run/guest.name 2>/dev/null)" = "$safe" ]; then
                /system/bin/sh $BASE/bin/guest_stop.sh || true
            fi
            # Refuse rm if any mount remains under this guest dir
            if awk -v p="$BASE/guests/$safe" '${'$'}5 == p || index(${'$'}5, p "/") == 1' /proc/self/mountinfo | grep -q .; then
                /system/bin/sh $BASE/bin/guest_stop.sh || true
            fi
            rm -rf "$BASE/guests/$safe" "$BASE/logs/fullscreen-$safe.log" "$BASE/logs/virtual-$safe.log" "$BASE/logs/native-$safe.log"
            echo "DELETED=$safe"
            """.trimIndent(),
            60_000L,
        )
    }

    suspend fun runSelfCheck(): Pair<Int, String> = execSu(
        """
        echo "=== 1. PREFLIGHT ==="
        /system/bin/sh $BASE/bin/preflight.sh
        echo "=== 2. ISOLATED BINDERFS + MOUNT-NS SMOKE TEST ==="
        /system/bin/sh $BASE/bin/smoke_test.sh
        echo "=== 3. ISOLATED 2ND SERVICEMANAGER IPC TEST ==="
        /system/bin/sh $BASE/bin/binder_ipc_test.sh
        echo "=== 4. GUEST MODE (ZERO-STOP) DRY-RUN PROBE ==="
        ONEOS_DRY_RUN=1 /system/bin/sh $BASE/bin/guest_start_fullscreen.sh
        echo "=== 5. EXPERIMENTAL NATIVE MODE READINESS & HOST HEALTH ==="
        if [ -x $BASE/bin/native_ready.sh ]; then
            /system/bin/sh $BASE/bin/native_ready.sh || true
        else
            echo "NATIVE_READY=0 missing native_ready.sh"
        fi
        """.trimIndent(),
        120_000L,
    )

    suspend fun readLogs(): String {
        val (_, out) = execSu(
            """
            found=0
            for f in $BASE/logs/*.log; do
                [ -f "${'$'}f" ] || continue
                found=1
                echo "===== $(basename "${'$'}f") ====="
                tail -n 100 "${'$'}f"
            done
            if [ "${'$'}found" = "0" ]; then
                echo "No session logs yet. Boot a ROM or run Hardware Self-Check first."
            fi
            """.trimIndent(),
            25_000L,
        )
        return out
    }

    suspend fun cleanupAll(context: Context): Pair<Int, String> {
        val (rc, out) = execSu(
            """
            if [ -x $BASE/bin/cleanup.sh ]; then
                /system/bin/sh $BASE/bin/cleanup.sh --yes
            else
                rm -rf $BASE
            fi
            """.trimIndent(),
            60_000L,
        )
        if (rc == 0 && out.contains("CLEANUP COMPLETE")) {
            withContext(Dispatchers.IO) {
                File(SetupService.downloadsDir(context).absolutePath).deleteRecursively()
            }
        }
        return rc to out
    }
}
