package com.nvmefs.app

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbInterface
import android.hardware.usb.UsbManager
import android.os.Environment
import android.os.SystemClock
import android.os.storage.StorageManager
import android.provider.DocumentsContract
import androidx.core.content.ContextCompat
import androidx.core.content.IntentCompat
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.mapNotNull
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withTimeoutOrNull
import java.util.concurrent.ConcurrentHashMap

/** Same order as VolumeKind in partitions.h. */
enum class VolumeKind(val title: String, val supported: Boolean = false) {
    Unknown("System or unknown"), Ntfs("NTFS", true), BitLocker("BitLocker", true), ExFat("exFAT", true), Fat("FAT", true),
    Ext("Linux ext", true), HfsPlus("Mac HFS+"), Apfs("Mac APFS"), Luks("Linux LUKS (encrypted)"), Xfs("Linux XFS"),
    Btrfs("Linux Btrfs"), F2fs("F2FS"),
}

/** What is on a partition, found out without opening it for the user. */
data class Peek(val type: String, val label: String, val total: Long, val free: Long)

data class PartitionInfo(val drive: String, val index: Int, val size: Long, val kind: VolumeKind, val label: String, val peek: Peek? = null)

data class Protector(val type: Int, val keyId: String) {
    companion object {
        const val CLEAR = 0x0000
        const val RECOVERY = 0x0800
        const val PASSWORD = 0x2000
    }
}

/** An open volume. [key] is stable for a given partition, so document links survive a remount. */
data class Volume(
    val handle: Int, val key: String, val drive: String, val partition: Int, val label: String, val type: String,
    val total: Long, val free: Long, val readOnly: Boolean, val note: Int,
) {
    companion object {
        // Why a volume is read-only; same numbers as NFS_NOTE_* in ntfs_fs.h
        const val HIBERNATED = 1
        const val NEEDS_CHECK = 2
        const val FEATURE = 3
    }
}

enum class DriveStatus { NeedsPermission, Connecting, Ready, Failed, Ejected }

/** One plugged-in USB drive. [id] is Android's name for the connection and changes on every plug-in. */
data class Drive(
    val id: String, val status: DriveStatus, val model: String = "USB drive", val size: Long = 0, val hardDisk: Boolean = false,
    val partitions: List<PartitionInfo> = emptyList(), val error: String? = null,
    /** What the enclosure asks the phone for, in mA; 0 if it doesn't say. */
    val milliamps: Int = 0,
)

/** [losses]: how often a drive vanished lately without being ejected. [others]: names of USB devices that aren't drives. */
data class DriveState(val drives: List<Drive> = emptyList(), val volumes: List<Volume> = emptyList(), val losses: Int = 0, val others: List<String> = emptyList()) {
    fun volume(p: PartitionInfo) = volumes.firstOrNull { it.drive == p.drive && it.partition == p.index }
}

/** Owns the USB connections and every mounted volume for the life of the process. */
object DriveManager {
    /** Android's own driver runs these well over UAS, while bulk-only mode made them drop off the port. */
    private val UAS_FIRST = setOf("0bda:9201")
    private const val IMAGE = "image:"
    private const val ACTION_PERMISSION = "com.nvmefs.app.USB_PERMISSION"

    private class Link(val connection: UsbDeviceConnection?, val disk: Int, val key: String)

    private val _state = MutableStateFlow(DriveState())
    val state: StateFlow<DriveState> = _state
    private val _changes = MutableSharedFlow<Pair<String, String>>(extraBufferCapacity = 64)
    /** Volume key and folder path, whenever another app changes something. */
    val changes: SharedFlow<Pair<String, String>> = _changes

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val mutex = Mutex()
    private lateinit var app: Context
    private val usb get() = app.getSystemService(UsbManager::class.java)
    private val links = ConcurrentHashMap<String, Link>()
    private val firstSeen = HashMap<String, Long>()
    private val lost = ArrayList<Long>()
    /** Drive id to the key of [Link], kept after the drive is gone. */
    private val keys = ConcurrentHashMap<String, String>()
    /** What each drive id stood for, kept after it is gone as well. */
    private val used = ConcurrentHashMap<String, UsbDevice>()
    private val pendingSync = ConcurrentHashMap<Int, Job>()

    @Synchronized
    fun init(context: Context) {
        if (::app.isInitialized) return
        app = context.applicationContext
        ConnectionLog.init(app)
        val receiver = object : BroadcastReceiver() {
            override fun onReceive(c: Context, intent: Intent) {
                val device = IntentCompat.getParcelableExtra(intent, UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
                if (intent.action == UsbManager.ACTION_USB_DEVICE_DETACHED) device?.let { d ->
                    ConnectionLog.add("${d.productName ?: "USB device"} gone (${d.deviceName})")
                    scope.launch { mutex.withLock { noteLoss(d.deviceName); drop(d.deviceName); firstSeen.remove(d.deviceName) }; rescan() }
                } else {
                    if (intent.action == UsbManager.ACTION_USB_DEVICE_ATTACHED) device?.let { d -> ConnectionLog.add("${d.productName ?: "USB device"} appeared (${d.deviceName})") }
                    rescan()
                }
            }
        }
        val filter = IntentFilter(ACTION_PERMISSION).apply {
            addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
            addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
        }
        ContextCompat.registerReceiver(app, receiver, filter, ContextCompat.RECEIVER_NOT_EXPORTED)
        rescan()
    }

    /** Connects every drive Android lets us use. Failed and ejected drives are left alone unless named in [retry]. */
    fun rescan(retry: String? = null) = scope.launch {
        mutex.withLock {
            retry?.let(::drop)
            val (devices, others) = usb.deviceList.values.partition { storageInterface(it) != null }
            _state.update { it.copy(others = others.map { d -> d.productName ?: if (d.deviceClass == UsbConstants.USB_CLASS_HUB) "USB hub" else "Unknown device" }) }
            for (gone in _state.value.drives.map { it.id }.filterNot { it.startsWith(IMAGE) } - devices.map { it.deviceName }.toSet()) drop(gone)
            for (d in devices) {
                val now = _state.value.drives.firstOrNull { it.id == d.deviceName }
                if (now != null && now.status != DriveStatus.NeedsPermission) continue
                if (usb.hasPermission(d)) connect(d) else set(Drive(d.deviceName, DriveStatus.NeedsPermission, d.productName ?: "USB drive"))
            }
        }
    }

    /** A disk that gets too little power often appears and vanishes over and over. */
    private fun noteLoss(id: String) {
        val drive = _state.value.drives.firstOrNull { it.id == id } ?: return
        if (drive.status == DriveStatus.Ejected) return
        val now = SystemClock.elapsedRealtime()
        lost.removeAll { now - it > 90_000 }
        lost += now
        _state.update { it.copy(losses = lost.size) }
    }

    fun requestPermission(id: String) {
        val device = usb.deviceList[id] ?: return
        val intent = Intent(ACTION_PERMISSION).setPackage(app.packageName)
        usb.requestPermission(device, PendingIntent.getBroadcast(app, 0, intent, PendingIntent.FLAG_MUTABLE))
    }

    /** Bulk-only mass storage. UASP enclosures offer this too, as alternate setting 0. */
    private fun storageInterface(d: UsbDevice): UsbInterface? = (0 until d.interfaceCount).map(d::getInterface)
        .firstOrNull { it.interfaceClass == UsbConstants.USB_CLASS_MASS_STORAGE && it.interfaceProtocol == 0x50 }

    /** UAS, the newer way of talking that Android's own driver uses where it is offered. */
    private fun offersUas(d: UsbDevice) = (0 until d.interfaceCount).map(d::getInterface)
        .any { it.interfaceClass == UsbConstants.USB_CLASS_MASS_STORAGE && it.interfaceProtocol == 0x62 }

    private val enclosures get() = app.getSharedPreferences("enclosures", Context.MODE_PRIVATE)
    private fun model(d: UsbDevice) = "%04x:%04x".format(d.vendorId, d.productId)
    private fun easyGoing(d: UsbDevice) = enclosures.getBoolean(model(d) + "-easy", false)
    private fun prefersUas(d: UsbDevice) = offersUas(d) && enclosures.getBoolean(model(d), model(d) in UAS_FIRST)
    private fun preferUas(d: UsbDevice, uas: Boolean) = enclosures.edit().putBoolean(model(d), uas).apply()

    /** The user's choice to go easy on every drive. */
    var gentle: Boolean
        get() = enclosures.getBoolean("gentle", false)
        set(on) {
            // Switching it off also forgets the enclosures that were put in this mode by the app
            enclosures.edit().apply { if (!on) enclosures.all.keys.filter { it.endsWith("-easy") }.forEach(::remove) }.putBoolean("gentle", on).apply()
            Native.setGentle(on)
        }

    private fun set(d: Drive) = _state.update { s ->
        s.copy(drives = if (s.drives.any { it.id == d.id }) s.drives.map { if (it.id == d.id) d else it } else s.drives + d)
    }

    /**
     * Android opens FAT and exFAT drives by itself right after they are plugged in. Taking the
     * drive over in the middle of that could damage it, so let it finish first.
     */
    private suspend fun letAndroidFinish(id: String) {
        val start = firstSeen.getOrPut(id) { SystemClock.elapsedRealtime() }
        val storage = app.getSystemService(StorageManager::class.java)
        while (true) {
            val states = storage.storageVolumes.filter { it.isRemovable && !it.isPrimary }.map { it.state }
            val wait = when {
                Environment.MEDIA_CHECKING in states -> 8000
                Environment.MEDIA_MOUNTED in states -> 3000
                else -> 1500
            }
            if (SystemClock.elapsedRealtime() - start >= wait) return
            delay(150)
        }
    }

    private suspend fun connect(device: UsbDevice) {
        val id = device.deviceName
        val power = (0 until device.configurationCount).maxOfOrNull { device.getConfiguration(it).maxPower } ?: 0
        val waiting = Drive(id, DriveStatus.Connecting, device.productName ?: "USB drive", milliamps = power)
        set(waiting)
        letAndroidFinish(id)
        ConnectionLog.add("Opening ${device.productName} (%04x:%04x, $power mA${if (offersUas(device)) ", offers UAS" else ""})".format(device.vendorId, device.productId))
        val start = SystemClock.elapsedRealtime()
        var reset = false
        // Some enclosures only work well one way, so take turns and remember what worked
        val uasFirst = prefersUas(device)
        for (attempt in 1..6) {
            // Read again each time: after a dropout the same name can stand for a new connection
            val current = usb.deviceList[id] ?: return ConnectionLog.add("It is no longer on the port")
            if (!usb.hasPermission(current)) return set(waiting.copy(status = DriveStatus.NeedsPermission))
            var conn: UsbDeviceConnection? = null
            var disk = 0
            val uas = offersUas(current) && (attempt % 2 == 1) == uasFirst
            // Trouble twice may mean too little power: from then on ask for less at a time
            val easy = gentle || attempt > 2 || easyGoing(current)
            Native.setGentle(easy)
            used[id] = current
            if (easy) { ConnectionLog.add("  Low-power mode, giving the disk time to start"); delay(5000) }
            try {
                val intf = storageInterface(current)!!
                val bulk = (0 until intf.endpointCount).map(intf::getEndpoint).filter { it.type == UsbConstants.USB_ENDPOINT_XFER_BULK }
                val epIn = bulk.first { it.direction == UsbConstants.USB_DIR_IN }
                val epOut = bulk.first { it.direction == UsbConstants.USB_DIR_OUT }
                conn = usb.openDevice(current) ?: throw FsException(FsException.ENODEV, "Android couldn't open the connection to the drive")
                // force = true takes the drive over from Android's own driver
                if (!conn.claimInterface(intf, true)) throw FsException(FsException.EIO, "Android didn't let go of the drive")
                disk = Native.openDisk(conn.fileDescriptor, intf.id, intf.alternateSetting, epIn.address, epOut.address, uas)
                if (easy && !gentle) enclosures.edit().putBoolean(model(current) + "-easy", true).apply()
                val serial = runCatching { current.serialNumber }.getOrNull().orEmpty()
                attach(id, disk, "%04x%04x%08x".format(current.vendorId, current.productId, serial.hashCode()), current.productName, conn)
                if (uas != uasFirst) preferUas(current, uas)
                ConnectionLog.addTrace()
                return ConnectionLog.add("Using ${if (uas) "UAS" else "bulk-only"} mode")
            } catch (e: Exception) {
                links.remove(id)
                if (disk != 0) Native.closeDisk(disk)
                val errno = (e as? FsException)?.errno
                ConnectionLog.addTrace()
                ConnectionLog.add("Try $attempt (${if (uas) "UAS" else "bulk-only"}) failed: ${e.message} ($errno)")
                val dropped = errno == FsException.ENODEV || errno == FsException.EBADF
                val stuck = errno in setOf(FsException.EIO, FsException.ETIMEDOUT, FsException.EHOSTDOWN, FsException.ENOMEDIUM)
                val otherWay = offersUas(current) && attempt == 1
                val again = attempt < 6 && SystemClock.elapsedRealtime() - start < 120_000 && (dropped || otherWay || stuck && !reset)
                if (again && stuck && !otherWay) { reset = true; conn?.let { Native.resetPort(it.fileDescriptor) } }
                conn?.close()
                if (!again) return set(waiting.copy(status = DriveStatus.Failed, error = if (dropped)
                    "The USB connection breaks off each time the app starts reading. Try another cable or turn the plug around."
                    else e.message ?: "Couldn't open the drive."))
                delay(2000)
            }
        }
    }

    /**
     * After a dropout: connects the same drive again and returns [p] as it is now, or null if the
     * drive doesn't come back within a minute.
     */
    suspend fun revive(p: PartitionInfo): PartitionInfo? {
        val key = keys[p.drive] ?: return null
        ConnectionLog.add("Connection lost, waiting for the drive")
        val stale = state.value.drives.any { p in it.partitions }
        val again = state.value.losses >= 2
        // Still plugged in, or gone more than once: the way it was used is what broke down, so start
        // with the other one. Gone once may just be the user pulling the plug.
        if (stale || again) used[p.drive]?.let {
            if (offersUas(it)) preferUas(it, !prefersUas(it))
            if (again) enclosures.edit().putBoolean(model(it) + "-easy", true).apply()
        }
        rescan(p.drive.takeIf { stale }).join()
        return withTimeoutOrNull(60_000) {
            state.mapNotNull { s -> s.drives.firstOrNull { it.status == DriveStatus.Ready && keys[it.id] == key }?.partitions?.getOrNull(p.index) }.first()
        }
    }

    private fun attach(id: String, disk: Int, driveKey: String, name: String?, conn: UsbDeviceConnection?) {
        val lines = String(Native.describeDisk(disk)).split('\n')
        val (model, size, hardDisk) = lines[0].split('\t')
        val key = if (links.values.any { it.key == driveKey }) driveKey + id.hashCode().toUInt().toString(16) else driveKey
        links[id] = Link(conn, disk, key)
        keys[id] = key
        val kinds = lines.drop(1).joinToString { l -> l.split('\t').let { "${VolumeKind.entries[it[1].toInt()].title} ${sizeText(it[0].toLong())}" } }
        ConnectionLog.add("Connected: $model, ${sizeText(size.toLong())}, ${lines.size - 1} partitions: $kinds")
        set(Drive(id, DriveStatus.Ready, model.ifBlank { name ?: "USB drive" }, size.toLong(), hardDisk == "1",
            lines.drop(1).mapIndexed { i, l ->
                val f = l.split('\t')
                PartitionInfo(id, i, f[0].toLong(), VolumeKind.entries[f[1].toInt()], f[2])
            }))
        if (conn == null || !gentle && usb.deviceList[id]?.let(::easyGoing) != true) peek(id)  // a weak disk only moves when it has to
    }

    /** For the debug build, which can show a disk image in place of a USB drive. */
    internal fun attachImage(name: String, open: () -> Int) = scope.launch {
        mutex.withLock {
            drop(IMAGE + name)
            attach(IMAGE + name, open(), "image" + name.hashCode().toUInt().toString(16), name, null)
        }
    }

    /** Reads names and free space for the home screen, one partition at a time so that taps get in between. */
    private fun peek(id: String) = scope.launch {
        val partitions = _state.value.drives.firstOrNull { it.id == id }?.partitions.orEmpty()
        for (p in partitions.filter { it.kind.supported && it.kind != VolumeKind.BitLocker }) mutex.withLock {
            val link = links[id] ?: return@launch
            if (_state.value.volume(p) != null) return@withLock
            runCatching {
                val handle = Native.mount(link.disk, p.index, Native.KEY_NONE, ByteArray(0), true)
                val v = try { readInfo(handle, link.key, id, p.index) } finally { Native.unmount(handle) }
                val found = p.copy(peek = Peek(v.type, v.label, v.total, v.free))
                _state.update { s ->
                    s.copy(drives = s.drives.map { d -> if (d.id != id) d else d.copy(partitions = d.partitions.map { if (it.index == p.index) found else it }) })
                }
            }
        }
    }

    private fun link(p: PartitionInfo) = links[p.drive] ?: throw FsException(FsException.ENODEV)

    fun protectors(p: PartitionInfo): List<Protector> =
        String(Native.protectors(link(p).disk, p.index)).lines().filter { it.isNotEmpty() }.map {
            val (type, id) = it.split('\t')
            Protector(type.toInt(), id)
        }

    /** Blocking; throws [FsException]. */
    suspend fun mount(p: PartitionInfo, keyType: Int, secret: ByteArray, readOnly: Boolean): Volume = mutex.withLock {
        _state.value.volume(p)?.let { return it }
        val link = link(p)
        val what = "${p.kind.title} partition ${p.index + 1}"
        val volume = try { readInfo(Native.mount(link.disk, p.index, keyType, secret, readOnly), link.key, p.drive, p.index) } catch (e: FsException) {
            ConnectionLog.add("Could not open $what: ${e.message} (${e.errno})")
            ConnectionLog.addTrace()
            throw e
        }
        ConnectionLog.add("Opened $what as ${volume.type}${if (volume.readOnly) ", read-only" else ""}")
        _state.update { it.copy(volumes = it.volumes + volume) }
        MountService.start(app)
        rootsChanged()
        volume
    }

    private fun readInfo(handle: Int, driveKey: String, drive: String, partition: Int): Volume {
        val f = String(Native.volumeInfo(handle)).split('\t', limit = 6)
        return Volume(handle, "$driveKey-$partition", drive, partition, f[5].ifBlank { "Drive ${partition + 1}" }, f[4],
            f[0].toLong(), f[1].toLong(), f[2] == "1", f[3].toInt())
    }

    fun refreshFreeSpace(handle: Int) {
        val v = _state.value.volumes.firstOrNull { it.handle == handle } ?: return
        val fresh = runCatching { readInfo(handle, v.key.substringBeforeLast('-'), v.drive, v.partition) }.getOrNull() ?: return
        _state.update { s -> s.copy(volumes = s.volumes.map { if (it.handle == handle) fresh else it }) }
    }

    fun volume(key: String): Volume? = _state.value.volumes.firstOrNull { it.key == key }

    /** Another app changed [dir]. Saves everything to the drive shortly after the last change. */
    fun changed(v: Volume, dir: String) {
        _changes.tryEmit(v.key to dir)
        refreshFreeSpace(v.handle)
        pendingSync.put(v.handle, scope.launch { delay(1000); runCatching { Native.sync(v.handle) } })?.cancel()
    }

    /** Any USB device but a hub, working or not. */
    fun somethingConnected() = usb.deviceList.values.any { it.deviceClass != UsbConstants.USB_CLASS_HUB }

    /** Finishes all writes and lets go of the drive so it can be unplugged. */
    suspend fun eject(id: String) = mutex.withLock {
        val drive = _state.value.drives.firstOrNull { it.id == id } ?: return@withLock
        var failure: Exception? = null
        for (v in _state.value.volumes.filter { it.drive == id }) try { Native.unmount(v.handle) } catch (e: Exception) { failure = e }
        links[id]?.let { Native.park(it.disk) }
        close(id)
        set(failure?.let { Drive(id, DriveStatus.Failed, drive.model, error = "Some changes may not be saved: ${it.message}") }
            ?: Drive(id, DriveStatus.Ejected, drive.model, hardDisk = drive.hardDisk))
    }

    suspend fun ejectAll() { for (d in _state.value.drives) if (d.status == DriveStatus.Ready) eject(d.id) }

    /** Lets go of a drive; its volumes disappear. */
    private fun close(id: String) {
        links.remove(id)?.let { Native.closeDisk(it.disk); it.connection?.close() }
        _state.update { s -> s.copy(volumes = s.volumes.filter { it.drive != id }) }
        if (_state.value.volumes.isEmpty()) MountService.stop(app)
        rootsChanged()
    }

    private fun drop(id: String) {
        close(id)
        _state.update { s -> s.copy(drives = s.drives.filter { it.id != id }) }
    }

    private fun rootsChanged() =
        app.contentResolver.notifyChange(DocumentsContract.buildRootsUri(DriveDocumentsProvider.AUTHORITY), null)
}
