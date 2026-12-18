package com.remotejsfx.dsp

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.content.ComponentCallbacks2
import android.content.Context
import android.content.Intent
import android.graphics.Color
import android.graphics.Typeface
import android.hardware.usb.UsbAccessory
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import java.util.Locale
import kotlin.math.max

class MainActivity : AppCompatActivity() {

    companion object {
        init {
            System.loadLibrary("remotejsfx_dsp")
        }
        private const val PREFS_NAME = "remotejsfx_blackbox"
        private const val KEY_CLEAN_EXIT = "clean_exit"
    }

    external fun getDspStats(): DoubleArray
    external fun updateSystemTelemetry(
        thermalHeadroom: Float,
        memPressure: Int,
        prevCrash: Int,
        exitReason: Int,
        deviceId: String
    )

    private val handler = Handler(Looper.getMainLooper())
    private lateinit var statusView: TextView
    private lateinit var statsView: TextView
    private var memPressureLevel = 0
    private var prevCrashDetected = 0
    private var lastExitReasonCode = 0
    private var thermalTick = 0
    private var currentThermal = 0.0f
    private var sustainedActive = false
    private var lastBtnClickMs = 0L

    private val pollRunnable = object : Runnable {
        override fun run() {
            val stats = getDspStats()
            if (stats.size >= 9) {
                val running = stats[0] > 0.5
                val connected = stats[1] > 0.5
                val aoaActive = DspForegroundService.aoaConnected
                val cpuLoad = stats[2]
                val headroom = max(0.0, 100.0 - cpuLoad)
                val latencyMs = stats[3]
                val instances = stats[4].toInt()
                val packets = stats[5].toLong()
                val bigCores = stats[6].toInt()
                val littleCores = stats[7].toInt()
                val wantSustained = stats[8] > 0.5

                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N && wantSustained != sustainedActive) {
                    sustainedActive = wantSustained
                    try {
                        window.setSustainedPerformanceMode(sustainedActive)
                    } catch (_: Throwable) {
                    }
                }

                statusView.text = when {
                    !running -> "状态：服务未启动"
                    connected && aoaActive -> "状态：已连接电脑 (v6.1 USB AOA 直连)"
                    connected -> "状态：已连接电脑 (v6.1 多路复用)"
                    else -> "状态：等待电脑连接 (USB / AOA / 局域网 19876)"
                }
                statusView.setTextColor(
                    when {
                        connected -> Color.parseColor("#4CAF50")
                        running -> Color.parseColor("#FFC107")
                        else -> Color.parseColor("#B0BEC5")
                    }
                )

                statsView.text = String.format(
                    Locale.US,
                    "DSP 平均占用:  %.1f %%\n" +
                    "剩余可用算力:  %.1f %%\n" +
                    "单块处理耗时:  %.2f ms\n" +
                    "大核 / 小核:   %d 大 / %d 小\n" +
                    "热量余量指数:  %.2f\n" +
                    "持续性能模式:  %s\n" +
                    "活跃 JSFX 数:  %d\n" +
                    "已处理音频块:  %d",
                    cpuLoad, headroom, latencyMs,
                    bigCores, littleCores, currentThermal,
                    if (sustainedActive) "已开启" else "待机",
                    instances, packets
                )
            }

            if (++thermalTick >= 6) {
                thermalTick = 0
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    try {
                        val pm = getSystemService(Context.POWER_SERVICE) as PowerManager
                        val t = pm.getThermalHeadroom(3)
                        currentThermal = if (t.isNaN() || t.isInfinite()) 0.0f else t
                    } catch (_: Throwable) {
                    }
                }
                updateSystemTelemetry(
                    currentThermal,
                    memPressureLevel,
                    prevCrashDetected,
                    lastExitReasonCode,
                    Build.MODEL ?: "Android"
                )
            }

            handler.postDelayed(this, 500)
        }
    }

    @Suppress("DEPRECATION")
    private fun handleAccessoryIntent(intent: Intent?) {
        if (intent?.action != UsbManager.ACTION_USB_ACCESSORY_ATTACHED) return
        val acc: UsbAccessory? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            intent.getParcelableExtra(UsbManager.EXTRA_ACCESSORY, UsbAccessory::class.java)
        } else {
            intent.getParcelableExtra(UsbManager.EXTRA_ACCESSORY)
        }
        startDspSvc(acc)
    }

    private fun startDspSvc(acc: UsbAccessory? = null) {
        try {
            val svcIntent = Intent(this@MainActivity, DspForegroundService::class.java).apply {
                if (acc != null) putExtra(UsbManager.EXTRA_ACCESSORY, acc)
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                startForegroundService(svcIntent)
            } else {
                startService(svcIntent)
            }
        } catch (_: Throwable) {
            if (::statusView.isInitialized) {
                statusView.text = "状态：启动失败，请稍后重试"
            }
        }
    }

    private fun checkBlackBoxExitInfo() {
        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val wasClean = prefs.getBoolean(KEY_CLEAN_EXIT, true)
        prefs.edit().putBoolean(KEY_CLEAN_EXIT, false).apply()

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            try {
                val am = getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
                val list = am.getHistoricalProcessExitReasons(packageName, 0, 1)
                if (list.isNotEmpty()) {
                    val info = list[0]
                    lastExitReasonCode = info.reason
                    if (info.reason == ApplicationExitInfo.REASON_LOW_MEMORY ||
                        info.reason == ApplicationExitInfo.REASON_CRASH ||
                        info.reason == ApplicationExitInfo.REASON_CRASH_NATIVE
                    ) {
                        prevCrashDetected = 1
                    }
                }
            } catch (_: Throwable) {
            }
        } else if (!wasClean) {
            prevCrashDetected = 1
        }
        updateSystemTelemetry(currentThermal, memPressureLevel, prevCrashDetected, lastExitReasonCode, Build.MODEL ?: "Android")
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        memPressureLevel = when {
            level >= ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL -> 2
            level >= ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW -> 1
            else -> 0
        }
        updateSystemTelemetry(currentThermal, memPressureLevel, prevCrashDetected, lastExitReasonCode, Build.MODEL ?: "Android")
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        checkBlackBoxExitInfo()

        val layout = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.parseColor("#12151A"))
            setPadding(48, 64, 48, 48)
        }

        val title = TextView(this).apply {
            text = "RemoteJSFX v6.1 外部 DSP 处理器"
            textSize = 20f
            setTypeface(null, Typeface.BOLD)
            setTextColor(Color.WHITE)
            setPadding(0, 0, 0, 24)
        }

        statusView = TextView(this).apply {
            text = "状态：服务未启动"
            textSize = 15f
            setTextColor(Color.parseColor("#B0BEC5"))
            setPadding(0, 0, 0, 32)
        }

        statsView = TextView(this).apply {
            text = "等待服务启动..."
            textSize = 16f
            typeface = Typeface.MONOSPACE
            setTextColor(Color.parseColor("#E0E6ED"))
            setBackgroundColor(Color.parseColor("#1E232B"))
            setPadding(36, 36, 36, 36)
        }

        val btnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 40, 0, 0)
        }

        val startBtn = Button(this).apply {
            text = "启动 DSP 服务"
            setOnClickListener {
                val now = System.currentTimeMillis()
                if (now - lastBtnClickMs < 600L) return@setOnClickListener
                lastBtnClickMs = now
                statusView.text = "状态：正在启动 DSP 服务..."
                startDspSvc(null)
            }
        }

        val stopBtn = Button(this).apply {
            text = "停止服务"
            setOnClickListener {
                val now = System.currentTimeMillis()
                if (now - lastBtnClickMs < 600L) return@setOnClickListener
                lastBtnClickMs = now
                statusView.text = "状态：正在停止 DSP 服务..."
                try {
                    getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_CLEAN_EXIT, true).apply()
                    stopService(Intent(this@MainActivity, DspForegroundService::class.java))
                } catch (_: Throwable) {
                }
            }
        }

        btnRow.addView(startBtn)
        btnRow.addView(stopBtn)

        layout.addView(title)
        layout.addView(statusView)
        layout.addView(statsView)
        layout.addView(btnRow)
        setContentView(layout)

        handleAccessoryIntent(intent)
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        handleAccessoryIntent(intent)
    }

    override fun onResume() {
        super.onResume()
        handler.post(pollRunnable)
    }

    override fun onPause() {
        super.onPause()
        handler.removeCallbacks(pollRunnable)
    }

    override fun onDestroy() {
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_CLEAN_EXIT, true).apply()
        super.onDestroy()
    }
}
