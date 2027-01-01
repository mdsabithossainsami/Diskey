package com.nvmefs.app

import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.animation.AnimatedContent
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.core.content.FileProvider
import java.io.File
import kotlinx.coroutines.launch

// ---- files ----
private sealed interface Ask {
    data object NewFolder : Ask
    data object NewFile : Ask
    data class Rename(val e: Entry) : Ask
    data class Delete(val items: List<Entry>) : Ask
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun BrowserScreen(vm: MainViewModel, b: Browser, snackbar: SnackbarHostState) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val writable = !b.volume.readOnly
    val phone = b.volume.key == Phone.KEY
    var ask by remember { mutableStateOf<Ask?>(null) }
    var menu by remember { mutableStateOf(false) }
    var addMenu by remember { mutableStateOf(false) }
    var sortMenu by remember { mutableStateOf(false) }
    val selected = remember(b.rows, vm.selection) { if (vm.selection.isEmpty()) emptyList() else b.rows.map { it.e }.filter { it.path in vm.selection } }
    var exporting by remember { mutableStateOf<List<Entry>>(emptyList()) }
    val import = rememberLauncherForActivityResult(ActivityResultContracts.OpenMultipleDocuments()) { if (it.isNotEmpty()) vm.importFiles(it) }
    val export = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocumentTree()) { if (it != null) vm.exportTo(it, exporting) }
    BackHandler(onBack = vm::up)

    fun toggle(e: Entry) { vm.selection = if (e.path in vm.selection) vm.selection - e.path else vm.selection + e.path }
    fun tap(e: Entry) = when {
        vm.selection.isNotEmpty() -> toggle(e)
        e.isLink || e.isUnsupported -> vm.message = FsException(FsException.EOPNOTSUPP).message
        e.isDirectory -> vm.enter(e)
        else -> { scope.launch { if (!vm.tryEdit(b.volume, e)) openWith(context, vm, b.volume, e) }; Unit }
    }

    Scaffold(
        snackbarHost = { SnackbarHost(snackbar) },
        topBar = {
            if (selected.isEmpty()) TopAppBar(
                title = { Text(if (b.path == "/") b.volume.label else Store.name(b.path), maxLines = 1, overflow = TextOverflow.Ellipsis) },
                navigationIcon = { IconButton(vm::up) { Icon(painterResource(R.drawable.ic_back), "Back") } },
                actions = {
                    IconButton({ vm.closeBrowser(); vm.search(b.volume) }) { Icon(painterResource(R.drawable.ic_search), "Search") }
                    IconButton({ menu = true }) { Icon(painterResource(R.drawable.ic_more), "More") }
                    DropdownMenu(menu, { menu = false }) {
                        DropdownMenuItem({ Text(if (vm.showHidden) "Hide hidden files" else "Show hidden files") }, { vm.toggleHidden(); menu = false })
                        DropdownMenuItem({ Text("Refresh") }, { vm.refresh(); menu = false })
                        DropdownMenuItem({ Text("Storage details") }, { menu = false; vm.showDetails(b.volume) })
                        if (!phone) DropdownMenuItem({ Text("Eject drive") }, { menu = false; vm.eject(b.volume.drive) })
                    }
                })
            else TopAppBar(
                title = {
                    // Unknown until every selected folder has been added up
                    val sizes = selected.map { if (it.isLink) 0L else if (it.isDirectory) vm.folderSizes[it.path] else it.size }
                    Text("${selected.size} selected" + if (null in sizes) "" else " · ${sizeText(sizes.sumOf { it!! })}")
                },
                navigationIcon = { IconButton({ vm.selection = emptySet() }) { Icon(painterResource(R.drawable.ic_close), "Clear selection") } },
                colors = TopAppBarDefaults.topAppBarColors(containerColor = MaterialTheme.colorScheme.primaryContainer))
        },
        floatingActionButton = {
            if (writable && selected.isEmpty() && vm.clipboard == null) Box {
                FloatingActionButton({ addMenu = true }, shape = CircleShape, containerColor = Indigo, contentColor = Color.White) { Icon(painterResource(R.drawable.ic_add), "Add") }
                DropdownMenu(addMenu, { addMenu = false }) {
                    if (!phone) DropdownMenuItem({ Text("Copy files from phone") }, { addMenu = false; import.launch(arrayOf("*/*")) })
                    DropdownMenuItem({ Text("New folder") }, { addMenu = false; ask = Ask.NewFolder })
                    DropdownMenuItem({ Text("New text file") }, { addMenu = false; ask = Ask.NewFile })
                }
            }
        },
        bottomBar = {
            val clip = vm.clipboard
            if (selected.isNotEmpty()) Surface(Modifier.fillMaxWidth(), tonalElevation = 3.dp) {
                Row(Modifier.navigationBarsPadding().horizontalScroll(rememberScrollState()).padding(horizontal = 8.dp)) {
                    fun take(cut: Boolean) { vm.clipboard = Clipboard(b.volume.key, selected, cut); vm.selection = emptySet() }
                    if (!phone) TextButton({ exporting = selected; export.launch(null) }) { Text("To phone") }
                    TextButton({ take(false) }) { Text("Copy") }
                    if (writable) {
                        TextButton({ take(true) }) { Text("Move") }
                        if (selected.size == 1) TextButton({ ask = Ask.Rename(selected[0]) }) { Text("Rename") }
                        TextButton({ ask = Ask.Delete(selected) }) { Text("Delete", color = MaterialTheme.colorScheme.error) }
                    }
                    if (selected.size == 1 && !selected[0].isDirectory) TextButton({ openWith(context, vm, b.volume, selected[0]) }) { Text("Open with") }
                }
            } else if (clip != null) ClipboardBar(vm, clip) {
                Button(vm::paste, enabled = writable) { Text(if (clip.cut) "Move here" else "Copy here") }
            }
        },
    ) { pad ->
        Column(Modifier.padding(pad).fillMaxSize()) {
            Row(Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()).padding(horizontal = 8.dp), verticalAlignment = Alignment.CenterVertically) {
                IconButton(vm::closeBrowser) { Icon(painterResource(R.drawable.ic_home), "All storage") }
                Text("›")
                TextButton({ vm.goTo("/") }) { Text(b.volume.label) }
                var acc = ""
                for (part in b.path.split('/').filter { it.isNotEmpty() }) {
                    acc += "/$part"
                    val target = acc
                    Text("›")
                    TextButton({ vm.goTo(target) }) { Text(part) }
                }
            }
            Row(Modifier.fillMaxWidth().padding(start = 20.dp, end = 8.dp), verticalAlignment = Alignment.CenterVertically) {
                val count = if (b.rows.size == 1) "1 item" else "${b.rows.size} items"
                Text(count + (vm.folderTotal?.let { " · ${sizeText(it)}" } ?: ""), Modifier.weight(1f), style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant)
                Box {
                    TextButton({ sortMenu = true }) {
                        Icon(painterResource(R.drawable.ic_sort), "Sort by", Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text(vm.sort.title)
                    }
                    DropdownMenu(sortMenu, { sortMenu = false }) {
                        for (o in Sort.entries) DropdownMenuItem({ Text(o.title) }, { sortMenu = false; vm.sortBy(o) },
                            trailingIcon = { if (o == vm.sort) RadioButton(true, null) })
                    }
                }
            }
            Box(Modifier.fillMaxWidth().height(4.dp), Alignment.Center) { if (vm.loading) LinearProgressIndicator(Modifier.fillMaxWidth()) else HorizontalDivider() }
            AnimatedContent(b, contentKey = { it.path }, transitionSpec = { slide(targetState.path.length > initialState.path.length) }, label = "folder") { f ->
                FileList(vm, f, ::tap, ::toggle)
            }
        }
    }

    when (val a = ask) {
        null -> {}
        is Ask.Delete -> AlertDialog(
            onDismissRequest = { ask = null },
            title = { Text(if (a.items.size == 1) "Delete “${a.items[0].name}”?" else "Delete ${a.items.size} items?") },
            text = { Text("This is permanent. Items don't go to the Recycle Bin.") },
            confirmButton = { TextButton({ ask = null; vm.delete(a.items) }) { Text("Delete", color = MaterialTheme.colorScheme.error) } },
            dismissButton = { TextButton({ ask = null }) { Text("Cancel") } })
        else -> {
            var name by remember(a) { mutableStateOf((a as? Ask.Rename)?.e?.name ?: "") }
            AlertDialog(
                onDismissRequest = { ask = null },
                title = { Text(when (a) { Ask.NewFolder -> "New folder"; Ask.NewFile -> "New text file"; else -> "Rename" }) },
                text = { OutlinedTextField(name, { name = it }, label = { Text("Name") }, singleLine = true) },
                confirmButton = {
                    TextButton({
                        ask = null
                        when (a) { Ask.NewFolder -> vm.createFolder(name); Ask.NewFile -> vm.createTextFile(name); is Ask.Rename -> vm.rename(a.e, name) }
                    }, enabled = name.isNotBlank() && '/' !in name) { Text(if (a is Ask.Rename) "Rename" else "Create") }
                },
                dismissButton = { TextButton({ ask = null }) { Text("Cancel") } })
        }
    }
}

@Composable
private fun FileList(vm: MainViewModel, b: Browser, tap: (Entry) -> Unit, toggle: (Entry) -> Unit) {
    LazyColumn(Modifier.fillMaxSize(), vm.listState(b), contentPadding = PaddingValues(bottom = 88.dp)) {
        if (b.path == "/") item(contentType = "usage") { Usage(b.volume.total, b.volume.free, Modifier.padding(horizontal = 20.dp, vertical = 12.dp)) }
        if (b.error != null) item { Text(b.error, Modifier.padding(20.dp), color = MaterialTheme.colorScheme.error) }
        else if (b.rows.isEmpty()) item { Text("This folder is empty", Modifier.padding(20.dp), color = MaterialTheme.colorScheme.onSurfaceVariant) }
        items(b.rows, key = { it.e.path }, contentType = { "file" }) { r -> FileRow(vm, r, r.e.path in vm.selection, tap, toggle, Modifier.animateItem()) }
    }
}

@Composable
private fun FileRow(vm: MainViewModel, r: Row, selected: Boolean, tap: (Entry) -> Unit, toggle: (Entry) -> Unit, modifier: Modifier) {
    val e = r.e
    val folder = e.isDirectory && !e.isLink
    val bytes = if (folder) vm.folderSizes[e.path] else e.size
    val all = vm.folderTotal
    FileLine(r, if (folder) bytes?.let { sizeText(it) } ?: "…" else r.size, selected, { tap(e) }, { toggle(e) }, modifier,
        if (vm.sort == Sort.Size && all != null && all > 0 && bytes != null && !e.isLink) bytes.toFloat() / all else null)
}

/** A file or folder in a list. [share] draws how much of the folder it takes up. */
@OptIn(ExperimentalFoundationApi::class)
@Composable
internal fun FileLine(r: Row, size: String, selected: Boolean, onClick: () -> Unit, onLongClick: () -> Unit, modifier: Modifier = Modifier, share: Float? = null) {
    val e = r.e
    val colors = MaterialTheme.colorScheme
    Row(
        modifier.fillMaxWidth().background(if (selected) colors.primaryContainer else colors.background)
            .combinedClickable(onClick = onClick, onLongClick = onLongClick).padding(horizontal = 16.dp, vertical = 9.dp),
        verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(14.dp),
    ) {
        val kind = Kind.of(e)
        Badge(if (e.isDirectory) R.drawable.ic_folder else kindIcon(kind), if (e.isDirectory) colors.secondary else kindColors()[kind.ordinal],
            faded = e.isUnsupported || e.isLink || e.isHidden)
        Column(Modifier.weight(1f)) {
            Text(e.name, maxLines = 2, overflow = TextOverflow.Ellipsis, style = MaterialTheme.typography.bodyLarge)
            Text(r.detail, style = MaterialTheme.typography.bodySmall, color = colors.onSurfaceVariant)
            if (share != null) LinearProgressIndicator({ share.coerceIn(0f, 1f) }, Modifier.fillMaxWidth().padding(top = 6.dp).height(4.dp),
                trackColor = colors.outlineVariant, gapSize = 0.dp, drawStopIndicator = {})
        }
        Text(size, Modifier.widthIn(min = 64.dp), style = MaterialTheme.typography.bodyMedium, color = colors.onSurfaceVariant, textAlign = TextAlign.End)
    }
}

internal fun openWith(context: Context, vm: MainViewModel, v: Volume, e: Entry) {
    val uri = if (v.key == Phone.KEY) FileProvider.getUriForFile(context, "com.nvmefs.app.files", File(Phone.root, e.path)) else DriveDocumentsProvider.uri(v, e.path)
    val flags = Intent.FLAG_GRANT_READ_URI_PERMISSION or if (v.readOnly) 0 else Intent.FLAG_GRANT_WRITE_URI_PERMISSION
    try { context.startActivity(Intent.createChooser(Intent(Intent.ACTION_VIEW).setDataAndType(uri, e.mimeType).addFlags(flags), e.name)) }
    catch (_: ActivityNotFoundException) { vm.message = "No app can open this file" }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun EditorScreen(vm: MainViewModel, ed: Editor, snackbar: SnackbarHostState) {
    var text by rememberSaveable(ed.entry.path) { mutableStateOf(ed.original) }
    var confirm by remember { mutableStateOf(false) }
    val dirty = text != ed.original
    val leave = { if (dirty) confirm = true else vm.closeEditor() }
    BackHandler(onBack = leave)
    Scaffold(
        snackbarHost = { SnackbarHost(snackbar) },
        topBar = {
            TopAppBar(
                title = { Text(ed.entry.name + if (dirty) " •" else "", maxLines = 1, overflow = TextOverflow.Ellipsis) },
                navigationIcon = { IconButton(leave) { Icon(painterResource(R.drawable.ic_back), "Back") } },
                actions = { if (!ed.volume.readOnly) TextButton({ vm.saveEditor(text) }, enabled = dirty && !ed.saving) { Text("Save") } })
        },
    ) { pad ->
        TextField(text, { text = it }, Modifier.padding(pad).imePadding().fillMaxSize().background(MaterialTheme.colorScheme.background),
            readOnly = ed.volume.readOnly || ed.saving, textStyle = MaterialTheme.typography.bodyMedium.copy(fontFamily = FontFamily.Monospace))
    }
    if (confirm) AlertDialog(
        onDismissRequest = { confirm = false },
        title = { Text("Discard changes?") },
        text = { Text("Your edits to ${ed.entry.name} haven't been saved.") },
        confirmButton = { TextButton({ confirm = false; vm.closeEditor() }) { Text("Discard") } },
        dismissButton = { TextButton({ confirm = false }) { Text("Keep editing") } })
}
