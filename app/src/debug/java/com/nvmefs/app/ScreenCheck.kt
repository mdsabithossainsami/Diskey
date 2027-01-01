package com.nvmefs.app

import android.app.Activity
import android.app.Application
import android.app.Instrumentation
import android.app.Presentation
import android.graphics.Bitmap
import android.graphics.PixelFormat
import android.hardware.display.DisplayManager
import android.media.ImageReader
import android.os.Bundle
import android.os.SystemClock
import android.view.Choreographer
import androidx.activity.OnBackPressedDispatcher
import androidx.activity.OnBackPressedDispatcherOwner
import androidx.activity.compose.LocalActivityResultRegistryOwner
import androidx.activity.compose.LocalOnBackPressedDispatcherOwner
import androidx.activity.result.ActivityResultRegistry
import androidx.activity.result.ActivityResultRegistryOwner
import androidx.activity.result.contract.ActivityResultContract
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.ui.platform.ComposeView
import androidx.core.app.ActivityOptionsCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.LifecycleRegistry
import androidx.lifecycle.setViewTreeLifecycleOwner
import androidx.savedstate.SavedStateRegistryController
import androidx.savedstate.SavedStateRegistryOwner
import androidx.savedstate.setViewTreeSavedStateRegistryOwner
import java.io.File

/**
 * Drives the real screens (all but the dialogs, which need an activity) on an invisible display with a disk image, and saves pictures of them:
 * adb shell am instrument -w -e image disk.img com.nvmefs.app/.ScreenCheck
 */
class ScreenCheck : Instrumentation() {
    private lateinit var image: String
    private val log = StringBuilder("\n")
    private lateinit var vm: MainViewModel
    private lateinit var view: ComposeView
    private lateinit var owner: Owner
    private lateinit var dir: File

    override fun onCreate(args: Bundle) { image = args.getString("image")!!; start() }

    private class Owner : SavedStateRegistryOwner, LifecycleOwner, OnBackPressedDispatcherOwner, ActivityResultRegistryOwner {
        override val lifecycle = LifecycleRegistry(this)
        private val saved = SavedStateRegistryController.create(this)
        override val savedStateRegistry get() = saved.savedStateRegistry
        override val onBackPressedDispatcher = OnBackPressedDispatcher {}
        override val activityResultRegistry = object : ActivityResultRegistry() {
            override fun <I, O> onLaunch(requestCode: Int, contract: ActivityResultContract<I, O>, input: I, options: ActivityOptionsCompat?) {}
        }
        fun begin() { saved.performRestore(null); lifecycle.currentState = Lifecycle.State.RESUMED }
    }

    private fun say(s: String) { log.append(s).append('\n'); if (::dir.isInitialized) File(dir, "log.txt").appendText("$s\n") }
    private fun <T> ui(block: () -> T): T { var r: Result<T>? = null; runOnMainSync { r = runCatching(block) }; return r!!.getOrThrow() }
    private fun until(what: String, limit: Long = 30000, ok: () -> Boolean) {
        val t = SystemClock.elapsedRealtime()
        while (!ui(ok)) {
            if (SystemClock.elapsedRealtime() - t > limit) { say("FAIL waiting for $what"); return }
            SystemClock.sleep(20)
        }
        say("PASS $what (${SystemClock.elapsedRealtime() - t} ms)")
    }
    private lateinit var reader: ImageReader
    private fun shot(name: String) {
        SystemClock.sleep(700)
        val img = reader.acquireLatestImage() ?: return say("no new frame for $name")
        val p = img.planes[0]
        val bmp = Bitmap.createBitmap(p.rowStride / p.pixelStride, img.height, Bitmap.Config.ARGB_8888)
        bmp.copyPixelsFromBuffer(p.buffer)
        img.close()
        File(dir, "$name.png").outputStream().use { bmp.compress(Bitmap.CompressFormat.PNG, 90, it) }
    }
    /** Scrolls a list to its end while timing every frame. */
    private fun scroll(name: String) {
        val times = ArrayList<Long>()
        ui {
            val state = vm.listState(vm.browser!!)
            val c = Choreographer.getInstance()
            c.postFrameCallback(object : Choreographer.FrameCallback {
                var last = 0L
                override fun doFrame(t: Long) {
                    if (last != 0L) times += (t - last) / 1000
                    last = t
                    state.dispatchRawDelta(90f)
                    if (times.size < 240) c.postFrameCallback(this)
                }
            })
        }
        while (times.size < 240) SystemClock.sleep(50)
        times.sort()
        say("scroll $name: median ${times[120] / 1000.0} ms, 95% ${times[228] / 1000.0} ms, worst ${times.last() / 1000.0} ms")
    }

    override fun onStart() {
        super.onStart()
        try { run() } catch (e: Throwable) { say("FAIL ${e.stackTraceToString()}") }
        finish(Activity.RESULT_OK, Bundle().apply { putString(REPORT_KEY_STREAMRESULT, log.toString()) })
    }

    private fun run() {
        val app = targetContext.applicationContext as Application
        dir = File(app.filesDir, "shots").apply { deleteRecursively(); mkdirs() }
        reader = ImageReader.newInstance(1080, 2340, PixelFormat.RGBA_8888, 3)
        val display = app.getSystemService(DisplayManager::class.java).createVirtualDisplay("check", 1080, 2340, 450, reader.surface,
            DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY)
        // The phone's part works in the app's own folder on the shared storage, which needs no permission
        val mine = File(app.getExternalFilesDir(null), "check").apply { deleteRecursively() }
        Phone.testRoot = mine
        File(mine, "DCIM/Trip").mkdirs(); File(mine, "Download").mkdirs(); File(mine, "Music").mkdirs(); File(mine, "Empty").mkdirs()
        val photo = ByteArray(3_000_000) { (it * 31 + it / 7).toByte() }
        File(mine, "DCIM/Trip/10:30 সকাল.jpg").apply { writeBytes(photo); setLastModified(1_600_000_000_000) }
        File(mine, "DCIM/Trip/clip.mp4").writeBytes(ByteArray(9_000_000))
        File(mine, "Music/song.mp3").writeBytes(ByteArray(4_000_000))
        File(mine, "Download/setup.apk").writeBytes(ByteArray(2_000_000))
        File(mine, "Download/note.txt").writeText("hello")
        ui {
            vm = MainViewModel(app)
            owner = Owner().apply { begin() }
            val window = Presentation(app, display.display, android.R.style.Theme_Material_Light_NoActionBar)
            view = ComposeView(window.context)
            window.setContentView(view)
            window.window!!.decorView.let { it.setViewTreeLifecycleOwner(owner); it.setViewTreeSavedStateRegistryOwner(owner) }
            view.setContent {
                CompositionLocalProvider(LocalOnBackPressedDispatcherOwner provides owner, LocalActivityResultRegistryOwner provides owner) {
                    AppTheme(vm.look != Look.Light) { Screens(vm) }
                }
            }
            window.show()
        }
        val before = ui { vm.look }
        SystemClock.sleep(1500)
        val battery = app.getSystemService(android.os.BatteryManager::class.java)
        say("battery current as reported: ${battery.getLongProperty(android.os.BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)}")
        shot("0-empty")
        ui { view.setContent { MaterialTheme(Dark) { androidx.compose.material3.Surface { PowerCard(Power(5.42, 3.87, 1401, 46, false, 2.13, 4.6), true) } } } }
        shot("0-power")
        ui { view.setContent {
            CompositionLocalProvider(LocalOnBackPressedDispatcherOwner provides owner, LocalActivityResultRegistryOwner provides owner) {
                AppTheme(vm.look != Look.Light) { Screens(vm) }
            }
        } }
        DriveImage.attach(app, image)
        fun drive() = DriveManager.state.value.drives.firstOrNull()
        until("drive and free space", 90_000) { drive()?.partitions?.filter { it.kind.supported }?.let { it.isNotEmpty() && it.all { p -> p.peek != null } } == true }
        shot("1-home")
        val parts = drive()!!.partitions
        ui { vm.open(parts[0]) }
        until("open ${parts[0].kind}") { vm.browser != null }
        until("folder sizes") { vm.folderTotal != null }
        shot("2-root")
        ui { vm.sortBy(Sort.Size) }
        until("sort by size") { vm.browser!!.rows.let { r -> r.size > 3 && r[0].e.name == "Movies" } }
        shot("3-by-size")
        ui { vm.sortBy(Sort.Name) }
        ui { vm.enter(vm.browser!!.rows.first { it.e.name == "Photos" }.e) }
        until("Photos") { vm.browser!!.path == "/Photos" }
        ui { vm.enter(vm.browser!!.rows.first { it.e.name == "2025" }.e) }
        until("Photos/2025") { vm.browser!!.path == "/Photos/2025" }
        SystemClock.sleep(600)
        scroll("601 files")
        shot("4-scrolled")
        ui { vm.goTo("/Photos") }
        until("back up") { vm.browser!!.path == "/Photos" }
        ui { vm.goTo("/") }
        until("root again") { vm.browser!!.path == "/" }
        until("selection") { vm.browser!!.rows.isNotEmpty() }
        val movies = ui { vm.browser!!.rows.first { it.e.name == "Movies" }.e }
        ui { vm.selection = setOf(movies.path) }
        shot("5-selected")
        // a copy between two formats, then undo everything
        ui { vm.clipboard = Clipboard(vm.browser!!.volume.key, listOf(movies), false); vm.selection = emptySet() }
        ui { vm.open(parts[1]) }
        until("open ${parts[1].kind}") { vm.browser!!.volume.partition == 1 && vm.browser!!.path == "/" }
        ui { vm.paste() }
        val t = SystemClock.elapsedRealtime()
        SystemClock.sleep(260)
        say("progress: ${ui { vm.progress }}")
        shot("6-copying")
        until("copy to ${parts[1].kind}") { vm.browser!!.rows.any { it.e.name == "Movies" } && vm.progress == null }
        say("copied in ${SystemClock.elapsedRealtime() - t} ms, message=${vm.message}")
        until("size of the copy") { vm.folderSizes["/Movies"] == 33000000L }
        ui { vm.rename(vm.browser!!.rows.first { it.e.name == "Movies" }.e, "Renamed") }
        until("rename") { vm.browser!!.rows.any { it.e.name == "Renamed" } }
        shot("7-copied")
        ui { vm.delete(listOf(vm.browser!!.rows.first { it.e.name == "Renamed" }.e)) }
        until("delete") { vm.browser!!.rows.none { it.e.name == "Renamed" } }
        ui { vm.open(parts[2]) }
        until("open ${parts[2].kind}") { vm.browser!!.volume.partition == 2 }
        ui { vm.createFolder("নতুন") }
        until("new folder on ext4") { vm.browser!!.rows.any { it.e.name == "নতুন" } }
        until("sizes on ext4") { vm.folderTotal != null }
        shot("8-ext4")
        ui { vm.choose(Look.Light) }
        // ---- phone and drive ----
        fun row(name: String) = vm.browser?.rows?.firstOrNull { it.e.name == name }?.e
        ui { vm.closeBrowser(); vm.checkPhone() }
        until("shortcuts") { vm.shortcuts.map { it.first } == listOf("Downloads", "Camera", "Music") }
        shot("10-home-phone")
        ui { vm.tab = Tab.Home; vm.choose(Look.Dark) }
        shot("20-home-dark")
        ui { vm.tab = Tab.Files }
        shot("21-files-dark")
        ui { vm.tab = Tab.Drives }
        shot("22-drives-dark")
        ui { vm.tab = Tab.Settings }
        shot("23-settings-dark")
        ui { vm.showKind(Kind.Video) }
        until("category") { vm.found?.let { !it.searching && it.rows.map { r -> r.e.name } == listOf("clip.mp4") } == true }
        ui { vm.closeFound(); vm.search(Phone.volume!!, "S") }
        until("search") { vm.found?.let { !it.searching && it.rows.map { r -> r.e.name }.toSet() == setOf("Music", "song.mp3", "setup.apk") } == true }
        shot("24-search-dark")
        ui { vm.showInFolder(vm.found!!.rows.first { it.e.name == "song.mp3" }.e) }
        until("shown in its folder") { vm.browser?.path == "/Music" && vm.found == null && row("song.mp3") != null }
        ui { vm.closeBrowser(); vm.search(Phone.volume!!, "nothing like this") }
        until("search without a hit") { vm.found?.let { !it.searching && it.rows.isEmpty() } == true }
        ui { vm.closeFound(); vm.search(DriveManager.state.value.volumes.first(), "mov") }
        until("search on the drive") { vm.found?.let { !it.searching && it.rows.any { r -> r.e.name == "Movies" } } == true }
        ui { vm.closeFound(); vm.goEasy(true) }
        ui { vm.goEasy(false); vm.tab = Tab.Home; vm.choose(Look.Light) }
        shot("25-home-light")
        ui { vm.openPhone() }
        until("phone folders") { row("DCIM") != null && vm.folderSizes["/DCIM"] == 12_000_000L }
        shot("11-phone")
        ui { vm.clipboard = Clipboard(Phone.KEY, listOf(row("DCIM")!!), false); vm.closeBrowser() }
        shot("12-home-clipboard")
        for ((i, p) in parts.withIndex()) {
            ui { vm.open(p) }
            until("open ${p.kind} again") { vm.browser?.volume?.partition == i && vm.browser!!.path == "/" }
            ui { vm.clipboard = Clipboard(Phone.KEY, listOf(Entry("/DCIM", "DCIM", 0, 0, 0, 1)), false); vm.paste() }
            until("phone to ${p.kind}") { vm.progress == null && row("DCIM") != null && vm.folderSizes["/DCIM"] == 12_000_000L }
            if (vm.message != null) say("message: ${vm.message}")
            val copied = DriveFiles(vm.browser!!.volume.handle).run { list("/DCIM/Trip").first { it.name.startsWith("10") }.let { it to open(it).use { s -> s.readBytes() } } }
            say((if (copied.second.contentEquals(photo)) "PASS" else "FAIL") + " same bytes on ${p.kind}: ${copied.first.name}")
            // back again, as a move: the phone gets a second copy and the drive's goes away
            ui { vm.clipboard = Clipboard(vm.browser!!.volume.key, listOf(row("DCIM")!!), true); vm.openPhone("/Empty") }
            until("phone folder") { vm.browser?.path == "/Empty" }
            ui { vm.paste() }
            until("${p.kind} to phone") { row(if (i == 0) "DCIM" else "DCIM (${i + 1})") != null && vm.progress == null && vm.clipboard == null }
            val back = File(mine, "Empty/" + if (i == 0) "DCIM/Trip" else "DCIM (${i + 1})/Trip").listFiles()!!.first { it.name.startsWith("10") }
            say((if (back.readBytes().contentEquals(photo)) "PASS" else "FAIL") + " same bytes back: ${back.name}, dated ${back.lastModified()}")
            ui { vm.open(p) }
            until("gone from ${p.kind}") { vm.browser?.volume?.partition == i && vm.browser!!.path == "/" && !vm.loading && row("DCIM") == null }
            val left = DriveFiles(vm.browser!!.volume.handle).list("/").map { it.name }
            say((if ("DCIM" in left) "FAIL" else "PASS") + " left on ${p.kind}: $left")
        }
        ui { vm.openPhone("/Download") }
        until("downloads") { vm.browser?.path == "/Download" && row("note.txt") != null }
        ui { vm.rename(row("note.txt")!!, "setup.apk") }
        until("refuses to replace") { vm.message != null }
        say("message: ${vm.message}; ${File(mine, "Download").list()!!.sorted()}")
        ui { vm.message = null; vm.clipboard = Clipboard(Phone.KEY, listOf(row("note.txt")!!), true); vm.openPhone("/Music") }
        until("music") { vm.browser?.path == "/Music" }
        ui { vm.paste() }
        until("move inside the phone") { row("note.txt") != null }
        ui { vm.delete(listOf(row("note.txt")!!)) }
        until("delete on the phone") { row("note.txt") == null }
        ui { vm.openPhone("/Empty") }
        until("empty folder") { vm.browser?.path == "/Empty" && row("DCIM") != null }
        ui { vm.delete(vm.browser!!.rows.map { it.e }) }
        until("delete folders on the phone") { vm.browser!!.rows.isEmpty() }
        ui { vm.showDetails(vm.browser!!.volume) }
        until("phone details") { vm.details?.counting == false }
        say("phone: ${vm.details!!.bytes} ${vm.details!!.files}")
        shot("13-phone-details")
        ui { vm.closeDetails(); vm.closeBrowser(); vm.open(parts[0], info = true) }
        until("drive details") { vm.details?.let { !it.counting && it.volume.partition == 0 } == true }
        say("drive: ${vm.details!!.bytes} ${vm.details!!.files} rest ${vm.details!!.rest}")
        shot("14-drive-details")
        ui { vm.closeDetails() }
        ui { vm.eject(drive()!!.id) }
        until("eject") { drive()?.status == DriveStatus.Ejected && vm.browser == null }
        shot("9-ejected")
        ui { vm.choose(before) }
        SystemClock.sleep(500)  // until it is saved
        mine.deleteRecursively()
    }
}
