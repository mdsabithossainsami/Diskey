package com.nvmefs.app

import android.app.Application
import android.content.Context
import android.net.Uri
import android.os.SystemClock
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import android.text.format.DateFormat
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.core.content.edit
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.util.Date
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong

enum class Sort(val title: String) { Name("Name"), Size("Size"), Date("Date"), Type("Type") }

/** An entry with its texts ready, so that scrolling only has to draw. */
data class Row(val e: Entry, val detail: String, val size: String)

data class Unlock(val partition: PartitionInfo, val protectors: List<Protector>, val busy: Boolean = false, val error: String? = null)
data class Browser(val volume: Volume, val path: String, val rows: List<Row> = emptyList(), val error: String? = null)
/** Files gathered from a whole volume: all of one [kind], or those whose name contains [query]. Newest first. */
data class Found(val volume: Volume, val kind: Kind?, val query: String, val rows: List<Row> = emptyList(), val searching: Boolean = false)
enum class Tab(val title: String) { Home("Home"), Files("Files"), Drives("Drives"), Settings("Settings") }
enum class Look(val title: String) { System("Same as phone"), Dark("Dark"), Light("Light") }
data class Clipboard(val volumeKey: String, val items: List<Entry>, val cut: Boolean)
data class Progress(val title: String, val item: String, val done: Long, val total: Long, val perSecond: Long)
data class Editor(val volume: Volume, val entry: Entry, val original: String, val crlf: Boolean, val saving: Boolean = false)

class MainViewModel(app: Application) : AndroidViewModel(app) {
    private val prefs = app.getSharedPreferences("view", Context.MODE_PRIVATE)
    var unlock by mutableStateOf<Unlock?>(null); private set
    var opening by mutableStateOf<PartitionInfo?>(null); private set
    var browser by mutableStateOf<Browser?>(null); private set
    var found by mutableStateOf<Found?>(null); private set
    var tab by mutableStateOf(Tab.Home)
    var look by mutableStateOf(Look.entries.getOrElse(prefs.getInt("look", 0)) { Look.System }); private set
    var gentle by mutableStateOf(false); private set
    var loading by mutableStateOf(false); private set
    var selection by mutableStateOf<Set<String>>(emptySet())
    var clipboard by mutableStateOf<Clipboard?>(null)
    var progress by mutableStateOf<Progress?>(null); private set
    var details by mutableStateOf<Details?>(null); private set
    /** Title and path of the usual folders this phone has. */
    var shortcuts by mutableStateOf<List<Pair<String, String>>>(emptyList()); private set
    var editor by mutableStateOf<Editor?>(null); private set
    var message by mutableStateOf<String?>(null)
    var showHidden by mutableStateOf(prefs.getBoolean("hidden", false)); private set
    var sort by mutableStateOf(Sort.entries.getOrElse(prefs.getInt("sort", 0)) { Sort.Name }); private set
    /** Sizes of the folders on screen, filled in one by one. */
    val folderSizes = mutableStateMapOf<String, Long>()
    /** Everything in the current folder, once all its subfolders have been added up. */
    var folderTotal by mutableStateOf<Long?>(null); private set

    private var job: Job? = null
    private var navigation: Job? = null
    private var measuring: Job? = null
    private var counting: Job? = null
    private var finding: Job? = null
    private var driveCount = 0
    private val counted = HashMap<String, Details>()
    @Volatile private var cancelled = false
    @Volatile private var item = ""
    @Volatile private var total = 0L
    private val done = AtomicLong()

    // Keyed "volumeKey:/path"
    private val listings = object : LinkedHashMap<String, List<Entry>>(16, .75f, true) {
        override fun removeEldestEntry(eldest: Map.Entry<String, List<Entry>>?) = size > 40
    }
    private val scroll = HashMap<String, LazyListState>()
    private val measured = ConcurrentHashMap<String, Long>()
    @Volatile private var generation = 0

    init {
        DriveManager.init(app)
        Phone.init(app)
        gentle = DriveManager.gentle
        viewModelScope.launch {
            DriveManager.state.combine(Phone.state) { s, _ -> s }.collect { s ->
                // Unplugged or ejected: leave every screen that depended on the drive.
                browser?.let { b ->
                    val v = live(b.volume.key)?.takeIf { it.handle == b.volume.handle }
                    if (v == null) { closeBrowser(); editor = null } else browser = b.copy(volume = v)
                }
                if (s.drives.size > driveCount && tab == Tab.Home) tab = Tab.Drives  // plugged in just now
                driveCount = s.drives.size
                found?.let { f -> if (live(f.volume.key) == null) closeFound() }
                clipboard?.let { c -> if (live(c.volumeKey) == null) clipboard = null }
                details?.let { d -> if (live(d.volume.key) == null) closeDetails() }
                unlock?.let { u -> if (s.drives.none { u.partition in it.partitions }) {
                    unlock = null
                    viewModelScope.launch { io { DriveManager.revive(u.partition) }?.let { open(it) } }  // ask again if it was only a dropout
                } }
                val live = s.volumes.map { it.key }.toSet() + Phone.KEY
                listings.keys.removeAll { it.substringBefore(':') !in live }
                scroll.keys.removeAll { it.substringBefore(':') !in live }
                measured.keys.removeAll { it.substringBefore(':') !in live }
            }
        }
        checkPhone()
        viewModelScope.launch {
            DriveManager.changes.collect { (key, dir) ->
                forget(key, dir)
                browser?.let { if (it.volume.key == key) reload() }
            }
        }
    }

    /** The volume as it is now, or null if it is gone. */
    private fun live(key: String) = if (key == Phone.KEY) Phone.volume else DriveManager.volume(key)
    private fun store(v: Volume): Store = if (v.key == Phone.KEY) PhoneFiles() else DriveFiles(v.handle)
    /** After a change: everything on disk, free space read again, other apps told. */
    private fun settle(v: Volume, s: Store) {
        if (s is PhoneFiles) { Phone.announce(s.touched); Phone.refresh() }
        else { s.sync(); DriveManager.refreshFreeSpace(v.handle) }
    }

    private suspend fun <T> io(block: suspend () -> T): T = withContext(Dispatchers.IO) { block() }
    private fun text(e: Exception) = e.message ?: "Something went wrong"
    private fun key(v: Volume, path: String) = "${v.key}:$path"

    // ---- opening a partition ----
    fun openPhone(path: String = "/") { Phone.volume?.let { navigate(it, path) } }

    /** Other apps may have changed the phone's files, and the user its permissions, while this one was away. */
    fun checkPhone() {
        viewModelScope.launch {
            io { Phone.refresh() }
            forget(Phone.KEY, "/")
            shortcuts = if (Phone.volume == null) emptyList() else io { SHORTCUTS.filter { PhoneFiles().runCatching { stat(it.second).isDirectory }.getOrDefault(false) } }
            if (browser?.volume?.key == Phone.KEY && job?.isActive != true) reload()
        }
    }

    /** [info] shows what fills the volume instead of its files. */
    fun open(p: PartitionInfo, info: Boolean = false) {
        if (opening != null) return
        DriveManager.state.value.volume(p)?.let { return if (info) showDetails(it) else show(it) }
        opening = p
        viewModelScope.launch {
            try {
                try { openNow(p, info) } catch (e: FsException) {
                    if (!lost(e)) throw e
                    // Weakly powered disks drop out now and then: carry on where the user was
                    ConnectionLog.addTrace()
                    val back = io { DriveManager.revive(p) } ?: throw e
                    opening = back
                    openNow(back, info)
                }
            } catch (e: Exception) {
                message = if ((e as? FsException)?.errno == FsException.EOPNOTSUPP) "This ${p.kind.title} volume uses features the app can't read" else text(e)
            } finally { opening = null }
        }
    }

    private fun lost(e: FsException) = e.errno == FsException.ENODEV || e.errno == FsException.EBADF

    private suspend fun openNow(p: PartitionInfo, info: Boolean) {
        if (p.kind == VolumeKind.BitLocker) {
            val protectors = io { DriveManager.protectors(p) }
            // Suspended protection stores the key on the drive itself
            if (protectors.any { it.type == Protector.CLEAR }) show(io { DriveManager.mount(p, Native.KEY_CLEAR, ByteArray(0), false) })
            else unlock = Unlock(p, protectors)
        } else io { DriveManager.mount(p, Native.KEY_NONE, ByteArray(0), false) }.let { if (info) showDetails(it) else show(it) }
    }

    fun submitUnlock(secret: String, recovery: Boolean, readOnly: Boolean) {
        val u = unlock ?: return
        unlock = u.copy(busy = true, error = null)
        viewModelScope.launch {
            val bytes = secret.toByteArray()
            try {
                val v = io { DriveManager.mount(u.partition, if (recovery) Native.KEY_RECOVERY else Native.KEY_PASSWORD, bytes, readOnly) }
                unlock = null
                show(v)
            } catch (e: Exception) {
                val errno = (e as? FsException)?.errno
                unlock = u.copy(busy = false, error = when {
                    recovery && errno == FsException.EINVAL -> "Check the digits: the recovery key has a typo"
                    errno == FsException.EOPNOTSUPP -> "Unlocked, but the app can't read the format inside"
                    else -> text(e)
                })
            } finally { bytes.fill(0) }
        }
    }

    fun cancelUnlock() { if (unlock?.busy != true) unlock = null }

    private fun show(v: Volume) {
        if (v.readOnly) message = "Opened read-only" + when (v.note) {
            Volume.HIBERNATED -> ": Windows is hibernated on this drive. Shut Windows down fully (Shift + Shut down) to allow editing."
            Volume.NEEDS_CHECK -> ": the drive was unplugged in the middle of a change. Repair it with fsck on a Linux PC to allow editing."
            Volume.FEATURE -> ": this volume uses Linux features the app can read but not change."
            else -> ""
        }
        navigate(v, "/")
    }

    fun eject(id: String) = launchJob("Ejecting") { DriveManager.eject(id) }

    // ---- browsing ----
    fun listState(b: Browser) = scroll.getOrPut(key(b.volume, b.path)) { LazyListState() }

    /** Shows a folder at once if it was open before, otherwise as soon as it has been read. */
    private fun navigate(v: Volume, path: String) {
        selection = emptySet()
        navigation?.cancel()
        measuring?.cancel()
        navigation = viewModelScope.launch {
            val known = listings[key(v, path)]
            if (known != null) present(v, path, known)
            val spinner = launch { delay(150); loading = known == null }
            try {
                val entries = io { store(v).list(path) }
                listings[key(v, path)] = entries
                if (entries != known) present(v, path, entries)
                measure(v, path, entries)
            } catch (e: FsException) {
                live(v.key)?.let { browser = Browser(it, path, error = text(e)) }
            } finally {
                spinner.cancel()
                loading = false
            }
        }
    }
    private fun current(v: Volume) = live(v.key) ?: v

    private suspend fun present(v: Volume, path: String, entries: List<Entry>) {
        val rows = withContext(Dispatchers.Default) { arrange(v, entries) }
        if (live(v.key)?.handle == v.handle) browser = Browser(current(v), path, rows)
    }

    private fun arrange(v: Volume, entries: List<Entry>): List<Row> {
        val app = getApplication<Application>()
        val date = DateFormat.getMediumDateFormat(app)
        val byName = compareBy(String.CASE_INSENSITIVE_ORDER) { e: Entry -> e.name }
        val order = when (sort) {
            Sort.Name -> compareByDescending<Entry> { it.isDirectory }.then(byName)
            Sort.Size -> compareByDescending<Entry> { if (it.isDirectory) measured[key(v, it.path)] ?: -1 else it.size }.then(byName)
            Sort.Date -> compareByDescending<Entry> { it.isDirectory }.thenByDescending { it.modified }.then(byName)
            Sort.Type -> compareByDescending<Entry> { it.isDirectory }.thenBy { it.extension }.then(byName)
        }
        return entries.filter { showHidden || !it.isHidden }.sortedWith(order).map {
            Row(it, if (it.isLink) "Link" else if (it.modified > 0) date.format(Date(it.modified)) else "",
                if (it.isDirectory || it.isLink) "" else sizeText(it.size))
        }
    }

    /** Applies a new sort order or filter to what is already on screen. */
    private fun rearrange() {
        val b = browser ?: return
        val entries = listings[key(b.volume, b.path)] ?: return
        viewModelScope.launch {
            val rows = withContext(Dispatchers.Default) { arrange(b.volume, entries) }
            browser?.let { if (it.path == b.path && it.volume.handle == b.volume.handle) browser = it.copy(rows = rows) }
        }
    }
    fun sortBy(s: Sort) {
        sort = s
        prefs.edit { putInt("sort", s.ordinal) }
        browser?.let { scroll.remove(key(it.volume, it.path)) }
        rearrange()
    }
    fun toggleHidden() { showHidden = !showHidden; prefs.edit { putBoolean("hidden", showHidden) }; rearrange() }

    fun enter(e: Entry) { browser?.let { navigate(it.volume, e.path) } }
    fun goTo(path: String) { browser?.let { navigate(it.volume, path) } }
    fun reload() { browser?.let { b -> val keep = selection; navigate(b.volume, b.path); selection = keep } }
    fun refresh() { browser?.let { forget(it.volume.key, it.path) }; reload() }
    fun up() {
        val b = browser ?: return
        when {
            selection.isNotEmpty() -> selection = emptySet()
            b.path == "/" -> closeBrowser()
            else -> goTo(Store.parent(b.path))
        }
    }
    fun closeBrowser() {
        navigation?.cancel()
        measuring?.cancel()
        browser = null
        selection = emptySet()
    }

    // ---- folder sizes ----
    private fun measure(v: Volume, path: String, entries: List<Entry>) {
        val folders = entries.filter { it.isDirectory && !it.isLink }
        folderSizes.keys.retainAll(folders.map { it.path }.toSet())
        for (f in folders) measured[key(v, f.path)]?.let { folderSizes[f.path] = it } ?: folderSizes.remove(f.path)
        folderTotal = null
        measuring?.cancel()
        measuring = viewModelScope.launch {
            try {
                val order = (browser?.rows ?: emptyList()).map { it.e.path }.withIndex().associate { it.value to it.index }
                for (f in folders.sortedBy { order[it.path] ?: Int.MAX_VALUE }) folderSizes[f.path] = io { measure(v, f.path) }
                val sum = entries.sumOf { if (it.isLink) 0 else if (it.isDirectory) folderSizes[it.path] ?: 0 else it.size }
                measured[key(v, path)] = sum
                folderTotal = sum
                if (sort == Sort.Size && folders.isNotEmpty()) rearrange()
            } catch (_: FsException) {}  // unplugged
        }
    }

    private suspend fun measure(v: Volume, path: String): Long {
        measured[key(v, path)]?.let { return it }
        while (job?.isActive == true) delay(300)  // copies get the drive to themselves
        currentCoroutineContext().ensureActive()  // stops here when the user has moved on
        val started = generation
        val (bytes, dirs) = try { store(v).usage(path) } catch (e: FsException) {
            if (e.errno == FsException.ENODEV || e.errno == FsException.EBADF) throw e
            0L to emptyList()  // one unreadable folder shouldn't hide the rest
        }
        var sum = bytes
        for (d in dirs) sum += measure(v, d)
        if (started == generation && measured.size < 100_000) measured[key(v, path)] = sum
        return sum
    }

    /** [path] changed: its size, and that of every folder above and below it, has to be added up again. */
    private fun forget(volumeKey: String, path: String) {
        generation++
        val changed = "$volumeKey:$path"
        val inside = changed.trimEnd('/') + "/"
        fun stale(k: String) = k == changed || k.startsWith(inside) || k.endsWith(":/") && k.substringBefore(':') == volumeKey || changed.startsWith("$k/")
        measured.keys.removeAll(::stale)
        listings.keys.removeAll(::stale)
        counted.remove(volumeKey)
    }

    // ---- what fills a volume ----
    fun showDetails(v: Volume) {
        counting?.cancel()
        val known = counted[v.key]
        details = known?.copy(volume = current(v)) ?: Details(current(v))
        if (known == null) counting = viewModelScope.launch {
            io { Phone.refresh() }
            val started = generation
            val bytes = LongArray(Kind.entries.size)
            val files = IntArray(Kind.entries.size)
            fun result(counting: Boolean) = Details(current(v), bytes.toList(), files.toList(), counting)
            try {
                io {
                    val s = store(v)
                    val todo = ArrayDeque(listOf("/"))
                    var shown = SystemClock.elapsedRealtime()
                    while (todo.isNotEmpty()) {
                        while (job?.isActive == true) delay(300)
                        currentCoroutineContext().ensureActive()
                        val entries = try { s.list(todo.removeLast()) } catch (e: FsException) {
                            if (e.errno == FsException.ENODEV || e.errno == FsException.EBADF) throw e
                            continue  // one unreadable folder shouldn't hide the rest
                        }
                        for (e in entries) if (!e.isLink) {
                            if (e.isDirectory) todo += e.path
                            else Kind.of(e).ordinal.let { bytes[it] += e.size; files[it]++ }
                        }
                        if (SystemClock.elapsedRealtime() - shown > 250) {
                            shown = SystemClock.elapsedRealtime()
                            val now = result(true)
                            withContext(Dispatchers.Main) { details = now }
                        }
                    }
                }
                details = result(false).also { if (started == generation) counted[v.key] = it }
            } catch (_: FsException) {}  // unplugged
        }
    }
    fun closeDetails() { counting?.cancel(); details = null }

    // ---- finding files ----
    fun showKind(k: Kind) { Phone.volume?.let { find(it, k, "") } }
    fun search(v: Volume, query: String = "") = find(v, null, query)
    fun search() { Phone.volume?.let { search(it) } }

    private fun find(v: Volume, kind: Kind?, query: String) {
        finding?.cancel()
        val q = query.trim()
        val same = found?.takeIf { it.volume.key == v.key && it.kind == kind }
        val next = Found(current(v), kind, query, if (kind == null && q.isEmpty()) emptyList() else same?.rows.orEmpty(), kind != null || q.isNotEmpty())
        found = next
        if (next.searching) finding = viewModelScope.launch {
            if (kind == null) delay(250)  // still typing
            val date = DateFormat.getMediumDateFormat(getApplication())
            val hits = ArrayList<Entry>()
            fun rows() = hits.sortedByDescending { it.modified }.map {
                val where = Store.parent(it.path).let { p -> if (p == "/") v.label else Store.name(p) }
                Row(it, if (it.modified > 0) "$where · ${date.format(Date(it.modified))}" else where, if (it.isDirectory) "" else sizeText(it.size))
            }
            try {
                val all = io {
                    val s = store(v)
                    val todo = ArrayDeque(listOf("/"))
                    var pause = 300L
                    var shown = SystemClock.elapsedRealtime()
                    while (todo.isNotEmpty()) {
                        while (job?.isActive == true) delay(300)
                        currentCoroutineContext().ensureActive()
                        val entries = try { s.list(todo.removeFirst()) } catch (e: FsException) {
                            if (e.errno == FsException.ENODEV || e.errno == FsException.EBADF) throw e
                            continue
                        }
                        for (e in entries) if (!e.isLink && (showHidden || !e.isHidden)) {
                            if (e.isDirectory) todo += e.path
                            if (if (kind != null) !e.isDirectory && Kind.of(e) == kind else e.name.contains(q, ignoreCase = true)) hits += e
                        }
                        val now = SystemClock.elapsedRealtime()
                        if (now - shown > pause) {
                            val some = rows()
                            withContext(Dispatchers.Main) { found = next.copy(rows = some) }
                            shown = SystemClock.elapsedRealtime()
                            pause = maxOf(300, (shown - now) * 10)  // long lists take a while to sort
                        }
                    }
                    rows()
                }
                found = next.copy(rows = all, searching = false)
            } catch (_: FsException) {}  // unplugged
        }
    }
    fun closeFound() { finding?.cancel(); found = null }
    fun openFolder(v: Volume, e: Entry) = navigate(current(v), e.path)
    fun showInFolder(e: Entry) { val v = found?.volume ?: return; closeFound(); navigate(v, Store.parent(e.path)) }

    // ---- settings ----
    fun choose(l: Look) { look = l; prefs.edit { putInt("look", l.ordinal) } }
    /** The screen lock is asked for when the app opens, and after a minute away from it. */
    var lock by mutableStateOf(prefs.getBoolean("lock", false)); private set
    var locked by mutableStateOf(lock); private set
    fun chooseLock(on: Boolean) { lock = on; prefs.edit { putBoolean("lock", on) } }
    fun hide() { if (lock) locked = true }
    fun reveal() { locked = false }
    fun goEasy(on: Boolean) { gentle = on; DriveManager.gentle = on }

    // ---- changes ----
    private fun launchJob(title: String, block: suspend () -> Unit) {
        if (job?.isActive == true) return
        cancelled = false
        item = ""
        total = 0
        done.set(0)
        job = viewModelScope.launch {
            val ticker = launch {
                delay(200)  // quick changes don't need a dialog
                var last = 0L
                var speed = 0.0
                while (true) {
                    val now = done.get()
                    speed = if (speed == 0.0) (now - last) * 5.0 else speed * .9 + (now - last) * 5.0 * .1
                    last = now
                    progress = Progress(title, item, now, total, speed.toLong())
                    delay(200)
                }
            }
            try { io { block() } }
            catch (_: CancelledException) { message = "Cancelled" }
            catch (e: Exception) { message = text(e) }
            finally {
                ticker.cancel()
                progress = null
                selection = emptySet()
            }
        }.also { it.invokeOnCompletion { viewModelScope.launch { reload() } } }
    }
    fun cancelJob() { cancelled = true }
    private fun step(name: String) { item = name }
    private fun add(n: Long) { done.addAndGet(n) }

    private fun inFolder(title: String, block: suspend (Store, Browser) -> Unit) {
        val b = browser ?: return
        launchJob(title) {
            val s = store(b.volume)
            try { block(s, b) } finally {
                withContext(Dispatchers.Main) { forget(b.volume.key, b.path) }
                try { settle(b.volume, s) } catch (e: FsException) { if (e.errno != FsException.EBADF) throw e }
            }
        }
    }

    fun createFolder(name: String) = inFolder("Creating folder") { f, b -> f.createFolder(Store.join(b.path, name.trim())) }
    fun createTextFile(name: String) = inFolder("Creating file") { f, b ->
        val n = name.trim().let { if ('.' in it) it else "$it.txt" }
        f.createEmpty(Store.join(b.path, n))
    }
    fun rename(e: Entry, name: String) = inFolder("Renaming") { f, b -> f.rename(e.path, Store.join(b.path, name.trim())) }
    fun delete(items: List<Entry>) = inFolder("Deleting") { f, _ -> for (e in items) { step(e.name); f.delete(e) { cancelled } } }

    fun paste() {
        val c = clipboard ?: return
        inFolder(if (c.cut) "Moving" else "Copying") { f, b ->
            if (c.volumeKey == b.volume.key && c.items.any { b.path == it.path || b.path.startsWith(it.path + "/") })
                throw IllegalArgumentException("A folder can't be placed inside itself")
            val source = live(c.volumeKey) ?: throw FsException(FsException.ENODEV)
            val from = store(source)
            val move = c.cut && source.key == b.volume.key
            if (!move) {
                total = c.items.sumOf(from::size)
                val free = current(b.volume).free
                if (total > free) throw FsException(FsException.ENOSPC, "Not enough space: ${sizeText(total)} needed, ${sizeText(free)} free")
            }
            try {
                for (e in c.items) {
                    step(e.name)
                    if (move) { if (Store.parent(e.path) != b.path) f.rename(e.path, f.freeName(b.path, e.name)) }
                    else {
                        copy(from, e, f, b.path)
                        if (c.cut) {  // the copy must be safely on the other drive before the original goes
                            f.sync()
                            from.delete(e) { cancelled }
                        }
                    }
                }
            } finally {
                withContext(Dispatchers.Main) {
                    clipboard = null
                    if (c.cut) for (dir in c.items.map { Store.parent(it.path) }.toSet()) forget(c.volumeKey, dir)
                }
                if (c.cut && !move) settle(source, from)
            }
        }
    }

    private fun copy(from: Store, e: Entry, to: Store, dir: String) {
        if (cancelled) throw CancelledException()
        if (e.isLink || e.isUnsupported) throw FsException(FsException.EOPNOTSUPP)
        // Phones and Linux allow names that Windows formats don't, such as "10:30.jpg"
        val target = try { copyAs(e.name, from, e, to, dir) } catch (x: FsException) {
            val safe = Store.safeName(e.name)
            if (x.errno != FsException.EINVAL || safe == e.name) throw x
            copyAs(safe, from, e, to, dir)
        }
        if (e.isDirectory) for (c in from.list(e.path)) copy(from, c, to, target)
        to.setModified(target, e.modified)
    }

    private fun copyAs(name: String, from: Store, e: Entry, to: Store, dir: String): String {
        if (e.isDirectory) return to.freeName(dir, name).also(to::createFolder)
        step(name)
        return from.open(e).use { to.writeNew(dir, name, e.size, it, ::add) { cancelled } }
    }

    fun importFiles(uris: List<Uri>) = inFolder("Copying to drive") { f, b ->
        val cr = getApplication<Application>().contentResolver
        val files = uris.map { uri ->
            cr.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE), null, null, null)?.use { c ->
                if (c.moveToFirst()) Triple(uri, c.getString(0), if (c.isNull(1)) -1L else c.getLong(1)) else null
            } ?: Triple(uri, uri.lastPathSegment ?: "file", -1L)
        }
        total = files.sumOf { it.third.coerceAtLeast(0) }
        for ((uri, name, size) in files) {
            step(name)
            (cr.openInputStream(uri) ?: throw FsException(FsException.ENOENT)).use {
                f.writeNew(b.path, Store.safeName(name), size, it, ::add) { cancelled }
            }
        }
    }

    fun exportTo(tree: Uri, items: List<Entry>) = inFolder("Copying to phone") { f, _ ->
        f as DriveFiles
        total = items.sumOf(f::size)
        val root = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree))
        for (e in items) export(f, e, root)
    }

    private fun export(f: DriveFiles, e: Entry, dir: Uri) {
        if (cancelled) throw CancelledException()
        if (e.isLink || e.isUnsupported) throw FsException(FsException.EOPNOTSUPP)
        step(e.name)
        val cr = getApplication<Application>().contentResolver
        val target = DocumentsContract.createDocument(cr, dir, e.mimeType, e.name) ?: throw FsException(FsException.EIO)
        if (e.isDirectory) return f.list(e.path).forEach { export(f, it, target) }
        try {
            (cr.openOutputStream(target) ?: throw FsException(FsException.EIO)).use { f.readTo(e, it, ::add) { cancelled } }
        } catch (x: Exception) {
            runCatching { DocumentsContract.deleteDocument(cr, target) }
            throw x
        }
    }

    // ---- text editor ----
    /** True if the file was small UTF-8 text and is now open in the editor. */
    suspend fun tryEdit(volume: Volume, e: Entry): Boolean {
        if (e.size > MAX_TEXT || (e.extension !in TEXT && !e.mimeType.startsWith("text/"))) return false
        return try {
            val data = io { store(volume).open(e).use { it.readBytes() } }
            val text = Charsets.UTF_8.newDecoder().decode(java.nio.ByteBuffer.wrap(data)).toString()
            if ('\u0000' in text) return false
            val crlf = "\r\n" in text
            editor = Editor(volume, e, text.replace("\r\n", "\n"), crlf)
            true
        } catch (_: java.nio.charset.CharacterCodingException) { false }
        catch (x: Exception) { message = text(x); true }
    }

    fun saveEditor(text: String) {
        val ed = editor ?: return
        editor = ed.copy(saving = true)
        viewModelScope.launch {
            try {
                val data = (if (ed.crlf) text.replace("\n", "\r\n") else text).toByteArray()
                val fresh = io { store(ed.volume).run { replace(ed.entry.path, data); settle(ed.volume, this); stat(ed.entry.path) } }
                editor = ed.copy(entry = fresh, original = text)
                message = "Saved"
                forget(ed.volume.key, Store.parent(ed.entry.path))
                reload()
            } catch (e: Exception) {
                editor = ed.copy(saving = false)
                message = text(e)
            }
        }
    }
    fun closeEditor() { editor = null }

    private companion object {
        val SHORTCUTS = listOf("Downloads" to "/Download", "Camera" to "/DCIM", "Pictures" to "/Pictures", "Documents" to "/Documents",
            "Movies" to "/Movies", "Music" to "/Music", "WhatsApp" to "/Android/media/com.whatsapp/WhatsApp/Media")
        const val MAX_TEXT = 1L shl 20
        val TEXT = setOf("txt", "md", "csv", "json", "xml", "html", "css", "js", "ts", "kt", "java", "py", "c", "h", "cpp",
            "cs", "ini", "cfg", "conf", "log", "bat", "cmd", "ps1", "sh", "yml", "yaml", "toml", "srt", "sql", "php")
    }
}
