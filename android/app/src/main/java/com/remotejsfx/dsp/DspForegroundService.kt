package com.remotejsfx.dsp

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Intent
import android.os.Build
import android.os.IBinder
import androidx.core.app.NotificationCompat

class DspForegroundService : Service() {

    companion object {
        init {
            System.loadLibrary("remotejsfx_dsp")
        }
        private const val CHANNEL_ID = "remotejsfx_dsp_channel"
        private const val NOTIF_ID = 1001
        @Volatile
        private var serverThread: Thread? = null
    }

    external fun startDspServer(port: Int, cacheDir: String)
    external fun stopDspServer()

    override fun onCreate() {
        super.onCreate()
        createNotificationChannel()
        val notif: Notification = NotificationCompat.Builder(this, CHANNEL_ID)
            .setContentTitle("RemoteJSFX v5 DSP Running")
            .setContentText("Listening on USB port 19876")
            .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
            .setOngoing(true)
            .build()
        try {
            startForeground(NOTIF_ID, notif)
        } catch (_: Throwable) {
            stopSelf()
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        synchronized(DspForegroundService::class.java) {
            val current = serverThread
            if (current == null || !current.isAlive) {
                val cachePath = cacheDir.absolutePath
                serverThread = Thread({
                    try {
                        startDspServer(19876, cachePath)
                    } catch (_: Throwable) {
                    }
                }, "RemoteJSFX-Server").apply { start() }
            }
        }
        return START_STICKY
    }

    override fun onDestroy() {
        Thread({
            try {
                stopDspServer()
            } catch (_: Throwable) {
            }
        }, "RemoteJSFX-Stop").start()
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private fun createNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val chan = NotificationChannel(
                CHANNEL_ID,
                "RemoteJSFX DSP Service",
                NotificationManager.IMPORTANCE_LOW
            )
            val nm = getSystemService(NotificationManager::class.java)
            nm.createNotificationChannel(chan)
        }
    }
}
