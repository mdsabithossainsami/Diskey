package com.nvmefs.app

import android.content.Context
import android.util.Log
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import java.io.File
import java.time.LocalDate
import java.time.LocalTime
import java.time.temporal.ChronoUnit

/** What happened on the USB port, for finding out why a drive won't open. The phone's only port is taken by the drive then. */
object ConnectionLog {
    private val _lines = MutableStateFlow(emptyList<String>())
    val lines: StateFlow<List<String>> = _lines
    private var file: File? = null

    /** Carries on with the last log: a fault is often looked up after the app was closed. */
    @Synchronized
    fun init(context: Context) {
        file = context.getExternalFilesDir(null)?.let { File(it, "connection-log.txt") }
        _lines.value = runCatching { file?.readLines() }.getOrNull().orEmpty().takeLast(250)
        add("App started, ${LocalDate.now()}")
    }

    @Synchronized
    fun add(text: String) {
        Log.i("NvmeDrive", text)
        _lines.value = (_lines.value + "${LocalTime.now().truncatedTo(ChronoUnit.SECONDS)}  $text").takeLast(300)
        runCatching { file?.writeText(_lines.value.joinToString("\n")) }
    }

    fun addTrace() = String(Native.takeTrace()).lines().filter { it.isNotEmpty() }.forEach { add("  $it") }
}
