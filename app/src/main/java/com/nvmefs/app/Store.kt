package com.nvmefs.app

import android.webkit.MimeTypeMap
import java.io.InputStream
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.LinkedBlockingQueue
import kotlin.concurrent.thread

data class Entry(val path: String, val name: String, val id: Long, val size: Long, val modified: Long, val flags: Int) {
    val isDirectory get() = flags and 1 != 0
    val isLink get() = flags and 2 != 0
    val isUnsupported get() = flags and 4 != 0
    val isHidden get() = flags and (8 or 16) != 0
    val extension get() = name.substringAfterLast('.', "").lowercase()
    val mimeType get() = if (isDirectory) "vnd.android.document/directory"
        else MimeTypeMap.getSingleton().getMimeTypeFromExtension(extension) ?: "application/octet-stream"
}

/** File operations on one volume: a drive's, or the phone's own storage. Everything here blocks and may throw [FsException]. */
abstract class Store {
    abstract fun list(dir: String): List<Entry>
    /** The files directly inside a folder: their total size, and the paths of its subfolders. */
    abstract fun usage(dir: String): Pair<Long, List<String>>
    abstract fun stat(path: String): Entry
    abstract fun createEmpty(path: String)
    abstract fun createFolder(path: String)
    /** Fails if [to] already exists. */
    abstract fun rename(from: String, to: String)
    /** A file or an empty folder. */
    protected abstract fun remove(path: String)
    abstract fun open(e: Entry): InputStream
    /**
     * Writes a new file next to its final name and renames it when complete, so a cancelled or
     * interrupted copy never leaves something that looks like a finished file.
     */
    abstract fun writeNew(dir: String, name: String, size: Long, input: InputStream, progress: (Long) -> Unit, cancelled: () -> Boolean): String
    /** Returns once everything written so far would survive a power cut. */
    abstract fun sync()
    /** Gives a copy the date of its original, where the format allows it. */
    open fun setModified(path: String, time: Long) {}

    /** Total size of a file or a whole folder. */
    fun size(e: Entry): Long {
        if (e.isLink || e.isUnsupported) return 0
        if (!e.isDirectory) return e.size
        var sum = 0L
        val todo = ArrayDeque(listOf(e.path))
        while (todo.isNotEmpty()) usage(todo.removeLast()).let { (bytes, dirs) -> sum += bytes; todo += dirs }
        return sum
    }

    fun exists(path: String) = try { stat(path); true } catch (e: FsException) {
        if (e.errno == FsException.ENOENT) false else throw e
    }

    fun delete(e: Entry, cancelled: () -> Boolean = { false }) {
        // A junction is removed itself; what it points to is left alone.
        if (e.isDirectory && !e.isLink) for (child in list(e.path)) {
            if (cancelled()) return
            delete(child, cancelled)
        }
        if (!cancelled()) remove(e.path)
    }

    /** Adds " (2)", " (3)"… until the name is free. */
    fun freeName(dir: String, name: String): String {
        if (!exists(join(dir, name))) return join(dir, name)
        val dot = name.lastIndexOf('.').let { if (it <= 0) name.length else it }
        var i = 2
        while (exists(join(dir, "${name.take(dot)} ($i)${name.drop(dot)}"))) i++
        return join(dir, "${name.take(dot)} ($i)${name.drop(dot)}")
    }

    /** Replaces a small file's contents (text editor). The old content stays until the new one is on disk. */
    fun replace(path: String, data: ByteArray) {
        val dir = parent(path)
        val temp = writeNew(dir, "${name(path)}.new", data.size.toLong(), data.inputStream(), {}, { false })
        sync()
        val backup = freeName(dir, "${name(path)}.old")
        rename(path, backup)
        try { rename(temp, path) } catch (e: Exception) { runCatching { rename(backup, path) }; throw e }
        remove(backup)
        sync()
    }

    /** Copies until [read] returns 0. Big files are read ahead on a second thread, so both sides stay busy. */
    protected fun pump(size: Long, read: (ByteArray) -> Int, write: (ByteArray, Int) -> Unit) {
        if (size in 0..CHUNK.toLong() * 2) {
            val buf = ByteArray(CHUNK)
            while (true) { val n = read(buf); if (n == 0) return; write(buf, n) }
        }
        val free = ArrayBlockingQueue<ByteArray>(4)
        repeat(4) { free.add(ByteArray(CHUNK)) }
        val full = LinkedBlockingQueue<Any>()  // a filled buffer, or what ended the reading
        val reader = thread(name = "read-ahead") {
            try {
                while (true) {
                    val buf = free.take()
                    val n = read(buf)
                    full.put(buf to n)
                    if (n == 0) break
                }
            } catch (_: InterruptedException) {
            } catch (e: Throwable) { full.put(e) }
        }
        try {
            while (true) {
                val next = full.take()
                if (next is Throwable) throw next
                @Suppress("UNCHECKED_CAST") val (buf, n) = next as Pair<ByteArray, Int>
                if (n == 0) break
                write(buf, n)
                free.put(buf)
            }
        } finally {
            reader.interrupt()
            reader.join()  // the caller is about to close the streams
        }
    }

    companion object {
        const val CHUNK = 1 shl 20
        fun join(dir: String, name: String) = if (dir == "/") "/$name" else "$dir/$name"
        fun parent(path: String) = path.substringBeforeLast('/').ifEmpty { "/" }
        fun name(path: String) = path.substringAfterLast('/')
        /** The name with everything replaced that Windows formats refuse. */
        fun safeName(name: String) = name.map { if (it in "\\/:*?\"<>|" || it < ' ') '_' else it }.joinToString("").trimEnd('.', ' ').ifEmpty { "file" }
    }
}

class CancelledException : Exception("Cancelled")
