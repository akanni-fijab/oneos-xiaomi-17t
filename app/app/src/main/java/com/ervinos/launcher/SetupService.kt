package com.ervinos.launcher

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.net.Uri
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import java.io.BufferedInputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.util.Locale

enum class SetupPhase {
    IDLE,
    DOWNLOADING,
    COPYING,
    EXTRACTING,
    UNSPARSING,
    PREPARING,
    DONE,
    ERROR,
}

data class SetupProgress(
    val active: Boolean = false,
    val guestId: String = "",
    val guestTitle: String = "",
    val phase: SetupPhase = SetupPhase.IDLE,
    val message: String = "",
    val bytesDone: Long = 0L,
    val bytesTotal: Long = -1L,
    val speedMbps: Double = 0.0,
) {
    val fraction: Float?
        get() = if (bytesTotal > 0L && bytesDone >= 0L) {
            (bytesDone.toDouble() / bytesTotal.toDouble()).toFloat().coerceIn(0f, 1f)
        } else {
            null
        }
}

object SetupBus {
    private val _state = MutableStateFlow(SetupProgress())
    val state: StateFlow<SetupProgress> = _state.asStateFlow()

    internal fun update(p: SetupProgress) {
        _state.value = p
    }

    fun clearFinished() {
        val cur = _state.value
        if (!cur.active) {
            _state.value = SetupProgress()
        }
    }
}

/**
 * Foreground Service for resumable multi-GB ROM downloads, local file import (ACTION_OPEN_DOCUMENT),
 * magic-byte decompression (.img.gz / .img.xz / .zip), sparse-to-raw conversion (oneos-simg2img),
 * and on-device guest APEX preparation (guest_prepare.sh).
 */
class SetupService : Service() {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private var currentJob: Job? = null
    private var jobToken = 0
    private var wakeLock: PowerManager.WakeLock? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        ensureChannel()
    }

    override fun onDestroy() {
        releaseWakeLock()
        scope.cancel()
        super.onDestroy()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_CANCEL -> {
                jobToken++
                currentJob?.cancel()
                currentJob = null
                SetupBus.update(
                    SetupProgress(
                        active = false,
                        phase = SetupPhase.ERROR,
                        message = "Operation cancelled by user.",
                    )
                )
                stopForeground(STOP_FOREGROUND_REMOVE)
                releaseWakeLock()
                stopSelf()
                return START_NOT_STICKY
            }

            ACTION_DOWNLOAD_AND_SETUP -> {
                val guestId = intent.getStringExtra(EXTRA_GUEST_ID).orEmpty()
                val keepArchive = intent.getBooleanExtra(EXTRA_KEEP_ARCHIVE, false)
                val entry = RomCatalog.findById(guestId)
                if (entry == null) {
                    SetupBus.update(
                        SetupProgress(active = false, phase = SetupPhase.ERROR, message = "Unknown ROM: $guestId")
                    )
                    stopSelf()
                    return START_NOT_STICKY
                }
                startJob(entry.id, entry.title) {
                    runDownloadAndSetup(entry, keepArchive)
                }
            }

            ACTION_IMPORT_URI -> {
                val guestId = sanitizeGuestId(intent.getStringExtra(EXTRA_GUEST_ID).orEmpty())
                val guestTitle = intent.getStringExtra(EXTRA_GUEST_TITLE).orEmpty().ifEmpty { guestId }
                val uriStr = intent.getStringExtra(EXTRA_URI).orEmpty()
                if (guestId.isEmpty() || uriStr.isEmpty()) {
                    SetupBus.update(
                        SetupProgress(active = false, phase = SetupPhase.ERROR, message = "Invalid ROM name or file URI.")
                    )
                    stopSelf()
                    return START_NOT_STICKY
                }
                val uri = Uri.parse(uriStr)
                startJob(guestId, guestTitle) {
                    runImportUri(guestId, guestTitle, uri)
                }
            }
        }
        return START_NOT_STICKY
    }

    private fun startJob(guestId: String, guestTitle: String, block: suspend () -> Unit) {
        val myToken = ++jobToken
        currentJob?.cancel()
        acquireWakeLock()
        val initial = SetupProgress(
            active = true,
            guestId = guestId,
            guestTitle = guestTitle,
            phase = SetupPhase.DOWNLOADING,
            message = "Starting $guestTitle setup...",
        )
        SetupBus.update(initial)
        promoteForeground(initial)

        currentJob = scope.launch {
            try {
                // Ensure runtime binaries (including oneos-simg2img & guest_prepare.sh) are installed first
                val rt = RuntimeInstaller.ensureInstalled(applicationContext)
                if (!rt.ok) {
                    throw IllegalStateException(rt.message)
                }
                block()
            } catch (_: CancellationException) {
                if (myToken == jobToken) {
                    SetupBus.update(
                        SetupProgress(
                            active = false,
                            guestId = guestId,
                            guestTitle = guestTitle,
                            phase = SetupPhase.ERROR,
                            message = "Cancelled.",
                        )
                    )
                }
            } catch (t: Throwable) {
                if (myToken == jobToken) {
                    SetupBus.update(
                        SetupProgress(
                            active = false,
                            guestId = guestId,
                            guestTitle = guestTitle,
                            phase = SetupPhase.ERROR,
                            message = t.message ?: "Setup failed",
                        )
                    )
                }
            } finally {
                if (myToken == jobToken) {
                    releaseWakeLock()
                    stopForeground(STOP_FOREGROUND_REMOVE)
                    stopSelf()
                }
            }
        }
    }

    private fun shQuote(s: String): String = "'" + s.replace("'", "'\\''") + "'"

    private suspend fun verifyArchive(entry: RomCatalogEntry, file: File): Boolean {
        if (entry.sha256Prefix.isBlank()) return true
        val (rc, out) = RootShell.execSu(
            "sha256sum ${shQuote(file.absolutePath)} 2>/dev/null | awk '{print ${'$'}1}'",
            180_000L,
        )
        val actual = out.trim().lowercase(Locale.US)
        return rc == 0 && actual.startsWith(entry.sha256Prefix.lowercase(Locale.US))
    }

    private suspend fun runDownloadAndSetup(entry: RomCatalogEntry, keepArchive: Boolean) {
        val dlDir = downloadsDir(applicationContext)
        dlDir.mkdirs()
        val partFile = File(dlDir, "${entry.fileName}.part")
        val finalFile = File(dlDir, entry.fileName)

        var reuse = finalFile.isFile && finalFile.length() >= 64L * 1024L * 1024L
        if (reuse && !verifyArchive(entry, finalFile)) {
            finalFile.delete()
            partFile.delete()
            reuse = false
        }
        if (!reuse) {
            downloadResumable(entry, partFile, finalFile)
            if (!verifyArchive(entry, finalFile)) {
                finalFile.delete()
                throw IllegalStateException("Downloaded archive checksum mismatch; deleted corrupt file. Please retry.")
            }
        } else {
            publish(
                SetupProgress(
                    active = true,
                    guestId = entry.id,
                    guestTitle = entry.title,
                    phase = SetupPhase.EXTRACTING,
                    message = "Found verified download (${formatBytes(finalFile.length())}), preparing...",
                )
            )
        }

        installFromLocalFile(entry.id, entry.title, finalFile)

        if (!keepArchive) {
            finalFile.delete()
        }

        publish(
            SetupProgress(
                active = false,
                guestId = entry.id,
                guestTitle = entry.title,
                phase = SetupPhase.DONE,
                message = "${entry.title} is installed and ready to boot!",
            )
        )
    }

    private suspend fun runImportUri(guestId: String, guestTitle: String, uri: Uri) {
        val stageDir = File(downloadsDir(applicationContext), "import_tmp")
        stageDir.mkdirs()
        val stagedFile = File(stageDir, "$guestId.incoming")
        stagedFile.delete()

        val totalSize = try {
            contentResolver.openAssetFileDescriptor(uri, "r")?.use { it.length } ?: -1L
        } catch (_: Throwable) {
            -1L
        }

        publish(
            SetupProgress(
                active = true,
                guestId = guestId,
                guestTitle = guestTitle,
                phase = SetupPhase.COPYING,
                message = "Reading selected ROM file...",
                bytesDone = 0L,
                bytesTotal = totalSize,
            )
        )

        var copied = 0L
        val buf = ByteArray(1024 * 1024)
        var lastTickMs = System.currentTimeMillis()
        var lastTickBytes = 0L

        try {
            contentResolver.openInputStream(uri)?.use { inp ->
                FileOutputStream(stagedFile).use { out ->
                    while (true) {
                        currentCoroutineContext().ensureActive()
                        val n = inp.read(buf)
                        if (n <= 0) break
                        out.write(buf, 0, n)
                        copied += n
                        val now = System.currentTimeMillis()
                        if (now - lastTickMs >= 500L) {
                            val dt = (now - lastTickMs).coerceAtLeast(1L)
                            val speed = ((copied - lastTickBytes).toDouble() / (1024.0 * 1024.0)) / (dt / 1000.0)
                            lastTickMs = now
                            lastTickBytes = copied
                            publish(
                                SetupProgress(
                                    active = true,
                                    guestId = guestId,
                                    guestTitle = guestTitle,
                                    phase = SetupPhase.COPYING,
                                    message = "Copying file (${formatBytes(copied)})...",
                                    bytesDone = copied,
                                    bytesTotal = totalSize,
                                    speedMbps = speed,
                                )
                            )
                        }
                    }
                }
            } ?: throw IllegalStateException("Unable to open selected file URI.")

            installFromLocalFile(guestId, guestTitle, stagedFile)
        } finally {
            stagedFile.delete()
        }

        publish(
            SetupProgress(
                active = false,
                guestId = guestId,
                guestTitle = guestTitle,
                phase = SetupPhase.DONE,
                message = "$guestTitle imported and ready to boot!",
            )
        )
    }

    private suspend fun downloadResumable(entry: RomCatalogEntry, partFile: File, finalFile: File) {
        val existing = if (partFile.isFile) partFile.length() else 0L
        var url = entry.downloadUrl
        var conn: HttpURLConnection? = null
        var redirects = 0
        while (redirects < 8) {
            val c = (URL(url).openConnection() as HttpURLConnection).apply {
                instanceFollowRedirects = false
                connectTimeout = 20_000
                readTimeout = 30_000
                setRequestProperty("User-Agent", "OneOS-17T/2.3 (Android)")
                if (existing > 0L) {
                    setRequestProperty("Range", "bytes=$existing-")
                }
            }
            val code = c.responseCode
            if (code in 301..308) {
                val loc = c.getHeaderField("Location") ?: throw IllegalStateException("Redirect missing Location")
                url = URL(URL(url), loc).toString()
                c.disconnect()
                redirects++
                continue
            }
            conn = c
            break
        }
        val activeConn = conn ?: throw IllegalStateException("Too many HTTP redirects")
        try {
            val code = activeConn.responseCode
            if (code != HttpURLConnection.HTTP_OK && code != HttpURLConnection.HTTP_PARTIAL) {
                throw IllegalStateException("HTTP $code downloading ${entry.title}")
            }
            val append = (code == HttpURLConnection.HTTP_PARTIAL && existing > 0L)
            val resumeOffset = if (append) existing else 0L
            val contentLen = activeConn.contentLengthLong
            val totalBytes = if (contentLen > 0L) resumeOffset + contentLen else -1L
            if (contentLen > 0L) {
                val free = partFile.parentFile?.usableSpace ?: Long.MAX_VALUE
                val needed = contentLen * 2L
                if (free < needed) {
                    throw IllegalStateException(
                        "Not enough free storage for download + extraction (need ~${formatBytes(needed)}, free ${formatBytes(free)})."
                    )
                }
            }

            var done = resumeOffset
            var lastTickMs = System.currentTimeMillis()
            var lastTickBytes = done
            val buf = ByteArray(256 * 1024)

            BufferedInputStream(activeConn.inputStream, 256 * 1024).use { inp ->
                FileOutputStream(partFile, append).use { out ->
                    while (true) {
                        currentCoroutineContext().ensureActive()
                        val n = inp.read(buf)
                        if (n <= 0) break
                        out.write(buf, 0, n)
                        done += n
                        val now = System.currentTimeMillis()
                        if (now - lastTickMs >= 500L) {
                            val dt = (now - lastTickMs).coerceAtLeast(1L)
                            val speed = ((done - lastTickBytes).toDouble() / (1024.0 * 1024.0)) / (dt / 1000.0)
                            lastTickMs = now
                            lastTickBytes = done
                            val totStr = if (totalBytes > 0L) " / ${formatBytes(totalBytes)}" else ""
                            publish(
                                SetupProgress(
                                    active = true,
                                    guestId = entry.id,
                                    guestTitle = entry.title,
                                    phase = SetupPhase.DOWNLOADING,
                                    message = "Downloading ${formatBytes(done)}$totStr (${String.format(Locale.US, "%.1f", speed)} MB/s)",
                                    bytesDone = done,
                                    bytesTotal = totalBytes,
                                    speedMbps = speed,
                                )
                            )
                        }
                    }
                }
            }
            if (!partFile.renameTo(finalFile)) {
                throw IllegalStateException("Failed finalizing downloaded file.")
            }
        } finally {
            activeConn.disconnect()
        }
    }

    /**
     * Inspects magic bytes of [srcFile] (.gz, .xz, .zip, sparse .img, or raw ext4/erofs),
     * extracts/unsparses strictly into `/data/adb/oneos-mi/guests/<guestId>/system.img`,
     * and runs `guest_prepare.sh` to unpack guest APEX payloads.
     */
    private suspend fun installFromLocalFile(guestId: String, guestTitle: String, srcFile: File) {
        val magic = ByteArray(6)
        val readN = FileInputStream(srcFile).use { it.read(magic) }
        if (readN < 4) throw IllegalStateException("ROM file is empty or unreadable.")

        val isGzip = magic[0] == 0x1f.toByte() && magic[1] == 0x8b.toByte()
        val isXz = readN >= 6 &&
            magic[0] == 0xfd.toByte() && magic[1] == 0x37.toByte() &&
            magic[2] == 0x7a.toByte() && magic[3] == 0x58.toByte() &&
            magic[4] == 0x5a.toByte() && magic[5] == 0x00.toByte()
        val isZip = magic[0] == 0x50.toByte() && magic[1] == 0x4b.toByte() &&
            magic[2] == 0x03.toByte() && magic[3] == 0x04.toByte()

        val srcPath = srcFile.absolutePath.replace("'", "'\\''")
        val guestDir = "/data/adb/oneos-mi/guests/$guestId"
        val tmpImg = "$guestDir/system.img.tmp"
        val finalImg = "$guestDir/system.img"

        publish(
            SetupProgress(
                active = true,
                guestId = guestId,
                guestTitle = guestTitle,
                phase = SetupPhase.EXTRACTING,
                message = when {
                    isGzip -> "Decompressing .img.gz into isolated guest storage (2-5 min)..."
                    isXz -> "Decompressing .img.xz into isolated guest storage (2-6 min)..."
                    isZip -> "Extracting system image from .zip archive..."
                    else -> "Staging system.img into isolated guest storage..."
                },
            )
        )

        val extractStep = when {
            isGzip -> "\"\$BB\" gunzip -c '$srcPath' > \"$tmpImg\""
            isXz -> "\"\$BB\" xzcat '$srcPath' > \"$tmpImg\""
            isZip -> """
                _entry=$("${'$'}BB" unzip -l '$srcPath' 2>/dev/null | "${'$'}BB" awk '/\.img${'$'}/ {print ${'$'}NF; exit}')
                [ -n "${'$'}_entry" ] || { echo "NO_IMG_IN_ZIP" >&2; exit 21; }
                "${'$'}BB" unzip -p '$srcPath' "${'$'}_entry" > "$tmpImg"
            """.trimIndent()
            else -> "cp -f '$srcPath' \"$tmpImg\""
        }

        val (extRc, extOut) = RootShell.execSu(
            """
            set -e
            BB=/data/adb/ksu/bin/busybox
            mkdir -p "$guestDir"
            rm -f "$tmpImg" "$guestDir/system.raw.tmp"
            $extractStep
            _magic=$("${'$'}BB" od -An -tx1 -N4 "$tmpImg" 2>/dev/null | tr -d ' \n')
            echo "EXTRACTED_MAGIC=${'$'}_magic"
            """.trimIndent()
        )
        if (extRc != 0) {
            throw IllegalStateException("Extraction failed (rc=$extRc): ${extOut.trim().takeLast(220)}")
        }

        // Convert Android sparse image (magic 3aff26ed) using bundled native oneos-simg2img
        if (extOut.contains("EXTRACTED_MAGIC=3aff26ed")) {
            publish(
                SetupProgress(
                    active = true,
                    guestId = guestId,
                    guestTitle = guestTitle,
                    phase = SetupPhase.UNSPARSING,
                    message = "Converting Android sparse image to raw ext4/erofs...",
                )
            )
            val (spRc, spOut) = RootShell.execSu(
                """
                set -e
                /data/adb/oneos-mi/bin/oneos-simg2img "$tmpImg" "$guestDir/system.raw.tmp"
                rm -f "$tmpImg"
                mv -f "$guestDir/system.raw.tmp" "$finalImg"
                chmod 0644 "$finalImg"
                chown 0:0 "$finalImg"
                """.trimIndent()
            )
            if (spRc != 0) {
                throw IllegalStateException("Sparse image conversion failed: ${spOut.trim().takeLast(220)}")
            }
        } else {
            val (mvRc, mvOut) = RootShell.execSu(
                """
                set -e
                mv -f "$tmpImg" "$finalImg"
                chmod 0644 "$finalImg"
                chown 0:0 "$finalImg"
                """.trimIndent()
            )
            if (mvRc != 0) {
                throw IllegalStateException("Failed finalizing system.img: ${mvOut.trim().takeLast(220)}")
            }
        }

        // Pre-unpack guest APEX payloads & validate image mount cleanly
        publish(
            SetupProgress(
                active = true,
                guestId = guestId,
                guestTitle = guestTitle,
                phase = SetupPhase.PREPARING,
                message = "Mounting image & unpacking guest APEX payloads...",
            )
        )
        val (prepRc, prepOut) = RootShell.execSu(
            """
            ONEOS_GUEST="$guestId" /system/bin/sh /data/adb/oneos-mi/bin/guest_prepare.sh
            _rc=${'$'}?
            # Unmount loop cleanly after APEX extraction so guest sits idle until user taps Boot
            /system/bin/sh /data/adb/oneos-mi/bin/guest_stop.sh >/dev/null 2>&1 || true
            exit ${'$'}_rc
            """.trimIndent()
        )
        if (prepRc != 0) {
            throw IllegalStateException("Guest prepare failed (rc=$prepRc): ${prepOut.trim().takeLast(260)}")
        }
    }

    private fun publish(p: SetupProgress) {
        SetupBus.update(p)
        if (p.active) {
            val nm = getSystemService(NotificationManager::class.java)
            nm?.notify(NOTIF_ID, buildNotification(p))
        }
    }

    private fun promoteForeground(p: SetupProgress) {
        val notif = buildNotification(p)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)
        } else {
            startForeground(NOTIF_ID, notif)
        }
    }

    private fun buildNotification(p: SetupProgress): Notification {
        val openIntent = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java).apply {
                flags = Intent.FLAG_ACTIVITY_SINGLE_TOP
            },
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        val builder = Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("OneOS 17T • ${p.guestTitle}")
            .setContentText(p.message)
            .setSmallIcon(R.drawable.ic_ervinos_launcher)
            .setOngoing(true)
            .setContentIntent(openIntent)
        val frac = p.fraction
        if (frac != null) {
            builder.setProgress(1000, (frac * 1000f).toInt(), false)
        } else {
            builder.setProgress(0, 0, true)
        }
        return builder.build()
    }

    private fun ensureChannel() {
        val nm = getSystemService(NotificationManager::class.java) ?: return
        val ch = NotificationChannel(
            CHANNEL_ID,
            "ROM Download & Setup",
            NotificationManager.IMPORTANCE_LOW,
        )
        nm.createNotificationChannel(ch)
    }

    private fun acquireWakeLock() {
        if (wakeLock?.isHeld == true) return
        val pm = getSystemService(PowerManager::class.java) ?: return
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "OneOS17T::SetupWakeLock").apply {
            acquire(30L * 60L * 1000L)
        }
    }

    private fun releaseWakeLock() {
        try {
            if (wakeLock?.isHeld == true) wakeLock?.release()
        } catch (_: Throwable) {
        }
        wakeLock = null
    }

    companion object {
        private const val CHANNEL_ID = "oneos_setup_channel"
        private const val NOTIF_ID = 1701

        const val ACTION_DOWNLOAD_AND_SETUP = "com.ervinos.launcher.ACTION_DOWNLOAD_AND_SETUP"
        const val ACTION_IMPORT_URI = "com.ervinos.launcher.ACTION_IMPORT_URI"
        const val ACTION_CANCEL = "com.ervinos.launcher.ACTION_CANCEL"

        const val EXTRA_GUEST_ID = "guest_id"
        const val EXTRA_GUEST_TITLE = "guest_title"
        const val EXTRA_URI = "uri"
        const val EXTRA_KEEP_ARCHIVE = "keep_archive"

        fun downloadsDir(context: Context): File =
            File(context.getExternalFilesDir(null) ?: context.filesDir, "rom_downloads")

        fun sanitizeGuestId(raw: String): String =
            raw.lowercase(Locale.ROOT)
                .replace(Regex("[^a-z0-9_-]"), "-")
                .replace(Regex("-+"), "-")
                .trim('-')
                .take(30)

        fun formatBytes(bytes: Long): String {
            if (bytes < 1024L) return "$bytes B"
            val kb = bytes / 1024.0
            if (kb < 1024.0) return String.format(Locale.US, "%.1f KB", kb)
            val mb = kb / 1024.0
            if (mb < 1024.0) return String.format(Locale.US, "%.1f MB", mb)
            return String.format(Locale.US, "%.2f GB", mb / 1024.0)
        }

        fun startDownloadAndSetup(context: Context, guestId: String, keepArchive: Boolean = false) {
            val intent = Intent(context, SetupService::class.java).apply {
                action = ACTION_DOWNLOAD_AND_SETUP
                putExtra(EXTRA_GUEST_ID, guestId)
                putExtra(EXTRA_KEEP_ARCHIVE, keepArchive)
            }
            context.startForegroundService(intent)
        }

        fun startImportUri(context: Context, guestId: String, guestTitle: String, uri: Uri) {
            val intent = Intent(context, SetupService::class.java).apply {
                action = ACTION_IMPORT_URI
                putExtra(EXTRA_GUEST_ID, guestId)
                putExtra(EXTRA_GUEST_TITLE, guestTitle)
                putExtra(EXTRA_URI, uri.toString())
            }
            context.startForegroundService(intent)
        }

        fun cancelActive(context: Context) {
            val intent = Intent(context, SetupService::class.java).apply {
                action = ACTION_CANCEL
            }
            context.startService(intent)
        }
    }
}
