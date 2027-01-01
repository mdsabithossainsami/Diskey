package com.nvmefs.app

import java.io.IOException

/** A failed native call. [errno] is the positive Linux error number. */
class FsException @JvmOverloads constructor(val errno: Int, message: String = messageFor(errno)) : IOException(message) {
    companion object {
        const val EPERM = 1; const val ENOENT = 2; const val EIO = 5; const val EBADF = 9
        const val EACCES = 13; const val EEXIST = 17; const val ENODEV = 19; const val EINVAL = 22
        const val EFBIG = 27; const val ENOSPC = 28; const val ENAMETOOLONG = 36; const val EROFS = 30; const val ENOTEMPTY = 39
        const val EOPNOTSUPP = 95; const val EINPROGRESS = 115; const val ESTALE = 116
        const val ENOMEDIUM = 123; const val ENOKEY = 126
        const val ETIMEDOUT = 110; const val EHOSTDOWN = 112

        private fun messageFor(e: Int) = when (e) {
            EPERM -> "System files can't be changed"
            ENOENT, ESTALE -> "This item no longer exists"
            EIO -> "The drive reported a read or write error"
            EACCES -> "Wrong password or recovery key"
            EEXIST -> "An item with this name already exists"
            ENODEV, EBADF -> "The drive was disconnected"
            EINVAL -> "That name or value isn't valid"
            ENOSPC -> "The drive is full"
            EFBIG -> "The drive's format can't hold a file this big (FAT32 stops at 4 GB)"
            ENAMETOOLONG -> "That name is too long"
            EROFS -> "This drive is open read-only"
            ENOTEMPTY -> "The folder isn't empty"
            EOPNOTSUPP -> "This item can't be opened here (encrypted, system-compressed, online-only or special)"
            EINPROGRESS -> "BitLocker is still encrypting this drive. Finish that in Windows first"
            ENOMEDIUM -> "The enclosure answers, but reports no disk inside. The disk may be loose, or not getting enough power to start."
            ETIMEDOUT -> "The enclosure answers, but the disk inside never started spinning. It is probably not getting enough power."
            EHOSTDOWN -> "The enclosure is connected but doesn't answer. It is probably not getting enough power, or its cable is faulty."
            ENOKEY -> "This drive has no such unlock method"
            else -> "Error $e"
        }
    }
}

/** JNI surface. Calls block and are serialised by a lock in native code; never use the main thread. */
object Native {
    init { System.loadLibrary("nvmefs") }

    const val KEY_NONE = 0
    const val KEY_PASSWORD = 1
    const val KEY_RECOVERY = 2
    const val KEY_CLEAR = 3

    /** The caller keeps the USB connection behind [fd] open until [closeDisk]. */
    external fun openDisk(fd: Int, iface: Int, alternate: Int, epIn: Int, epOut: Int, uas: Boolean): Int
    external fun closeDisk(disk: Int)
    /** Makes the enclosure start over. The connection has to be opened again afterwards. */
    external fun resetPort(fd: Int)
    external fun setGentle(on: Boolean)
    /** One line per USB command that failed since the last call. */
    external fun takeTrace(): ByteArray
    /** Stops a hard disk's motor. Unmount its volumes first. */
    external fun park(disk: Int)
    /** First line "name TAB size TAB isHardDisk", then "size TAB kind TAB label" per partition. */
    external fun describeDisk(disk: Int): ByteArray
    /** One line "type TAB keyId" per BitLocker protector. */
    external fun protectors(disk: Int, partition: Int): ByteArray

    /** [secret] is UTF-8. */
    external fun mount(disk: Int, partition: Int, keyType: Int, secret: ByteArray, readOnly: Boolean): Int
    external fun unmount(volume: Int)
    /** "total TAB free TAB readOnly TAB note TAB type TAB label"; the notes are in [Volume]. */
    external fun volumeInfo(volume: Int): ByteArray
    external fun sync(volume: Int)

    /** NUL-separated records "id TAB size TAB mtime TAB flags TAB name". Paths are UTF-8. */
    external fun list(volume: Int, path: ByteArray): ByteArray
    /** "bytes TAB files" for the files directly in a folder, then its subfolders' names, NUL-separated. */
    external fun usage(volume: Int, path: ByteArray): ByteArray
    external fun stat(volume: Int, path: ByteArray): ByteArray
    external fun create(volume: Int, path: ByteArray, directory: Boolean)
    external fun delete(volume: Int, path: ByteArray)
    external fun rename(volume: Int, from: ByteArray, to: ByteArray)

    external fun read(volume: Int, file: Long, offset: Long, buffer: ByteArray, length: Int): Int
    external fun write(volume: Int, file: Long, offset: Long, buffer: ByteArray, length: Int)
    external fun truncate(volume: Int, file: Long, size: Long)
    external fun reserve(volume: Int, file: Long, size: Long)
    /** After the last write to a file. [sync] still has to follow. */
    external fun finish(volume: Int, file: Long)
}
