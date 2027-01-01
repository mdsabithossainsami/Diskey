package com.nvmefs.app

import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import android.os.SystemClock
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.flow
import kotlin.math.abs

/**
 * [watts] is what the whole phone takes from its battery, a connected drive included. Android doesn't
 * tell apps what goes out of the USB port, so [drive] is the rise since before the drive was plugged in.
 */
data class Power(val watts: Double, val volts: Double, val milliamps: Int, val percent: Int, val charging: Boolean, val drive: Double?, val peak: Double?)

object PowerMeter {
    private const val WINDOW = 5
    private val recent = ArrayDeque<Double>()
    private var without: Double? = null
    private var withoutAt = 0L
    private var highest: Double? = null

    /** Measures once a second while someone is watching. */
    fun watch(context: Context, driveConnected: () -> Boolean): Flow<Power> = flow {
        val battery = context.getSystemService(BatteryManager::class.java)
        var connected: Boolean? = null
        while (true) {
            read(context, battery)?.let { p ->
                val now = driveConnected()
                if (now != connected) { recent.clear(); if (!now) highest = null; connected = now }
                recent += p.watts
                if (recent.size > WINDOW) recent.removeFirst()
                emit(p.with(now, SystemClock.elapsedRealtime()))
            }
            delay(1000)
        }
    }

    private fun Power.with(connected: Boolean, time: Long): Power {
        val average = recent.average()
        if (charging) { without = null; return this }
        if (!connected) {
            if (recent.size == WINDOW) { without = average; withoutAt = time }
            return this
        }
        // Brightness and other apps change with time, so an old comparison is worth nothing
        val base = without?.takeIf { time - withoutAt < 15 * 60_000 } ?: return this
        val drive = (average - base).coerceAtLeast(0.0)
        highest = maxOf(highest ?: 0.0, drive)
        return copy(drive = drive, peak = highest)
    }

    private fun read(context: Context, battery: BatteryManager): Power? {
        val status = context.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED)) ?: return null
        val raw = battery.getLongProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)
        if (raw == 0L || raw == Long.MIN_VALUE || raw == Int.MIN_VALUE.toLong()) return null
        val milliamps = milliamps(raw)
        val volts = status.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0) / 1000.0
        val percent = status.getIntExtra(BatteryManager.EXTRA_LEVEL, 0) * 100 / status.getIntExtra(BatteryManager.EXTRA_SCALE, 100).coerceAtLeast(1)
        return Power(milliamps / 1000.0 * volts, volts, milliamps, percent, status.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) != 0, null, null)
    }

    /** Android asks for microamps, but many Samsung phones answer in milliamps. No phone with its screen on runs on 20 mA. */
    internal fun milliamps(raw: Long) = abs(if (abs(raw) >= 20_000) raw / 1000 else raw).toInt()
}
