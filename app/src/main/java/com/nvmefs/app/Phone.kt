package com.nvmefs.app

import android.Manifest
import android.app.usage.StorageStatsManager
import android.content.Context
import android.content.pm.PackageManager
import android.media.MediaScannerConnection
import android.os.Build
import android.os.Environment
import android.os.storage.StorageManager
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import java.io.File
import java.io.FileDescriptor
import java.io.FileInputStream
import java.io.InputStream

/** The phone's own storage, shown as one more [Volume]. Null until its size is known. */
object Phone {
    const val KEY = "phone"
    data class State(val volume: Volume? = null, val allowed: Boolean = false)

    private lateinit var app: Context
    private val _state = MutableStateFlow(State())
    val state: StateFlow<State> = _state
    /** The volume, if the user has let the app see its files. */
    val volume get() = _state.value.run { volume.takeIf { allowed } }
    /** For the debug build's check, which works in a folder of its own. */
    internal var testRoot: File? = null
    val root: File get() = testRoot ?: Environment.getExternalStorageDirectory()

    fun init(context: Context) { app = context.applicationContext }

    /** Reads the free space, and whether the user has given access. Blocks briefly. */
    fun refresh() {
        val stats = app.getSystemService(StorageStatsManager::class.java)
        val (total, free) = try {
            stats.getTotalBytes(StorageManager.UUID_DEFAULT) to stats.getFreeBytes(StorageManager.UUID_DEFAULT)
        } catch (_: java.io.IOException) { root.totalSpace to root.usableSpace }
        val allowed = testRoot != null || if (Build.VERSION.SDK_INT >= 30) Environment.isExternalStorageManager()
            else app.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED
        _state.value = State(Volume(-1, KEY, "", 0, "Phone storage", "", total, free, false, 0), allowed)
    }

    /** Lets the gallery and other apps know about changed files. */
    fun announce(paths: Collection<String>) {
        if (paths.isNotEmpty()) MediaScannerConnection.scanFile(app, paths.map { root.path + it }.toTypedArray(), null, null)
    }
}

/** "/" is the folder other file managers call internal storage. */
class PhoneFiles : Store() {
    private val unsynced = ArrayList<String>()
    /** Everything this object added, renamed or removed. */
    val touched = LinkedHashSet<String>()

    private fun real(path: String) = if (path == "/") Phone.root.path else Phone.root.path + path

    private inline fun <T> guard(block: () -> T): T = try { block() } catch (e: ErrnoException) { throw failure(e.errno) }
    private fun failure(errno: Int) = when (errno) {
        FsException.EACCES, FsException.EPERM -> FsException(errno, "Android doesn't let apps use this folder or file")
        FsException.ENOSPC -> FsException(errno, "The phone's storage is full")
        FsException.EIO -> FsException(errno, "The phone reported a read or write error")
        else -> FsException(errno)
    }

    override fun stat(path: String): Entry = guard {
        val s = Os.lstat(real(path))
        val name = name(path)
        val flags = when (s.st_mode and OsConstants.S_IFMT) { OsConstants.S_IFDIR -> 1; OsConstants.S_IFLNK -> 2; OsConstants.S_IFREG -> 0; else -> 4 }
        Entry(path, name, 0, if (flags == 1) 0 else s.st_size, s.st_mtime * 1000, flags or if (name.startsWith('.')) 8 else 0)
    }

    override fun list(dir: String): List<Entry> {
        val names = File(real(dir)).list() ?: run { stat(dir); throw failure(FsException.EACCES) }
        return names.mapNotNull { n ->
            try { stat(join(dir, n)) } catch (e: FsException) { if (e.errno == FsException.ENOENT) null else Entry(join(dir, n), n, 0, 0, 0, 4) }
        }
    }

    override fun usage(dir: String): Pair<Long, List<String>> {
        val all = list(dir)
        return all.sumOf { if (it.isDirectory || it.isLink) 0 else it.size } to all.filter { it.isDirectory }.map { it.path }
    }

    private fun create(path: String): FileDescriptor =
        guard { Os.open(real(path), OsConstants.O_CREAT or OsConstants.O_EXCL or OsConstants.O_WRONLY, 432 /* rw-rw---- */) }

    override fun createEmpty(path: String) { Os.close(create(path)); touched += path }
    override fun createFolder(path: String) { guard { Os.mkdir(real(path), 504 /* rwxrwx--- */) } }
    override fun remove(path: String) { guard { Os.remove(real(path)) }; touched += path }

    override fun rename(from: String, to: String) {
        // Linux would silently replace the other file. Names differing only in case are the same file here.
        if (!from.equals(to, ignoreCase = true) && exists(to)) throw FsException(FsException.EEXIST)
        guard { Os.rename(real(from), real(to)) }
        touched += from
        touched += to
    }

    override fun open(e: Entry): InputStream {
        val fd = guard { Os.open(real(e.path), OsConstants.O_RDONLY, 0) }
        return object : FileInputStream(fd) {
            override fun close() { super.close(); if (fd.valid()) Os.close(fd) }
        }
    }

    override fun writeNew(dir: String, name: String, size: Long, input: InputStream, progress: (Long) -> Unit, cancelled: () -> Boolean): String {
        if (size > Phone.root.usableSpace) throw failure(FsException.ENOSPC)
        val temp = freeName(dir, "$name.part")
        val fd = create(temp)
        try {
            try {
                pump(size, read = { buf ->
                    var n = 0
                    while (n < CHUNK) { val r = input.read(buf, n, CHUNK - n); if (r < 0) break; n += r }
                    n
                }, write = { buf, n ->
                    if (cancelled()) throw CancelledException()
                    guard { var o = 0; while (o < n) o += Os.write(fd, buf, o, n - o) }
                    progress(n.toLong())
                })
            } finally { Os.close(fd) }
            val path = freeName(dir, name)
            guard { Os.rename(real(temp), real(path)) }
            touched += path
            unsynced += path
            return path
        } catch (e: Exception) {
            runCatching { Os.remove(real(temp)) }
            throw e
        }
    }

    override fun setModified(path: String, time: Long) { if (time > 0) File(real(path)).setLastModified(time) }

    override fun sync() {
        for (path in unsynced) if (exists(path)) guard {
            val fd = Os.open(real(path), OsConstants.O_RDONLY, 0)
            try { Os.fsync(fd) } finally { Os.close(fd) }
        }
        unsynced.clear()
    }
}
