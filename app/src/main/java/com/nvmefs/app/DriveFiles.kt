package com.nvmefs.app

import java.io.InputStream
import java.io.OutputStream
import kotlin.math.min

/** One mounted volume of a USB drive. */
class DriveFiles(private val volume: Int) : Store() {
    private fun entry(record: String, path: (String) -> String): Entry {
        val f = record.split('\t', limit = 5)
        return Entry(path(f[4]), f[4], f[0].toLong(), f[1].toLong(), f[2].toLong() * 1000, f[3].toInt())
    }

    override fun list(dir: String): List<Entry> {
        val raw = String(Native.list(volume, dir.toByteArray()))
        if (raw.isEmpty()) return emptyList()
        return raw.split('\u0000').map { r -> entry(r) { join(dir, it) } }
    }

    override fun usage(dir: String): Pair<Long, List<String>> {
        val raw = String(Native.usage(volume, dir.toByteArray())).split('\u0000')
        return raw[0].substringBefore('\t').toLong() to raw.drop(1).map { join(dir, it) }
    }

    override fun stat(path: String): Entry = entry(String(Native.stat(volume, path.toByteArray()))) { path }
    fun createFile(path: String): Entry { Native.create(volume, path.toByteArray(), false); return stat(path) }
    override fun createEmpty(path: String) = Native.finish(volume, createFile(path).id)
    override fun createFolder(path: String) = Native.create(volume, path.toByteArray(), true)
    override fun rename(from: String, to: String) = Native.rename(volume, from.toByteArray(), to.toByteArray())

    override fun remove(path: String) = Native.delete(volume, path.toByteArray())
    override fun sync() = Native.sync(volume)

    override fun writeNew(dir: String, name: String, size: Long, input: InputStream, progress: (Long) -> Unit, cancelled: () -> Boolean): String {
        val temp = freeName(dir, "$name.part")
        val file = createFile(temp)
        try {
            if (size > CHUNK) Native.reserve(volume, file.id, size)
            var off = 0L
            pump(size, read = { buf ->
                var n = 0
                while (n < CHUNK) { val r = input.read(buf, n, CHUNK - n); if (r < 0) break; n += r }
                n
            }, write = { buf, n ->
                if (cancelled()) throw CancelledException()
                Native.write(volume, file.id, off, buf, n)
                off += n
                progress(n.toLong())
            })
            if (size > CHUNK && off != size) Native.truncate(volume, file.id, off)
            Native.finish(volume, file.id)
            return freeName(dir, name).also { rename(temp, it) }
        } catch (e: Exception) {
            runCatching { Native.delete(volume, temp.toByteArray()) }
            throw e
        }
    }

    fun readTo(e: Entry, out: OutputStream, progress: (Long) -> Unit, cancelled: () -> Boolean) {
        var off = 0L
        pump(e.size, read = { buf ->
            val n = Native.read(volume, e.id, off, buf, min(CHUNK.toLong(), e.size - off).toInt())
            off += n
            n
        }, write = { buf, n ->
            if (cancelled()) throw CancelledException()
            out.write(buf, 0, n)
            progress(n.toLong())
        })
    }

    override fun open(e: Entry): InputStream = object : InputStream() {
        private var off = 0L
        override fun read(): Int { val b = ByteArray(1); return if (read(b, 0, 1) < 0) -1 else b[0].toInt() and 255 }
        override fun read(b: ByteArray, o: Int, len: Int): Int {
            if (len == 0) return 0
            val tmp = if (o == 0) b else ByteArray(len)
            val n = Native.read(volume, e.id, off, tmp, len)
            if (n == 0) return -1
            if (o != 0) tmp.copyInto(b, o, 0, n)
            off += n
            return n
        }
    }
}
