package com.nvmefs.app

import android.content.res.AssetFileDescriptor
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.os.CancellationSignal
import android.os.Handler
import android.os.HandlerThread
import android.os.ParcelFileDescriptor
import android.os.ProxyFileDescriptorCallback
import android.os.storage.StorageManager
import android.provider.DocumentsContract
import android.provider.DocumentsContract.Document
import android.provider.DocumentsContract.Root
import android.provider.DocumentsProvider
import android.system.ErrnoException
import java.io.FileNotFoundException

/**
 * Shows mounted volumes in Android's file picker and lets other apps open and save files in
 * place, without copying them to the phone first. Document ids are "volumeKey:/path".
 */
class DriveDocumentsProvider : DocumentsProvider() {
    private val io by lazy { Handler(HandlerThread("drive-files").apply { start() }.looper) }

    override fun onCreate(): Boolean {
        DriveManager.init(context!!)
        return true
    }

    private class Doc(val volume: Volume, val path: String) {
        val files = DriveFiles(volume.handle)
        fun id(p: String = path) = "${volume.key}:$p"
    }

    private fun doc(id: String): Doc {
        val v = DriveManager.volume(id.substringBefore(':')) ?: throw FileNotFoundException("The drive isn't connected")
        val path = id.substringAfter(':')
        // An app allowed into one folder must not get out of it through its parent
        if (path.split('/').any { it == ".." || it == "." }) throw FileNotFoundException("Not a valid path")
        return Doc(v, path)
    }

    /** Other apps choose these names, so they may not lead to another folder. */
    private fun plain(name: String) = name.replace('/', '_').replace('\u0000', '_').let { if (it.isBlank() || it == "." || it == "..") "_" else it }

    private inline fun <T> guarded(block: () -> T): T = try { block() } catch (e: FsException) {
        throw FileNotFoundException(e.message).initCause(e)
    }

    override fun queryRoots(projection: Array<String>?): Cursor {
        val c = MatrixCursor(projection ?: ROOT_COLUMNS)
        for (v in DriveManager.state.value.volumes) c.newRow().apply {
            add(Root.COLUMN_ROOT_ID, v.key)
            add(Root.COLUMN_DOCUMENT_ID, "${v.key}:/")
            add(Root.COLUMN_TITLE, v.label)
            add(Root.COLUMN_SUMMARY, v.type)
            add(Root.COLUMN_ICON, R.drawable.ic_drive)
            add(Root.COLUMN_AVAILABLE_BYTES, v.free)
            add(Root.COLUMN_CAPACITY_BYTES, v.total)
            add(Root.COLUMN_FLAGS, Root.FLAG_LOCAL_ONLY or Root.FLAG_SUPPORTS_IS_CHILD or
                if (v.readOnly) 0 else Root.FLAG_SUPPORTS_CREATE)
        }
        c.setNotificationUri(context!!.contentResolver, DocumentsContract.buildRootsUri(AUTHORITY))
        return c
    }

    private fun MatrixCursor.add(d: Doc, e: Entry) = newRow().apply {
        var flags = 0
        if (!d.volume.readOnly) {
            if (e.path != "/") flags = flags or Document.FLAG_SUPPORTS_DELETE or Document.FLAG_SUPPORTS_RENAME or Document.FLAG_SUPPORTS_MOVE
            if (e.isDirectory && !e.isLink) flags = flags or Document.FLAG_DIR_SUPPORTS_CREATE
            if (!e.isDirectory && !e.isUnsupported && !e.isLink) flags = flags or Document.FLAG_SUPPORTS_WRITE
        }
        add(Document.COLUMN_DOCUMENT_ID, d.id(e.path))
        add(Document.COLUMN_DISPLAY_NAME, if (e.path == "/") d.volume.label else e.name)
        add(Document.COLUMN_MIME_TYPE, e.mimeType)
        add(Document.COLUMN_SIZE, if (e.isDirectory) null else e.size)
        add(Document.COLUMN_LAST_MODIFIED, e.modified)
        add(Document.COLUMN_FLAGS, flags)
    }

    override fun queryDocument(documentId: String, projection: Array<String>?): Cursor = guarded {
        val d = doc(documentId)
        MatrixCursor(projection ?: DOC_COLUMNS).apply { add(d, d.files.stat(d.path)) }
    }

    override fun queryChildDocuments(parentDocumentId: String, projection: Array<String>?, sortOrder: String?): Cursor = guarded {
        val d = doc(parentDocumentId)
        MatrixCursor(projection ?: DOC_COLUMNS).apply {
            d.files.list(d.path).filterNot { it.isHidden }.forEach { add(d, it) }
            setNotificationUri(context!!.contentResolver, childrenUri(parentDocumentId))
        }
    }

    override fun isChildDocument(parentDocumentId: String, documentId: String) =
        documentId == parentDocumentId || documentId.startsWith(parentDocumentId.trimEnd('/') + "/")

    override fun createDocument(parentDocumentId: String, mimeType: String, displayName: String): String = guarded {
        val d = doc(parentDocumentId)
        val path = d.files.freeName(d.path, plain(displayName))
        if (mimeType == Document.MIME_TYPE_DIR) d.files.createFolder(path) else d.files.createFile(path)
        changed(d.volume, d.path)
        d.id(path)
    }

    override fun deleteDocument(documentId: String) = guarded {
        val d = doc(documentId)
        d.files.delete(d.files.stat(d.path))
        revokeDocumentPermission(documentId)
        changed(d.volume, Store.parent(d.path))
    }

    override fun renameDocument(documentId: String, displayName: String): String = guarded {
        val d = doc(documentId)
        val to = Store.join(Store.parent(d.path), plain(displayName))
        d.files.rename(d.path, to)
        changed(d.volume, Store.parent(d.path))
        d.id(to)
    }

    override fun moveDocument(sourceDocumentId: String, sourceParentDocumentId: String, targetParentDocumentId: String): String = guarded {
        val d = doc(sourceDocumentId)
        val target = doc(targetParentDocumentId)
        if (d.volume.key != target.volume.key) throw FileNotFoundException("Can't move between drives")
        val to = d.files.freeName(target.path, Store.name(d.path))
        d.files.rename(d.path, to)
        changed(d.volume, Store.parent(d.path))
        changed(d.volume, target.path)
        d.id(to)
    }

    override fun openDocument(documentId: String, mode: String, signal: CancellationSignal?): ParcelFileDescriptor = guarded {
        val d = doc(documentId)
        val e = d.files.stat(d.path)
        val flags = ParcelFileDescriptor.parseMode(mode)
        val writing = flags and ParcelFileDescriptor.MODE_WRITE_ONLY != 0
        if (e.isDirectory || e.isLink || e.isUnsupported) throw FsException(FsException.EOPNOTSUPP)
        if (writing && d.volume.readOnly) throw FsException(FsException.EROFS)
        if (flags and ParcelFileDescriptor.MODE_TRUNCATE != 0) Native.truncate(d.volume.handle, e.id, 0)
        val access = flags and ParcelFileDescriptor.MODE_READ_WRITE
        context!!.getSystemService(StorageManager::class.java)
            .openProxyFileDescriptor(access, FileCallback(d, e.id, writing), io)
    }

    private inner class FileCallback(val d: Doc, val file: Long, val writing: Boolean) : ProxyFileDescriptorCallback() {
        private val v = d.volume.handle
        private inline fun <T> call(what: String, block: () -> T): T = try { block() } catch (e: FsException) {
            throw ErrnoException(what, e.errno)
        }
        override fun onGetSize() = call("size") { d.files.stat(d.path).size }
        override fun onRead(offset: Long, size: Int, data: ByteArray) = call("read") { Native.read(v, file, offset, data, size) }
        override fun onWrite(offset: Long, size: Int, data: ByteArray): Int = call("write") { Native.write(v, file, offset, data, size); size }
        override fun onFsync() = call("fsync") { Native.sync(v) }
        override fun onRelease() {
            if (!writing) return
            runCatching { Native.finish(v, file); Native.sync(v) }
            changed(d.volume, Store.parent(d.path))
        }
    }

    override fun openDocumentThumbnail(documentId: String?, sizeHint: android.graphics.Point?, signal: CancellationSignal?): AssetFileDescriptor? = null

    private fun changed(v: Volume, dir: String) {
        context!!.contentResolver.notifyChange(childrenUri("${v.key}:$dir"), null)
        DriveManager.changed(v, dir)
    }

    companion object {
        const val AUTHORITY = "com.nvmefs.app.documents"
        fun uri(v: Volume, path: String): Uri = DocumentsContract.buildDocumentUri(AUTHORITY, "${v.key}:$path")
        fun childrenUri(id: String): Uri = DocumentsContract.buildChildDocumentsUri(AUTHORITY, id)
        private val ROOT_COLUMNS = arrayOf(Root.COLUMN_ROOT_ID, Root.COLUMN_DOCUMENT_ID, Root.COLUMN_TITLE, Root.COLUMN_SUMMARY,
            Root.COLUMN_ICON, Root.COLUMN_FLAGS, Root.COLUMN_AVAILABLE_BYTES, Root.COLUMN_CAPACITY_BYTES)
        private val DOC_COLUMNS = arrayOf(Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE,
            Document.COLUMN_SIZE, Document.COLUMN_LAST_MODIFIED, Document.COLUMN_FLAGS)
    }
}
