package com.remotejsfx.dsp

import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import androidx.core.app.NotificationCompat

class DspForegroundService : Service() {

    private var wakeLock: PowerManager.WakeLock? = null
    private var serverThread: Thread? = null

    companion object {
        init {
            System.loadLibrary("remotejsfx_dsp")
        }
    }

    external fun startDspServer(port: Int, cacheDir: String)
    external fun stopDspServer()

    override fun onCreate() {
        super.onCreate()
        createNotificationChannel()
        val notification = NotificationCompat.Builder(this, "remotejsfx_channel")
            .setContentTitle("RemoteJSFX DSP 运行中")
            .setContentText("正在监听端口 19876 等待电脑端音频")
            .setSmallIcon(android.R.drawable.ic_media_play)
            .build()
        startForeground(1, notification)

        val pm = getSystemService(Context.POWER_SERVICE) as PowerManager
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "RemoteJSFX::DspLock")
        wakeLock?.acquire(6 * 60 * 60 * 1000L)

        val dir = cacheDir.absolutePath
        serverThread = Thread {
            startDspServer(19876, dir)
        }.apply {
            priority = Thread.MAX_PRIORITY
            start()
        }
    }

    override fun onDestroy() {
        stopDspServer()
        wakeLock?.let { if (it.isHeld) it.release() }
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private fun createNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val channel = NotificationChannel(
                "remotejsfx_channel",
                "RemoteJSFX DSP Service",
                NotificationManager.IMPORTANCE_LOW
            )
            getSystemService(NotificationManager::class.java)?.createNotificationChannel(channel)
        }
    }
}
