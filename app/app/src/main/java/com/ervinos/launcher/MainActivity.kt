package com.ervinos.launcher

import android.Manifest
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.provider.OpenableColumns
import androidx.activity.ComponentActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.defaultMinSize
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.rounded.VolumeUp
import androidx.compose.material.icons.rounded.Build
import androidx.compose.material.icons.rounded.CameraAlt
import androidx.compose.material.icons.rounded.CheckCircle
import androidx.compose.material.icons.rounded.Close
import androidx.compose.material.icons.rounded.ContentCopy
import androidx.compose.material.icons.rounded.Delete
import androidx.compose.material.icons.rounded.Download
import androidx.compose.material.icons.rounded.FolderOpen
import androidx.compose.material.icons.rounded.Home
import androidx.compose.material.icons.rounded.Memory
import androidx.compose.material.icons.rounded.PlayArrow
import androidx.compose.material.icons.rounded.PowerSettingsNew
import androidx.compose.material.icons.rounded.Refresh
import androidx.compose.material.icons.rounded.Security
import androidx.compose.material.icons.rounded.Speed
import androidx.compose.material.icons.rounded.Storage
import androidx.compose.material.icons.rounded.SystemUpdateAlt
import androidx.compose.material.icons.rounded.Terminal
import androidx.compose.material.icons.rounded.TouchApp
import androidx.compose.material.icons.rounded.Wifi
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.content.ContextCompat
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

private val HyperBlue = Color(0xFF2B6CF6)
private val HyperBlueLight = Color(0xFF5A92FF)
private val HyperGreen = Color(0xFF18A96A)
private val HyperAmber = Color(0xFFF59E0B)
private val HyperRed = Color(0xFFEF4444)
private const val PrimaryRomId = "lineageos24"
private const val ExperimentalRomWarning =
    "Experimental ROM — optimized and tested on LineageOS 24; camera, UI, or hardware features may differ."
private const val NativeModeWarning =
    "Direct hardware mode: real 120 Hz display, camera, audio, Bluetooth, sensors and power HAL. Internet runs over mobile data when enabled. Hold Volume Up + Volume Down for 3 seconds to return to HyperOS 4."

private enum class AppTab(val label: String, val icon: ImageVector) {
    HOME("Home", Icons.Rounded.Home),
    ROMS("ROMs", Icons.Rounded.SystemUpdateAlt),
    TOOLS("Tools & Logs", Icons.Rounded.Terminal),
}

class MainActivity : ComponentActivity() {
    private var isResumedState = mutableStateOf(true)

    override fun onResume() {
        super.onResume()
        isResumedState.value = true
    }

    override fun onPause() {
        super.onPause()
        isResumedState.value = false
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        // One-time migration: older builds persisted auto_confirm=false (or inverted the switch label); default is auto-armed.
        val prefs = getSharedPreferences("oneos_prefs", Context.MODE_PRIVATE)
        if (!prefs.getBoolean("auto_confirm_default_v3", false)) {
            prefs.edit()
                .putBoolean("auto_confirm", true)
                .putBoolean("auto_confirm_default_v2", true)
                .putBoolean("auto_confirm_default_v3", true)
                .apply()
        }
        // Lock 120 Hz Display.Mode on Xiaomi 17T HyperOS 4 AMOLED
        val mode120 = display?.supportedModes?.maxByOrNull { it.refreshRate }
        window.attributes = window.attributes.apply {
            preferredRefreshRate = mode120?.refreshRate ?: 120f
            if (mode120 != null) {
                preferredDisplayModeId = mode120.modeId
            }
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) {
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 1001)
        }
        enableEdgeToEdge()
        setContent {
            val dark = isSystemInDarkTheme()
            val scheme = if (dark) {
                darkColorScheme(
                    primary = HyperBlueLight,
                    background = Color(0xFF0A0D12),
                    surface = Color(0xFF151922),
                    surfaceVariant = Color(0xFF1E2431),
                    onBackground = Color(0xFFF3F6FC),
                    onSurface = Color(0xFFF3F6FC),
                )
            } else {
                lightColorScheme(
                    primary = HyperBlue,
                    background = Color(0xFFF4F6FA),
                    surface = Color(0xFFFFFFFF),
                    surfaceVariant = Color(0xFFEBF0F8),
                    onBackground = Color(0xFF111827),
                    onSurface = Color(0xFF111827),
                )
            }
            MaterialTheme(colorScheme = scheme) {
                OneOs17TApp(
                    dark = dark,
                    isAppResumed = isResumedState.value,
                    onEnterFullscreen = { moveTaskToBack(true) },
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun OneOs17TApp(
    dark: Boolean,
    isAppResumed: Boolean,
    onEnterFullscreen: () -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val setupProgress by SetupBus.state.collectAsState()
    val prefs = remember { context.getSharedPreferences("oneos_prefs", Context.MODE_PRIVATE) }

    var activeTab by remember { mutableStateOf(AppTab.HOME) }
    var status by remember { mutableStateOf(ErvinStatus()) }
    var selectedGuest by remember { mutableStateOf(prefs.getString("selected_guest", "").orEmpty()) }
    var refreshHz by remember { mutableIntStateOf(prefs.getInt("refresh_hz", 120)) }
    var nativeMode by remember { mutableStateOf(prefs.getBoolean("native_mode", false)) }
    var nativeDataSim by remember { mutableStateOf(prefs.getString("native_data_sim", "auto").orEmpty().ifEmpty { "auto" }) }
    var standbyEnabled by remember { mutableStateOf(prefs.getBoolean("standby", true)) }
    var autoConfirm by remember { mutableStateOf(prefs.getBoolean("auto_confirm", true)) }
    var timeoutSec by remember { mutableIntStateOf(prefs.getInt("timeout_sec", 60)) }
    var pendingNativeBoot by remember { mutableStateOf<String?>(null) }

    var isLaunching by remember { mutableStateOf(false) }
    var isStopping by remember { mutableStateOf(false) }
    var isInstallingRuntime by remember { mutableStateOf(false) }
    var launchStage by remember { mutableStateOf("Preparing OneOS Container...") }
    var feedbackMsg by remember { mutableStateOf<String?>(null) }
    var runtimeMsg by remember { mutableStateOf<String?>(null) }

    // Tools & Logs state
    var selfCheckRunning by remember { mutableStateOf(false) }
    var selfCheckOutput by remember { mutableStateOf("") }
    var logsText by remember { mutableStateOf("Tap Refresh to load session logs.") }

    // Dialog states
    var pendingImportUri by remember { mutableStateOf<Uri?>(null) }
    var pendingImportName by remember { mutableStateOf("") }
    var deleteConfirmGuest by remember { mutableStateOf<InstalledGuest?>(null) }
    var showCleanupAllDialog by remember { mutableStateOf(false) }

    val filePicker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument(),
    ) { uri: Uri? ->
        if (uri != null) {
            var displayName = "custom-rom"
            try {
                context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                    if (c.moveToFirst()) {
                        val raw = c.getString(0).orEmpty()
                        if (raw.isNotBlank()) {
                            displayName = raw
                                .removeSuffix(".gz")
                                .removeSuffix(".xz")
                                .removeSuffix(".zip")
                                .removeSuffix(".img")
                                .removeSuffix(".raw")
                        }
                    }
                }
            } catch (_: Throwable) {
            }
            pendingImportName = SetupService.sanitizeGuestId(displayName).ifEmpty { "custom-rom" }
            pendingImportUri = uri
        }
    }

    fun applyGuestSelection(guests: List<InstalledGuest>, active: String) {
        if (guests.isEmpty()) return
        if (selectedGuest.isNotEmpty() && guests.any { it.id == selectedGuest }) return
        val preferred = when {
            guests.any { it.id == PrimaryRomId } -> PrimaryRomId
            active.isNotEmpty() && guests.any { it.id == active } -> active
            else -> guests.first().id
        }
        selectedGuest = preferred
        prefs.edit().putString("selected_guest", preferred).apply()
    }

    suspend fun refreshAndAutoBootstrap() {
        val probed = RootShell.probeStatus(context)
        status = probed
        if (probed.hasRoot && !isInstallingRuntime) {
            val bundled = RuntimeInstaller.bundledVersion(context)
            if (!probed.runtimeInstalled || probed.runtimeVersion != bundled) {
                isInstallingRuntime = true
                val res = RuntimeInstaller.ensureInstalled(context, force = false)
                runtimeMsg = res.message
                isInstallingRuntime = false
                status = RootShell.probeStatus(context)
            }
        }
        applyGuestSelection(status.installedGuests, status.activeGuest)
    }

    fun startBoot(guestId: String) {
        selectedGuest = guestId
        prefs.edit().putString("selected_guest", guestId).apply()
        activeTab = AppTab.HOME
        isLaunching = true
        feedbackMsg = null
        val isSameWarm = !nativeMode && status.isWarmStandby && status.activeGuest == guestId
        val title = status.installedGuests.firstOrNull { it.id == guestId }?.title ?: guestId
        launchStage = when {
            nativeMode -> "Switching to $title (Native 120Hz HW Mode)..."
            isSameWarm -> "Resuming $title (<1s)..."
            status.isWarmStandby -> "Switching Standby guest to $title..."
            else -> "Starting $title..."
        }
        scope.launch {
            val launchRes = RootShell.launchFullscreen(
                guest = guestId,
                refreshHz = refreshHz,
                standby = standbyEnabled,
                timeoutSec = timeoutSec,
                autoConfirm = autoConfirm,
                nativeMode = nativeMode,
                nativeDataSim = nativeDataSim,
            )
            if (launchRes.first != 0 || !launchRes.second.contains("LAUNCHED=1")) {
                isLaunching = false
                feedbackMsg = "Error: launch failed (${launchRes.second.trim().takeLast(140)})"
                status = RootShell.probeStatus(context)
                return@launch
            }
            val maxTicks = if (isSameWarm) 6 else 180
            repeat(maxTicks) {
                delay(1500)
                launchStage = RootShell.readBootStage(guestId, nativeMode = nativeMode)
                if (launchStage.contains("Active")) {
                    isLaunching = false
                    onEnterFullscreen()
                    return@launch
                }
                if (launchStage.startsWith("Error:")) {
                    isLaunching = false
                    feedbackMsg = launchStage
                    status = RootShell.probeStatus(context)
                    return@launch
                }
            }
            isLaunching = false
            status = RootShell.probeStatus(context)
        }
    }

    fun triggerBoot(guestId: String) {
        if (isLaunching || isStopping || !status.hasRoot || !status.runtimeInstalled) return
        if (nativeMode) {
            pendingNativeBoot = guestId
        } else {
            startBoot(guestId)
        }
    }

    LaunchedEffect(isAppResumed) {
        if (!isAppResumed) return@LaunchedEffect
        refreshAndAutoBootstrap()
        while (isAppResumed) {
            delay(5000)
            if (!isLaunching && !isStopping && !isInstallingRuntime && isAppResumed) {
                status = RootShell.probeStatus(context)
                applyGuestSelection(status.installedGuests, status.activeGuest)
            }
        }
    }

    // Refresh installed ROM list automatically right after SetupService finishes
    LaunchedEffect(setupProgress.phase) {
        if (setupProgress.phase == SetupPhase.DONE) {
            status = RootShell.probeStatus(context)
            if (setupProgress.guestId.isNotEmpty()) {
                selectedGuest = setupProgress.guestId
                prefs.edit().putString("selected_guest", selectedGuest).apply()
            }
        }
    }

    val cardBg = MaterialTheme.colorScheme.surface
    val subtleBorder = if (dark) Color.White.copy(alpha = 0.08f) else Color.Black.copy(alpha = 0.07f)
    val secondaryText = if (dark) Color(0xFF9CA3AF) else Color(0xFF6B7280)

    Box(modifier = Modifier.fillMaxSize()) {
        Scaffold(
            containerColor = MaterialTheme.colorScheme.background,
            bottomBar = {
                NavigationBar(containerColor = cardBg) {
                    AppTab.entries.forEach { tab ->
                        NavigationBarItem(
                            selected = activeTab == tab,
                            onClick = {
                                activeTab = tab
                                if (tab == AppTab.TOOLS) {
                                    scope.launch { logsText = RootShell.readLogs() }
                                }
                            },
                            icon = { Icon(tab.icon, contentDescription = tab.label) },
                            label = { Text(tab.label, fontSize = 12.sp) },
                        )
                    }
                }
            },
        ) { innerPadding ->
            Column(
                modifier = Modifier
                    .fillMaxSize()
                    .padding(innerPadding)
                    .verticalScroll(rememberScrollState())
                    .padding(horizontal = 18.dp, vertical = 14.dp),
                verticalArrangement = Arrangement.spacedBy(14.dp),
            ) {
                // Header
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.Top,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Column(
                        modifier = Modifier.weight(1f),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Text(
                                text = "OneOS 17T",
                                fontSize = 26.sp,
                                fontWeight = FontWeight.Bold,
                                letterSpacing = (-0.5).sp,
                                color = MaterialTheme.colorScheme.onBackground,
                            )
                            Box(modifier = Modifier.padding(top = 5.dp)) {
                                TagPill(
                                    text = if (nativeMode) "Native Mode • Direct HW" else "Guest Mode • HyperOS 4",
                                    color = if (nativeMode) HyperGreen else if (dark) HyperBlueLight else HyperBlue,
                                )
                            }
                        }
                        Text(
                            text = buildString {
                                append(status.deviceLabel)
                                append(" • ")
                                append(status.hyperOsLabel)
                                if (status.dataFreeLabel.isNotEmpty()) {
                                    append(" • ")
                                    append(status.dataFreeLabel)
                                    append(" free")
                                }
                            },
                            fontSize = 12.sp,
                            lineHeight = 17.sp,
                            color = secondaryText,
                        )
                    }
                    IconButton(onClick = { scope.launch { refreshAndAutoBootstrap() } }) {
                        Icon(
                            imageVector = Icons.Rounded.Refresh,
                            contentDescription = "Refresh",
                            tint = MaterialTheme.colorScheme.onBackground,
                        )
                    }
                }

                // Root warning banner if superuser not granted or shark-en inactive
                if (!status.hasRoot) {
                    Surface(
                        shape = RoundedCornerShape(20.dp),
                        color = HyperAmber.copy(alpha = 0.14f),
                        modifier = Modifier
                            .fillMaxWidth()
                            .border(1.dp, HyperAmber.copy(alpha = 0.4f), RoundedCornerShape(20.dp)),
                    ) {
                        Column(
                            modifier = Modifier.padding(14.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Text(
                                text = "Root access needed (KernelSU + shark-en)",
                                fontWeight = FontWeight.SemiBold,
                                fontSize = 14.sp,
                                color = HyperAmber,
                            )
                            Text(
                                text = "Make sure shark-en temproot is active, grant Superuser to OneOS 17T in KernelSU Manager, then tap Refresh.",
                                fontSize = 12.5.sp,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                        }
                    }
                }

                // Active / Recent Download & Setup Progress Card
                if (setupProgress.phase != SetupPhase.IDLE) {
                    SetupProgressCard(
                        progress = setupProgress,
                        cardBg = cardBg,
                        border = subtleBorder,
                        secondaryText = secondaryText,
                        onCancel = { SetupService.cancelActive(context) },
                        onDismiss = { SetupBus.clearFinished() },
                        onBootNow = {
                            val gid = setupProgress.guestId
                            if (gid.isNotEmpty() && status.hasRoot && status.runtimeInstalled) {
                                SetupBus.clearFinished()
                                triggerBoot(gid)
                            } else {
                                feedbackMsg = "Error: runtime is not ready to boot yet."
                            }
                        },
                    )
                }

                when (activeTab) {
                    AppTab.HOME -> {
                        HomeTabContent(
                            status = status,
                            selectedGuest = selectedGuest,
                            onSelectGuest = {
                                selectedGuest = it
                                prefs.edit().putString("selected_guest", it).apply()
                            },
                            refreshHz = refreshHz,
                            onSelectHz = {
                                refreshHz = it
                                prefs.edit().putInt("refresh_hz", it).apply()
                            },
                            nativeMode = nativeMode,
                            onToggleNativeMode = {
                                nativeMode = it
                                prefs.edit().putBoolean("native_mode", it).apply()
                            },
                            nativeDataSim = nativeDataSim,
                            onSelectNativeDataSim = {
                                nativeDataSim = it
                                prefs.edit().putString("native_data_sim", it).apply()
                            },
                            standbyEnabled = standbyEnabled,
                            onToggleStandby = {
                                standbyEnabled = it
                                prefs.edit().putBoolean("standby", it).apply()
                            },
                            autoConfirm = autoConfirm,
                            onToggleAutoConfirm = {
                                autoConfirm = it
                                prefs.edit().putBoolean("auto_confirm", it).apply()
                            },
                            isBusy = isLaunching || isStopping || isInstallingRuntime || setupProgress.active,
                            feedbackMsg = feedbackMsg ?: runtimeMsg,
                            cardBg = cardBg,
                            subtleBorder = subtleBorder,
                            secondaryText = secondaryText,
                            onBoot = { triggerBoot(it) },
                            onConfirm = {
                                scope.launch {
                                    val res = RootShell.confirmSession()
                                    feedbackMsg = if (res.first == 0) {
                                        "60s auto-return disarmed (Vol+ & Vol- 3s always stays active)."
                                    } else {
                                        "Error: confirm failed (${res.second.trim().takeLast(120)})"
                                    }
                                }
                            },
                            onStop = {
                                isStopping = true
                                scope.launch {
                                    val (rc, out) = RootShell.stopGuest()
                                    status = RootShell.probeStatus(context)
                                    isStopping = false
                                    val restoreOk = !out.contains("EMERGENCY_RESTORE_HOST") || out.contains("EMERGENCY_RESTORE_HOST_OK")
                                    feedbackMsg = if (rc == 0 && out.contains("remaining_mounts=0") && restoreOk) {
                                        "Container stopped; RAM and mounts released cleanly."
                                    } else {
                                        "Stop issue (rc=$rc): ${out.trim().takeLast(160)}"
                                    }
                                }
                            },
                            onOpenRomsTab = { activeTab = AppTab.ROMS },
                            onPickLocalFile = { filePicker.launch(arrayOf("*/*")) },
                        )
                    }

                    AppTab.ROMS -> {
                        RomsTabContent(
                            status = status,
                            setupActive = setupProgress.active,
                            isBusy = isLaunching || isStopping || isInstallingRuntime || setupProgress.active,
                            canBoot = status.hasRoot && status.runtimeInstalled,
                            cardBg = cardBg,
                            subtleBorder = subtleBorder,
                            secondaryText = secondaryText,
                            onPickLocalFile = { filePicker.launch(arrayOf("*/*")) },
                            onDownloadAndSetup = { entry ->
                                SetupService.startDownloadAndSetup(context, entry.id, keepArchive = false)
                            },
                            onBoot = { triggerBoot(it) },
                            onDeleteGuest = { deleteConfirmGuest = it },
                        )
                    }

                    AppTab.TOOLS -> {
                        ToolsTabContent(
                            status = status,
                            selfCheckRunning = selfCheckRunning,
                            selfCheckOutput = selfCheckOutput,
                            logsText = logsText,
                            isInstallingRuntime = isInstallingRuntime,
                            feedbackMsg = feedbackMsg ?: runtimeMsg,
                            cardBg = cardBg,
                            subtleBorder = subtleBorder,
                            secondaryText = secondaryText,
                            onRunSelfCheck = {
                                selfCheckRunning = true
                                selfCheckOutput = "Running non-destructive checks on Xiaomi 17T..."
                                scope.launch {
                                    val (_, out) = RootShell.runSelfCheck()
                                    selfCheckOutput = out.trim()
                                    selfCheckRunning = false
                                    status = RootShell.probeStatus(context)
                                }
                            },
                            onRefreshLogs = {
                                scope.launch { logsText = RootShell.readLogs() }
                            },
                            onCopyLogs = {
                                val cm = context.getSystemService(ClipboardManager::class.java)
                                cm?.setPrimaryClip(ClipData.newPlainText("OneOS 17T Logs", logsText))
                                feedbackMsg = "Logs copied to clipboard."
                            },
                            onReinstallRuntime = {
                                isInstallingRuntime = true
                                scope.launch {
                                    val res = RuntimeInstaller.ensureInstalled(context, force = true)
                                    runtimeMsg = res.message
                                    feedbackMsg = res.message
                                    isInstallingRuntime = false
                                    status = RootShell.probeStatus(context)
                                }
                            },
                            onRestoreHost = {
                                scope.launch {
                                    val (rc, out) = RootShell.restoreHostServices()
                                    status = RootShell.probeStatus(context)
                                    feedbackMsg = if (out.contains("EMERGENCY_RESTORE_HOST_OK")) {
                                        "Host services restored (rc=$rc)."
                                    } else {
                                        "Restore issue (rc=$rc): ${out.trim().takeLast(160)}"
                                    }
                                }
                            },
                            isBusy = isLaunching || isStopping || isInstallingRuntime || setupProgress.active,
                            onRequestCleanupAll = { showCleanupAllDialog = true },
                        )
                    }
                }

                Spacer(Modifier.height(8.dp))
            }
        }

        // Fullscreen Boot / Stop Loading Overlay
        AnimatedVisibility(
            visible = isLaunching || isStopping,
            modifier = Modifier.fillMaxSize(),
        ) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .background(if (dark) Color(0xEA0A0D12) else Color(0xECF4F6FA)),
                contentAlignment = Alignment.Center,
            ) {
                Surface(
                    shape = RoundedCornerShape(30.dp),
                    color = cardBg,
                    modifier = Modifier
                        .padding(horizontal = 32.dp)
                        .border(1.dp, subtleBorder, RoundedCornerShape(30.dp)),
                ) {
                    Column(
                        modifier = Modifier.padding(horizontal = 30.dp, vertical = 28.dp),
                        horizontalAlignment = Alignment.CenterHorizontally,
                        verticalArrangement = Arrangement.spacedBy(16.dp),
                    ) {
                        HyperOsSpinner(size = 64.dp, strokeWidth = 5.dp)
                        Text(
                            text = if (isStopping) "Stopping Container..." else "OneOS 17T",
                            fontSize = 20.sp,
                            fontWeight = FontWeight.Bold,
                            color = MaterialTheme.colorScheme.onSurface,
                        )
                        Text(
                            text = if (isStopping) "Releasing cgroup2 & isolated mounts" else launchStage,
                            fontSize = 13.sp,
                            color = secondaryText,
                        )
                    }
                }
            }
        }
    }

    // Dialog: Start Native Mode confirmation
    pendingNativeBoot?.let { gid ->
        val title = status.installedGuests.firstOrNull { it.id == gid }?.title ?: gid
        AlertDialog(
            onDismissRequest = { pendingNativeBoot = null },
            title = { Text("Start $title in Native Mode?") },
            text = {
                Text(
                    "$NativeModeWarning\n\n" +
                        "Native Mode pauses HyperOS 4 userspace while the guest uses the hardware directly.\n\n" +
                        "Boot takes about 15-20 seconds, and the OneOS app is paused while Native Mode is running.\n\n" +
                        "When mobile data is enabled, the guest uses it for internet and Wi-Fi is re-enabled when HyperOS returns.\n\n" +
                        "A boot timeout or guest crash also restores HyperOS automatically."
                )
            },
            confirmButton = {
                Button(
                    colors = ButtonDefaults.buttonColors(containerColor = HyperAmber, contentColor = Color.White),
                    onClick = {
                        pendingNativeBoot = null
                        startBoot(gid)
                    },
                ) {
                    Text("Start Native Mode")
                }
            },
            dismissButton = {
                TextButton(onClick = { pendingNativeBoot = null }) {
                    Text("Cancel")
                }
            },
        )
    }

    // Dialog: Import Local ROM File Name
    if (pendingImportUri != null) {
        AlertDialog(
            onDismissRequest = { pendingImportUri = null },
            title = { Text("Import Custom ROM Image") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    Text(
                        "Supports raw .img, Android sparse .img (auto-converted via oneos-simg2img), .img.gz, .img.xz, and .zip archives.",
                        fontSize = 13.sp,
                    )
                    OutlinedTextField(
                        value = pendingImportName,
                        onValueChange = { pendingImportName = it },
                        label = { Text("ROM slot ID (letters, digits, - or _)") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            },
            confirmButton = {
                Button(
                    onClick = {
                        val uri = pendingImportUri ?: return@Button
                        val cleanId = SetupService.sanitizeGuestId(pendingImportName).ifEmpty { "custom-rom" }
                        if (status.installedGuests.any { it.id == cleanId }) {
                            feedbackMsg = "Error: guest '$cleanId' already exists. Choose a different ROM slot ID or delete it first."
                            pendingImportUri = null
                            return@Button
                        }
                        pendingImportUri = null
                        SetupService.startImportUri(context, cleanId, cleanId, uri)
                    },
                ) {
                    Text("Import & Set Up")
                }
            },
            dismissButton = {
                TextButton(onClick = { pendingImportUri = null }) {
                    Text("Cancel")
                }
            },
        )
    }

    // Dialog: Delete Installed ROM
    deleteConfirmGuest?.let { g ->
        AlertDialog(
            onDismissRequest = { deleteConfirmGuest = null },
            title = { Text("Delete ${g.title}?") },
            text = {
                Text(
                    "Removes /data/adb/oneos-mi/guests/${g.id} (${g.sizeLabel}) and its guest app data. Host HyperOS 4 is untouched."
                )
            },
            confirmButton = {
                Button(
                    colors = ButtonDefaults.buttonColors(containerColor = HyperRed),
                    onClick = {
                        deleteConfirmGuest = null
                        scope.launch {
                            val (rc, out) = RootShell.deleteGuest(g.id)
                            status = RootShell.probeStatus(context)
                            feedbackMsg = if (rc == 0 && out.contains("DELETED=")) {
                                "Deleted ${g.title}."
                            } else {
                                "Error: delete failed (rc=$rc): ${out.trim().takeLast(140)}"
                            }
                        }
                    },
                ) {
                    Text("Delete")
                }
            },
            dismissButton = {
                TextButton(onClick = { deleteConfirmGuest = null }) {
                    Text("Cancel")
                }
            },
        )
    }

    // Dialog: Remove All OneOS Data
    if (showCleanupAllDialog) {
        AlertDialog(
            onDismissRequest = { showCleanupAllDialog = false },
            title = { Text("Remove All OneOS Data?") },
            text = {
                Text(
                    "Stops any running guest and removes /data/adb/oneos-mi/ plus downloaded ROM archives. Host HyperOS 4 and shark-en temproot are untouched."
                )
            },
            confirmButton = {
                Button(
                    colors = ButtonDefaults.buttonColors(containerColor = HyperRed),
                    onClick = {
                        showCleanupAllDialog = false
                        scope.launch {
                            val (rc, out) = RootShell.cleanupAll(context)
                            status = RootShell.probeStatus(context)
                            feedbackMsg = if (rc == 0 && out.contains("CLEANUP COMPLETE")) {
                                "Removed all OneOS data cleanly."
                            } else {
                                "Error: cleanup failed (rc=$rc): ${out.trim().takeLast(160)}"
                            }
                        }
                    },
                ) {
                    Text("Remove Everything")
                }
            },
            dismissButton = {
                TextButton(onClick = { showCleanupAllDialog = false }) {
                    Text("Cancel")
                }
            },
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun HomeTabContent(
    status: ErvinStatus,
    selectedGuest: String,
    onSelectGuest: (String) -> Unit,
    refreshHz: Int,
    onSelectHz: (Int) -> Unit,
    nativeMode: Boolean,
    onToggleNativeMode: (Boolean) -> Unit,
    nativeDataSim: String,
    onSelectNativeDataSim: (String) -> Unit,
    standbyEnabled: Boolean,
    onToggleStandby: (Boolean) -> Unit,
    autoConfirm: Boolean,
    onToggleAutoConfirm: (Boolean) -> Unit,
    isBusy: Boolean,
    feedbackMsg: String?,
    cardBg: Color,
    subtleBorder: Color,
    secondaryText: Color,
    onBoot: (String) -> Unit,
    onConfirm: () -> Unit,
    onStop: () -> Unit,
    onOpenRomsTab: () -> Unit,
    onPickLocalFile: () -> Unit,
) {
    // Status Pills
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        StatusPill(
            icon = Icons.Rounded.Security,
            label = if (status.hasRoot) "Temproot OK" else "No Root",
            color = if (status.hasRoot) HyperGreen else HyperAmber,
            modifier = Modifier.weight(1f),
        )
        StatusPill(
            icon = Icons.Rounded.Memory,
            label = if (status.isWarmStandby) {
                val ram = if (status.guestRamMb > 0) " ${status.guestRamMb}M" else ""
                "Warm: ${status.activeGuest}$ram"
            } else {
                "${status.installedGuests.size} ROM(s)"
            },
            color = if (status.isWarmStandby) HyperAmber else secondaryText,
            modifier = Modifier.weight(1f),
        )
    }

    // Hero Launch Card
    Surface(
        shape = RoundedCornerShape(28.dp),
        color = cardBg,
        modifier = Modifier
            .fillMaxWidth()
            .border(1.dp, subtleBorder, RoundedCornerShape(28.dp)),
    ) {
        Column(
            modifier = Modifier.padding(20.dp),
            verticalArrangement = Arrangement.spacedBy(14.dp),
        ) {
            val activeGuestObj = status.installedGuests.firstOrNull { it.id == selectedGuest }
                ?: status.installedGuests.firstOrNull()

            if (activeGuestObj == null) {
                Text(
                    text = "No Custom ROM Installed Yet",
                    fontSize = 20.sp,
                    fontWeight = FontWeight.Bold,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    text = "Download an Android 17 custom ROM (LineageOS 24 is ~1.08 GB and boots fastest) or import an existing .img / .img.gz / .img.xz file directly on your Xiaomi 17T.",
                    fontSize = 13.sp,
                    color = secondaryText,
                )
                Button(
                    onClick = onOpenRomsTab,
                    enabled = status.hasRoot && !isBusy,
                    shape = RoundedCornerShape(18.dp),
                    colors = ButtonDefaults.buttonColors(containerColor = HyperBlue, contentColor = Color.White),
                    contentPadding = PaddingValues(horizontal = 16.dp, vertical = 14.dp),
                    modifier = Modifier
                        .fillMaxWidth()
                        .defaultMinSize(minHeight = 50.dp),
                ) {
                    Icon(Icons.Rounded.Download, null, Modifier.size(18.dp))
                    Spacer(Modifier.width(8.dp))
                    Text(
                        text = "Browse & Download ROMs",
                        fontSize = 14.sp,
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                OutlinedButton(
                    onClick = onPickLocalFile,
                    enabled = status.hasRoot && !isBusy,
                    shape = RoundedCornerShape(18.dp),
                    contentPadding = PaddingValues(horizontal = 16.dp, vertical = 13.dp),
                    modifier = Modifier
                        .fillMaxWidth()
                        .defaultMinSize(minHeight = 48.dp),
                ) {
                    Icon(Icons.Rounded.FolderOpen, null, Modifier.size(18.dp))
                    Spacer(Modifier.width(8.dp))
                    Text(
                        text = "Import Local ROM File",
                        fontSize = 14.sp,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            } else {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Column(modifier = Modifier.weight(1f)) {
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Text(
                                text = activeGuestObj.title,
                                fontSize = 21.sp,
                                fontWeight = FontWeight.Bold,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                            TagPill(
                                text = if (activeGuestObj.id == PrimaryRomId) "Verified / Recommended" else "Experimental",
                                color = if (activeGuestObj.id == PrimaryRomId) HyperGreen else HyperAmber,
                            )
                        }
                        Text(
                            text = if (nativeMode) {
                                "Native Mode • ${status.displayLabel} @ ${refreshHz} Hz Direct HW • ${activeGuestObj.sizeLabel}"
                            } else {
                                "Guest Mode (Zero-Stop) • ${status.displayLabel} @ ${refreshHz} Hz 4-Fence EGL • ${activeGuestObj.sizeLabel}"
                            },
                            fontSize = 12.5.sp,
                            lineHeight = 17.sp,
                            color = secondaryText,
                        )
                    }
                    Box(
                        modifier = Modifier
                            .size(44.dp)
                            .clip(CircleShape)
                            .background(Brush.linearGradient(listOf(HyperBlue, HyperBlueLight))),
                        contentAlignment = Alignment.Center,
                    ) {
                        Icon(Icons.Rounded.Speed, null, tint = Color.White, modifier = Modifier.size(22.dp))
                    }
                }

                // Quick-switch pills if multiple ROMs are installed (wrapping FlowRow so all ROMs are visible)
                if (status.installedGuests.size > 1) {
                    FlowRow(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        status.installedGuests.forEach { g ->
                            val sel = g.id == activeGuestObj.id
                            Box(
                                modifier = Modifier
                                    .clip(RoundedCornerShape(14.dp))
                                    .background(
                                        if (sel) HyperBlue
                                        else MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.7f)
                                    )
                                    .clickable { onSelectGuest(g.id) }
                                    .padding(horizontal = 12.dp, vertical = 7.dp),
                            ) {
                                Text(
                                    text = g.title,
                                    fontSize = 12.5.sp,
                                    fontWeight = FontWeight.SemiBold,
                                    color = if (sel) Color.White else MaterialTheme.colorScheme.onSurface,
                                )
                            }
                        }
                    }
                }

                if (activeGuestObj.id != PrimaryRomId) {
                    Text(
                        text = ExperimentalRomWarning,
                        fontSize = 11.5.sp,
                        lineHeight = 16.sp,
                        color = HyperAmber,
                    )
                }
                if (nativeMode) {
                    Text(
                        text = NativeModeWarning,
                        fontSize = 11.5.sp,
                        lineHeight = 16.sp,
                        color = HyperAmber,
                    )
                }

                val isSameWarm = !nativeMode && status.isWarmStandby && status.activeGuest == activeGuestObj.id
                Button(
                    onClick = { onBoot(activeGuestObj.id) },
                    enabled = status.hasRoot && status.runtimeInstalled && !isBusy,
                    shape = RoundedCornerShape(20.dp),
                    colors = ButtonDefaults.buttonColors(containerColor = if (nativeMode) HyperGreen else HyperBlue, contentColor = Color.White),
                    contentPadding = PaddingValues(horizontal = 16.dp, vertical = 14.dp),
                    modifier = Modifier
                        .fillMaxWidth()
                        .defaultMinSize(minHeight = 52.dp),
                ) {
                    Icon(Icons.Rounded.PlayArrow, null, Modifier.size(20.dp))
                    Spacer(Modifier.width(8.dp))
                    Text(
                        text = when {
                            nativeMode -> "Boot ${activeGuestObj.title} (Native Direct HW)"
                            isSameWarm -> "Instant Resume (<1s)"
                            status.isWarmStandby -> "Switch to ${activeGuestObj.title}"
                            else -> "Boot ${activeGuestObj.title}"
                        },
                        fontSize = 15.sp,
                        fontWeight = FontWeight.SemiBold,
                        lineHeight = 19.sp,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                }

                AnimatedVisibility(visible = status.isWarmStandby) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        OutlinedButton(
                            onClick = onConfirm,
                            shape = RoundedCornerShape(16.dp),
                            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 11.dp),
                            modifier = Modifier
                                .weight(1f)
                                .defaultMinSize(minHeight = 44.dp),
                        ) {
                            Icon(Icons.Rounded.CheckCircle, null, Modifier.size(16.dp))
                            Spacer(Modifier.width(5.dp))
                            Text("Confirm", fontSize = 12.5.sp, maxLines = 1, softWrap = false, overflow = TextOverflow.Ellipsis)
                        }
                        OutlinedButton(
                            onClick = onStop,
                            shape = RoundedCornerShape(16.dp),
                            colors = ButtonDefaults.outlinedButtonColors(contentColor = HyperRed),
                            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 11.dp),
                            modifier = Modifier
                                .weight(1f)
                                .defaultMinSize(minHeight = 44.dp),
                        ) {
                            Icon(Icons.Rounded.PowerSettingsNew, null, Modifier.size(16.dp))
                            Spacer(Modifier.width(5.dp))
                            Text("Full Stop", fontSize = 12.5.sp, maxLines = 1, softWrap = false, overflow = TextOverflow.Ellipsis)
                        }
                    }
                }
            }

            feedbackMsg?.let { msg ->
                Text(
                    text = msg,
                    fontSize = 12.sp,
                    color = if (msg.startsWith("Error:") || msg.contains("failed", true)) HyperRed else HyperGreen,
                    fontWeight = FontWeight.Medium,
                )
            }
            if (status.lastRestoreInfo.isNotEmpty()) {
                Text(
                    text = status.lastRestoreInfo,
                    fontSize = 11.5.sp,
                    color = if (status.lastRestoreInfo.contains("issue", true) || status.lastRestoreInfo.contains("failed", true)) HyperAmber else secondaryText,
                )
            }
        }
    }

    // Display & Safety Settings
    SectionCard(title = "Display & Safety Settings", cardBg = cardBg, border = subtleBorder) {
        Column(verticalArrangement = Arrangement.spacedBy(14.dp)) {
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text("Guest Mode (Zero-Stop — HyperOS stays running)", fontSize = 14.sp, fontWeight = FontWeight.Medium)
                    TagPill("Recommended", HyperGreen)
                }
                Text(
                    text = "Default. Runs LineageOS 24 alongside HyperOS 4 with both in RAM; HyperOS stays alive. Supports <1s Standby / instant resume, warm switching, and clean Full Stop.",
                    fontSize = 12.sp,
                    lineHeight = 16.sp,
                    color = secondaryText,
                )
            }
            Text("Refresh Rate (1.5K AMOLED)", fontSize = 13.sp, color = secondaryText)
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                listOf(60, 90, 120).forEach { hz ->
                    val active = refreshHz == hz
                    Box(
                        modifier = Modifier
                            .weight(1f)
                            .clip(RoundedCornerShape(14.dp))
                            .background(
                                if (active) HyperBlue
                                else MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.6f)
                            )
                            .clickable { onSelectHz(hz) }
                            .padding(vertical = 10.dp),
                        contentAlignment = Alignment.Center,
                    ) {
                        Text(
                            text = "$hz Hz",
                            fontSize = 14.sp,
                            fontWeight = FontWeight.SemiBold,
                            color = if (active) Color.White else MaterialTheme.colorScheme.onSurface,
                        )
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Text("Native Mode — Direct Hardware", fontSize = 14.sp, fontWeight = FontWeight.Medium)
                        TagPill("Verified", HyperGreen)
                    }
                    Text(
                        text = NativeModeWarning,
                        fontSize = 12.sp,
                        lineHeight = 16.sp,
                        color = secondaryText,
                    )
                }
                Spacer(Modifier.width(12.dp))
                Switch(
                    checked = nativeMode,
                    onCheckedChange = onToggleNativeMode,
                    colors = SwitchDefaults.colors(checkedTrackColor = HyperAmber),
                )
            }

            AnimatedVisibility(visible = nativeMode) {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text("Native Data SIM (switched before boot, restored on exit)", fontSize = 13.sp, color = secondaryText)
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        listOf(
                            "auto" to "Auto",
                            "physical" to "Physical SIM",
                            "esim" to "eSIM",
                        ).forEach { (id, label) ->
                            val active = nativeDataSim == id
                            Box(
                                modifier = Modifier
                                    .clip(RoundedCornerShape(14.dp))
                                    .background(
                                        if (active) HyperGreen
                                        else MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.6f)
                                    )
                                    .clickable { onSelectNativeDataSim(id) }
                                    .padding(horizontal = 14.dp, vertical = 9.dp),
                            ) {
                                Text(
                                    text = label,
                                    fontSize = 13.sp,
                                    fontWeight = FontWeight.SemiBold,
                                    color = if (active) Color.White else MaterialTheme.colorScheme.onSurface,
                                )
                            }
                        }
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text("Standby (<1s Instant Resume)", fontSize = 14.sp, fontWeight = FontWeight.Medium)
                    Text("Keeps guest warm in RAM while HyperOS 4 stays active (Zero-Stop mode)", fontSize = 12.sp, lineHeight = 16.sp, color = secondaryText)
                }
                Spacer(Modifier.width(12.dp))
                Switch(
                    checked = standbyEnabled,
                    onCheckedChange = onToggleStandby,
                    enabled = !nativeMode,
                    colors = SwitchDefaults.colors(checkedTrackColor = HyperBlue),
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text("Auto-Return After 60s", fontSize = 14.sp, fontWeight = FontWeight.Medium)
                    Text(
                        "Off (default): stays open indefinitely (Vol+ & Vol- 3s always returns to HyperOS 4). On: automatically returns after 60s unless confirmed.",
                        fontSize = 12.sp, lineHeight = 16.sp, color = secondaryText
                    )
                }
                Spacer(Modifier.width(12.dp))
                Switch(
                    checked = !autoConfirm,
                    onCheckedChange = { onToggleAutoConfirm(!it) },
                    colors = SwitchDefaults.colors(checkedTrackColor = HyperBlue),
                )
            }
        }
    }

    // Hardware Bridges Matrix
    SectionCard(
        title = if (nativeMode) "Native Mode Bridges (Direct HW)" else "Guest Mode Bridges (LineageOS 24)",
        cardBg = cardBg,
        border = subtleBorder,
    ) {
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            if (nativeMode) {
                BridgeChip(Icons.Rounded.Speed, "120Hz HWC3 + PQ", status.runtimeInstalled)
                BridgeChip(Icons.Rounded.TouchApp, "Direct HW Touch", status.runtimeInstalled)
                BridgeChip(Icons.Rounded.CameraAlt, "Camera2 (Back+Front)", status.hasCameraBridge)
                BridgeChip(Icons.Rounded.Storage, "Isolated Storage", status.runtimeInstalled)
                BridgeChip(Icons.Rounded.Wifi, "Mobile Data + DNS", status.hasNetAgent)
                BridgeChip(Icons.AutoMirrored.Rounded.VolumeUp, "Speaker/Mic + BT", status.runtimeInstalled)
                BridgeChip(Icons.Rounded.Memory, "51 Sensors + PowerHAL", status.runtimeInstalled)
            } else {
                BridgeChip(Icons.Rounded.Security, "HyperOS 4 Stays Running", status.runtimeInstalled)
                BridgeChip(Icons.Rounded.Speed, "120Hz 4-Fence EGL", status.runtimeInstalled)
                BridgeChip(Icons.Rounded.TouchApp, "10-Finger NVT Touch", status.runtimeInstalled)
                BridgeChip(Icons.Rounded.CameraAlt, "Camera2 (Back+Front)", status.hasCameraBridge)
                BridgeChip(Icons.Rounded.Storage, "Isolated Storage", status.runtimeInstalled)
                BridgeChip(Icons.Rounded.Wifi, "Wi-Fi + DNS", status.hasNetAgent)
                BridgeChip(Icons.AutoMirrored.Rounded.VolumeUp, "AAudio PCM Sink", status.hasAudioSink)
            }
        }
        if (!nativeMode) {
            Text(
                text = "Primary tested configuration: LineageOS 24 Guest Mode (Zero-Stop). HyperOS 4 remains alive in RAM with <1s standby resume.",
                fontSize = 11.5.sp,
                lineHeight = 16.sp,
                color = secondaryText,
            )
        }
    }

    Text(
        text = "Emergency Escape: Hold Volume Up + Volume Down for 3s to return to HyperOS 4 in <16 ms without rebooting (preserves shark-en KernelSU temproot).",
        fontSize = 11.5.sp,
        lineHeight = 16.sp,
        color = secondaryText,
        modifier = Modifier.padding(horizontal = 4.dp),
    )
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RomsTabContent(
    status: ErvinStatus,
    setupActive: Boolean,
    isBusy: Boolean = setupActive,
    canBoot: Boolean = status.hasRoot && status.runtimeInstalled,
    cardBg: Color,
    subtleBorder: Color,
    secondaryText: Color,
    onPickLocalFile: () -> Unit,
    onDownloadAndSetup: (RomCatalogEntry) -> Unit,
    onBoot: (String) -> Unit,
    onDeleteGuest: (InstalledGuest) -> Unit,
) {
    // Import Local File Card
    SectionCard(title = "Import Local ROM File", cardBg = cardBg, border = subtleBorder) {
        Text(
            text = "Pick any .img, Android sparse .img, .img.gz, .img.xz, or .zip directly from your phone storage.",
            fontSize = 12.5.sp,
            lineHeight = 18.sp,
            color = secondaryText,
        )
        Button(
            onClick = onPickLocalFile,
            enabled = status.hasRoot && !isBusy,
            shape = RoundedCornerShape(16.dp),
            colors = ButtonDefaults.buttonColors(containerColor = HyperBlue, contentColor = Color.White),
            contentPadding = PaddingValues(horizontal = 16.dp, vertical = 12.dp),
            modifier = Modifier
                .fillMaxWidth()
                .defaultMinSize(minHeight = 46.dp),
        ) {
            Icon(Icons.Rounded.FolderOpen, null, Modifier.size(18.dp))
            Spacer(Modifier.width(8.dp))
            Text(
                text = "Pick ROM File",
                fontWeight = FontWeight.SemiBold,
                maxLines = 1,
                softWrap = false,
            )
        }
    }

    // Installed ROMs
    if (status.installedGuests.isNotEmpty()) {
        SectionCard(title = "Installed ROMs (${status.installedGuests.size})", cardBg = cardBg, border = subtleBorder) {
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                status.installedGuests.forEach { g ->
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .clip(RoundedCornerShape(18.dp))
                            .background(HyperGreen.copy(alpha = 0.08f))
                            .border(1.dp, HyperGreen.copy(alpha = 0.28f), RoundedCornerShape(18.dp))
                            .padding(14.dp),
                        verticalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.SpaceBetween,
                        ) {
                            Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                                Text(g.title, fontSize = 15.5.sp, fontWeight = FontWeight.SemiBold)
                                Text("${g.sdkLabel} • ${g.sizeLabel} on disk", fontSize = 12.sp, color = secondaryText)
                                FlowRow(
                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                    verticalArrangement = Arrangement.spacedBy(6.dp),
                                ) {
                                    TagPill(
                                        text = if (g.id == PrimaryRomId) "Verified / Recommended" else "Experimental",
                                        color = if (g.id == PrimaryRomId) HyperGreen else HyperAmber,
                                    )
                                    TagPill("Ready", HyperGreen)
                                }
                                if (g.id != PrimaryRomId) {
                                    Text(
                                        text = ExperimentalRomWarning,
                                        fontSize = 11.5.sp,
                                        lineHeight = 16.sp,
                                        color = HyperAmber,
                                    )
                                }
                            }
                        }
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            Button(
                                onClick = { onBoot(g.id) },
                                enabled = canBoot && !isBusy,
                                shape = RoundedCornerShape(14.dp),
                                colors = ButtonDefaults.buttonColors(containerColor = HyperBlue, contentColor = Color.White),
                                contentPadding = PaddingValues(horizontal = 14.dp, vertical = 10.dp),
                                modifier = Modifier
                                    .weight(1f)
                                    .defaultMinSize(minHeight = 42.dp),
                            ) {
                                Icon(Icons.Rounded.PlayArrow, null, Modifier.size(18.dp))
                                Spacer(Modifier.width(6.dp))
                                Text("Boot", fontSize = 13.5.sp, fontWeight = FontWeight.SemiBold, maxLines = 1, softWrap = false)
                            }
                            OutlinedButton(
                                onClick = { onDeleteGuest(g) },
                                enabled = !isBusy,
                                shape = RoundedCornerShape(14.dp),
                                colors = ButtonDefaults.outlinedButtonColors(contentColor = HyperRed),
                                contentPadding = PaddingValues(horizontal = 14.dp, vertical = 10.dp),
                                modifier = Modifier.defaultMinSize(minHeight = 42.dp),
                            ) {
                                Icon(Icons.Rounded.Delete, contentDescription = "Delete", modifier = Modifier.size(18.dp))
                                Spacer(Modifier.width(4.dp))
                                Text("Delete", fontSize = 13.sp, maxLines = 1, softWrap = false)
                            }
                        }
                    }
                }
            }
        }
    }

    // Downloadable ROM Catalog
    SectionCard(title = "Downloadable Custom ROMs", cardBg = cardBg, border = subtleBorder) {
        Surface(
            shape = RoundedCornerShape(14.dp),
            color = HyperAmber.copy(alpha = 0.10f),
            modifier = Modifier
                .fillMaxWidth()
                .border(1.dp, HyperAmber.copy(alpha = 0.35f), RoundedCornerShape(14.dp)),
        ) {
            Column(
                modifier = Modifier.padding(12.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Text(
                    text = "LineageOS 24 is the Verified / Recommended primary ROM.",
                    fontSize = 12.5.sp,
                    fontWeight = FontWeight.SemiBold,
                    color = HyperGreen,
                )
                Text(
                    text = ExperimentalRomWarning,
                    fontSize = 12.sp,
                    lineHeight = 17.sp,
                    color = secondaryText,
                )
            }
        }
        Text(
            text = "Resumable Wi-Fi downloads from OneOS mirror. LineageOS 24 is the smallest & fastest Android 17 ROM.",
            fontSize = 12.sp,
            lineHeight = 17.sp,
            color = secondaryText,
        )
        Column(verticalArrangement = Arrangement.spacedBy(12.dp)) {
            val installedIds = status.installedGuests.map { it.id }.toSet()
            RomCatalog.entries.forEach { entry ->
                val isInstalled = entry.id in installedIds
                val hasDownloadedArchive = entry.fileName in status.downloadedArchives
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clip(RoundedCornerShape(18.dp))
                        .background(MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.45f))
                        .padding(14.dp),
                    verticalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Text(
                            text = entry.title,
                            fontSize = 16.sp,
                            fontWeight = FontWeight.Bold,
                            modifier = Modifier.weight(1f),
                        )
                        Spacer(Modifier.width(8.dp))
                        TagPill(
                            text = if (isInstalled) "Installed" else entry.sizeLabel,
                            color = if (isInstalled) HyperGreen else secondaryText,
                        )
                    }
                    Text(
                        text = entry.subtitle,
                        fontSize = 12.5.sp,
                        lineHeight = 17.sp,
                        color = secondaryText,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        TagPill(
                            text = if (entry.id == PrimaryRomId) "Verified / Recommended" else "Experimental",
                            color = if (entry.id == PrimaryRomId) HyperGreen else HyperAmber,
                        )
                        TagPill("${entry.androidVersion} (SDK ${entry.sdk})", HyperBlueLight)
                        TagPill(
                            if (entry.hasGapps) "GApps" else "Vanilla",
                            if (entry.hasGapps) HyperGreen else secondaryText,
                        )
                    }
                    if (isInstalled) {
                        Button(
                            onClick = { onBoot(entry.id) },
                            enabled = canBoot && !isBusy,
                            shape = RoundedCornerShape(14.dp),
                            colors = ButtonDefaults.buttonColors(containerColor = HyperGreen, contentColor = Color.White),
                            contentPadding = PaddingValues(horizontal = 16.dp, vertical = 10.dp),
                            modifier = Modifier
                                .fillMaxWidth()
                                .defaultMinSize(minHeight = 42.dp),
                        ) {
                            Icon(Icons.Rounded.PlayArrow, null, Modifier.size(18.dp))
                            Spacer(Modifier.width(6.dp))
                            Text("Boot ${entry.title}", fontSize = 13.5.sp, fontWeight = FontWeight.SemiBold, maxLines = 1, softWrap = false)
                        }
                    } else {
                        Button(
                            onClick = { onDownloadAndSetup(entry) },
                            enabled = status.hasRoot && !isBusy,
                            shape = RoundedCornerShape(14.dp),
                            colors = ButtonDefaults.buttonColors(containerColor = HyperBlue, contentColor = Color.White),
                            contentPadding = PaddingValues(horizontal = 16.dp, vertical = 10.dp),
                            modifier = Modifier
                                .fillMaxWidth()
                                .defaultMinSize(minHeight = 42.dp),
                        ) {
                            Icon(Icons.Rounded.Download, null, Modifier.size(18.dp))
                            Spacer(Modifier.width(6.dp))
                            Text(
                                text = if (hasDownloadedArchive) "Set Up (${entry.sizeLabel})" else "Download & Set Up (${entry.sizeLabel})",
                                fontSize = 13.5.sp,
                                fontWeight = FontWeight.SemiBold,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun ToolsTabContent(
    status: ErvinStatus,
    selfCheckRunning: Boolean,
    selfCheckOutput: String,
    logsText: String,
    isInstallingRuntime: Boolean,
    feedbackMsg: String?,
    cardBg: Color,
    subtleBorder: Color,
    secondaryText: Color,
    onRunSelfCheck: () -> Unit,
    onRefreshLogs: () -> Unit,
    onCopyLogs: () -> Unit,
    onReinstallRuntime: () -> Unit,
    onRestoreHost: () -> Unit,
    isBusy: Boolean,
    onRequestCleanupAll: () -> Unit,
) {
    if (feedbackMsg != null) {
        Text(
            text = feedbackMsg,
            fontSize = 12.sp,
            color = if (feedbackMsg.startsWith("Error:") || feedbackMsg.contains("failed", true) || feedbackMsg.contains("issue", true)) HyperRed else HyperGreen,
            fontWeight = FontWeight.Medium,
        )
    }
    SectionCard(title = "Xiaomi 17T Hardware Self-Check", cardBg = cardBg, border = subtleBorder) {
        Text(
            text = "Verified configurations: LineageOS 24 Guest Mode (Zero-Stop) and Native Mode (Direct Hardware). Non-destructive check of preflight, isolated binderfs, 2nd servicemanager, Android 17 libgui ABI, Mali-G720 DMA-BUF clone, NVT touch, watchdog, camera, audio, and Native Mode readiness.",
            fontSize = 12.5.sp,
            color = secondaryText,
        )
        Button(
            onClick = onRunSelfCheck,
            enabled = status.hasRoot && status.runtimeInstalled && !selfCheckRunning && !isBusy,
            shape = RoundedCornerShape(16.dp),
            colors = ButtonDefaults.buttonColors(containerColor = HyperBlue, contentColor = Color.White),
            contentPadding = PaddingValues(horizontal = 16.dp, vertical = 12.dp),
            modifier = Modifier
                .fillMaxWidth()
                .defaultMinSize(minHeight = 46.dp),
        ) {
            Icon(Icons.Rounded.Build, null, Modifier.size(18.dp))
            Spacer(Modifier.width(8.dp))
            Text(
                text = if (selfCheckRunning) "Running Checks..." else "Run Hardware Self-Check",
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        if (selfCheckOutput.isNotEmpty()) {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .clip(RoundedCornerShape(14.dp))
                    .background(MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.65f))
                    .padding(12.dp),
            ) {
                Text(
                    text = selfCheckOutput,
                    fontFamily = FontFamily.Monospace,
                    fontSize = 10.5.sp,
                    lineHeight = 14.sp,
                    color = MaterialTheme.colorScheme.onSurface,
                )
            }
        }
    }

    SectionCard(title = "Session & Boot Logs", cardBg = cardBg, border = subtleBorder) {
        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            OutlinedButton(
                onClick = onRefreshLogs,
                enabled = status.hasRoot,
                shape = RoundedCornerShape(14.dp),
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 10.dp),
                modifier = Modifier
                    .weight(1f)
                    .defaultMinSize(minHeight = 42.dp),
            ) {
                Icon(Icons.Rounded.Refresh, null, Modifier.size(16.dp))
                Spacer(Modifier.width(5.dp))
                Text("Refresh", fontSize = 12.5.sp, maxLines = 1, softWrap = false)
            }
            OutlinedButton(
                onClick = onCopyLogs,
                enabled = status.hasRoot && !logsText.startsWith("Tap Refresh"),
                shape = RoundedCornerShape(14.dp),
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 10.dp),
                modifier = Modifier
                    .weight(1f)
                    .defaultMinSize(minHeight = 42.dp),
            ) {
                Icon(Icons.Rounded.ContentCopy, null, Modifier.size(16.dp))
                Spacer(Modifier.width(5.dp))
                Text("Copy Logs", fontSize = 12.5.sp, maxLines = 1, softWrap = false)
            }
        }
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .clip(RoundedCornerShape(14.dp))
                .background(MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.65f))
                .padding(12.dp),
        ) {
            Text(
                text = logsText,
                fontFamily = FontFamily.Monospace,
                fontSize = 10.5.sp,
                lineHeight = 14.sp,
                color = MaterialTheme.colorScheme.onSurface,
            )
        }
    }

    SectionCard(title = "Maintenance", cardBg = cardBg, border = subtleBorder) {
        Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
            OutlinedButton(
                onClick = onRestoreHost,
                enabled = status.hasRoot && !isBusy,
                shape = RoundedCornerShape(14.dp),
                contentPadding = PaddingValues(horizontal = 14.dp, vertical = 12.dp),
                modifier = Modifier
                    .fillMaxWidth()
                    .defaultMinSize(minHeight = 46.dp),
            ) {
                Text(
                    text = "Restore HyperOS Services / Cleanup Guest",
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            OutlinedButton(
                onClick = onReinstallRuntime,
                enabled = status.hasRoot && !isInstallingRuntime && !isBusy,
                shape = RoundedCornerShape(14.dp),
                contentPadding = PaddingValues(horizontal = 14.dp, vertical = 12.dp),
                modifier = Modifier
                    .fillMaxWidth()
                    .defaultMinSize(minHeight = 46.dp),
            ) {
                Text(
                    text = if (isInstallingRuntime) "Installing Bundled Runtime..."
                    else "Reinstall Runtime (${status.runtimeVersion.take(8).ifEmpty { "missing" }})",
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            OutlinedButton(
                onClick = onRequestCleanupAll,
                enabled = status.hasRoot && !isBusy,
                colors = ButtonDefaults.outlinedButtonColors(contentColor = HyperRed),
                shape = RoundedCornerShape(14.dp),
                contentPadding = PaddingValues(horizontal = 14.dp, vertical = 12.dp),
                modifier = Modifier
                    .fillMaxWidth()
                    .defaultMinSize(minHeight = 46.dp),
            ) {
                Icon(Icons.Rounded.Delete, null, Modifier.size(16.dp))
                Spacer(Modifier.width(6.dp))
                Text("Remove All OneOS Data", maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
        }
    }
}

@Composable
private fun SetupProgressCard(
    progress: SetupProgress,
    cardBg: Color,
    border: Color,
    secondaryText: Color,
    onCancel: () -> Unit,
    onDismiss: () -> Unit,
    onBootNow: () -> Unit,
) {
    val accent = when (progress.phase) {
        SetupPhase.DONE -> HyperGreen
        SetupPhase.ERROR -> HyperRed
        else -> HyperBlue
    }
    Surface(
        shape = RoundedCornerShape(22.dp),
        color = cardBg,
        modifier = Modifier
            .fillMaxWidth()
            .border(1.dp, accent.copy(alpha = 0.45f), RoundedCornerShape(22.dp)),
    ) {
        Column(
            modifier = Modifier.padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = "${progress.guestTitle.ifEmpty { "ROM Setup" }} • ${progress.phase.name}",
                    fontWeight = FontWeight.SemiBold,
                    fontSize = 14.sp,
                    color = accent,
                )
                if (progress.active) {
                    TextButton(onClick = onCancel) {
                        Text("Cancel", color = HyperRed, fontSize = 12.5.sp)
                    }
                } else {
                    IconButton(onClick = onDismiss, modifier = Modifier.size(28.dp)) {
                        Icon(Icons.Rounded.Close, contentDescription = "Dismiss", tint = secondaryText)
                    }
                }
            }
            Text(progress.message, fontSize = 12.5.sp, color = MaterialTheme.colorScheme.onSurface)
            if (progress.active) {
                val frac = progress.fraction
                if (frac != null) {
                    LinearProgressIndicator(
                        progress = { frac },
                        color = HyperBlue,
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(7.dp)
                            .clip(RoundedCornerShape(4.dp)),
                    )
                } else {
                    LinearProgressIndicator(
                        color = HyperBlue,
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(7.dp)
                            .clip(RoundedCornerShape(4.dp)),
                    )
                }
            } else if (progress.phase == SetupPhase.DONE && progress.guestId.isNotEmpty()) {
                Button(
                    onClick = onBootNow,
                    shape = RoundedCornerShape(14.dp),
                    colors = ButtonDefaults.buttonColors(containerColor = HyperGreen, contentColor = Color.White),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Icon(Icons.Rounded.PlayArrow, null, Modifier.size(18.dp))
                    Spacer(Modifier.width(6.dp))
                    Text("Boot ${progress.guestTitle} Now")
                }
            }
        }
    }
}

@Composable
private fun SectionCard(
    title: String,
    cardBg: Color,
    border: Color,
    content: @Composable () -> Unit,
) {
    Surface(
        shape = RoundedCornerShape(24.dp),
        color = cardBg,
        modifier = Modifier
            .fillMaxWidth()
            .border(1.dp, border, RoundedCornerShape(24.dp)),
    ) {
        Column(
            modifier = Modifier.padding(18.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Text(
                text = title,
                fontSize = 15.sp,
                fontWeight = FontWeight.SemiBold,
                color = MaterialTheme.colorScheme.onSurface,
            )
            content()
        }
    }
}

@Composable
private fun TagPill(text: String, color: Color) {
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(10.dp))
            .background(color.copy(alpha = 0.14f))
            .padding(horizontal = 8.dp, vertical = 3.dp),
    ) {
        Text(
            text = text,
            fontSize = 11.sp,
            fontWeight = FontWeight.SemiBold,
            color = color,
            maxLines = 3,
            softWrap = true,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

@Composable
private fun StatusPill(
    icon: ImageVector,
    label: String,
    color: Color,
    modifier: Modifier = Modifier,
) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(16.dp))
            .background(color.copy(alpha = 0.12f))
            .padding(horizontal = 12.dp, vertical = 9.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Icon(icon, null, tint = color, modifier = Modifier.size(16.dp))
        Spacer(Modifier.width(6.dp))
        Text(
            text = label,
            fontSize = 11.5.sp,
            fontWeight = FontWeight.SemiBold,
            color = color,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

@Composable
private fun BridgeChip(icon: ImageVector, label: String, active: Boolean) {
    val tint = if (active) HyperGreen else Color(0xFF9CA3AF)
    Row(
        modifier = Modifier
            .clip(RoundedCornerShape(14.dp))
            .background(tint.copy(alpha = 0.12f))
            .padding(horizontal = 10.dp, vertical = 7.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Icon(icon, null, tint = tint, modifier = Modifier.size(15.dp))
        Spacer(Modifier.width(6.dp))
        Text(label, fontSize = 12.sp, fontWeight = FontWeight.Medium, color = tint)
    }
}
