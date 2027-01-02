package com.remotejsfx.dsp

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.content.ComponentCallbacks2
import android.content.Context
import android.content.res.Configuration
import android.content.Intent
import android.graphics.Color
import android.graphics.RenderEffect
import android.graphics.Shader
import android.graphics.drawable.GradientDrawable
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
import android.os.SystemClock
import android.os.Process
import android.view.Gravity
import android.view.MotionEvent
import android.view.animation.DecelerateInterpolator
import android.widget.HorizontalScrollView
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.Button
import android.widget.PopupMenu
import android.widget.PopupWindow
import android.widget.ScrollView
import android.graphics.drawable.ColorDrawable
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
    external fun setPowerStatus(adpfActive: Boolean, batteryExempt: Boolean)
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
    external fun sandboxGetGpuStatus(): FloatArray?
    external fun sandboxGetGpuDetail(): String?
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
    private lateinit var rootLayoutView: LinearLayout
    private lateinit var meterHostView: FrameLayout
    private var isMenuOpen = false
    private var activeMenuPopup: PopupWindow? = null
    private var menuDimOverlay: View? = null
    private lateinit var topBarView: LinearLayout
    private var sysInsetTop = 0
    private var sysInsetLeft = 0
    private var sysInsetRight = 0
    private var sysInsetBottom = 0
    private lateinit var tabBarView: LinearLayout
    private lateinit var bottomBarView: LinearLayout
    private lateinit var tabRadar: Button
    private lateinit var tabPaz: Button
    private lateinit var tabSandbox: Button
    private lateinit var startBtnView: Button
    private lateinit var stopBtnView: Button
    private lateinit var spkToggleBtn: Button
    private lateinit var powerBtnView: Button
    private lateinit var clearMemBtnView: Button
    private lateinit var menuBtnView: Button
    private var dspIsRunning = false
    private var isDarkUi = true
    private var swipeDownX = 0f
    private var swipeDownY = 0f
    private var swipeDownTime = 0L
    private var swipeCancelled = false
    private var isDraggingPage = false
    private var swipeLockedOut = false
    private var isPageAnimating = false

    private var memPressureLevel = 0
    private var prevCrashDetected = 0
    private var lastExitReasonCode = 0
    private var thermalTick = 0
    private var currentThermal = 0.0f
    private var sustainedActive = false
    private var prevAppCpuMs = 0L
    private var prevAppWallMs = 0L
    private var appCpuPct = 0.0
    private var cachedUsbAttached = false
    private var lastUsbCheckMs = 0L
    private val statusDotDrawable = GradientDrawable().apply { shape = GradientDrawable.OVAL }
    private var lastBtnClickMs = 0L
    private var drawerExpanded = false
    private var activeTab = 0 // 0=Radar, 1=PAZ, 2=Sandbox
    private var lastRemoteSandboxSeq = 0L

    // 1-click Phone Speaker Monitor (AudioTrack float32 stereo 48kHz)
    @Volatile private var monitorPlaying = false
    @Volatile private var monitorVolume = 1.0f
    @Volatile private var awayMode = false
    private lateinit var awayToggleBtn: Button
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
                    vocalState = if (raw.size >= 206) raw[205].toInt() else 0,
                    phaseLrDb = if (raw.size >= 271) FloatArray(64) { raw[206 + it] } else FloatArray(64),
                    phaseLrValid = (raw.size >= 271 && raw[270] > 0.5f)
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
            handler.postDelayed(this, 16) // ~60 FPS smooth meter interpolation, paused automatically in onPause()
        }
    }

    private val pollRunnable = object : Runnable {
        override fun run() {
            val stats = getDspStats()
            if (stats.size >= 9) {
                val running = stats[0] > 0.5
                val connected = stats[1] > 0.5
                val nowWallCheck = SystemClock.elapsedRealtime()
                if (nowWallCheck - lastUsbCheckMs >= 1000L) {
                    lastUsbCheckMs = nowWallCheck
                    cachedUsbAttached = try {
                        val um = getSystemService(Context.USB_SERVICE) as? UsbManager
                        um?.accessoryList?.isNotEmpty() == true
                    } catch (_: Throwable) { false }
                }
                val usbAttached = cachedUsbAttached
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

                val dotCol = when {
                    connected -> Color.parseColor("#00E676")
                    aoaActive -> Color.parseColor("#38BDF8")
                    running -> Color.parseColor("#FFC107")
                    else -> Color.parseColor("#64748B")
                }
                statusDotDrawable.setColor(dotCol)
                if (statusDot.background !== statusDotDrawable) {
                    statusDot.background = statusDotDrawable
                }
                if (running != dspIsRunning) {
                    dspIsRunning = running
                    updateTopBarButtonStyles()
                }
                val linkTag = when {
                    connected && aoaActive -> "AOA"
                    connected -> "TCP"
                    aoaActive -> "USB"
                    running -> "WAIT"
                    else -> "OFF"
                }
                val nowCpuMs = Process.getElapsedCpuTime()
                val nowWallMs = SystemClock.elapsedRealtime()
                if (prevAppWallMs > 0L && nowWallMs - prevAppWallMs >= 400L) {
                    val dCpu = (nowCpuMs - prevAppCpuMs).coerceAtLeast(0L).toDouble()
                    val dWall = (nowWallMs - prevAppWallMs).coerceAtLeast(1L).toDouble()
                    val cores = max(1, Runtime.getRuntime().availableProcessors()).toDouble()
                    val samplePct = (dCpu / (dWall * cores) * 100.0).coerceIn(0.0, 100.0)
                    appCpuPct = appCpuPct * 0.65 + samplePct * 0.35
                    prevAppCpuMs = nowCpuMs
                    prevAppWallMs = nowWallMs
                } else if (prevAppWallMs == 0L) {
                    prevAppCpuMs = nowCpuMs
                    prevAppWallMs = nowWallMs
                }
                // Report true audio DSP load (keeps idle UI/radar rendering off the DSP readout)
                val totalDspPct = cpuLoad
                compactBarText.text = String.format(
                    Locale.US,
                    "%s DSP %.1f%% %.2fms %dT",
                    linkTag, totalDspPct, latencyMs, instances
                )

                val gpuArr = try { sandboxGetGpuStatus() } catch (_: Throwable) { null }
                val gpuTag = if (gpuArr != null && gpuArr.size >= 3) {
                    val used = gpuArr[0] > 0.5f
                    val rays = gpuArr[1].toInt()
                    val gMs = gpuArr[2]
                    when {
                        used -> String.format(Locale.US, "GPU 已启用 (%d射线 %.1fms)", rays, gMs)
                        rays > 0 -> String.format(Locale.US, "CPU 回退 (%d射线 %s)", rays, try { sandboxGetGpuDetail() ?: "?" } catch (_: Throwable) { "?" })
                        else -> "GPU 待命"
                    }
                } else {
                    "GPU 未知"
                }

                statsDrawer.text = String.format(
                    Locale.US,
                    "v8.40 | %s  |  总 DSP %.1f%%  |  %s  |  大核 %d / 小核 %d  |  余量 %.1f%%  |  热量 %.2f  |  持续性能 %s  |  块数 %d",
                    when {
                        !running -> "未启动"
                        connected && aoaActive -> "USB AOA 直连"
                        connected -> "多路复用已连接"
                        else -> "等待电脑连接 (19876)"
                    },
                    totalDspPct, gpuTag, bigCores, littleCores, headroom, currentThermal,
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
                refreshMemoryPressure()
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
                    .setBufferSizeInBytes(if (awayMode) max(minBuf * 4, 48000 * 2 * 4) else max(minBuf * 3, 48000 * 2 * 4 / 5)) // v8.33: ~1.0s jitter buffer in Away mode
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
                var wasUnderrun = false
                while (monitorPlaying) {
                    val got = pullMonitorAudio(buf)
                    if (got > 0) {
                        val vol = monitorVolume
                        // v8.33: Smooth 32-sample fade-in after underrun to prevent Wi-Fi clicks/pops
                        val fadeFrames = if (wasUnderrun && awayMode) minOf(32, got / 2) else 0
                        if (vol != 1f || fadeFrames > 0) {
                            for (i in 0 until got) {
                                val frameIdx = i / 2
                                val g = if (fadeFrames > 0 && frameIdx < fadeFrames) frameIdx.toFloat() / fadeFrames else 1f
                                buf[i] = (buf[i] * vol * g).coerceIn(-1f, 1f)
                            }
                        }
                        wasUnderrun = false
                        var written = 0
                        while (written < got && monitorPlaying) {
                            val w = track.write(buf, written, got - written, AudioTrack.WRITE_BLOCKING)
                            if (w <= 0) break
                            written += w
                        }
                    } else {
                        wasUnderrun = true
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

    private fun refreshMemoryPressure() {
        try {
            val am = getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
            val mi = ActivityManager.MemoryInfo()
            am.getMemoryInfo(mi)
            val availMb = mi.availMem / (1024L * 1024L)
            memPressureLevel = when {
                mi.lowMemory || availMb < 512L -> 2
                availMb < 1024L -> 1
                else -> 0
            }
        } catch (_: Throwable) {
            memPressureLevel = 0
        }
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        // Never treat TRIM_MEMORY_UI_HIDDEN (20) or background levels as critical RAM pressure
        refreshMemoryPressure()
        if (level == ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL && memPressureLevel < 1) {
            memPressureLevel = 1
        }
        updateSystemTelemetry(currentThermal, memPressureLevel, prevCrashDetected, lastExitReasonCode, Build.MODEL ?: "Android")
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        checkAppUpdateAsync(silent = true)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
        } else {
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION or
                View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
            )
        }
        @Suppress("DEPRECATION")
        window.navigationBarColor = Color.TRANSPARENT
        @Suppress("DEPRECATION")
        window.statusBarColor = Color.TRANSPARENT
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            window.isNavigationBarContrastEnforced = false
            window.isStatusBarContrastEnforced = false
        }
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
            text = "OFF DSP 0.0% 0.00ms 0T"
            textSize = 11.5f
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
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
        val powerBtn = Button(this).apply {
            text = "关"
            textSize = 12f
            isAllCaps = false
            minWidth = 0
            minimumWidth = 0
            minHeight = 0
            minimumHeight = 0
            setPadding(dp(11), 0, dp(11), 0)
            stateListAnimator = null
            layoutParams = LinearLayout.LayoutParams(dp(36), dp(30)).apply { marginEnd = dp(6) }
            setOnClickListener {
                val now = System.currentTimeMillis()
                if (now - lastBtnClickMs < 400L) return@setOnClickListener
                lastBtnClickMs = now
                if (dspIsRunning) {
                    stopMonitorAudio()
                    try {
                        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_CLEAN_EXIT, true).apply()
                        stopService(Intent(this@MainActivity, DspForegroundService::class.java))
                    } catch (_: Throwable) {}
                    dspIsRunning = false
                } else {
                    startDspSvc(null)
                    dspIsRunning = true
                }
                updateTopBarButtonStyles()
            }
        }
        val clearMemBtn = Button(this).apply {
            text = "清除"
            textSize = 12f
            isAllCaps = false
            minWidth = 0
            minimumWidth = 0
            minHeight = 0
            minimumHeight = 0
            setPadding(dp(12), 0, dp(12), 0)
            stateListAnimator = null
            layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(30)).apply { marginEnd = dp(6) }
            setOnClickListener {
                when (activeTab) {
                    0 -> radarView.resetHistory()
                    1 -> pazView.clearMemory()
                    else -> sandboxView.invalidate()
                }
            }
        }
        val menuBtn = Button(this).apply {
            text = "⋯"
            textSize = 16f
            isAllCaps = false
            minWidth = 0
            minimumWidth = 0
            minHeight = 0
            minimumHeight = 0
            setPadding(dp(10), 0, dp(10), 0)
            stateListAnimator = null
            layoutParams = LinearLayout.LayoutParams(dp(36), dp(30))
            setOnClickListener { anchor ->
                showMacGlassMenu(anchor)
            }
        }
        powerBtnView = powerBtn
        clearMemBtnView = clearMemBtn
        menuBtnView = menuBtn
        val topBarSpacer = View(this).apply {
            layoutParams = LinearLayout.LayoutParams(0, 1, 1f)
        }
        topBar.addView(statusDot)
        topBar.addView(compactBarText)
        topBar.addView(topBarSpacer)
        topBar.addView(powerBtn)
        topBar.addView(clearMemBtn)
        topBar.addView(menuBtn)
        startBtn.visibility = View.GONE
        stopBtn.visibility = View.GONE
        topBarView = topBar
        startBtnView = startBtn
        stopBtnView = stopBtn

        statsDrawer = TextView(this).apply {
            text = "RemoteJSFX v8.40 详情"
            textSize = 11f
            typeface = Typeface.MONOSPACE
            setTextColor(Color.parseColor("#8B949E"))
            setBackgroundColor(Color.parseColor("#11161D"))
            setPadding(24, 10, 24, 10)
            visibility = View.GONE
            setOnClickListener { requestBatteryExemptionIfNeeded(); checkAppUpdateAsync(silent = false) }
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
        meterHostView = meterHost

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
        awayToggleBtn = Button(this).apply {
            text = "离席"
            textSize = 11f
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor("#21262D"))
            setOnClickListener {
                awayMode = !awayMode
                text = if (awayMode) "离席: 开" else "离席"
                setBackgroundColor(Color.parseColor(if (awayMode) "#1F6FEB" else "#21262D"))
                if (monitorPlaying) { stopMonitorAudio(); startMonitorAudio() }
                else if (awayMode) { startMonitorAudio() }
            }
        }
        bottomBar.addView(spkToggleBtn)
        bottomBar.addView(awayToggleBtn)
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
        rootLayoutView = root
        root.setOnApplyWindowInsetsListener { _, insets ->
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                val bar = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
                sysInsetTop = bar.top
                sysInsetLeft = bar.left
                sysInsetRight = bar.right
                sysInsetBottom = bar.bottom
            } else {
                @Suppress("DEPRECATION")
                run {
                    sysInsetTop = insets.systemWindowInsetTop
                    sysInsetLeft = insets.systemWindowInsetLeft
                    sysInsetRight = insets.systemWindowInsetRight
                    sysInsetBottom = insets.systemWindowInsetBottom
                }
            }
            topBarView.setPadding(dp(10) + sysInsetLeft, dp(4) + sysInsetTop, dp(10) + sysInsetRight, dp(4))
            root.setPadding(0, 0, 0, sysInsetBottom)
            insets
        }
        setContentView(root)
        window.decorView.post { hideSystemNavBar() }
        applyChromeLayout(resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE)
        applySystemTheme(isSystemDarkMode())

        handleAccessoryIntent(intent)
    }



    private fun applyMenuFocusEffect() {
        if (!::meterHostView.isInitialized) return
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val blur = RenderEffect.createBlurEffect(22f, 22f, Shader.TileMode.CLAMP)
            radarView.setRenderEffect(blur)
            pazView.setRenderEffect(blur)
            sandboxView.setRenderEffect(blur)
        }
        if (menuDimOverlay == null) {
            val scrim = View(this).apply {
                layoutParams = FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT
                )
                setBackgroundColor(Color.parseColor(if (isDarkUi) "#59080C12" else "#3D0F172A"))
                alpha = 0f
                isClickable = false
                isFocusable = false
            }
            meterHostView.addView(scrim)
            menuDimOverlay = scrim
            scrim.animate().alpha(1f).setDuration(150L).setInterpolator(DecelerateInterpolator()).start()
        } else {
            menuDimOverlay?.apply {
                animate().cancel()
                setBackgroundColor(Color.parseColor(if (isDarkUi) "#59080C12" else "#3D0F172A"))
                animate().alpha(1f).setDuration(120L).setInterpolator(DecelerateInterpolator()).start()
            }
        }
    }

    private fun clearMenuFocusEffect() {
        isMenuOpen = false
        activeMenuPopup = null
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            if (::radarView.isInitialized) radarView.setRenderEffect(null)
            if (::pazView.isInitialized) pazView.setRenderEffect(null)
            if (::sandboxView.isInitialized) sandboxView.setRenderEffect(null)
        }
        val scrim = menuDimOverlay
        menuDimOverlay = null
        if (scrim != null) {
            scrim.animate().cancel()
            scrim.animate().alpha(0f).setDuration(120L).withEndAction {
                if (::meterHostView.isInitialized) meterHostView.removeView(scrim)
            }.start()
        }
    }

    private fun showMacGlassMenu(anchor: View) {
        activeMenuPopup?.dismiss()
        val box = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(8), dp(8), dp(8), dp(8))
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dp(14).toFloat()
                setColor(Color.parseColor(if (isDarkUi) "#D8161E2B" else "#DCF0F4F8"))
                setStroke(dp(1), Color.parseColor(if (isDarkUi) "#66FFFFFF" else "#CCFFFFFF"))
            }
            elevation = dp(14).toFloat()
        }
        val items = mutableListOf<Triple<String, Boolean, () -> Unit>>()
        items.add(Triple("雷达响度", activeTab == 0) { switchTab(0) })
        items.add(Triple("频谱相位", activeTab == 1) { switchTab(1) })
        items.add(Triple("空间沙盒", activeTab == 2) { switchTab(2) })
        items.add(Triple("外放监听 (1:1 直通)", monitorPlaying) {
            if (monitorPlaying) stopMonitorAudio() else startMonitorAudio()
        })
        items.add(Triple("重置历史 / 记忆", false) {
            radarView.resetHistory()
            pazView.clearMemory()
        })
        if (activeTab == 1) {
            val opts = pazView.getOptionLabels()
            for (i in opts.indices) {
                val (label, on) = opts[i]
                items.add(Triple(label, on) {
                    pazView.toggleOption(i)
                })
            }
        }
        val textCol = Color.parseColor(if (isDarkUi) "#F1F5F9" else "#0F172A")
        val greenCol = Color.parseColor(if (isDarkUi) "#34D399" else "#059669")
        var pwRef: PopupWindow? = null
        for ((label, active, action) in items) {
            val row = TextView(this).apply {
                text = (if (active) "●  " else "    ") + label
                textSize = 13f
                setTextColor(if (active) greenCol else textCol)
                setPadding(dp(12), dp(9), dp(12), dp(9))
                background = GradientDrawable().apply {
                    shape = GradientDrawable.RECTANGLE
                    cornerRadius = dp(9).toFloat()
                    setColor(
                        if (active) {
                            Color.parseColor(if (isDarkUi) "#2E10B981" else "#2A059669")
                        } else Color.TRANSPARENT
                    )
                }
                setOnClickListener {
                    pwRef?.dismiss()
                    action()
                }
            }
            box.addView(
                row,
                LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT
                )
            )
        }
        val bg = box.background
        box.background = null
        val scroll = ScrollView(this).apply {
            isVerticalScrollBarEnabled = true
            isScrollbarFadingEnabled = false
            isFillViewport = false
            isNestedScrollingEnabled = true
            overScrollMode = View.OVER_SCROLL_ALWAYS
            clipToOutline = true
            background = bg
            addView(
                box,
                android.widget.FrameLayout.LayoutParams(
                    android.widget.FrameLayout.LayoutParams.MATCH_PARENT,
                    android.widget.FrameLayout.LayoutParams.WRAP_CONTENT
                )
            )
        }
        val menuW = dp(228)
        box.measure(
            View.MeasureSpec.makeMeasureSpec(menuW, View.MeasureSpec.EXACTLY),
            View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED)
        )
        val loc = IntArray(2)
        anchor.getLocationOnScreen(loc)
        val availBelow = (resources.displayMetrics.heightPixels - (loc[1] + anchor.height) - dp(20))
            .coerceAtLeast(dp(120))
        val pw = PopupWindow(
            scroll,
            menuW,
            box.measuredHeight.coerceAtMost(availBelow),
            true
        ).apply {
            isOutsideTouchable = true
            isClippingEnabled = true
            isFocusable = true
            setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
            elevation = dp(12).toFloat()
        }
        // Further tighten to WindowManager's exact available height below anchor (handles landscape nav bar/cutouts)
        val wmAvail = pw.getMaxAvailableHeight(anchor, dp(4), true) - dp(12)
        val finalMaxH = minOf(availBelow, wmAvail.coerceAtLeast(dp(120)))
        pw.height = box.measuredHeight.coerceAtMost(finalMaxH)
        pw.setOnDismissListener {
            clearMenuFocusEffect()
            if (!isFinishing && !isDestroyed) {
                handler.removeCallbacks(meterPollRunnable)
                handler.post(meterPollRunnable)
            }
        }
        pwRef = pw
        activeMenuPopup = pw
        isMenuOpen = true
        applyMenuFocusEffect()
        handler.removeCallbacks(meterPollRunnable)
        handler.post(meterPollRunnable)
        pw.showAsDropDown(anchor, -dp(188), dp(4))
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
        radarView.translationX = 0f
        pazView.translationX = 0f
        sandboxView.translationX = 0f
        when (idx) {
            0 -> radarView.invalidate()
            1 -> pazView.invalidate()
            else -> sandboxView.invalidate()
        }
    }

    private fun isSystemDarkMode(cfg: Configuration = resources.configuration): Boolean {
        return (cfg.uiMode and Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES
    }

    private fun makeMacPillDrawable(isDark: Boolean, activeGreen: Boolean = false): GradientDrawable {
        return GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(10).toFloat()
            when {
                activeGreen -> {
                    setColor(Color.parseColor(if (isDark) "#CC10B981" else "#D9059669"))
                    setStroke(dp(1), Color.parseColor(if (isDark) "#99A7F3D0" else "#AAECFDF5"))
                }
                isDark -> {
                    setColor(Color.parseColor("#881E293B"))
                    setStroke(dp(1), Color.parseColor("#44CBD5E1"))
                }
                else -> {
                    setColor(Color.parseColor("#99CBD5E1"))
                    setStroke(dp(1), Color.parseColor("#BBFFFFFF"))
                }
            }
        }
    }

    private fun updateTopBarButtonStyles() {
        val textCol = Color.parseColor(if (isDarkUi) "#F1F5F9" else "#111827")
        if (::powerBtnView.isInitialized) {
            powerBtnView.text = if (dspIsRunning) "开" else "关"
            powerBtnView.background = makeMacPillDrawable(isDarkUi, activeGreen = dspIsRunning)
            powerBtnView.setTextColor(
                when {
                    dspIsRunning -> Color.WHITE
                    isDarkUi -> Color.parseColor("#94A3B8")
                    else -> Color.parseColor("#475569")
                }
            )
        }
        if (::clearMemBtnView.isInitialized) {
            clearMemBtnView.background = makeMacPillDrawable(isDarkUi)
            clearMemBtnView.setTextColor(textCol)
        }
        if (::menuBtnView.isInitialized) {
            menuBtnView.background = makeMacPillDrawable(isDarkUi)
            menuBtnView.setTextColor(textCol)
        }
    }

    private fun hideSystemNavBar() {
        try {
            if (window.peekDecorView() == null) return
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                window.insetsController?.let { ctrl ->
                    ctrl.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
                    ctrl.hide(WindowInsets.Type.navigationBars())
                }
            } else {
                @Suppress("DEPRECATION")
                window.decorView.systemUiVisibility = (
                    window.decorView.systemUiVisibility or
                    View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                )
            }
        } catch (_: Throwable) {
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            hideSystemNavBar()
            handler.removeCallbacks(meterPollRunnable)
            handler.post(meterPollRunnable)
        } else if (!isMenuOpen) {
            // Pause 60 FPS meter redraws when system swipe-home gesture takes focus,
            // but keep live blurred meters running while the in-app frosted menu is open.
            handler.removeCallbacks(meterPollRunnable)
        }
    }

    private fun applySystemTheme(isDark: Boolean) {
        isDarkUi = isDark
        if (::radarView.isInitialized) radarView.setDarkMode(isDark)
        if (::pazView.isInitialized) pazView.setDarkMode(isDark)
        if (::rootLayoutView.isInitialized) {
            rootLayoutView.setBackgroundColor(Color.parseColor(if (isDark) "#0B1018" else "#768899"))
        }
        if (::topBarView.isInitialized) {
            topBarView.setBackgroundColor(Color.parseColor(if (isDark) "#0E141E" else "#7E8FA2"))
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS or
                WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS
            window.insetsController?.setSystemBarsAppearance(if (isDark) 0 else mask, mask)
        }
        if (::compactBarText.isInitialized) {
            compactBarText.setTextColor(Color.parseColor(if (isDark) "#E2E8F0" else "#111827"))
        }
        updateTopBarButtonStyles()
    }

    private fun animatePageSettle(targetTab: Int, width: Float) {
        isPageAnimating = true
        val interp = DecelerateInterpolator(1.7f)
        val dur = 210L
        val radarTarget = if (targetTab == 0) 0f else -width
        val pazTarget = if (targetTab == 1) 0f else width
        radarView.visibility = View.VISIBLE
        pazView.visibility = View.VISIBLE
        radarView.animate().translationX(radarTarget).setDuration(dur).setInterpolator(interp).start()
        pazView.animate().translationX(pazTarget).setDuration(dur).setInterpolator(interp)
            .withEndAction {
                isPageAnimating = false
                switchTab(targetTab)
            }.start()
    }

    // Sticky interactive horizontal swipe ONLY between tab 0 (Radar) and tab 1 (Spectrum & Phase).
    // Sandbox Reverb (tab 2) is switched strictly from the menu/top bar pills so 3D orbit never gets trapped.
    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        if (activeTab == 2 || isPageAnimating) return super.dispatchTouchEvent(ev)
        val w = radarView.width.toFloat().coerceAtLeast(window.decorView.width.toFloat().coerceAtLeast(1f))
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                swipeDownX = ev.rawX
                swipeDownY = ev.rawY
                swipeDownTime = System.currentTimeMillis()
                swipeCancelled = swipeDownY < dp(64).toFloat()
                isDraggingPage = false
                swipeLockedOut = false
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                swipeCancelled = true
                if (isDraggingPage) {
                    isDraggingPage = false
                    animatePageSettle(activeTab, w)
                }
            }
            MotionEvent.ACTION_MOVE -> {
                if (!swipeCancelled && !swipeLockedOut) {
                    val dx = ev.rawX - swipeDownX
                    val dy = ev.rawY - swipeDownY
                    if (!isDraggingPage) {
                        val slop = dp(18).toFloat()
                        if (kotlin.math.abs(dy) > slop && kotlin.math.abs(dy) > kotlin.math.abs(dx)) {
                            swipeLockedOut = true
                        } else if (kotlin.math.abs(dx) > slop && kotlin.math.abs(dx) > kotlin.math.abs(dy) * 1.45f) {
                            // Only start sticky drag if pulling toward the valid neighbor page
                            val canDragToNeighbor = (activeTab == 0 && dx < 0f) || (activeTab == 1 && dx > 0f)
                            if (canDragToNeighbor) {
                                isDraggingPage = true
                                radarView.visibility = View.VISIBLE
                                pazView.visibility = View.VISIBLE
                                val cancel = MotionEvent.obtain(ev).apply { action = MotionEvent.ACTION_CANCEL }
                                super.dispatchTouchEvent(cancel)
                                cancel.recycle()
                            } else {
                                swipeLockedOut = true
                            }
                        }
                    }
                    if (isDraggingPage) {
                        val clampedDx = if (activeTab == 0) dx.coerceIn(-w, 0f) else dx.coerceIn(0f, w)
                        if (activeTab == 0) {
                            radarView.translationX = clampedDx
                            pazView.translationX = w + clampedDx
                        } else {
                            radarView.translationX = -w + clampedDx
                            pazView.translationX = clampedDx
                        }
                        return true
                    }
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (isDraggingPage) {
                    val dt = (System.currentTimeMillis() - swipeDownTime).coerceAtLeast(1L)
                    val dx = ev.rawX - swipeDownX
                    val flick = kotlin.math.abs(dx) > dp(64) && dt < 290L
                    val pastThresh = kotlin.math.abs(dx) > w * 0.22f
                    val target = when {
                        activeTab == 0 && dx < 0f && (pastThresh || flick) -> 1
                        activeTab == 1 && dx > 0f && (pastThresh || flick) -> 0
                        else -> activeTab
                    }
                    isDraggingPage = false
                    animatePageSettle(target, w)
                    return true
                }
            }
        }
        return super.dispatchTouchEvent(ev)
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
        topBarView.setPadding(dp(10) + sysInsetLeft, dp(4) + sysInsetTop, dp(10) + sysInsetRight, dp(4))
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
        refreshMemoryPressure()
        updateSystemTelemetry(currentThermal, memPressureLevel, prevCrashDetected, lastExitReasonCode, Build.MODEL ?: "Android")
        pushPowerStatusToNative()
        handler.post(pollRunnable)
        handler.post(meterPollRunnable)
    }

    // v8.35: Universal Android power status (ADPF support + battery exemption) without forcing screen-on
    private fun isBatteryOptimizationExempt(): Boolean {
        return try {
            val pm = getSystemService(Context.POWER_SERVICE) as? PowerManager
            pm?.isIgnoringBatteryOptimizations(packageName) == true
        } catch (_: Throwable) { false }
    }

    private fun isAdpfSupported(): Boolean {
        return try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                val mgr = getSystemService("performance_hint")
                mgr != null
            } else false
        } catch (_: Throwable) { false }
    }

    private fun pushPowerStatusToNative() {
        try {
            setPowerStatus(isAdpfSupported(), isBatteryOptimizationExempt())
        } catch (_: Throwable) {}
    }

    private fun requestBatteryExemptionIfNeeded() {
        if (isBatteryOptimizationExempt()) return
        try {
            val intent = android.content.Intent(android.provider.Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS).apply {
                data = android.net.Uri.parse("package:$packageName")
            }
            startActivity(intent)
        } catch (_: Throwable) {}
    }

    override fun onPause() {
        super.onPause()
        activeMenuPopup?.dismiss()
        clearMenuFocusEffect()
        handler.removeCallbacks(pollRunnable)
        handler.removeCallbacks(meterPollRunnable)
    }

    override fun onDestroy() {
        stopMonitorAudio()
        stopSandboxAuditionOnly()
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().putBoolean(KEY_CLEAN_EXIT, true).apply()
        super.onDestroy()
    }

    // v8.38: Silent manifest.json update check -> strict versionCode check -> SHA-256 -> FileProvider overwrite-install
    private fun checkAppUpdateAsync(silent: Boolean) {
        Thread {
            try {
                val url = java.net.URL("https://github.com/qj6216578-blip/dsp-/releases/download/latest/manifest.json")
                val conn = (url.openConnection() as java.net.HttpURLConnection).apply {
                    connectTimeout = 5000
                    readTimeout = 5000
                }
                if (conn.responseCode != 200) { conn.disconnect(); return@Thread }
                val body = conn.inputStream.bufferedReader().use { it.readText() }
                conn.disconnect()
                val json = org.json.JSONObject(body)
                val remoteCode = json.optInt("version_code", 0)
                val remoteVer = json.optString("version", "")
                val apkObj = json.optJSONObject("assets")?.optJSONObject("android") ?: return@Thread
                val dlUrl = apkObj.optString("url", "")
                val shaExpected = apkObj.optString("sha256", "").lowercase()
                val localCode = packageManager.getPackageInfo(packageName, 0).let {
                    if (android.os.Build.VERSION.SDK_INT >= 28) it.longVersionCode.toInt() else @Suppress("DEPRECATION") it.versionCode
                }
                if (remoteCode > localCode && dlUrl.isNotEmpty() && shaExpected.length == 64) {
                    runOnUiThread {
                        android.app.AlertDialog.Builder(this)
                            .setTitle("发现新版本 v$remoteVer")
                            .setMessage("当前版本 v0.8.40，检测到配对新版（SHA-256 已就绪）。是否后台下载并原位覆盖更新？")
                            .setPositiveButton("更新") { _, _ -> downloadAndInstallApk(dlUrl, shaExpected, remoteVer) }
                            .setNegativeButton("稍后", null)
                            .show()
                    }
                } else if (!silent) {
                    runOnUiThread {
                        android.widget.Toast.makeText(this, "已是最新版 v0.8.40", android.widget.Toast.LENGTH_SHORT).show()
                    }
                }
            } catch (_: Exception) {
                if (!silent) {
                    runOnUiThread {
                        android.widget.Toast.makeText(this, "检查更新失败（离线或网络不可达）", android.widget.Toast.LENGTH_SHORT).show()
                    }
                }
            }
        }.start()
    }

    private fun downloadAndInstallApk(dlUrl: String, shaExpected: String, remoteVer: String) {
        android.widget.Toast.makeText(this, "正在下载 v$remoteVer ...", android.widget.Toast.LENGTH_SHORT).show()
        Thread {
            try {
                val dir = java.io.File(cacheDir, "updates").apply { mkdirs() }
                val apkFile = java.io.File(dir, "RemoteJSFX-$remoteVer.apk")
                val conn = (java.net.URL(dlUrl).openConnection() as java.net.HttpURLConnection).apply {
                    connectTimeout = 10000
                    readTimeout = 20000
                }
                conn.inputStream.use { input ->
                    java.io.FileOutputStream(apkFile).use { output -> input.copyTo(output) }
                }
                conn.disconnect()

                val md = java.security.MessageDigest.getInstance("SHA-256")
                apkFile.inputStream().use { input ->
                    val buf = ByteArray(8192)
                    while (true) {
                        val n = input.read(buf)
                        if (n <= 0) break
                        md.update(buf, 0, n)
                    }
                }
                val shaActual = md.digest().joinToString("") { "%02x".format(it) }
                if (shaActual != shaExpected) {
                    apkFile.delete()
                    runOnUiThread {
                        android.widget.Toast.makeText(this, "安装包校验失败，已取消安装", android.widget.Toast.LENGTH_LONG).show()
                    }
                    return@Thread
                }

                val uri = androidx.core.content.FileProvider.getUriForFile(this, "$packageName.fileprovider", apkFile)
                val intent = android.content.Intent(android.content.Intent.ACTION_VIEW).apply {
                    setDataAndType(uri, "application/vnd.android.package-archive")
                    addFlags(android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION or android.content.Intent.FLAG_ACTIVITY_NEW_TASK)
                }
                runOnUiThread { startActivity(intent) }
            } catch (_: Exception) {
                runOnUiThread {
                    android.widget.Toast.makeText(this, "下载更新失败，请稍后重试", android.widget.Toast.LENGTH_SHORT).show()
                }
            }
        }.start()
    }
}
