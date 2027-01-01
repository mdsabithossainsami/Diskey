package com.nvmefs.app

import android.Manifest
import android.app.KeyguardManager
import android.content.ActivityNotFoundException
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.os.Build
import android.os.PowerManager
import android.provider.Settings
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.annotation.DrawableRes
import androidx.compose.animation.Crossfade
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.core.net.toUri
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import kotlin.math.roundToInt
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.flowOn
import kotlinx.coroutines.launch

/** The four tabs and the floating bar that switches between them. */
@Composable
internal fun MainScreen(vm: MainViewModel, s: DriveState, phone: Phone.State, snackbar: SnackbarHostState) {
    BackHandler(vm.tab != Tab.Home) { vm.tab = Tab.Home }
    Scaffold(
        snackbarHost = { SnackbarHost(snackbar) },
        bottomBar = {
            Column {
                vm.clipboard?.let { ClipboardBar(vm, it, "Open a folder to put ${if (it.items.size == 1) "it" else "them"} in", false) {} }
                NavBar(vm.tab) { vm.tab = it }
            }
        },
    ) { pad ->
        Crossfade(vm.tab, animationSpec = tween(160), label = "tab") { tab ->
            Column(Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(pad).padding(horizontal = 16.dp).padding(top = 12.dp, bottom = 20.dp),
                verticalArrangement = Arrangement.spacedBy(14.dp)) {
                Text(when (tab) { Tab.Home -> "My Files"; else -> tab.title }, Modifier.padding(horizontal = 4.dp), style = MaterialTheme.typography.headlineMedium, fontWeight = FontWeight.SemiBold)
                when (tab) {
                    Tab.Home -> HomeTab(vm, s, phone)
                    Tab.Files -> FilesTab(vm, s, phone)
                    Tab.Drives -> DrivesTab(vm, s)
                    Tab.Settings -> SettingsTab(vm)
                }
            }
        }
    }
}

@Composable
private fun NavBar(now: Tab, go: (Tab) -> Unit) = Box(Modifier.fillMaxWidth().navigationBarsPadding().padding(horizontal = 16.dp, vertical = 10.dp), Alignment.Center) {
    Surface(shape = CircleShape, color = MaterialTheme.colorScheme.surfaceContainerHigh, shadowElevation = 6.dp) {
        Row(Modifier.padding(6.dp), horizontalArrangement = Arrangement.spacedBy(2.dp)) {
            for (t in Tab.entries) {
                val on = t == now
                val color = if (on) Color.White else MaterialTheme.colorScheme.onSurfaceVariant
                Row(Modifier.clip(CircleShape).background(if (on) Indigo else Color.Transparent).selectable(on, role = Role.Tab) { go(t) }
                    .heightIn(min = 48.dp).padding(horizontal = if (on) 18.dp else 16.dp), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    Icon(painterResource(when (t) { Tab.Home -> R.drawable.ic_home; Tab.Files -> R.drawable.ic_folder; Tab.Drives -> R.drawable.ic_drive; Tab.Settings -> R.drawable.ic_settings }),
                        if (on) null else t.title, Modifier.size(22.dp), tint = color)
                    if (on) Text(t.title, color = color, style = MaterialTheme.typography.labelLarge, maxLines = 1)
                }
            }
        }
    }
}

@Composable
private fun Panel(modifier: Modifier = Modifier, onClick: (() -> Unit)? = null, color: Color = MaterialTheme.colorScheme.surfaceContainerLow, content: @Composable ColumnScope.() -> Unit) {
    val shape = RoundedCornerShape(22.dp)
    Column(modifier.fillMaxWidth().clip(shape).background(color).then(if (onClick != null) Modifier.clickable(onClick = onClick) else Modifier).padding(16.dp), content = content)
}

@Composable
private fun Heading(text: String) = Text(text, Modifier.padding(start = 4.dp, top = 8.dp), style = MaterialTheme.typography.titleMedium, fontWeight = FontWeight.SemiBold)

@Composable
private fun Muted(text: String, modifier: Modifier = Modifier) = Text(text, modifier, style = MaterialTheme.typography.bodyMedium, color = MaterialTheme.colorScheme.onSurfaceVariant)

@Composable
internal fun Usage(total: Long, free: Long, modifier: Modifier = Modifier) {
    val used = if (total > 0) ((total - free).toFloat() / total).coerceIn(0f, 1f) else 0f
    Column(modifier, verticalArrangement = Arrangement.spacedBy(6.dp)) {
        LinearProgressIndicator({ used }, Modifier.fillMaxWidth().height(8.dp),
            color = if (used > .9f) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.primary,
            trackColor = MaterialTheme.colorScheme.outlineVariant, gapSize = 0.dp, drawStopIndicator = {})
        FlowRow(Modifier.fillMaxWidth(), Arrangement.SpaceBetween) {
            Text("${sizeText(total - free)} used", Modifier.padding(end = 12.dp), style = MaterialTheme.typography.bodySmall)
            Text("${sizeText(free)} free of ${sizeText(total)}", style = MaterialTheme.typography.bodySmall)
        }
    }
}

// ---- home ----
@Composable
private fun HomeTab(vm: MainViewModel, s: DriveState, phone: Phone.State) {
    val v = phone.volume ?: return
    if (phone.allowed) Row(Modifier.fillMaxWidth().clip(CircleShape).background(MaterialTheme.colorScheme.surfaceContainerLow).clickable { vm.search() }.padding(horizontal = 18.dp, vertical = 14.dp),
        verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        Icon(painterResource(R.drawable.ic_search), null, tint = MaterialTheme.colorScheme.onSurfaceVariant)
        Muted("Search files")
    }
    val used = if (v.total > 0) (v.total - v.free).toFloat() / v.total else 0f
    Panel {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(20.dp)) {
            UsedRing(used, 116.dp, 12.dp) { Text("${(used * 100).roundToInt()}%", style = MaterialTheme.typography.headlineSmall, fontWeight = FontWeight.SemiBold) }
            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                Text(v.label, style = MaterialTheme.typography.titleMedium)
                Text("${sizeText(v.free)} free", style = MaterialTheme.typography.titleLarge, fontWeight = FontWeight.SemiBold)
                Muted("${sizeText(v.total - v.free)} of ${sizeText(v.total)} used")
                if (phone.allowed) Button({ vm.showDetails(v) }, Modifier.padding(top = 4.dp), colors = ButtonDefaults.buttonColors(Indigo, Color.White)) { Text("View details") }
            }
        }
    }
    if (!phone.allowed) Allow(vm)
    val volumes = s.volumes.size
    val drive = s.drives.firstOrNull()
    Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        Tile("Phone", if (phone.allowed) "Open folders" else "Needs access", R.drawable.ic_phone, Indigo, Modifier.weight(1f)) { if (phone.allowed) vm.openPhone() else vm.tab = Tab.Files }
        Tile("Drive", when { volumes > 0 -> if (volumes == 1) "1 open" else "$volumes open"; drive == null -> "Not connected"; drive.status == DriveStatus.Ready -> "Connected"
            drive.status == DriveStatus.Ejected -> "Safe to unplug"; drive.status == DriveStatus.Connecting -> "Connecting"; else -> "Needs attention" },
            R.drawable.ic_drive, Forest, Modifier.weight(1f)) { vm.tab = Tab.Drives }
    }
    if (!phone.allowed) return
    Heading("Categories")
    val colors = kindColors()
    for (line in listOf(Kind.Image, Kind.Video, Kind.Audio, Kind.Document, Kind.App, Kind.Archive).chunked(3)) Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        for (k in line) Column(Modifier.weight(1f).clip(RoundedCornerShape(20.dp)).background(tinted(colors[k.ordinal])).clickable { vm.showKind(k) }.padding(vertical = 14.dp),
            horizontalAlignment = Alignment.CenterHorizontally, verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Badge(kindIcon(k), colors[k.ordinal])
            Text(when (k) { Kind.App -> "Apps"; Kind.Archive -> "Archives"; else -> k.title }, style = MaterialTheme.typography.bodyMedium, maxLines = 1)
        }
    }
    Folders(vm)
}

@Composable
private fun Tile(title: String, detail: String, @DrawableRes icon: Int, color: Color, modifier: Modifier, onClick: () -> Unit) =
    Column(modifier.clip(RoundedCornerShape(24.dp)).background(color).clickable(onClick = onClick).padding(18.dp), verticalArrangement = Arrangement.spacedBy(2.dp)) {
        Icon(painterResource(icon), null, Modifier.padding(bottom = 14.dp).size(30.dp), tint = Color.White)
        Text(title, color = Color.White, style = MaterialTheme.typography.titleLarge, fontWeight = FontWeight.SemiBold)
        Text(detail, color = Color.White.copy(alpha = .85f), style = MaterialTheme.typography.bodyMedium, maxLines = 1, overflow = TextOverflow.Ellipsis)
    }

@Composable
private fun Folders(vm: MainViewModel) {
    if (vm.shortcuts.isEmpty()) return
    Heading("My folders")
    for (line in vm.shortcuts.chunked(2)) Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        for ((title, path) in line) Row(Modifier.weight(1f).clip(RoundedCornerShape(20.dp)).background(MaterialTheme.colorScheme.surfaceContainerLow).clickable { vm.openPhone(path) }.padding(12.dp),
            verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
            Badge(R.drawable.ic_folder, MaterialTheme.colorScheme.secondary, 40.dp)
            Text(title, style = MaterialTheme.typography.bodyLarge, maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
        if (line.size == 1) Spacer(Modifier.weight(1f))
    }
}

@Composable
private fun Allow(vm: MainViewModel) {
    val context = LocalContext.current
    val ask = rememberLauncherForActivityResult(ActivityResultContracts.RequestPermission()) { vm.checkPhone() }
    Panel {
        Text("Show the phone's files", style = MaterialTheme.typography.titleMedium)
        Muted("Turn on “Allow access to manage all files” for this app. It has no internet access, so nothing leaves your phone.", Modifier.padding(vertical = 8.dp))
        Button({
            if (Build.VERSION.SDK_INT < 30) ask.launch(Manifest.permission.WRITE_EXTERNAL_STORAGE)
            else try { context.startActivity(Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, "package:${context.packageName}".toUri())) }
            catch (_: ActivityNotFoundException) { context.startActivity(Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION)) }
        }) { Text("Allow access") }
    }
}

// ---- files ----
@Composable
private fun FilesTab(vm: MainViewModel, s: DriveState, phone: Phone.State) {
    phone.volume?.let { v ->
        if (phone.allowed) Place(R.drawable.ic_phone, v.label, null, v.total, v.free, { vm.showDetails(v) }) { vm.openPhone() } else Allow(vm)
    }
    for (d in s.drives.filter { it.status == DriveStatus.Ready }) for (p in d.partitions.filter { it.kind.supported }) PartitionCard(p, s.volume(p), vm.opening == p, { vm.open(p, info = true) }) { vm.open(p) }
    if (s.drives.isEmpty()) Muted("Drives you connect appear here too.", Modifier.padding(horizontal = 4.dp))
    if (phone.allowed) Folders(vm)
}

@Composable
private fun Place(@DrawableRes icon: Int, title: String, detail: String?, total: Long?, free: Long, onInfo: () -> Unit, enabled: Boolean = true, busy: Boolean = false, onClick: () -> Unit) =
    Panel(onClick = onClick.takeIf { enabled }) {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(14.dp)) {
            Badge(icon, MaterialTheme.colorScheme.primary, 48.dp, !enabled)
            Column(Modifier.weight(1f)) {
                Text(title, style = MaterialTheme.typography.titleMedium)
                if (detail != null) Muted(detail)
            }
            if (total != null) IconButton(onInfo) { Icon(painterResource(R.drawable.ic_pie), "Storage details") }
        }
        if (total != null) Usage(total, free, Modifier.padding(top = 12.dp))
        if (busy) LinearProgressIndicator(Modifier.fillMaxWidth().padding(top = 12.dp))
    }

@Composable
private fun PartitionCard(p: PartitionInfo, v: Volume?, opening: Boolean, onInfo: () -> Unit, onClick: () -> Unit) {
    val total = v?.total ?: p.peek?.total
    val locked = p.kind == VolumeKind.BitLocker && v == null
    val kind = if (p.kind == VolumeKind.BitLocker && v != null) "BitLocker, ${v.type}" else v?.type ?: p.peek?.type ?: p.kind.title
    Place(if (locked) R.drawable.ic_lock else R.drawable.ic_drive, v?.label ?: p.peek?.label ?: p.label.ifBlank { "Partition ${p.index + 1}" },
        listOfNotNull(kind, sizeText(p.size).takeIf { total == null }, "locked, tap to unlock".takeIf { locked }, "read-only".takeIf { v?.readOnly == true },
            "not supported".takeIf { !p.kind.supported && p.kind != VolumeKind.Unknown }).joinToString(" · "),
        total, v?.free ?: p.peek?.free ?: 0, onInfo, p.kind.supported, opening, onClick)
}

// ---- drives ----
@Composable
private fun DrivesTab(vm: MainViewModel, s: DriveState) {
    if (s.losses >= 2 && s.drives.none { it.status == DriveStatus.Ready }) Panel(color = MaterialTheme.colorScheme.errorContainer) {
        Text("The drive keeps disconnecting. That usually means it isn't getting enough power. Try the steps under “More power for a hard disk”.",
            color = MaterialTheme.colorScheme.onErrorContainer)
    }
    if (s.drives.isEmpty()) Prompt("Connect your drive",
        (if (s.others.isEmpty()) "" else "Connected now: ${s.others.joinToString()}. No drive has answered yet.\n\n") +
        "Plug an SSD, a hard disk or a pen drive into the phone's USB-C port. If Android offers to format it, dismiss that message: formatting erases everything.",
        "Look for a drive") { DriveManager.rescan() }
    for (d in s.drives) DriveSection(vm, d, s)
    PowerCard()
    PowerHelp(vm)
    LogButton()
}

@Composable
private fun DriveSection(vm: MainViewModel, d: Drive, s: DriveState) = when (d.status) {
    DriveStatus.Connecting -> Panel {
        Text(d.model, style = MaterialTheme.typography.titleLarge)
        LinearProgressIndicator(Modifier.fillMaxWidth().padding(vertical = 12.dp))
        var seconds by remember(d.id) { mutableIntStateOf(0) }
        LaunchedEffect(d.id) { while (true) { delay(1000); seconds++ } }
        Muted(if (seconds < 12) "Connecting. A hard disk takes a few seconds to start."
            else "Still waiting for the disk to start ($seconds s). A disk that clicks, or whose light blinks without its motor spinning, needs more power.${asks(d)}")
    }
    DriveStatus.NeedsPermission -> Prompt("${d.model} found", "Allow this app to use the drive so it can open your files.", "Allow access") { DriveManager.requestPermission(d.id) }
    DriveStatus.Failed -> Prompt("Couldn't open ${d.model}", d.error.orEmpty() + asks(d), "Try again") { DriveManager.rescan(d.id) }
    DriveStatus.Ejected -> Prompt("${d.model}: safe to unplug",
        if (d.hardDisk) "All changes are saved and the disk has stopped. You can disconnect it now." else "All changes are saved. You can disconnect it now.",
        "Open again") { DriveManager.rescan(d.id) }
    DriveStatus.Ready -> {
        Row(Modifier.padding(horizontal = 4.dp), verticalAlignment = Alignment.CenterVertically) {
            Column(Modifier.weight(1f)) {
                Text(d.model, style = MaterialTheme.typography.titleLarge)
                Muted(listOfNotNull("Hard disk".takeIf { d.hardDisk }, sizeText(d.size), if (d.partitions.size == 1) "1 partition" else "${d.partitions.size} partitions").joinToString(" · "))
            }
            OutlinedButton({ vm.eject(d.id) }) { Text("Eject") }
        }
        if (d.partitions.isEmpty()) Muted("No partitions this app can read were found on the drive.")
        for (p in d.partitions) PartitionCard(p, s.volume(p), vm.opening == p, { vm.open(p, info = true) }) { vm.open(p) }
    }
}

private fun asks(d: Drive) = if (d.milliamps > 0) " The enclosure says it needs ${d.milliamps} mA, but a hard disk takes several times that while it starts." else ""

@Composable
private fun Prompt(title: String, body: String, action: String, onClick: () -> Unit) = Panel {
    Text(title, style = MaterialTheme.typography.titleLarge)
    Muted(body, Modifier.padding(vertical = 10.dp))
    Button(onClick) { Text(action) }
}

/** Live, once a second. */
@Composable
private fun PowerCard() {
    val context = LocalContext.current
    val power by remember { PowerMeter.watch(context.applicationContext, DriveManager::somethingConnected).flowOn(Dispatchers.Default) }
        .collectAsStateWithLifecycle(null)
    PowerCard(power ?: return, DriveManager.somethingConnected())
}

@Composable
internal fun PowerCard(p: Power, connected: Boolean) = Panel {
    Text("Power, live", style = MaterialTheme.typography.titleMedium)
    FlowRow(Modifier.padding(top = 8.dp), horizontalArrangement = Arrangement.spacedBy(32.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
        if (p.drive != null) Watts("Drive", "≈ %.1f W".format(p.drive), "highest %.1f W".format(p.peak))
        Watts(if (p.charging) "Into the battery" else "Whole phone", "%.1f W".format(p.watts), "%.2f V × %,d mA".format(p.volts, p.milliamps))
    }
    Muted(when {
        p.charging -> "The phone is charging, so its own use can't be measured."
        p.drive != null -> "The drive's share is estimated from the rise since it was plugged in."
        connected -> "To see the drive's own share, unplug it, wait 5 seconds with this screen open, then plug it in again."
        else -> "Plug in a drive to see how much it takes."
    }, Modifier.padding(top = 8.dp))
}

@Composable
private fun Watts(title: String, value: String, detail: String) = Column {
    val muted = MaterialTheme.colorScheme.onSurfaceVariant
    Text(title, style = MaterialTheme.typography.bodySmall, color = muted)
    Text(value, style = MaterialTheme.typography.headlineSmall)
    Text(detail, style = MaterialTheme.typography.bodySmall, color = muted)
}

/** What can be done about a weak port. No app can raise the port's own limit, and this says so. */
@Composable
private fun PowerHelp(vm: MainViewModel) = Panel {
    val context = LocalContext.current
    var saving by remember { mutableStateOf(false) }
    LaunchedEffect(Unit) { while (true) { saving = context.getSystemService(PowerManager::class.java).isPowerSaveMode; delay(1500) } }
    Text("More power for a hard disk", style = MaterialTheme.typography.titleMedium)
    Muted(if (saving) "Battery saver is on, which can hold the port back. Turn it off while you use a hard disk." else "Battery saver is off. Good.", Modifier.padding(top = 8.dp))
    if (saving) Button({ runCatching { context.startActivity(Intent(Settings.ACTION_BATTERY_SAVER_SETTINGS)) } }, Modifier.padding(top = 8.dp)) { Text("Battery saver settings") }
    Switchable("Low-power mode", "Reads and writes in small steps with short rests. Slower, but easier on a weak port.", vm.gentle, change = vm::goEasy)
    Muted("The phone itself sets how much its USB port gives, and no app can raise that. If a disk still drops out, use a USB hub with its own power supply, or a Y-cable with a power bank. 3.5-inch disks always need their own supply.")
}

@Composable
private fun LogButton() {
    val lines by ConnectionLog.lines.collectAsState()
    var open by remember { mutableStateOf(false) }
    val context = LocalContext.current
    if (lines.isNotEmpty()) TextButton({ open = true }) { Text("Connection log") }
    if (open) AlertDialog(
        onDismissRequest = { open = false },
        title = { Text("Connection log") },
        text = { Text(lines.joinToString("\n"), Modifier.verticalScroll(rememberScrollState(Int.MAX_VALUE)), style = MaterialTheme.typography.bodySmall) },
        confirmButton = { TextButton({ open = false }) { Text("Close") } },
        dismissButton = { TextButton({
            context.getSystemService(ClipboardManager::class.java).setPrimaryClip(ClipData.newPlainText("Connection log", lines.joinToString("\n")))
        }) { Text("Copy") } })
}

// ---- settings ----
@Composable
private fun SettingsTab(vm: MainViewModel) {
    val context = LocalContext.current
    Panel {
        Text("Appearance", style = MaterialTheme.typography.titleMedium)
        FlowRow(Modifier.padding(top = 8.dp), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            for (l in Look.entries) FilterChip(vm.look == l, { vm.choose(l) }, { Text(l.title) })
        }
        Switchable("Show hidden files", null, vm.showHidden) { vm.toggleHidden() }
    }
    Panel {
        Text("Security", style = MaterialTheme.typography.titleMedium)
        val can = remember { context.getSystemService(KeyguardManager::class.java).isDeviceSecure }
        Switchable("App lock", if (can) "Ask for your fingerprint or screen lock when the app opens." else "Set a screen lock on the phone first.", vm.lock && can, can, vm::chooseLock)
        Muted("Passwords and recovery keys are never stored, and the app has no internet access.")
    }
    Panel {
        Text("Drives", style = MaterialTheme.typography.titleMedium)
        Switchable("Low-power mode", "For hard disks that drop out on the phone's port.", vm.gentle, change = vm::goEasy)
        LogButton()
    }
    val version = remember { context.packageManager.getPackageInfo(context.packageName, 0).versionName }
    Muted("Diskey $version", Modifier.padding(horizontal = 4.dp))
}

@Composable
private fun Switchable(title: String, detail: String?, on: Boolean, enabled: Boolean = true, change: (Boolean) -> Unit) =
    Row(Modifier.fillMaxWidth().toggleable(on, enabled, Role.Switch, onValueChange = change).padding(vertical = 10.dp), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        Column(Modifier.weight(1f)) {
            Text(title, style = MaterialTheme.typography.bodyLarge)
            if (detail != null) Muted(detail)
        }
        Switch(on, null, enabled = enabled)
    }

/** What waits to be pasted. */
@Composable
internal fun ClipboardBar(vm: MainViewModel, clip: Clipboard, hint: String? = null, atBottom: Boolean = true, action: @Composable () -> Unit) = Surface(color = MaterialTheme.colorScheme.surfaceContainerHigh) {
    Row((if (atBottom) Modifier.navigationBarsPadding() else Modifier).fillMaxWidth().padding(horizontal = 16.dp, vertical = 4.dp), verticalAlignment = Alignment.CenterVertically) {
        Column(Modifier.weight(1f)) {
            Text("${clip.items.size} to ${if (clip.cut) "move" else "copy"}")
            if (hint != null) Text(hint, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
        }
        TextButton({ vm.clipboard = null }) { Text("Cancel") }
        action()
    }
}

// ---- storage details ----
@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun DetailsScreen(vm: MainViewModel, d: Details) {
    BackHandler(onBack = vm::closeDetails)
    val v = d.volume
    val scheme = MaterialTheme.colorScheme
    val colors = kindColors()
    val total = v.total.coerceAtLeast(1)
    fun percent(n: Long) = if (n == 0L) "0%" else (n * 100.0 / total).let { if (it < 1) "<1%" else "${it.roundToInt()}%" }
    Scaffold(topBar = {
        TopAppBar(title = { Text(v.label, maxLines = 1, overflow = TextOverflow.Ellipsis) },
            navigationIcon = { IconButton(vm::closeDetails) { Icon(painterResource(R.drawable.ic_back), "Back") } })
    }) { pad ->
        Column(Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(pad).padding(horizontal = 16.dp, vertical = 12.dp), horizontalAlignment = Alignment.CenterHorizontally, verticalArrangement = Arrangement.spacedBy(10.dp)) {
            SliceRing(d.bytes.mapIndexed { i, n -> Slice(n.toFloat() / total, colors[i]) } + Slice(d.rest.toFloat() / total, scheme.outline), 212.dp, 20.dp) {
                Column(horizontalAlignment = Alignment.CenterHorizontally) {
                    Text(sizeText(v.free), style = MaterialTheme.typography.headlineMedium, fontWeight = FontWeight.SemiBold)
                    Muted("free")
                }
            }
            Muted(listOfNotNull("${sizeText(v.total - v.free)} of ${sizeText(v.total)} used", percent(v.total - v.free), v.type.ifEmpty { null }).joinToString(" · "), Modifier.padding(vertical = 6.dp))
            if (d.counting) Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                CircularProgressIndicator(Modifier.size(18.dp), strokeWidth = 2.dp)
                Muted("Counting files…")
            }
            for (k in Kind.entries) Part(colors[k.ordinal], kindIcon(k), k.title, d.files[k.ordinal].let { if (it == 1) "1 file" else "%,d files".format(it) }, d.bytes[k.ordinal], total, percent(d.bytes[k.ordinal]))
            Part(scheme.outline, R.drawable.ic_settings, if (d.counting) "Not counted yet" else if (v.key == Phone.KEY) "Apps and system" else "System", null, d.rest, total, percent(d.rest))
        }
    }
}

@Composable
private fun Part(color: Color, @DrawableRes icon: Int, title: String, detail: String?, bytes: Long, total: Long, percent: String) =
    Row(Modifier.fillMaxWidth().clip(RoundedCornerShape(20.dp)).background(tinted(color)).padding(12.dp), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        Meter(bytes.toFloat() / total, color)
        Badge(icon, color)
        Column(Modifier.weight(1f)) {
            Text(title, style = MaterialTheme.typography.bodyLarge)
            if (detail != null) Muted(detail)
        }
        Column(horizontalAlignment = Alignment.End) {
            Text(sizeText(bytes), style = MaterialTheme.typography.bodyLarge)
            Muted(percent)
        }
    }

// ---- one kind of file, or a search ----
@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun FoundScreen(vm: MainViewModel, f: Found, snackbar: SnackbarHostState) {
    BackHandler(onBack = vm::closeFound)
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val focus = remember { FocusRequester() }
    var text by rememberSaveable { mutableStateOf(f.query) }
    if (f.kind == null) LaunchedEffect(Unit) { if (text.isEmpty()) runCatching { focus.requestFocus() } }
    Scaffold(snackbarHost = { SnackbarHost(snackbar) }, topBar = {
        TopAppBar(
            title = {
                if (f.kind != null) Text(f.kind.title)
                else BasicTextField(text, { text = it; vm.search(f.volume, it) }, Modifier.fillMaxWidth().focusRequester(focus), singleLine = true,
                    textStyle = MaterialTheme.typography.titleMedium.copy(color = MaterialTheme.colorScheme.onSurface), cursorBrush = SolidColor(MaterialTheme.colorScheme.primary),
                    decorationBox = { field -> Box { if (text.isEmpty()) Muted("Search in ${f.volume.label}"); field() } })
            },
            navigationIcon = { IconButton(vm::closeFound) { Icon(painterResource(R.drawable.ic_back), "Back") } })
    }) { pad ->
        LazyColumn(Modifier.padding(pad).fillMaxSize(), contentPadding = PaddingValues(bottom = 24.dp)) {
            item { Box(Modifier.fillMaxWidth().height(4.dp)) { if (f.searching) LinearProgressIndicator(Modifier.fillMaxWidth()) } }
            if (f.rows.isEmpty() && !f.searching && (f.kind != null || f.query.isNotBlank())) item { Muted("Nothing found", Modifier.padding(20.dp)) }
            items(f.rows, key = { it.e.path }) { r ->
                FileLine(r, r.size, false, {
                    when {
                        r.e.isUnsupported -> vm.message = FsException(FsException.EOPNOTSUPP).message
                        r.e.isDirectory -> vm.openFolder(f.volume, r.e)
                        else -> scope.launch { if (!vm.tryEdit(f.volume, r.e)) openWith(context, vm, f.volume, r.e) }
                    }
                }, { vm.showInFolder(r.e) })
            }
        }
    }
}
