package com.remotejsfx.dsp

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.content.ComponentCallbacks2
import android.content.Context
import android.content.res.Configuration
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
import android.widget.PopupMenu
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
    external fun setRemoteMonitorEnabled(enabled: Boolean)
    external fun pullMonitorAudio(dst: FloatArray): Int
    external fun sandboxSetEnabled(enabled: Boolean)
    external fun sandboxSetParams(params: FloatArray)
    external fun sandboxSetMaterials(wallMat: Int, floorMat: Int, ceilMat: Int, ceilShape: Int)
    external fun sandboxSetPolygon(xs: FloatArray, zs: FloatArray)
    external fun sandboxSetQualityMode(qualityMode: Int)
    external fun sandboxSetWallMaterials(mats: IntArray)
    external fun sandboxSetOpenings(count: Int, walls: IntArray, types: IntArray, curtains: IntArray, t0s: FloatArray, t1s: FloatArray, opens: FloatArray)
    external fun sandboxSetObstacles(count: Int, shapes: IntArray, mats: IntArray, xs: FloatArray, zs: FloatArray, rxs: FloatArray, rzs: FloatArray, angles: FloatArray)
    external fun sandboxTriggerTest(exciterType: Int)
    external fun sandboxPullAudio(dst: FloatArray): Int
    external fun sandboxGetMetrics(): FloatArray?
    external fun sandboxTakeAudioLevels(): FloatArray?
    external fun sandboxPollRemoteParams(lastSeq: Long): FloatArray?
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
    private lateinit var sandboxView: SandboxReverbView
    private lateinit var topBarView: LinearLayout
    private lateinit var tabBarView: LinearLayout
    private lateinit var bottomBarView: LinearLayout
    private lateinit var tabRadar: Button
    private lateinit var tabPaz: Button
    private lateinit var tabSandbox: Button
    private lateinit var startBtnView: Button
    private lateinit var stopBtnView: Button
    private lateinit var spkToggleBtn: Button

    private var memPressureLevel = 0
    private var prevCrashDetected = 0
    private var lastExitReasonCode = 0
    private var thermalTick = 0
    private var currentThermal = 0.0f
    private var sustainedActive = false
    private var lastBtnClickMs = 0L
    private var drawerExpanded = false
    private var activeTab = 0 // 0=Radar, 1=PAZ, 2=Sandbox
    private var lastRemoteSandboxSeq = 0L

    // 1-click Phone Speaker Monitor (AudioTrack float32 stereo 48kHz)
    @Volatile private var monitorPlaying = false
    @Volatile private var monitorVolume = 1.0f
    private var monitorThread: Thread? = null
    @Volatile private var sandboxAudioPlaying = false
    @Volatile private var sandboxAuditionUntilMs = 0L
    private var sandboxAudioThread: Thread? = null

    private val meterPollRunnable = object : Runnable {
        override fun run() {
            val raw = getMeterFrame()
            if (raw != null && raw.size >= 204) {
                val avg = FloatArray(64) { raw[12 + it] }
                val mx = FloatArray(64) { raw[76 + it] }
                val ph = FloatArray(64) { raw[140 + it] }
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
                    spectrumMax = mx,
                    phaseBins = ph,
                    vocalDeltaDb = if (raw.size >= 206) raw[204] else 0f,
                    vocalState = if (raw.size >= 206) raw[205].toInt() else 0
                )
                // Always feed BOTH views so radar history, peak-hold, clip latches, and PAZ Max keep running in background
                radarView.update(snap, redraw = (activeTab == 0))
                pazView.update(snap, redraw = (activeTab == 1))
            }
            if (activeTab == 2) {
                val lv = sandboxTakeAudioLevels()
                if (lv != null && lv.size >= 2) {
                    sandboxView.pushAudioEnergy(lv[0], lv[1])
                }
            }
            val rp = sandboxPollRemoteParams(lastRemoteSandboxSeq)
            if (rp != null && rp.size >= 21) {
                lastRemoteSandboxSeq = rp[0].toLong()
                sandboxView.applyRemoteParams(rp)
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
                val usbAttached = try {
                    val um = getSystemService(Context.USB_SERVICE) as? UsbManager
                    um?.accessoryList?.isNotEmpty() == true
                } catch (_: Throwable) { false }
                val aoaActive = DspForegroundService.aoaConnected || usbAttached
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
                        aoaActive -> Color.parseColor("#38BDF8")
                        running -> Color.parseColor("#FFC107")
                        else -> Color.parseColor("#6E7681")
                    }
                )
                val linkTag = when {
                    connected && aoaActive -> "AOA"
                    connected -> "TCP"
                    aoaActive -> "USB"
                    running -> "WAIT"
                    else -> "OFF"
                }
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
        try { setRemoteMonitorEnabled(true) } catch (_: Throwable) {}
        if (::spkToggleBtn.isInitialized) {
            spkToggleBtn.text = "外放: 开"
            spkToggleBtn.setBackgroundColor(Color.parseColor("#1F6FEB"))
        }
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
                    .setBufferSizeInBytes(max(minBuf * 3, 48000 * 2 * 4 / 5)) // ~200ms jitter-safe buffer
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
                while (monitorPlaying) {
                    val got = pullMonitorAudio(buf)
                    if (got > 0) {
                        val vol = monitorVolume
                        if (vol != 1f) {
                            for (i in 0 until got) buf[i] = (buf[i] * vol).coerceIn(-1f, 1f)
                        }
                        var written = 0
                        while (written < got && monitorPlaying) {
                            val w = track.write(buf, written, got - written, AudioTrack.WRITE_BLOCKING)
                            if (w <= 0) break
                            written += w
                        }
                    } else {
                        // Gentle poll without resetting or stalling playback between DAW blocks
                        Thread.sleep(4)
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
        try { setRemoteMonitorEnabled(false) } catch (_: Throwable) {}
        try { monitorThread?.join(300) } catch (_: Throwable) {}
        monitorThread = null
        if (::spkToggleBtn.isInitialized) {
            spkToggleBtn.text = "外放监听"
            spkToggleBtn.setBackgroundColor(Color.parseColor("#21262D"))
        }
    }

    private fun startSandboxAudio() {
        if (sandboxAudioPlaying) return
        sandboxSetEnabled(true)
        sandboxView.pushStateToNative()
        sandboxAudioPlaying = true
        sandboxAudioThread = Thread({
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
                    .setBufferSizeInBytes(max(minBuf * 2, 48000 * 2 * 4 / 10))
                    .setTransferMode(AudioTrack.MODE_STREAM)
                    .build()
            } catch (_: Throwable) { null } ?: run {
                sandboxAudioPlaying = false
                return@Thread
            }
            try {
                track.play()
                val buf = FloatArray(1024)
                while (sandboxAudioPlaying && System.currentTimeMillis() < sandboxAuditionUntilMs) {
                    val got = sandboxPullAudio(buf)
                    if (got > 0) {
                        val vol = monitorVolume
                        if (vol != 1f) {
                            for (i in 0 until got) buf[i] = (buf[i] * vol).coerceIn(-1f, 1f)
                        }
                        track.write(buf, 0, got, AudioTrack.WRITE_BLOCKING)
                    } else {
                        Thread.sleep(6)
                    }
                }
            } catch (_: Throwable) {
            } finally {
                sandboxAudioPlaying = false
                sandboxSetEnabled(false) // idle instance 0 back to 0% CPU
                try { track.stop() } catch (_: Throwable) {}
                try { track.release() } catch (_: Throwable) {}
            }
        }, "RemoteJSFX-SandboxReverb").apply { start() }
    }

    private fun stopSandboxAuditionOnly() {
        // Pause only the local phone speaker audition thread.
        // Never disable active background PC reverb DSP when switching UI tabs!
        sandboxAudioPlaying = false
        try { sandboxAudioThread?.join(250) } catch (_: Throwable) {}
        sandboxAudioThread = null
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
        val clearMemBtn = Button(this).apply {
            text = "清除"
            textSize = 12f
            setTextColor(Color.parseColor("#E2E8F0"))
            setBackgroundColor(Color.parseColor("#1E293B"))
            setPadding(dp(12), 0, dp(12), 0)
            layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(32)).apply { marginEnd = dp(6) }
            setOnClickListener {
                when (activeTab) {
                    0 -> radarView.resetHistory()
                    1 -> pazView.clearMemory()
                    else -> sandboxView.invalidate()
                }
            }
        }
        val menuBtn = Button(this).apply {
            text = "⋮ 菜单"
            textSize = 12f
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor("#243044"))
            setPadding(dp(12), 0, dp(12), 0)
            layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(32))
            setOnClickListener { anchor ->
                val pm = PopupMenu(this@MainActivity, anchor)
                val menu = pm.menu
                menu.add(0, 1, 0, (if (activeTab == 0) "● " else "○ ") + "雷达响度")
                menu.add(0, 2, 1, (if (activeTab == 1) "● " else "○ ") + "频谱相位")
                menu.add(0, 3, 2, (if (activeTab == 2) "● " else "○ ") + "空间沙盒")
                menu.add(1, 10, 3, if (monitorPlaying) "✓ 外放监听 (已开启)" else "   外放监听 (1:1 直通)")
                menu.add(1, 11, 4, "   重置历史 / 记忆")
                menu.add(1, 12, 5, "   启动 DSP 服务")
                menu.add(1, 13, 6, "   停止 DSP 服务")
                if (activeTab == 1) {
                    val opts = pazView.getOptionLabels()
                    for (i in opts.indices) {
                        val (label, on) = opts[i]
                        menu.add(2, 100 + i, 10 + i, (if (on) "✓ " else "   ") + label)
                    }
                }
                pm.setOnMenuItemClickListener { item ->
                    when (item.itemId) {
                        1 -> switchTab(0)
                        2 -> switchTab(1)
                        3 -> switchTab(2)
                        10 -> if (monitorPlaying) stopMonitorAudio() else startMonitorAudio()
                        11 -> {
                            radarView.resetHistory()
                            pazView.clearMemory()
                        }
                        12 -> startDspSvc(null)
                        13 -> {
                            stopMonitorAudio()
                            try {
                                getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_CLEAN_EXIT, true).apply()
                                stopService(Intent(this@MainActivity, DspForegroundService::class.java))
                            } catch (_: Throwable) {}
                        }
                        in 100..120 -> pazView.toggleOption(item.itemId - 100)
                    }
                    true
                }
                pm.show()
            }
        }
        topBar.addView(statusDot)
        topBar.addView(compactBarText)
        topBar.addView(clearMemBtn)
        topBar.addView(menuBtn)
        startBtn.visibility = View.GONE
        stopBtn.visibility = View.GONE
        topBarView = topBar
        startBtnView = startBtn
        stopBtnView = stopBtn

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
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = 8 }
            setOnClickListener { switchTab(1) }
        }
        tabSandbox = Button(this).apply {
            text = "空间沙盒"
            textSize = 12f
            setTextColor(Color.parseColor("#C9D1D9"))
            setBackgroundColor(Color.parseColor("#21262D"))
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            setOnClickListener { switchTab(2) }
        }
        tabBar.addView(tabRadar)
        tabBar.addView(tabPaz)
        tabBar.addView(tabSandbox)
        tabBarView = tabBar

        // 3. Main GPU Meter Canvas container (~80%+ of screen!)
        val meterHost = FrameLayout(this).apply {
            layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f)
        }
        radarView = LoudnessRadarView(this)
        pazView = PazAnalyzerView(this).apply { visibility = View.GONE }
        sandboxView = SandboxReverbView(
            this,
            onParamsChanged = { arr -> sandboxSetParams(arr) },
            onMaterialsChanged = { w, f, c, s -> sandboxSetMaterials(w, f, c, s) },
            onPolygonChanged = { xs, zs -> sandboxSetPolygon(xs, zs) },
            onQualityModeChanged = { q -> sandboxSetQualityMode(q) },
            onWallMaterialsChanged = { mats -> sandboxSetWallMaterials(mats) },
            onOpeningsChanged = { c, w, ty, cur, t0, t1, op -> sandboxSetOpenings(c, w, ty, cur, t0, t1, op) },
            onObstaclesChanged = { c, sh, m, x, z, rx, rz, a -> sandboxSetObstacles(c, sh, m, x, z, rx, rz, a) },
            onTriggerTest = { exc ->
                sandboxAuditionUntilMs = System.currentTimeMillis() + 3500L
                if (!sandboxAudioPlaying) startSandboxAudio()
                sandboxTriggerTest(exc)
            },
            onRequestMetrics = { sandboxGetMetrics() }
        ).apply { visibility = View.GONE }
        meterHost.addView(radarView)
        meterHost.addView(pazView)
        meterHost.addView(sandboxView)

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
        bottomBarView = bottomBar

        tabBar.visibility = View.GONE
        bottomBar.visibility = View.GONE
        root.addView(topBar)
        root.addView(statsDrawer)
        root.addView(tabBar)
        root.addView(meterHost)
        root.addView(bottomBar)
        setContentView(root)
        applyChromeLayout(resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE)
        applySystemTheme(isSystemDarkMode())

        handleAccessoryIntent(intent)
    }

    private fun switchTab(idx: Int) {
        activeTab = idx
        radarView.visibility = if (idx == 0) View.VISIBLE else View.GONE
        pazView.visibility = if (idx == 1) View.VISIBLE else View.GONE
        sandboxView.visibility = if (idx == 2) View.VISIBLE else View.GONE
        tabRadar.setBackgroundColor(Color.parseColor(if (idx == 0) "#1F6FEB" else "#21262D"))
        tabPaz.setBackgroundColor(Color.parseColor(if (idx == 1) "#1F6FEB" else "#21262D"))
        tabSandbox.setBackgroundColor(Color.parseColor(if (idx == 2) "#0284C7" else "#21262D"))
        if (idx == 2) {
            // Opening the tab alone uses 0% DSP! Only runs when PC streams audio or a test button is tapped.
            sandboxView.pushStateToNative()
        } else {
            // Keep background PC reverb instances running while viewing Radar / PAZ!
            stopSandboxAuditionOnly()
        }
        when (idx) {
            0 -> radarView.invalidate()
            1 -> pazView.invalidate()
            else -> sandboxView.invalidate()
        }
    }

    private fun isSystemDarkMode(cfg: Configuration = resources.configuration): Boolean {
        return (cfg.uiMode and Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES
    }

    private fun applySystemTheme(isDark: Boolean) {
        if (::radarView.isInitialized) radarView.setDarkMode(isDark)
        if (::pazView.isInitialized) pazView.setDarkMode(isDark)
        if (::topBarView.isInitialized) {
            topBarView.setBackgroundColor(Color.parseColor(if (isDark) "#0E141E" else "#7E8FA2"))
        }
        if (::compactBarText.isInitialized) {
            compactBarText.setTextColor(Color.parseColor(if (isDark) "#E2E8F0" else "#111827"))
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        applyChromeLayout(newConfig.orientation == Configuration.ORIENTATION_LANDSCAPE)
        applySystemTheme(isSystemDarkMode(newConfig))
    }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density + 0.5f).toInt()

    private fun applyChromeLayout(isLandscape: Boolean) {
        tabBarView.visibility = View.GONE
        bottomBarView.visibility = View.GONE
        topBarView.setPadding(dp(10), dp(4), dp(10), dp(4))
        compactBarText.textSize = if (isLandscape) 11f else 12f
        return
        (tabRadar.parent as? android.view.ViewGroup)?.removeView(tabRadar)
        (tabPaz.parent as? android.view.ViewGroup)?.removeView(tabPaz)
        (tabSandbox.parent as? android.view.ViewGroup)?.removeView(tabSandbox)

        if (isLandscape) {
            // Merge tabs directly into slim top bar so the meters get ~40% more vertical room
            tabBarView.visibility = View.GONE
            topBarView.setPadding(dp(8), dp(2), dp(8), dp(2))
            bottomBarView.setPadding(dp(8), dp(2), dp(12), dp(2))
            val btnLp = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(34)).apply {
                marginEnd = dp(6)
            }
            tabRadar.layoutParams = btnLp
            tabPaz.layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(34)).apply {
                marginEnd = dp(6)
            }
            tabSandbox.layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(34)).apply {
                marginEnd = dp(8)
            }
            val startIdx = topBarView.indexOfChild(startBtnView).coerceAtLeast(0)
            topBarView.addView(tabRadar, startIdx)
            topBarView.addView(tabPaz, startIdx + 1)
            topBarView.addView(tabSandbox, startIdx + 2)
            startBtnView.layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(34)).apply { marginEnd = dp(4) }
            stopBtnView.layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(34))
            spkToggleBtn.layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(34))
            tabRadar.setPadding(dp(12), 0, dp(12), 0)
            tabPaz.setPadding(dp(10), 0, dp(10), 0)
            tabSandbox.setPadding(dp(10), 0, dp(10), 0)
            startBtnView.setPadding(dp(10), 0, dp(10), 0)
            stopBtnView.setPadding(dp(10), 0, dp(10), 0)
            spkToggleBtn.setPadding(dp(10), 0, dp(10), 0)
            compactBarText.textSize = 11f
        } else {
            tabBarView.visibility = View.VISIBLE
            topBarView.setPadding(dp(10), dp(6), dp(10), dp(6))
            bottomBarView.setPadding(dp(8), dp(5), dp(12), dp(5))
            tabRadar.layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(4) }
            tabPaz.layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(4) }
            tabSandbox.layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            tabBarView.addView(tabRadar)
            tabBarView.addView(tabPaz)
            tabBarView.addView(tabSandbox)
            startBtnView.layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT)
            stopBtnView.layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT)
            spkToggleBtn.layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT)
            compactBarText.textSize = 12f
        }
        sandboxView.applyOrientationLayout(isLandscape)
        radarView.invalidate()
        pazView.invalidate()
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
        stopSandboxAuditionOnly()
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_CLEAN_EXIT, true).apply()
        super.onDestroy()
    }
}
