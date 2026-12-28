package com.remotejsfx.dsp

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbAccessory
import android.hardware.usb.UsbManager
import android.net.wifi.WifiManager
import android.os.Build
import android.os.IBinder
import android.os.ParcelFileDescriptor
import android.os.PowerManager
import android.os.Process
import android.util.Log
import androidx.core.app.NotificationCompat
import java.io.FileInputStream
import java.io.FileOutputStream
import java.net.Socket

class DspForegroundService : Service() {

    companion object {
        init {
            System.loadLibrary("remotejsfx_dsp")
        }
        private const val TAG = "RemoteJSFX-AOA"
        private const val CHANNEL_ID = "remotejsfx_dsp_channel"
        private const val NOTIF_ID = 1001
        private const val ACTION_USB_PERMISSION = "com.remotejsfx.dsp.USB_PERMISSION"
        private const val DSP_PORT = 19876

        @Volatile
        private var serverThread: Thread? = null

        @Volatile
        var aoaConnected: Boolean = false
    }

    external fun startDspServer(port: Int, cacheDir: String)
    external fun stopDspServer()

    @Volatile
    private var aoaRunning = false
    private var aoaManualStop = false
    private var aoaPfd: ParcelFileDescriptor? = null
    private var aoaLocalSock: Socket? = null
    private var aoaThread: Thread? = null
    private var receiverRegistered = false
    private var wakeLock: PowerManager.WakeLock? = null
    private var wifiLock: WifiManager.WifiLock? = null

    private val usbReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            when (intent.action) {
                ACTION_USB_PERMISSION -> {
                    val granted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)
                    val acc = getAccessoryExtra(intent)
                    if (granted && acc != null) {
                        Log.i(TAG, "USB accessory permission granted")
                        startAoaBridge(acc)
                    } else {
                        Log.w(TAG, "USB accessory permission denied")
                    }
                }
                UsbManager.ACTION_USB_ACCESSORY_DETACHED -> {
                    Log.i(TAG, "USB accessory detached")
                    stopAoaBridge()
                }
            }
        }
    }

    @Suppress("DEPRECATION")
    private fun getAccessoryExtra(intent: Intent): UsbAccessory? {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            intent.getParcelableExtra(UsbManager.EXTRA_ACCESSORY, UsbAccessory::class.java)
        } else {
            intent.getParcelableExtra(UsbManager.EXTRA_ACCESSORY)
        }
    }

    override fun onCreate() {
        super.onCreate()
        createNotificationChannel()
        val notif: Notification = NotificationCompat.Builder(this, CHANNEL_ID)
            .setContentTitle("RemoteJSFX v6.4.7 DSP Running")
            .setContentText("USB AOA / TCP 19876 Ready")
            .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
            .setOngoing(true)
            .build()
        try {
            startForeground(NOTIF_ID, notif)
        } catch (_: Throwable) {
            stopSelf()
            return
        }

        try {
            val pm = getSystemService(Context.POWER_SERVICE) as? PowerManager
            wakeLock = pm?.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "RemoteJSFX::DspWakeLock")?.apply {
                setReferenceCounted(false)
                acquire()
            }
        } catch (t: Throwable) {
            Log.w(TAG, "WakeLock acquire failed", t)
        }
        try {
            val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
            @Suppress("DEPRECATION")
            val lockMode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                WifiManager.WIFI_MODE_FULL_LOW_LATENCY
            } else {
                WifiManager.WIFI_MODE_FULL_HIGH_PERF
            }
            wifiLock = wm?.createWifiLock(lockMode, "RemoteJSFX::DspWifiLock")?.apply {
                setReferenceCounted(false)
                acquire()
            }
        } catch (t: Throwable) {
            Log.w(TAG, "WifiLock acquire failed", t)
        }

        val filter = IntentFilter().apply {
            addAction(ACTION_USB_PERMISSION)
            addAction(UsbManager.ACTION_USB_ACCESSORY_DETACHED)
        }
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                registerReceiver(usbReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
            } else {
                registerReceiver(usbReceiver, filter)
            }
            receiverRegistered = true
        } catch (t: Throwable) {
            Log.e(TAG, "registerReceiver failed", t)
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        synchronized(DspForegroundService::class.java) {
            val current = serverThread
            if (current == null || !current.isAlive) {
                val cachePath = cacheDir.absolutePath
                serverThread = Thread({
                    try {
                        startDspServer(DSP_PORT, cachePath)
                    } catch (_: Throwable) {
                    }
                }, "RemoteJSFX-Server").apply { start() }
            }
        }

        val accFromIntent = intent?.let { getAccessoryExtra(it) }
        tryAttachAoa(accFromIntent)
        return START_STICKY
    }

    private fun tryAttachAoa(hint: UsbAccessory?) {
        val mgr = getSystemService(Context.USB_SERVICE) as? UsbManager ?: return
        val acc = hint ?: mgr.accessoryList?.firstOrNull() ?: return
        if (aoaRunning) return

        if (mgr.hasPermission(acc)) {
            startAoaBridge(acc)
        } else {
            val permIntent = Intent(ACTION_USB_PERMISSION).setPackage(packageName)
            val piFlags = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                PendingIntent.FLAG_MUTABLE
            } else {
                0
            }
            val pi = PendingIntent.getBroadcast(this, 0, permIntent, piFlags)
            try {
                mgr.requestPermission(acc, pi)
            } catch (t: Throwable) {
                Log.e(TAG, "requestPermission failed", t)
            }
        }
    }

    private fun startAoaBridge(acc: UsbAccessory) {
        stopAoaBridge()
        val mgr = getSystemService(Context.USB_SERVICE) as? UsbManager ?: return
        val pfd = try {
            mgr.openAccessory(acc)
        } catch (t: Throwable) {
            Log.e(TAG, "openAccessory failed", t)
            null
        } ?: return

        aoaPfd = pfd
        aoaManualStop = false
        aoaRunning = true
        aoaThread = Thread({
            var localSock: Socket? = null
            try {
                // Wait briefly for local dsp_server to bind port 19876
                var connected = false
                for (i in 0 until 20) {
                    if (!aoaRunning) break
                    try {
                        localSock = Socket("127.0.0.1", DSP_PORT).apply {
                            tcpNoDelay = true
                            receiveBufferSize = 1024 * 1024
                            sendBufferSize = 1024 * 1024
                        }
                        connected = true
                        break
                    } catch (_: Throwable) {
                        Thread.sleep(100)
                    }
                }
                if (!connected || localSock == null) {
                    Log.e(TAG, "Failed to connect local DSP server on 127.0.0.1:$DSP_PORT")
                    return@Thread
                }
                aoaLocalSock = localSock
                aoaConnected = true
                Log.i(TAG, "AOA <-> 127.0.0.1:$DSP_PORT bridge ACTIVE")

                val usbIn = FileInputStream(pfd.fileDescriptor)
                val usbOut = FileOutputStream(pfd.fileDescriptor)
                val tcpIn = localSock.getInputStream()
                val tcpOut = localSock.getOutputStream()

                val txThread = Thread({
                    try { Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO) } catch (_: Throwable) {}
                    val buf = ByteArray(65536)
                    try {
                        while (aoaRunning) {
                            val n = tcpIn.read(buf)
                            if (n <= 0) break
                            usbOut.write(buf, 0, n)
                        }
                    } catch (_: Throwable) {
                    } finally {
                        aoaRunning = false
                    }
                }, "RemoteJSFX-AOA-Out")
                txThread.priority = Thread.MAX_PRIORITY
                txThread.start()

                try { Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO) } catch (_: Throwable) {}
                val rxBuf = ByteArray(65536)
                try {
                    while (aoaRunning) {
                        val n = usbIn.read(rxBuf)
                        if (n <= 0) break
                        tcpOut.write(rxBuf, 0, n)
                    }
                } catch (_: Throwable) {
                } finally {
                    aoaRunning = false
                }

                try {
                    txThread.join(500)
                } catch (_: Throwable) {
                }
            } catch (t: Throwable) {
                Log.e(TAG, "AOA bridge error", t)
            } finally {
                aoaConnected = false
                aoaRunning = false
                try { localSock?.close() } catch (_: Throwable) {}
                try { pfd.close() } catch (_: Throwable) {}
                aoaLocalSock = null
                aoaPfd = null
                Log.i(TAG, "AOA bridge stopped")
                // v8.0 (#10): Auto-rebuild stale AOA stream after abnormal disconnect without manual switch toggle
                if (!aoaManualStop) {
                    android.os.Handler(android.os.Looper.getMainLooper()).postDelayed({
                        if (!aoaRunning && !aoaManualStop) {
                            Log.i(TAG, "Auto-retrying AOA attach after abnormal disconnect")
                            tryAttachAoa(null)
                        }
                    }, 1500L)
                }
            }
        }, "RemoteJSFX-AOA-In").apply {
            priority = Thread.MAX_PRIORITY
            start()
        }
    }

    private fun stopAoaBridge() {
        aoaManualStop = true
        aoaRunning = false
        aoaConnected = false
        try { aoaLocalSock?.close() } catch (_: Throwable) {}
        try { aoaPfd?.close() } catch (_: Throwable) {}
        aoaLocalSock = null
        aoaPfd = null
        try { aoaThread?.join(300) } catch (_: Throwable) {}
        aoaThread = null
    }

    override fun onDestroy() {
        stopAoaBridge()
        try {
            wakeLock?.let { if (it.isHeld) it.release() }
        } catch (_: Throwable) {}
        wakeLock = null
        try {
            wifiLock?.let { if (it.isHeld) it.release() }
        } catch (_: Throwable) {}
        wifiLock = null
        if (receiverRegistered) {
            try { unregisterReceiver(usbReceiver) } catch (_: Throwable) {}
            receiverRegistered = false
        }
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
