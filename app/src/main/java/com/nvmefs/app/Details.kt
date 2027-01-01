package com.nvmefs.app

/** What a volume is filled with. The order is that of the bar and its colours. */
enum class Kind(val title: String) {
    Video("Videos"), Image("Images"), Audio("Audio"), Document("Documents"), App("APK and EXE files"), Archive("ZIP and archives"), Other("Other files");

    companion object {
        private val byExtension = HashMap<String, Kind>().apply {
            fun add(kind: Kind, names: String) = names.split(' ').forEach { put(it, kind) }
            add(Video, "mp4 mkv avi mov wmv flv webm m4v 3gp 3g2 mpg mpeg ts m2ts mts vob ogv rmvb rm divx asf")
            add(Image, "jpg jpeg png gif bmp webp heic heif avif tif tiff svg ico raw dng cr2 cr3 nef arw orf rw2 psd ai jfif")
            add(Audio, "mp3 m4a aac flac wav ogg oga opus wma amr mid midi aiff ape m4b")
            add(Document, "pdf doc docx docm dot dotx xls xlsx xlsm xlsb csv ppt pptx pps ppsx odt ods odp rtf txt md epub mobi azw3 djvu xps tex html htm xml json log srt")
            add(App, "apk apks xapk apkm aab exe msi msix appx dmg deb rpm")
            add(Archive, "zip rar 7z tar gz tgz bz2 xz zst cab iso img vhd vhdx wim jar obb")
        }
        fun of(e: Entry) = byExtension[e.extension] ?: Other
    }
}

/** Bytes and number of files per [Kind]. */
data class Details(val volume: Volume, val bytes: List<Long> = List(Kind.entries.size) { 0 }, val files: List<Int> = List(Kind.entries.size) { 0 }, val counting: Boolean = true) {
    /** Used, but in no file the app can see. */
    val rest get() = (volume.total - volume.free - bytes.sum()).coerceAtLeast(0)
}

/** 1 GB is 1024 MB here, as in Windows and in Samsung's own settings. Android's Formatter counts in thousands. */
fun sizeText(bytes: Long): String {
    var n = bytes.toDouble()
    var unit = 0
    while (n >= 999.5 && unit < 4) { n /= 1024; unit++ }
    return (if (unit == 0 || n >= 99.95) "%.0f" else "%.1f").format(n) + " " + listOf("B", "KB", "MB", "GB", "TB")[unit]
}
