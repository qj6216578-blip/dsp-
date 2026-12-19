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
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import android.view.Gravity
import android.view.View
import android.view.WindowManager
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import java.util.Locale
import kotlin.math.max
import kotlin.math.min

class MainActivity : AppCompatActivity() {

    companion object {
        init {
            System.loadLibrary("remotejsfx_dsp")
        }
        private const val PREFS_NAME = "remotejsfx_blackbox"
        private const val KEY_CLEAN_EXIT = "clean_exit"
    }

    external fun getDspStats(): DoubleArray
    external fun getMeterFrame(): FloatArray?
    external fun pullMonitorAudio(dst: FloatArray): Int
    external fun updateSystemTelemetry(
        thermalHeadroom: Float,
        memPressure: Int,
        prevCrash: Int,
        exitReason: Int,
        deviceId: String
    )

    private val handler = Handler(Looper.getMainLooper())
    private lateinit var compactBarText: TextView
    private lateinit var statusDot: View
    private lateinit var statsDrawer: TextView
    private lateinit var radarView: LoudnessRadarView
    private lateinit var pazView: PazAnalyzerView
    private lateinit var tabRadar: Button
    private lateinit var tabPaz: Button
    private lateinit var spkToggleBtn: Button

    private var memPressureLevel = 0
    private var prevCrashDetected = 0
    private var lastExitReasonCode = 0
    private var thermalTick = 0
    private var currentThermal = 0.0f
    private var sustainedActive = false
    private var lastBtnClickMs = 0L
    private var drawerExpanded = false
    private var activeTab = 0 // 0=Radar, 1=PAZ

    // 1-click Phone Speaker Monitor (AudioTrack float32 stereo 48kHz)
    @Volatile private var monitorPlaying = false
    @Volatile private var monitorVolume = 0.8f
    private var monitorThread: Thread? = null

    private val meterPollRunnable = object : Runnable {
        override fun run() {
            val raw = getMeterFrame()
            if (raw != null && raw.size >= 140) {
                val avg = FloatArray(64) { raw[12 + it] }
                val mx = FloatArray(64) { raw[76 + it] }
                val snap = MeterSnapshot(
                    momentaryLufs = raw[0],
                    shortTermLufs = raw[1],
                    integratedLufs = raw[2],
                    lraLu = raw[3],
                    truePeakL = raw[4],
                    truePeakR = raw[5],
                    rmsL = raw[6],
                    rmsR = raw[7],
                    rmsM = raw[8],
                    phaseCorr = raw[9],
                    stereoWidth = raw[10],
                    spectrumAvg = avg,
                    spectrumMax = mx
                )
                if (activeTab == 0) radarView.update(snap) else pazView.update(snap)
            }
            handler.postDelayed(this, 33) // ~30 FPS, paused automatically in onPause()
        }
    }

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
                    } catch (_: Throwable) {}
                }

                statusDot.setBackgroundColor(
                    when {
                        connected -> Color.parseColor("#00E676")
                        running -> Color.parseColor("#FFC107")
                        else -> Color.parseColor("#6E7681")
                    }
                )
                val linkTag = if (connected && aoaActive) "AOA" else if (connected) "TCP" else if (running) "WAIT" else "OFF"
                compactBarText.text = String.format(
                    Locale.US,
                    "%s  DSP %.1f%%  %.2fms  %dT",
                    linkTag, cpuLoad, latencyMs, instances
                )

                statsDrawer.text = String.format(
                    Locale.US,
                    "v6.4 | %s  |  大核 %d / 小核 %d  |  余量 %.1f%%  |  热量 %.2f  |  持续性能 %s  |  块数 %d",
                    when {
                        !running -> "未启动"
                        connected && aoaActive -> "USB AOA 直连"
                        connected -> "多路复用已连接"
                        else -> "等待电脑连接 (19876)"
                    },
                    bigCores, littleCores, headroom, currentThermal,
                    if (sustainedActive) "开" else "待机", packets
                )
            }

            if (++thermalTick >= 6) {
                thermalTick = 0
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    try {
                        val pm = getSystemService(Context.POWER_SERVICE) as PowerManager
                        val t = pm.getThermalHeadroom(3)
                        currentThermal = if (t.isNaN() || t.isInfinite()) 0.0f else t
                    } catch (_: Throwable) {}
                }
                updateSystemTelemetry(
                    currentThermal, memPressureLevel, prevCrashDetected, lastExitReasonCode, Build.MODEL ?: "Android"
                )
            }
            handler.postDelayed(this, 500)
        }
    }

    private fun startMonitorAudio() {
        if (monitorPlaying) return
        monitorPlaying = true
        spkToggleBtn.text = "外放: 开"
        spkToggleBtn.setBackgroundColor(Color.parseColor("#1F6FEB"))
        monitorThread = Thread({
            val sr = 48000
            val minBuf = AudioTrack.getMinBufferSize(sr, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_FLOAT)
            val track = try {
                AudioTrack.Builder()
                    .setAudioAttributes(
                        AudioAttributes.Builder()
                            .setUsage(AudioAttributes.USAGE_MEDIA)
                            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                            .build()
                    )
                    .setAudioFormat(
                        AudioFormat.Builder()
                            .setEncoding(AudioFormat.ENCODING_PCM_FLOAT)
                            .setSampleRate(sr)
                            .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                            .build()
                    )
                    .setBufferSizeInBytes(max(minBuf * 2, 48000 * 2 * 4 / 8)) // ~125ms anti-jitter buffer
                    .setTransferMode(AudioTrack.MODE_STREAM)
                    .build()
            } catch (_: Throwable) {
                null
            } ?: run {
                monitorPlaying = false
                return@Thread
            }
            try {
                track.play()
                val buf = FloatArray(2048) // 1024 stereo frames (~21.3ms)
                var prebuffering = true
                var bufferedFloats = 0
                val prebufTarget = 8192 // 4096 stereo frames (~85.3ms) before playing / after underrun
                val prebufChunk = FloatArray(prebufTarget)
                while (monitorPlaying) {
                    if (prebuffering) {
                        val got = pullMonitorAudio(buf)
                        if (got > 0) {
                            val space = prebufTarget - bufferedFloats
                            val copyN = min(got, space)
                            System.arraycopy(buf, 0, prebufChunk, bufferedFloats, copyN)
                            bufferedFloats += copyN
                            if (bufferedFloats >= prebufTarget) {
                                val vol = monitorVolume
                                if (vol != 1f) {
                                    for (i in 0 until bufferedFloats) prebufChunk[i] = (prebufChunk[i] * vol).coerceIn(-1f, 1f)
                                }
                                track.write(prebufChunk, 0, bufferedFloats, AudioTrack.WRITE_BLOCKING)
                                if (got > copyN) {
                                    if (vol != 1f) {
                                        for (i in copyN until got) buf[i] = (buf[i] * vol).coerceIn(-1f, 1f)
                                    }
                                    track.write(buf, copyN, got - copyN, AudioTrack.WRITE_BLOCKING)
                                }
                                bufferedFloats = 0
                                prebuffering = false
                            }
                        } else {
                            Thread.sleep(6)
                        }
                    } else {
                        val got = pullMonitorAudio(buf)
                        if (got > 0) {
                            val vol = monitorVolume
                            if (vol != 1f) {
                                for (i in 0 until got) buf[i] = (buf[i] * vol).coerceIn(-1f, 1f)
                            }
                            track.write(buf, 0, got, AudioTrack.WRITE_BLOCKING)
                        } else {
                            // Underrun detected: re-enter pre-buffer to avoid rapid chop/clicks
                            prebuffering = true
                            bufferedFloats = 0
                            Thread.sleep(8)
                        }
                    }
                }
            } catch (_: Throwable) {
            } finally {
                try { track.stop() } catch (_: Throwable) {}
                try { track.release() } catch (_: Throwable) {}
            }
        }, "RemoteJSFX-SpeakerMonitor").apply { start() }
    }

    private fun stopMonitorAudio() {
        monitorPlaying = false
        try { monitorThread?.join(300) } catch (_: Throwable) {}
        monitorThread = null
        if (::spkToggleBtn.isInitialized) {
            spkToggleBtn.text = "外放监听"
            spkToggleBtn.setBackgroundColor(Color.parseColor("#21262D"))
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
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) startForegroundService(svcIntent)
            else startService(svcIntent)
        } catch (_: Throwable) {}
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
                    ) prevCrashDetected = 1
                }
            } catch (_: Throwable) {}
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
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        checkBlackBoxExitInfo()

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.parseColor("#0D1117"))
        }

        // 1. Slim 1-row top DSP status strip (tap to expand detailed drawer)
        val topBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setBackgroundColor(Color.parseColor("#161B22"))
            setPadding(24, 14, 16, 14)
        }
        statusDot = View(this).apply {
            setBackgroundColor(Color.parseColor("#6E7681"))
            layoutParams = LinearLayout.LayoutParams(18, 18).apply { marginEnd = 14 }
        }
        compactBarText = TextView(this).apply {
            text = "OFF  DSP 0.0%  0.00ms  0T"
            textSize = 13f
            typeface = Typeface.MONOSPACE
            setTextColor(Color.parseColor("#E6EDF3"))
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            setOnClickListener {
                drawerExpanded = !drawerExpanded
                statsDrawer.visibility = if (drawerExpanded) View.VISIBLE else View.GONE
            }
        }
        val startBtn = Button(this).apply {
            text = "启动"
            textSize = 12f
            setOnClickListener {
                val now = System.currentTimeMillis()
                if (now - lastBtnClickMs < 500L) return@setOnClickListener
                lastBtnClickMs = now
                startDspSvc(null)
            }
        }
        val stopBtn = Button(this).apply {
            text = "停止"
            textSize = 12f
            setOnClickListener {
                val now = System.currentTimeMillis()
                if (now - lastBtnClickMs < 500L) return@setOnClickListener
                lastBtnClickMs = now
                stopMonitorAudio()
                try {
                    getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_CLEAN_EXIT, true).apply()
                    stopService(Intent(this@MainActivity, DspForegroundService::class.java))
                } catch (_: Throwable) {}
            }
        }
        topBar.addView(statusDot)
        topBar.addView(compactBarText)
        topBar.addView(startBtn)
        topBar.addView(stopBtn)

        statsDrawer = TextView(this).apply {
            text = "RemoteJSFX v6.4 详情"
            textSize = 11f
            typeface = Typeface.MONOSPACE
            setTextColor(Color.parseColor("#8B949E"))
            setBackgroundColor(Color.parseColor("#11161D"))
            setPadding(24, 10, 24, 10)
            visibility = View.GONE
        }

        // 2. View switch tabs (Radar / PAZ)
        val tabBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setBackgroundColor(Color.parseColor("#0D1117"))
            setPadding(16, 6, 16, 6)
        }
        tabRadar = Button(this).apply {
            text = "雷达响度"
            textSize = 12f
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor("#1F6FEB"))
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = 8 }
            setOnClickListener { switchTab(0) }
        }
        tabPaz = Button(this).apply {
            text = "频谱相位"
            textSize = 12f
            setTextColor(Color.parseColor("#C9D1D9"))
            setBackgroundColor(Color.parseColor("#21262D"))
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            setOnClickListener { switchTab(1) }
        }
        tabBar.addView(tabRadar)
        tabBar.addView(tabPaz)

        // 3. Main GPU Meter Canvas container (~80%+ of screen!)
        val meterHost = FrameLayout(this).apply {
            layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f)
        }
        radarView = LoudnessRadarView(this)
        pazView = PazAnalyzerView(this).apply { visibility = View.GONE }
        meterHost.addView(radarView)
        meterHost.addView(pazView)

        // 4. Bottom 1-click Phone Speaker Monitor bar + independent volume slider
        val bottomBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setBackgroundColor(Color.parseColor("#161B22"))
            setPadding(16, 10, 24, 10)
        }
        spkToggleBtn = Button(this).apply {
            text = "外放监听"
            textSize = 12f
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor("#21262D"))
            setOnClickListener {
                if (monitorPlaying) stopMonitorAudio() else startMonitorAudio()
            }
        }
        val volLabel = TextView(this).apply {
            text = "音量"
            textSize = 12f
            setTextColor(Color.parseColor("#8B949E"))
            setPadding(20, 0, 8, 0)
        }
        val volSeek = SeekBar(this).apply {
            max = 100
            progress = 80
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                    monitorVolume = progress / 100f
                }
                override fun onStartTrackingTouch(seekBar: SeekBar?) {}
                override fun onStopTrackingTouch(seekBar: SeekBar?) {}
            })
        }
        val resetBtn = Button(this).apply {
            text = "重置"
            textSize = 12f
            setTextColor(Color.parseColor("#C9D1D9"))
            setBackgroundColor(Color.parseColor("#21262D"))
            setOnClickListener { radarView.resetHistory() }
        }
        bottomBar.addView(spkToggleBtn)
        bottomBar.addView(volLabel)
        bottomBar.addView(volSeek)
        bottomBar.addView(resetBtn)

        root.addView(topBar)
        root.addView(statsDrawer)
        root.addView(tabBar)
        root.addView(meterHost)
        root.addView(bottomBar)
        setContentView(root)

        handleAccessoryIntent(intent)
    }

    private fun switchTab(idx: Int) {
        activeTab = idx
        radarView.visibility = if (idx == 0) View.VISIBLE else View.GONE
        pazView.visibility = if (idx == 1) View.VISIBLE else View.GONE
        tabRadar.setBackgroundColor(Color.parseColor(if (idx == 0) "#1F6FEB" else "#21262D"))
        tabPaz.setBackgroundColor(Color.parseColor(if (idx == 1) "#1F6FEB" else "#21262D"))
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        handleAccessoryIntent(intent)
    }

    override fun onResume() {
        super.onResume()
        handler.post(pollRunnable)
        handler.post(meterPollRunnable)
    }

    override fun onPause() {
        super.onPause()
        handler.removeCallbacks(pollRunnable)
        handler.removeCallbacks(meterPollRunnable)
    }

    override fun onDestroy() {
        stopMonitorAudio()
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_CLEAN_EXIT, true).apply()
        super.onDestroy()
    }
}
