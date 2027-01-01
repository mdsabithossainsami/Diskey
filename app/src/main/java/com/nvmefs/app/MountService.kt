package com.nvmefs.app

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import androidx.core.app.NotificationCompat
import androidx.core.app.ServiceCompat
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch

/** Keeps the process alive while a drive is open, so another app can finish saving to it. */
class MountService : Service() {
    override fun onBind(intent: Intent?) = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_EJECT) {
            CoroutineScope(Dispatchers.IO).launch { DriveManager.ejectAll() }
            return START_NOT_STICKY
        }
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(NotificationChannel(CHANNEL, "Connected drive", NotificationManager.IMPORTANCE_LOW))
        val open = PendingIntent.getActivity(this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE)
        val eject = PendingIntent.getService(this, 1, Intent(this, MountService::class.java).setAction(ACTION_EJECT), PendingIntent.FLAG_IMMUTABLE)
        val n: Notification = NotificationCompat.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_drive)
            .setContentTitle("Drive is open")
            .setContentText("Eject before unplugging")
            .setContentIntent(open)
            .setOngoing(true)
            .addAction(0, "Eject", eject)
            .build()
        ServiceCompat.startForeground(this, 1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE)
        return START_NOT_STICKY
    }

    companion object {
        private const val CHANNEL = "drive"
        private const val ACTION_EJECT = "eject"
        fun start(c: Context) { runCatching { c.startForegroundService(Intent(c, MountService::class.java)) } }
        fun stop(c: Context) { c.stopService(Intent(c, MountService::class.java)) }
    }
}
